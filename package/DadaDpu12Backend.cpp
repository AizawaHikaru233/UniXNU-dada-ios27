// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) DPU 12.0 Zero-Copy Direct Scanout + MIPI DSI0 DCS Backlight/Power Backend.
// Grounded in live dpu-survey4 hardware measurements:
//   - DISPCC: GDSC=0xfa22f800, DISP_CC_MDSS_AHB_CBCR @ 0x0af080b0 must be enabled (|= 1) before MDP/DSI MMIO.
//   - MDP @ 0x0ae01000 (MDSS_HW_VERSION = 0xc0000000, DPU 12.0):
//       CTL0 (0x15000): top=0xf0020000 (CMD mode), fetch=0x30000 (VIG0+VIG1), lm=0x3, intf=0x2 (INTF1/DSI0), dsc=0x3
//       VIG0 (0x04000): src=600x2670@(0,0),   out=600x2670@(0,0),   boot=0xfc800000, str=0x12c0 (4800), fmt=0x000237ff
//       VIG1 (0x06000): src=600x2670@(600,0), out=600x2670@(600,0), boot=0xfc800000, str=0x12c0 (4800), fmt=0x000237ff
//       INTF1 (0x35000): te_en=0x9, te_vs=0x00180039, te_ar=0x80000001 (120Hz autorefresh), frame_count @ +0xac
//   - DSI0 @ 0x0ae94000: ver=0x20090000, ctrl=0x1f5 (EN+CMD+4-lane), command-FIFO DCS (0x51 backlight, 0x28/0x29 off/on).
//   - Apps SMMU @ 0x15000000: g=2 smr=0x80020800 -> Bank 2 (Stage-1 VA64), managed in-place by NativeUfs.cpp.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "NativeDpuBackend.h"

extern "C" {
void qcom_dpu9_fuxi_backend_probe(void);
void native_adreno_wait_display_idle(uint32_t timeout_us) __attribute__((weak_import));
bool dada_turnip_query_surface_fence(uint64_t first_pa, uint32_t *issued, uint32_t *retired) __attribute__((weak_import));
void dada_turnip_wait_surface_phys(uint64_t first_pa, uint32_t timeout_us) __attribute__((weak_import));
void dada_turnip_take_frame_prof(uint64_t *n, uint64_t *minUs, uint64_t *avgUs, uint64_t *maxUs, uint64_t *over8) __attribute__((weak_import));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled) __attribute__((weak_import));
int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx);
void sheng_dpu_vblank_arm(bool enable);
uint64_t sheng_dpu_vblank_last_abs(void);
bool native_dpu_ubwc_companion_matches(uint64_t anchorPa, IOMemoryDescriptor *compMem, bool wasActive);
int32_t qcom_dsi_backlight_set_level(int32_t level_q16);
void qcom_dsi_backlight_display_power(bool on);
volatile int32_t native_dpu9_stats[8] = {};
volatile uint32_t native_dpu9_ubwc_diag[10] = {};
volatile int32_t native_backlight_stats[16] = {};
}

extern "C" bool native_dpu_ubwc_companion_matches(uint64_t anchorPa, IOMemoryDescriptor *compMem, bool wasActive) {
    (void)anchorPa;
    (void)compMem;
    return !wasActive;
}

namespace {

constexpr uint64_t kDispCcBase      = 0x0af00000ULL;
constexpr uint32_t kCcMdssGdsc      = 0x9000u;
constexpr uint32_t kCcAhb           = 0x80b0u;
constexpr uint64_t kMdssBase        = 0x0ae00000ULL;
constexpr uint32_t kMdssBytes       = 0x94000u;
constexpr uint32_t kMdssIntrStatus  = 0x010u;
constexpr uint32_t kMdssIntrMdp     = 1u << 0;
constexpr uint32_t kSpiMdssIntid    = 32u + 83u; // GIC SPI 83 (0x53), level-high
constexpr uint64_t kDsi0Base        = 0x0ae94000ULL;
constexpr uint32_t kDsi0Bytes       = 0x1000u;

constexpr uint32_t kVigBase[2]      = {0x04000u, 0x06000u};
constexpr uint32_t kSsppSrc0Addr    = 0x14u;
constexpr uint32_t kSsppYStride0    = 0x24u;
constexpr uint32_t kSsppSrcFormat   = 0x30u;
constexpr uint32_t kSsppUnpack      = 0x34u;
constexpr uint32_t kTopIntrEn       = 0x010u;
constexpr uint32_t kTopIntrStatus   = 0x014u;
constexpr uint32_t kTopIntrClear    = 0x018u;
constexpr uint32_t kCtl0Flush       = 0x15018u;
constexpr uint32_t kCtl0Start       = 0x1501cu;
constexpr uint32_t kCtl0SwReset     = 0x15030u;
constexpr uint32_t kCtl0FetchActive = 0x150fcu;

// INTF1 (0x35000) tear-check & autorefresh registers (SM8750 DPU 12.0, DpuCommand.h)
constexpr uint32_t kIntf1FrameCnt       = 0x350acu;
constexpr uint32_t kIntf1Mux            = 0x3525cu;
constexpr uint32_t kIntf1TearCheckEn    = 0x35284u;
constexpr uint32_t kIntf1TearVsync      = 0x35288u;
constexpr uint32_t kIntf1TearIrqLine    = 0x352a4u;
constexpr uint32_t kIntf1TearSentLine   = 0x352b0u;
constexpr uint32_t kIntf1TearAutoref    = 0x352b4u;
constexpr uint32_t kIntf1TearIntrEn     = 0x35800u;
constexpr uint32_t kIntf1TearIntrStatus = 0x35804u;
constexpr uint32_t kIntf1TearIntrClear  = 0x35808u;
constexpr uint32_t kTearRdPtrBit        = 1u << 2;
constexpr uint32_t kTeConnected         = 1u << 20;
constexpr uint32_t kAutorefreshOn       = 1u << 31;
constexpr uint64_t kDoneTimeoutUs       = 84000ULL; // KICKOFF_TIMEOUT_MS (84 ms)
constexpr uint32_t kResetTimeoutUs      = 2000u;    // DPU_REG_RESET_TIMEOUT_US

// DSI0 (0x0ae94000) command-FIFO registers (SM8750 DSI 2.9 / 6G)
constexpr uint32_t kDsiCtrl             = 0x004u;
constexpr uint32_t kDsiStatus0          = 0x008u;
constexpr uint32_t kDsiCmdDmaCtrl       = 0x03cu;
constexpr uint32_t kDsiDmaLength        = 0x04cu;
constexpr uint32_t kDsiTrigCtrl         = 0x084u;
constexpr uint32_t kDsiTrigDma          = 0x090u;
constexpr uint32_t kDsiIntrCtrl         = 0x110u;
constexpr uint32_t kDsiTpgCtrl          = 0x15cu;
constexpr uint32_t kDsiTpgFifo          = 0x17cu;
constexpr uint32_t kDsiFifoRst          = 0x1ecu;
constexpr uint32_t kDsiDmaCtrl1         = 0x390u;

constexpr uint32_t kCtrlEnable          = 1u;
constexpr uint32_t kCtrlVideo           = 1u << 1;
constexpr uint32_t kCtrlCommand         = 1u << 2;
constexpr uint32_t kCtrlRun             = kCtrlEnable | kCtrlVideo | kCtrlCommand;
constexpr uint32_t kStatusDmaBusy       = 1u << 1;
constexpr uint32_t kStatusPictureBusy   = 1u << 2;
constexpr uint32_t kStatusVideoBusy     = 1u << 3;
constexpr uint32_t kIntDmaDone          = 1u;
constexpr uint32_t kIntEnables          = 0xa222aa02u;
constexpr uint32_t kTpgFifo             = 0x30006u;
constexpr uint32_t kDmaBroadcast        = 1u << 31;
constexpr uint32_t kDmaMaster           = 1u << 30;
constexpr uint32_t kDmaFromBuffer       = 1u << 28;
constexpr uint32_t kDmaLowPower         = 1u << 26;
constexpr uint32_t kTrigDmaMask         = 7u;
constexpr uint32_t kTrigDmaSw           = 4u;
constexpr uint32_t kDmaCtrl1Bit         = 1u << 1;

// Xiaomi 15 OLED panel (qcom,mdss_dsi_o3_42_0d_0a_dsc_cmd) backlight DBV range.
// DT has qcom,mdss-dsi-bl-min-level=0x19 (25), max=0x1fff (8191 HBM), fac-max=0x0aab (2731),
// qcom,mdss-dsi-bl-inverted-dbv (MSB-first 2-byte DCS 0x51), qcom,bl-dsc-cmd-state="dsi_hs_mode".
constexpr uint32_t kBlMinDbv            = 160u;   // visible dark-room OLED floor (13-bit 0..8191 panel)
constexpr uint32_t kBlMaxDbv            = 4095u;  // bright SDR/outdoor ceiling without continuous HBM thermal load
constexpr uint32_t kBlDefaultDbv        = 1600u;
constexpr uint32_t kBlMinNitsQ16        = 2u << 16;
constexpr uint32_t kBlMidNitsQ16        = 140u << 16;
constexpr uint32_t kBlMaxNitsQ16        = 500u << 16;

// Verified against Xiaomi 15 SM8750 msm_drm.ko (sde_hw_sspp_setup_format):
//   BGRA8 (AR24): SRC_FORMAT=0x000237ff (alpha off: 0x000236ff), UNPACK=0x03020001 (B,G,R,A)
//   RGhA  (AB4H): SRC_FORMAT=0x000337ff (alpha off: 0x000336ff), UNPACK=0x03010002 (R,G,B,A)
constexpr uint32_t kFmtBgraHw           = 0x000236ffu;
constexpr uint32_t kUnpkBgraHw          = 0x03020001u;
constexpr uint32_t kFmtFp16Hw           = 0x000336ffu;
constexpr uint32_t kUnpkFp16Hw          = 0x03010002u;

// NativeLegacyDisplay's hardcoded boot sentinel (fuxi/sheng) -> translated to dada's real boot FB.
constexpr uint32_t kLegacyBootSentinel  = 0xb8000000u;

struct DadaDpu12Ctx {
    IOLock *hwLock = nullptr;
    IOMemoryDescriptor *mdpDesc = nullptr;
    IOMemoryMap *mdpMap = nullptr;
    volatile uint32_t *mdss = nullptr;
    volatile uint32_t *mdp = nullptr;
    IOMemoryDescriptor *dsi0Desc = nullptr;
    IOMemoryMap *dsi0Map = nullptr;
    volatile uint32_t *dsi0 = nullptr;
    uint32_t width = 1200u;
    uint32_t height = 2670u;
    uint32_t hz = 120u;
    uint32_t bootIova = 0xfc800000u;
    uint32_t bootStride = 0x12c0u;
    uint32_t bootFormat = 0x000237ffu;
    uint32_t bootUnpack = 0x03020001u;
    uint32_t lastFormat = 0x000237ffu;
    uint32_t lastUnpack = 0x03020001u;
    uint32_t savedAutoref = 0x80000001u;
    uint32_t savedDbv = kBlDefaultDbv;
    uint32_t currentDbv = kBlDefaultDbv;
    volatile uint32_t asyncWantDbv = kBlDefaultDbv;
    volatile uint32_t asyncPending = 0u;
    thread_call_t blAsyncCall = nullptr;
    IOService *blService = nullptr;
    uint32_t blLogCount = 0u;
    bool active = false;
    bool ahbReady = false;
    bool panelBlanked = false;
    bool panelOff = false;
    // SM8750 DPU 12.0 command-mode on-demand frame sync (ported from Sm8750Dpu/DpuCommand.h):
    // disable INTF1 autorefresh for compositor frames, trigger each frame with CTL0_START,
    // and wait for PINGPONG_DONE (TOP_INTR_STATUS bit 8+pp) before retiring/reusing surfaces.
    bool demandCapable = false;
    bool demand = false;
    bool demandFailed = false;
    uint32_t ppDoneBit = 0u;
    volatile uint32_t framePending = 0u;
    uint64_t frameStartedUs = 0ULL;
    uint64_t demandStarts = 0ULL;
    uint64_t demandLost = 0ULL;
    // Hardware VBlank IRQ state (SM8750 MDSS SPI 83 -> INTF1 TEAR_RD_PTR).
    bool irqAttached = false;
    bool vblankArmedWanted = false;
    bool irqStormed = false;
    uint32_t irqStrays = 0u;
    uint64_t vblankIrqCount = 0ULL;
    uint64_t vblankLastAbs = 0ULL;
    void (*vblankCb)(void *) = nullptr;
    void *vblankCtx = nullptr;
    // Live scanout synchronization so Adreno 830 never overwrites a framebuffer while DPU 12 scans it out.
    native_dpu::SurfaceKey activeSurface = {};
    native_dpu::SurfaceKey pendingSurface = {};
    native_dpu::SurfaceKey reservedSurface = {};
    volatile uint64_t activeKey = 0;
    volatile uint64_t pendingKey = 0;
    volatile uint64_t reservedKey = 0;
};

static DadaDpu12Ctx gCtx;

static inline uint32_t rd32(volatile uint32_t *base, uint32_t off) {
    return base[off >> 2];
}

static inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t val) {
    base[off >> 2] = val;
}

