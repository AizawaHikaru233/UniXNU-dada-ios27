// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, Qualcomm SM8750) USB 2.0 High-Speed Device Mode controller behind Apple's AppleUSBXDCI stack.
// Keeps IOUSBDeviceFamily, AppleUSBDeviceMux, configd USBDeviceConfiguration, and lockdownd untouched.
//
// SM8750 hardware facts (verified from dada-stock.dts + mainline Linux sm8750):
//   - DWC3 core:      0x0a600000 (Apple XDCI window 0x0a60c000, QSCRATCH 0x0a6f8800)
//   - Interrupt:      GIC SPI 133 -> INTID 165
//   - Apps SMMU:      0x15000000, Stream ID 0x40 (dma-coherent -> stage-1 WB+IS identity map)
//   - RPMh APPS RSC:  DRV 2 @ 0x16520000, cmd-db @ 0x81c60000 (0x20000 B), active TCS 2
//   - RPMh rails:     ldod2 (880 mV), ldog3 (1200 mV), ldof1 (880 mV), ldob15 (1800 mV), ldob5 (3104 mV), xo.lvl (3)
//   - GCC @ 0x100000: GDSCs 0x50018 (phy), 0x39004 (usb30_prim); BCRs 0x39000, 0x12000;
//                     RCGs 0x39030 (master 200 MHz = GPLL0/3), 0x39048 (mock_utmi 19.2 MHz);
//                     CBCRs 0x3908c (cfg_noc_axi), 0x39018 (master), 0x39090 (aggre_axi), 0x3902c (mock_utmi), 0x39028 (sleep)
//   - TCSR_CC:        0x0f204000 (+0x2008 usb2_clkref_en, +0x3008 usb3_clkref_en)
//   - M31 eUSB2 PHY:  0x088e3000 (qcom,sm8750-m31-eusb2-phy, FSEL 38.4 MHz = 0x6 << 4 = 0x60)
//   - PMIC Repeater:  SPMI0 @ 0xc400000 (cnfg 0xc42d000, obs 0xc440000, chn 0xc500000), PMIH010X SID 7 @ 0xfd00 (PPID 0x7fd)
#include "OriginalUsbXdciABI.h"
#include "QcomRpmh.h"
#include "AppsSmmuLock.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);

// [0] stage (<0 = failed step), [1] GSNPSID, [2] HWPARAMS0, [3] HWPARAMS3, [4] HWPARAMS7,
// [5] GDSC USB30, [6] GDSC PHY, [7] SMMU slot | bank << 16, [8] repeater status | apid << 16,
// [9] RPMh rails mask, [10] VBUS override HS_PHY_CTRL, [11] IRQ count,
// [12] powerOn calls, [13] powerOff calls, [14] controllerReset result,
// [15] DSTS at powerOn, [16] DCFG after reset, [17] GCTL after reset, [18] GUSB2PHYCFG after reset,
// [19] start result, [20] cable(true) power state result, [21] AppleUSBXDCI kext load result,
// [22] sub-error / failed register offset, [23] live DSTS, [24] live DALEPENA,
// [25] live GEVNTCOUNT, [26] live DEPCMD(EP0 OUT), [27] live SMMU GFSR, [28] live SMMU CB_FSR,
// [29] live GEVNTSIZ, [30] live DCTL, [31] M31 PHY verify failures.
volatile uint32_t native_usb_stats[32];
}

