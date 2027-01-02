// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) ADSP bring-up + PMIC_RTR_ADSP_APPS Xiaomi MCA (0x800a) Buck/PD Fast-Charge Driver.
// Hardware facts from out/dada-stock.dts:
//   - q6_adsp_dtb_region @ 0x9ed80000 (0x80000, PAS 36), adspslpi_region @ 0x9ee00000 (0x4580000, PAS 1)
//   - SMEM @ 0x81d00000 (0x200000), TCSR mutex 3 @ 0x1f43000, IPCC @ 0x406000 (LPASS client=3, AOP client=0)
//   - AOSS QMP @ 0xc300000 (0x400), CMD-DB @ 0x81c60000 (0x20000), APPS RSC DRV2 @ 0x16520000 (0x10000)
//   - Firmware: modem_a/image/adsp_dtb.mdt + adsp.mdt (split .bNN) via ShengUfs + FatVolume.
//   - Xiaomi MCA-over-GLINK: channel "PMIC_RTR_ADSP_APPS", owner 0x800a, type 1 req/rsp, op 1=read 2=write.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern volatile int32_t native_charger_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_legacy_panel_off __attribute__((weak_import));
bool dada_usb_is_plugged(void) __attribute__((weak_import));
void dada_adsp_charger_probe(void);
void dada_adsp_audio_set_callbacks(void (*on_state)(int up), void (*on_rx)(const uint8_t *data, uint32_t len));
int dada_adsp_audio_send(const void *data, uint32_t len);
int dada_adsp_audio_is_up(void);
void dada_adsp_audio_poll(void);

#include "FatVolume.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomQrtr.h"
#include "QcomRpmh.h"
#include "QcomServReg.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Sm8750Scm.h"
}

namespace {

constexpr uint64_t kSmemPhys       = 0x81d00000ULL;
constexpr uint32_t kSmemSize       = 0x00200000u;
constexpr uint64_t kTcsrMutex3Phys = 0x01f43000ULL;
constexpr uint64_t kIpccPhys       = 0x00406000ULL;
constexpr uint64_t kAossQmpPhys    = 0x0c300000ULL;
constexpr uint64_t kCmdDbPhys      = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize      = 0x00020000u;
constexpr uint64_t kRscDrv2Phys    = 0x16520000ULL;
constexpr uint32_t kRscDrv2Size    = 0x00010000u;

constexpr uint64_t kDtbBase        = 0x9ed80000ULL;
constexpr uint64_t kDtbSize        = 0x00080000ULL;
constexpr uint64_t kAdspBase       = 0x9ee00000ULL;
constexpr uint64_t kAdspSize       = 0x04580000ULL;

constexpr uint32_t kPasAdsp        = 1u;
constexpr uint32_t kPasDtb         = 36u;
constexpr uint16_t kRemotePid      = 2u;  // ADSP / LPASS
constexpr uint16_t kItemSmp2pIn    = 443u;
constexpr uint16_t kItemSmp2pOut   = 429u;
constexpr uint16_t kItemCrash      = 423u;
constexpr uint16_t kItemGlinkDesc  = 478u;
constexpr uint16_t kItemGlinkTx    = 479u;
constexpr uint16_t kItemGlinkRx    = 480u;
constexpr uint32_t kGlinkFifoBytes = 0x4000u;

constexpr uint32_t kIpccSend       = 0x0cu;
constexpr uint32_t kIpccRecvEnable = 0x14u;
constexpr uint32_t kClientAop      = 0u;
constexpr uint32_t kClientLpass    = 3u;
constexpr uint32_t kSigGlinkQmp    = 0u;
constexpr uint32_t kSigSmp2p       = 2u;
static inline uint32_t ipccId(uint32_t c, uint32_t s) { return (c << 16) | (s & 0xffffu); }

constexpr uint32_t kSmp2pFatal     = 1u << 0;
constexpr uint32_t kSmp2pReady     = 1u << 1;
constexpr uint32_t kSmp2pHandover  = 1u << 2;

// Xiaomi MCA-over-GLINK protocol (owner 0x800a on PMIC_RTR_ADSP_APPS)
constexpr uint32_t kMcaOwner        = 0x800au;
constexpr uint32_t kMcaOwnerPan     = 0x800cu; // USB-C port notifications (must ACK within 13s)
constexpr uint32_t kMcaTypeReq      = 1u;
constexpr uint32_t kMcaTypeNotify   = 2u;
constexpr uint32_t kMcaOpRead       = 1u;
constexpr uint32_t kMcaOpWrite      = 2u;
constexpr uint32_t kMcaPanWrite     = 0x15u;
constexpr uint32_t kMcaPanNotify    = 0x16u;
constexpr uint32_t kMcaPanEnable    = 0x10u;
constexpr uint32_t kMcaPanAck       = 0x11u;

constexpr uint32_t kPropChgStatus   = 0x2001u;
constexpr uint32_t kPropEnableChg   = 0x2003u;
constexpr uint32_t kPropChgCurrMa   = 0x2005u;
constexpr uint32_t kPropTermCurrMa  = 0x2006u;
constexpr uint32_t kPropTermVoltMv  = 0x2007u;
constexpr uint32_t kPropIclMa       = 0x2008u;
constexpr uint32_t kPropQcVoltMv    = 0x2011u;
constexpr uint32_t kPropInputSusp   = 0x2019u;
constexpr uint32_t kPropOtgCfg      = 0x201au;
constexpr uint32_t kPropCidCfg      = 0x201bu;
constexpr uint32_t kPropCpState     = 0x201cu;
constexpr uint32_t kPropAiclStatus  = 0x2029u;
constexpr uint32_t kPropUsbOnline   = 0x20001u;
constexpr uint32_t kPropBusVoltUv   = 0x20002u;
constexpr uint32_t kPropBusCurrUa   = 0x20004u;
constexpr uint32_t kPropUsbRealType = 0x2000cu;
constexpr uint32_t kPropPdos        = 0x21011u;
constexpr uint32_t kPropSelectPps   = 0x21017u;
constexpr uint32_t kPropFixedPdMv   = 0x21018u;

struct MmioWin {
    IOMemoryMap *map = nullptr;
    vm_offset_t va = 0;
    bool open(uint64_t phys, uint64_t size, IOOptionBits mode = kIOMapInhibitCache) {
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
        map = mem ? mem->map(kIOMapAnywhere | mode) : nullptr;
        if (mem) mem->release();
        if (!map || !map->getVirtualAddress()) {
            if (map) { map->release(); map = nullptr; }
            return false;
        }
        va = map->getVirtualAddress();
        return true;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = 0;
    }
};

static inline uint32_t rd32(vm_offset_t a) { return *reinterpret_cast<volatile uint32_t *>(a); }
static inline void wr32(vm_offset_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(a) = v; }

static uint64_t nowUsFn(void *) {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000ULL;
}
static uint64_t nowMs() { return nowUsFn(nullptr) / 1000ULL; }
static void sleepUsFn(void *, uint32_t us) {
    if (us >= 1000u) IOSleep(us / 1000u);
    else IODelay(us);
}

static int smcInstruction(void *, uint64_t r[8]) {
    register uint64_t x0 __asm__("x0") = r[0];
    register uint64_t x1 __asm__("x1") = r[1];
    register uint64_t x2 __asm__("x2") = r[2];
    register uint64_t x3 __asm__("x3") = r[3];
    register uint64_t x4 __asm__("x4") = r[4];
    register uint64_t x5 __asm__("x5") = r[5];
    register uint64_t x6 __asm__("x6") = r[6];
    register uint64_t x7 __asm__("x7") = r[7];
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :
                     : "memory");
    r[0] = x0; r[1] = x1; r[2] = x2; r[3] = x3;
    r[4] = x4; r[5] = x5; r[6] = x6; r[7] = x7;
    return 0;
}

static void copyOut(volatile uint8_t *to, const uint8_t *from, size_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) { *to++ = *from++; --n; }
    for (; n >= 8u; n -= 8u, to += 8u, from += 8u) {
        uint64_t v = 0;
        memcpy(&v, from, 8u);
        *reinterpret_cast<volatile uint64_t *>(to) = v;
    }
    while (n--) *to++ = *from++;
}

static void zeroOut(volatile uint8_t *to, size_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7u)) { *to++ = 0u; --n; }
    for (; n >= 8u; n -= 8u, to += 8u) *reinterpret_cast<volatile uint64_t *>(to) = 0ULL;
    while (n--) *to++ = 0u;
}