static inline uint64_t nowUs() {
    uint64_t ticks = 0, ns = 0;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000ULL;
}

static inline void lockHw(DadaDpu12Ctx *c) {
    if (c && c->hwLock) IOLockLock(c->hwLock);
}

static inline void unlockHw(DadaDpu12Ctx *c) {
    if (c && c->hwLock) IOLockUnlock(c->hwLock);
}

static void dpuMdssIrqHandler(void *ctx) {
    auto *c = static_cast<DadaDpu12Ctx *>(ctx);
    if (!c || !c->mdss || !c->mdp || __atomic_load_n(&c->irqStormed, __ATOMIC_ACQUIRE)) return;
    if ((rd32(c->mdss, kMdssIntrStatus) & kMdssIntrMdp) == 0u) {
        if (++c->irqStrays >= 64u) {
            __atomic_store_n(&c->irqStormed, true, __ATOMIC_RELEASE);
            wr32(c->mdp, kIntf1TearIntrEn, 0u);
            __asm__ volatile("dsb sy" ::: "memory");
            if (&armcpu_spi_set_enabled) armcpu_spi_set_enabled(kSpiMdssIntid, false);
        }
        return;
    }
    const uint32_t tearSt = rd32(c->mdp, kIntf1TearIntrStatus) & kTearRdPtrBit;
    if (tearSt != 0u) {
        wr32(c->mdp, kIntf1TearIntrClear, tearSt);
        __asm__ volatile("dsb sy" ::: "memory");
        c->irqStrays = 0u;
        uint64_t nowAbs = 0;
        clock_get_uptime(&nowAbs);
        __atomic_store_n(&c->vblankLastAbs, nowAbs, __ATOMIC_RELEASE);
        __atomic_fetch_add(&c->vblankIrqCount, 1ULL, __ATOMIC_RELAXED);
        void (*cb)(void *) = __atomic_load_n(&c->vblankCb, __ATOMIC_ACQUIRE);
        if (cb) cb(__atomic_load_n(&c->vblankCtx, __ATOMIC_ACQUIRE));
        return;
    }
    // Unexpected MDP source: mask tear enable and guard against level storm.
    if (++c->irqStrays >= 64u) {
        __atomic_store_n(&c->irqStormed, true, __ATOMIC_RELEASE);
        wr32(c->mdp, kIntf1TearIntrEn, 0u);
        wr32(c->mdp, kTopIntrEn, 0u);
        __asm__ volatile("dsb sy" ::: "memory");
        if (&armcpu_spi_set_enabled) armcpu_spi_set_enabled(kSpiMdssIntid, false);
    }
}

static bool enableDispCcAhb() {
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        kDispCcBase, 0x10000u, kIODirectionInOut);
    IOMemoryMap *map = desc ? desc->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (!map || !map->getVirtualAddress()) {
        if (map) map->release();
        if (desc) desc->release();
        return false;
    }
    volatile uint32_t *cc = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    const uint32_t gdsc = rd32(cc, kCcMdssGdsc);
    uint32_t ahb = rd32(cc, kCcAhb);
    bool ok = ((gdsc >> 31) & 1u) != 0u;
    if (ok && ((ahb >> 31) != 0u)) {
        wr32(cc, kCcAhb, ahb | 1u);
        __asm__ volatile("dsb sy" ::: "memory");
        for (unsigned i = 0; i < 200u; ++i) {
            ahb = rd32(cc, kCcAhb);
            if ((ahb >> 31) == 0u) break;
            IODelay(5);
        }
        ok = ((ahb >> 31) == 0u);
    }
    map->release();
    desc->release();
    printf("[dada-dpu12] dispcc ahb enable: ok=%u gdsc=0x%08x ahb=0x%08x\n", ok ? 1u : 0u, gdsc, ahb);
    return ok;
}