namespace {

constexpr uint64_t kCore        = 0x0a600000ULL;
constexpr uint64_t kAppleWindow = kCore + 0xc000ULL;
constexpr uint64_t kQscratch    = kCore + 0xf8800ULL;
constexpr uint64_t kGcc         = 0x00100000ULL;
constexpr uint64_t kTcsr        = 0x0f204000ULL;
constexpr uint64_t kPhy         = 0x088e3000ULL;
constexpr uint64_t kSmmu        = 0x15000000ULL;
constexpr uint64_t kRsc         = 0x16520000ULL;
constexpr uint64_t kCmdDb       = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize   = 0x20000u;
constexpr uint32_t kIrq         = 133u + 32u;  // GIC SPI 133 -> INTID 165
constexpr uint32_t kSid         = 0x40u;
constexpr unsigned kOwnedTcs    = 2u;          // SM8750 apps_rsc_drv2 active TCS 0..2

struct Region {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

Region gGcc, gScratch, gPhy, gTcsr, gSmmu, gGlobals;
IOBufferMemoryDescriptor *gSmmuTable;
unsigned gSmmuBank, gSmmuPages, gSmmuPageWords = 1024u;

void stage(int value) {
    __atomic_store_n(&native_usb_stats[0], static_cast<uint32_t>(value), __ATOMIC_RELEASE);
}

inline void barrier() {
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t value, unsigned ms) {
    for (unsigned i = 0; i < ms * 10u; ++i) {
        if ((*reg & mask) == value) return true;
        IODelay(100);
    }
    return (*reg & mask) == value;
}

bool gccUpdate32(volatile uint32_t *reg, uint32_t clearMask, uint32_t setMask) {
    AppsSmmuLock guard;
    if (!guard.ready()) return false;
    *reg = (*reg & ~clearMask) | setMask;
    barrier();
    return true;
}

// Vote SM8750 USB power rails + XO + optional interconnect BCM via RPMh APPS RSC DRV 2.
bool powerRails() {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return false;
    Region dbw = {}, rsc = {};
    bool ok = mapRegion(dbw, kCmdDb, kCmdDbSize) && mapRegion(rsc, kRsc, 0x10000);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
            const uint32_t w = dbw.va[i / 4];
            memcpy(db + i, &w, 4);
        }
        const uint32_t drvId = rsc.va[0] ? rsc.va[0] : (3u << 16);
        const QcomRscLayout layout = qcom_rsc_layout(drvId);
        AppsSmmuLock guard;
        if (!guard.ready()) {
            ok = false;
        } else {
            auto send = [&](uint32_t address, uint32_t value) {
                QcomRpmhWrite writes[16];
                const unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, &address, &value, 1, writes, 16);
                for (unsigned i = 0; i < n; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
                barrier();
                // Wait up to 5 ms for TCS done bit, then finish cleanly.
                for (unsigned w = 0; w < 50; ++w) {
                    if (rsc.va[(0xd00 + layout.irq_status) / 4] & (1u << kOwnedTcs)) break;
                    IODelay(100);
                }
                const unsigned m = qcom_rpmh_finish(&layout, kOwnedTcs, writes, 16);
                for (unsigned i = 0; i < m; ++i) rsc.va[(0xd00 + writes[i].offset) / 4] = writes[i].value;
                barrier();
            };
            static const struct { const char *name; uint32_t mv; } rails[] = {
                {"ldod2", 880},
                {"ldog3", 1200},
                {"ldof1", 880},
                {"ldob15", 1800},
                {"ldob5", 3104},
            };
            for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); ++i) {
                QcomRpmhResource res;
                if (qcom_cmd_db_find(db, kCmdDbSize, rails[i].name, &res)) {
                    native_usb_stats[22] = 0x100u | i;
                    ok = false;
                    break;
                }
                send(res.address + 8, 7);            // LDO HPM mode
                send(res.address, rails[i].mv);      // voltage (mV)
                send(res.address + 4, 1);            // enable
                native_usb_stats[9] = native_usb_stats[9] | (1u << i);
            }
            QcomRpmhResource res;
            if (ok && !qcom_cmd_db_find(db, kCmdDbSize, "xo.lvl", &res)) {
                send(res.address, 3);
                native_usb_stats[9] = native_usb_stats[9] | (1u << 8);
            } else if (ok) {
                native_usb_stats[22] = 0x110u;
                ok = false;
            }
            // Optional NOC BCM bandwidth vote for USB-DDR path (don't fail if BCM name differs).
            static const char *const kBcms[] = {"SN2", "SN0", "CN0"};
            for (unsigned i = 0; ok && i < sizeof(kBcms) / sizeof(kBcms[0]); ++i) {
                if (!qcom_cmd_db_find(db, kCmdDbSize, kBcms[i], &res)) {
                    uint32_t vote = 0x400u;
                    if (res.level_count >= 3 && (res.levels[0] | (uint32_t)res.levels[1] << 16) && res.levels[2]) {
                        const uint64_t unit = res.levels[0] | (uint32_t)res.levels[1] << 16;
                        const uint64_t x = (((2500000ull * res.levels[2] + 15) / 16) * 1000 + unit - 1) / unit;
                        vote = x < 1 ? 1 : x > 0x3fff ? 0x3fff : static_cast<uint32_t>(x);
                    }
                    send(res.address, (1u << 30) | (1u << 29) | (vote << 14) | vote);
                    native_usb_stats[9] = native_usb_stats[9] | (1u << (16 + i));
                    break;
                }
            }
        }
    }
    if (dbw.map) dbw.map->release();
    if (rsc.map) rsc.map->release();
    IOFreeData(db, kCmdDbSize);
    return ok;
}

bool gdscEnable(uint32_t offset, unsigned statIndex) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!gccUpdate32(reg, 1u, 1u << 11)) return false;  // clear SW_COLLAPSE, set RETAIN_FF_ENABLE
    // SM8750 USB GDSCs use POLL_CFG_GDSCR (PWR_ON bit 31 in CFG_GDSCR at +4, or GDSCR bit 31).
    bool ok = false;
    for (unsigned i = 0; i < 1000; ++i) {
        if ((*reg & 0x80000000u) || (reg[1] & 0x80000000u)) {
            ok = true;
            break;
        }
        IODelay(100);
    }
    native_usb_stats[statIndex] = (*reg & 0x80000000u) ? *reg : reg[1];
    if (!ok) native_usb_stats[22] = offset;
    return ok;
}

bool branchEnable(uint32_t offset, bool allowHwcg = false) {
    volatile uint32_t *reg = gGcc.va + offset / 4;
    if (!gccUpdate32(reg, 0u, 1u)) return false;
    if (waitBits(reg, 0x80000000u, 0u, 100)) return true;
    // BRANCH_HALT_VOTED with hwcg_bit=1 can report CLK_OFF=1 while idle if HW_CTL is set.
    if (allowHwcg && (*reg & 3u) == 3u) return true;
    native_usb_stats[22] = offset;
    return false;
}

bool rcgSet(uint32_t cmd, uint32_t cfg) {
    volatile uint32_t *c = gGcc.va + cmd / 4;
    if ((c[1] & 0x71fu) == cfg) return true;
    c[1] = (c[1] & ~0x71fu) | cfg;
    barrier();
    c[0] = c[0] | 1u;
    barrier();
    const bool ok = waitBits(c, 1u, 0u, 10);
    if (!ok) native_usb_stats[22] = cmd;
    return ok;
}

