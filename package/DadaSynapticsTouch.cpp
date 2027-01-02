// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-kernel Synaptics S3910P TouchComm (TCM) SPI touch driver for Xiaomi 15 (dada, SM8750).
// Hardware facts (Xiaomi 15 stock DTB):
//   - Supplies: RPMh cmd-db @ 0x81c60000 + APPS RSC DRV 2 @ 0x16520000 (v3): ldob12 (1.8 V iovdd), ldob16 (3.0 V avdd)
//   - Clocks: GCC @ 0x00100000 QUP1 wrapper AHB/core + SE2 SPI clock
//   - Pins (TLMM @ 0x0f100000): GPIO 40..43 SPI (func 1 qup1_se2), GPIO 161 reset (active-low), GPIO 162 IRQ (active-low)
//   - Serial engine: qupv3_se2_spi @ 0x00a88000 (FIFO mode with automatic Mode-0 GPIO bitbang fallback when ABL leaves SE2 in GSI mode)
//   - Coordinates: Synaptics S3910P native 1200x2670, scaled to NativeHidInput's 30480x20320 logical space via seqlock.
//   - Gated by boot-arg dadatouch=1 (or touch-hid=1).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

extern "C" {
// Shared seqlock touch contract consumed by ShengHidInput/NativeHidInput.cpp:
volatile uint32_t native_touch_seq;
volatile uint32_t native_touch_count;
volatile uint32_t native_touch_hid_reports;
volatile int native_touch_xs[12];
volatile int native_touch_ys[12];
volatile int native_touch_ids[12];

// Telemetry fields printed by LegacyDisplayProbe.cpp [fuxi-snap-io]:
volatile uint32_t native_touch_contacts;
volatile int native_touch_last_x;
volatile int native_touch_last_y;
volatile uint32_t native_touch_irq_stats[4];
void sm8750_gpu_input_boost(void) __attribute__((weak_import));
void dada_cpu_input_boost(void) __attribute__((weak_import));
void dada_cpu_launch_boost(uint32_t ms) __attribute__((weak_import));
void dada_touch_display_power(bool on);
}