static void cleanDcache(const void *addr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(addr) & ~uintptr_t(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
    while (p < end) {
        __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

// ---- Read-only FAT16 firmware reader on modem_a / modem_b ----
struct ModemFat {
    uint32_t lun = 0;
    uint64_t first = 0;
    uint64_t cached = UINT64_MAX;
    uint8_t block[4096] = {};
    FatVolume vol = {};
    bool mounted = false;
};

static int modemFatRead(void *ctx, uint64_t offset, void *to, size_t length) {
    auto *m = static_cast<ModemFat *>(ctx);
    auto *out = static_cast<uint8_t *>(to);
    while (length > 0) {
        const uint64_t lba = offset / 4096u;
        const size_t within = size_t(offset % 4096u);
        if (!within && length >= 4096u) {
            const uint32_t n = (length / 4096u > 256u) ? 256u : uint32_t(length / 4096u);
            if (!native_ufs_part_read(m->lun, m->first + lba, n, out)) return EIO;
            out += size_t(n) * 4096u;
            offset += uint64_t(n) * 4096u;
            length -= size_t(n) * 4096u;
            continue;
        }
        if (m->cached != lba) {
            m->cached = UINT64_MAX;
            if (!native_ufs_part_read(m->lun, m->first + lba, 1u, m->block)) return EIO;
            m->cached = lba;
        }
        const size_t take = (4096u - within < length) ? (4096u - within) : length;
        memcpy(out, m->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

static bool mountModemFat(ModemFat *m) {
    if (m->mounted) return true;
    const char *parts[2] = { "modem_a", "modem_b" };
    for (int i = 0; i < 2; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(parts[i], &m->lun, &m->first, &blocks)) continue;
        m->cached = UINT64_MAX;
        if (fat_mount_prefix(&m->vol, blocks * 4096u, modemFatRead, m) == 0) {
            m->mounted = true;
            printf("[dada-adsp-chg] mounted %s (LUN %u, %llu blocks)\n",
                   parts[i], m->lun, static_cast<unsigned long long>(blocks));
            return true;
        }
    }
    return false;
}

struct SplitFw {
    ModemFat *fat = nullptr;
    char prefix[32] = {};
    uint8_t *mdtBuf = nullptr;
    size_t mdtLen = 0;
    QcomMdtSplit split = {};
    QcomMdtImage mdt = {};
};

static int readSplitPiece(void *ctx, unsigned piece, uint64_t offset, void *to, size_t length) {
    auto *fw = static_cast<SplitFw *>(ctx);
    if (piece == 0u) {
        if (offset + length > fw->mdtLen) return EIO;
        memcpy(to, fw->mdtBuf + offset, length);
        return 0;
    }
    char path[64];
    snprintf(path, sizeof(path), "image/%s.b%02u", fw->prefix, piece);
    FatFile f = {};
    if (fat_open(&fw->fat->vol, path, &f) != 0) return ENOENT;
    return fat_read(&fw->fat->vol, &f, offset, to, length);
}

static int readSplitAdapter(void *ctx, uint64_t offset, void *to, size_t length) {
    auto *fw = static_cast<SplitFw *>(ctx);
    return qcom_mdt_split_read(&fw->split, readSplitPiece, fw, offset, to, length);
}

static bool openSplitFw(ModemFat *fat, const char *name, SplitFw *fw) {
    memset(fw, 0, sizeof(*fw));
    fw->fat = fat;
    strlcpy(fw->prefix, name, sizeof(fw->prefix));
    char path[64];
    snprintf(path, sizeof(path), "image/%s.mdt", name);
    FatFile f = {};
    if (fat_open(&fat->vol, path, &f) != 0 || f.size == 0 || f.size > 262144u) {
        printf("[dada-adsp-chg] failed to open %s (size=%u)\n", path, f.size);
        return false;
    }
    fw->mdtLen = f.size;
    fw->mdtBuf = static_cast<uint8_t *>(IOMallocData(fw->mdtLen));
    if (!fw->mdtBuf) return false;
    if (fat_read(&fat->vol, &f, 0, fw->mdtBuf, fw->mdtLen) != 0) {
        IOFreeData(fw->mdtBuf, fw->mdtLen);
        fw->mdtBuf = nullptr;
        return false;
    }
    if (qcom_mdt_split(&fw->split, fw->mdtBuf, fw->mdtLen) != 0 ||
        qcom_mdt_parse(&fw->mdt, fw->split.size, readSplitAdapter, fw) != 0) {
        IOFreeData(fw->mdtBuf, fw->mdtLen);
        fw->mdtBuf = nullptr;
        return false;
    }
    return true;
}

static void closeSplitFw(SplitFw *fw) {
    if (fw->mdtBuf) {
        IOFreeData(fw->mdtBuf, fw->mdtLen);
        fw->mdtBuf = nullptr;
    }
}

// ---- Global ADSP & MCA state ----
static MmioWin gSmemW, gMutexW, gIpccW, gAossW, gCmdDbW, gRscW;
static QcomSmem gSmem = {};
static QcomSmemPartition gPart = {};
static QcomSmp2p gP2p = {};
static QcomQmp gQmp = {};
static QcomGlink gGlink = {};
static IOLock *gGlinkLock = nullptr;
static QcomGlinkChannel *gPmicCh = nullptr;
static QcomGlinkChannel *gIpcrtrCh = nullptr;
static QcomGlinkChannel *gAudioCh = nullptr;
static struct qrtr_state gQrtr = {};
static Sm8750Scm gScm = {};
static QcomRpmhResource gLcx = {}, gLmx = {};
static bool gProxyVoted = false;
static bool gHandedOver = false;
static volatile uint32_t gProbeStarted = 0;

static uint8_t gGlinkStorage[16u * 512u];
static uint8_t gIpcrtrStorage[8u * 4096u];
static uint8_t gAudioStorage[8u * 4096u];
static volatile bool gPmicUp = false;
static volatile bool gIpcrtrUp = false;
static volatile bool gAudioUp = false;
static void (*volatile gAudioStateCb)(int up) = nullptr;
static void (*volatile gAudioRxCb)(const uint8_t *data, uint32_t len) = nullptr;
static bool gIpcrtrAnnounced = false;
static volatile bool gNotifyPending = false;
static uint32_t gLastSlaveVal = 0u;
static uint32_t gServregReqs = 0u;
static uint32_t gQrtrRxCount = 0u;
static uint32_t gQrtrLastHellos = 0u;
static bool gServregNotifReg = false;
static uint16_t gServregNotifTxn = 1u;
static int gQmpState = -99;
static int gQmpSendRc = -99;
static bool gQmpAcked = false;
static uint32_t gPanPendingMask = 0u;
constexpr uint32_t kServregNotifPort = 2u;
static bool gPanEnabled = false;
static bool gBoardCfgDone = false;
static uint32_t gPanAcks = 0u;
static volatile int32_t gAdspStage = 0;
static volatile int32_t gAdspErr = 0;
constexpr uint32_t kServregLocalPort = 1u;

static void reportFailAndExit(int32_t stage, int32_t err, const char *msg) {
    gAdspStage = stage;
    gAdspErr = err;
    for (int i = 0; i < 6; ++i) {
        printf("[dada-adsp-chg] FAIL stage=%d err=%d (%s)\n", stage, err, msg);
        IOSleep(10000);
    }
}

struct McaState {
    uint32_t seq = 1u;
    bool waitValid = false;
    uint32_t waitProp = 0u;
    uint32_t waitSeq = 0u;
    bool rspReady = false;
    int32_t rspResult = -1;
    uint8_t rspData[256] = {};
    uint32_t rspLen = 0u;

    // Telemetry
    uint32_t usbOnline = 0u;
    uint32_t busVoltUv = 0u;
    int32_t busCurrUa = 0;
    uint32_t usbRealType = 0u;
    uint32_t chgStatus = 0u;
    uint32_t aiclMa = 0u;
    uint32_t failLogCount = 0u;
    bool has9vPdo = false;
    bool has9vPps = false;
    uint32_t pdo9vMa = 0u;
    uint32_t pps9vMa = 0u;
    uint32_t appliedIcl = 0u;
    uint32_t appliedFcc = 0u;
    uint32_t req9vTries = 0u;
    uint32_t pdShift = 0u; // 0 = OS3 (PDOS=0x21011, PPS=0x21017, FIXED=0x21018), 1 = OS2 (+1)
};
static McaState gMca;

static void kickAop(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gIpccW.va + kIpccSend, ipccId(kClientAop, kSigGlinkQmp));
}
static void kickSmp2p(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gIpccW.va + kIpccSend, ipccId(kClientLpass, kSigSmp2p));
}
static void kickGlink(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gIpccW.va + kIpccSend, ipccId(kClientLpass, kSigGlinkQmp));
}

static bool tcsrLock() {
    for (int i = 0; i < 10000; ++i) {
        wr32(gMutexW.va, 1u);
        __asm__ volatile("dsb sy" ::: "memory");
        if (rd32(gMutexW.va) == 1u) return true;
        IODelay(10);
    }
    return false;
}
static void tcsrUnlock() {
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gMutexW.va, 0u);
    __asm__ volatile("dsb sy" ::: "memory");
}

static volatile uint8_t *smemItem(uint16_t id, uint32_t *sizeOut) {
    uint32_t off = 0, sz = 0;
    if (qcom_smem_find(&gSmem, &gPart, id, &off, &sz) != QcomSmemOk) return nullptr;
    if (sizeOut) *sizeOut = sz;
    return gSmem.base + off;
}

static int smemAlloc(uint16_t id, uint32_t bytes) {
    if (!tcsrLock()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, id, bytes);
    tcsrUnlock();
    return (rc == QcomSmemOk || rc == QcomSmemExists) ? 0 : rc;
}

static bool rpmhVoteRails(uint32_t lcxLvl, uint32_t lmxLvl) {
    if (!gLcx.address || !gLmx.address) return false;
    const QcomRscLayout l = qcom_rsc_layout(qcom_sdx70_rsc_drv_id(rd32(gRscW.va)));
    const uint32_t addrs[2] = { gLcx.address, gLmx.address };
    const uint32_t vals[2] = { lcxLvl, lmxLvl };
    QcomRpmhWrite w[24];
    // Use TCS 1 (TCS 0 is used by DadaCpuFreq, TCS 2 by DadaBaseband).
    constexpr uint32_t kTcs = 1u;
    const uint32_t tcsBit = 1u << kTcs;
    const unsigned nw = qcom_rpmh_active_request(&l, kTcs, addrs, vals, 2u, w, 24u);
    if (!nw) return false;
    const vm_offset_t tcsBase = gRscW.va + QCOM_SDX70_RSC_TCS_OFFSET;
    const uint32_t en = rd32(tcsBase);
    if (en & tcsBit) {
        wr32(tcsBase, en & ~tcsBit);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    const uint32_t base = l.tcs_stride * kTcs;
    for (int i = 0; i < 2000 && !(rd32(tcsBase + base + l.status) & 1u); ++i) IODelay(50);
    for (unsigned i = 0; i < nw; ++i) {
        wr32(tcsBase + w[i].offset, w[i].value);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool done = false;
    for (int i = 0; i < 2000; ++i) {
        if ((rd32(tcsBase + l.irq_status) & tcsBit) != 0u) { done = true; break; }
        if ((rd32(tcsBase + base + l.status) & 1u) != 0u) { done = true; break; }
        IODelay(50);
    }
    const unsigned nf = qcom_rpmh_finish(&l, kTcs, w, 24u);
    for (unsigned i = 0; i < nf; ++i) {
        wr32(tcsBase + w[i].offset, w[i].value);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    return done;
}

static bool bootPasImage(SplitFw *fw, const char *name, uint32_t pasId, uint64_t base, uint64_t size) {
    const uint64_t span = qcom_mdt_span(&fw->mdt);
    if (!span || span > size) {
        printf("[dada-adsp-chg] %s span %#llx exceeds %#llx\n", name,
               static_cast<unsigned long long>(span), static_cast<unsigned long long>(size));
        return false;
    }
    const uint64_t metaSize = qcom_mdt_metadata_size(&fw->mdt);
    const uint64_t allocSz = (metaSize + 4095ULL) & ~4095ULL;
    IOBufferMemoryDescriptor *metaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, allocSz, 0xfffffffffffff000ULL);
    if (!metaDesc || metaDesc->prepare() != kIOReturnSuccess) {
        if (metaDesc) metaDesc->release();
        return false;
    }
    uint8_t *metaPtr = static_cast<uint8_t *>(metaDesc->getBytesNoCopy());
    const uint64_t metaPhys = metaDesc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    if (qcom_mdt_metadata(&fw->mdt, readSplitAdapter, fw, metaPtr, allocSz) != 0) {
        metaDesc->complete(); metaDesc->release();
        return false;
    }
    cleanDcache(metaPtr, allocSz);

    Sm8750SmcResult r = {};
    Sm8750ScmStatus st = Sm8750ScmPasInitImage(&gScm, pasId, metaPhys, &r);
    if (st != Sm8750ScmOk) {
        printf("[dada-adsp-chg] %s PAS %u init_image fail st=%d x0=%#llx x1=%#llx\n",
               name, pasId, int(st), static_cast<unsigned long long>(r.x0), static_cast<unsigned long long>(r.x1));
        metaDesc->complete(); metaDesc->release();
        return false;
    }
    if (fw->mdt.relocatable) {
        st = Sm8750ScmPasMemSetup(&gScm, pasId, base, span, &r);
        if (st != Sm8750ScmOk) {
            printf("[dada-adsp-chg] %s PAS %u mem_setup fail st=%d x0=%#llx\n",
                   name, pasId, int(st), static_cast<unsigned long long>(r.x0));
            metaDesc->complete(); metaDesc->release();
            return false;
        }
    }

    MmioWin carve = {};
    if (!carve.open(base, size, kIOMapWriteCombineCache)) {
        metaDesc->complete(); metaDesc->release();
        return false;
    }
    uint8_t *chunk = static_cast<uint8_t *>(IOMallocData(65536u));
    bool segOk = (chunk != nullptr);
    for (unsigned i = 0; segOk && i < fw->mdt.count; ++i) {
        const auto &seg = fw->mdt.segment[i];
        if (!seg.load) continue;
        uint64_t off = 0;
        if (qcom_mdt_place(&fw->mdt, i, base, size, &off) != 0) { segOk = false; break; }
        volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(carve.va + off);
        uint64_t rem = seg.file_size, foff = seg.file_offset;
        while (rem > 0) {
            const size_t take = rem > 65536u ? 65536u : size_t(rem);
            if (readSplitAdapter(fw, foff, chunk, take) != 0) { segOk = false; break; }
            copyOut(dst, chunk, take);
            dst += take; foff += take; rem -= take;
        }
        if (segOk && seg.memory_size > seg.file_size) {
            zeroOut(dst, size_t(seg.memory_size - seg.file_size));
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (chunk) IOFreeData(chunk, 65536u);
    carve.close();
    if (!segOk) {
        printf("[dada-adsp-chg] %s segment copy failed\n", name);
        metaDesc->complete(); metaDesc->release();
        return false;
    }

    for (int attempt = 0; attempt < 5; ++attempt) {
        st = Sm8750ScmPasAuthAndReset(&gScm, pasId, &r);
        if (st == Sm8750ScmOk) break;
        printf("[dada-adsp-chg] %s PAS %u auth_and_reset retry %d st=%d x0=%#llx x1=%#llx\n",
               name, pasId, attempt + 1, int(st), static_cast<unsigned long long>(r.x0), static_cast<unsigned long long>(r.x1));
        IOSleep(150);
    }
    metaDesc->complete();
    metaDesc->release();
    if (st != Sm8750ScmOk) {
        printf("[dada-adsp-chg] %s PAS %u auth_and_reset fail st=%d x0=%#llx x1=%#llx\n",
               name, pasId, int(st), static_cast<unsigned long long>(r.x0), static_cast<unsigned long long>(r.x1));
        return false;
    }
    printf("[dada-adsp-chg] %s PAS %u booted (%u segs, span=%#llx)\n",
           name, pasId, fw->mdt.count, static_cast<unsigned long long>(span));
    return true;
}

static int qrtrSendCb(void *, uint32_t, uint32_t, uint32_t, const void *data, uint32_t length) {
    if (!gIpcrtrUp || !gIpcrtrCh) return QRTR_SEND_ERR;
    const int rc = qcom_glink_send(&gGlink, gIpcrtrCh, data, length);
    if (rc == QcomGlinkOk) return 0;
    return (rc == QcomGlinkAgain) ? QRTR_SEND_LINK_BUSY : QRTR_SEND_ERR;
}

static uint32_t gQrtrSrvLogged = 0u;
static void qrtrServerCb(void *, uint32_t svc, uint32_t inst, uint32_t node, uint32_t port) {
    if (gQrtrSrvLogged < 12u) {
        ++gQrtrSrvLogged;
        printf("[dada-adsp-chg] qrtr srv svc=%#x inst=%#x node=%u port=%u\n", svc, inst, node, port);
    }
    // Register servreg notifier listener (0x42, ADSP instance 74) for msm/adsp/charger_pd.
    if (!gServregNotifReg && svc == 0x42u && (inst >> 8) == 74u) {
        static const char kDom[] = "msm/adsp/charger_pd";
        uint8_t msg[64] = {};
        uint32_t at = 7u;
        const uint8_t en = 1u;
        const uint16_t txn = gServregNotifTxn++;
        msg[0] = 0x00u; msg[1] = uint8_t(txn); msg[2] = uint8_t(txn >> 8);
        msg[3] = 0x20u; msg[4] = 0x00u;
        (void)qcom_servreg_tlv_put(msg, sizeof(msg), &at, 0x01u, &en, 1u);
        (void)qcom_servreg_tlv_put(msg, sizeof(msg), &at, 0x02u, kDom, uint32_t(sizeof(kDom) - 1u));
        msg[5] = uint8_t(at - 7u); msg[6] = uint8_t((at - 7u) >> 8);
        if (qrtr_send_data(&gQrtr, kServregNotifPort, node, port, msg, at) == 0) {
            gServregNotifReg = true;
            printf("[dada-adsp-chg] servreg(0x42) listener registered at %u:%u\n", node, port);
        }
    }
}

static void qrtrLookupCb(void *, uint32_t service, uint32_t, uint32_t node) {
    if (service == 0u || service == QCOM_SERVREG_SERVICE) {
        (void)qrtr_send_new_server(&gQrtr, node, QCOM_SERVREG_SERVICE,
                                   QCOM_SERVREG_VERSION, QCOM_SERVREG_INSTANCE, kServregLocalPort);
    }
    (void)qrtr_send_new_server(&gQrtr, node, 0u, 0u, 0u, 0u);
}

static int serveAdspServreg(const uint8_t *req, uint32_t reqLen, uint8_t *out, uint32_t cap, uint32_t *outLen) {
    if (!req || !out || !outLen || reqLen < 7u || cap < 32u || req[0] != 0x00u) return 0;
    const uint32_t msg = uint32_t(req[3]) | (uint32_t(req[4]) << 8);
    memcpy(out, req, 7u);
    out[0] = 0x02u;
    uint32_t at = 7u;
    if (msg != QCOM_SERVREG_GET_DOMAIN_LIST) {
        const uint8_t err[4] = { 1u, 0u, 57u, 0u };
        if (qcom_servreg_tlv_put(out, cap, &at, 0x02u, err, 4u)) return 0;
        out[5] = uint8_t(at - 7u); out[6] = uint8_t((at - 7u) >> 8);
        *outLen = at;
        return 1;
    }
    uint32_t nameLen = 0u;
    const uint8_t *name = qcom_servreg_tlv(req, reqLen, 0x01u, &nameLen);
    static const struct { const char *svc; const char *dom; uint32_t inst; } kMap[] = {
        { "tms/servreg",     "msm/adsp/root_pd",    74u },
        { "tms/servreg",     "msm/adsp/charger_pd", 74u },
        { "tms/servreg",     "msm/adsp/audio_pd",   74u },
        { "tms/servreg",     "msm/adsp/sensor_pd",  74u },
        { "avs/audio",       "msm/adsp/audio_pd",   74u },
        { "avtimer/avtimer", "msm/adsp/audio_pd",   74u },
    };
    uint8_t listBuf[256];
    uint32_t listAt = 1u;
    uint8_t count = 0u;
    if (name && nameLen > 0u && nameLen < 128u) {
        for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); ++i) {
            const size_t slen = strlen(kMap[i].svc);
            const bool match = (nameLen == slen && memcmp(name, kMap[i].svc, slen) == 0) ||
                               (nameLen == slen + 1u && name[slen] == 0 && memcmp(name, kMap[i].svc, slen) == 0);
            if (!match) continue;
            const uint32_t dlen = uint32_t(strlen(kMap[i].dom));
            if (listAt + 1u + dlen + 9u > sizeof(listBuf)) break;
            listBuf[listAt++] = uint8_t(dlen);
            memcpy(listBuf + listAt, kMap[i].dom, dlen);
            listAt += dlen;
            const uint32_t inst = kMap[i].inst;
            listBuf[listAt++] = uint8_t(inst);
            listBuf[listAt++] = uint8_t(inst >> 8);
            listBuf[listAt++] = uint8_t(inst >> 16);
            listBuf[listAt++] = uint8_t(inst >> 24);
            listBuf[listAt++] = 0u;
            listBuf[listAt++] = 0u; listBuf[listAt++] = 0u; listBuf[listAt++] = 0u; listBuf[listAt++] = 0u;
            ++count;
        }
    }
    listBuf[0] = count;
    const uint8_t ok[4] = { 0u, 0u, 0u, 0u };
    const uint8_t total[2] = { count, 0u };
    const uint8_t rev[2] = { 1u, 0u };
    if (qcom_servreg_tlv_put(out, cap, &at, 0x02u, ok, 4u) ||
        qcom_servreg_tlv_put(out, cap, &at, 0x10u, total, 2u) ||
        qcom_servreg_tlv_put(out, cap, &at, 0x11u, rev, 2u) ||
        qcom_servreg_tlv_put(out, cap, &at, 0x12u, listBuf, listAt)) {
        return 0;
    }
    out[5] = uint8_t(at - 7u); out[6] = uint8_t((at - 7u) >> 8);
    *outLen = at;
    return 1;
}

static void qrtrDataCb(void *, uint32_t dstPort, uint32_t srcNode, uint32_t srcPort, const void *body, uint32_t length) {
    if (dstPort == kServregNotifPort) {
        const auto *b = static_cast<const uint8_t *>(body);
        if (b && length >= 7u && b[0] == 0x04u) {
            const uint16_t mid = uint16_t(b[3]) | (uint16_t(b[4]) << 8);
            if (mid == 0x22u) {
                uint32_t tlen = 0u;
                const uint8_t *indT = qcom_servreg_tlv(b, length, 0x03u, &tlen);
                if (indT && tlen >= 2u) {
                    static const char kDom[] = "msm/adsp/charger_pd";
                    uint8_t ack[64] = {};
                    uint32_t at = 7u;
                    const uint16_t txn = gServregNotifTxn++;
                    ack[0] = 0x00u; ack[1] = uint8_t(txn); ack[2] = uint8_t(txn >> 8);
                    ack[3] = 0x23u; ack[4] = 0x00u;
                    (void)qcom_servreg_tlv_put(ack, sizeof(ack), &at, 0x01u, kDom, uint32_t(sizeof(kDom) - 1u));
                    (void)qcom_servreg_tlv_put(ack, sizeof(ack), &at, 0x02u, indT, 2u);
                    ack[5] = uint8_t(at - 7u); ack[6] = uint8_t((at - 7u) >> 8);
                    (void)qrtr_send_data(&gQrtr, kServregNotifPort, srcNode, srcPort, ack, at);
                }
            }
        }
        return;
    }
    if (dstPort != kServregLocalPort) return;
    static uint8_t rsp[512];
    uint32_t rspLen = 0u;
    if (serveAdspServreg(static_cast<const uint8_t *>(body), length, rsp, sizeof(rsp), &rspLen)) {
        ++gServregReqs;
        (void)qrtr_send_data(&gQrtr, kServregLocalPort, srcNode, srcPort, rsp, rspLen);
    }
}

static void ipcrtrStateCb(void *, QcomGlinkChannel *, int up) {
    gIpcrtrUp = (up != 0);
    if (!up) {
        gIpcrtrAnnounced = false;
    }
    printf("[dada-adsp-chg] IPCRTR channel %s\n", up ? "UP" : "DOWN");
}

static void ipcrtrRxCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    if (data && len) {
        ++gQrtrRxCount;
        qrtr_receive(&gQrtr, data, len);
    }
}

static void pumpIpcrtrInit() {
    if (!gIpcrtrUp || !gIpcrtrCh) return;
    // Re-announce servreg(0x40) whenever ADSP sends a HELLO (matching PianoPower/QcomQrtr.c).
    if (gQrtr.hellos != gQrtrLastHellos) {
        gIpcrtrAnnounced = false;
    }
    if (gIpcrtrAnnounced) return;
    bool hasIntent = false;
    for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k) {
        if (gIpcrtrCh->remote[k].valid && !gIpcrtrCh->remote[k].busy && gIpcrtrCh->remote[k].size >= 64u) {
            hasIntent = true;
            break;
        }
    }
    if (!hasIntent) {
        static const uint8_t dummy[1] = {0};
        (void)qcom_glink_send(&gGlink, gIpcrtrCh, dummy, 64u);
        return;
    }
    // Never call qrtr_init() here (that would wipe ADSP's already-received HELLO).
    if (!gQrtr.hello_sent) {
        uint8_t hello[QRTR_CTRL_LEN] = {};
        hello[0] = QRTR_TYPE_HELLO;
        if (qrtr_send(&gQrtr, QRTR_NODE_BCAST, QRTR_PORT_CTRL, QRTR_TYPE_HELLO, hello, sizeof(hello)) == 0) {
            gQrtr.hello_sent = 1u;
        }
    }
    (void)qrtr_flush_hello_reply(&gQrtr);
    const uint32_t dstNode = gQrtr.remote_node_known ? gQrtr.remote_node : QRTR_NODE_BCAST;
    const int rc = qrtr_send_new_server(&gQrtr, dstNode, QCOM_SERVREG_SERVICE,
                                        QCOM_SERVREG_VERSION, QCOM_SERVREG_INSTANCE, kServregLocalPort);
    if (rc == 0) {
        gIpcrtrAnnounced = true;
        gQrtrLastHellos = gQrtr.hellos;
        printf("[dada-adsp-chg] IPCRTR QRTR HELLO + servreg(0x40) announced (dst=%u hellos=%u qrx=%u)\n",
               dstNode, gQrtr.hellos, gQrtrRxCount);
    }
}

static void glinkStateCb(void *, QcomGlinkChannel *, int up) {
    gPmicUp = (up != 0);
    if (!up) {
        gPanEnabled = false;
        gBoardCfgDone = false;
        gPanPendingMask = 0u;
    }
    printf("[dada-adsp-chg] PMIC_RTR_ADSP_APPS channel %s\n", up ? "UP" : "DOWN");
}

static void glinkRxCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    if (!data || len < 12u) return;
    uint32_t hdr[6] = {};
    memcpy(hdr, data, len >= 24u ? 24u : len);
    if (hdr[0] == kMcaOwnerPan) {
        const uint32_t op = hdr[2] & 0xffffu;
        if (op == kMcaPanNotify && len >= 16u) {
            const uint32_t port = data[12];
            if (port < 3u) gPanPendingMask |= (1u << port);
            gNotifyPending = true;
        }
        return;
    }
    if (hdr[0] != kMcaOwner) return;
    if (hdr[1] == kMcaTypeNotify) {
        gNotifyPending = true;
        return;
    }
    if (hdr[1] == kMcaTypeReq && len >= 24u && gMca.waitValid &&
        hdr[3] == gMca.waitProp && hdr[5] == gMca.waitSeq) {
        gMca.rspResult = int32_t(hdr[4]);
        const uint32_t payloadLen = (len > 24u) ? ((len - 24u > 256u) ? 256u : (len - 24u)) : 0u;
        if (payloadLen) memcpy(gMca.rspData, data + 24u, payloadLen);
        gMca.rspLen = payloadLen;
        gMca.rspReady = true;
    }
}

