// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) Native Stereo Speaker Audio Driver:
//   - Frontend: NativeIOA2Audio (iOS 27 24A446 V57AP IOAudio2Device: Speaker 2ch / Receiver / HPMic)
//   - DSP:      ADSP AudioReach secondary MI2S (GPIO 121..124 i2s1, 48 kHz 16-bit stereo) over "adsp_apps" GLINK
//   - DMA:      64 KiB physically-contiguous buffer < 4 GiB via APPS SMMU 0x15000000 stream 0x1001 bypass
//   - Amps:     Dual Cirrus Logic CS35L43 @ 0x40 (bottom/left, RST GPIO107) & 0x42 (top/right, RST GPIO108),
//               GPIO67 low = top speaker, GPIO64/65 bit-bang I2C with TLMM I2C_PULL (bit 13), DSP-bypass 18 dB.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "NativeIOA2Audio.h"
#include "Sm8750Gpr.h"

extern "C" {
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);

void dada_adsp_audio_set_callbacks(void (*on_state)(int up), void (*on_rx)(const uint8_t *data, uint32_t len)) __attribute__((weak_import));
int dada_adsp_audio_send(const void *data, uint32_t len) __attribute__((weak_import));
int dada_adsp_audio_is_up(void) __attribute__((weak_import));
void dada_adsp_audio_poll(void) __attribute__((weak_import));
bool dada_rpmh_vrm_enable(const char *name, uint32_t mv, uint32_t mode) __attribute__((weak_import));

void dada_audio_probe(void);
}

namespace {

constexpr uint64_t kTlmmPhys = 0x0f100000ULL;
constexpr uint32_t kTlmmSize = 0x00102000u;
constexpr uint64_t kSmmuPhys = 0x15000000ULL;
constexpr uint32_t kSmmuSize = 0x00100000u;

constexpr unsigned kPinSda = 64u;
constexpr unsigned kPinScl = 65u;
constexpr unsigned kPinRcvSw = 67u;   // low = top CS35L43 routed to speaker
constexpr unsigned kPinRstBot = 107u; // cs35l43@40 (bottom / left)
constexpr unsigned kPinRstTop = 108u; // cs35l43@42 (top / right)
constexpr uint32_t kPullNone = 0u;
constexpr uint32_t kPullUp = 3u;
constexpr uint32_t kI2cPull = 1u << 13; // qcom,i2c_pull (required on gpio64/65: no external resistors)

// CS35L43 registers (32-bit BE address & value)
constexpr uint32_t kCsGlobalEnables    = 0x2014u;
constexpr uint32_t kCsBlockEnables     = 0x2018u;
constexpr uint32_t kCsBlockEnables2    = 0x201cu;
constexpr uint32_t kCsGpioPadControl   = 0x242cu;
constexpr uint32_t kCsRefclkInput      = 0x2c04u;
constexpr uint32_t kCsGlobalSampleRate = 0x2c0cu;
constexpr uint32_t kCsFsMon0           = 0x2d10u;
constexpr uint32_t kCsBstIpkCtl        = 0x3808u;
constexpr uint32_t kCsBstRsvd1         = 0x3850u;
constexpr uint32_t kCsAspEnables1      = 0x4800u;
constexpr uint32_t kCsAspControl2      = 0x4808u;
constexpr uint32_t kCsAspControl3      = 0x480cu;
constexpr uint32_t kCsAspFrameControl5 = 0x4820u;
constexpr uint32_t kCsAspDataControl5  = 0x4840u;
constexpr uint32_t kCsDacPcm1Input     = 0x4c00u;
constexpr uint32_t kCsAmpCtrl          = 0x6000u;
constexpr uint32_t kCsVpbrConfig       = 0x6404u;
constexpr uint32_t kCsAmpGain          = 0x6c04u;
constexpr uint32_t kCsTstDacMsmConfig  = 0x7404u;
constexpr uint32_t kCsAliveDcinWd      = 0x7424u;
constexpr uint32_t kCsIrq1Mask1        = 0x10110u;
constexpr uint32_t kCsIrq1Mask2        = 0x10114u;
constexpr uint32_t kCsIrq1Mask3        = 0x10118u;
constexpr uint32_t kCsTestKey          = 0x40u;
constexpr uint32_t kCsGainBot          = 10u; // Bottom 1115E box (0x40): -4.5 dB hardware analog trim vs Top
constexpr uint32_t kCsGainTop          = 19u; // Top speaker (0x42): +0.5 dB hardware analog boost

// AudioReach GPR constants (verified on Xiaomi 15 SM8750)
constexpr uint32_t kGprDomainAdsp = 2u;
constexpr uint32_t kGprDomainApps = 3u;
constexpr uint32_t kOurPort = 0x2001u;
constexpr uint32_t kApmIid = 1u;
constexpr uint32_t kOpGetSpfState = 0x01001021u;
constexpr uint32_t kOpRspSpfState = 0x02001007u;
constexpr uint32_t kOpBasicRsp = 0x02001005u;
constexpr uint32_t kOpGraphOpen = 0x01001000u;
constexpr uint32_t kOpGraphPrepare = 0x01001001u;
constexpr uint32_t kOpGraphStart = 0x01001002u;
constexpr uint32_t kOpSetCfg = 0x01001006u;
constexpr uint32_t kOpMemMap = 0x0100100cu;
constexpr uint32_t kOpMemMapDone = 0x02001001u;
constexpr uint32_t kOpWrite = 0x0400100au;
constexpr uint32_t kOpWriteDone = 0x05001004u;

constexpr uint32_t kModWrShmem = 0x07001000u;
constexpr uint32_t kModPcmCnv = 0x07001003u;
constexpr uint32_t kModPcmDec = 0x07001005u;
constexpr uint32_t kModI2sSink = 0x0700100au;

constexpr uint32_t kSgPlay = 0x4001u;
constexpr uint32_t kSgSpeaker = 0x4005u;
constexpr uint32_t kIidPlayShmem = 0x6001u;
constexpr uint32_t kIidPlayDec = 0x6002u;
constexpr uint32_t kIidPlayCnv = 0x6003u;
constexpr uint32_t kIidSpeakerI2s = 0x6051u;

constexpr uint32_t kRate = 48000u;
constexpr uint32_t kChannels = 2u;
constexpr uint32_t kPeriodFrames = 960u; // 20 ms (proven stable on SM8750 AudioReach WR_SHMEM)
constexpr uint32_t kPeriodBytes = kPeriodFrames * kChannels * 2u;
constexpr uint32_t kSlots = 8u;
constexpr uint32_t kInFlight = 5u; // 100 ms ADSP queue depth
constexpr uint32_t kBufferBytes = 0x10000u;
constexpr uint32_t kCmdOffset = 0xc000u;
constexpr uint32_t kQuietPeriods = 250u; // 5 s silence (250 x 20 ms) -> power down amps
constexpr uint16_t kAudioStream = 0x1001u;

struct MmioMap {
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    vm_offset_t va = 0;