namespace {
struct Window { IOMemoryMap *map; vm_offset_t va; };
Window gTlmm, gGcc, gSe, gRsc, gCmdDb;
uint64_t gCntFrq = 19200000ULL;
volatile uint32_t gDisplayOn = 1u;
volatile uint32_t gNeedResetOnWake = 0u;

void (*volatile gTouchSink)(void *);
void *volatile gTouchSinkContext;

inline uint32_t rd(vm_offset_t addr) { return *reinterpret_cast<volatile uint32_t *>(addr); }
inline void wr(vm_offset_t addr, uint32_t val) { *reinterpret_cast<volatile uint32_t *>(addr) = val; }

inline uint64_t cntpct() {
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

void sleepUs(uint32_t us) { IODelay(us); }
void sleepMs(uint32_t ms) { IOSleep(ms); }

bool mapMmio(Window &w, uint64_t phys, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    w.map = mem ? mem->map(kIOMapAnywhere | cache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? w.map->getVirtualAddress() : 0;
    return w.va != 0;
}

// ---- TLMM GPIOs (SM8750 sun-tlmm @ 0x0f100000) ----
constexpr uint64_t kTlmmPhys = 0x0f100000ULL, kTlmmSize = 0x102000ULL;
constexpr unsigned kPinMiso = 40, kPinMosi = 41, kPinClk = 42, kPinCs = 43;
constexpr unsigned kPinReset = 161, kPinInt = 162, kPinFuncSpi = 1;
constexpr unsigned kPullNone = 0, kPullDown = 1;

inline vm_offset_t gpioCfg(unsigned pin) { return gTlmm.va + 0x1000UL * pin; }
inline vm_offset_t gpioIo(unsigned pin) { return gTlmm.va + 0x1000UL * pin + 4; }
void gpioConfigure(unsigned pin, unsigned func, unsigned pull, unsigned ma, bool output) {
    wr(gpioCfg(pin), pull | (func << 2) | ((ma / 2 - 1) << 6) | (output ? (1u << 9) : 0u));
}
void gpioSet(unsigned pin, bool high) { wr(gpioIo(pin), high ? 2u : 0u); }
bool gpioGet(unsigned pin) { return (rd(gpioIo(pin)) & 1u) != 0; }
void gpioOutput(unsigned pin, bool high, unsigned pull, unsigned ma) {
    gpioSet(pin, high);
    gpioConfigure(pin, 0, pull, ma, true);
}

// ---- RPMh Supplies (cmd-db @ 0x81c60000, APPS RSC DRV 2 @ 0x16520000) ----
constexpr uint64_t kCmdDbPhys = 0x81c60000ULL, kCmdDbSize = 0x20000ULL;
constexpr uint64_t kRscPhys = 0x16520000ULL, kRscSize = 0x10000ULL;
constexpr uint32_t kTcsBase = 0xd00;
constexpr uint32_t kTcsIrqEnable = 0x00, kTcsIrqStatus = 0x04, kTcsIrqClear = 0x08;
constexpr uint32_t kTcsControlEnable = 1u << 16, kTcsControlTrigger = 1u << 24;
constexpr uint32_t kMsgIdWrite4 = 0x10008, kMsgIdResponse = 0x100;
constexpr uint32_t kVrmVoltage = 0, kVrmEnable = 4, kVrmMode = 8, kVrmModeLdoHpm = 7;

struct TcsRegs { uint32_t wait, control, status, cmdEnable, msgid, addr, data, cmdSize; };
TcsRegs gTcs = { 0x10, 0x14, 0x18, 0x1c, 0x30, 0x34, 0x38, 20 };
inline vm_offset_t tcsReg(uint32_t off) { return gRsc.va + kTcsBase + off; }

struct CmdDbSlave { uint16_t id, headerOffset, dataOffset, count, version, reserved[3]; };
struct CmdDbHeader { uint32_t version; uint8_t magic[4]; CmdDbSlave slave[8]; uint32_t checksum, reserved; };
struct CmdDbEntry { char id[8]; uint32_t priority[2]; uint32_t address; uint16_t length, offset; };

uint32_t rpmhAddress(const char *name) {
    const auto *db = reinterpret_cast<const CmdDbHeader *>(gCmdDb.va);
    if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
        printf("[dada-touch] cmd-db bad magic %02x %02x %02x %02x\n", db->magic[0], db->magic[1], db->magic[2], db->magic[3]);
        return 0;
    }
    char id[8] = {};
    strlcpy(id, name, sizeof(id));
    const uint8_t *dbData = reinterpret_cast<const uint8_t *>(db) + sizeof(CmdDbHeader);
    for (unsigned s = 0; s < 8; ++s) {
        const CmdDbSlave &sl = db->slave[s];
        if (sl.id == 0 || static_cast<uint32_t>(sl.headerOffset) >= kCmdDbSize - 0x1000 || sl.count > 512) continue;
        const auto *entries = reinterpret_cast<const CmdDbEntry *>(dbData + sl.headerOffset);
        for (unsigned i = 0; i < sl.count; ++i) {
            if (memcmp(entries[i].id, id, sizeof(id)) == 0) return entries[i].address;
        }
    }
    return 0;
}

bool rpmhWait(uint32_t reg, uint32_t mask, uint32_t value) {
    for (int i = 0; i < 2000; ++i) {
        if ((rd(tcsReg(reg)) & mask) == value) return true;
        sleepUs(100);
    }
    return false;
}

bool rpmhWrite(const uint32_t *address, const uint32_t *data, unsigned count) {
    uint32_t irqEn = rd(tcsReg(kTcsIrqEnable));
    for (int i = 0; rd(tcsReg(gTcs.status)) == 0; ++i) {
        if (i > 2000) return false;
        sleepUs(100);
    }
    wr(tcsReg(gTcs.control), rd(tcsReg(gTcs.control)) & ~kTcsControlTrigger);
    wr(tcsReg(gTcs.control), rd(tcsReg(gTcs.control)) & ~kTcsControlEnable);
    wr(tcsReg(kTcsIrqClear), 1);
    for (unsigned i = 0; i < count; ++i) {
        wr(tcsReg(gTcs.msgid + gTcs.cmdSize * i), kMsgIdWrite4 | kMsgIdResponse);
        wr(tcsReg(gTcs.addr + gTcs.cmdSize * i), address[i]);
        wr(tcsReg(gTcs.data + gTcs.cmdSize * i), data[i]);
    }
    wr(tcsReg(gTcs.wait), (1u << count) - 1);
    wr(tcsReg(gTcs.cmdEnable), (1u << count) - 1);
    wr(tcsReg(kTcsIrqEnable), irqEn | 1u);
    wr(tcsReg(gTcs.control), kTcsControlEnable);
    wr(tcsReg(gTcs.control), kTcsControlEnable | kTcsControlTrigger);
    bool done = rpmhWait(kTcsIrqStatus, 1u, 1u);
    wr(tcsReg(gTcs.control), rd(tcsReg(gTcs.control)) & ~kTcsControlTrigger);
    wr(tcsReg(gTcs.control), rd(tcsReg(gTcs.control)) & ~kTcsControlEnable);
    wr(tcsReg(gTcs.cmdEnable), 0);
    wr(tcsReg(gTcs.wait), 0);
    wr(tcsReg(kTcsIrqClear), 1);
    wr(tcsReg(kTcsIrqEnable), irqEn);
    return done;
}

void ldoOn(const char *name, uint32_t mv) {
    uint32_t base = rpmhAddress(name);
    if (!base || ((base >> 16) & 0xf) != 4) {
        printf("[dada-touch] RPMh missing %s (%#x)\n", name, base);
        return;
    }
    uint32_t addr[3] = { base + kVrmVoltage, base + kVrmEnable, base + kVrmMode };
    uint32_t data[3] = { mv, 1u, kVrmModeLdoHpm };
    bool ok = rpmhWrite(addr, data, 3);
    printf("[dada-touch] %s %u mV (%#x): %s\n", name, mv, base, ok ? "ok" : "timeout");
}

void suppliesOn() {
    uint32_t id = rd(gRsc.va);
    if (((id >> 16) & 0xff) >= 3) {
        gTcs = { 0x20, 0x24, 0x28, 0x2c, 0x34, 0x38, 0x3c, 24 };
    }
    ldoOn("ldob12", 1800);
    ldoOn("ldob16", 3000);
}

// ---- Clocks (SM8750 GCC @ 0x00100000) ----
constexpr uint64_t kGccPhys = 0x00100000ULL, kGccSize = 0x60000ULL;
constexpr uint32_t kVoteQup1Core2x = 1u << 18, kVoteQup1Core = 1u << 19;
constexpr uint32_t kVoteQup1MAhb = 1u << 20, kVoteQup1SAhb = 1u << 21, kVoteQup1S2 = 1u << 24;
constexpr uint32_t kClockOff = 1u << 31, kXoHz = 19200000;
uint32_t gSeSourceHz = 0, gSeClockSel = 0;

uint32_t rcgRate(uint32_t cfg, uint32_t m, uint32_t notNMinusM) {
    static const uint32_t kParent[8] = { kXoHz, 600000000, 0, 0, 0, 0, 300000000, 0 };
    uint64_t hz = kParent[(cfg >> 8) & 7];
    uint32_t div = cfg & 0x1f, mode = (cfg >> 12) & 3;
    if (div) hz = hz * 2 / (div + 1);
    if (mode) {
        uint32_t n = (~notNMinusM & 0xffff) + (m & 0xffff);
        if (n) hz = hz * (m & 0xffff) / n;
    }
    return (uint32_t)hz;
}

bool clocksOn() {
    uint32_t post = (rd(gGcc.va + 0x1828c) & 0xf) + 1;
    wr(gGcc.va + 0x52008, rd(gGcc.va + 0x52008) | kVoteQup1Core2x | kVoteQup1Core | kVoteQup1MAhb | kVoteQup1SAhb);
    if (rd(gGcc.va + 0x188d4) & 1u) {
        for (uint32_t lvl = 0; lvl < 8; ++lvl) {
            uint32_t hz = rcgRate(rd(gGcc.va + 0x188dc + 4 * lvl), rd(gGcc.va + 0x1891c + 4 * lvl),
                                  rd(gGcc.va + 0x1895c + 4 * lvl)) / post;
            if (hz >= 4000000 && (gSeSourceHz == 0 || hz < gSeSourceHz)) {
                gSeSourceHz = hz;
                gSeClockSel = lvl;
            }
        }
        if (!gSeSourceHz) return false;
    } else {
        wr(gGcc.va + 0x188c4, (rd(gGcc.va + 0x188c4) & ~0x371fu) | 1u);
        wr(gGcc.va + 0x188c0, rd(gGcc.va + 0x188c0) | 1u);
        for (int i = 0; i < 500 && (rd(gGcc.va + 0x188c0) & 1u); ++i) sleepUs(10);
        if (rd(gGcc.va + 0x188c0) & 1u) return false;
        gSeSourceHz = kXoHz / post;
        gSeClockSel = 0;
    }
    wr(gGcc.va + 0x52008, rd(gGcc.va + 0x52008) | kVoteQup1S2);
    for (int i = 0; i < 1000; ++i) {
        if (!((rd(gGcc.va + 0x23140) | rd(gGcc.va + 0x23144) | rd(gGcc.va + 0x1827c)) & kClockOff)) return true;
        sleepUs(10);
    }
    return false;
}

// ---- GENI SPI @ 0x00a88000 + GPIO Bitbang Mode 0 Fallback ----
constexpr uint64_t kSePhys = 0x00a88000ULL, kSeSize = 0x4000ULL;
constexpr uint32_t kMCmdDone = 1u << 0, kMCmdCancel = 1u << 4, kMCmdAbort = 1u << 5;
constexpr uint32_t kMErrors = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29);
uint32_t gFifoDepth = 0;
bool gUseBitbang = false;
uint64_t gBitbangHalfTicks = 3;

const char *geniSpiInit(uint32_t hz) {
    if (((rd(gSe.va + 0x068) >> 8) & 0xff) != 1) return "no SPI firmware";
    if (rd(gSe.va + 0x064) & 1u) return "FIFO disabled (GSI mode)";
    gFifoDepth = (rd(gSe.va + 0xe24) >> 16) & 0x3f;
    if (gFifoDepth < 4) return "no FIFO";
    wr(gSe.va + 0xe18, 0);
    wr(gSe.va + 0x618, 0xffffffffu);
    wr(gSe.va + 0x648, 0xffffffffu);
    wr(gSe.va + 0xc44, 0xffffffffu);
    wr(gSe.va + 0xd44, 0xffffffffu);
    wr(gSe.va + 0x028, rd(gSe.va + 0x028) | 0x7fu);
    wr(gSe.va + 0xe30, rd(gSe.va + 0xe30) | 0xfu);
    wr(gSe.va + 0x024, 0x7fu);
    wr(gSe.va + 0x020, 1u);
    wr(gSe.va + 0x258, rd(gSe.va + 0x258) & ~1u);
    wr(gSe.va + 0x810, gFifoDepth - 3);
    wr(gSe.va + 0x814, gFifoDepth - 2);
    wr(gSe.va + 0x80c, 0);
    wr(gSe.va + 0xe1c, rd(gSe.va + 0xe1c) | 0xfu);
    wr(gSe.va + 0x614, rd(gSe.va + 0x614) | 0x7fc0007fu);
    wr(gSe.va + 0x22c, 0);
    wr(gSe.va + 0x250, 0);
    wr(gSe.va + 0x224, 0);
    wr(gSe.va + 0x230, 0);
    wr(gSe.va + 0x24c, 0);
    wr(gSe.va + 0x25c, rd(gSe.va + 0x25c) & ~2u);
    wr(gSe.va + 0x278, 0);
    wr(gSe.va + 0x260, 0x0007f8feu);
    wr(gSe.va + 0x264, 0x000ffefeu);
    wr(gSe.va + 0x284, 0x0007f8feu);
    wr(gSe.va + 0x288, 0x000ffefeu);
    wr(gSe.va + 0x254, 0);
    wr(gSe.va + 0x268, 4u);
    uint32_t div = (gSeSourceHz + hz - 1) / hz;
    wr(gSe.va + 0x07c, gSeClockSel & 7u);
    wr(gSe.va + 0x048, ((div ? div : 1u) << 4) | 1u);
    return nullptr;
}

void geniDrain(uint8_t *rx, uint32_t len, uint32_t *got) {
    uint32_t st = rd(gSe.va + 0x804);
    uint32_t words = st & 0x01ffffffu;
    uint32_t bytes = words * 4;
    if (st & 0x80000000u) {
        uint32_t valid = (st >> 28) & 7u;
        if (valid && valid < 4) bytes -= (4 - valid);
    }
    for (uint32_t i = 0; i < words; ++i) {
        uint32_t w = rd(gSe.va + 0x780);
        for (int j = 0; j < 4 && bytes; ++j, --bytes) {
            if (*got < len) {
                if (rx) rx[*got] = (uint8_t)(w >> (8 * j));
                (*got)++;
            }
        }
    }
}

void geniRecover() {
    wr(gSe.va + 0x604, 1u << 2);
    for (int i = 0; i < 2000 && !(rd(gSe.va + 0x610) & kMCmdCancel); ++i) sleepUs(100);
    if (!(rd(gSe.va + 0x610) & kMCmdCancel)) {
        wr(gSe.va + 0x604, 1u << 1);
        for (int i = 0; i < 2000 && !(rd(gSe.va + 0x610) & kMCmdAbort); ++i) sleepUs(100);
    }
    for (int i = 0; i < 64 && (rd(gSe.va + 0x804) & 0x01ffffffu); ++i) (void)rd(gSe.va + 0x780);
    wr(gSe.va + 0x618, 0xffffffffu);
}

bool geniTransfer(const uint8_t *tx, uint8_t *rx, uint32_t len) {
    uint32_t sent = 0, got = 0, st = 0;
    for (int i = 0; rd(gSe.va + 0x040) & 1u; ++i) {
        if (i > 2000) { geniRecover(); break; }
        sleepUs(100);
    }
    wr(gSe.va + 0x618, 0xffffffffu);
    wr(gSe.va + 0x26c, len);
    wr(gSe.va + 0x270, len);
    wr(gSe.va + 0x600, 3u << 27);
    uint64_t deadline = cntpct() + (gCntFrq / 5);  // 200 ms
    while (cntpct() < deadline) {
        while (sent < len && (rd(gSe.va + 0x800) & 0x0fffffffu) + 1 < gFifoDepth) {
            uint32_t w = 0;
            for (int j = 0; j < 4 && sent < len; ++j, ++sent) {
                w |= (uint32_t)(tx ? tx[sent] : 0xffu) << (8 * j);
            }
            wr(gSe.va + 0x700, w);
        }
        st = rd(gSe.va + 0x610);
        geniDrain(rx, len, &got);
        if (st & kMErrors) break;
        if (st & kMCmdDone) {
            geniDrain(rx, len, &got);
            wr(gSe.va + 0x618, st);
            if (got == len) return true;
            break;
        }
    }
    geniRecover();
    return false;
}

void bitbangInit() {
    gpioOutput(kPinCs, true, kPullNone, 6);
    gpioOutput(kPinClk, false, kPullNone, 6);
    gpioOutput(kPinMosi, true, kPullNone, 6);
    gpioConfigure(kPinMiso, 0, kPullDown, 2, false);
}

inline void bitbangWait() {
    const uint64_t until = cntpct() + gBitbangHalfTicks;
    while (cntpct() < until) {}
}

void bitbangSelect(bool on) {
    if (on) {
        gpioSet(kPinCs, false);
        (void)gpioGet(kPinCs);
        bitbangWait();
    } else {
        (void)gpioGet(kPinMiso);
        bitbangWait();
        gpioSet(kPinCs, true);
        (void)gpioGet(kPinCs);
    }
}

void bitbangBytes(const uint8_t *tx, uint8_t *rx, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        uint8_t out = tx ? tx[i] : 0xffu, in = 0;
        for (int bit = 7; bit >= 0; --bit) {
            gpioSet(kPinMosi, ((out >> bit) & 1u) != 0);
            (void)gpioGet(kPinMiso);
            bitbangWait();
            gpioSet(kPinClk, true);
            (void)gpioGet(kPinClk);
            bitbangWait();
            in = static_cast<uint8_t>((static_cast<unsigned>(in) << 1) | (gpioGet(kPinMiso) ? 1u : 0u));
            gpioSet(kPinClk, false);
        }
        if (rx) rx[i] = in;
    }
}