bool clocksAndResets(bool keepPhy) {
    volatile uint32_t *coreBcr = gGcc.va + 0x39000 / 4;
    volatile uint32_t *phyBcr  = gGcc.va + 0x12000 / 4;
    if (!keepPhy) {
        *coreBcr = *coreBcr | 1u; barrier(); IODelay(20);
        *coreBcr = *coreBcr & ~1u; barrier();
    }
    // SM8750 GCC: master_clk_src 0x39030 = 200 MHz (GPLL0 src 1, half-div 5 -> /3); mock_utmi 0x39048 = BI_TCXO (0).
    if (!rcgSet(0x39030, (1u << 8) | 5u) || !rcgSet(0x39048, 0u)) return false;
    if (!branchEnable(0x3908c, true) || !branchEnable(0x39018) || !branchEnable(0x39090, true) ||
        !branchEnable(0x3902c) || !branchEnable(0x39028)) {
        return false;
    }
    // SM8750 TCSR_CC @ 0x0f204008: usb2_clkref_en = +0x2000 (0x0f206008), usb3_clkref_en = +0x3000 (0x0f207008).
    gTcsr.va[0x2008 / 4] = gTcsr.va[0x2008 / 4] | 1u;
    gTcsr.va[0x3008 / 4] = gTcsr.va[0x3008 / 4] | 1u;
    barrier();
    if (!keepPhy) {
        *phyBcr = *phyBcr | 1u; barrier(); IODelay(150);
        *phyBcr = *phyBcr & ~1u; barrier();
    }
    return true;
}

// SPMI0 arbiter v7 (spmi0_bus @ 0xc400000, EE 0) for PMIH010X eUSB2 repeater (SID 7, peripheral 0xfd -> PPID 0x7fd).
struct Spmi {
    volatile uint32_t *core, *cnfg, *obs, *chn;
    int apid;
};

uint32_t spmiCmd(uint8_t op, uint8_t addr) {
    return (static_cast<uint32_t>(op) << 27) | (static_cast<uint32_t>(addr) << 4);
}

bool spmiWait(volatile uint32_t *ch) {
    for (unsigned i = 0; i < 100; ++i) {
        const uint32_t status = ch[2];
        if (status) return status == 1u;
        IODelay(10);
    }
    return false;
}

bool spmiRead(const Spmi &s, uint8_t addr, uint8_t *out) {
    volatile uint32_t *ch = s.obs + (0x20u * static_cast<uint32_t>(s.apid)) / 4;
    ch[0] = spmiCmd(1, addr);
    if (!spmiWait(ch)) return false;
    *out = static_cast<uint8_t>(ch[6]);
    return true;
}

bool spmiWrite(const Spmi &s, uint8_t addr, uint8_t value) {
    volatile uint32_t *ch = s.chn + (0x1000u * static_cast<uint32_t>(s.apid)) / 4;
    ch[4] = value;
    barrier();
    ch[0] = spmiCmd(0, addr);
    return spmiWait(ch);
}

bool repeaterInit(bool keepPhy) {
    Region core = {}, cnfg = {}, obs = {}, chn = {};
    if (!mapRegion(core, 0xc400000, 0x3000) || !mapRegion(cnfg, 0xc42d000, 0x4000)) {
        native_usb_stats[22] = 0x601u;
        return false;
    }
    Spmi s = {core.va, cnfg.va, nullptr, nullptr, -1};
    const uint32_t count = core.va[0x4 / 4] & 0x7ffu;
    for (uint32_t i = 0; i < count && i < 1024; ++i) {
        const uint32_t map = core.va[(0x2000 + 4 * i) / 4];
        if (((map >> 8) & 0xfffu) != 0x7fdu) continue;  // PMIH010X SID 7, peripheral 0xfd
        const int owner = static_cast<int>(cnfg.va[i] & 7u);
        if (s.apid < 0 || owner == 0) s.apid = static_cast<int>(i);
    }
    bool ok = s.apid >= 0 &&
              mapRegion(obs, 0xc440000, ((0x20ull * static_cast<uint32_t>(s.apid + 1)) + 0xfffull) & ~0xfffull) &&
              mapRegion(chn, 0xc500000, 0x1000ull * static_cast<uint32_t>(s.apid + 1));
    if (ok) {
        s.obs = obs.va;
        s.chn = chn.va;
        if (!keepPhy) {
            // dada-stock.dts eusb2-repeater@fd00 qcom,param-override-seq (device mode tuning)
            static const struct { uint8_t offset, value; } kDadaRepeaterTune[] = {
                {0x50, 0x00}, {0x51, 0x0a}, {0x52, 0x01}, {0x53, 0x01},
                {0x54, 0x03}, {0x55, 0x03}, {0x56, 0x00}, {0x57, 0x03},
                {0x58, 0x02}, {0x59, 0x03}, {0x5a, 0x01}, {0x5b, 0x02},
            };
            bool wrOk = spmiWrite(s, 0x46, 0x80);  // EN_CTL1 = BIT(7)
            for (const auto &t : kDadaRepeaterTune) wrOk = wrOk && spmiWrite(s, t.offset, t.value);
            wrOk = wrOk && spmiWrite(s, 0xe8, 0x00) && spmiWrite(s, 0xed, 0x00);  // device mode (F_CLK_19P2M_EN = 0)
            if (!wrOk) native_usb_stats[22] = 0x602u;
            IODelay(50);
        }
        uint8_t status = 0;
        const bool rdOk = spmiRead(s, 0x08, &status);
        native_usb_stats[8] = status | (static_cast<uint32_t>(s.apid) << 16);
        // Even if write was restricted by TZ, proceed if repeater status bit 7 (OK) is already asserted.
        ok = rdOk && ((status & 0x80u) != 0u);
        if (!ok) native_usb_stats[22] = rdOk ? (0x610u | status) : 0x603u;
    } else {
        native_usb_stats[22] = (s.apid < 0) ? 0x604u : 0x605u;
    }
    Region *regions[] = {&core, &cnfg, &obs, &chn};
    for (Region *r : regions) {
        if (r->map) r->map->release();
    }
    return ok;
}