static void serviceGlinkOnce();

static void sendPanCmd(uint32_t cmd, uint32_t arg) {
    if (!gPmicUp || !gPmicCh) return;
    uint32_t pkt[6] = { kMcaOwnerPan, kMcaTypeReq, kMcaPanWrite, cmd, arg, 0u };
    const uint64_t dl = nowMs() + 100ULL;
    while (nowMs() < dl) {
        const int rc = qcom_glink_send(&gGlink, gPmicCh, pkt, sizeof(pkt));
        if (rc == QcomGlinkOk) {
            if (cmd == kMcaPanAck) ++gPanAcks;
            break;
        }
        if (rc != QcomGlinkAgain) break;
        serviceGlinkOnce();
        IOSleep(2);
    }
}

static void servicePan() {
    if (!gPmicUp || !gPmicCh) return;
    if (!gPanEnabled) {
        gPanEnabled = true;
        sendPanCmd(kMcaPanEnable, 0u);
    }
    for (uint32_t port = 0u; port < 3u; ++port) {
        if (gPanPendingMask & (1u << port)) {
            gPanPendingMask &= ~(1u << port);
            sendPanCmd(kMcaPanAck, port);
        }
    }
}

static void audioStateCb(void *, QcomGlinkChannel *, int up) {
    gAudioUp = (up != 0);
    printf("[dada-adsp-chg] adsp_apps channel %s\n", up ? "UP" : "DOWN");
    if (auto cb = __atomic_load_n(&gAudioStateCb, __ATOMIC_ACQUIRE)) cb(up);
}

