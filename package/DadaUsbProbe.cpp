// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) board entry for DadaUsbDwc3 (USB 2.0 High-Speed Device Mode).
// Gated on boot-arg usb=1. Loads AppleUSBXDCI kext first, registers DadaDwc3Nub/DadaDwc3Xdci
// metaclasses via preModLoad/postModLoad, and publishes the USB device controller.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" bool dada_dwc3_bring_up(void);
extern "C" void dada_dwc3_publish(void);
extern "C" size_t dada_usb_snap_line(char *out, size_t cap);
extern "C" void dada_dwc3_static_init(void) __asm__("__GLOBAL__sub_I_DadaUsbDwc3.cpp");
extern "C" volatile uint32_t native_usb_stats[32];

static void dadaUsbWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "dada-usb");
    IOSleep(3000);
    if (dada_dwc3_bring_up()) {
        // AppleUSBXDCI has no matching personality of its own, so load it explicitly to run
        // IOUSBDeviceFamily and AppleUSBXDCI constructors & metaclasses before subclass registration.
        const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
        native_usb_stats[21] = static_cast<uint32_t>(loaded);
        if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
            native_usb_stats[0] = static_cast<uint32_t>(-9);
        } else {
            void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
            if (!handle) {
                native_usb_stats[0] = static_cast<uint32_t>(-10);
            } else {
                dada_dwc3_static_init();
                if (OSMetaClass::postModLoad(handle)) {
                    native_usb_stats[0] = static_cast<uint32_t>(-11);
                } else {
                    dada_dwc3_publish();
                }
            }
        }
    }
    char line[320];
    if (dada_usb_snap_line(line, sizeof line) > 0) {
        printf("[dada-usb init] %s\n", line);
    }
    thread_terminate(current_thread());
}

extern "C" void dada_usb_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usb", &enabled, sizeof enabled) || !enabled) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(dadaUsbWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}