static void resumeAutorefreshLocked(DadaDpu12Ctx *c) {
    if (!c || !c->mdp) return;
    const uint32_t period = (c->savedAutoref & 0xffffu) ? (c->savedAutoref & 0xffffu) : 1u;
    const uint32_t teVs = rd32(c->mdp, kIntf1TearVsync);
    wr32(c->mdp, kIntf1TearVsync, teVs | kTeConnected);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(c->mdp, kIntf1TearAutoref, period | kAutorefreshOn);
    __asm__ volatile("dsb sy" ::: "memory");
}

// Disable INTF1 autorefresh and wait for two consecutive idle line readings so the last
// automatic frame's PINGPONG_DONE interrupt has also finished (DpuCommand.h:quiet()).
static bool pauseAutorefreshLocked(DadaDpu12Ctx *c) {
    if (!c || !c->mdp) return false;
    const uint32_t teArSaved = rd32(c->mdp, kIntf1TearAutoref);
    if ((teArSaved & kAutorefreshOn) == 0u) return true;
    c->savedAutoref = teArSaved;
    const uint32_t teVsSaved = rd32(c->mdp, kIntf1TearVsync);
    wr32(c->mdp, kIntf1TearVsync, teVsSaved & ~kTeConnected);
    wr32(c->mdp, kIntf1TearAutoref, teArSaved & ~kAutorefreshOn);
    __asm__ volatile("dsb sy" ::: "memory");
    unsigned idle = 0u;
    for (uint32_t ms = 0u; idle < 2u && ms <= 84u; ms += 2u) {
        IOSleep(2);
        const uint32_t line = rd32(c->mdp, kIntf1TearSentLine) & 0xffffu;
        idle = (line == 0u || line >= c->height) ? (idle + 1u) : 0u;
    }
    wr32(c->mdp, kIntf1TearVsync, teVsSaved | kTeConnected);
    __asm__ volatile("dsb sy" ::: "memory");
    if (idle >= 2u) return true;
    printf("[dada-dpu12] autorefresh quiet timeout (line=%u): staying in automatic mode\n",
           rd32(c->mdp, kIntf1TearSentLine) & 0xffffu);
    c->demandFailed = true;
    resumeAutorefreshLocked(c);
    return false;
}

