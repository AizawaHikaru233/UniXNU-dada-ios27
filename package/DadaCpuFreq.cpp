// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) CPUCP SCMI Performance (0x13) + RPMh DDR/LLCC (MC0/SH0) boost.
// Derived from Xiaomi 15 stock DTB (qcom,scmi @ 0x17b4e000, cpucp tx @ 0x17830000, cmd-db @ 0x81c60000,
// APPS RSC DRV 2 @ 0x16520000) and hakios_dada_cpu.c protocol layout.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/host_info.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);
host_t host_priv_self(void);
kern_return_t host_statistics(host_t host_priv, host_flavor_t flavor, host_info_t host_info_out, mach_msg_type_number_t *host_info_outCnt);
void sheng_cpufreq_probe(void);
void fuxi_cpufreq_display_power(bool on);
void dada_cpu_input_boost(void);
size_t fuxi_cpufreq_snap_line(char *out, size_t capacity);
}

namespace {

constexpr uint64_t kCpucpTxPhys = 0x17830000ULL;
constexpr uint64_t kScmiShmemPhys = 0x17b4e000ULL;
constexpr uint32_t kScmiPerfProto = 0x13u;

constexpr uint64_t kCmdDbPhys = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize = 0x20000ULL;
constexpr uint64_t kRscDrv2Phys = 0x16520000ULL;
constexpr uint64_t kRscDrv2Size = 0x10000ULL;

constexpr uint32_t kTcsBase = 0xd00u;
constexpr uint32_t kTcsIrqEnable = 0x00u;
constexpr uint32_t kTcsIrqStatus = 0x04u;
constexpr uint32_t kTcsIrqClear = 0x08u;
constexpr uint32_t kMsgIdWrite4 = (1u << 16) | 8u;
constexpr uint32_t kMsgIdResponse = (1u << 8);
constexpr uint32_t kTcsControlEnable = (1u << 16);
constexpr uint32_t kTcsControlTrigger = (1u << 24);

struct MmioMap {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap *map = nullptr;
    vm_offset_t va = 0;
    bool open(uint64_t phys, uint64_t size, IOOptionBits cacheMode = kIOMapInhibitCache) {
        desc = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
        if (!desc) return false;
        map = desc->map(kIOMapAnywhere | cacheMode);
        if (!map || !map->getVirtualAddress()) return false;
        va = map->getVirtualAddress();
        return true;
    }
};

static MmioMap gMbox, gShmem, gCmdDb, gRsc;
static IOLock *gScmiLock = nullptr;
static uint32_t gScmiToken = 0;

struct CpuDomain {
    char name[17];
    uint32_t levels;
    uint32_t sustainedKhz;
    uint32_t topSustained;
    uint32_t curLevel;
    uint32_t curKhz;
    uint32_t khz[64];
};

static CpuDomain gDom[4];
static uint32_t gDomains = 0;
static uint32_t gScmiVersion = 0;
static volatile uint32_t gCpuStage = 0;
static volatile uint32_t gDdrVoted = 0;
static volatile uint32_t gDdrIb = 0;
static volatile uint32_t gProbeStarted = 0;
static volatile bool gReady = false;
static volatile bool gDisplayOn = true;
static volatile uint64_t gInputBoostUntilUs = 0;
static volatile uint32_t gLastBusyPct = 0;
static volatile uint32_t gGovChanges = 0;

static uint64_t nowUs() {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000ULL;
}

static uint32_t levelForKhz(const CpuDomain &dom, uint32_t targetKhz) {
    if (dom.levels == 0u) return 0u;
    uint32_t best = 0u;
    for (uint32_t l = 0; l <= dom.topSustained && l < dom.levels; ++l) {
        best = l;
        if (dom.khz[l] >= targetKhz) break;
    }
    return best;
}

static inline uint32_t rd32(vm_offset_t a) { return *reinterpret_cast<volatile uint32_t *>(a); }
static inline void wr32(vm_offset_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(a) = v; }

static void sleepMs(uint32_t ms) {
    IOSleep(ms);
}

static void sleepUs(uint32_t us) {
    IODelay(us);
}

// One polled SCMI command on CPUCP channel 0 (serialized by gScmiLock).
static int scmiCallLocked(uint32_t proto, uint32_t msg,
                          const uint32_t *in, uint32_t nin,
                          uint32_t *out, uint32_t maxout, uint32_t *nout) {
    *nout = 0;
    uint64_t deadline = 0;
    clock_interval_to_deadline(30, NSEC_PER_MSEC, &deadline);
    while ((rd32(gShmem.va + 4u) & 1u) == 0u) {
        if (mach_absolute_time() > deadline) return -1;
    }
    const uint32_t t = (++gScmiToken) & 0x3ffu;
    wr32(gShmem.va + 4u, 0u);
    wr32(gShmem.va + 0x10u, 0u);
    wr32(gShmem.va + 0x14u, 4u + nin * 4u);
    wr32(gShmem.va + 0x18u, (msg & 0xffu) | ((proto & 0xffu) << 10) | (t << 18));
    for (uint32_t i = 0; i < nin; ++i) {
        wr32(gShmem.va + 0x1cu + i * 4u, in[i]);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gMbox.va + 0x100u + 4u, t | 1u);
    wr32(gMbox.va + 0x100u, t | 1u);

    clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
    for (;;) {
        const uint32_t st = rd32(gShmem.va + 4u);
        if ((st & 3u) != 0u && (((rd32(gShmem.va + 0x18u) >> 18) & 0x3ffu) == t)) {
            if ((st & 2u) != 0u) return -3;
            break;
        }
        if (mach_absolute_time() > deadline) return -2;
    }
    const uint32_t len = rd32(gShmem.va + 0x14u);
    uint32_t words = len >= 4u ? (len - 4u) / 4u : 0u;
    const uint32_t maxCap = (0x200u - 0x1cu) / 4u;
    if (words > maxCap) words = maxCap;
    const uint32_t copyN = words < maxout ? words : maxout;
    for (uint32_t i = 0; i < copyN; ++i) {
        out[i] = rd32(gShmem.va + 0x1cu + i * 4u);
    }
    *nout = copyN;
    return 0;
}

struct CmdDbSlave { uint16_t id, headerOffset, dataOffset, count, version, reserved[3]; };
struct CmdDbHeader { uint32_t version; uint8_t magic[4]; CmdDbSlave slave[8]; uint32_t checksum, reserved; };
struct CmdDbEntry { char id[8]; uint32_t priority[2]; uint32_t address; uint16_t length, offset; };

static uint32_t rpmhAddress(const char *name) {
    const auto *db = reinterpret_cast<const CmdDbHeader *>(gCmdDb.va);
    if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
        return 0;
    }
    char id[8] = {};
    strlcpy(id, name, sizeof(id));
    const uint8_t *dbData = reinterpret_cast<const uint8_t *>(db) + sizeof(CmdDbHeader);
    for (unsigned s = 0; s < 8; ++s) {
        const CmdDbSlave &sl = db->slave[s];
        if (sl.id == 0 || static_cast<uint32_t>(sl.headerOffset) >= kCmdDbSize - 0x1000u || sl.count > 512u) continue;
        const auto *entries = reinterpret_cast<const CmdDbEntry *>(dbData + sl.headerOffset);
        for (unsigned i = 0; i < sl.count; ++i) {
            if (memcmp(entries[i].id, id, sizeof(id)) == 0) return entries[i].address;
        }
    }
    return 0;
}