static void audioRxCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    if (auto cb = __atomic_load_n(&gAudioRxCb, __ATOMIC_ACQUIRE)) cb(data, len);
}

static void serviceGlinkOnce() {
    if (gGlinkLock) IOLockLock(gGlinkLock);
    if (!gGlink.rx.data) {
        uint32_t rxSz = 0;
        if (volatile uint8_t *rx = smemItem(kItemGlinkRx, &rxSz)) {
            qcom_glink_set_rx(&gGlink, rx, rxSz);
        }
    }
    (void)qcom_glink_poll(&gGlink);
    pumpIpcrtrInit();
    if (gIpcrtrAnnounced) (void)qrtr_flush_hello_reply(&gQrtr);
    if (gGlinkLock) IOLockUnlock(gGlinkLock);
}

static void readCrashReason(char *out, size_t cap) {
    out[0] = '\0';
    QcomSmemPartition global = {};
    uint32_t off = 0u, sz = 0u;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != QcomSmemOk ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &off, &sz) != QcomSmemOk || !sz) {
        return;
    }
    size_t n = 0u;
    for (; n + 1u < cap && n < sz; ++n) {
        const char c = char(gSmem.base[off + n]);
        if (!c) break;
        out[n] = (c >= 32 && c < 127) ? c : '.';
    }
    out[n] = '\0';
}