static void startFrameLocked(DadaDpu12Ctx *c) {
    if (!c || !c->mdp || !c->ppDoneBit) return;
    wr32(c->mdp, kTopIntrClear, c->ppDoneBit);
    c->frameStartedUs = nowUs();
    ++c->demandStarts;
    __atomic_store_n(&c->framePending, 1u, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(c->mdp, kCtl0Start, 1u);
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool pollDoneLocked(DadaDpu12Ctx *c) {
    if (!c || !c->mdp) return true;
    if (__atomic_load_n(&c->framePending, __ATOMIC_ACQUIRE) == 0u) return true;
    if ((rd32(c->mdp, kTopIntrStatus) & c->ppDoneBit) != 0u) {
        wr32(c->mdp, kTopIntrClear, c->ppDoneBit);
        __atomic_store_n(&c->framePending, 0u, __ATOMIC_RELEASE);
        return true;
    }
    return false;
}

static void fallBackToAutoLocked(DadaDpu12Ctx *c, uint32_t flushMask) {
    if (!c || !c->mdp) return;
    ++c->demandLost;
    printf("[dada-dpu12] PINGPONG_DONE timeout (line=%u flush=0x%x starts=%llu): fallback to autorefresh\n",
           rd32(c->mdp, kIntf1TearSentLine) & 0xffffu, rd32(c->mdp, kCtl0Flush),
           static_cast<unsigned long long>(c->demandStarts));
    __atomic_store_n(&c->framePending, 0u, __ATOMIC_RELEASE);
    c->demand = false;
    c->demandFailed = true;
    wr32(c->mdp, kCtl0SwReset, 1u);
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t us = 0u; (rd32(c->mdp, kCtl0SwReset) & 1u) != 0u && us < kResetTimeoutUs; us += 50u) {
        IODelay(50);
    }
    wr32(c->mdp, kCtl0Flush, flushMask);
    __asm__ volatile("dsb sy" ::: "memory");
    resumeAutorefreshLocked(c);
}

static void settleFrameLocked(DadaDpu12Ctx *c, uint32_t flushMask) {
    if (!c || !c->mdp || !c->demand) return;
    while (!pollDoneLocked(c)) {
        if (nowUs() - c->frameStartedUs >= kDoneTimeoutUs) {
            fallBackToAutoLocked(c, flushMask);
            return;
        }
        IODelay(100);
    }
}

// Send a single MIPI DCS write packet over DSI0's internal command FIFO.
// Caller must hold c->hwLock.
static int32_t sendDsi0DcsLocked(DadaDpu12Ctx *c, const uint8_t *bytes, uint32_t len,
                                 bool lowPower, bool keepQuietAfter) {
    if (!c || !c->mdp || !c->dsi0 || !bytes || len == 0u || len > 32u) return -1;

    const uint64_t tStart = nowUs();

    // 1. Ensure DSI0 link is quiet before DCS: settle in-flight on-demand frame or pause autorefresh.
    if (c->demand) {
        settleFrameLocked(c, 0x3u);
    } else {
        (void)pauseAutorefreshLocked(c);
    }

    // 2. Wait for DSI0 command-DMA & picture engines to be idle (up to 20 ms).
    const uint32_t busyMask = kStatusDmaBusy | kStatusPictureBusy | kStatusVideoBusy;
    uint32_t st0 = rd32(c->dsi0, kDsiStatus0);
    const uint64_t busyStart = nowUs();
    while (st0 & busyMask) {
        if (nowUs() - busyStart >= 20000ULL) {
            native_backlight_stats[15] = static_cast<int32_t>(st0);
            native_backlight_stats[9] = -2;
            __atomic_fetch_add(&native_backlight_stats[8], 1, __ATOMIC_RELAXED);
            if (!keepQuietAfter && !c->demand) resumeAutorefreshLocked(c);
            printf("[dada-bl] dsi0 busy timeout st0=0x%08x cmd=0x%02x\n", st0, bytes[0]);
            return -2;
        }
        IODelay(100);
        st0 = rd32(c->dsi0, kDsiStatus0);
    }
    native_backlight_stats[15] = static_cast<int32_t>(st0);

    // 3. Validate DSI0 host state (must be enabled in command-only mode, FIFO free, SW DMA trigger).
    const uint32_t sCtrl = rd32(c->dsi0, kDsiCtrl);
    const uint32_t sDma  = rd32(c->dsi0, kDsiCmdDmaCtrl);
    const uint32_t sDma1 = rd32(c->dsi0, kDsiDmaCtrl1);
    const uint32_t sLen  = rd32(c->dsi0, kDsiDmaLength);
    const uint32_t sIntr = rd32(c->dsi0, kDsiIntrCtrl);
    const uint32_t sTpg  = rd32(c->dsi0, kDsiTpgCtrl);
    const uint32_t sTrig = rd32(c->dsi0, kDsiTrigCtrl);

    if ((sCtrl & kCtrlRun) != (kCtrlEnable | kCtrlCommand) || sTpg != 0u ||
        (sTrig & kTrigDmaMask) != kTrigDmaSw) {
        native_backlight_stats[9] = -3;
        __atomic_fetch_add(&native_backlight_stats[8], 1, __ATOMIC_RELAXED);
        if (!keepQuietAfter && !c->demand) resumeAutorefreshLocked(c);
        printf("[dada-bl] dsi0 bad state ctrl=0x%x tpg=0x%x trig=0x%x cmd=0x%02x\n",
               sCtrl, sTpg, sTrig, bytes[0]);
        return -3;
    }

    // 4. Build MIPI DSI command DMA packet (same layout as DpuPanel.h:dcsWrite).
    uint32_t words[10] = {};
    uint32_t wordCount = 0;
    uint32_t pktBytes = 0;
    if (len <= 2u) {
        const uint32_t dt = (len == 1u) ? 0x05u : 0x15u;
        const uint32_t p1 = (len == 2u) ? (uint32_t(bytes[1]) << 8) : 0u;
        words[0] = 0x80000000u | (dt << 16) | p1 | uint32_t(bytes[0]);
        wordCount = 1u;
        pktBytes = 4u;
    } else {
        words[0] = 0xc0000000u | (0x39u << 16) | (((len >> 8) & 0xffu) << 8) | (len & 0xffu);
        wordCount = 1u + (len + 3u) / 4u;
        for (uint32_t w = 1u; w < wordCount; ++w) {
            uint32_t v = 0;
            for (uint32_t b = 0; b < 4u; ++b) {
                const uint32_t idx = 4u * (w - 1u) + b;
                v |= uint32_t(idx < len ? bytes[idx] : 0xffu) << (8u * b);
            }
            words[w] = v;
        }
        pktBytes = 4u * wordCount;
    }
    if (wordCount & 1u) {
        words[wordCount++] = 0u;  // FIFO takes word pairs; pktBytes stays the packet's length.
    }

    // 5. Load FIFO and trigger command DMA.
    wr32(c->dsi0, kDsiIntrCtrl, (sIntr & kIntEnables) | kIntDmaDone);
    wr32(c->dsi0, kDsiCtrl, sCtrl | kCtrlCommand);
    wr32(c->dsi0, kDsiTpgCtrl, kTpgFifo);
    for (uint32_t w = 0; w < wordCount; ++w) {
        wr32(c->dsi0, kDsiTpgFifo, words[w]);
    }
    wr32(c->dsi0, kDsiCmdDmaCtrl,
         (sDma & ~(kDmaBroadcast | kDmaMaster | kDmaLowPower)) |
             kDmaFromBuffer | (lowPower ? kDmaLowPower : 0u));
    wr32(c->dsi0, kDsiDmaCtrl1, sDma1 & ~kDmaCtrl1Bit);
    wr32(c->dsi0, kDsiDmaLength, pktBytes);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(c->dsi0, kDsiTrigDma, 1u);
    __asm__ volatile("dsb sy" ::: "memory");

    // 6. Wait for CMD_DMA_DONE (bit 0 of INTR_CTRL), up to 50 ms.
    const uint64_t dmaStart = nowUs();
    bool done = false;
    while (true) {
        if ((rd32(c->dsi0, kDsiIntrCtrl) & kIntDmaDone) != 0u) {
            done = true;
            break;
        }
        if (nowUs() - dmaStart >= 50000ULL) break;
        IODelay(20);
    }

    // 7. Restore DSI0 registers (only if DMA finished; if timed out, engine still owns FIFO).
    if (done) {
        wr32(c->dsi0, kDsiIntrCtrl, (sIntr & kIntEnables) | kIntDmaDone);
        wr32(c->dsi0, kDsiTpgCtrl, 0u);
        wr32(c->dsi0, kDsiFifoRst, 1u);
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(1);
        wr32(c->dsi0, kDsiFifoRst, 0u);
        wr32(c->dsi0, kDsiCmdDmaCtrl, sDma);
        wr32(c->dsi0, kDsiDmaCtrl1, sDma1);
        wr32(c->dsi0, kDsiDmaLength, sLen);
        wr32(c->dsi0, kDsiCtrl, sCtrl);
        __asm__ volatile("dsb sy" ::: "memory");
    }

    if (!keepQuietAfter && !c->demand) {
        resumeAutorefreshLocked(c);
    }

    const uint32_t elapsedUs = static_cast<uint32_t>(nowUs() - tStart);
    native_backlight_stats[14] = static_cast<int32_t>(elapsedUs);
    if (!done) {
        native_backlight_stats[9] = -4;
        __atomic_fetch_add(&native_backlight_stats[8], 1, __ATOMIC_RELAXED);
        printf("[dada-bl] dsi0 dma timeout cmd=0x%02x len=%u us=%u\n", bytes[0], len, elapsedUs);
        return -4;
    }

    native_backlight_stats[9] = 0;
    __atomic_fetch_add(&native_backlight_stats[7], 1, __ATOMIC_RELAXED);
    return 0;
}

static int32_t sendDbvLocked(DadaDpu12Ctx *c, uint32_t dbv, bool keepQuietAfter) {
    const uint8_t pkt[3] = {
        0x51u,
        static_cast<uint8_t>((dbv >> 8) & 0xffu),
        static_cast<uint8_t>(dbv & 0xffu),
    };
    const int32_t rc = sendDsi0DcsLocked(c, pkt, 3u, /*lowPower=*/false, keepQuietAfter);
    if (rc == 0) {
        c->currentDbv = dbv;
        native_backlight_stats[2] = static_cast<int32_t>(dbv);
    }
    return rc;
}

static void setPanelPowerLocked(DadaDpu12Ctx *c, bool on) {
    if (!c || !c->active || !c->dsi0 || !c->mdp) return;
    if (!on) {
        if (c->panelOff) return;
        // Turn OLED backlight to 0 and issue DCS Display Off (0x28), keeping autorefresh paused while off.
        const int32_t rcBl = sendDbvLocked(c, 0u, /*keepQuietAfter=*/true);
        const uint8_t dcsOff = 0x28u;
        const int32_t rcOff = sendDsi0DcsLocked(c, &dcsOff, 1u, /*lowPower=*/false, /*keepQuietAfter=*/true);
        if (c->irqAttached) {
            wr32(c->mdp, kIntf1TearIntrEn, 0u);
            wr32(c->mdp, kIntf1TearIntrClear, kTearRdPtrBit);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        c->panelOff = true;
        IOSleep(20);
        printf("[dada-bl] panel OFF rcBl=%d rcOff=%d savedDbv=%u\n", rcBl, rcOff, c->savedDbv);
    } else {
        c->demandFailed = false;
        if (!c->panelOff) {
            if (!c->demand) resumeAutorefreshLocked(c);
            return;
        }
        const uint8_t dcsOn = 0x29u;
        int32_t rcOn = sendDsi0DcsLocked(c, &dcsOn, 1u, /*lowPower=*/false, /*keepQuietAfter=*/true);
        if (rcOn != 0) {
            (void)enableDispCcAhb();
            IOSleep(15);
            rcOn = sendDsi0DcsLocked(c, &dcsOn, 1u, /*lowPower=*/false, /*keepQuietAfter=*/true);
        }
        IOSleep(10);
        const uint32_t targetDbv = (c->savedDbv >= kBlMinDbv) ? c->savedDbv : kBlDefaultDbv;
        const int32_t rcBl = sendDbvLocked(c, targetDbv, /*keepQuietAfter=*/true);
        if (c->demand) {
            wr32(c->mdp, kCtl0Flush, 0x3u);
            __asm__ volatile("dsb sy" ::: "memory");
            startFrameLocked(c);
            settleFrameLocked(c, 0x3u);
        } else {
            resumeAutorefreshLocked(c);
        }
        if (rcOn == 0) {
            c->panelOff = false;
            if (c->irqAttached && !__atomic_load_n(&c->irqStormed, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&c->vblankArmedWanted, __ATOMIC_ACQUIRE)) {
                wr32(c->mdp, kIntf1TearIntrClear, kTearRdPtrBit);
                __asm__ volatile("dsb sy" ::: "memory");
                wr32(c->mdp, kIntf1TearIntrEn, kTearRdPtrBit);
                __asm__ volatile("dsb sy" ::: "memory");
            }
        }
        printf("[dada-bl] panel ON rcOn=%d rcBl=%d dbv=%u demand=%u\n",
               rcOn, rcBl, targetDbv, c->demand ? 1u : 0u);
    }
}

static void flipToBootLocked(DadaDpu12Ctx *c) {
    if (!c || !c->mdp) return;
    if (c->demand) {
        settleFrameLocked(c, 0x3u);
    }
    for (uint32_t vig : kVigBase) {
        wr32(c->mdp, vig + kSsppSrc0Addr, c->bootIova);
        wr32(c->mdp, vig + kSsppYStride0, c->bootStride & 0xffffu);
        wr32(c->mdp, vig + kSsppSrcFormat, c->bootFormat);
        wr32(c->mdp, vig + kSsppUnpack, c->bootUnpack);
    }
    c->lastFormat = c->bootFormat;
    c->lastUnpack = c->bootUnpack;
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(c->mdp, kCtl0Flush, 0x3u);
    __asm__ volatile("dsb sy" ::: "memory");
    if (c->demand) {
        c->demand = false;
        resumeAutorefreshLocked(c);
    }
}

static uint32_t dbvToMilliNits(uint32_t dbv) {
    if (dbv == 0u) return 0u;
    if (dbv <= kBlMinDbv) return 2000u;
    if (dbv >= kBlMaxDbv) return 500000u;
    return 2000u + static_cast<uint32_t>((uint64_t(dbv - kBlMinDbv) * (500000u - 2000u)) / (kBlMaxDbv - kBlMinDbv));
}

static uint32_t nitsQ16ToDbv(int32_t nitsQ16) {
    if (nitsQ16 <= 0) return 0u;
    const uint32_t clamped = (static_cast<uint32_t>(nitsQ16) > kBlMaxNitsQ16)
                                 ? kBlMaxNitsQ16
                                 : static_cast<uint32_t>(nitsQ16);
    if (clamped <= kBlMinNitsQ16) return kBlMinDbv;
    return kBlMinDbv + static_cast<uint32_t>(
        (uint64_t(clamped - kBlMinNitsQ16) * (kBlMaxDbv - kBlMinDbv) + ((kBlMaxNitsQ16 - kBlMinNitsQ16) >> 1)) /
        (kBlMaxNitsQ16 - kBlMinNitsQ16));
}

static bool putU32(OSDictionary *dict, const char *key, uint32_t val) {
    OSNumber *num = OSNumber::withNumber(uint64_t(val), 32);
    const bool ok = dict && num && dict->setObject(key, num);
    OSSafeReleaseNULL(num);
    return ok;
}

static void publishBacklightLevel(IOService *svc, uint32_t dbv) {
    if (!svc) return;
    OSDictionary *params = OSDictionary::withCapacity(2);
    OSDictionary *brt = OSDictionary::withCapacity(3);
    OSDictionary *mnits = OSDictionary::withCapacity(3);
    if (params && brt && mnits &&
        putU32(brt, "min", 0u) && putU32(brt, "max", kBlMaxDbv) && putU32(brt, "value", dbv) &&
        putU32(mnits, "min", 2000u) && putU32(mnits, "max", 500000u) && putU32(mnits, "value", dbvToMilliNits(dbv)) &&
        params->setObject("brightness", brt) && params->setObject("BrightnessMilliNits", mnits)) {
        svc->setProperty("IODisplayParameters", params);
    }
    OSSafeReleaseNULL(mnits);
    OSSafeReleaseNULL(brt);
    OSSafeReleaseNULL(params);
}

static void backlightAsyncWorker(thread_call_param_t p0, thread_call_param_t) {
    auto *c = static_cast<DadaDpu12Ctx *>(p0);
    if (!c || !c->active || !c->dsi0 || !c->mdp) return;
    while (__atomic_exchange_n(&c->asyncPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
        const uint32_t dbv = __atomic_load_n(&c->asyncWantDbv, __ATOMIC_ACQUIRE);
        lockHw(c);
        if (dbv >= kBlMinDbv) c->savedDbv = dbv;
        if (c->panelOff && !c->panelBlanked && dbv >= kBlMinDbv) {
            setPanelPowerLocked(c, true);
        }
        if (!c->panelOff && dbv != c->currentDbv) {
            const int32_t rc = sendDbvLocked(c, dbv, /*keepQuietAfter=*/false);
            const uint32_t n = c->blLogCount++;
            if (n < 16u || rc != 0) {
                printf("[dada-bl] async dbv=%u rc=%d\n", dbv, rc);
            }
        }
        IOService *svc = c->blService;
        const uint32_t cur = c->panelOff ? 0u : c->currentDbv;
        unlockHw(c);
        if (svc) publishBacklightLevel(svc, cur);
    }
}

static void enqueueBacklightDbv(DadaDpu12Ctx *c, uint32_t dbv) {
    if (!c || !c->active || !c->dsi0 || !c->mdp) return;
    __atomic_store_n(&c->asyncWantDbv, dbv, __ATOMIC_RELEASE);
    __atomic_store_n(&c->asyncPending, 1u, __ATOMIC_RELEASE);
    if (c->blAsyncCall) {
        thread_call_enter(c->blAsyncCall);
    } else {
        backlightAsyncWorker(c, nullptr);
    }
}

} // namespace

// IOService masquerading as AppleARMBacklight (via getMetaClass) so iOS CoreBrightness /
// BrightnessControl discovers the built-in display backlight and routes brightness-nits here.
class DadaBacklightBase : public IOService {
    OSDeclareDefaultStructors(DadaBacklightBase)
};
OSDefineMetaClassAndStructors(DadaBacklightBase, IOService)

class DadaBacklight : public DadaBacklightBase {
public:
    static const OSMetaClass *sAppleMeta;
    const OSMetaClass *getMetaClass() const override {
        const OSMetaClass *m = __atomic_load_n(&sAppleMeta, __ATOMIC_ACQUIRE);
        return m ? m : DadaBacklightBase::getMetaClass();
    }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnSuccess;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            const int32_t raw = static_cast<int32_t>(nits->unsigned32BitValue());
            const uint32_t dbv = nitsQ16ToDbv(raw);
            if (gCtx.blLogCount < 16u) {
                printf("[dada-bl] AppleARMBacklight brightness-nits=0x%x -> dbv=%u\n",
                       static_cast<unsigned>(raw), dbv);
            }
            enqueueBacklightDbv(&gCtx, dbv);
            return kIOReturnSuccess;
        }
        if (OSNumber *lvl = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            const uint32_t raw = lvl->unsigned32BitValue();
            const uint32_t dbv = (raw > kBlMaxDbv) ? kBlMaxDbv : raw;
            if (gCtx.blLogCount < 16u) {
                printf("[dada-bl] AppleARMBacklight brightness=%u -> dbv=%u\n", raw, dbv);
            }
            enqueueBacklightDbv(&gCtx, dbv);
            return kIOReturnSuccess;
        }
        if (OSNumber *q16 = OSDynamicCast(OSNumber, dict->getObject("IOMFBBrightnessLevel"))) {
            const int32_t raw = static_cast<int32_t>(q16->unsigned32BitValue());
            (void)qcom_dsi_backlight_set_level(raw);
            return kIOReturnSuccess;
        }
        return kIOReturnSuccess;
    }
};
const OSMetaClass *DadaBacklight::sAppleMeta = nullptr;