    bool open(uint64_t phys, uint32_t size) {
        md = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
        if (!md) return false;
        map = md->map(kIOMapInhibitCache);
        if (!map) { md->release(); md = nullptr; return false; }
        va = map->getVirtualAddress();
        return va != 0;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        if (md) { md->release(); md = nullptr; }
        va = 0;
    }
    inline void wr(vm_offset_t off, uint32_t v) {
        *reinterpret_cast<volatile uint32_t *>(va + off) = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    inline uint32_t rd(vm_offset_t off) {
        return *reinterpret_cast<volatile uint32_t *>(va + off);
    }
};

// ---- TLMM & bit-bang I2C (with I2C_PULL bit 13) ----
static MmioMap gTlmm;

static inline void gpioOut(unsigned pin, bool high) {
    gTlmm.wr(0x1000UL * pin + 4UL, high ? 2u : 0u);
    const uint32_t old = gTlmm.rd(0x1000UL * pin);
    // Bit 12 (egpio_enable): hand eGPIO-capable pins (bit 11 set, e.g. gpio107/108) from ADSP island to APPS.
    gTlmm.wr(0x1000UL * pin, kPullNone | (0u << 2) | (0u << 6) | (1u << 9) | ((old & (1u << 11)) ? (1u << 12) : 0u));
}

static inline void i2cLine(unsigned pin, bool high) {
    if (!high) gTlmm.wr(0x1000UL * pin + 4UL, 0u);
    gTlmm.wr(0x1000UL * pin, kPullUp | (0u << 2) | (0u << 6) | (high ? 0u : (1u << 9)) | kI2cPull);
}
static inline bool i2cLevel(unsigned pin) { return (gTlmm.rd(0x1000UL * pin + 4UL) & 1u) != 0u; }
static inline void i2cHalf() { IODelay(10); }

static bool i2cSclHi() {
    i2cLine(kPinScl, true);
    for (unsigned i = 0; i < 200u && !i2cLevel(kPinScl); ++i) i2cHalf();
    return i2cLevel(kPinScl);
}
static void i2cStart() {
    i2cLine(kPinSda, true);
    (void)i2cSclHi(); i2cHalf();
    i2cLine(kPinSda, false); i2cHalf();
    i2cLine(kPinScl, false); i2cHalf();
}
static void i2cStop() {
    i2cLine(kPinSda, false); i2cHalf();
    (void)i2cSclHi(); i2cHalf();
    i2cLine(kPinSda, true); i2cHalf();
}
static bool i2cWriteByte(uint8_t b) {
    for (int i = 7; i >= 0; --i) {
        i2cLine(kPinSda, ((b >> i) & 1u) != 0u);
        i2cHalf();
        if (!i2cSclHi()) return false;
        i2cHalf();
        i2cLine(kPinScl, false); i2cHalf();
    }
    i2cLine(kPinSda, true); i2cHalf();
    if (!i2cSclHi()) return false;
    i2cHalf();
    const bool ack = !i2cLevel(kPinSda);
    i2cLine(kPinScl, false); i2cHalf();
    return ack;
}
static uint8_t i2cReadByte(bool ack) {
    uint8_t b = 0;
    i2cLine(kPinSda, true);
    for (int i = 7; i >= 0; --i) {
        i2cHalf();
        (void)i2cSclHi(); i2cHalf();
        if (i2cLevel(kPinSda)) b |= uint8_t(1u << i);
        i2cLine(kPinScl, false);
    }
    i2cLine(kPinSda, !ack); i2cHalf();
    (void)i2cSclHi(); i2cHalf();
    i2cLine(kPinScl, false);
    i2cLine(kPinSda, true);
    return b;
}
static bool i2cXfer(uint8_t addr7, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen) {
    i2cStart();
    if (!i2cWriteByte(uint8_t(unsigned(addr7) << 1))) { i2cStop(); return false; }
    for (unsigned i = 0; i < wlen; ++i) {
        if (!i2cWriteByte(w[i])) { i2cStop(); return false; }
    }
    if (rlen > 0u) {
        i2cStart();
        if (!i2cWriteByte(uint8_t((unsigned(addr7) << 1) | 1u))) { i2cStop(); return false; }
        for (unsigned i = 0; i < rlen; ++i) r[i] = i2cReadByte(i + 1u < rlen);
    }
    i2cStop();
    return true;
}

static bool ampRead(uint8_t addr, uint32_t reg, uint32_t *val) {
    uint8_t w[4] = { uint8_t(reg >> 24), uint8_t(reg >> 16), uint8_t(reg >> 8), uint8_t(reg) };
    uint8_t r[4] = {};
    if (!i2cXfer(addr, w, 4u, r, 4u)) return false;
    *val = (uint32_t(r[0]) << 24) | (uint32_t(r[1]) << 16) | (uint32_t(r[2]) << 8) | r[3];
    return true;
}
static bool ampWrite(uint8_t addr, uint32_t reg, uint32_t val) {
    uint8_t w[8] = {
        uint8_t(reg >> 24), uint8_t(reg >> 16), uint8_t(reg >> 8), uint8_t(reg),
        uint8_t(val >> 24), uint8_t(val >> 16), uint8_t(val >> 8), uint8_t(val)
    };
    return i2cXfer(addr, w, 8u, nullptr, 0u);
}
static bool ampUpdate(uint8_t addr, uint32_t reg, uint32_t mask, uint32_t val) {
    uint32_t old = 0;
    if (!ampRead(addr, reg, &old)) return false;
    const uint32_t next = (old & ~mask) | (val & mask);
    return next == old || ampWrite(addr, reg, next);
}

static constexpr uint8_t kAmpAddrs[2] = { 0x40u, 0x42u };
static uint32_t gAmpsReadyMask = 0u;

static void initAndSetupAmps(IOService *platform) {
    if (&dada_rpmh_vrm_enable) {
        (void)dada_rpmh_vrm_enable("ldob15", 1800u, 7u);
        (void)dada_rpmh_vrm_enable("bobb1", 3296u, 7u);
    }
    IOSleep(10);
    gpioOut(kPinRcvSw, false); // top amp -> speaker
    gpioOut(kPinRstBot, false);
    gpioOut(kPinRstTop, false);
    IOSleep(5);
    gpioOut(kPinRstBot, true);
    gpioOut(kPinRstTop, true);
    IOSleep(50);

    // Wake pings (CS35L4x may NACK the first wake transaction)
    for (unsigned t = 0; t < 3u; ++t) {
        for (uint8_t a : kAmpAddrs) (void)i2cXfer(a, nullptr, 0u, nullptr, 0u);
        IOSleep(2);
    }

    uint32_t dev[2] = {}, rev[2] = {};
    bool idOk[2] = {};
    gAmpsReadyMask = 0u;
    for (unsigned i = 0; i < 2u; ++i) {
        const uint8_t a = kAmpAddrs[i];
        idOk[i] = ampRead(a, 0x0u, &dev[i]) && ampRead(a, 0x4u, &rev[i]);
        if (!idOk[i]) continue;
        const bool ok =
            ampWrite(a, kCsTstDacMsmConfig, 0x11330000u) &&
            ampWrite(a, kCsBstRsvd1, 0x50000802u) &&
            ampWrite(a, kCsIrq1Mask1, 0xffffffffu) &&
            ampWrite(a, kCsIrq1Mask2, 0xffffffffu) &&
            ampWrite(a, kCsIrq1Mask3, 0xffffffffu) &&
            ampUpdate(a, kCsAliveDcinWd, 0x7fu, (1u << 1) | 1u) &&
            ampUpdate(a, kCsBstIpkCtl, 0x7fu, (4000u - 1600u) / 50u + 0x10u) &&
            ampUpdate(a, kCsAspControl3, 0x3u, 0x3u) &&
            ampUpdate(a, kCsGpioPadControl, 0x07000000u, 4u << 24) &&
            ampUpdate(a, kCsVpbrConfig, 0x00ffff1fu, (5u << 12) | (3u << 8) | 8u) &&
            ampUpdate(a, kCsBlockEnables2, 0x1000u, 0x1000u) &&
            ampUpdate(a, kCsAspControl2, 0xff000000u | 0x700u | 0x40u | 0x10u | 0x4u | 0x1u, (16u << 24) | (2u << 8)) &&
            ampUpdate(a, kCsAspDataControl5, 0x3fu, 16u) &&
            ampUpdate(a, kCsGlobalSampleRate, 0x1fu, 0x03u) &&
            ampUpdate(a, kCsRefclkInput, 0x800u, 0x800u) &&
            ampUpdate(a, kCsRefclkInput, 0x7e0u, 0x1bu << 5) &&
            ampUpdate(a, kCsRefclkInput, 0x10u, 0u) &&
            ampUpdate(a, kCsRefclkInput, 0x7u, 0u) &&
            ampUpdate(a, kCsRefclkInput, 0x800u, 0u) &&
            ampUpdate(a, kCsRefclkInput, 0x10u, 0x10u) &&
            ampWrite(a, kCsFsMon0, 71u | (115u << 12)) &&
            ampUpdate(a, kCsDacPcm1Input, 0x3fu, 0x08u) &&
            ampUpdate(a, kCsAspFrameControl5, 0x3fu, i) &&
            ampUpdate(a, kCsAmpGain, 0x3e0u, ((i == 0u) ? kCsGainBot : kCsGainTop) << 5) &&
            ampUpdate(a, kCsAmpCtrl, 0x7u, 4u);
        if (ok) gAmpsReadyMask |= (1u << i);
    }

    char buf[180];
    snprintf(buf, sizeof(buf), "bot40=%s(%#x/%#x) top42=%s(%#x/%#x) ready=%#x",
             idOk[0] ? "ok" : "nack", dev[0], rev[0],
             idOk[1] ? "ok" : "nack", dev[1], rev[1], gAmpsReadyMask);
    printf("[dada-audio] CS35L43: %s\n", buf);
    if (platform) platform->setProperty("DadaAudioCs35l43", buf);
}

static void setAmpsPower(bool on) {
    for (unsigned i = 0; i < 2u; ++i) {
        if (!(gAmpsReadyMask & (1u << i))) continue;
        const uint8_t a = kAmpAddrs[i];
        if (on) {
            (void)(ampUpdate(a, kCsAspEnables1, 1u << 16, 1u << 16) &&
                   ampWrite(a, kCsTestKey, 0x55u) && ampWrite(a, kCsTestKey, 0xaau) &&
                   ampWrite(a, 0x2084u, 0x000f1aa0u) &&
                   ampWrite(a, kCsTestKey, 0xccu) && ampWrite(a, kCsTestKey, 0x33u) &&
                   ampWrite(a, kCsGlobalEnables, 1u) && ampUpdate(a, kCsBlockEnables, 1u, 1u));
        } else {
            (void)(ampUpdate(a, kCsBlockEnables, 1u, 0u) &&
                   ampWrite(a, kCsTestKey, 0x55u) && ampWrite(a, kCsTestKey, 0xaau) &&
                   ampWrite(a, 0x2084u, 0x000f1aa3u) &&
                   ampWrite(a, kCsTestKey, 0xccu) && ampWrite(a, kCsTestKey, 0x33u));
            IOSleep(2);
            (void)(ampWrite(a, kCsGlobalEnables, 0u) && ampUpdate(a, kCsAspEnables1, 1u << 16, 0u));
        }
    }
}

static void configureI2s1Pins() {
    static constexpr unsigned kI2sPins[4] = { 121u, 122u, 123u, 124u };
    for (unsigned pin : kI2sPins) {
        const uint32_t old = gTlmm.rd(0x1000UL * pin);
        const uint32_t next = (old & (1u << 11)) | ((old & (1u << 11)) ? (1u << 12) : 0u) | (1u << 2) | (3u << 6);
        gTlmm.wr(0x1000UL * pin, next);
    }
}

// ---- APPS SMMU 0x15000000 Stage-1 4KB page table for stream 0x1001 -> IOVA 0x40000000 ----
constexpr uint32_t kPcmIova = 0x40000000u;
static IOBufferMemoryDescriptor *gPtDesc = nullptr;

static void cleanDcacheEarly(const void *p, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4u) << ((ctr >> 16) & 15u);
    for (uintptr_t a = uintptr_t(p) & ~(line - 1u); a < uintptr_t(p) + len; a += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static const char *setupSmmuStage1(uint64_t dataPa) {
    gPtDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        3u * 4096u, 0x0000000ffffff000ULL);
    if (!gPtDesc || gPtDesc->prepare() != kIOReturnSuccess) return "pt-alloc-fail";
    IOByteCount ptLen = 0;
    const uint64_t ptPa = gPtDesc->getPhysicalSegment(0, &ptLen, kIOMemoryMapperNone);
    auto *t = reinterpret_cast<uint64_t *>(gPtDesc->getBytesNoCopy());
    if (!t || !ptPa || ptLen < 3u * 4096u || (ptPa & 0xfffULL) || (dataPa & 0xfffULL)) return "pt-pa-fail";
    bzero(t, 3u * 4096u);
    constexpr uint64_t kDescTable = 3ULL;
    constexpr uint64_t kLeafRw = (1ULL << 10) | (1ULL << 6) | (1ULL << 54) | (1ULL << 53) | 3ULL;
    t[kPcmIova >> 30] = (ptPa + 4096ULL) | kDescTable;
    t[512u + ((kPcmIova >> 21) & 511u)] = (ptPa + 2ULL * 4096ULL) | kDescTable;
    for (unsigned i = 0; i < kBufferBytes / 4096u; ++i) {
        t[1024u + i] = (dataPa + uint64_t(i) * 4096ULL) | kLeafRw;
    }
    cleanDcacheEarly(t, 3u * 4096u);

    MmioMap smmu;
    if (!smmu.open(kSmmuPhys, kSmmuSize)) return "smmu-map-fail";
    const uint32_t idr0 = smmu.rd(0x020u), idr1 = smmu.rd(0x024u), idr2 = smmu.rd(0x028u);
    const uint32_t count = (idr0 & 0xffu) < 128u ? (idr0 & 0xffu) : 128u;
    const uint32_t banks = idr1 & 0xffu;
    const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t oas = (idr2 >> 4) & 0xfu;
    if ((idr1 >> 31) || banks < 2u || pages > 128u) { smmu.close(); return "smmu-shape"; }
    const uint32_t bank = banks - 1u;
    const uint32_t cb = (pages + bank) * 0x1000u;
    uint32_t slot = ~0u;
    bool have = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t smr = smmu.rd(0x800u + 4u * i);
        if (!(smr & (1u << 31))) {
            if (slot == ~0u) slot = i;
            continue;
        }
        const uint32_t s2cr = smmu.rd(0xc00u + 4u * i);
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((smr ^ kAudioStream) & 0xffffu & ~mask) == 0u) {
            if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xffu) == bank) {
                have = true; slot = i; break;
            }
            smmu.close(); return "stream-taken";
        }
    }
    if (slot == ~0u) { smmu.close(); return "no-slot"; }
    smmu.wr(0x1800u + 4u * bank, 1u); // CBA2R: VA64
    smmu.wr(0x1000u + 4u * bank, (1u << 16) | (0xfu << 12) | (3u << 8)); // CBAR: Stage 1 + Stage 2 bypass
    smmu.wr(cb + 0x010u, oas | (7u << 15)); // TCR2
    smmu.wr(cb + 0x030u, 32u | (1u << 23)); // TCR: T0SZ=32, 4KB, EPD1=1
    smmu.wr(cb + 0x020u, uint32_t(ptPa));
    smmu.wr(cb + 0x024u, uint32_t(ptPa >> 32) | ((bank & 0xffu) << 16));
    smmu.wr(cb + 0x028u, 0u);
    smmu.wr(cb + 0x02cu, 0u);
    smmu.wr(cb + 0x034u, 0u);
    smmu.wr(cb + 0x038u, 0x44u); // MAIR0: Normal NC
    smmu.wr(cb + 0x03cu, 0u);
    smmu.wr(cb + 0x618u, ~0u);   // TLBIALL
    smmu.wr(cb + 0x7f0u, ~0u);   // TLBSYNC
    for (int i = 0; i < 2000 && (smmu.rd(cb + 0x7f4u) & 1u); ++i) IODelay(10);
    if (const uint32_t fsr = smmu.rd(cb + 0x058u) & 0xc00001feu) smmu.wr(cb + 0x058u, fsr);
    smmu.wr(cb + 0x000u, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12)); // SCTLR
    if (!have) {
        smmu.wr(0xc00u + 4u * slot, bank);
        smmu.wr(0x800u + 4u * slot, (1u << 31) | kAudioStream);
    }
    smmu.wr(0x064u, ~0u); // TLBIALLNSNH
    smmu.wr(0x070u, ~0u); // TLBGSYNC
    for (int i = 0; i < 2000 && (smmu.rd(0x074u) & 1u); ++i) IODelay(10);
    smmu.close();
    return nullptr;
}

