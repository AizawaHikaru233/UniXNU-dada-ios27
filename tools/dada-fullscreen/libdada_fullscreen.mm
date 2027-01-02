// SPDX-License-Identifier: BSD-2-Clause-Patent
// libdada_fullscreen.dylib: Native non-stretched 1200x2670 (400x890 pt @3x) fullscreen unlock
// + Xiaomi 15 physical OLED continuous corner radius override for SpringBoard on iOS 27.0.1 (V57AP).
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static FILE *gLog = nullptr;
static CGFloat gCornerRadius = 44.67; // Xiaomi 15 physical 134.00 px @3x (HyperOS DevicesAndroidOverlay.apk)
static time_t gLastRadiusCheck = 0;

static void logLine(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logLine(const char *fmt, ...) {
    if (!gLog) {
        gLog = fopen("/private/var/mobile/Library/Caches/dada-fullscreen.log", "w");
        if (!gLog) gLog = fopen("/private/var/tmp/dada-fullscreen.log", "w");
    }
    if (!gLog) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(gLog, fmt, ap);
    fprintf(gLog, "\n");
    fflush(gLog);
    va_end(ap);
}

static void refreshCornerRadiusOverride(void) {
    time_t now = time(nullptr);
    if (now == gLastRadiusCheck) return;
    gLastRadiusCheck = now;
    FILE *f = fopen("/private/var/mobile/Library/Caches/dada-corner-radius.txt", "r");
    if (!f) return;
    double v = 0.0;
    if (fscanf(f, "%lf", &v) == 1 && v >= 10.0 && v <= 80.0) {
        gCornerRadius = (CGFloat)v;
    }
    fclose(f);
}

static long long retZero(id, SEL) { return 0; }
static BOOL retNo(id, SEL) { return NO; }
static BOOL retYes(id, SEL) { return YES; }
static CGFloat retCornerRadius(id, SEL) {
    refreshCornerRadiusOverride();
    return gCornerRadius;
}

static bool hookMethod(Class cls, const char *selName, IMP imp) {
    SEL sel = sel_registerName(selName);
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return false;
    method_setImplementation(m, imp);
    logLine("  hooked -[%s %s]", class_getName(cls), selName);
    return true;
}

static void installHooks(const char *phase) {
    static bool installed = false;
    Class sbApp = objc_getClass("SBApplication");
    if (!sbApp) {
        logLine("[%s] SBApplication not loaded yet", phase);
        return;
    }
    if (installed) return;
    installed = true;
    refreshCornerRadiusOverride();
    logLine("[%s] SBApplication found (%p), cornerRadius=%.1f, installing hooks...",
            phase, (__bridge void *)sbApp, (double)gCornerRadius);

    // 1. Disable SBApplication classic/compatibility letterboxing -> native 400x890 pt (1200x2670 @3x)
    hookMethod(sbApp, "_classicMode", (IMP)retZero);
    hookMethod(sbApp, "_defaultClassicMode", (IMP)retZero);
    hookMethod(sbApp, "_classicModeFromSupportedTypes", (IMP)retZero);
    hookMethod(sbApp, "isClassic", (IMP)retNo);
    hookMethod(sbApp, "isClassicAppFullScreen", (IMP)retYes);
    hookMethod(sbApp, "isClassicAppScaled", (IMP)retNo);
    hookMethod(sbApp, "isClassicAppZoomedIn", (IMP)retNo);
    hookMethod(sbApp, "isClassicAppZoomedInOrRequiresHiDPI", (IMP)retNo);
    hookMethod(sbApp, "isClassicAppPhoneAppRunningOnPad", (IMP)retNo);
    hookMethod(sbApp, "_classicAppScaledOnPhone", (IMP)retNo);

    Class sbAppInfo = objc_getClass("SBApplicationInfo");
    if (sbAppInfo) {
        hookMethod(sbAppInfo, "disablesClassicMode", (IMP)retYes);
    }

    // 2. Override UIScreen._displayCornerRadius to match Xiaomi 15 physical OLED corners
    Class uiScreen = objc_getClass("UIScreen");
    if (uiScreen) {
        hookMethod(uiScreen, "_displayCornerRadius", (IMP)retCornerRadius);
        hookMethod(uiScreen, "_displayCornerRadiusIgnoringZoom", (IMP)retCornerRadius);
    }

    // 3. Log live UIScreen metrics on main queue
    dispatch_async(dispatch_get_main_queue(), ^{
        UIScreen *scr = [UIScreen mainScreen];
        if (!scr) return;
        CGRect b = scr.bounds;
        CGRect nb = scr.nativeBounds;
        CGFloat scale = scr.scale;
        CGFloat cr = 0.0;
        SEL crSel = sel_registerName("_displayCornerRadius");
        if ([scr respondsToSelector:crSel]) {
            cr = ((CGFloat (*)(id, SEL))objc_msgSend)(scr, crSel);
        }
        logLine("[screen] bounds=%.1fx%.1f native=%.1fx%.1f scale=%.2f cornerRadius=%.2f",
                b.size.width, b.size.height, nb.size.width, nb.size.height, scale, cr);
    });
}

__attribute__((constructor))
static void dadaFullscreenInit(void) {
    logLine("[dada-fullscreen] loaded in pid=%d proc=%s",
            (int)getpid(), getprogname() ? getprogname() : "?");
    installHooks("ctor");
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        installHooks("after-1.5s");
    });
}