bool spiTransfer(const uint8_t *tx, uint8_t *rx, uint32_t len) {
    if (gUseBitbang) {
        bitbangSelect(true);
        bitbangBytes(tx, rx, len);
        bitbangSelect(false);
        return true;
    }
    return geniTransfer(tx, rx, len);
}

// ---- Synaptics TouchComm (TCM) ----
constexpr uint8_t kTcmMarker = 0xa5;
constexpr uint8_t kCmdIdentify = 0x02, kCmdEnableReport = 0x05, kCmdDisableReport = 0x06;
constexpr uint8_t kCmdRunApplication = 0x14, kCmdGetAppInfo = 0x20, kCmdGetDynCfg = 0x23;
constexpr uint8_t kCmdSetDynCfg = 0x24, kCmdGetTouchCfg = 0x25, kCmdExitDeepSleep = 0x2d;
constexpr uint8_t kDcWakeupGesture = 0x09, kDcScanMode = 0xf2;
constexpr uint8_t kStatusIdle = 0x00, kStatusOk = 0x01, kStatusBusy = 0x02, kStatusContinued = 0x03, kStatusInvalid = 0xff;
constexpr uint8_t kReportIdentify = 0x10, kReportTouch = 0x11, kReportXiaomiFrame = 0xc0;
constexpr uint8_t kModeApplication = 0x01;
constexpr uint32_t kTcmMaxPayload = 4096, kTcmOneRead = 1024, kMaxObjects = 10;