static bool rpmhWriteOne(uint32_t addr, uint32_t data) {
    struct TcsLayout { uint32_t wait, control, status, cmdEnable, msgid, addrOff, dataOff; };
    TcsLayout tcs = { 0x10u, 0x14u, 0x18u, 0x1cu, 0x30u, 0x34u, 0x38u };
    const uint32_t id = rd32(gRsc.va);
    if (((id >> 16) & 0xffu) >= 3u) {
        tcs = { 0x20u, 0x24u, 0x28u, 0x2cu, 0x34u, 0x38u, 0x3cu };
    }
    auto reg = [&](uint32_t off) -> vm_offset_t { return gRsc.va + kTcsBase + off; };
    const uint32_t irqEn = rd32(reg(kTcsIrqEnable));
    for (int i = 0; rd32(reg(tcs.status)) == 0u; ++i) {
        if (i > 2000) return false;
        sleepUs(100);
    }
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlTrigger);
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlEnable);
    wr32(reg(kTcsIrqClear), 1u);
    wr32(reg(tcs.msgid), kMsgIdWrite4 | kMsgIdResponse);
    wr32(reg(tcs.addrOff), addr);
    wr32(reg(tcs.dataOff), data);
    wr32(reg(tcs.wait), 1u);
    wr32(reg(tcs.cmdEnable), 1u);
    wr32(reg(kTcsIrqEnable), irqEn | 1u);
    wr32(reg(tcs.control), kTcsControlEnable);
    wr32(reg(tcs.control), kTcsControlEnable | kTcsControlTrigger);
    bool done = false;
    for (int i = 0; i < 2000; ++i) {
        if ((rd32(reg(kTcsIrqStatus)) & 1u) != 0u) {
            done = true;
            break;
        }
        sleepUs(100);
    }
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlTrigger);
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlEnable);
    wr32(reg(tcs.cmdEnable), 0u);
    wr32(reg(tcs.wait), 0u);
    wr32(reg(kTcsIrqClear), 1u);
    wr32(reg(kTcsIrqEnable), irqEn);
    return done;
}

