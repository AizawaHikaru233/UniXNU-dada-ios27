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