// SM8750 M31 eUSB2 HS PHY (drivers/phy/qualcomm/phy-qcom-m31-eusb2.c, 38.4 MHz FSEL = 0x6 << 4 = 0x60).
void initM31Eusb2Phy() {
    static const struct { uint16_t offset; uint8_t mask, value; } kM31Init[] = {
        // Setup sequence
        {0x094, 0x02, 0x02},  // USB_PHY_CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN = 1
        {0x050, 0x02, 0x02},  // USB_PHY_UTMI_CTRL5: POR = 1
        {0x054, 0x01, 0x01},  // USB_PHY_HS_PHY_CTRL_COMMON0: PHY_ENABLE = 1
        {0x154, 0x01, 0x00},  // USB_PHY_CFG1: PLL_EN = 0
        {0x0b8, 0x01, 0x01},  // USB_PHY_FSEL_SEL: FSEL_SEL = 1
        // FSEL = 38.4 MHz (6 << 4 = 0x60)
        {0x054, 0x70, 0x60},  // USB_PHY_HS_PHY_CTRL_COMMON0: FSEL = 0x6
        // Override sequence
        {0x16c, 0x0c, 0x00},  // USB_PHY_XCFGI_39_32: HSTX_PE = 0
        {0x17c, 0x0f, 0x07},  // USB_PHY_XCFGI_71_64: HSTX_SWING = 7
        {0x168, 0x07, 0x00},  // USB_PHY_XCFGI_31_24: HSTX_SLEW = 0
        {0x15c, 0x03, 0x00},  // USB_PHY_XCFGI_7_0: PLL_LOCK_TIME = 0
        // Reset release sequence
        {0x064, 0x08, 0x08},  // USB_PHY_HS_PHY_CTRL2: USB2_SUSPEND_N_SEL = 1
        {0x064, 0x04, 0x04},  // USB_PHY_HS_PHY_CTRL2: USB2_SUSPEND_N = 1
        {0x03c, 0x01, 0x01},  // USB_PHY_UTMI_CTRL0: SLEEPM = 1
        {0x054, 0x02, 0x02},  // USB_PHY_HS_PHY_CTRL_COMMON0: SIDDQ_SEL = 1
        {0x054, 0x04, 0x00},  // USB_PHY_HS_PHY_CTRL_COMMON0: SIDDQ = 0
        {0x050, 0x02, 0x00},  // USB_PHY_UTMI_CTRL5: POR = 0
        {0x064, 0x08, 0x00},  // USB_PHY_HS_PHY_CTRL2: USB2_SUSPEND_N_SEL = 0
        {0x094, 0x02, 0x00},  // USB_PHY_CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN = 0
    };
    volatile uint32_t *phyBcr = gGcc.va + 0x12000 / 4;
    *phyBcr = *phyBcr | 1u; barrier(); IODelay(150);
    *phyBcr = *phyBcr & ~1u; barrier(); IODelay(100);
    uint32_t fails = 0;
    for (const auto &w : kM31Init) {
        volatile uint32_t *reg = gPhy.va + w.offset / 4;
        const uint32_t next = (*reg & ~static_cast<uint32_t>(w.mask)) | w.value;
        *reg = next;
        barrier();
        if ((*reg & w.mask) != w.value) ++fails;
    }
    native_usb_stats[31] = fails;
    IOSleep(2);
}

// Select UTMI clock (USB 2.0 High-Speed mode without QMP USB3 PIPE clock).
void selectUtmiClock() {
    volatile uint32_t *cfg = gScratch.va + 0x8 / 4;
    *cfg = *cfg | (1u << 8); barrier(); IOSleep(1);
    *cfg = *cfg | 1u | (1u << 3); barrier(); IOSleep(1);
    *cfg = *cfg & ~(1u << 8); barrier();
}

void vbusOverride(bool on) {
    volatile uint32_t *ss = gScratch.va + 0x30 / 4;
    volatile uint32_t *hs = gScratch.va + 0x10 / 4;
    const uint32_t ssBits = 1u << 24;
    const uint32_t hsBits = (1u << 20) | (1u << 28);
    if (on) {
        *ss = *ss | ssBits;
        *hs = *hs | hsBits;
    } else {
        *ss = *ss & ~ssBits;
        *hs = *hs & ~hsBits;
    }
    barrier();
    native_usb_stats[10] = *hs;
}

// Stage-1 coherent WB+IS identity map (64 GiB via 1 GiB blocks) for Apps SMMU stream 0x40.
// AppleUSBXDCI does no explicit cache maintenance because Apple Silicon fabric is coherent.
constexpr uint32_t kCbSctlr = 0x0, kCbTcr2 = 0x10, kCbTtbr0 = 0x20, kCbTtbr1 = 0x28, kCbTcr = 0x30,
                   kCbMair0 = 0x38, kCbMair1 = 0x3c, kCbFsr = 0x58, kCbTlbiAsid = 0x610,
                   kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;