// ---- GPR packet builder & sync/async dispatch ----
struct Pkt { uint8_t b[1024]; uint32_t n; };
static uint32_t gToken = 100u;
static IOBufferMemoryDescriptor *gDmaDesc = nullptr;
static uint8_t *gDmaBuf = nullptr;
static uint64_t gDmaPa = 0, gDspAddr = 0;
static uint32_t gMapHandle = 0;

static volatile uint32_t gAudioLinkUp = 0u;
static volatile uint32_t gWaitToken = 0u;
static volatile uint32_t gWaitReady = 0u;
static uint32_t gWaitOpcode = 0u;
static uint32_t gWaitWords[4] = {};
static volatile uint32_t gDoneCount = 0u;
static volatile uint32_t gDoneBad = 0u;
static volatile uint32_t gRxCount = 0u;

static void cleanDcache(const void *p, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4u) << ((ctr >> 16) & 15u);
    for (uintptr_t a = uintptr_t(p) & ~(line - 1u); a < uintptr_t(p) + len; a += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void put32(Pkt *p, uint32_t v) { if (p->n + 4u <= sizeof(p->b)) { memcpy(p->b + p->n, &v, 4u); p->n += 4u; } }
static inline void put16(Pkt *p, uint32_t v) { if (p->n + 2u <= sizeof(p->b)) { p->b[p->n] = uint8_t(v); p->b[p->n + 1] = uint8_t(v >> 8); p->n += 2u; } }
static inline void put8(Pkt *p, uint32_t v)  { if (p->n < sizeof(p->b)) p->b[p->n++] = uint8_t(v); }
static inline void set32(Pkt *p, uint32_t at, uint32_t v) { memcpy(p->b + at, &v, 4u); }
static inline void padTo(Pkt *p, uint32_t end) { while (p->n < end && p->n < sizeof(p->b)) p->b[p->n++] = 0u; }

static void gprBegin(Pkt *p, uint32_t dst, uint32_t opcode) {
    p->n = 0u;
    put32(p, 0u);
    put32(p, kGprDomainAdsp | (kGprDomainApps << 8));
    put32(p, kOurPort);
    put32(p, dst);
    put32(p, ++gToken);
    put32(p, opcode);
}
static uint32_t gprFinish(Pkt *p) { set32(p, 0u, (6u << 4) | (p->n << 8)); return p->n; }
static uint32_t cmdBegin(Pkt *p) { uint32_t at = p->n; put32(p, 0); put32(p, 0); put32(p, 0); put32(p, 0); return at; }
static void cmdEnd(Pkt *p, uint32_t at) { set32(p, at + 12u, p->n - at - 16u); }
static uint32_t paramBegin(Pkt *p, uint32_t iid, uint32_t id) { uint32_t at = p->n; put32(p, iid); put32(p, id); put32(p, 0); put32(p, 0); return at; }
static void paramEnd(Pkt *p, uint32_t at) { padTo(p, at + ((p->n - at + 7u) & ~7u)); set32(p, at + 8u, p->n - at - 16u); }

static void onAdspAudioState(int up) {
    __atomic_store_n(&gAudioLinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
}

static void onAdspAudioRx(const uint8_t *data, uint32_t len) {
    __atomic_fetch_add(&gRxCount, 1u, __ATOMIC_RELAXED);
    if (!data || len < 24u) return;
    uint32_t hdr[6] = {};
    memcpy(hdr, data, 24u);
    const uint32_t tok = hdr[4];
    const uint32_t op = hdr[5];
    const uint32_t payLen = len - 24u;
    uint32_t w[4] = {};
    if (payLen > 0u) memcpy(w, data + 24u, payLen < 16u ? payLen : 16u);

    if (op == kOpWriteDone) {
        if (payLen >= 16u && w[3] != 0u) __atomic_fetch_add(&gDoneBad, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gDoneCount, 1u, __ATOMIC_RELEASE);
        return;
    }
    const uint32_t want = __atomic_load_n(&gWaitToken, __ATOMIC_ACQUIRE);
    if (want != 0u && tok == want) {
        gWaitOpcode = op;
        memcpy(gWaitWords, w, sizeof(w));
        __atomic_store_n(&gWaitReady, 1u, __ATOMIC_RELEASE);
    }
}

static bool gprCommand(Pkt *p, uint32_t timeoutMs, uint32_t *outOp, uint32_t outW[4]) {
    if (!(&dada_adsp_audio_send) || !__atomic_load_n(&gAudioLinkUp, __ATOMIC_ACQUIRE)) return false;
    uint32_t tok = 0u, sentOp = 0u;
    memcpy(&tok, p->b + 16u, 4u);
    memcpy(&sentOp, p->b + 20u, 4u);

    // Out-of-band APM payload if > 128 bytes
    if (p->n > 128u) {
        if (!gMapHandle || !gDmaBuf || p->n - 40u > kBufferBytes - kCmdOffset) return false;
        const uint32_t sz = p->n - 40u;
        memcpy(gDmaBuf + kCmdOffset, p->b + 40u, sz);
        cleanDcache(gDmaBuf + kCmdOffset, sz);
        const uint64_t at = gDspAddr + kCmdOffset;
        uint32_t h[4] = { uint32_t(at), uint32_t(at >> 32), gMapHandle, sz };
        memcpy(p->b + 24u, h, sizeof(h));
        p->n = 40u;
        gprFinish(p);
    }

    __atomic_store_n(&gWaitReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWaitToken, tok, __ATOMIC_RELEASE);
    if (dada_adsp_audio_send(p->b, p->n) != 0) {
        __atomic_store_n(&gWaitToken, 0u, __ATOMIC_RELEASE);
        return false;
    }
    for (uint32_t ms = 0u; ms < timeoutMs; ms += 2u) {
        if (&dada_adsp_audio_poll) dada_adsp_audio_poll();
        if (__atomic_load_n(&gWaitReady, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&gWaitToken, 0u, __ATOMIC_RELEASE);
            if (outOp) *outOp = gWaitOpcode;
            if (outW) memcpy(outW, gWaitWords, 16u);
            return true;
        }
        IOSleep(2);
    }
    __atomic_store_n(&gWaitToken, 0u, __ATOMIC_RELEASE);
    return false;
}

static bool apmOk(Pkt *p) {
    uint32_t sentOp = 0u, op = 0u, w[4] = {};
    memcpy(&sentOp, p->b + 20u, 4u);
    if (!gprCommand(p, 2000u, &op, w)) return false;
    if (op == kOpMemMapDone) { gMapHandle = w[0]; return gMapHandle != 0u; }
    return (op == kOpBasicRsp && w[0] == sentOp && w[1] == 0u);
}

struct ModDef { uint32_t mod, iid, ins, outs; };
struct LinkDef { uint32_t from, to; };

static void buildGraphOpen(Pkt *p, uint32_t sg, uint32_t dir, const ModDef *m, unsigned nm, const LinkDef *l, unsigned nl) {
    gprBegin(p, kApmIid, kOpGraphOpen);
    const uint32_t cmd = cmdBegin(p);
    uint32_t at = paramBegin(p, kApmIid, 0x08001001u);
    put32(p, 1); put32(p, sg); put32(p, 3);
    put32(p, 0x0800100eu); put32(p, 4); put32(p, 2);
    put32(p, 0x0800100fu); put32(p, 4); put32(p, dir);
    put32(p, 0x08001010u); put32(p, 4); put32(p, 1);
    paramEnd(p, at);
    at = paramBegin(p, kApmIid, 0x08001000u);
    put32(p, 1); put32(p, sg); put32(p, 4);
    put32(p, 0x08001011u); put32(p, 8); put32(p, 1); put32(p, 0x0b001001u);
    put32(p, 0x08001012u); put32(p, 4); put32(p, 1);
    put32(p, 0x08001013u); put32(p, 4); put32(p, 8192);
    put32(p, 0x08001014u); put32(p, 4); put32(p, 2);
    paramEnd(p, at);
    at = paramBegin(p, kApmIid, 0x08001002u);
    put32(p, 1); put32(p, sg); put32(p, sg); put32(p, nm);
    for (unsigned i = 0; i < nm; ++i) { put32(p, m[i].mod); put32(p, m[i].iid); }
    paramEnd(p, at);
    at = paramBegin(p, kApmIid, 0x08001003u);
    put32(p, nm);
    for (unsigned i = 0; i < nm; ++i) {
        put32(p, m[i].iid); put32(p, 1); put32(p, 0x08001015u); put32(p, 8); put32(p, m[i].ins); put32(p, m[i].outs);
    }
    paramEnd(p, at);
    at = paramBegin(p, kApmIid, 0x08001004u);
    put32(p, nl);
    for (unsigned i = 0; i < nl; ++i) { put32(p, l[i].from); put32(p, 1); put32(p, l[i].to); put32(p, 2); }
    paramEnd(p, at);
    cmdEnd(p, cmd);
    gprFinish(p);
}

static void putPcmOut(Pkt *p, uint32_t iid, uint32_t interleave) {
    const uint32_t at = paramBegin(p, iid, 0x08001008u);
    put32(p, 1); put32(p, 0x09001000u); put32(p, (16u + kChannels + 3u) & ~3u);
    put16(p, 16); put16(p, 1); put16(p, 16); put16(p, 15); put16(p, 1); put16(p, interleave); put16(p, 0);
    put16(p, kChannels); put8(p, 1); put8(p, 2);
    paramEnd(p, at);
}

static bool graphCmd(uint32_t op, uint32_t sg) {
    Pkt p;
    gprBegin(&p, kApmIid, op);
    const uint32_t cmd = cmdBegin(&p);
    const uint32_t at = paramBegin(&p, kApmIid, 0x08001005u);
    put32(&p, 1); put32(&p, sg);
    paramEnd(&p, at);
    cmdEnd(&p, cmd);
    gprFinish(&p);
    return apmOk(&p);
}

static const char *bringUpAudioGraphs() {
    Pkt p;
    // 1. Map 64 KiB DMA buffer
    gprBegin(&p, kApmIid, kOpMemMap);
    put16(&p, 3); put16(&p, 1); put32(&p, 0);
    put32(&p, uint32_t(gDspAddr)); put32(&p, uint32_t(gDspAddr >> 32)); put32(&p, kBufferBytes);
    padTo(&p, p.n + 16u);
    gprFinish(&p);
    if (!apmOk(&p)) return "mem-map-fail";

    // 2. Speaker device graph: I2S_SINK on secondary MI2S (48 kHz 16-bit stereo)
    static constexpr ModDef kSpkMods[1] = { { kModI2sSink, kIidSpeakerI2s, 1, 0 } };
    buildGraphOpen(&p, kSgSpeaker, 1u, kSpkMods, 1u, nullptr, 0u);
    if (!apmOk(&p)) return "open-spk-fail";

    gprBegin(&p, kApmIid, kOpSetCfg);
    uint32_t cmd = cmdBegin(&p);
    uint32_t at = paramBegin(&p, kIidSpeakerI2s, 0x08001019u); // LPAIF, secondary(1), data line 1(2), clock master(1)
    put32(&p, 0); put32(&p, 1); put16(&p, 2); put16(&p, 1);
    paramEnd(&p, at);
    at = paramBegin(&p, kIidSpeakerI2s, 0x08001017u); // 48 kHz, 16-bit, 2ch, fixed-point
    put32(&p, kRate); put16(&p, 16); put16(&p, kChannels); put32(&p, 1);
    paramEnd(&p, at);
    at = paramBegin(&p, kIidSpeakerI2s, 0x08001018u); // frame size factor 1
    put32(&p, 1);
    paramEnd(&p, at);
    cmdEnd(&p, cmd);
    gprFinish(&p);
    if (!apmOk(&p)) return "cfg-i2s-fail";

    // 3. Playback stream graph: WR_SHMEM -> PCM_DEC -> PCM_CNV -> I2S_SINK
    static constexpr ModDef kPlayMods[3] = {
        { kModWrShmem, kIidPlayShmem, 0, 1 },
        { kModPcmDec,  kIidPlayDec,   1, 1 },
        { kModPcmCnv,  kIidPlayCnv,   1, 1 },
    };
    static constexpr LinkDef kLinks[3] = {
        { kIidPlayShmem, kIidPlayDec },
        { kIidPlayDec,   kIidPlayCnv },
        { kIidPlayCnv,   kIidSpeakerI2s },
    };
    buildGraphOpen(&p, kSgPlay, 2u, kPlayMods, 3u, kLinks, 3u);
    if (!apmOk(&p)) return "open-play-fail";

    gprBegin(&p, kApmIid, kOpSetCfg);
    cmd = cmdBegin(&p);
    putPcmOut(&p, kIidPlayDec, 1u);
    putPcmOut(&p, kIidPlayCnv, 3u);
    cmdEnd(&p, cmd);
    gprFinish(&p);
    if (!apmOk(&p)) return "cfg-dec-fail";

    gprBegin(&p, kApmIid, kOpSetCfg);
    cmd = cmdBegin(&p);
    at = paramBegin(&p, kIidPlayShmem, 0x0800100cu);
    const uint32_t body = (12u + 16u + kChannels + 7u) & ~7u;
    put32(&p, 1); put32(&p, 0x09001000u); put32(&p, body + 4u);
    put32(&p, kRate); put16(&p, 16); put16(&p, 1); put16(&p, 16); put16(&p, 15); put16(&p, 1); put16(&p, kChannels);
    put8(&p, 1); put8(&p, 2);
    paramEnd(&p, at);
    cmdEnd(&p, cmd);
    gprFinish(&p);
    if (!apmOk(&p)) return "cfg-shmem-fail";

    // 4. Prepare & Start speaker + play subgraphs
    if (!graphCmd(kOpGraphPrepare, kSgSpeaker)) return "prep-spk-fail";
    if (!graphCmd(kOpGraphPrepare, kSgPlay))    return "prep-play-fail";
    if (!graphCmd(kOpGraphStart,   kSgSpeaker)) return "start-spk-fail";
    if (!graphCmd(kOpGraphStart,   kSgPlay))    return "start-play-fail";
    return nullptr;
}

static bool sendPeriod(uint32_t slot) {
    if (!(&dada_adsp_audio_send) || !gMapHandle) return false;
    cleanDcache(gDmaBuf + slot * kPeriodBytes, kPeriodBytes);
    const uint64_t addr = gDspAddr + uint64_t(slot) * kPeriodBytes;
    Pkt p;
    gprBegin(&p, kIidPlayShmem, kOpWrite);
    put32(&p, uint32_t(addr)); put32(&p, uint32_t(addr >> 32)); put32(&p, gMapHandle); put32(&p, kPeriodBytes);
    put32(&p, 0); put32(&p, 0); put32(&p, 0);
    put32(&p, 0); put32(&p, 0); put32(&p, 0); put32(&p, 0);
    gprFinish(&p);
    return dada_adsp_audio_send(p.b, p.n) == 0;
}

static volatile uint32_t gProbeStarted = 0u;
static NativeIOA2SharedState gAudioShared = {};
static volatile int32_t gAudioCounters[8] = {};

static void dadaAudioWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "dada-audio");
    IOSleep(2500u);
    IOService *platform = IOService::getPlatform();

    // 1. Publish iOS 27 NativeIOA2Audio endpoints (3-wrap 19.2 MHz ZTS slew for smooth audiomxd PLL lock)
    NativeIOA2Config cfg = {};
    native_ioa2_config_init_defaults(&cfg);
    native_ioa2_config_set_slew_19_2mhz(&cfg);
    cfg.initial_route = NATIVE_IOA2_ROUTE_SPEAKER;
    cfg.endpoint_mask = NATIVE_IOA2_EP_ALL;
    cfg.manufacturer = "Apple";
    cfg.service_counters = gAudioCounters;
    const int pubRc = native_ioa2_audio_publish_into(&cfg, &gAudioShared);
    if (platform) platform->setProperty("DadaAudioPublishRc", static_cast<uint32_t>(pubRc), 32);

    // 2. Map TLMM, bring up dual CS35L43 amps & configure GPIO 121..124 I2S1
    if (!gTlmm.open(kTlmmPhys, kTlmmSize)) {
        if (platform) platform->setProperty("DadaAudioPipeline", "tlmm-map-fail");
        return;
    }
    initAndSetupAmps(platform);
    configureI2s1Pins();

    // 3. Allocate 64 KiB DMA buffer (< 64 GiB) and map to low 32-bit IOVA 0x40000000 via APPS SMMU Stage-1
    gDmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        kBufferBytes, 0x0000000ffffff000ULL);
    if (!gDmaDesc || gDmaDesc->prepare() != kIOReturnSuccess) {
        if (platform) platform->setProperty("DadaAudioPipeline", "dma-alloc-fail");
        return;
    }
    IOByteCount segLen = 0;
    gDmaPa = gDmaDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    gDmaBuf = reinterpret_cast<uint8_t *>(gDmaDesc->getBytesNoCopy());
    if (!gDmaBuf || !gDmaPa || segLen < kBufferBytes) {
        if (platform) platform->setProperty("DadaAudioPipeline", "dma-pa-fail");
        return;
    }
    bzero(gDmaBuf, kBufferBytes);
    cleanDcache(gDmaBuf, kBufferBytes);
    gDspAddr = uint64_t(kPcmIova) | (1ULL << 32);
    if (const char *smmuErr = setupSmmuStage1(gDmaPa)) {
        if (platform) platform->setProperty("DadaAudioPipeline", smmuErr);
        return;
    }

    // 4. Attach ADSP "adsp_apps" GLINK and wait for SPF READY
    if (&dada_adsp_audio_set_callbacks) {
        dada_adsp_audio_set_callbacks(onAdspAudioState, onAdspAudioRx);
    }
    bool spfReady = false;
    for (unsigned tries = 0; tries < 60u && !spfReady; ++tries) {
        if (__atomic_load_n(&gAudioLinkUp, __ATOMIC_ACQUIRE)) {
            Pkt p;
            gprBegin(&p, kApmIid, kOpGetSpfState);
            gprFinish(&p);
            uint32_t op = 0u, w[4] = {};
            if (gprCommand(&p, 500u, &op, w) && op == kOpRspSpfState && w[0] == 1u) {
                spfReady = true;
                break;
            }
        }
        IOSleep(250);
    }
    if (platform) platform->setProperty("DadaAudioSpfState", spfReady ? "READY" : "TIMEOUT");
    if (!spfReady) return;

    // 5. Bring up AudioReach secondary MI2S playback graphs
    if (const char *gErr = bringUpAudioGraphs()) {
        printf("[dada-audio] AudioReach graph failed: %s\n", gErr);
        if (platform) platform->setProperty("DadaAudioPipeline", gErr);
        return;
    }
    printf("[dada-audio] AudioReach secondary MI2S + CS35L43 ready (pa=%#llx handle=%#x)\n", gDmaPa, gMapHandle);
    if (platform) platform->setProperty("DadaAudioPipeline", "RUNNING");

    // 6. Real-time 10ms stereo PCM pump from NativeIOA2Audio -> ADSP -> dual CS35L43
    uint32_t sent = 0u, nextSlot = 0u, quiet = kQuietPeriods;
    uint32_t lastEpoch = 0u;
    uint32_t lastDoneReported = 0u;
    uint64_t dmaDoneBase = 0ULL;
    uint64_t readPosQ16 = 0ULL; // 48.16 fixed-point frame position in CoreAudio ring
    uint64_t lastClientPos = 0ULL;
    uint32_t ufCount = 0u;
    uint32_t resyncCount = 0u;
    uint32_t lastStatsDone = 0u;
    bool ringSynced = false;
    bool wasPlaying = false;
    bool ampsOn = false;
    bool adspIdle = false;
    int16_t lastL = 0, lastR = 0;
    // 8192-frame (170.7 ms) ring: 3-wrap 19.2 MHz ZTS slew consumes 2560 frames (53.3 ms) over the
    // first 0.56 s. Starting at 4608 frames (96 ms) absorbs the entire 2560-frame slew + 1024-frame
    // CoreAudio bursts with ZERO underflows and ZERO resampling (pure 1:1 48 kHz -> settles at ~2048).
    constexpr uint64_t kTargetLagFrames = 4608ULL;
    constexpr uint64_t kResyncMaxLagFrames = 7168ULL; // >149 ms jump -> resync
    constexpr uint32_t kFadeFrames = 192u;            // 4 ms click-free linear fade-in / fade-out
    uint32_t lastStepQ16 = 65536u;
    uint32_t lastVol = 0u;

    auto fillFadeOutSilence = [&](int16_t *dst) {
        if (wasPlaying && (lastL != 0 || lastR != 0)) {
            for (uint32_t i = 0; i < kFadeFrames; ++i) {
                const int32_t scale = int32_t(kFadeFrames - i);
                dst[i * 2u]      = int16_t((int32_t(lastL) * scale) / int32_t(kFadeFrames));
                dst[i * 2u + 1u] = int16_t((int32_t(lastR) * scale) / int32_t(kFadeFrames));
            }
            bzero(dst + kFadeFrames * 2u, (kPeriodFrames - kFadeFrames) * kChannels * sizeof(int16_t));
        } else {
            bzero(dst, kPeriodBytes);
        }
        lastL = 0;
        lastR = 0;
        wasPlaying = false;
    };

    uint32_t botPct = 70u;  // Additional -3.1 dB digital trim on Bottom (0x40 / L); combined with hw gain 10 vs 19 (~-7.6 dB)
    uint32_t topPct = 100u;
    PE_parse_boot_argn("dada-bot-pct", &botPct, sizeof(botPct));
    PE_parse_boot_argn("dada-top-pct", &topPct, sizeof(topPct));
    if (botPct > 100u) botPct = 100u;
    if (topPct > 100u) topPct = 100u;

    for (;;) {
        if (&dada_adsp_audio_poll) dada_adsp_audio_poll();
        const bool spkRun = (__atomic_load_n(&gAudioShared.speaker_running, __ATOMIC_ACQUIRE) != 0u);
        const bool rcvRun = (__atomic_load_n(&gAudioShared.receiver_running, __ATOMIC_ACQUIRE) != 0u);
        const bool anyOut = spkRun || rcvRun;
        const uint32_t route = spkRun ? NATIVE_IOA2_ROUTE_SPEAKER : NATIVE_IOA2_ROUTE_RECEIVER;
        const uint32_t done = __atomic_load_n(&gDoneCount, __ATOMIC_ACQUIRE);

        const uint32_t ep = __atomic_load_n(&gAudioShared.output_epoch, __ATOMIC_ACQUIRE);
        if (ep != lastEpoch) {
            lastEpoch = ep;
            ringSynced = false;
            readPosQ16 = 0ULL;
            lastClientPos = 0ULL;
            dmaDoneBase = uint64_t(done) * kPeriodFrames;
            lastDoneReported = done;
        }

        // Idle power save: once no audio is active and amps have powered down after 5 s of silence,
        // stop hammering ADSP with 50 Hz dummy OP_WRITE packets so ADSP/GLINK/SMMU can sleep cleanly.
        if (!anyOut && !ampsOn && quiet >= kQuietPeriods) {
            adspIdle = true;
            ringSynced = false;
            wasPlaying = false;
            IOSleep(100);
            continue;
        }
        if (adspIdle) {
            adspIdle = false;
            sent = done;
            dmaDoneBase = uint64_t(done) * kPeriodFrames;
            lastDoneReported = done;
        }

        // Power on CS35L43 amps as soon as an output stream starts (during silence pre-roll)
        // so bit-bang I2C and amp ramp-up finish BEFORE the first PCM frame arrives.
        if (anyOut && !ampsOn) {
            setAmpsPower(true);
            ampsOn = true;
            quiet = 0u;
        }

        // Report actual hardware-completed DMA frames (from OP_WRITE_DONE) to keep CoreAudio ZTS phase-locked.
        if (anyOut && done != lastDoneReported) {
            lastDoneReported = done;
            const uint64_t totalDoneFrames = uint64_t(done) * kPeriodFrames;
            if (totalDoneFrames >= dmaDoneBase) {
                native_ioa2_on_output_dma(route, totalDoneFrames - dmaDoneBase, mach_absolute_time());
            }
        }

        while (sent - done < kInFlight) {
            const uint32_t slot = nextSlot % kSlots;
            int16_t *dst = reinterpret_cast<int16_t *>(gDmaBuf + slot * kPeriodBytes);
            bool loud = false;
            if (anyOut) {
                const uint32_t vol = spkRun ? __atomic_load_n(&gAudioShared.speaker_volume, __ATOMIC_RELAXED)
                                            : __atomic_load_n(&gAudioShared.receiver_volume, __ATOMIC_RELAXED);
                lastVol = vol;
                const uint32_t q15 = native_ioa2_volume_q15(vol);
                const int16_t *srcRing = spkRun ? gAudioShared.speaker_ring : gAudioShared.receiver_ring;
                const uint32_t srcCh = spkRun ? 2u : 1u;
                if (srcRing) {
                    const uint64_t clientPos = native_ioa2_client_output_pos(route);
                    lastClientPos = clientPos;
                    uint64_t readFrame = readPosQ16 >> 16;
                    if (clientPos < readFrame) {
                        readPosQ16 = 0ULL;
                        readFrame = 0ULL;
                        ringSynced = false;
                    }
                    if (!ringSynced) {
                        if (clientPos >= readFrame + kTargetLagFrames) {
                            readPosQ16 = (clientPos - kTargetLagFrames) << 16;
                            readFrame = readPosQ16 >> 16;
                            ringSynced = true;
                        }
                    } else if (clientPos > readFrame + kResyncMaxLagFrames) {
                        readPosQ16 = (clientPos - kTargetLagFrames) << 16;
                        readFrame = readPosQ16 >> 16;
                        wasPlaying = false;
                        ++resyncCount;
                    }
                    const int64_t avail = int64_t(clientPos) - int64_t(readFrame);
                    if (ringSynced && avail >= int64_t(kPeriodFrames)) {
                        // Pure 1:1 bit-perfect 48 kHz (no pitch warble / linear-interp aliasing).
                        const uint32_t stepQ16 = 65536u;
                        readPosQ16 &= ~0xffffULL;
                        lastStepQ16 = stepQ16;
                        const bool needFadeIn = !wasPlaying;
                        for (uint32_t i = 0; i < kPeriodFrames; ++i) {
                            const uint32_t idx0 = uint32_t((readPosQ16 >> 16) % NATIVE_IOA2_RING_FRAMES);
                            const uint32_t frac = uint32_t(readPosQ16 & 0xffffu);
                            int32_t l, r;
                            if (frac == 0u) {
                                l = (srcCh == 2u) ? srcRing[idx0 * 2u] : srcRing[idx0];
                                r = (srcCh == 2u) ? srcRing[idx0 * 2u + 1u] : srcRing[idx0];
                            } else {
                                const uint32_t idx1 = (idx0 + 1u) % NATIVE_IOA2_RING_FRAMES;
                                const int32_t l0 = (srcCh == 2u) ? srcRing[idx0 * 2u] : srcRing[idx0];
                                const int32_t r0 = (srcCh == 2u) ? srcRing[idx0 * 2u + 1u] : srcRing[idx0];
                                const int32_t l1 = (srcCh == 2u) ? srcRing[idx1 * 2u] : srcRing[idx1];
                                const int32_t r1 = (srcCh == 2u) ? srcRing[idx1 * 2u + 1u] : srcRing[idx1];
                                l = l0 + (((l1 - l0) * int32_t(frac)) >> 16);
                                r = r0 + (((r1 - r0) * int32_t(frac)) >> 16);
                            }
                            l = (l * int32_t(q15)) >> 15;
                            r = (r * int32_t(q15)) >> 15;
                            if (spkRun) {
                                l = (l * int32_t(botPct)) / 100;
                                r = (r * int32_t(topPct)) / 100;
                            }
                            if (needFadeIn && i < kFadeFrames) {
                                l = (l * int32_t(i)) / int32_t(kFadeFrames);
                                r = (r * int32_t(i)) / int32_t(kFadeFrames);
                            }
                            dst[i * 2u] = int16_t(l);
                            dst[i * 2u + 1u] = int16_t(r);
                            if (l > 8 || l < -8 || r > 8 || r < -8) loud = true;
                            readPosQ16 += stepQ16;
                        }
                        lastL = dst[(kPeriodFrames - 1u) * 2u];
                        lastR = dst[(kPeriodFrames - 1u) * 2u + 1u];
                        wasPlaying = true;
                    } else {
                        if (ringSynced) {
                            ++ufCount;
                            ringSynced = false;
                        }
                        fillFadeOutSilence(dst);
                    }
                } else {
                    fillFadeOutSilence(dst);
                }
            } else {
                ringSynced = false;
                fillFadeOutSilence(dst);
            }

            quiet = (anyOut || loud) ? 0u : (quiet < kQuietPeriods ? quiet + 1u : quiet);
            if (!sendPeriod(slot)) break;
            ++sent;
            ++nextSlot;
        }

        if (anyOut && (done - lastStatsDone) >= 50u) {
            lastStatsDone = done;
            char stBuf[160];
            const uint64_t rf = readPosQ16 >> 16;
            const int64_t lag = (lastClientPos >= rf) ? int64_t(lastClientPos - rf) : -1;
            snprintf(stBuf, sizeof(stBuf),
                     "sent=%u done=%u bad=%u uf=%u resync=%u lag=%lld step=%u vol=%u amps=%u/%#x",
                     sent, done, __atomic_load_n(&gDoneBad, __ATOMIC_RELAXED),
                     ufCount, resyncCount, (long long)lag, lastStepQ16, lastVol,
                     ampsOn ? 1u : 0u, gAmpsReadyMask);
            printf("[dada-audio] %s\n", stBuf);
            if (platform) platform->setProperty("DadaAudioStats", stBuf);
        }

        if (ampsOn && !anyOut && quiet >= kQuietPeriods) {
            setAmpsPower(false);
            ampsOn = false;
        }
        if (anyOut) {
            native_ioa2_audio_tick();
            IOSleep(4);
        } else {
            IOSleep(20);
        }
    }
}

} // namespace

extern "C" void dada_audio_probe(void) {
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    unsigned enable = 1u;
    PE_parse_boot_argn("dada-audio", &enable, sizeof(enable));
    if (!enable) return;
    thread_t thr = THREAD_NULL;
    if (kernel_thread_start(dadaAudioWorker, nullptr, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
        thread_deallocate(thr);
    }
}