static bool rpmhVoteBcm(const char *name, uint32_t value) {
    const uint32_t addr = rpmhAddress(name);
    if (!addr) return false;
    return rpmhWriteOne(addr, value);
}

static void setDomainLevelLocked(uint32_t d, uint32_t target) {
    if (d >= gDomains || gDom[d].levels == 0u) return;
    if (target > gDom[d].topSustained) target = gDom[d].topSustained;
    if (target == gDom[d].curLevel) return;
    uint32_t out[4] = {}, n = 0;
    const uint32_t in[2] = { d, target };
    if (scmiCallLocked(kScmiPerfProto, 7u, in, 2u, out, 4u, &n) == 0) {
        gDom[d].curLevel = target;
        gDom[d].curKhz = gDom[d].khz[target];
        __atomic_fetch_add(&gGovChanges, 1u, __ATOMIC_RELAXED);
    }
}

static void applyDomainsLocked(bool sustained) {
    uint32_t out[8] = {}, n = 0;
    for (uint32_t d = 0; d < gDomains; ++d) {
        if (gDom[d].levels == 0u) continue;
        const uint32_t target = sustained ? gDom[d].topSustained : 0u;
        const uint32_t in[2] = { d, target };
        const int r = scmiCallLocked(kScmiPerfProto, 7u, in, 2u, out, 4u, &n);
        sleepMs(2);
        uint32_t cur = target;
        if (scmiCallLocked(kScmiPerfProto, 8u, in, 1u, out + 4, 4u, &n) == 0 && n > 1u) {
            cur = out[5];
        }
        gDom[d].curLevel = cur;
        gDom[d].curKhz = (cur < gDom[d].levels) ? gDom[d].khz[cur] : 0u;
        printf("[dada-cpu] dom%u '%s' req=L%u -> L%u (%u MHz) rc=%d/%d\n",
               d, gDom[d].name, target, cur, gDom[d].curKhz / 1000u, r, (n > 0u) ? (int)out[0] : -99);
    }
}