static void logGlinkDiag(const char *why, uint32_t op, uint32_t prop, int sendRc) {
    if (!gPmicCh) return;
    unsigned remValid = 0, remBusy = 0, remFit = 0;
    uint32_t remMaxSz = 0;
    for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k) {
        if (!gPmicCh->remote[k].valid) continue;
        ++remValid;
        if (gPmicCh->remote[k].busy) ++remBusy;
        if (!gPmicCh->remote[k].busy && gPmicCh->remote[k].size >= 276u) ++remFit;
        if (gPmicCh->remote[k].size > remMaxSz) remMaxSz = gPmicCh->remote[k].size;
    }
    unsigned locAdv = 0, locBusy = 0;
    for (unsigned k = 0; k < gPmicCh->intent_count; ++k) {
        if (gPmicCh->local[k].advertised) ++locAdv;
        if (gPmicCh->local[k].busy) ++locBusy;
    }
    const uint32_t txH = gGlink.tx.head ? *gGlink.tx.head : 0xffffffffu;
    const uint32_t txT = gGlink.tx.tail ? *gGlink.tx.tail : 0xffffffffu;
    const uint32_t rxH = gGlink.rx.head ? *gGlink.rx.head : 0xffffffffu;
    const uint32_t rxT = gGlink.rx.tail ? *gGlink.rx.tail : 0xffffffffu;
    printf("[dada-adsp-chg] FAIL %s op=%u prop=%#x sendRc=%d rspRdy=%u rspRes=%d | "
           "slave=%#x sr=%u qrx=%u tx=%u/%u rx=%u/%u rem=%u/%u(fit=%u) txM=%u rxM=%u rxD=%u drp=%u\n",
           why, op, prop, sendRc, gMca.rspReady ? 1u : 0u, gMca.rspResult,
           gLastSlaveVal, gServregReqs, gQrtrRxCount, txH, txT, rxH, rxT,
           remValid, remBusy, remFit,
           gGlink.tx_messages, gGlink.rx_messages, gGlink.rx_data, gGlink.dropped);
}

static bool mcaTransactRaw(uint32_t op, uint32_t prop, const void *writeBuf, uint32_t writeLen,
                           uint32_t *outVal, uint8_t *outBuf = nullptr, uint32_t outCap = 0u) {
    if (!gPmicUp || !gPmicCh) return false;
    uint8_t req[276];
    memset(req, 0, sizeof(req));
    const uint32_t seq = ++gMca.seq;
    uint32_t hdr[5] = { kMcaOwner, kMcaTypeReq, op, prop, seq };
    memcpy(req, hdr, sizeof(hdr));
    if (op == kMcaOpWrite && writeBuf && writeLen > 0u) {
        const uint32_t n = writeLen > 256u ? 256u : writeLen;
        memcpy(req + 20u, writeBuf, n);
    }
    gMca.waitValid = true;
    gMca.waitProp = prop;
    gMca.waitSeq = seq;
    gMca.rspReady = false;
    gMca.rspResult = -1;

    // Drain any pending RX_DONE / RX_INTENT before sending, and retry QcomGlinkAgain up to 100ms.
    serviceGlinkOnce();
    int sendRc = QcomGlinkAgain;
    const uint64_t txDeadline = nowMs() + 100ULL;
    while (nowMs() < txDeadline) {
        sendRc = qcom_glink_send(&gGlink, gPmicCh, req, sizeof(req));
        if (sendRc == QcomGlinkOk) break;
        if (sendRc != QcomGlinkAgain) break;
        serviceGlinkOnce();
        IOSleep(2);
    }
    if (sendRc != QcomGlinkOk) {
        gMca.waitValid = false;
        if (gMca.failLogCount < 6u) {
            ++gMca.failLogCount;
            logGlinkDiag("send", op, prop, sendRc);
        }
        return false;
    }
    const uint64_t waitMs = (op == kMcaOpWrite) ? 3000ULL : 1000ULL;
    const uint64_t deadline = nowMs() + waitMs;
    bool rekicked = false;
    while (!gMca.rspReady && nowMs() < deadline) {
        serviceGlinkOnce();
        if (!gMca.rspReady && !rekicked && nowMs() + (waitMs / 2ULL) >= deadline) {
            rekicked = true;
            kickGlink(nullptr);
        }
        if (!gMca.rspReady) IOSleep(2);
    }
    gMca.waitValid = false;
    // Drain one more time so ADSP's RX_DONE / RX_INTENT is consumed cleanly.
    serviceGlinkOnce();
    if (!gMca.rspReady || gMca.rspResult != 0) {
        if (gMca.failLogCount < 6u) {
            ++gMca.failLogCount;
            logGlinkDiag(gMca.rspReady ? "res" : "tmo", op, prop, sendRc);
        }
        return false;
    }
    gMca.failLogCount = 0u;
    if (outVal && gMca.rspLen >= 4u) {
        memcpy(outVal, gMca.rspData, 4u);
    }
    if (outBuf && outCap > 0u) {
        const uint32_t n = gMca.rspLen < outCap ? gMca.rspLen : outCap;
        memcpy(outBuf, gMca.rspData, n);
    }
    // Pace consecutive MCA transactions slightly so ADSP drains RX_DONE_W_REUSE cleanly.
    IOSleep(20);
    serviceGlinkOnce();
    return true;
}

static bool mcaTransact(uint32_t op, uint32_t prop, uint32_t writeVal, uint32_t *outVal,
                        uint8_t *outBuf = nullptr, uint32_t outCap = 0u) {
    return mcaTransactRaw(op, prop, &writeVal, sizeof(writeVal), outVal, outBuf, outCap);
}

