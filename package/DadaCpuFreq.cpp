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
extern volatile uint32_t sheng_thermal_pressure_level __attribute__((weak_import));
extern volatile int32_t dada_tsens_c0_dc __attribute__((weak_import));
extern volatile int32_t dada_tsens_c1_dc __attribute__((weak_import));
extern volatile int32_t dada_batt_temp_cc __attribute__((weak_import));
extern volatile uint32_t dada_gpu_busy_permille __attribute__((weak_import));
extern boolean_t (*arm64_platform_idle_enter_hook)(void *cpu_id, boolean_t no_local_timer,
    boolean_t (*migrate_local_timers)(void)) __attribute__((weak_import));
void sheng_cpufreq_probe(void);
void fuxi_cpufreq_display_power(bool on);
void dada_cpu_input_boost(void);
void dada_cpu_launch_boost(uint32_t ms);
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
static volatile uint32_t gDdrCurIb = 0;
static volatile uint32_t gProbeStarted = 0;
static volatile bool gReady = false;
static volatile bool gDisplayOn = true;
static volatile uint64_t gInputBoostUntilUs = 0;
static volatile uint64_t gLaunchBoostUntilUs = 0;
static volatile uint32_t gLastBusyPct = 0;
static volatile uint32_t gGovChanges = 0;
static volatile uint64_t gPsciRetOk = 0;
static volatile uint64_t gPsciRetErr = 0;
static volatile uint32_t gPsciDisabled = 0;

// SM8750 per-core C4 retention (dada-stock.dts arm,psci-suspend-param = 0x04, bit30=0 inline return).
static boolean_t dadaPsciRetentionIdle(void *, boolean_t, boolean_t (*)(void)) {
    if (__atomic_load_n(&gPsciDisabled, __ATOMIC_RELAXED) != 0u) return FALSE;
    register uint64_t x0 __asm__("x0") = 0xc4000001ULL; // PSCI_CPU_SUSPEND (SMC64)
    register uint64_t x1 __asm__("x1") = 0x04ULL;       // SM8750 C4 retention (inline)
    register uint64_t x2 __asm__("x2") = 0ULL;
    register uint64_t x3 __asm__("x3") = 0ULL;
    __asm__ volatile(
        "smc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    if (x0 == 0ULL) {
        __atomic_fetch_add(&gPsciRetOk, 1ULL, __ATOMIC_RELAXED);
        return TRUE;
    }
    if (__atomic_fetch_add(&gPsciRetErr, 1ULL, __ATOMIC_RELAXED) + 1ULL >= 8ULL) {
        __atomic_store_n(&gPsciDisabled, 1u, __ATOMIC_RELEASE);
    }
    return FALSE;
}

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

static void applyDdrIb(uint32_t ib) {
    if (gDdrIb == 0u || !gCmdDb.va || !gRsc.va) return;
    if (ib > gDdrIb) ib = gDdrIb;
    if (ib == __atomic_load_n(&gDdrCurIb, __ATOMIC_RELAXED)) return;
    const uint32_t v = (1u << 30) | (1u << 29) | ((ib & 0x3fffu) << 14) | (ib & 0x3fffu);
    const uint32_t en = (1u << 30) | (1u << 29) | 1u;
    (void)rpmhVoteBcm("SH1", en);
    (void)rpmhVoteBcm("SH0", v);
    (void)rpmhVoteBcm("MC0", v);
    (void)rpmhVoteBcm("ACV", (ib >= 0x1000u) ? en : ((1u << 30) | (1u << 29)));
    __atomic_store_n(&gDdrCurIb, ib, __ATOMIC_RELEASE);
}