uint8_t gMsg[kTcmMaxPayload + 8];
uint8_t gTouchCfg[256];
uint32_t gTouchCfgSize = 0, gMaxX = 1200, gMaxY = 2670, gMaxObjects = kMaxObjects;
uint32_t gPendingPayload = 0;
uint8_t gPendingCode = 0;
uint32_t gMessages = 0, gTouchReports = 0, gBadReads = 0, gTouchesLogged = 0;

inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

bool tcmRead(uint8_t *code, uint32_t *length) {
    static uint8_t first[64];
    if (gUseBitbang) {
        bitbangSelect(true);
        bitbangBytes(nullptr, first, 4);
        if (first[0] != kTcmMarker) {
            bitbangSelect(false);
            ++gBadReads;
            return false;
        }
        *code = first[1];
        uint32_t payload = le16(first + 2);
        *length = 0;
        if (*code == kStatusContinued && gPendingPayload != 0 && gPendingPayload <= kTcmMaxPayload) {
            gMsg[0] = first[2];
            gMsg[1] = first[3];
            bitbangBytes(nullptr, gMsg + 2, gPendingPayload - 2 + 1);
            bitbangSelect(false);
            *code = gPendingCode;
            *length = gPendingPayload;
            gPendingPayload = 0;
            return true;
        }
        if (*code == kStatusContinued || payload > kTcmMaxPayload) {
            bitbangBytes(nullptr, gMsg, 2048);
            bitbangSelect(false);
            return false;
        }
        if (payload + 1 > kTcmOneRead) {
            gPendingCode = *code;
            bitbangSelect(false);
            for (int tries = 0;; ++tries) {
                uint8_t lead[2];
                if (tries == 200) {
                    gPendingPayload = payload;
                    ++gBadReads;
                    return false;
                }
                sleepUs(100);
                bitbangSelect(true);
                bitbangBytes(nullptr, lead, 2);
                if (lead[0] == kTcmMarker && lead[1] == kStatusContinued) break;
                bitbangSelect(false);
            }
        }
        bitbangBytes(nullptr, gMsg, payload + 1);
        bitbangSelect(false);
        if (*code == kStatusContinued) { ++gBadReads; return false; }
        *length = payload;
        return true;
    }

    if (!spiTransfer(nullptr, first, sizeof(first))) return false;
    if (first[0] != kTcmMarker) { ++gBadReads; return false; }
    *code = first[1];
    *length = 0;
    if (*code == kStatusContinued) { ++gBadReads; return false; }
    uint32_t payload = le16(first + 2);
    if (*code == kStatusIdle || *code == kStatusBusy || *code == kStatusInvalid || payload == 0) return true;
    if (payload > kTcmMaxPayload) return false;
    uint32_t total = 4 + payload + 1;
    if (total <= sizeof(first)) {
        memcpy(gMsg, first + 4, payload);
    } else {
        uint32_t have = (uint32_t)sizeof(first) - 4;
        uint32_t rest = total - (uint32_t)sizeof(first);
        memcpy(gMsg, first + 4, have);
        if (!spiTransfer(nullptr, gMsg + have - 2, rest + 2)) return false;
        if (gMsg[have - 2] != kTcmMarker || gMsg[have - 1] != kStatusContinued) { ++gBadReads; return false; }
        memcpy(gMsg + have - 2, first + 4 + have - 2, 2);
    }
    *length = payload;
    return true;
}