bool smmuIdentity() {
    uint64_t mapSize = 0x100000ULL;  // SM8750 apps_smmu reg = <0x15000000 0x100000>
    if (!mapRegion(gSmmu, kSmmu, mapSize)) { native_usb_stats[22] = 0x501u; return false; }
    AppsSmmuLock guard;
    if (!guard.ready()) { native_usb_stats[22] = 0x502u; return false; }
    const uint32_t idr0 = gSmmu.va[0x20 / 4], idr1 = gSmmu.va[0x24 / 4], idr2 = gSmmu.va[0x28 / 4];
    const uint32_t oas = (idr2 >> 4) & 7u;
    unsigned groups = idr0 & 255u;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const unsigned pageSize = (idr1 >> 31) ? 65536u : 4096u;
    const uint64_t needed = static_cast<uint64_t>(pages + banks) * pageSize;
    if (!groups || banks < 2 || banks > 128 || pages > 256 || needed > 0x400000ULL) {
        native_usb_stats[22] = 0x503u;
        printf("[dada-usb] SMMU unsupported idr0=%#x idr1=%#x idr2=%#x groups=%u banks=%u pages=%u pg=%u\n",
               idr0, idr1, idr2, groups, banks, pages, pageSize);
        return false;
    }
    if (needed > mapSize) {
        gSmmu.map->release();
        gSmmu = {};
        mapSize = needed;
        if (!mapRegion(gSmmu, kSmmu, mapSize)) { native_usb_stats[22] = 0x509u; return false; }
    }
    const unsigned pageWords = pageSize / 4u;
    const uint32_t gr1Off = pageSize;
    uint64_t used[2] = {};
    unsigned slot = 0xffffffffu;
    unsigned existingSlot = 0xffffffffu;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = gSmmu.va[(0x800 + 4 * i) / 4];
        if (!(smr & 0x80000000u)) {
            if (slot == 0xffffffffu) slot = i;
            continue;
        }
        const uint32_t s2cr = gSmmu.va[(0xc00 + 4 * i) / 4];
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((smr ^ kSid) & 0xffffu & ~mask) == 0u) {
            if (mask == 0u) {
                // Exact match left by bootloader/UEFI: reclaim this SMR slot cleanly.
                existingSlot = i;
                printf("[dada-usb] reclaiming existing SMR[%u] smr=%#x s2cr=%#x\n", i, smr, s2cr);
                continue;
            }
            printf("[dada-usb] stream 0x40 covered by masked SMR[%u] smr=%#x s2cr=%#x\n", i, smr, s2cr);
            native_usb_stats[22] = 0x504u;
            return false;
        }
        if (((s2cr >> 16) & 3u) == 0u) used[(s2cr & 127u) / 64u] |= 1ull << ((s2cr & 127u) % 64u);
    }
    if (existingSlot != 0xffffffffu) slot = existingSlot;
    if (slot == 0xffffffffu) { native_usb_stats[22] = 0x505u; return false; }

    unsigned bank = 0xffffffffu;
    for (unsigned b = banks - 1; b-- > 0;) {
        if ((used[b / 64] >> (b % 64)) & 1u) continue;
        if (gSmmu.va[(pages + b) * pageWords] & 1u) continue;
        bank = b;
        break;
    }
    if (bank == 0xffffffffu) { native_usb_stats[22] = 0x506u; return false; }

    gSmmuTable = IOBufferMemoryDescriptor::withOptions(
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096, 4096);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) { native_usb_stats[22] = 0x507u; return false; }
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    bzero(table, 4096);
    // T0SZ=28 (64 GiB), level-1 1 GiB blocks for [2 GiB .. 64 GiB), Normal WB Inner-Shareable, AF=1, AP=RW.
    for (uint64_t i = 2; i < 64; ++i) {
        table[i] = (i << 30) | (1ull << 10) | (3ull << 8) | (1ull << 6) | 1ull;
    }
    for (uintptr_t at = reinterpret_cast<uintptr_t>(table); at < reinterpret_cast<uintptr_t>(table) + 4096; at += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    barrier();
    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);

    volatile uint32_t *cb = gSmmu.va + (pages + bank) * pageWords;
    gSmmu.va[(gr1Off + 0x800 + 4 * bank) / 4] = 1u;                             // CBA2R: AArch64
    gSmmu.va[(gr1Off + 4 * bank) / 4] = (1u << 16) | (0xfu << 12) | (3u << 8);  // CBAR: S1 with S2 bypass
    cb[kCbTcr2 / 4] = oas | (7u << 15);
    cb[kCbTcr / 4] = 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);    // 4 KiB, IS WB walks, EPD1=1
    cb[kCbTtbr0 / 4] = static_cast<uint32_t>(tablePa);
    cb[kCbTtbr0 / 4 + 1] = static_cast<uint32_t>(tablePa >> 32);
    cb[kCbTtbr1 / 4] = 0u;
    cb[kCbTtbr1 / 4 + 1] = 0u;
    cb[kCbMair0 / 4] = 0xffu;                                                   // attr 0: Normal WB-RWA
    cb[kCbMair1 / 4] = 0u;
    barrier();
    cb[kCbTlbiAsid / 4] = 0u;
    cb[kCbTlbSync / 4] = 0u;
    barrier();
    for (unsigned i = 0; i < 1000 && (cb[kCbTlbStatus / 4] & 1u); ++i) IODelay(10);
    cb[kCbFsr / 4] = cb[kCbFsr / 4];
    cb[kCbSctlr / 4] = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12);     // M, TRE, AFE, CFRE, ASIDPNE
    barrier();
    gSmmu.va[(0xc00 + 4 * slot) / 4] = bank;                                    // S2CR -> translate to bank
    barrier();
    gSmmu.va[(0x800 + 4 * slot) / 4] = 0x80000000u | kSid;                      // SMR valid + SID 0x40
    barrier();
    gSmmu.va[0x70 / 4] = 0u;                                                    // TLBGSYNC
    for (unsigned i = 0; i < 10000 && (gSmmu.va[0x74 / 4] & 1u); ++i) IODelay(1);

    gSmmuBank = bank;
    gSmmuPages = pages;
    gSmmuPageWords = pageWords;
    native_usb_stats[7] = slot | (bank << 16);
    const bool ok = (cb[kCbSctlr / 4] & 1u) != 0u &&
                    (gSmmu.va[(0xc00 + 4 * slot) / 4] & 255u) == bank &&
                    gSmmu.va[(0x800 + 4 * slot) / 4] == (0x80000000u | kSid);
    if (!ok) {
        native_usb_stats[22] = 0x508u;
        printf("[dada-usb] SMMU readback mismatch sctlr=%#x s2cr=%#x smr=%#x\n",
               cb[kCbSctlr / 4], gSmmu.va[(0xc00 + 4 * slot) / 4], gSmmu.va[(0x800 + 4 * slot) / 4]);
    }
    return ok;
}

