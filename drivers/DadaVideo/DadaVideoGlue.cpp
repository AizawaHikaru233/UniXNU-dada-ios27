// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) iOS 27 late-init glue for Sm8750Video + AppleVideoToolboxParavirtualizationDriver.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void dada_sm8750_video_static_init(void) __asm__("__GLOBAL__sub_I_Sm8750Video.cpp");
void dada_sm8750_vtpv_static_init(void) __asm__("__GLOBAL__sub_I_Sm8750VideoVTParavirt.cpp");

extern "C" boolean_t pmap_valid_address(uint64_t pa);
extern "C" int arm_aperture_contains_pa(unsigned long long pa) {
    return pmap_valid_address(pa) ? 1 : 0;
}
extern "C" int sm8750_cpuidle_latency_hold(uint32_t) { return 1; }
extern "C" void sm8750_cpuidle_latency_release(int) {}
struct GpuFrame;
extern "C" int sm8750_gpu_frame_wait(GpuFrame *) { return 0; }

volatile uint32_t sm8750_mm_votes_owner = 0;
volatile uint32_t sm8750_mm_votes[32] = {};
volatile uint32_t sm8750_scm_owner = 0;
}

namespace {

static bool gVideoStarted = false;

static void dadaActivateLlcc(IOService *platform) {
    static constexpr uint64_t kLlccBcastOrPa  = 0x26800000ULL;
    static constexpr uint64_t kLlccBcastAndPa = 0x26C00000ULL;
    static constexpr uint64_t kLlccBank0Pa    = 0x24800000ULL;
    static constexpr uint32_t kLlccStatus0Off = 0x6400Cu;
    struct Slice { const char *name; uint32_t id, kib; bool fixed, write_scid, write_cacheable; };
    static constexpr Slice kSlices[] = {
        { "CPUSS",   1, 5120, false, true,  false },
        { "GPU",     9, 5632, true,  true,  true  },
        { "GPUHTW", 11,  512, true,  false, false },
        { "MMUHWT", 18,  768, true,  false, false },
        { "WRCACHE",31,  512, true,  false, false },
    };
    auto mapRo = [](uint64_t pa, uint32_t len, IOMemoryDescriptor **outMd, IOMemoryMap **outMap) -> volatile uint32_t * {
        *outMd = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
        if (!*outMd) return nullptr;
        *outMap = (*outMd)->map(kIOMapInhibitCache);
        if (!*outMap) { (*outMd)->release(); *outMd = nullptr; return nullptr; }
        return reinterpret_cast<volatile uint32_t *>((*outMap)->getVirtualAddress());
    };
    IOMemoryDescriptor *md0 = nullptr, *mdAnd = nullptr, *mdOr = nullptr;
    IOMemoryMap *m0 = nullptr, *mAnd = nullptr, *mOr = nullptr;
    volatile uint32_t *bank0 = mapRo(kLlccBank0Pa + (kLlccStatus0Off & ~0xfffu), 0x1000, &md0, &m0);
    volatile uint32_t *every = mapRo(kLlccBcastAndPa, 0x20000, &mdAnd, &mAnd);
    volatile uint32_t *any   = mapRo(kLlccBcastOrPa,  0x43000, &mdOr,  &mOr);
    uint32_t okMask = 0;
    if (bank0 && every && any) {
        const uint32_t banks = bank0[(kLlccStatus0Off & 0xfffu) / 4u] >> 28;
        for (const auto &s : kSlices) {
            if (!banks) break;
            volatile uint32_t *attr = any + (0x41000u + 64u * s.id) / 4u;
            volatile uint32_t *ctrl = any + (s.id * 0x1000u) / 4u;
            const uint32_t found = ctrl[1];
            uint32_t us = 0;
            attr[0] = 0;
            attr[2] = 0xffffffffu;
            attr[4] = (s.fixed ? (1u << 8) : 0u) | (1u << 12);
            attr[5] = s.kib * 1024u / banks / 64u;
            if (s.write_scid) any[0x42080u / 4u] |= (1u << s.id);
            if (s.write_cacheable) any[0x42088u / 4u] |= (1u << s.id);
            __asm__ volatile("dsb sy" ::: "memory");
            ctrl[0] = (1u << 1) | (1u << 0);
            __asm__ volatile("dsb sy" ::: "memory");
            ctrl[0] = (1u << 1);
            __asm__ volatile("dsb sy" ::: "memory");
            while ((!(every[(s.id * 0x1000u) / 4u + 1] & (1u << 4)) || (ctrl[1] & (1u << 1))) && us++ < 100) {
                IODelay(1);
            }
            if (!(ctrl[1] & (1u << 1))) okMask |= (1u << s.id);
            IOLog("[dada-llcc] %s (SCID %u) %u KiB banks=%u: %#x -> %#x (%u us)\n",
                  s.name, s.id, s.kib, banks, found, ctrl[1], us);
            ctrl[2] = 1;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (platform) platform->setProperty("DadaLlccActiveMask", okMask, 32);
    }
    if (mOr) mOr->release();
    if (mdOr) mdOr->release();
    if (mAnd) mAnd->release();
    if (mdAnd) mdAnd->release();
    if (m0) m0->release();
    if (md0) md0->release();
}

static void dadaVideoWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "dada-video");
    IOSleep(3500u);

    IOService *platform = IOService::getPlatform();

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("[dada-video] preModLoad failed\n");
        return;
    }
    dada_sm8750_video_static_init();
    dada_sm8750_vtpv_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        IOLog("[dada-video] postModLoad failed\n");
        return;
    }

    if (!platform) {
        IOLog("[dada-video] no IOPlatformExpert\n");
        return;
    }
    IOService *provider = platform->getProvider();
    if (!provider) provider = platform;
    platform->setProperty("DadaVideoProviderClass", provider->getMetaClass()->getClassName());
    OSObject *obj = OSMetaClass::allocClassWithName("Sm8750Video");
    IOService *svc = OSDynamicCast(IOService, obj);
    if (!svc) {
        OSSafeReleaseNULL(obj);
        IOLog("[dada-video] alloc Sm8750Video failed\n");
        return;
    }
    SInt32 score = 0;
    bool ok = svc->init() && svc->attach(provider) && svc->probe(provider, &score) && svc->start(provider);
    platform->setProperty("DadaVideoStartOk", ok ? 1u : 0u, 32);
    if (!ok) {
        svc->detach(provider);
        svc->release();
        IOLog("[dada-video] Sm8750Video start declined/failed\n");
        return;
    }
    svc->registerService();
    svc->release();
    IOLog("[dada-video] Sm8750Video + VideoToolbox paravirt started\n");
}

} // namespace

extern "C" void dada_video_probe(void) {
    dadaActivateLlcc(IOService::getPlatform());
    uint32_t lvl = 0;
    PE_parse_boot_argn("sm8750-video", &lvl, sizeof(lvl));
    if (lvl == 0) return;
    if (gVideoStarted) return;
    gVideoStarted = true;
    thread_t th = nullptr;
    if (kernel_thread_start(dadaVideoWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