bool tcmWrite(uint8_t cmd, const uint8_t *payload, uint32_t len) {
    uint8_t out[64];
    if (len + 3 > sizeof(out)) return false;
    out[0] = cmd;
    out[1] = (uint8_t)len;
    out[2] = (uint8_t)(len >> 8);
    if (len) memcpy(out + 3, payload, len);
    return spiTransfer(out, nullptr, len + 3);
}

bool tcmWaitFor(uint8_t want, uint32_t *len, uint32_t ms) {
    uint64_t deadline = cntpct() + (gCntFrq * ms) / 1000ULL;
    while (cntpct() < deadline) {
        uint8_t code = 0;
        if (gpioGet(kPinInt)) { sleepUs(500); continue; }
        if (!tcmRead(&code, len)) { sleepMs(1); continue; }
        if (code == want) return true;
    }
    return false;
}

bool tcmCommand(uint8_t cmd, const uint8_t *payload, uint32_t plen, uint32_t *len) {
    return tcmWrite(cmd, payload, plen) && tcmWaitFor(kStatusOk, len, 500);
}

bool tcmProbe() {
    gpioSet(kPinReset, false);
    sleepMs(10);
    gpioSet(kPinReset, true);
    sleepMs(200);

    uint32_t len = 0;
    bool ok = tcmWaitFor(kReportIdentify, &len, 1000);
    if (!ok) {
        if (!tcmWrite(kCmdIdentify, nullptr, 0)) return false;
        ok = tcmWaitFor(kStatusOk, &len, 500);
    }
    if (!ok || len < 2) {
        printf("[dada-touch] identify failed (int=%u)\n", gpioGet(kPinInt) ? 1u : 0u);
        return false;
    }
    if (len >= 22) {
        char part[17];
        memcpy(part, gMsg + 2, 16);
        part[16] = 0;
        uint32_t build = static_cast<uint32_t>(gMsg[18]) | (static_cast<uint32_t>(gMsg[19]) << 8) |
                         (static_cast<uint32_t>(gMsg[20]) << 16) | (static_cast<uint32_t>(gMsg[21]) << 24);
        printf("[dada-touch] identify: ver=%u mode=%#x part=\"%s\" build=%u\n", gMsg[0], gMsg[1], part, build);
    }
    if (gMsg[1] != kModeApplication) {
        if (!tcmWrite(kCmdRunApplication, nullptr, 0) ||
            !tcmWaitFor(kReportIdentify, &len, 1000) ||
            len < 2 || gMsg[1] != kModeApplication) {
            printf("[dada-touch] failed to enter application mode\n");
            return false;
        }
    }
    {
        uint8_t rep = kReportXiaomiFrame;
        (void)tcmCommand(kCmdDisableReport, &rep, 1, &len);
    }
    if (tcmCommand(kCmdGetAppInfo, nullptr, 0, &len) && len >= 40) {
        gMaxX = le16(gMsg + 32);
        gMaxY = le16(gMsg + 34);
        gMaxObjects = le16(gMsg + 36);
        if (!gMaxObjects || gMaxObjects > kMaxObjects) gMaxObjects = kMaxObjects;
        if (!gMaxX || !gMaxY) { gMaxX = 1200; gMaxY = 2670; }
        printf("[dada-touch] app info: max=%ux%u objects=%u\n", gMaxX, gMaxY, gMaxObjects);
    }
    if (!tcmCommand(kCmdGetTouchCfg, nullptr, 0, &len) || len == 0 || len > sizeof(gTouchCfg)) {
        printf("[dada-touch] missing touch report config\n");
        return false;
    }
    memcpy(gTouchCfg, gMsg, len);
    gTouchCfgSize = len;
    {
        uint8_t rep = kReportTouch;
        (void)tcmCommand(kCmdEnableReport, &rep, 1, &len);
    }
    {
        uint8_t offGest[3] = { kDcWakeupGesture, 0, 0 };
        uint8_t modeId = kDcScanMode;
        (void)tcmCommand(kCmdExitDeepSleep, nullptr, 0, &len);
        (void)tcmCommand(kCmdSetDynCfg, offGest, sizeof(offGest), &len);
        if (tcmCommand(kCmdGetDynCfg, &modeId, 1, &len) && len >= 2) {
            printf("[dada-touch] scan mode=%u\n", le16(gMsg));
        }
    }
    return true;
}