static void dadaCpuThread(void *param, wait_result_t) {
    const uint32_t stage = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param));
    // Wait briefly so early touch RPMh LDO bring-up completes without contention.
    sleepMs(2500);

    if (!gMbox.open(kCpucpTxPhys, 0x1000ULL) || !gShmem.open(kScmiShmemPhys, 0x1000ULL)) {
        printf("[dada-cpu] failed to map CPUCP SCMI MMIO\n");
        return;
    }

    IOLockLock(gScmiLock);
    uint32_t out[64] = {}, n = 0, in[3] = {};
    int r = scmiCallLocked(kScmiPerfProto, 0u, nullptr, 0u, out, 64u, &n);
    if (r != 0 || n < 2u || out[0] != 0u) {
        printf("[dada-cpu] SCMI perf 0x13 no answer (r=%d n=%u st=%#x)\n", r, n, rd32(gShmem.va + 4u));
        IOLockUnlock(gScmiLock);
        return;
    }
    gScmiVersion = out[1];
    r = scmiCallLocked(kScmiPerfProto, 1u, nullptr, 0u, out, 64u, &n);
    gDomains = (r == 0 && n >= 2u) ? ((out[1] & 0xffffu) < 4u ? (out[1] & 0xffffu) : 4u) : 0u;
    printf("[dada-cpu] SCMI perf v%#x: %u domains\n", gScmiVersion, gDomains);

    const uint32_t entryWords = ((gScmiVersion >> 16) >= 4u) ? 5u : 3u;
    for (uint32_t d = 0; d < gDomains; ++d) {
        memset(&gDom[d], 0, sizeof(gDom[d]));
        in[0] = d;
        r = scmiCallLocked(kScmiPerfProto, 3u, in, 1u, out, 64u, &n);
        if (r == 0 && n >= 9u) {
            memcpy(gDom[d].name, &out[5], 16u);
            gDom[d].name[16] = '\0';
        }
        gDom[d].sustainedKhz = (n > 3u) ? out[3] : 0u;
        uint32_t index = 0u;
        for (int guard = 0; guard < 64; ++guard) {
            in[0] = d;
            in[1] = index;
            r = scmiCallLocked(kScmiPerfProto, 4u, in, 2u, out, 64u, &n);
            if (r != 0 || n < 2u || out[0] != 0u) break;
            const uint32_t got = out[1] & 0xfffu;
            const uint32_t left = out[1] >> 16;
            for (uint32_t i = 0; i < got && (2u + (i + 1u) * entryWords) <= n && (index + i) < 64u; ++i) {
                const uint32_t *e = &out[2u + i * entryWords];
                gDom[d].khz[index + i] = (entryWords == 5u) ? e[3] : e[0];
            }
            index += got;
            if (!left || !got) break;
        }
        gDom[d].levels = index < 64u ? index : 64u;
        uint32_t maxMhz = 2600u;
        const bool hasMaxArg = PE_parse_boot_argn("dadacpumax", &maxMhz, sizeof(maxMhz));
        const uint32_t capKhz = (maxMhz > 0u) ? (maxMhz * 1000u) : gDom[d].sustainedKhz;
        const uint32_t limitKhz = (!hasMaxArg && gDom[d].sustainedKhz > 0u && capKhz > gDom[d].sustainedKhz)
            ? gDom[d].sustainedKhz : capKhz;
        gDom[d].topSustained = 0u;
        for (uint32_t l = 0; l < gDom[d].levels; ++l) {
            if (gDom[d].khz[l] <= limitKhz || limitKhz == 0u) {
                gDom[d].topSustained = l;
            }
        }
        in[0] = d;
        r = scmiCallLocked(kScmiPerfProto, 8u, in, 1u, out, 64u, &n);
        gDom[d].curLevel = (r == 0 && n > 1u) ? out[1] : 0u;
        gDom[d].curKhz = (gDom[d].curLevel < gDom[d].levels) ? gDom[d].khz[gDom[d].curLevel] : 0u;
        printf("[dada-cpu] dom%u '%s': %u lvls (%u..%u MHz), sustained=%u MHz (L%u), boot=L%u (%u MHz)\n",
               d, gDom[d].name, gDom[d].levels,
               gDom[d].levels ? gDom[d].khz[0] / 1000u : 0u,
               gDom[d].levels ? gDom[d].khz[gDom[d].levels - 1u] / 1000u : 0u,
               gDom[d].sustainedKhz / 1000u, gDom[d].topSustained,
               gDom[d].curLevel, gDom[d].curKhz / 1000u);
    }

    if (stage >= 2u && gDomains > 0u) {
        // Start with full DDR vote, then enter dynamic load-based CPU governor loop so
        // idle temperature drops to ~45C while single-core/multi-core/touch burst to max OPP.
        applyDomainsLocked(true);
    }
    gReady = true;
    IOLockUnlock(gScmiLock);

    // Vote SM8750 memory controller (MC0), shared hub (SH0), and ACV via RPMh BCM so DDR/LLCC
    // runs at full LPDDR5X bandwidth. Overridable via dadaddr=<IB> (0 disables).
    uint32_t ib = 0x3fffu;
    PE_parse_boot_argn("dadaddr", &ib, sizeof(ib));
    gDdrIb = ib;
    if (stage >= 2u && ib != 0u) {
        if (gCmdDb.open(kCmdDbPhys, kCmdDbSize, kIOMapCopybackCache) &&
            gRsc.open(kRscDrv2Phys, kRscDrv2Size, kIOMapInhibitCache)) {
            const uint32_t v = (1u << 30) | (1u << 29) | ((ib & 0x3fffu) << 14) | (ib & 0x3fffu);
            const bool sh0 = rpmhVoteBcm("SH0", v);
            const bool mc0 = rpmhVoteBcm("MC0", v);
            const bool acv = rpmhVoteBcm("ACV", (1u << 30) | (1u << 29) | 1u);
            gDdrVoted = (mc0 ? 1u : 0u) | (sh0 ? 2u : 0u) | (acv ? 4u : 0u);
            printf("[dada-cpu] DDR BCM vote %#x (ib=%#x): SH0=%s MC0=%s ACV=%s\n",
                   v, ib, sh0 ? "ok" : "fail", mc0 ? "ok" : "fail", acv ? "ok" : "fail");
        } else {
            printf("[dada-cpu] DDR BCM map failed\n");
        }
    }

    if (stage < 2u || gDomains == 0u) return;

    // Dynamic load + touch-boost CPU governor (25 ms cadence, stack-only host_statistics).
    host_cpu_load_info_data_t prev = {};
    mach_msg_type_number_t cnt = HOST_CPU_LOAD_INFO_COUNT;
    (void)host_statistics(host_priv_self(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&prev), &cnt);
    uint32_t idleStreak = 0u;
    for (;;) {
        sleepMs(25);
        if (!__atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE)) continue;
        host_cpu_load_info_data_t cur = {};
        cnt = HOST_CPU_LOAD_INFO_COUNT;
        if (host_statistics(host_priv_self(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&cur), &cnt) != KERN_SUCCESS) {
            continue;
        }
        const uint64_t dUser = cur.cpu_ticks[CPU_STATE_USER] - prev.cpu_ticks[CPU_STATE_USER];
        const uint64_t dSys  = cur.cpu_ticks[CPU_STATE_SYSTEM] - prev.cpu_ticks[CPU_STATE_SYSTEM];
        const uint64_t dNice = cur.cpu_ticks[CPU_STATE_NICE] - prev.cpu_ticks[CPU_STATE_NICE];
        const uint64_t dIdle = cur.cpu_ticks[CPU_STATE_IDLE] - prev.cpu_ticks[CPU_STATE_IDLE];
        prev = cur;
        const uint64_t dBusy = dUser + dSys + dNice;
        const uint64_t dTot = dBusy + dIdle;
        if (dTot == 0ULL) continue;
        // busyPct = 0..100 across all 8 cores; busyCoresX10 = 0..80 (10 = 1 full core busy).
        const uint32_t busyPct = static_cast<uint32_t>((dBusy * 100ULL) / dTot);
        const uint32_t busyCoresX10 = static_cast<uint32_t>((dBusy * 80ULL) / dTot);
        __atomic_store_n(&gLastBusyPct, busyPct, __ATOMIC_RELAXED);
        const bool touchBoost = nowUs() < __atomic_load_n(&gInputBoostUntilUs, __ATOMIC_ACQUIRE);

        uint32_t wantKhz0 = 1000000u;
        uint32_t wantKhz1 = 1100000u;
        if (touchBoost || busyCoresX10 >= 4u) {
            // Any active single-core (>= 0.4 core), multi-core, or touch workload: full boost both clusters.
            idleStreak = 0u;
            wantKhz0 = 3600000u;
            wantKhz1 = 4400000u;
        } else {
            // Hysteresis: wait 6 idle ticks (150 ms) before dropping to cool idle floor (~50C).
            if (idleStreak < 6u) {
                ++idleStreak;
                continue;
            }
            wantKhz0 = 1000000u;
            wantKhz1 = 1100000u;
        }

        IOLockLock(gScmiLock);
        if (__atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE)) {
            if (gDomains >= 1u) setDomainLevelLocked(0u, levelForKhz(gDom[0], wantKhz0));
            if (gDomains >= 2u) setDomainLevelLocked(1u, levelForKhz(gDom[1], wantKhz1));
        }
        IOLockUnlock(gScmiLock);
    }
}

} // namespace