namespace {

static void startBacklightService(DadaDpu12Ctx *c) {
    if (!c || c->blService || !c->dsi0) return;
    if (!c->blAsyncCall) {
        c->blAsyncCall = thread_call_allocate(backlightAsyncWorker, c);
    }
    unsigned blCtrl = 1u;
    PE_parse_boot_argn("backlight-control", &blCtrl, sizeof(blCtrl));
    if (blCtrl != 0u) {
        const OSSymbol *sym = OSSymbol::withCString("AppleARMBacklight");
        const OSMetaClass *appleMeta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
        OSSafeReleaseNULL(sym);
        if (appleMeta) {
            __atomic_store_n(&DadaBacklight::sAppleMeta, appleMeta, __ATOMIC_RELEASE);
        }
    }
    IOService *platform = IOService::getPlatform();
    if (!platform) return;
    DadaBacklight *svc = new DadaBacklight;
    if (!svc || !svc->init() || !svc->attach(platform) || !svc->start(platform)) {
        if (svc) {
            svc->detach(platform);
            svc->release();
        }
        printf("[dada-bl] failed to start DadaBacklight service\n");
        return;
    }
    // Publish CoreBrightness & BrightnessControl calibration/range properties (Sm8750BacklightProperties.h).
    OSDictionary *cal = OSDictionary::withCapacity(6);
    if (cal &&
        putU32(cal, "lMinProduct", kBlMinNitsQ16) && putU32(cal, "lMidProduct", kBlMidNitsQ16) &&
        putU32(cal, "lMaxProduct", kBlMaxNitsQ16) && putU32(cal, "lMinPanel", kBlMinNitsQ16) &&
        putU32(cal, "lMidPanel", kBlMidNitsQ16) && putU32(cal, "lMaxPanel", kBlMaxNitsQ16)) {
        svc->setProperty("backlight-calibration-parameters", cal);
    }
    OSSafeReleaseNULL(cal);
    const uint32_t table[3] = {kBlMinNitsQ16, kBlMidNitsQ16, kBlMaxNitsQ16};
    if (OSData *td = OSData::withBytes(table, sizeof(table))) {
        svc->setProperty("backlight-marketing-table", td);
        td->release();
    }
    const uint32_t lmax = kBlMaxNitsQ16;
    if (OSData *ld = OSData::withBytes(&lmax, sizeof(lmax))) {
        svc->setProperty("LmaxProduct", ld);
        ld->release();
    }
    svc->setProperty("LminProduct", uint64_t(kBlMinNitsQ16 >> 16), 32);
    svc->setProperty("LmidProduct", uint64_t(kBlMidNitsQ16 >> 16), 32);
    if (blCtrl != 0u) {
        svc->setProperty("backlight-control", kOSBooleanTrue);
        svc->setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
    }
    publishBacklightLevel(svc, c->currentDbv);
    svc->setName("AppleARMBacklight");
    svc->registerService();
    c->blService = svc;
    printf("[dada-bl] registered AppleARMBacklight service (meta=%s)\n",
           DadaBacklight::sAppleMeta ? "AppleARMBacklight" : "DadaBacklightBase");
}

static bool dpuStart(void *opaque, uint32_t width, uint32_t height, uint32_t hz) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c) return false;
    if (!c->hwLock) {
        c->hwLock = IOLockAlloc();
    }
    if (!c->ahbReady) {
        c->ahbReady = enableDispCcAhb();
        if (!c->ahbReady) {
            native_dpu9_stats[0] = -1;
            return false;
        }
    }
    if (!c->mdp) {
        c->mdpDesc = IOMemoryDescriptor::withPhysicalAddress(kMdssBase, kMdssBytes, kIODirectionInOut);
        c->mdpMap = c->mdpDesc ? c->mdpDesc->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (!c->mdpMap || !c->mdpMap->getVirtualAddress()) {
            if (c->mdpMap) { c->mdpMap->release(); c->mdpMap = nullptr; }
            if (c->mdpDesc) { c->mdpDesc->release(); c->mdpDesc = nullptr; }
            native_dpu9_stats[0] = -2;
            return false;
        }
        c->mdss = reinterpret_cast<volatile uint32_t *>(c->mdpMap->getVirtualAddress());
        c->mdp = c->mdss + (0x1000u >> 2);
    }
    if (!c->dsi0) {
        c->dsi0Desc = IOMemoryDescriptor::withPhysicalAddress(kDsi0Base, kDsi0Bytes, kIODirectionInOut);
        c->dsi0Map = c->dsi0Desc ? c->dsi0Desc->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (c->dsi0Map && c->dsi0Map->getVirtualAddress()) {
            c->dsi0 = reinterpret_cast<volatile uint32_t *>(c->dsi0Map->getVirtualAddress());
            native_backlight_stats[0] = 1;
            native_backlight_stats[2] = static_cast<int32_t>(c->currentDbv);
        } else {
            if (c->dsi0Map) { c->dsi0Map->release(); c->dsi0Map = nullptr; }
            if (c->dsi0Desc) { c->dsi0Desc->release(); c->dsi0Desc = nullptr; }
            native_backlight_stats[0] = -1;
        }
    }
    const uint32_t fetch = rd32(c->mdp, kCtl0FetchActive);
    if ((fetch & 0x30000u) != 0x30000u) {
        printf("[dada-dpu12] start refused: CTL0 fetch=0x%x (expected VIG0+VIG1 0x30000)\n", fetch);
        native_dpu9_stats[0] = -3;
        return false;
    }
    c->width = width ? width : 1200u;
    c->height = height ? height : 2670u;
    c->hz = hz ? hz : 120u;
    const uint32_t curAddr = rd32(c->mdp, kVigBase[0] + kSsppSrc0Addr);
    const uint32_t curStr  = rd32(c->mdp, kVigBase[0] + kSsppYStride0) & 0xffffu;
    const uint32_t curFmt  = rd32(c->mdp, kVigBase[0] + kSsppSrcFormat);
    const uint32_t curAr   = rd32(c->mdp, kIntf1TearAutoref);
    if (curAddr >= 0x80000000u) c->bootIova = curAddr;
    if (curStr >= 4800u) c->bootStride = curStr;
    if (curFmt) {
        c->bootFormat = curFmt;
        c->lastFormat = curFmt;
    }
    if (curAr & kAutorefreshOn) c->savedAutoref = curAr;
    const uint32_t pingpong = rd32(c->mdp, kIntf1Mux) & 0xfu;
    const uint32_t teEn = rd32(c->mdp, kIntf1TearCheckEn);
    unsigned onDemandArg = 1u;
    PE_parse_boot_argn("dpu-cmd-ondemand", &onDemandArg, sizeof(onDemandArg));
    c->demand = false;
    c->demandFailed = false;
    __atomic_store_n(&c->framePending, 0u, __ATOMIC_RELEASE);
    if (onDemandArg != 0u && (teEn & 1u) != 0u && pingpong <= 3u) {
        c->ppDoneBit = 1u << (8u + pingpong);
        c->demandCapable = true;
        wr32(c->mdp, kIntf1TearIrqLine, c->height + 1u);
        __asm__ volatile("dsb sy" ::: "memory");
    } else {
        c->ppDoneBit = 0u;
        c->demandCapable = false;
    }
    c->active = true;
    c->panelBlanked = false;
    c->panelOff = false;
    if (!c->irqAttached && &armcpu_spi_attach && c->mdss && c->mdp) {
        wr32(c->mdp, kIntf1TearIntrEn, 0u);
        wr32(c->mdp, kIntf1TearIntrClear, kTearRdPtrBit);
        wr32(c->mdp, kTopIntrEn, 0u);
        if (c->ppDoneBit) wr32(c->mdp, kTopIntrClear, c->ppDoneBit);
        __asm__ volatile("dsb sy" ::: "memory");
        const uint32_t mdssSt = rd32(c->mdss, kMdssIntrStatus);
        if (mdssSt == 0u) {
            uint32_t rb = 0u;
            uint64_t router = 0ULL;
            const IOReturn rc = armcpu_spi_attach(kSpiMdssIntid, false, dpuMdssIrqHandler, c, &rb, &router);
            c->irqAttached = (rc == kIOReturnSuccess);
            printf("[dada-dpu12] mdss irq spi=83 intid=%u rc=0x%x rb=0x%x router=0x%llx\n",
                   kSpiMdssIntid, static_cast<unsigned>(rc), rb, static_cast<unsigned long long>(router));
            if (c->irqAttached && __atomic_load_n(&c->vblankArmedWanted, __ATOMIC_ACQUIRE)) {
                sheng_dpu_vblank_arm(true);
            }
        } else {
            printf("[dada-dpu12] mdss irq skipped: MDSS_INTR_STATUS=0x%x\n", mdssSt);
        }
    }
    native_dpu9_stats[0] = 1;
    native_dpu9_stats[1] = static_cast<int32_t>(c->hz);
    startBacklightService(c);
    printf("[dada-dpu12] started %ux%u@%uHz boot=0x%08x str=%u fmt=0x%08x fc=%u dsi0=%u pp=%u te_en=0x%x ondemand=%u\n",
           c->width, c->height, c->hz, c->bootIova, c->bootStride, c->bootFormat,
           rd32(c->mdp, kIntf1FrameCnt), c->dsi0 ? 1u : 0u, pingpong, teEn, c->demandCapable ? 1u : 0u);
    return true;
}

