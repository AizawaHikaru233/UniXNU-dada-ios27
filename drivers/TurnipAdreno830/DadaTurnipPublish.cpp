// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) iOS 27 TurnipMetal publisher:
// loads IOGPUFamily, initializes staged AGXAccelerator (IOAcceleratorES),
// binds TurnipMetal's GpuStart() to it, publishes MetalPluginName="TurnipMetal"
// and MetalPluginClassName="TurnipMetalDevice" with NativeSandboxGrantAll=true.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>

#include "A830Dcvs.h"
#include "Adreno830Start.h"
#include "Adreno830Status.h"
#include "FrameTrace.h"
#include "GpuUserClient.h"
#include "NativeAdrenoPciIdentity.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void __GLOBAL__sub_I_DadaTurnipAccelerator(void) __asm("__GLOBAL__sub_I_DadaTurnipAccelerator.cpp");
IOService *dada_turnip_accelerator_allocate(void);
unsigned dada_turnip_accelerator_instance_size(void);
void native_adreno_wait_display_idle(uint32_t timeout_us);
volatile uint32_t native_adreno_io_coherent = 2u;
}

// Off-by-default frame trace ring expected by Sm8750Gpu A830Irq.cpp / A830Dcvs.cpp.
extern "C" ErhaiTraceRing erhai_trace_gpu = {};

static IOService *gAccelerator = nullptr;
static void (*gPendingDisplayWakeCb)(void *) = nullptr;
static void *gPendingDisplayWakeCtx = nullptr;

static void setBytes(IOService *service, const char *key, const void *bytes, unsigned count) {
    if (OSData *data = OSData::withBytes(bytes, count)) {
        service->setProperty(key, data);
        data->release();
    }
}

IOReturn GpuPublish(GpuDevice *device, const GpuDeviceConfig &config) {
    const OSReturn kextRc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    printf("[dada-turnip] IOGPUFamily load rc=0x%x\n", static_cast<unsigned>(kextRc));
    const OSSymbol *baseSym = OSSymbol::withCString("IOAcceleratorES");
    const OSMetaClass *baseMeta = baseSym ? OSMetaClass::getMetaClassWithName(baseSym) : nullptr;
    OSSafeReleaseNULL(baseSym);
    if (!baseMeta || baseMeta->getClassSize() != 136u || dada_turnip_accelerator_instance_size() != 136u) {
        printf("[dada-turnip] IOAcceleratorES ABI mismatch meta=%p size=%u\n",
               static_cast<const void *>(baseMeta), baseMeta ? baseMeta->getClassSize() : 0u);
        return kIOReturnUnsupported;
    }

    static bool accelClassRegistered = false;
    if (!accelClassRegistered) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) return kIOReturnNoResources;
        __GLOBAL__sub_I_DadaTurnipAccelerator();
        const OSReturn loaded = OSMetaClass::postModLoad(handle);
        if (loaded != kOSReturnSuccess) {
            printf("[dada-turnip] OSMetaClass::postModLoad failed rc=0x%x\n", static_cast<unsigned>(loaded));
            return kIOReturnError;
        }
        accelClassRegistered = true;
    }

    IOService *platform = IOService::getPlatform();
    IOService *accel = dada_turnip_accelerator_allocate();
    if (!platform || !accel || !accel->init() || !accel->attach(platform)) {
        OSSafeReleaseNULL(accel);
        return kIOReturnNoMemory;
    }

    accel->setName("AGXAccelerator");
    accel->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accel->setProperty("MetalPluginClassName", "TurnipMetalDevice");
    accel->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    accel->setProperty("gpu-core-count", 6ULL, 32);
    accel->setProperty(
        "NativeSandboxGrantProcess",
        "backboardd,SpringBoard,iconservicesagent,WidgetRenderer_Default,PosterBoard,AegirPoster,"
        "KaleidoscopePoster,PhotosPosterProvider,AmbientPhotoFramePosterProvider,MercuryPosterExtension,"
        "MonogramPosterExtension,HelloPosterExtension,PridePosterExtension,RhizomePoster,"
        "ExtragalacticPoster,EmojiPosterExtension,AvatarPosterExtension,WeatherPoster,LegacyPoster");
    accel->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
    const NativeAdrenoPciBytes vendor = NativeAdrenoPciLe32(NativeAdrenoPciVendorQualcomm);
    const NativeAdrenoPciBytes chip = NativeAdrenoPciLe32(config.info.chip_id);
    setBytes(accel, NativeAdrenoPciVendorKey, vendor.b, sizeof(vendor.b));
    setBytes(accel, NativeAdrenoPciDeviceKey, chip.b, sizeof(chip.b));
    setBytes(accel, "device_type", "sgx", sizeof("sgx"));

    const IOReturn status = GpuStart(device, accel, config);
    if (status != kIOReturnSuccess) {
        printf("[dada-turnip] GpuStart failed rc=0x%x\n", static_cast<unsigned>(status));
        accel->detach(platform);
        accel->release();
        return status;
    }

    if (void (*cb)(void *) = __atomic_load_n(&gPendingDisplayWakeCb, __ATOMIC_ACQUIRE)) {
        device->registerDisplayWake(cb, __atomic_load_n(&gPendingDisplayWakeCtx, __ATOMIC_ACQUIRE));
    }
    __atomic_store_n(&gAccelerator, accel, __ATOMIC_RELEASE);
    accel->registerService();
    printf("[dada-turnip] published AGXAccelerator (MetalPluginName=NativeAdrenoMetal, class=TurnipMetalDevice, chip=0x%08x)\n",
           config.info.chip_id);
    return kIOReturnSuccess;
}

