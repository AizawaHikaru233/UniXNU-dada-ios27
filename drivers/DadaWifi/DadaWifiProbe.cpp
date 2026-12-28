// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) WCN7860 Wi-Fi 7 platform glue, RPMh DRV-2 bridge & probe entry point.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "Sm8750RpmhVote.h"
#include "Sm8750Spmi.h"

extern "C" {
volatile uint32_t sm8750_gcc_vote_owner = 0;
volatile uint32_t sm8750_rpmh_drv2_owner = 0;
volatile uint32_t sm8750_apps_smmu_owner = 0;
volatile uint32_t sm8750_wcn_rails_state = 0;
volatile uint32_t sm8750_wcn_pmu_owner = 0;
Sm8750SpmiWords sm8750_spmi_words = {};

void dada_wifi_probe(void);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
}

// Firmware is loaded directly at runtime from Xiaomi 15's modem_a/modem_b UFS partition
// via NativeUfs (WifiFirmware.c); userspace firmware upload is not used on dada.
IOReturn erhai_wifi_accept_firmware(OSData *&, OSDictionary *, uint64_t, bool *) {
    return kIOReturnUnsupported;
}
void erhai_wifi_release_firmware() {}

namespace {

constexpr uint64_t kGicdBase        = 0x16000000ULL;
constexpr uint32_t kGicdBytes       = 0x10000u;
constexpr uint32_t kGicdIsenabler   = 0x0100u;
constexpr uint32_t kGicdIcenabler   = 0x0180u;

constexpr uint64_t kRscDrv2Base     = 0x16520000ULL;
constexpr uint32_t kRscDrv2Bytes    = 0x10000u;
constexpr uint32_t kRscTcsBlock     = 0x0d00u;

// SM8750 Apps RSC DRV-2 v3.0 TCS register layout (relative to DRV2 + 0xd00),
// verified against UniXNU-dada-ios27/package/QcomRpmh.c (qcom_rsc_layout v3).
constexpr uint32_t kTcsStride       = 0x2a0u; // 672
constexpr uint32_t kCmdStride       = 0x18u;  // 24
constexpr uint32_t kIrqStatus       = 0x04u;
constexpr uint32_t kIrqClear        = 0x08u;
constexpr uint32_t kWaitForCmpl     = 0x20u;
constexpr uint32_t kTcsControl      = 0x24u;
constexpr uint32_t kTcsStatus       = 0x28u;
constexpr uint32_t kCmdEnable       = 0x2cu;
constexpr uint32_t kCmdMsgid        = 0x34u;
constexpr uint32_t kCmdAddr         = 0x38u;
constexpr uint32_t kCmdData         = 0x3cu;

static volatile uint32_t *gGicd = nullptr;
static volatile uint32_t *gRscDrv2 = nullptr;
static IOLock *gRpmhLock = nullptr;

static inline uint32_t rd32(volatile uint32_t *base, uint32_t off) {
    return base[off >> 2];
}
static inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t val) {
    base[off >> 2] = val;
}

static volatile uint32_t *mapMmioOnce(volatile uint32_t *&slot, uint64_t pa, uint32_t bytes) {
    volatile uint32_t *cur = __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
    if (cur) return cur;
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(pa, bytes, kIODirectionInOut);
    IOMemoryMap *map = desc ? desc->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (desc) desc->release();
    if (!map || !map->getVirtualAddress()) {
        if (map) map->release();
        return nullptr;
    }
    cur = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    __atomic_store_n(&slot, cur, __ATOMIC_RELEASE);
    return cur;
}

} // namespace

extern "C" IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled) {
    if (intid < 32u || intid >= 1020u) return kIOReturnBadArgument;
    volatile uint32_t *gicd = mapMmioOnce(gGicd, kGicdBase, kGicdBytes);
    if (!gicd) return kIOReturnNoMemory;
    const uint32_t reg = (enabled ? kGicdIsenabler : kGicdIcenabler) + ((intid >> 5) << 2);
    wr32(gicd, reg, 1u << (intid & 31u));
    __asm__ volatile("dsb sy" ::: "memory");
    return kIOReturnSuccess;
}