// Activate SM8750 LLCC v6 system cache slices for CPU (CPUSS 5 MiB), page-table walker (MMUHWT 768 KiB),
// write cache (WRCACHE 512 KiB), and GPU (GPU 5632 KiB SCID 9 + GPUHTW 512 KiB SCID 11) via
// broadcast-OR (0x26800000) & bank0 (0x24800000). A830Cp tags GPU traffic with SCID 9 via GBIF_SCACHE_CNTL0/1.
static uint32_t activateCpuLlccSlices() {
    constexpr uint64_t kLlccOrPa = 0x26800000ULL;
    constexpr uint64_t kLlccBank0Pa = 0x24800000ULL;
    constexpr uint32_t kLlccCommon = 0x64000u;
    constexpr uint32_t kLlccMapSize = kLlccCommon + 0x4000u;
    constexpr uint32_t kLlccActive = (1u << 0);
    constexpr uint32_t kLlccInactive = (1u << 1);
    constexpr uint32_t kLlccComplete = (1u << 4);

    MmioMap any, bank0;
    if (!any.open(kLlccOrPa, kLlccMapSize) || !bank0.open(kLlccBank0Pa + kLlccCommon, 0x4000ULL)) {
        printf("[dada-cpu] LLCC map failed\n");
        return 0u;
    }
    const uint32_t ver = rd32(any.va + kLlccCommon);
    const uint32_t banks = ((ver >> 24) >= 6u && ver != 0xffffffffu) ? (rd32(bank0.va + 0x0cu) >> 28) : 0u;
    if (banks == 0u) {
        printf("[dada-cpu] LLCC ver=%#x banks=0 (skip)\n", ver);
        return 0u;
    }
    struct LlccSlice { const char *name; uint32_t id, kib, priority; bool fixed; bool writeScid; bool writeScidCacheable; };
    static const LlccSlice kSlices[] = {
        { "CPUSS",   1u,  5120u, 1u, false, true,  false },
        { "GPU",     9u,  5632u, 1u, true,  true,  true  },
        { "GPUHTW",  11u, 512u,  1u, true,  false, false },
        { "MMUHWT",  18u, 768u,  1u, true,  false, false },
        { "WRCACHE", 31u, 512u,  1u, true,  false, false },
    };
    uint32_t activeMask = 0u;
    for (unsigned i = 0; i < sizeof(kSlices) / sizeof(kSlices[0]); ++i) {
        const LlccSlice &s = kSlices[i];
        const vm_offset_t ctrl = any.va + 0x1000u * s.id;
        const vm_offset_t attr = any.va + 0x41000u + 64u * s.id;
        const uint32_t before = rd32(ctrl + 4u);
        wr32(attr + 0x00u, 0u);
        wr32(attr + 0x08u, 0xffffffffu);
        wr32(attr + 0x10u, (s.fixed ? (1u << 8) : 0u) | (s.priority << 12));
        wr32(attr + 0x14u, (s.kib * 1024u) / banks / 64u);
        __asm__ volatile("dsb sy" ::: "memory");
        for (uint32_t w = 0; w < 10u; ++w) {
            const vm_offset_t at = any.va + (w < 2u ? (0x42080u + 8u * w) : (0x42008u + 8u * (w - 2u)));
            uint32_t v = rd32(at) & ~(1u << s.id);
            if (w == 0u && s.writeScid) v |= (1u << s.id);          // LLCC_TRP_WRS_EN (0x42080)
            if (w == 1u && s.writeScidCacheable) v |= (1u << s.id); // LLCC_TRP_WRS_CACHEABLE_EN (0x42088)
            wr32(at, v);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        wr32(ctrl, (1u << 1) | (1u << 0));
        __asm__ volatile("dsb sy" ::: "memory");
        wr32(ctrl, (1u << 1));
        __asm__ volatile("dsb sy" ::: "memory");
        uint32_t st = 0u, us = 0u;
        while (us < 200u) {
            st = rd32(ctrl + 4u);
            if ((st & (kLlccComplete | kLlccInactive | kLlccActive)) == (kLlccComplete | kLlccActive)) break;
            sleepUs(1);
            ++us;
        }
        wr32(ctrl + 8u, 1u);
        __asm__ volatile("dsb sy" ::: "memory");
        const bool ok = (st & (kLlccInactive | kLlccActive)) == kLlccActive;
        if (ok) activeMask |= (1u << i);
        printf("[dada-cpu] LLCC %s(scid=%u %uK): st %#x->%#x (%s, %uus)\n",
               s.name, s.id, s.kib, before, st, ok ? "ok" : "fail", us);
    }
    printf("[dada-cpu] LLCC v%u banks=%u activeMask=%#x\n", ver >> 24, banks, activeMask);
    return activeMask;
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

    // Vote SM8750 CPU->LLCC (SH1), shared hub (SH0), memory controller (MC0), and ACV via RPMh BCM
    // so CPU->DDR runs at full LPDDR5X bandwidth (Linux sm8750.c: chm_apps=SH1, qns_llcc=SH0, ebi=MC0+ACV).
    // Overridable via dadaddr=<IB> (0 disables).
    uint32_t ib = 0x3fffu;
    PE_parse_boot_argn("dadaddr", &ib, sizeof(ib));
    gDdrIb = ib;
    if (stage >= 2u && ib != 0u) {
        if (gCmdDb.open(kCmdDbPhys, kCmdDbSize, kIOMapCopybackCache) &&
            gRsc.open(kRscDrv2Phys, kRscDrv2Size, kIOMapInhibitCache)) {
            const uint32_t v = (1u << 30) | (1u << 29) | ((ib & 0x3fffu) << 14) | (ib & 0x3fffu);
            const uint32_t en = (1u << 30) | (1u << 29) | 1u;
            const bool sh1 = rpmhVoteBcm("SH1", en);
            const bool sh0 = rpmhVoteBcm("SH0", v);
            const bool mc0 = rpmhVoteBcm("MC0", v);
            const bool acv = rpmhVoteBcm("ACV", en);
            gDdrVoted = (mc0 ? 1u : 0u) | (sh0 ? 2u : 0u) | (acv ? 4u : 0u) | (sh1 ? 8u : 0u);
            __atomic_store_n(&gDdrCurIb, ib, __ATOMIC_RELEASE);
            printf("[dada-cpu] DDR BCM vote %#x (ib=%#x): SH1=%s SH0=%s MC0=%s ACV=%s\n",
                   v, ib, sh1 ? "ok" : "fail", sh0 ? "ok" : "fail", mc0 ? "ok" : "fail", acv ? "ok" : "fail");
        } else {
            printf("[dada-cpu] DDR BCM map failed\n");
        }
        (void)activateCpuLlccSlices();
    }

    // Install SM8750 PSCI C4 (0x04) inline retention idle hook unless disabled via dadapsci=0.
    uint32_t psciMode = 1u;
    PE_parse_boot_argn("dadapsci", &psciMode, sizeof(psciMode));
    if (psciMode != 0u && (&arm64_platform_idle_enter_hook) != nullptr &&
        arm64_platform_idle_enter_hook == nullptr) {
        arm64_platform_idle_enter_hook = dadaPsciRetentionIdle;
        printf("[dada-cpu] SM8750 PSCI C4 retention idle (0x04) enabled\n");
    }

    if (stage < 2u || gDomains == 0u) return;

    // K90-style smartphone per-cluster step-wise thermal + decoupled dual-cluster governor (25 ms cadence).
    host_cpu_load_info_data_t prev = {};
    mach_msg_type_number_t cnt = HOST_CPU_LOAD_INFO_COUNT;
    (void)host_statistics(host_priv_self(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&prev), &cnt);
    uint32_t mcHoldTicks = 0u;
    uint32_t scHoldTicks = 0u;
    uint32_t scSustainedTicks = 0u;
    uint32_t lightHoldTicks = 0u;
    uint32_t gpuHoldTicks = 0u;
    uint32_t ddrHighHoldTicks = 0u;
    uint32_t ddrMidHoldTicks = 0u;
    uint32_t thermCapLvl[2] = {
        gDomains >= 1u ? gDom[0].topSustained : 0u,
        gDomains >= 2u ? gDom[1].topSustained : 0u,
    };
    uint32_t coolTicks[2] = {0u, 0u};
    uint32_t hotTicks[2] = {0u, 0u};
    bool hardHot[2] = {false, false};
    uint32_t battCapState = 0u; // 0=normal, 1=>=46C cap, 2=>=49C cap

    for (;;) {
        if (!__atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE)) {
            applyDdrIb(0x0080u);
            sleepMs(250);
            continue;
        }
        sleepMs(15);
        if (!__atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE)) {
            applyDdrIb(0x0080u);
            continue;
        }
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
        const bool launchBoost = nowUs() < __atomic_load_n(&gLaunchBoostUntilUs, __ATOMIC_ACQUIRE);

        // Per-cluster high-performance smartphone thermal ceiling (SM8750 Oryon):
        //  - < 103C: step up 1 OPP / 50 ms (fast recovery to full 3532 / 4320 MHz)
        //  - >= 106C: step down 1 OPP / 100 ms (floor L14: ~3225 / 3955 MHz)
        //  - >= 110C: safety cap to L11 (~2745 / 3513 MHz) until < 104C
        const int32_t tDc[2] = {
            (&dada_tsens_c0_dc) ? __atomic_load_n(&dada_tsens_c0_dc, __ATOMIC_ACQUIRE) : 300,
            (&dada_tsens_c1_dc) ? __atomic_load_n(&dada_tsens_c1_dc, __ATOMIC_ACQUIRE) : 300,
        };
        for (uint32_t d = 0; d < 2u && d < gDomains; ++d) {
            const uint32_t hardFloor = (gDom[d].levels > 11u) ? 11u : 0u;
            const uint32_t stepFloor = (gDom[d].levels > 14u) ? 14u : hardFloor;
            if (tDc[d] >= 1100) {
                hardHot[d] = true;
                thermCapLvl[d] = hardFloor;
                hotTicks[d] = 0u;
                coolTicks[d] = 0u;
            } else if (hardHot[d]) {
                if (tDc[d] < 1040) hardHot[d] = false;
                else thermCapLvl[d] = hardFloor;
            } else if (tDc[d] >= 1060) {
                coolTicks[d] = 0u;
                if (++hotTicks[d] >= 4u) { // 100 ms step down
                    hotTicks[d] = 0u;
                    if (thermCapLvl[d] > stepFloor) --thermCapLvl[d];
                }
            } else if (tDc[d] < 1030) {
                hotTicks[d] = 0u;
                if (++coolTicks[d] >= 2u) { // 50 ms step up
                    coolTicks[d] = 0u;
                    if (thermCapLvl[d] < gDom[d].topSustained) ++thermCapLvl[d];
                }
            } else {
                hotTicks[d] = 0u;
                coolTicks[d] = 0u;
            }
        }

        // Battery/body thermal guardrail: >=46C (clear <44C) cap to 2745/3283M, >=49C (clear <47C) 1996/2438M.
        const int32_t battCc = (&dada_batt_temp_cc) ? __atomic_load_n(&dada_batt_temp_cc, __ATOMIC_ACQUIRE) : 3000;
        if (battCc >= 4900) battCapState = 2u;
        else if (battCapState == 2u && battCc < 4700) battCapState = 1u;
        if (battCapState == 0u && battCc >= 4600) battCapState = 1u;
        else if (battCapState == 1u && battCc < 4400) battCapState = 0u;

        // HyperOS 4.0 (OS4.0.4.0.XOCCNXM) SM8750 6+2 SoC scheduling + 5-tier dynamic LPDDR5X/LLCC BCM scaling:
        //  - Idle (<0.4 core): 537.6 / 844.8 MHz (HyperOS scaling_min_freq) + PSCI C4 + DDR 0x0100
        //  - Touch boost (100 ms): 960 / 844.8 MHz (HyperOS input_boost/scroll floor: never wakes Prime rail) + DDR 0x0180
        //  - Light foreground (0.4..0.9 core): 1344 / 1017.6 MHz (HyperOS hispeed / max_low_power_cluster) + DDR 0x0180
        //  - Launch pulse (160 ms) & Burst SC (>=0.9 core <150 ms): 2745 / 4089 MHz (HyperOS 0x1081/0x11A0 V/f knee cap)
        //  - Sustained SC (>=0.9 core >=150 ms): 2745 / 4320 MHz (full P-core for Geekbench/compile) + DDR 0x3fff
        //  - Multi-core (>1.8 cores): 3532 / 4320 MHz + 150 ms fast-decay hold + DDR 0x3fff
        //  - Moderate GPU (15-40%): 1996 / 2745 MHz + mid DDR 0x0800 (HyperOS bwmon 806/3187 MHz cap); >=40% -> DDR 0x3fff
        const uint32_t gpuBusy = (&dada_gpu_busy_permille)
            ? __atomic_load_n(&dada_gpu_busy_permille, __ATOMIC_ACQUIRE) : 0u;
        if (gpuBusy >= 350u && battCapState == 0u) {
            gpuHoldTicks = 8u; // 120 ms hold while GPU is under sustained load (>=35% busy)
        }
        uint32_t wantKhz0 = 537600u;
        uint32_t wantKhz1 = 844800u;
        if (busyCoresX10 > 18u) {
            mcHoldTicks = 10u;       // 150 ms fast-decay hold (HyperOS down_rate_limit_us=0 spirit)
            scHoldTicks = 4u;
            ddrHighHoldTicks = 20u;  // 300 ms peak DDR hold
        } else if (busyCoresX10 >= 9u) {
            if (scSustainedTicks < 100u) ++scSustainedTicks;
            scHoldTicks = 4u;        // 60 ms fast-decay hold
            if (scSustainedTicks >= 10u) {
                ddrHighHoldTicks = 16u; // sustained compute -> peak DDR
            } else {
                ddrMidHoldTicks = 10u;  // short burst -> mid DDR (806/3187 MHz)
            }
        } else {
            scSustainedTicks = 0u;
            if (busyCoresX10 >= 4u) {
                lightHoldTicks = 2u; // 30 ms light-load hold
            }
        }
        if (launchBoost) {
            ddrHighHoldTicks = 12u; // 180 ms peak DDR for instant App cold-start (HyperOS 0x1081)
        }
        if (gpuBusy >= 400u) {
            ddrHighHoldTicks = 20u;
        } else if (gpuBusy >= 150u) {
            ddrMidHoldTicks = 12u;
        }

        if (mcHoldTicks > 0u) {
            --mcHoldTicks;
            wantKhz0 = 3600000u;
            wantKhz1 = 4400000u;
        } else if (launchBoost) {
            // HyperOS 0x1081/0x1082/0x11A0 V/f energy-knee cap: 2745 / 4089 MHz (avoids 4.32 GHz voltage cliff).
            wantKhz0 = 2745000u;
            wantKhz1 = 4089000u;
        } else if (scHoldTicks > 0u) {
            --scHoldTicks;
            wantKhz0 = 2361000u;
            wantKhz1 = (scSustainedTicks >= 10u) ? 4400000u : 4089000u;
        } else if (gpuHoldTicks > 0u) {
            wantKhz0 = 1996000u;
            wantKhz1 = 2745000u;
        } else if (lightHoldTicks > 0u) {
            --lightHoldTicks;
            wantKhz0 = 1344000u;
            wantKhz1 = 1017600u;
        } else if (touchBoost) {
            // HyperOS restrained touch/scroll boost: Gold 960 MHz, Prime stays at idle 844.8 MHz.
            wantKhz0 = 960000u;
            wantKhz1 = 844800u;
        } else {
            wantKhz0 = 537600u;
            wantKhz1 = 844800u;
        }
        if (gpuHoldTicks > 0u) --gpuHoldTicks;

        // 5-tier Dynamic DDR/LLCC BCM scaling (HyperOS 350 / 806 / 1211 MHz LLCC tiers):
        if (ddrHighHoldTicks > 0u) {
            --ddrHighHoldTicks;
            applyDdrIb(gDdrIb);
        } else if (ddrMidHoldTicks > 0u) {
            --ddrMidHoldTicks;
            applyDdrIb(0x0800u);
        } else if (touchBoost || lightHoldTicks > 0u || gpuBusy >= 80u) {
            applyDdrIb(0x0180u);
        } else {
            applyDdrIb(0x0100u);
        }

        if (battCapState == 2u) {
            if (wantKhz0 > 2361000u) wantKhz0 = 2361000u;
            if (wantKhz1 > 2745000u) wantKhz1 = 2745000u;
        } else if (battCapState == 1u) {
            if (wantKhz0 > 3072000u) wantKhz0 = 3072000u;
            if (wantKhz1 > 3801000u) wantKhz1 = 3801000u;
        }

        IOLockLock(gScmiLock);
        if (__atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE)) {
            if (gDomains >= 1u) {
                uint32_t lvl0 = levelForKhz(gDom[0], wantKhz0);
                if (lvl0 > thermCapLvl[0]) lvl0 = thermCapLvl[0];
                setDomainLevelLocked(0u, lvl0);
            }
            if (gDomains >= 2u) {
                uint32_t lvl1 = levelForKhz(gDom[1], wantKhz1);
                if (lvl1 > thermCapLvl[1]) lvl1 = thermCapLvl[1];
                setDomainLevelLocked(1u, lvl1);
            }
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
    // HyperOS walt/input_boost_ms = 100 ms
    __atomic_store_n(&gInputBoostUntilUs, nowUs() + 100000ULL, __ATOMIC_RELEASE);
}