static void pollAndApplyMca(uint32_t round) {
    servicePan();
    if (!gBoardCfgDone) {
        const uint32_t otgCfg[4] = { 0u, 1u, 0xffffffffu, 0xffffffffu };
        (void)mcaTransact(kMcaOpWrite, kPropCpState, 1u, nullptr);
        (void)mcaTransactRaw(kMcaOpWrite, kPropOtgCfg, otgCfg, sizeof(otgCfg), nullptr);
        (void)mcaTransact(kMcaOpWrite, kPropCidCfg, 0x708u, nullptr);
        gBoardCfgDone = true;
    }
    uint32_t v = 0;
    if (mcaTransact(kMcaOpRead, kPropBusVoltUv, 0u, &v)) gMca.busVoltUv = v;
    if (mcaTransact(kMcaOpRead, kPropBusCurrUa, 0u, &v)) gMca.busCurrUa = int32_t(v);
    if (mcaTransact(kMcaOpRead, kPropUsbRealType, 0u, &v)) gMca.usbRealType = v;
    if (mcaTransact(kMcaOpRead, kPropChgStatus, 0u, &v)) gMca.chgStatus = v;

    const bool plugged = (gMca.busVoltUv >= 4000000u) || (gMca.usbRealType != 0u);
    if (!plugged) {
        if (gMca.appliedIcl != 0u) {
            printf("[dada-adsp-chg] r=%u unplugged\n", round);
        }
        gMca.has9vPdo = false;
        gMca.has9vPps = false;
        gMca.pdo9vMa = 0u;
        gMca.pps9vMa = 0u;
        gMca.appliedIcl = 0u;
        gMca.appliedFcc = 0u;
        gMca.req9vTries = 0u;
    } else {
        if ((gMca.usbRealType >= 10u && gMca.usbRealType <= 12u) && !gMca.has9vPdo && !gMca.has9vPps) {
            uint32_t pdSt0 = 0u, pdSt1 = 0u;
            (void)mcaTransact(kMcaOpRead, 0x2100du, 0u, &pdSt0);
            (void)mcaTransact(kMcaOpRead, 0x2100eu, 0u, &pdSt1);
            if (pdSt0 == 1u && pdSt1 == 2u) {
                gMca.pdShift = 1u;
            }
            bool found9v = false, foundPps = false;
            uint32_t ma9v = 0u, maPps = 0u;
            unsigned nonZero = 0u;
            for (uint32_t shift = 0u; shift <= 1u; ++shift) {
                uint8_t pdoRaw[84] = {};
                if (!mcaTransact(kMcaOpRead, kPropPdos + shift, 0u, nullptr, pdoRaw, sizeof(pdoRaw))) continue;
                uint32_t w[6] = {};
                memcpy(w, pdoRaw, sizeof(w));
                if (w[0] || w[1] || w[2] || w[3] || w[4] || w[5]) {
                    printf("[dada-adsp-chg] pdoRaw(%#x): %u %u %u | %u %u %u\n",
                           kPropPdos + shift, w[0], w[1], w[2], w[3], w[4], w[5]);
                }
                unsigned validCnt = 0u;
                for (unsigned i = 0; i < 7u; ++i) {
                    uint32_t p[3] = {};
                    memcpy(p, pdoRaw + i * 12u, 12u);
                    if (p[0] >= 3000u && p[1] >= p[0] && p[1] <= 21000u && p[2] >= 500u && p[2] <= 7000u) {
                        ++validCnt;
                        printf("[dada-adsp-chg] pdo(s=%u)[%u] %u..%umV %umA\n", shift, i, p[0], p[1], p[2]);
                        if (p[0] == 9000u && p[1] == 9000u && p[2] >= 1500u && p[2] <= 5000u) {
                            found9v = true;
                            ma9v = p[2];
                        } else if (p[0] <= 9000u && p[1] >= 9000u && p[1] > p[0] && p[2] >= 1500u) {
                            foundPps = true;
                            if (p[2] > maPps) maPps = p[2];
                        }
                    }
                }
                if (validCnt > 0u) {
                    gMca.pdShift = shift;
                    nonZero = validCnt;
                    break;
                }
            }
            gMca.has9vPdo = found9v;
            gMca.pdo9vMa = ma9v;
            gMca.has9vPps = foundPps;
            gMca.pps9vMa = maPps;
            printf("[dada-adsp-chg] pd_st(d/e)=%u/%u shift=%u nonZero=%u pd9v=%u(%umA) pps9v=%u(%umA)\n",
                   pdSt0, pdSt1, gMca.pdShift, nonZero, found9v ? 1u : 0u, ma9v, foundPps ? 1u : 0u, maPps);
        }
        // Step up to 9V when supported (Fixed PD 9V, PPS 9V, HVDCP/QC 9V, or direct 9V fixed PD fallback for type 10..12).
        if (gMca.req9vTries < 3u && gMca.busVoltUv < 7500000u) {
            bool asked9v = false;
            const uint32_t propFixed = kPropFixedPdMv + gMca.pdShift;
            const uint32_t propPps   = kPropSelectPps + gMca.pdShift;
            if (gMca.has9vPdo) {
                if (mcaTransact(kMcaOpWrite, propFixed, 9000u, nullptr)) {
                    asked9v = true;
                    printf("[dada-adsp-chg] requested 9V fixed PD (%#x, pdo=%umA try=%u)\n",
                           propFixed, gMca.pdo9vMa, gMca.req9vTries + 1u);
                }
            } else if (gMca.has9vPps) {
                const uint32_t reqMa = (gMca.pps9vMa >= 3000u) ? 3000u : gMca.pps9vMa;
                const uint32_t ppsPayload = (reqMa / 50u) | ((9000u / 20u) << 16);
                if (mcaTransact(kMcaOpWrite, propPps, ppsPayload, nullptr)) {
                    asked9v = true;
                    printf("[dada-adsp-chg] requested 9V PPS (%#x, %umA, payload=%#x try=%u)\n",
                           propPps, reqMa, ppsPayload, gMca.req9vTries + 1u);
                }
            } else if (gMca.usbRealType >= 10u && gMca.usbRealType <= 12u) {
                const bool ok9v = mcaTransact(kMcaOpWrite, propFixed, 9000u, nullptr);
                asked9v = true;
                printf("[dada-adsp-chg] requested 9V fixed PD fallback (%#x, type=%u ok=%d try=%u)\n",
                       propFixed, gMca.usbRealType, ok9v ? 1 : 0, gMca.req9vTries + 1u);
            } else if (gMca.usbRealType >= 5u && gMca.usbRealType <= 8u) {
                if (mcaTransact(kMcaOpWrite, kPropQcVoltMv, 9000u, nullptr)) {
                    asked9v = true;
                    printf("[dada-adsp-chg] requested 9V HVDCP/QC (type=%u try=%u)\n", gMca.usbRealType, gMca.req9vTries + 1u);
                }
            }
            if (asked9v) {
                ++gMca.req9vTries;
                IOSleep(500);
                uint32_t nv = 0u;
                if (mcaTransact(kMcaOpRead, kPropBusVoltUv, 0u, &nv)) gMca.busVoltUv = nv;
                if (mcaTransact(kMcaOpRead, kPropBusCurrUa, 0u, &nv)) gMca.busCurrUa = int32_t(nv);
                printf("[dada-adsp-chg] post-9V vbus=%umV ibus=%dmA\n",
                       gMca.busVoltUv / 1000u, gMca.busCurrUa / 1000);
            }
        }
        // Choose safe Buck ICL/FCC based on Xiaomi xm_charger_type:
        // 1=SDP, 2=CDP, 3=DCP, 4=float, 5..8=HVDCP2/3/3B/3P5, 9=Type-C, 10=PD, 11=PD_PPS, 12=PD_VERIFY
        uint32_t wantIcl = 1500u;
        if (gMca.busVoltUv >= 7500000u || gMca.has9vPdo || gMca.has9vPps) {
            const uint32_t cap = gMca.has9vPdo ? gMca.pdo9vMa : (gMca.has9vPps ? gMca.pps9vMa : 3000u);
            wantIcl = (cap >= 1600u && cap <= 3000u) ? cap : 3000u;
        } else if (gMca.usbRealType == 1u) {
            wantIcl = 1500u; // SDP (PC USB port)
        } else if (gMca.usbRealType == 2u) {
            wantIcl = 1500u; // CDP
        } else if (gMca.usbRealType >= 3u) {
            wantIcl = 2500u; // DCP / HVDCP 5V / Type-C / PD / PPS
        }
        const uint32_t wantFcc = (wantIcl >= 2000u) ? 4500u : 2500u;

        if (wantIcl != gMca.appliedIcl || wantFcc != gMca.appliedFcc) {
            // Only write Buck limits when target changes (avoid redundant periodic writes).
            (void)mcaTransact(kMcaOpWrite, kPropTermVoltMv, 4480u, nullptr);
            (void)mcaTransact(kMcaOpWrite, kPropTermCurrMa, 374u, nullptr);
            (void)mcaTransact(kMcaOpWrite, kPropInputSusp, 0u, nullptr);
            const bool okIcl = mcaTransact(kMcaOpWrite, kPropIclMa, wantIcl, nullptr);
            const bool okFcc = mcaTransact(kMcaOpWrite, kPropChgCurrMa, wantFcc, nullptr);
            (void)mcaTransact(kMcaOpWrite, kPropEnableChg, 1u, nullptr);
            if (okIcl) gMca.appliedIcl = wantIcl;
            if (okFcc) gMca.appliedFcc = wantFcc;
            printf("[dada-adsp-chg] r=%u apply icl=%umA(%d) fcc=%umA(%d) vbus=%umV ibus=%dmA type=%u st=%u pd9v=%u pps9v=%u qmp=%d/%d/%u\n",
                   round, wantIcl, okIcl ? 1 : 0, wantFcc, okFcc ? 1 : 0,
                   gMca.busVoltUv / 1000u, gMca.busCurrUa / 1000,
                   gMca.usbRealType, gMca.chgStatus, gMca.has9vPdo ? 1u : 0u, gMca.has9vPps ? 1u : 0u,
                   gQmpState, gQmpSendRc, gQmpAcked ? 1u : 0u);
        } else if ((round % 4u) == 0u) {
            printf("[dada-adsp-chg] r=%u status icl=%umA fcc=%umA vbus=%umV ibus=%dmA type=%u st=%u pd9v=%u pps9v=%u qmp=%d/%d/%u\n",
                   round, gMca.appliedIcl, gMca.appliedFcc,
                   gMca.busVoltUv / 1000u, gMca.busCurrUa / 1000,
                   gMca.usbRealType, gMca.chgStatus, gMca.has9vPdo ? 1u : 0u, gMca.has9vPps ? 1u : 0u,
                   gQmpState, gQmpSendRc, gQmpAcked ? 1u : 0u);
        }
    }

    if (&native_charger_stats) {
        native_charger_stats[0] = plugged ? 1 : 0;
        native_charger_stats[2] = int32_t(gMca.appliedFcc);
        native_charger_stats[3] = int32_t(gMca.appliedIcl);
        native_charger_stats[4] = int32_t(gMca.busVoltUv / 1000u);
        native_charger_stats[5] = int32_t(gMca.busCurrUa / 1000);
    }
}