bool bringUp() {
    unsigned keepPhyArg = 0;
    PE_parse_boot_argn("usb-keep-phy", &keepPhyArg, sizeof keepPhyArg);
    const bool keepPhy = keepPhyArg != 0u;

    stage(1);
    if (!mapRegion(gGcc, kGcc, 0x60000) ||
        !mapRegion(gTcsr, kTcsr, 0x4000) ||
        !mapRegion(gPhy, kPhy, 0x1000) ||
        !mapRegion(gScratch, kQscratch & ~0xfffull, 0x1000)) {
        stage(-1);
        return false;
    }
    gScratch.va += (kQscratch & 0xfffu) / 4;

    stage(2);
    if (!powerRails()) { stage(-2); return false; }

    stage(3);
    if (!gdscEnable(0x50018, 6) || !gdscEnable(0x39004, 5)) { stage(-3); return false; }

    stage(4);
    if (!clocksAndResets(keepPhy)) { stage(-4); return false; }

    stage(5);
    if (!smmuIdentity()) { stage(-5); return false; }

    stage(6);
    if (!repeaterInit(keepPhy)) { stage(-6); return false; }

    stage(7);
    if (!keepPhy) initM31Eusb2Phy();
    selectUtmiClock();

    stage(8);
    Region window = {};
    if (!mapRegion(window, kAppleWindow, 0x1000)) { stage(-8); return false; }
    const uint32_t id = window.va[0x120 / 4];
    native_usb_stats[1] = id;
    window.map->release();
    const uint32_t hi = id & 0xffff0000u;
    if (hi != 0x55330000u && hi != 0x33310000u && hi != 0x33320000u && hi != 0x33330000u) {
        native_usb_stats[22] = id;
        stage(-9);
        return false;
    }

    stage(9);
    return true;
}

}  // namespace

// Provider nub supplying AppleUSBXDCI's MMIO window and GIC SPI 165 interrupt.
class DadaDwc3Nub;
static DadaDwc3Nub *volatile gActiveNub;
static volatile uint64_t gLastUsbIrqTicks;
static bool gLineAttached;

class DadaDwc3Nub : public IOService {
    OSDeclareDefaultStructors(DadaDwc3Nub)
    IOInterruptAction action = nullptr;
    OSObject *target = nullptr;
    void *refcon = nullptr;
    bool enabled = false;

    static void primary(void *) {
        DadaDwc3Nub *self = gActiveNub;
        native_usb_stats[11] = native_usb_stats[11] + 1u;
        gLastUsbIrqTicks = mach_continuous_time();
        if (self && self->action) self->action(self->target, self->refcon, self, 0);
    }

    void unmask() {
        if (gActiveNub == this) armcpu_spi_mask(kIrq, !enabled);
    }

public:
    static void route(DadaDwc3Nub *nub) {
        armcpu_spi_mask(kIrq, true);
        gActiveNub = nub;
        __asm__ volatile("dmb ish" ::: "memory");
        if (nub) nub->unmask();
    }

    IOReturn getInterruptType(int source, int *type) override {
        if (source != 0 || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source != 0 || !handler) return kIOReturnNoInterrupt;
        if (action) return kIOReturnNoResources;
        target = owner;
        refcon = context;
        action = handler;
        enabled = false;
        __asm__ volatile("dmb ish" ::: "memory");
        if (!gLineAttached) {
            if (armcpu_spi_attach(kIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
                action = nullptr;
                return kIOReturnNoResources;
            }
            gLineAttached = true;
        }
        unmask();
        return kIOReturnSuccess;
    }

    IOReturn unregisterInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        unmask();
        action = nullptr;
        target = nullptr;
        refcon = nullptr;
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = true;
        unmask();
        return kIOReturnSuccess;
    }

    IOReturn disableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled = false;
        unmask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(DadaDwc3Nub, IOService)

class DadaDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(DadaDwc3Xdci)

    uint32_t readReg(uint32_t offset) {
        return (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4];
    }