static void dpuStop(void *opaque) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || !c->mdp) return;
    sheng_dpu_vblank_arm(false);
    lockHw(c);
    flipToBootLocked(c);
    c->active = false;
    unlockHw(c);
    native_dpu9_stats[0] = 0;
}

static bool dpuCanScanout(void *opaque, const native_dpu::LayerDesc *layers, uint32_t count) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || !layers || count == 0u || count > native_dpu::kMaxLayers) return false;
    // Support single active full-screen layer in BGRA8 or FP16 RGBA16Float ('RGhA').
    const native_dpu::LayerDesc *activeLayer = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        if (!layers[i].active) continue;
        if (activeLayer) return false;
        activeLayer = &layers[i];
    }
    if (!activeLayer) return false;
    const auto &l = *activeLayer;
    if (l.ubwc.active || l.video.enabled()) return false;
    if (l.format != native_dpu::kFmtBgra8 && l.format != native_dpu::kFmtRgba16f) return false;
    if (!l.iova || !l.stride || l.stride > 0xffffu || (l.stride & 63u) != 0u) return false;
    if (l.geom.scaled() || l.geom.sx != 0u || l.geom.sy != 0u || l.geom.dx != 0u || l.geom.dy != 0u) return false;
    if (l.geom.sw != c->width || l.geom.sh != c->height) return false;
    return true;
}