extern "C" void adreno830_board_status(const Adreno830Status *status) {
    if (IOService *const svc = __atomic_load_n(&gAccelerator, __ATOMIC_ACQUIRE)) {
        setBytes(svc, "Adreno830Status", status, sizeof(*status));
    }
}

extern "C" void boot_progress_gpu_event(const char *line) {
    if (line && line[0]) {
        printf("[dada-turnip-ev] %s\n", line);
    }
}

extern "C" void native_adreno_wait_display_idle(uint32_t timeout_us) {
    if (GpuDevice *dev = GpuStarted()) {
        dev->waitDisplayIdle(timeout_us);
    }
}

static uint64_t gProfGpuN = 0, gProfGpuSumUs = 0, gProfGpuMinUs = ~0ULL, gProfGpuMaxUs = 0, gProfGpuOver8 = 0;

static void noteDcvsFrameRun(const GpuRun &run) {
    static uint64_t lastReportedDone = 0;
    if (!run.done || run.done == lastReportedDone) return;
    lastReportedDone = run.done;
    constexpr uint64_t kPeriodNs = 8333333ULL; // 120 Hz
    const uint64_t sinceNs = GpuAbsToNs(run.since);
    const uint64_t doneNs = GpuAbsToNs(run.done);
    const uint64_t dueNs = sinceNs + kPeriodNs;
    adreno830_dcvs_frame(sinceNs, doneNs, dueNs, kPeriodNs);
    if (doneNs > sinceNs) {
        const uint64_t durUs = (doneNs - sinceNs) / 1000ULL;
        __atomic_fetch_add(&gProfGpuN, 1ULL, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gProfGpuSumUs, durUs, __ATOMIC_RELAXED);
        if (durUs > 8333ULL) __atomic_fetch_add(&gProfGpuOver8, 1ULL, __ATOMIC_RELAXED);
        uint64_t curMin = __atomic_load_n(&gProfGpuMinUs, __ATOMIC_RELAXED);
        while (durUs < curMin && !__atomic_compare_exchange_n(&gProfGpuMinUs, &curMin, durUs, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        uint64_t curMax = __atomic_load_n(&gProfGpuMaxUs, __ATOMIC_RELAXED);
        while (durUs > curMax && !__atomic_compare_exchange_n(&gProfGpuMaxUs, &curMax, durUs, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
}

extern "C" void dada_turnip_take_frame_prof(uint64_t *n, uint64_t *minUs, uint64_t *avgUs, uint64_t *maxUs, uint64_t *over8) {
    const uint64_t cnt = __atomic_exchange_n(&gProfGpuN, 0ULL, __ATOMIC_ACQ_REL);
    const uint64_t sum = __atomic_exchange_n(&gProfGpuSumUs, 0ULL, __ATOMIC_ACQ_REL);
    const uint64_t mn = __atomic_exchange_n(&gProfGpuMinUs, ~0ULL, __ATOMIC_ACQ_REL);
    const uint64_t mx = __atomic_exchange_n(&gProfGpuMaxUs, 0ULL, __ATOMIC_ACQ_REL);
    const uint64_t o8 = __atomic_exchange_n(&gProfGpuOver8, 0ULL, __ATOMIC_ACQ_REL);
    if (n) *n = cnt;
    if (minUs) *minUs = cnt ? mn : 0ULL;
    if (avgUs) *avgUs = cnt ? (sum / cnt) : 0ULL;
    if (maxUs) *maxUs = mx;
    if (over8) *over8 = o8;
}

extern "C" bool dada_turnip_query_surface_fence(uint64_t first_pa, uint32_t *issued, uint32_t *retired) {
    GpuDevice *dev = GpuStarted();
    if (!dev || !first_pa) return false;
    GpuRun run{};
    if (!dev->querySurfaceFenceByPhys(first_pa, issued, retired, &run)) return false;
    if (run.done) noteDcvsFrameRun(run);
    return true;
}

extern "C" void dada_turnip_wait_surface_phys(uint64_t first_pa, uint32_t timeout_us) {
    GpuDevice *dev = GpuStarted();
    if (!dev || !first_pa) return;
    GpuRun run{};
    const uint64_t deadline = GpuDeadlineAfterNs(uint64_t(timeout_us) * 1000ULL);
    if (dev->waitSurfaceByPhys(first_pa, deadline, &run) == kIOReturnSuccess && run.done) {
        noteDcvsFrameRun(run);
    }
}

extern "C" void native_adreno_register_display_wake(void (*cb)(void *), void *ctx) {
    __atomic_store_n(&gPendingDisplayWakeCb, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&gPendingDisplayWakeCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gPendingDisplayWakeCb, cb, __ATOMIC_RELEASE);
    if (GpuDevice *dev = GpuStarted()) {
        dev->registerDisplayWake(cb, ctx);
    }
}