// ---- Touch Report Decoder -> NativeHidInput seqlock ----
enum {
    kTouchEnd = 0, kTouchForeachActive, kTouchForeach, kTouchForeachEnd, kTouchPadByte,
    kTouchTimestamp, kTouchObjIndex, kTouchObjClass, kTouchObjX, kTouchObjY,
    kTouchNumActive = 24,
};
constexpr uint32_t kClassFinger = 1, kClassGloved = 2;

struct TouchObj { uint32_t status, x, y; };
TouchObj gObj[kMaxObjects];

uint32_t bitsAt(const uint8_t *rep, uint32_t size, uint32_t off, uint32_t bits) {
    if (!bits || bits > 32 || off + bits > size * 8) return 0;
    uint32_t val = 0;
    for (uint32_t i = 0; i < bits; ++i) {
        uint32_t at = off + i;
        val |= (uint32_t)((rep[at / 8] >> (at % 8)) & 1u) << i;
    }
    return val;
}

void publishContacts(const uint8_t *rep, uint32_t size) {
    uint32_t idx = 0, off = 0, obj = 0, next = 0, objs = 0, active = 0, endForeach = 0;
    bool activeOnly = false, haveActive = false;
    memset(gObj, 0, sizeof(gObj));

    while (idx < gTouchCfgSize) {
        uint8_t code = gTouchCfg[idx++];
        switch (code) {
        case kTouchEnd: goto done;
        case kTouchForeachActive:
        case kTouchForeach:
            obj = 0;
            next = idx;
            activeOnly = (code == kTouchForeachActive);
            break;
        case kTouchForeachEnd:
            endForeach = idx;
            if (activeOnly) {
                if (haveActive) {
                    if (++objs < active) idx = next;
                } else if (off < size * 8) {
                    idx = next;
                }
            } else if (++obj < gMaxObjects) {
                idx = next;
            }
            break;
        case kTouchPadByte:
            off = (off + 7) / 8 * 8;
            break;
        default: {
            if (idx >= gTouchCfgSize) goto done;
            uint32_t bits = gTouchCfg[idx++];
            uint32_t val = bits <= 32 ? bitsAt(rep, size, off, bits) : 0;
            off += bits;
            if (code == kTouchObjIndex) obj = val;
            else if (obj < kMaxObjects && code == kTouchObjClass) gObj[obj].status = val;
            else if (obj < kMaxObjects && code == kTouchObjX) gObj[obj].x = val;
            else if (obj < kMaxObjects && code == kTouchObjY) gObj[obj].y = val;
            else if (code == kTouchNumActive) {
                active = val;
                haveActive = true;
                if (active == 0 && endForeach != 0) idx = endForeach;
            }
            break;
        }
        }
    }
done:
    // Pack active fingers into NativeHidInput's 30480 x 20320 normalized seqlock.
    int xs[12], ys[12], ids[12];
    uint32_t count = 0;
    for (uint32_t i = 0; i < gMaxObjects && i < kMaxObjects; ++i) {
        if (gObj[i].status != kClassFinger && gObj[i].status != kClassGloved) continue;
        uint32_t rx = gObj[i].x <= gMaxX ? gObj[i].x : gMaxX;
        uint32_t ry = gObj[i].y <= gMaxY ? gObj[i].y : gMaxY;
        ids[count] = (int)i;
        xs[count] = (int)((uint64_t)rx * 30479ULL / gMaxX);
        ys[count] = (int)((uint64_t)ry * 20319ULL / gMaxY);
        native_touch_last_x = (int)rx;
        native_touch_last_y = (int)ry;
        if (gTouchesLogged < 8) {
            ++gTouchesLogged;
            printf("[dada-touch] finger %u raw=(%u,%u) hid=(%d,%d)\n", i, rx, ry, xs[count], ys[count]);
        }
        ++count;
    }

    const uint32_t seq = native_touch_seq;
    native_touch_seq = seq + 1;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    native_touch_contacts = count;
    for (uint32_t i = 0; i < count; ++i) {
        native_touch_ids[i] = ids[i];
        native_touch_xs[i] = xs[i];
        native_touch_ys[i] = ys[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = seq + 2;
    native_touch_irq_stats[1] = native_touch_irq_stats[1] + 1;

    if (&sm8750_gpu_input_boost) sm8750_gpu_input_boost();
    if (&dada_cpu_input_boost) dada_cpu_input_boost();

    void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE);
    if (sink) sink(gTouchSinkContext);
}

bool pollOnce(bool *outBad = nullptr) {
    // Hardware ATTN/INT pin (GPIO 162, active-low): skip SPI transaction when idle (high) to save power.
    if (gpioGet(kPinInt)) return false;
    uint8_t code = 0;
    uint32_t len = 0;
    if (!tcmRead(&code, &len)) {
        if (outBad) *outBad = true;
        return false;
    }
    if (code == kStatusIdle) return false;
    ++gMessages;
    if (code == kReportTouch) {
        ++gTouchReports;
        publishContacts(gMsg, len);
    } else if (code == kReportXiaomiFrame) {
        static unsigned asked = 0;
        if (asked < 5) {
            ++asked;
            uint8_t frame = kReportXiaomiFrame, touch = kReportTouch;
            tcmWrite(kCmdDisableReport, &frame, 1);
            sleepMs(2);
            tcmWrite(kCmdEnableReport, &touch, 1);
            printf("[dada-touch] disabled Xiaomi 0xc0 frame, re-enabled 0x11 touch (try %u)\n", asked);
        }
    } else if (code == kReportIdentify) {
        uint8_t rep = kReportTouch;
        tcmWrite(kCmdEnableReport, &rep, 1);
    }
    return true;
}

bool bringUp() {
    gpioOutput(kPinReset, false, kPullNone, 2);
    gpioConfigure(kPinInt, 0, kPullNone, 2, false);
    suppliesOn();
    sleepMs(50);

    uint32_t halfNs = 150;
    PE_parse_boot_argn("touch_half_ns", &halfNs, sizeof(halfNs));
    gBitbangHalfTicks = (gCntFrq * halfNs) / 1000000000ULL;
    if (gBitbangHalfTicks < 2) gBitbangHalfTicks = 2;

    if (!clocksOn()) {
        printf("[dada-touch] GCC clocks off; using GPIO bitbang SPI (half=%uns)\n", halfNs);
        gUseBitbang = true;
        bitbangInit();
        return tcmProbe();
    }
    uint32_t spiHz = 5000000;
    PE_parse_boot_argn("touch_spi_hz", &spiHz, sizeof(spiHz));
    if (spiHz < 100000 || spiHz > 15000000) spiHz = 5000000;
    const char *err = geniSpiInit(spiHz);
    if (!err) {
        gpioConfigure(kPinMiso, kPinFuncSpi, kPullDown, 6, false);
        gpioConfigure(kPinMosi, kPinFuncSpi, kPullDown, 6, false);
        gpioConfigure(kPinClk, kPinFuncSpi, kPullDown, 6, false);
        gpioConfigure(kPinCs, kPinFuncSpi, kPullDown, 6, false);
        gUseBitbang = false;
        printf("[dada-touch] GENI SPI ready @ %u Hz\n", spiHz);
        return tcmProbe();
    }
    printf("[dada-touch] GENI SPI skipped (%s); using GPIO bitbang SPI (half=%uns)\n", err, halfNs);
    gUseBitbang = true;
    bitbangInit();
    return tcmProbe();
}

void touchThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "dada-touch");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(gCntFrq));
    if (!gCntFrq) gCntFrq = 19200000ULL;

    uint32_t pollMs = 4;
    PE_parse_boot_argn("touch_poll_ms", &pollMs, sizeof(pollMs));
    if (pollMs < 1 || pollMs > 50) pollMs = 4;

    if (!mapMmio(gTlmm, kTlmmPhys, kTlmmSize) ||
        !mapMmio(gGcc, kGccPhys, kGccSize) ||
        !mapMmio(gSe, kSePhys, kSeSize) ||
        !mapMmio(gRsc, kRscPhys, kRscSize) ||
        !mapMmio(gCmdDb, kCmdDbPhys, kCmdDbSize, kIOMapWriteCombineCache)) {
        printf("[dada-touch] MMIO map failed\n");
        return;
    }
    bool ok = false;
    for (int attempt = 1; attempt <= 8; ++attempt) {
        if (bringUp()) {
            ok = true;
            break;
        }
        printf("[dada-touch] Synaptics S3910P bring-up attempt %d/8 failed; retrying\n", attempt);
        sleepMs(250);
    }
    if (!ok) {
        printf("[dada-touch] Synaptics S3910P bring-up failed after 8 attempts\n");
        return;
    }
    printf("[dada-touch] Synaptics S3910P ready (%ux%u, %u objects, %s, poll=%ums)\n",
           gMaxX, gMaxY, gMaxObjects, gUseBitbang ? "bitbang" : "geni", pollMs);

    uint64_t nextLog = cntpct() + gCntFrq * 30ULL;
    uint64_t lastActive = cntpct();
    uint64_t intStuckSince = 0ULL;
    uint32_t consecBad = 0u;
    bool wasTouching = false;
    bool wasDisplayOn = true;
    for (;;) {
        const bool dispOn = __atomic_load_n(&gDisplayOn, __ATOMIC_ACQUIRE) != 0u;
        if (!dispOn) {
            if (wasDisplayOn) {
                wasDisplayOn = false;
                if (wasTouching || native_touch_contacts != 0u) {
                    uint8_t empty[1] = {0};
                    publishContacts(empty, 0);
                    wasTouching = false;
                }
            }
            sleepMs(100);
            continue;
        }
        if (!wasDisplayOn) {
            wasDisplayOn = true;
            lastActive = cntpct();
            consecBad = 0u;
            intStuckSince = 0ULL;
            if (__atomic_exchange_n(&gNeedResetOnWake, 0u, __ATOMIC_ACQ_REL) != 0u) {
                printf("[dada-touch] wake recovery: re-initializing S3910P\n");
                (void)bringUp();
            }
        }

        bool hadActivity = false;
        bool hadBad = false;
        for (int n = 0; n < 32 && pollOnce(&hadBad); ++n) {
            hadActivity = true;
        }
        const uint64_t now = cntpct();
        if (hadActivity) {
            consecBad = 0u;
            intStuckSince = 0ULL;
        } else if (hadBad) {
            ++consecBad;
        }
        // Watchdog: if SPI repeatedly fails or INT stays stuck low >600ms without valid packets, auto-reset S3910P.
        if (!hadActivity && !gpioGet(kPinInt)) {
            if (intStuckSince == 0ULL) intStuckSince = now;
        } else {
            intStuckSince = 0ULL;
        }
        const bool intStuck = (intStuckSince != 0ULL) && ((now - intStuckSince) >= (gCntFrq * 6ULL) / 10ULL);
        if (consecBad >= 10u || intStuck) {
            printf("[dada-touch] watchdog recovery (bad=%u intStuck=%u): re-running bringUp\n",
                   consecBad, intStuck ? 1u : 0u);
            consecBad = 0u;
            intStuckSince = 0ULL;
            if (wasTouching || native_touch_contacts != 0u) {
                uint8_t empty[1] = {0};
                publishContacts(empty, 0);
                wasTouching = false;
            }
            (void)bringUp();
            lastActive = cntpct();
            sleepMs(20);
            continue;
        }

        const bool touchingNow = (native_touch_contacts != 0u);
        if (hadActivity || touchingNow) {
            lastActive = now;
        }
        // Trigger a short Race-to-Idle launch pulse on finger lift (tap-to-open App / link).
        if (wasTouching && !touchingNow && (&dada_cpu_launch_boost)) {
            dada_cpu_launch_boost(160u);
        }
        wasTouching = touchingNow;
        if (now >= nextLog) {
            nextLog = now + gCntFrq * 30ULL;
            printf("[dada-touch] msgs=%u touch=%u bad=%u hid=%u last=(%d,%d) int=%u\n",
                   gMessages, gTouchReports, gBadReads, native_touch_hid_reports,
                   native_touch_last_x, native_touch_last_y, gpioGet(kPinInt) ? 1u : 0u);
        }
        // Adaptive idle backoff: 4ms (250Hz) while touching / within 1s, 12ms after 1s, 25ms after 10s.
        const uint64_t idleTicks = (now > lastActive) ? (now - lastActive) : 0ULL;
        uint32_t curPollMs = pollMs;
        if (!touchingNow) {
            if (idleTicks >= gCntFrq * 10ULL) curPollMs = (pollMs < 25u) ? 25u : pollMs;
            else if (idleTicks >= gCntFrq) curPollMs = (pollMs < 12u) ? 12u : pollMs;
        }
        sleepMs(curPollMs);
    }
}
}  // namespace

extern "C" void dada_touch_display_power(bool on) {
    __atomic_store_n(&gDisplayOn, on ? 1u : 0u, __ATOMIC_RELEASE);
    if (!on && gBadReads > 0u) {
        __atomic_store_n(&gNeedResetOnWake, 1u, __ATOMIC_RELEASE);
    }
}

extern "C" void native_touch_set_sink(void (*sink)(void *), void *context) {
    gTouchSinkContext = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

extern "C" void native_touch_probe(void) {
    static volatile uint32_t started = 0;
    unsigned enabled = 0, touchHid = 0;
    PE_parse_boot_argn("dadatouch", &enabled, sizeof(enabled));
    PE_parse_boot_argn("touch-hid", &touchHid, sizeof(touchHid));
    if (!enabled && !touchHid) return;
    if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL) != 0) return;
    thread_t th = nullptr;
    if (kernel_thread_start(touchThread, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
}