static bool dpuPresent(void *opaque, const native_dpu::LayerDesc *layers, uint32_t count,
                       bool fastFlip, uint64_t *outLatchHint) {
    (void)fastFlip;
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || !c->mdp || !layers || count == 0u) return false;
    const native_dpu::LayerDesc *activeLayer = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        if (layers[i].active) {
            if (activeLayer) return false;
            activeLayer = &layers[i];
        }
    }
    if (!activeLayer) return false;
    const auto &l = *activeLayer;
    const bool isBoot = (l.iova == kLegacyBootSentinel || l.iova == c->bootIova);
    const bool isFp16 = (!isBoot && l.format == native_dpu::kFmtRgba16f);
    const uint32_t iova = isBoot ? c->bootIova : l.iova;
    const uint32_t stride = isBoot ? c->bootStride : l.stride;
    const uint32_t wantFmt = isBoot ? c->bootFormat : (isFp16 ? kFmtFp16Hw : kFmtBgraHw);
    const uint32_t wantUnpk = isBoot ? c->bootUnpack : (isFp16 ? kUnpkFp16Hw : kUnpkBgraHw);

    // Ensure Adreno 830 has finished rendering THIS surface before DPU 12 scans it out.
    // Prefer per-surface IRQ-sleeping wait over full-GPU busy-spin so background apps don't stall flips.
    if (!isBoot) {
        if (l.surface.first != 0ULL && &dada_turnip_wait_surface_phys) {
            dada_turnip_wait_surface_phys(l.surface.first, 50000u);
        } else if (&native_adreno_wait_display_idle) {
            native_adreno_wait_display_idle(50000u);
        }
    }

    lockHw(c);
    if (c->panelOff) {
        setPanelPowerLocked(c, true);
    }
    // Prepare command-mode link before programming VIG0/VIG1 (DpuCommand.h:prepare()):
    // - In on-demand mode, wait for the previous CTL_START frame's PINGPONG_DONE so DPU is idle.
    // - On the first compositor frame, pause INTF1 autorefresh and switch into on-demand mode.
    // - In automatic fallback mode, wait up to one 120Hz frame for CTL0_FLUSH to clear.
    if (c->demand) {
        settleFrameLocked(c, 0x3u);
    } else if (!isBoot && c->demandCapable && !c->demandFailed) {
        if (pauseAutorefreshLocked(c)) {
            c->demand = true;
            printf("[dada-dpu12] entered on-demand command mode (ppDone=0x%x)\n", c->ppDoneBit);
        }
    } else if ((rd32(c->mdp, kCtl0Flush) & 0x3u) != 0u) {
        const uint64_t tWait = nowUs();
        while ((rd32(c->mdp, kCtl0Flush) & 0x3u) != 0u && (nowUs() - tWait) < 9000ULL) {
            IODelay(100);
        }
    }
    for (uint32_t vig : kVigBase) {
        wr32(c->mdp, vig + kSsppSrc0Addr, iova);
        wr32(c->mdp, vig + kSsppYStride0, stride & 0xffffu);
        if (wantFmt != c->lastFormat) {
            wr32(c->mdp, vig + kSsppSrcFormat, wantFmt);
        }
        if (wantUnpk != c->lastUnpack) {
            wr32(c->mdp, vig + kSsppUnpack, wantUnpk);
        }
    }
    c->lastFormat = wantFmt;
    c->lastUnpack = wantUnpk;
    if (!isBoot && l.surface.first != 0ULL) {
        c->pendingSurface = l.surface;
        __atomic_store_n(&c->pendingKey, l.surface.first, __ATOMIC_RELEASE);
    } else {
        c->pendingSurface = {};
        __atomic_store_n(&c->pendingKey, 0ULL, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&c->reservedKey, 0ULL, __ATOMIC_RELEASE);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(c->mdp, kCtl0Flush, 0x3u);
    __asm__ volatile("dsb sy" ::: "memory");
    // Commit command-mode frame (DpuCommand.h:commit()):
    // boot FB returns to automatic refresh; compositor frames trigger a single CTL0_START.
    if (c->demand) {
        if (isBoot) {
            c->demand = false;
            resumeAutorefreshLocked(c);
        } else {
            startFrameLocked(c);
        }
    }
    unlockHw(c);

    __atomic_fetch_add(&native_dpu9_stats[2], 1, __ATOMIC_RELAXED);
    if (isFp16) __atomic_fetch_add(&native_dpu9_stats[4], 1, __ATOMIC_RELAXED);
    {
        static uint64_t sWinStartUs = 0;
        static uint32_t sWinFlips = 0;
        const uint64_t tNow = nowUs();
        if (!sWinStartUs) sWinStartUs = tNow;
        ++sWinFlips;
        if (tNow - sWinStartUs >= 1000000ULL) {
            const uint64_t dtMs = (tNow - sWinStartUs) / 1000ULL;
            const uint32_t fps10 = dtMs ? static_cast<uint32_t>((uint64_t(sWinFlips) * 10000ULL) / dtMs) : 0u;
            uint64_t gn = 0, gmin = 0, gavg = 0, gmax = 0, go8 = 0;
            if (&dada_turnip_take_frame_prof) dada_turnip_take_frame_prof(&gn, &gmin, &gavg, &gmax, &go8);
            if (sWinFlips >= 15u) {
                printf("[dada-fps] %u.%u fps (%u flips/%llums) gpu(n=%llu min=%llu avg=%llu max=%llu over8ms=%llu us)\n",
                       fps10 / 10u, fps10 % 10u, sWinFlips, static_cast<unsigned long long>(dtMs),
                       static_cast<unsigned long long>(gn), static_cast<unsigned long long>(gmin),
                       static_cast<unsigned long long>(gavg), static_cast<unsigned long long>(gmax),
                       static_cast<unsigned long long>(go8));
            }
            sWinStartUs = tNow;
            sWinFlips = 0;
        }
    }
    if (outLatchHint) *outLatchHint = 0;
    return true;
}

static bool dpuBlank(void *opaque, bool blankOn) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || !c->mdp) return false;
    lockHw(c);
    if (blankOn) {
        // NativeLegacyDisplay filled bootMapping with black before calling ops->blank(true).
        // Flip VIG0/VIG1 to bootIova so panel GRAM immediately receives a black frame even before DCS 0x28.
        flipToBootLocked(c);
        c->panelBlanked = true;
    } else {
        c->panelBlanked = false;
        if (c->panelOff) {
            setPanelPowerLocked(c, true);
        }
    }
    unlockHw(c);
    return true;
}

static bool dpuPollLatched(void *opaque, uint64_t *outConfirmAbs) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || !c->mdp) return true;
    bool latched = false;
    if (c->demand) {
        // Refresh PINGPONG_DONE completion state (for dpuScanoutBusy buffer release),
        // but report the frame latched as soon as CTL0_FLUSH clears at TE so backboardd
        // can pipeline rendering the next frame in parallel with the ~4.5 ms DSI GRAM transfer.
        if (__atomic_load_n(&c->framePending, __ATOMIC_ACQUIRE) != 0u) {
            const bool ppDone = (rd32(c->mdp, kTopIntrStatus) & c->ppDoneBit) != 0u;
            const bool timedOut = !ppDone && (nowUs() - c->frameStartedUs) >= kDoneTimeoutUs;
            if (ppDone || timedOut) {
                lockHw(c);
                if (c->demand && __atomic_load_n(&c->framePending, __ATOMIC_ACQUIRE) != 0u) {
                    if (!pollDoneLocked(c) && (nowUs() - c->frameStartedUs) >= kDoneTimeoutUs) {
                        fallBackToAutoLocked(c, 0x3u);
                    }
                }
                unlockHw(c);
            }
        }
        latched = (__atomic_load_n(&c->framePending, __ATOMIC_ACQUIRE) == 0u) ||
                  ((rd32(c->mdp, kCtl0Flush) & 0x3u) == 0u);
        if (latched && __atomic_load_n(&c->pendingKey, __ATOMIC_ACQUIRE) != 0ULL) {
            lockHw(c);
            if (__atomic_load_n(&c->pendingKey, __ATOMIC_ACQUIRE) != 0ULL) {
                c->activeSurface = c->pendingSurface;
                c->pendingSurface = {};
                __atomic_store_n(&c->activeKey, c->activeSurface.first, __ATOMIC_RELEASE);
                __atomic_store_n(&c->pendingKey, 0ULL, __ATOMIC_RELEASE);
            }
            unlockHw(c);
        }
    } else {
        latched = (rd32(c->mdp, kCtl0Flush) & 0x3u) == 0u;
        if (latched && __atomic_load_n(&c->pendingKey, __ATOMIC_ACQUIRE) != 0ULL) {
            lockHw(c);
            c->activeSurface = c->pendingSurface;
            c->pendingSurface = {};
            __atomic_store_n(&c->activeKey, c->activeSurface.first, __ATOMIC_RELEASE);
            __atomic_store_n(&c->pendingKey, 0ULL, __ATOMIC_RELEASE);
            unlockHw(c);
        }
    }
    if (latched) {
        __atomic_fetch_add(&native_dpu9_stats[3], 1, __ATOMIC_RELAXED);
        if (outConfirmAbs) clock_get_uptime(outConfirmAbs);
    }
    return latched;
}

static bool dpuQuerySurfaceFences(void *opaque, const native_dpu::SurfaceKey *keys, uint32_t count,
                                  uint32_t *issued, uint32_t *retired, uint32_t *status) {
    (void)opaque;
    if (keys && count > 0u && keys[0].first != 0ULL && &dada_turnip_query_surface_fence) {
        uint32_t sub = 0u, ret = 0u;
        if (dada_turnip_query_surface_fence(keys[0].first, &sub, &ret)) {
            if (issued) *issued = sub;
            if (retired) *retired = ret;
            if (status) *status = (int32_t(ret - sub) >= 0) ? native_dpu::kFenceReadySurface : 0u;
            return true;
        }
        // Surface has no pending GPU write tracked in TurnipAdreno830 -> ready immediately.
        static volatile uint32_t sReadySeq = 0;
        const uint32_t v = __atomic_add_fetch(&sReadySeq, 1u, __ATOMIC_RELAXED);
        if (issued) *issued = v;
        if (retired) *retired = v;
        if (status) *status = native_dpu::kFenceReadySurface;
        return true;
    }
    if (&native_adreno_wait_display_idle) {
        native_adreno_wait_display_idle(50000u);
    }
    static volatile uint32_t sSeq = 0;
    const uint32_t v = __atomic_add_fetch(&sSeq, 1u, __ATOMIC_RELAXED);
    if (issued) *issued = v;
    if (retired) *retired = v;
    if (status) *status = native_dpu::kFenceReadyGlobal;
    return true;
}