extern "C" int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count) {
    if (state != 0u || !cmds || count == 0u || count > 16u) return -22;
    volatile uint32_t *rsc = mapMmioOnce(gRscDrv2, kRscDrv2Base, kRscDrv2Bytes);
    if (!rsc) return -12;
    if (!gRpmhLock) {
        IOLock *l = IOLockAlloc();
        IOLock *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gRpmhLock, &expected, l, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (l) IOLockFree(l);
        }
    }
    if (gRpmhLock) IOLockLock(gRpmhLock);

    volatile uint32_t *tcsBase = reinterpret_cast<volatile uint32_t *>(
        reinterpret_cast<uintptr_t>(rsc) + kRscTcsBlock);

    // Pick an idle ACTIVE TCS (0..2); wait up to 50 ms if all busy.
    int chosen = -1;
    for (unsigned attempt = 0; attempt < 5000u && chosen < 0; ++attempt) {
        for (int t = 0; t < 3; ++t) {
            const uint32_t st = rd32(tcsBase, uint32_t(t) * kTcsStride + kTcsStatus);
            if ((st & 1u) != 0u) {
                chosen = t;
                break;
            }
        }
        if (chosen < 0) IODelay(10);
    }
    if (chosen < 0) {
        if (gRpmhLock) IOLockUnlock(gRpmhLock);
        return -16;
    }

    const uint32_t base = uint32_t(chosen) * kTcsStride;
    wr32(tcsBase, base + kTcsControl, 0u);
    wr32(tcsBase, kIrqClear, 1u << chosen);
    uint32_t waitMask = 0u;
    uint32_t enMask = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t cOff = base + i * kCmdStride;
        const uint32_t msgId = (1u << 16) | (cmds[i].wait ? (1u << 8) : 0u) | 8u;
        wr32(tcsBase, cOff + kCmdMsgid, msgId);
        wr32(tcsBase, cOff + kCmdAddr, cmds[i].addr);
        wr32(tcsBase, cOff + kCmdData, cmds[i].data);
        enMask |= (1u << i);
        if (cmds[i].wait) waitMask |= (1u << i);
    }
    wr32(tcsBase, base + kWaitForCmpl, waitMask);
    wr32(tcsBase, base + kCmdEnable, enMask);
    __asm__ volatile("dsb sy" ::: "memory");

    // Trigger TCS (active mode, then trigger)
    wr32(tcsBase, base + kTcsControl, 1u << 16);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(tcsBase, base + kTcsControl, (1u << 16) | (1u << 24));
    __asm__ volatile("dsb sy" ::: "memory");

    // Poll TCS done (up to 100 ms)
    bool done = false;
    for (unsigned us = 0; us < 100000u; us += 10u) {
        const uint32_t irq = rd32(tcsBase, kIrqStatus);
        if ((irq & (1u << chosen)) != 0u) {
            done = true;
            break;
        }
        IODelay(10);
    }
    // Reclaim TCS
    wr32(tcsBase, kIrqClear, 1u << chosen);
    wr32(tcsBase, base + kTcsControl, 0u);
    wr32(tcsBase, base + kCmdEnable, 0u);
    __asm__ volatile("dsb sy" ::: "memory");

    if (gRpmhLock) IOLockUnlock(gRpmhLock);
    return done ? 0 : -60;
}

static volatile uint32_t gDadaWifiStarted = 0;

extern "C" void dada_wifi_probe(void) {
    unsigned level = 0;
    if (!PE_parse_boot_argn("sm8750-wifi", &level, sizeof(level)) || level == 0u) return;
    if (__atomic_exchange_n(&gDadaWifiStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    IOService *platform = IOService::getPlatform();
    IOService *provider = (platform && platform->getProvider()) ? platform->getProvider() : platform;
    if (!provider) {
        printf("[dada-wifi] probe aborted: no platform\n");
        return;
    }
    OSObject *obj = OSMetaClass::allocClassWithName("Sm8750Wifi");
    IOService *wifi = OSDynamicCast(IOService, obj);
    if (!wifi) {
        OSSafeReleaseNULL(obj);
        printf("[dada-wifi] probe aborted: Sm8750Wifi metaclass not found\n");
        return;
    }
    if (!wifi->init(nullptr)) {
        wifi->release();
        printf("[dada-wifi] init failed\n");
        return;
    }
    if (!wifi->attach(provider)) {
        wifi->release();
        printf("[dada-wifi] attach failed\n");
        return;
    }
    SInt32 score = 100;
    IOService *probed = wifi->probe(provider, &score);
    if (!probed || !wifi->start(provider)) {
        wifi->detach(provider);
        wifi->release();
        printf("[dada-wifi] probe/start failed (level=%u)\n", level);
        return;
    }
    printf("[dada-wifi] Sm8750Wifi started (level=%u)\n", level);
}