static void adspChargerThread(void *, wait_result_t) {
    // dada_baseband_probe already runs at t~30s; wait 10s (t~40s) so MPSS + syslog are online.
    IOSleep(10000);
    gAdspStage = 1;
    printf("[dada-adsp-chg] thread started\n");

    static const Sm8750ScmOps kScmOps = {
        nullptr, smcInstruction, nowUsFn, sleepUsFn, nullptr, nullptr, nullptr, nullptr
    };
    Sm8750ScmInit(&gScm, &kScmOps);

    if (!gSmemW.open(kSmemPhys, kSmemSize) ||
        !gMutexW.open(kTcsrMutex3Phys, 0x1000u) ||
        !gIpccW.open(kIpccPhys, 0x1000u) ||
        !gAossW.open(kAossQmpPhys, 0x400u) ||
        !gCmdDbW.open(kCmdDbPhys, kCmdDbSize, kIOMapCopybackCache) ||
        !gRscW.open(kRscDrv2Phys, kRscDrv2Size)) {
        reportFailAndExit(2, -1, "MMIO map failed");
        return;
    }

    gSmem.base = reinterpret_cast<volatile uint8_t *>(gSmemW.va);
    gSmem.size = kSmemSize;
    int smemRc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart);
    if (smemRc != QcomSmemOk) {
        reportFailAndExit(3, smemRc, "SMEM partition APPS<->ADSP missing");
        return;
    }

    // Check if ADSP is already running (SMP2P slave-kernel ready bit).
    uint32_t slaveVal = 0u, slaveChg = 0u;
    if (volatile uint8_t *inItem = smemItem(kItemSmp2pIn, nullptr)) {
        gP2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
        gP2p.local_pid = 0u;
        gP2p.remote_pid = kRemotePid;
        (void)qcom_smp2p_service(&gP2p, "slave-kernel", &slaveVal, &slaveChg);
    }

    if ((slaveVal & kSmp2pReady) == 0u) {
        static ModemFat sFat = {};
        static SplitFw sDtbFw = {}, sAdspFw = {};
        memset(&sFat, 0, sizeof(sFat));
        if (!mountModemFat(&sFat)) {
            reportFailAndExit(4, -2, "mount modem_a/b FAT failed");
            return;
        }
        if (!openSplitFw(&sFat, "adsp_dtb", &sDtbFw)) {
            reportFailAndExit(5, -3, "openSplitFw adsp_dtb failed");
            return;
        }
        if (!openSplitFw(&sFat, "adsp", &sAdspFw)) {
            closeSplitFw(&sDtbFw);
            reportFailAndExit(6, -4, "openSplitFw adsp failed");
            return;
        }
        auto &dtbFw = sDtbFw;
        auto &adspFw = sAdspFw;

        // 1. SMP2P outbound item 429
        int allocRc = smemAlloc(kItemSmp2pOut, QCOM_SMP2P_ITEM_BYTES);
        if (allocRc != 0) {
            closeSplitFw(&dtbFw); closeSplitFw(&adspFw);
            reportFailAndExit(7, allocRc, "SMP2P out alloc failed");
            return;
        }
        qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(smemItem(kItemSmp2pOut, nullptr)), 0u, kRemotePid);
        (void)qcom_smp2p_add_entry(&gP2p, "master-kernel");
        wr32(gIpccW.va + kIpccRecvEnable, ipccId(kClientLpass, kSigSmp2p));
        wr32(gIpccW.va + kIpccRecvEnable, ipccId(kClientLpass, kSigGlinkQmp));
        wr32(gIpccW.va + kIpccRecvEnable, ipccId(kClientAop, kSigGlinkQmp));
        kickSmp2p(nullptr);

        // 2. AOSS QMP load_state "adsp"
        qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), 0x400u, kickAop, nullptr);
        const uint64_t qmpEnd = nowMs() + 2000ULL;
        while (gQmp.state != QcomQmpOpen && gQmp.state >= 0 && nowMs() < qmpEnd) {
            (void)qcom_qmp_step(&gQmp);
            if (gQmp.state != QcomQmpOpen) IOSleep(5);
        }
        gQmpState = gQmp.state;
        if (gQmp.state == QcomQmpOpen) {
            gQmpSendRc = qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
            const uint64_t sendEnd = nowMs() + 1000ULL;
            while (qcom_qmp_step(&gQmp) != QcomQmpOpen && nowMs() < sendEnd) IOSleep(5);
            gQmpAcked = (gQmp.state == QcomQmpOpen);
        }
        printf("[dada-adsp-chg] QMP load_state adsp: state=%d sendRc=%d ack=%u\n",
               gQmpState, gQmpSendRc, gQmpAcked ? 1u : 0u);

        // 3. RPMh lcx.lvl + lmx.lvl + LP0 (LPASS->DDR) proxy votes
        const uint8_t *db = reinterpret_cast<const uint8_t *>(gCmdDbW.va);
        uint32_t lcxTop = 0u, lmxTop = 0u;
        if (qcom_cmd_db_find(db, kCmdDbSize, "lcx.lvl", &gLcx) == QcomRpmhOk &&
            qcom_cmd_db_find(db, kCmdDbSize, "lmx.lvl", &gLmx) == QcomRpmhOk &&
            qcom_rpmh_level_index(&gLcx, 0xffffffffu, &lcxTop) == QcomRpmhOk &&
            qcom_rpmh_level_index(&gLmx, 0xffffffffu, &lmxTop) == QcomRpmhOk) {
            gProxyVoted = rpmhVoteRails(lcxTop, lmxTop);
            printf("[dada-adsp-chg] lcx/lmx proxy vote (%u/%u): %s\n",
                   lcxTop, lmxTop, gProxyVoted ? "ok" : "fail");
        }
        QcomRpmhResource lp0 = {};
        if (qcom_cmd_db_find(db, kCmdDbSize, "LP0", &lp0) == QcomRpmhOk && lp0.address) {
            // BCM command: commit(30)=1, valid(29)=1, x(27:14)=0x3fff, y(13:0)=0x3fff
            const uint32_t bcmMax = (1u << 30) | (1u << 29) | (0x3fffu << 14) | 0x3fffu;
            const QcomRscLayout l = qcom_rsc_layout(qcom_sdx70_rsc_drv_id(rd32(gRscW.va)));
            const uint32_t a[1] = { lp0.address };
            const uint32_t v[1] = { bcmMax };
            QcomRpmhWrite w[16];
            const unsigned nw = qcom_rpmh_active_request(&l, 1u, a, v, 1u, w, 16u);
            if (nw) {
                const vm_offset_t tcsBase = gRscW.va + QCOM_SDX70_RSC_TCS_OFFSET;
                const uint32_t base = l.tcs_stride * 1u;
                for (int i = 0; i < 2000 && !(rd32(tcsBase + base + l.status) & 1u); ++i) IODelay(50);
                for (unsigned i = 0; i < nw; ++i) { wr32(tcsBase + w[i].offset, w[i].value); __asm__ volatile("dsb sy" ::: "memory"); }
                bool ok = false;
                for (int i = 0; i < 2000; ++i) {
                    if ((rd32(tcsBase + l.irq_status) & (1u << 1)) || (rd32(tcsBase + base + l.status) & 1u)) { ok = true; break; }
                    IODelay(50);
                }
                const unsigned nf = qcom_rpmh_finish(&l, 1u, w, 16u);
                for (unsigned i = 0; i < nf; ++i) { wr32(tcsBase + w[i].offset, w[i].value); __asm__ volatile("dsb sy" ::: "memory"); }
                printf("[dada-adsp-chg] LP0 BCM vote (%#x): %s\n", lp0.address, ok ? "ok" : "fail");
            }
        }

        // 4. Boot DTB (PAS 36) then ADSP (PAS 1)
        const bool okDtb = bootPasImage(&dtbFw, "adsp_dtb", kPasDtb, kDtbBase, kDtbSize);
        const bool okDsp = okDtb && bootPasImage(&adspFw, "adsp", kPasAdsp, kAdspBase, kAdspSize);
        closeSplitFw(&dtbFw);
        closeSplitFw(&adspFw);
        if (!okDsp) {
            if (gProxyVoted) { (void)rpmhVoteRails(0u, 0u); gProxyVoted = false; }
            reportFailAndExit(okDtb ? 9 : 8, -5, okDtb ? "bootPasImage adsp failed" : "bootPasImage adsp_dtb failed");
            return;
        }

        // 5. Wait up to 6s for ADSP SMP2P ready
        const uint64_t rdyEnd = nowMs() + 6000ULL;
        while (nowMs() < rdyEnd) {
            if (!gP2p.in) {
                if (volatile uint8_t *in = smemItem(kItemSmp2pIn, nullptr)) {
                    gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
                }
            }
            if (gP2p.in) {
                if (qcom_smp2p_service(&gP2p, "slave-kernel", &slaveVal, &slaveChg)) kickSmp2p(nullptr);
                if ((slaveVal & kSmp2pHandover) && !gHandedOver) {
                    gHandedOver = true;
                }
                if (slaveVal & (kSmp2pReady | kSmp2pFatal)) break;
            }
            IOSleep(10);
        }
        printf("[dada-adsp-chg] ADSP SMP2P slave-kernel=%#x (ready=%u fatal=%u)\n",
               slaveVal, (slaveVal & kSmp2pReady) ? 1u : 0u, (slaveVal & kSmp2pFatal) ? 1u : 0u);
        if (!(slaveVal & kSmp2pReady) || (slaveVal & kSmp2pFatal)) {
            if (gProxyVoted) { (void)rpmhVoteRails(0u, 0u); gProxyVoted = false; }
            reportFailAndExit(10, int32_t(slaveVal), "ADSP SMP2P not ready or fatal");
            return;
        }
    } else {
        printf("[dada-adsp-chg] ADSP already ready (slave=%#x), attaching GLINK\n", slaveVal);
    }

    // 6. Start GLINK and open PMIC_RTR_ADSP_APPS
    if (smemAlloc(kItemGlinkDesc, 32u) != 0 || smemAlloc(kItemGlinkTx, kGlinkFifoBytes) != 0) {
        reportFailAndExit(11, -6, "GLINK SMEM alloc failed");
        return;
    }
    uint32_t txSz = 0u;
    volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(smemItem(kItemGlinkDesc, nullptr));
    volatile uint8_t *txf = smemItem(kItemGlinkTx, &txSz);
    if (!desc || !txf) {
        reportFailAndExit(12, -7, "GLINK SMEM item null");
        return;
    }
    const QcomGlinkFifo tx = { &desc[1], &desc[0], txf, txSz };
    const QcomGlinkFifo rx = { &desc[3], &desc[2], nullptr, 0u };
    gGlinkLock = IOLockAlloc();
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    // Initialize QRTR state BEFORE opening IPCRTR so early ADSP HELLO packets are preserved.
    qrtr_init(&gQrtr, QRTR_LOCAL_NODE, qrtrSendCb, qrtrServerCb, nullptr);
    qrtr_set_data_handler(&gQrtr, qrtrDataCb);
    qrtr_set_lookup_handler(&gQrtr, qrtrLookupCb);
    static const QcomGlinkClient kIpcrtrClient = { ipcrtrStateCb, ipcrtrRxCb };
    gIpcrtrCh = qcom_glink_channel(&gGlink, "IPCRTR", 4096u, 8u, gIpcrtrStorage, &kIpcrtrClient, nullptr, 0);
    static const QcomGlinkClient kPmicClient = { glinkStateCb, glinkRxCb };
    gPmicCh = qcom_glink_channel(&gGlink, "PMIC_RTR_ADSP_APPS", 512u, 16u, gGlinkStorage, &kPmicClient, nullptr, 1);
    static const QcomGlinkClient kAudioClient = { audioStateCb, audioRxCb };
    gAudioCh = qcom_glink_channel(&gGlink, "adsp_apps", 4096u, 8u, gAudioStorage, &kAudioClient, nullptr, 1);

    // 7. Main charger control loop
    uint32_t round = 0u;
    uint64_t nextPollMs = 0ULL;
    uint64_t lastPollMs = 0ULL;
    uint64_t nextDiagMs = nowMs() + 5000ULL;
    bool lastUsbHost = false;
    for (;;) {
        if (gP2p.in) {
            uint32_t sv = 0u, sc = 0u;
            if (qcom_smp2p_service(&gP2p, "slave-kernel", &sv, &sc)) kickSmp2p(nullptr);
            if (sv != gLastSlaveVal) {
                char crash[80];
                readCrashReason(crash, sizeof(crash));
                printf("[dada-adsp-chg] slave-kernel %#x -> %#x (fatal=%u ready=%u ho=%u crash=\"%s\")\n",
                       gLastSlaveVal, sv, (sv & kSmp2pFatal) ? 1u : 0u,
                       (sv & kSmp2pReady) ? 1u : 0u, (sv & kSmp2pHandover) ? 1u : 0u, crash);
                gLastSlaveVal = sv;
            }
            if ((sv & kSmp2pHandover) && !gHandedOver) {
                gHandedOver = true;
            }
        }
        serviceGlinkOnce();
        servicePan();
        const uint64_t now = nowMs();
        if (!gPmicUp && now >= nextDiagMs) {
            printf("[dada-adsp-chg] waiting GLINK PMIC_RTR_ADSP_APPS (ver=%u rx=%u tx=%u unk='%s')\n",
                   gGlink.version_agreed, gGlink.rx_messages, gGlink.tx_messages, gGlink.unknown_names);
            nextDiagMs = now + 5000ULL;
        }
        const bool curUsbHost = (&dada_usb_is_plugged) ? dada_usb_is_plugged() : false;
        if (curUsbHost != lastUsbHost) {
            lastUsbHost = curUsbHost;
            gNotifyPending = true;
            // After unplugging from PC, poll every 3s so a wall charger is detected immediately.
            if (nextPollMs > now + 3000ULL) nextPollMs = now + 3000ULL;
        }
        const bool notifyDue = gNotifyPending && (now >= lastPollMs + 1500ULL);
        const bool need9vRetry = (gMca.usbRealType >= 5u && gMca.usbRealType <= 12u &&
                                  gMca.busVoltUv < 7500000u && gMca.req9vTries < 3u &&
                                  now >= lastPollMs + 3000ULL);
        if (gPmicUp && (round == 0u || notifyDue || need9vRetry || now >= nextPollMs)) {
            gNotifyPending = false;
            lastPollMs = now;
            pollAndApplyMca(round++);
            // Fast 3s poll while screen-on unplugged or waiting for 9V; quiet 30s/60s heartbeat while screen-off/settled.
            const bool panelOff = (&native_legacy_panel_off) &&
                                  (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u);
            const bool need9v = (gMca.usbRealType >= 5u && gMca.usbRealType <= 12u &&
                                 gMca.busVoltUv < 7500000u && gMca.req9vTries < 3u);
            const bool fast = need9v || (!panelOff && gMca.appliedIcl == 0u);
            nextPollMs = nowMs() + (fast ? 3000ULL : (panelOff ? 30000ULL : 60000ULL));
        }
        const bool panelOffSleep = (&native_legacy_panel_off) &&
                                   (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u);
        IOSleep(panelOffSleep ? 200 : 50);
    }
}

} // namespace