static bool dpuScanoutBusy(void *opaque, uint64_t surfaceKey) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || surfaceKey == 0ULL) return false;
    // Refresh latch state if hardware already finished the pending transfer.
    if (__atomic_load_n(&c->pendingKey, __ATOMIC_ACQUIRE) != 0ULL && c->mdp) {
        const bool hwDone = c->demand
            ? (__atomic_load_n(&c->framePending, __ATOMIC_ACQUIRE) == 0u ||
               (rd32(c->mdp, kTopIntrStatus) & c->ppDoneBit) != 0u)
            : ((rd32(c->mdp, kCtl0Flush) & 0x3u) == 0u);
        if (hwDone) {
            (void)dpuPollLatched(opaque, nullptr);
        }
    }
    // In on-demand mode, once PINGPONG_DONE fires, panel GRAM holds the image and DPU
    // is no longer reading activeSurface from DRAM — only pending/reserved surfaces are busy.
    if (c->demand && __atomic_load_n(&c->framePending, __ATOMIC_ACQUIRE) == 0u) {
        return surfaceKey == __atomic_load_n(&c->reservedKey, __ATOMIC_ACQUIRE);
    }
    return surfaceKey == __atomic_load_n(&c->activeKey, __ATOMIC_ACQUIRE) ||
           surfaceKey == __atomic_load_n(&c->pendingKey, __ATOMIC_ACQUIRE) ||
           surfaceKey == __atomic_load_n(&c->reservedKey, __ATOMIC_ACQUIRE);
}

static void dpuScanoutReleased(void *opaque) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c) return;
    __atomic_store_n(&c->activeKey, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&c->pendingKey, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&c->reservedKey, 0ULL, __ATOMIC_RELEASE);
}

static uint32_t dpuActiveScanoutKeys(void *opaque, native_dpu::SurfaceKey *outKeys, uint32_t maxKeys) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || !outKeys || maxKeys == 0u) return 0u;
    lockHw(c);
    uint32_t n = 0u;
    if (c->activeSurface.first != 0ULL && n < maxKeys) outKeys[n++] = c->activeSurface;
    if (c->pendingSurface.first != 0ULL && c->pendingSurface.first != c->activeSurface.first && n < maxKeys) {
        outKeys[n++] = c->pendingSurface;
    }
    unlockHw(c);
    return n;
}

static void dpuReserveScanout(void *opaque, const native_dpu::SurfaceKey *keys, uint32_t count) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active) return;
    if (keys && count > 0u && keys[0].first != 0ULL) {
        c->reservedSurface = keys[0];
        __atomic_store_n(&c->reservedKey, keys[0].first, __ATOMIC_RELEASE);
    } else {
        c->reservedSurface = {};
        __atomic_store_n(&c->reservedKey, 0ULL, __ATOMIC_RELEASE);
    }
}

static uint32_t dpuFrameCounter(void *opaque) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    if (!c || !c->active || !c->mdp) return 0u;
    // In on-demand mode, dpuPollLatched() tracks exact PINGPONG_DONE completion directly.
    if (c->demand) return 0u;
    return rd32(c->mdp, kIntf1FrameCnt);
}

static uint32_t dpuGetRefreshRate(void *opaque) {
    auto *c = static_cast<DadaDpu12Ctx *>(opaque);
    return c ? c->hz : 120u;
}

static NativeDpuBackendOps gDadaDpu12Ops = {
    native_dpu::kBackendAbiVersionV2,
    sizeof(NativeDpuBackendOps),
    native_dpu::kCapFp16Rgha | native_dpu::kCapFastFlip,
    "dada-sm8750-dpu12",
    &gCtx,
    dpuStart,
    dpuStop,
    dpuCanScanout,
    dpuPresent,
    dpuBlank,
    dpuPollLatched,
    dpuQuerySurfaceFences,
    dpuScanoutBusy,
    dpuScanoutReleased,
    dpuActiveScanoutKeys,
    nullptr, // setRefreshRate
    dpuGetRefreshRate,
    nullptr, // scheduleVfpDcs
    nullptr, // presentWithBackground
    dpuFrameCounter,
    dpuReserveScanout,
    0u,      // internalSlotMask
    1u,      // defaultMaxLayers (strictly 1 layer: backboardd composites into 1 RGhA surface)
};

} // namespace

extern "C" int32_t qcom_dsi_backlight_set_level(int32_t level_q16) {
    auto *c = &gCtx;
    if (!c->active || !c->dsi0 || !c->mdp) return -1;

    // Keep manual slider within [kBlMinDbv, kBlMaxDbv] so 0% slider never blacks out the OLED;
    // true zero (dbv=0 + DCS 0x28) is controlled by qcom_dsi_backlight_display_power(false).
    const uint32_t clamped = (level_q16 <= 0) ? 0u :
                             (level_q16 > 0x10000 ? 0x10000u : static_cast<uint32_t>(level_q16));
    const uint32_t dbv = kBlMinDbv +
        static_cast<uint32_t>((uint64_t(clamped) * (kBlMaxDbv - kBlMinDbv) + 0x8000ULL) >> 16);

    lockHw(c);
    if (dbv >= kBlMinDbv) {
        c->savedDbv = dbv;
    }
    if (c->panelOff) {
        if (!c->panelBlanked && dbv >= kBlMinDbv) {
            setPanelPowerLocked(c, true);
        } else {
            // Remember requested brightness; unlock/wake will restore it after DCS 0x29.
            unlockHw(c);
            return 0;
        }
    }
    if (dbv == c->currentDbv) {
        unlockHw(c);
        return 0;
    }
    const int32_t rc = sendDbvLocked(c, dbv, /*keepQuietAfter=*/false);
    const uint32_t n = c->blLogCount++;
    unlockHw(c);

    if (n < 12u || rc != 0) {
        printf("[dada-bl] set_level raw=0x%x -> dbv=%u rc=%d\n",
               static_cast<unsigned>(level_q16), dbv, rc);
    }
    return rc;
}

extern "C" void qcom_dsi_backlight_display_power(bool on) {
    auto *c = &gCtx;
    if (!c->active || !c->dsi0 || !c->mdp) return;
    lockHw(c);
    setPanelPowerLocked(c, on);
    unlockHw(c);
}

extern "C" int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx) {
    auto *c = &gCtx;
    __atomic_store_n(&c->vblankCb, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&c->vblankCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&c->vblankCb, cb, __ATOMIC_RELEASE);
    return 0;
}

extern "C" void sheng_dpu_vblank_arm(bool enable) {
    auto *c = &gCtx;
    __atomic_store_n(&c->vblankArmedWanted, enable, __ATOMIC_RELEASE);
    if (!c->active || !c->mdp || !c->irqAttached || __atomic_load_n(&c->irqStormed, __ATOMIC_ACQUIRE)) return;
    if (enable) {
        wr32(c->mdp, kIntf1TearIntrClear, kTearRdPtrBit);
        __asm__ volatile("dsb sy" ::: "memory");
        wr32(c->mdp, kIntf1TearIntrEn, kTearRdPtrBit);
    } else {
        wr32(c->mdp, kIntf1TearIntrEn, 0u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" uint64_t sheng_dpu_vblank_last_abs(void) {
    return __atomic_load_n(&gCtx.vblankLastAbs, __ATOMIC_ACQUIRE);
}

extern "C" void qcom_dpu9_fuxi_backend_probe(void) {
    unsigned dpuScanout = 0;
    PE_parse_boot_argn("dpu-scanout", &dpuScanout, sizeof(dpuScanout));
    if (dpuScanout < 2u) return;
    gCtx.ahbReady = enableDispCcAhb();
    if (!gCtx.ahbReady) {
        printf("[dada-dpu12] probe aborted: DISP_CC_MDSS_AHB_CBCR did not come on\n");
        return;
    }
    if (&native_dpu_register_backend) {
        const int rc = native_dpu_register_backend(&gDadaDpu12Ops);
        printf("[dada-dpu12] registered NativeDpuBackendOps v2 rc=%d\n", rc);
    }
}