    void writeReg(uint32_t offset, uint32_t value) {
        (*reinterpret_cast<volatile uint32_t **>(reinterpret_cast<uint8_t *>(this) + 0x450))[offset / 4] = value;
        barrier();
    }

public:
    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        *reinterpret_cast<IOMemoryMap **>(self + 0x448) = map;
        *reinterpret_cast<uint64_t *>(self + 0x450) = map->getVirtualAddress();
        return AppleUSBXDCI::start(provider);
    }

    // Return false so IOUSBDeviceController builds its configuration list without an IOPort transport object.
    bool XDCI_KEEP_CONFIGURATIONS() override { return false; }
    bool XDCI_TRANSPORT_ACTIVE() override { return true; }
    uint32_t XDCI_DESIRED_POWER() override { return AppleUSBXDCI::XDCI_DESIRED_POWER(); }

    IOReturn XDCI_POWER_ON() override {
        native_usb_stats[12] = native_usb_stats[12] + 1u;
        vbusOverride(true);
        native_usb_stats[15] = readReg(0x70c);
        return kIOReturnSuccess;
    }

    IOReturn XDCI_POWER_OFF() override {
        native_usb_stats[13] = native_usb_stats[13] + 1u;
        vbusOverride(false);
        return kIOReturnSuccess;
    }

    // One event buffer / interrupter; fields[1] (power-down scale) and fields[2] (nump) are filled in reset.
    void XDCI_PARAMETERS() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        fields[0] = 1;
        fields[1] = 0;
        fields[2] = 4;
        fields[3] = 4;
    }

    IOReturn XDCI_CONTROLLER_RESET() override {
        const IOReturn result = AppleUSBXDCI::XDCI_CONTROLLER_RESET();
        native_usb_stats[14] = static_cast<uint32_t>(result);
        if (result != kIOReturnSuccess) return result;
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x2628);
        const uint32_t gctl = readReg(0x110);
        fields[1] = gctl >> 19;
        // PRTCAPDIR = Device (2 << 12)
        writeReg(0x110, (gctl & ~(3u << 12)) | (2u << 12));
        // Compute max RX burst (nump) from RAM2 size and MDWIDTH.
        const uint32_t hw0 = readReg(0x140), hw6 = readReg(0x158), hw7 = readReg(0x15c);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xffu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram2 = hw7 >> 16;
        const uint32_t nump = (ram2 * mdwidth / 8u > 40u) ? ((ram2 * mdwidth / 8u - 40u) / 1024u) : 1u;
        fields[2] = (nump > 16u) ? 16u : (nump ? nump : 1u);
        native_usb_stats[2] = hw0;
        native_usb_stats[3] = readReg(0x14c);
        native_usb_stats[4] = hw7;
        // snps,dis_u2_susphy_quirk & snps,dis_enblslpm_quirk: never suspend M31 eUSB2 PHY clock.
        writeReg(0x200, readReg(0x200) & ~((1u << 6) | (1u << 8)));
        writeReg(0x2c0, readReg(0x2c0) & ~(1u << 17));
        // High-Speed USB 2.0 Device mode (DCFG.DEVSPD = 0).
        writeReg(0x700, readReg(0x700) & ~7u);
        native_usb_stats[16] = readReg(0x700);
        native_usb_stats[17] = readReg(0x110);
        native_usb_stats[18] = readReg(0x200);
        return result;
    }

    IOReturn cable(bool connected) { return changePowerStateTo(connected ? 4 : 0); }

    uint32_t XDCI_PERIODIC_USAGE() override {
        return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x58c) != 0u;
    }

    void XDCI_PERIODIC_SET(uint32_t) override {}
};
OSDefineMetaClassAndStructors(DadaDwc3Xdci, AppleUSBXDCI)

static DadaDwc3Xdci *gController;
static DadaDwc3Nub *gDeviceNub;
static thread_call_t gHotplugCall;
static bool gHadActiveSession;
static uint32_t gHotplugCycles;

static void usbHotplugPoll(thread_call_param_t, thread_call_param_t) {
    if (gController && gGlobals.va) {
        const uint32_t dsts = gGlobals.va[0x70c / 4];
        const uint32_t lnk = (dsts >> 18) & 0xFu;
        const uint64_t now = mach_continuous_time();
        const uint64_t last = gLastUsbIrqTicks;
        uint64_t deltaNs = 0;
        if (last && now > last) absolutetime_to_nanoseconds(now - last, &deltaNs);
        if (lnk == 0u && native_usb_stats[11] > 50u && deltaNs < 3ULL * 1000000000ULL) {
            gHadActiveSession = true;
        } else if (gHadActiveSession && deltaNs >= 5ULL * 1000000000ULL &&
                   (lnk == 3u || lnk == 4u || lnk == 5u)) {
            gHadActiveSession = false;
            ++gHotplugCycles;
            IOLog("DadaUsbDwc3: host disconnect detected (lnk=%u, cycle=%u) -> re-arming XDCI\n",
                  lnk, gHotplugCycles);
            (void)gController->cable(false);
            IOSleep(200);
            (void)gController->cable(true);
        }
    }
    if (gHotplugCall) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
        thread_call_enter_delayed(gHotplugCall, deadline);
    }
}

extern "C" bool dada_dwc3_bring_up(void) {
    return bringUp();
}