extern "C" void dada_adsp_audio_set_callbacks(void (*on_state)(int up), void (*on_rx)(const uint8_t *data, uint32_t len)) {
    __atomic_store_n(&gAudioRxCb, on_rx, __ATOMIC_RELEASE);
    __atomic_store_n(&gAudioStateCb, on_state, __ATOMIC_RELEASE);
    if (gAudioUp && on_state) on_state(1);
}

extern "C" int dada_adsp_audio_is_up(void) {
    return gAudioUp ? 1 : 0;
}

extern "C" void dada_adsp_audio_poll(void) {
    serviceGlinkOnce();
}

extern "C" int dada_adsp_audio_send(const void *data, uint32_t len) {
    if (!gAudioUp || !gAudioCh || !data || !len) return -1;
    if (gGlinkLock) IOLockLock(gGlinkLock);
    const int rc = qcom_glink_send(&gGlink, gAudioCh, data, len);
    if (gGlinkLock) IOLockUnlock(gGlinkLock);
    return rc;
}

extern "C" void dada_adsp_charger_probe(void) {
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    unsigned enable = 1u;
    PE_parse_boot_argn("dada-adsp-chg", &enable, sizeof(enable));
    if (!enable) return;
    thread_t thr = THREAD_NULL;
    if (kernel_thread_start(adspChargerThread, nullptr, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    }
}