extern "C" void sheng_cpufreq_probe(void) {
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    uint32_t stage = 2u;
    PE_parse_boot_argn("dadacpu", &stage, sizeof(stage));
    gCpuStage = stage;
    if (stage == 0u) {
        printf("[dada-cpu] disabled (dadacpu=0)\n");
        return;
    }
    gScmiLock = IOLockAlloc();
    if (!gScmiLock) return;
    thread_t thr = THREAD_NULL;
    if (kernel_thread_start(dadaCpuThread, reinterpret_cast<void *>(static_cast<uintptr_t>(stage)), &thr) == KERN_SUCCESS &&
        thr != THREAD_NULL) {
        thread_deallocate(thr);
    }
}

extern "C" void dada_cpu_input_boost(void) {
    __atomic_store_n(&gInputBoostUntilUs, nowUs() + 800000ULL, __ATOMIC_RELEASE);
}

extern "C" void fuxi_cpufreq_display_power(bool on) {
    __atomic_store_n(&gDisplayOn, on, __ATOMIC_RELEASE);
    if (!gReady || gCpuStage < 2u || !gScmiLock || gDomains == 0u) return;
    IOLockLock(gScmiLock);
    applyDomainsLocked(on);
    IOLockUnlock(gScmiLock);
}

extern "C" size_t fuxi_cpufreq_snap_line(char *out, size_t capacity) {
    if (!out || capacity < 32u || !gReady) return 0u;
    int at = snprintf(out, capacity, "[dada-cpu] scmi=%#x ddr=%u(%#x) busy=%u%% chg=%u",
                      gScmiVersion, gDdrVoted, gDdrIb,
                      __atomic_load_n(&gLastBusyPct, __ATOMIC_RELAXED),
                      __atomic_load_n(&gGovChanges, __ATOMIC_RELAXED));
    for (uint32_t d = 0; d < gDomains && at > 0 && static_cast<size_t>(at) + 24u < capacity; ++d) {
        at += snprintf(out + at, capacity - static_cast<size_t>(at),
                       " d%u=L%u(%uM)", d, gDom[d].curLevel, gDom[d].curKhz / 1000u);
    }
    return at > 0 ? static_cast<size_t>(at) : 0u;
}