extern "C" void dada_dwc3_publish(void) {
    do {
        if (!mapRegion(gGlobals, kAppleWindow, 0x1000)) { stage(-17); break; }
        OSData *zero = OSData::withBytes("\0\0\0\0", 1);
        DadaDwc3Nub *nub = OSTypeAlloc(DadaDwc3Nub);
        IOService *platform = IOService::getPlatform();
        IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, 0x1000);
        const OSObject *rangeObj = range;
        OSArray *ranges = range ? OSArray::withObjects(&rangeObj, 1) : nullptr;
        if (!nub || !nub->init() || !ranges || !zero || !platform) {
            OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero); OSSafeReleaseNULL(nub);
            stage(-12);
            break;
        }
        nub->setDeviceMemory(ranges);
        nub->setName("usb-drd0");
        nub->setProperty("bus-number", zero);
        // Default "standardMuxOnly" (verified working on iOS 27 with AppleUSBDeviceMux only).
        // Overridable via boot-arg usb-cfg=2 (muxNcm) or usb-cfg=3 (stdMuxPTPEthValIDA).
        unsigned cfgMode = 0;
        PE_parse_boot_argn("usb-cfg", &cfgMode, sizeof cfgMode);
        const char *cfgStr = (cfgMode == 2u) ? "muxNcm" :
                             (cfgMode == 3u) ? "stdMuxPTPEthValIDA" : "standardMuxOnly";
        nub->setProperty("configuration-string", const_cast<char *>(cfgStr), static_cast<unsigned>(strlen(cfgStr) + 1));
        nub->setProperty("u1-init-disable", true);
        nub->setProperty("u2-init-disable", true);
        if (!nub->attach(platform)) {
            OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(range); OSSafeReleaseNULL(zero); OSSafeReleaseNULL(nub);
            stage(-13);
            break;
        }
        nub->registerService();
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(range);
        OSSafeReleaseNULL(zero);

        gDeviceNub = nub;
        gActiveNub = nub;
        __asm__ volatile("dmb ish" ::: "memory");
        stage(10);

        DadaDwc3Xdci *controller = OSTypeAlloc(DadaDwc3Xdci);
        if (!controller || !controller->init()) { OSSafeReleaseNULL(controller); stage(-14); break; }
        if (!controller->attach(nub)) { OSSafeReleaseNULL(controller); stage(-15); break; }
        const bool started = controller->start(nub);
        native_usb_stats[19] = started ? 1u : 0u;
        if (!started) { controller->detach(nub); OSSafeReleaseNULL(controller); stage(-16); break; }
        gController = controller;
        stage(11);

        DadaDwc3Nub::route(nub);
        // Announce USBHost cable to IOResources so configd USBDeviceConfiguration & lockdownd launch.
        IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
        native_usb_stats[20] = static_cast<uint32_t>(controller->cable(true));
        unsigned hotplug = 1u;
        PE_parse_boot_argn("usb-hotplug", &hotplug, sizeof hotplug);
        if (hotplug && !gHotplugCall) {
            gHotplugCall = thread_call_allocate(usbHotplugPoll, nullptr);
            if (gHotplugCall) {
                uint64_t deadline = 0;
                clock_interval_to_deadline(4000, kMillisecondScale, &deadline);
                thread_call_enter_delayed(gHotplugCall, deadline);
            }
        }
        stage(12);
    } while (false);
}

extern "C" bool dada_usb_is_plugged(void) {
    if (!gGlobals.va || native_usb_stats[11] == 0u) return false;
    const uint64_t last = gLastUsbIrqTicks;
    if (last == 0u) return false;
    const uint64_t now = mach_continuous_time();
    uint64_t deltaNs = 0;
    if (now > last) absolutetime_to_nanoseconds(now - last, &deltaNs);
    return deltaNs < 12ULL * 1000000000ULL;
}

extern "C" size_t dada_usb_snap_line(char *out, size_t cap) {
    if (!out || !cap) return 0;
    if (gGlobals.va) {
        native_usb_stats[23] = gGlobals.va[0x70c / 4];  // DSTS
        native_usb_stats[24] = gGlobals.va[0x720 / 4];  // DALEPENA
        native_usb_stats[25] = gGlobals.va[0x40c / 4];  // GEVNTCOUNT
        native_usb_stats[26] = gGlobals.va[0x80c / 4];  // DEPCMD(0)
        native_usb_stats[29] = gGlobals.va[0x408 / 4];  // GEVNTSIZ
        native_usb_stats[30] = gGlobals.va[0x704 / 4];  // DCTL
    }
    if (gSmmu.va) {
        native_usb_stats[27] = gSmmu.va[0x48 / 4];  // GFSR
        native_usb_stats[28] = gSmmu.va[(gSmmuPages + gSmmuBank) * gSmmuPageWords + 0x58 / 4];  // CB_FSR
    }
    const int n = snprintf(
        out, cap,
        "st=%d id=%x sub=%x rails=%x gdsc=%x/%x smmu=%x(gf=%x cf=%x) rep=%x phyf=%u vbus=%x "
        "load=%x start=%u pwr=%u/%u/%x rst=%x irq=%u dsts=%x dctl=%x dcfg=%x ep=%x ev=%x/%x ep0=%x",
        static_cast<int>(native_usb_stats[0]),
        native_usb_stats[1],
        native_usb_stats[22],
        native_usb_stats[9],
        native_usb_stats[5], native_usb_stats[6],
        native_usb_stats[7], native_usb_stats[27], native_usb_stats[28],
        native_usb_stats[8], native_usb_stats[31],
        native_usb_stats[10],
        native_usb_stats[21], native_usb_stats[19],
        native_usb_stats[12], native_usb_stats[13], native_usb_stats[20],
        native_usb_stats[14], native_usb_stats[11],
        native_usb_stats[23], native_usb_stats[30], native_usb_stats[16],
        native_usb_stats[24], native_usb_stats[25], native_usb_stats[29],
        native_usb_stats[26]);
    return n > 0 ? static_cast<size_t>(n) : 0;
}