extern "C" void dada_cpu_launch_boost(uint32_t ms) {
    if (ms < 50u) ms = 50u;
    if (ms > 300u) ms = 300u;
    __atomic_store_n(&gLaunchBoostUntilUs, nowUs() + static_cast<uint64_t>(ms) * 1000ULL, __ATOMIC_RELEASE);
}

extern "C" bool dada_rpmh_vrm_enable(const char *name, uint32_t mv, uint32_t mode) {
    if (!name || !gCmdDb.va || !gRsc.va) return false;
    const uint32_t addr = rpmhAddress(name);
    if (!addr) return false;
    if (gScmiLock) IOLockLock(gScmiLock);
    const bool ok = rpmhWriteOne(addr + 0x00u, mv) &&
                    rpmhWriteOne(addr + 0x08u, mode) &&
                    rpmhWriteOne(addr + 0x04u, 1u);
    if (gScmiLock) IOLockUnlock(gScmiLock);
    return ok;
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
    int at = snprintf(out, capacity, "[dada-cpu] scmi=%#x ddr=%u(%#x) busy=%u%% chg=%u ret=%llu/%llu",
                      gScmiVersion, gDdrVoted, gDdrIb,
                      __atomic_load_n(&gLastBusyPct, __ATOMIC_RELAXED),
                      __atomic_load_n(&gGovChanges, __ATOMIC_RELAXED),
                      (unsigned long long)__atomic_load_n(&gPsciRetOk, __ATOMIC_RELAXED),
                      (unsigned long long)__atomic_load_n(&gPsciRetErr, __ATOMIC_RELAXED));
    for (uint32_t d = 0; d < gDomains && at > 0 && static_cast<size_t>(at) + 24u < capacity; ++d) {
        at += snprintf(out + at, capacity - static_cast<size_t>(at),
                       " d%u=L%u(%uM)", d, gDom[d].curLevel, gDom[d].curKhz / 1000u);
    }
    return at > 0 ? static_cast<size_t>(at) : 0u;
}
