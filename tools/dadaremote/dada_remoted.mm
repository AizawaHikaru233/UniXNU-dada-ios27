// SPDX-License-Identifier: BSD-2-Clause-Patent
// dada-remoted: K90M v1 usbmux remote-control daemon for Xiaomi 15 (dada) iOS 27.
// Listens on 127.0.0.1:29090 and serves:
//   - opInfo (0x0001): board=dada metadata
//   - opExec (0x0002): in-process HID touch/buttons, orientprobe, /bin/sh or built-in commands
//   - opScreenshot (0x0003): CARenderServerRenderDisplay / IOMobileFramebuffer BGRA + zlib
//   - opPush (0x0004) / opPull (0x0005): root file transfer with CRC32
//   - opReturnLoader (0x0007): clean reboot

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <notify.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

extern "C" int reboot(int howto);
#ifndef RB_AUTOBOOT
#define RB_AUTOBOOT 0
#endif

#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

extern char **environ;

extern "C" {
kern_return_t bootstrap_look_up2(mach_port_t bp, const char *service_name,
                                 mach_port_t *sp, int pids, unsigned long long flags);
}

static constexpr uint16_t kPort = 29090;
static constexpr uint16_t kVer = 1;
static constexpr uint16_t kOpInfo = 0x0001;
static constexpr uint16_t kOpExec = 0x0002;
static constexpr uint16_t kOpScreenshot = 0x0003;
static constexpr uint16_t kOpPush = 0x0004;
static constexpr uint16_t kOpPull = 0x0005;
static constexpr uint16_t kOpReturnLoader = 0x0007;

static constexpr uint32_t kFlagShotZlib = 1u << 0;
static constexpr uint32_t kFlagPushAppend = 1u << 0;

static constexpr uint32_t kMaxReq = 32u * 1024u * 1024u;
static constexpr uint32_t kMaxRsp = 64u * 1024u * 1024u;

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int) { g_stop = 1; }

static uint64_t now_ms() {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static bool read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static bool send_rsp(int fd, uint16_t op, int32_t status, const void *data, size_t len) {
    uint8_t hdr[16];
    hdr[0] = 'K'; hdr[1] = '9'; hdr[2] = '0'; hdr[3] = 'M';
    wr16(hdr + 4, kVer);
    wr16(hdr + 6, op);
    wr32(hdr + 8, (uint32_t)status);
    wr32(hdr + 12, (uint32_t)len);
    if (!write_all(fd, hdr, sizeof(hdr))) return false;
    if (len > 0 && data != NULL && !write_all(fd, data, len)) return false;
    return true;
}

static bool send_err(int fd, uint16_t op, int32_t err, const std::string &msg) {
    return send_rsp(fd, op, err, msg.data(), msg.size());
}

// ============================================================================
// Orientation probe (SpringBoardServices MIG)
// ============================================================================
static std::string probe_orientation(int &exit_code) {
    static int (*fn_query)(mach_port_t, int *) = NULL;
    static bool tried_dl = false;
    if (!tried_dl) {
        tried_dl = true;
        void *h = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_NOW);
        if (h) fn_query = (int (*)(mach_port_t, int *))dlsym(h, "SBGetInterfaceOrientation");
    }
    if (!fn_query) { exit_code = 1; return "orientprobe: symbol missing\n"; }
    mach_port_t server = MACH_PORT_NULL;
    const char *names[3] = {
        "com.apple.springboard.services",
        "com.apple.springboardservices.services",
        "com.apple.SpringBoard.services",
    };
    for (int i = 0; i < 3 && server == MACH_PORT_NULL; ++i) {
        (void)bootstrap_look_up2(bootstrap_port, names[i], &server, 0, 0);
    }
    if (server == MACH_PORT_NULL) { exit_code = 0; return "0 1\n"; }
    int ori = 1;
    int ret = fn_query(server, &ori);
    mach_port_deallocate(mach_task_self(), server);
    exit_code = 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%d %d\n", ret, ori);
    return std::string(buf);
}

// ============================================================================
// Screen capture via CARenderServerRenderDisplay (fallback IOMobileFramebuffer)
// ============================================================================
typedef void (*CARenderServerRenderDisplay_fn)(kern_return_t, CFStringRef, IOSurfaceRef, int32_t, int32_t);
typedef mach_port_t (*CARenderServerGetServerPort_fn)(uint32_t);
typedef int (*IOMFBGetMainDisplay_fn)(void **);
typedef int (*IOMFBCopyLayerDisplayedSurface_fn)(void *, int, IOSurfaceRef *);

static CARenderServerRenderDisplay_fn g_ca_render = NULL;
static CARenderServerGetServerPort_fn g_ca_port = NULL;
static IOMFBGetMainDisplay_fn g_mfb_main = NULL;
static IOMFBCopyLayerDisplayedSurface_fn g_mfb_copy = NULL;
static void *g_mfb_conn = NULL;
static IOSurfaceRef g_cap_surface = NULL;
static uint32_t g_cap_w = 1200;
static uint32_t g_cap_h = 2670;

static void init_screen_capture() {
    static bool inited = false;
    if (inited) return;
    inited = true;

    void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
    if (qc) {
        g_ca_render = (CARenderServerRenderDisplay_fn)dlsym(qc, "CARenderServerRenderDisplay");
        g_ca_port = (CARenderServerGetServerPort_fn)dlsym(qc, "CARenderServerGetServerPort");
    }
    void *mfb = dlopen("/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer", RTLD_NOW);
    if (mfb) {
        g_mfb_main = (IOMFBGetMainDisplay_fn)dlsym(mfb, "IOMobileFramebufferGetMainDisplay");
        g_mfb_copy = (IOMFBCopyLayerDisplayedSurface_fn)dlsym(mfb, "IOMobileFramebufferCopyLayerDisplayedSurface");
        if (g_mfb_main) {
            (void)g_mfb_main(&g_mfb_conn);
        }
    }

    // Omit explicit BytesPerRow/AllocSize so IOSurface aligns to platform tile/64B stride.
    NSDictionary *props = @{
        (NSString *)kIOSurfaceWidth: @(g_cap_w),
        (NSString *)kIOSurfaceHeight: @(g_cap_h),
        (NSString *)kIOSurfaceBytesPerElement: @(4),
        (NSString *)kIOSurfacePixelFormat: @(0x42475241u), // 'BGRA'
    };
    g_cap_surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static bool surface_has_nonzero(IOSurfaceRef surf) {
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    uint32_t h = (uint32_t)IOSurfaceGetHeight(surf);
    uint32_t bpr = (uint32_t)IOSurfaceGetBytesPerRow(surf);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    bool nz = false;
    if (base && h > 0 && bpr >= 4) {
        size_t total = (size_t)h * bpr;
        for (size_t i = 0; i < total; i += 4093) {
            if (base[i] != 0) { nz = true; break; }
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    return nz;
}

static bool capture_screen(bool want_zlib, std::vector<uint8_t> &out_rsp, std::string &err_out) {
    // 0. Kernel live scanout snapshot sysctl (hw.unixnu_fb_snapshot -> [w,h,stride] + BGRA)
    {
        size_t need = 0;
        if (sysctlbyname("hw.unixnu_fb_snapshot", NULL, &need, NULL, 0) == 0 && need > 12 && need <= 16u * 1024u * 1024u) {
            std::vector<uint8_t> kbuf(need);
            if (sysctlbyname("hw.unixnu_fb_snapshot", kbuf.data(), &need, NULL, 0) == 0 && need > 12) {
                uint32_t out_w = rd32(kbuf.data() + 0);
                uint32_t out_h = rd32(kbuf.data() + 4);
                uint32_t out_stride = rd32(kbuf.data() + 8);
                uint32_t raw_len = out_stride * out_h;
                if (out_w > 0 && out_h > 0 && 12u + raw_len <= need) {
                    const uint8_t *raw_ptr = kbuf.data() + 12;
                    uint32_t comp_mode = 0;
                    const uint8_t *payload_ptr = raw_ptr;
                    size_t payload_len = raw_len;
                    std::vector<uint8_t> comp_buf;
                    if (want_zlib) {
                        uLongf dest_len = compressBound((uLong)raw_len);
                        comp_buf.resize(dest_len);
                        if (compress2(comp_buf.data(), &dest_len, raw_ptr, (uLong)raw_len, Z_BEST_SPEED) == Z_OK) {
                            comp_buf.resize(dest_len);
                            comp_mode = 1;
                            payload_ptr = comp_buf.data();
                            payload_len = comp_buf.size();
                        }
                    }
                    out_rsp.resize(24 + payload_len);
                    wr32(out_rsp.data() + 0, out_w);
                    wr32(out_rsp.data() + 4, out_h);
                    wr32(out_rsp.data() + 8, out_stride);
                    wr32(out_rsp.data() + 12, 0u); // BGRA
                    wr32(out_rsp.data() + 16, comp_mode);
                    wr32(out_rsp.data() + 20, raw_len);
                    memcpy(out_rsp.data() + 24, payload_ptr, payload_len);
                    return true;
                }
            }
        }
    }

    init_screen_capture();
    IOSurfaceRef surf = NULL;
    bool release_surf = false;

    // 1. Direct IOMobileFramebuffer displayed IOSurface (no Mach bootstrap needed)
    if (g_mfb_copy && g_mfb_conn) {
        IOSurfaceRef mfb_surf = NULL;
        if (g_mfb_copy(g_mfb_conn, 0, &mfb_surf) == 0 && mfb_surf != NULL) {
            if (surface_has_nonzero(mfb_surf)) {
                surf = mfb_surf;
                release_surf = true;
            } else {
                CFRelease(mfb_surf);
            }
        }
    }
    // 2. CARenderServerRenderDisplay with port 0 (default) then CARenderServerGetServerPort(0)
    if (!surf && g_ca_render && g_cap_surface) {
        g_ca_render(0, CFSTR("LCD"), g_cap_surface, 0, 0);
        if (!surface_has_nonzero(g_cap_surface) && g_ca_port) {
            mach_port_t sp = g_ca_port(0);
            if (sp != 0) g_ca_render(sp, CFSTR("LCD"), g_cap_surface, 0, 0);
        }
        surf = g_cap_surface;
    }
    if (!surf) {
        char ebuf[128];
        snprintf(ebuf, sizeof(ebuf), "no capture backend (ca=%d surf=%d mfb=%d conn=%d)",
                 g_ca_render != NULL, g_cap_surface != NULL, g_mfb_copy != NULL, g_mfb_conn != NULL);
        err_out = ebuf;
        return false;
    }

    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    uint32_t w = (uint32_t)IOSurfaceGetWidth(surf);
    uint32_t h = (uint32_t)IOSurfaceGetHeight(surf);
    uint32_t bpr = (uint32_t)IOSurfaceGetBytesPerRow(surf);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    if (!base || w == 0 || h == 0 || bpr < w * 4u) {
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        if (release_surf) CFRelease(surf);
        err_out = "invalid IOSurface geometry";
        return false;
    }

    // Downsample 2x if full-res > 900px wide so USB frame rate stays snappy
    uint32_t out_w = (w > 900) ? (w / 2u) : w;
    uint32_t out_h = (w > 900) ? (h / 2u) : h;
    uint32_t out_stride = out_w * 4u;
    uint32_t raw_len = out_stride * out_h;
    std::vector<uint8_t> raw(raw_len);
    if (out_w == w && out_h == h) {
        for (uint32_t y = 0; y < h; ++y) {
            memcpy(raw.data() + (size_t)y * out_stride, base + (size_t)y * bpr, out_stride);
        }
    } else {
        for (uint32_t y = 0; y < out_h; ++y) {
            const uint32_t *src = (const uint32_t *)(base + (size_t)(y * 2u) * bpr);
            uint32_t *dst = (uint32_t *)(raw.data() + (size_t)y * out_stride);
            for (uint32_t x = 0; x < out_w; ++x) {
                dst[x] = src[x * 2u];
            }
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    if (release_surf) CFRelease(surf);

    uint32_t comp_mode = 0;
    const uint8_t *payload_ptr = raw.data();
    size_t payload_len = raw.size();
    std::vector<uint8_t> comp_buf;
    if (want_zlib) {
        uLongf dest_len = compressBound((uLong)raw.size());
        comp_buf.resize(dest_len);
        if (compress2(comp_buf.data(), &dest_len, raw.data(), (uLong)raw.size(), Z_BEST_SPEED) == Z_OK) {
            comp_buf.resize(dest_len);
            comp_mode = 1;
            payload_ptr = comp_buf.data();
            payload_len = comp_buf.size();
        }
    }

    out_rsp.resize(24 + payload_len);
    wr32(out_rsp.data() + 0, out_w);
    wr32(out_rsp.data() + 4, out_h);
    wr32(out_rsp.data() + 8, out_stride);
    wr32(out_rsp.data() + 12, 0u); // BGRA
    wr32(out_rsp.data() + 16, comp_mode);
    wr32(out_rsp.data() + 20, raw_len);
    memcpy(out_rsp.data() + 24, payload_ptr, payload_len);
    return true;
}

// ============================================================================
// HID touch / button injection (IOKit IOHIDEventSystemClient)
// ============================================================================
typedef void *IOHIDEventRef;
typedef void *IOHIDEventSystemClientRef;
typedef IOHIDEventSystemClientRef (*IOHIDClientCreate_fn)(CFAllocatorRef);
typedef void (*IOHIDClientDispatch_fn)(IOHIDEventSystemClientRef, IOHIDEventRef);
typedef IOHIDEventRef (*IOHIDCreateDigitizer_fn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t,
                                                 uint32_t, uint32_t, double, double, double, double, double,
                                                 bool, bool, uint32_t);
typedef IOHIDEventRef (*IOHIDCreateDigitizerFinger_fn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t,
                                                       double, double, double, double, double, bool, bool, uint32_t);
typedef void (*IOHIDAppendEvent_fn)(IOHIDEventRef, IOHIDEventRef, uint32_t);
typedef void (*IOHIDSetIntegerValue_fn)(IOHIDEventRef, uint32_t, int32_t);
typedef void (*IOHIDSetSenderID_fn)(IOHIDEventRef, uint64_t);
typedef IOHIDEventRef (*IOHIDCreateKeyboard_fn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, bool, uint32_t);

static IOHIDEventSystemClientRef g_hid_client = NULL;
static IOHIDClientDispatch_fn g_hid_dispatch = NULL;
static IOHIDCreateDigitizer_fn g_hid_dig = NULL;
static IOHIDCreateDigitizerFinger_fn g_hid_finger = NULL;
static IOHIDAppendEvent_fn g_hid_append = NULL;
static IOHIDSetIntegerValue_fn g_hid_set_int = NULL;
static IOHIDSetSenderID_fn g_hid_set_sender = NULL;
static IOHIDCreateKeyboard_fn g_hid_kbd = NULL;

static bool init_hid() {
    static bool tried = false;
    if (tried) return g_hid_client && g_hid_dispatch;
    tried = true;
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    if (!h) return false;
    auto create_fn = (IOHIDClientCreate_fn)dlsym(h, "IOHIDEventSystemClientCreate");
    g_hid_dispatch = (IOHIDClientDispatch_fn)dlsym(h, "IOHIDEventSystemClientDispatchEvent");
    g_hid_dig = (IOHIDCreateDigitizer_fn)dlsym(h, "IOHIDEventCreateDigitizerEvent");
    g_hid_finger = (IOHIDCreateDigitizerFinger_fn)dlsym(h, "IOHIDEventCreateDigitizerFingerEvent");
    g_hid_append = (IOHIDAppendEvent_fn)dlsym(h, "IOHIDEventAppendEvent");
    g_hid_set_int = (IOHIDSetIntegerValue_fn)dlsym(h, "IOHIDEventSetIntegerValue");
    g_hid_set_sender = (IOHIDSetSenderID_fn)dlsym(h, "IOHIDEventSetSenderID");
    g_hid_kbd = (IOHIDCreateKeyboard_fn)dlsym(h, "IOHIDEventCreateKeyboardEvent");
    if (create_fn) g_hid_client = create_fn(kCFAllocatorDefault);
    return g_hid_client && g_hid_dispatch;
}

static void send_touch(double x, double y, bool down, uint32_t mask) {
    if (!init_hid() || !g_hid_dig || !g_hid_finger || !g_hid_append) return;
    uint64_t ts = mach_absolute_time();
    IOHIDEventRef parent = g_hid_dig(kCFAllocatorDefault, ts, 3 /*hand*/, 0, 0, mask, 0,
                                     x, y, 0.0, 0.0, 0.0, down, down, 0);
    if (!parent) return;
    if (g_hid_set_int) g_hid_set_int(parent, 0xb0019 /*kIOHIDEventFieldDigitizerIsDisplayIntegrated*/, 1);
    IOHIDEventRef child = g_hid_finger(kCFAllocatorDefault, ts, 1, 2, mask,
                                       x, y, 0.0, 0.0, 0.0, down, down, 0);
    if (child) {
        if (g_hid_set_int) {
            g_hid_set_int(child, 0xb0019, 1);
        }
        g_hid_append(parent, child, 0);
        CFRelease(child);
    }
    if (g_hid_set_sender) g_hid_set_sender(parent, 0x8000000817319375ULL);
    g_hid_dispatch(g_hid_client, parent);
    CFRelease(parent);
}

static void send_key(uint32_t page, uint32_t usage, int ms) {
    if (!init_hid() || !g_hid_kbd) return;
    IOHIDEventRef down = g_hid_kbd(kCFAllocatorDefault, mach_absolute_time(), page, usage, true, 0);
    if (down) {
        if (g_hid_set_sender) g_hid_set_sender(down, 0x8000000817319375ULL);
        g_hid_dispatch(g_hid_client, down);
        CFRelease(down);
    }
    usleep((useconds_t)std::max(ms, 20) * 1000u);
    IOHIDEventRef up = g_hid_kbd(kCFAllocatorDefault, mach_absolute_time(), page, usage, false, 0);
    if (up) {
        if (g_hid_set_sender) g_hid_set_sender(up, 0x8000000817319375ULL);
        g_hid_dispatch(g_hid_client, up);
        CFRelease(up);
    }
}

static std::string handle_anntouch(const std::vector<std::string> &args, int &exit_code) {
    exit_code = 0;
    if (args.size() < 2) { exit_code = 2; return "usage: anntouch <tap|swipe|drag|hold|button|notify>\n"; }
    const std::string &cmd = args[1];
    if (cmd == "tap" && args.size() >= 4) {
        double x = atof(args[2].c_str()), y = atof(args[3].c_str());
        send_touch(x, y, true, 1 | 2 | 4);
        usleep(45000);
        send_touch(x, y, false, 1 | 2);
        return "ok\n";
    }
    if (cmd == "hold" && args.size() >= 5) {
        double x = atof(args[2].c_str()), y = atof(args[3].c_str());
        int ms = std::clamp(atoi(args[4].c_str()), 50, 5000);
        send_touch(x, y, true, 1 | 2 | 4);
        usleep((useconds_t)ms * 1000u);
        send_touch(x, y, false, 1 | 2);
        return "ok\n";
    }
    if ((cmd == "swipe" || cmd == "drag") && args.size() >= 7) {
        double x0 = atof(args[2].c_str()), y0 = atof(args[3].c_str());
        double x1 = atof(args[4].c_str()), y1 = atof(args[5].c_str());
        int ms = std::clamp(atoi(args[6].c_str()), 50, 4000);
        int hold_ms = (cmd == "drag" && args.size() >= 8) ? std::clamp(atoi(args[7].c_str()), 0, 3000) : 0;
        int steps = std::clamp(ms / 16, 4, 60);
        send_touch(x0, y0, true, 1 | 2 | 4);
        for (int i = 1; i <= steps; ++i) {
            usleep((useconds_t)((ms * 1000) / steps));
            double t = (double)i / (double)steps;
            send_touch(x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, true, 4);
        }
        if (hold_ms > 0) usleep((useconds_t)hold_ms * 1000u);
        send_touch(x1, y1, false, 1 | 2);
        return "ok\n";
    }
    if (cmd == "button" && args.size() >= 3) {
        const std::string &b = args[2];
        if (b == "home") send_key(0x0c, 0x40, 60);
        else if (b == "lock" || b == "power") send_key(0x0c, 0x30, 60);
        else if (b == "volup") send_key(0x0c, 0xe9, 60);
        else if (b == "voldown") send_key(0x0c, 0xea, 60);
        else { exit_code = 2; return "unknown button: " + b + "\n"; }
        return "ok\n";
    }
    if (cmd == "notify" && args.size() >= 3) {
        notify_post(args[2].c_str());
        return "ok\n";
    }
    exit_code = 2;
    return "unsupported anntouch args\n";
}

// ============================================================================
// Command execution (/bin/sh if present, else built-in root utilities)
// ============================================================================
static std::string exec_spawn(const std::vector<std::string> &argv, int &exit_code) {
    int pfd[2];
    if (pipe(pfd) != 0) { exit_code = 1; return "pipe failed\n"; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);

    std::vector<char *> cargv;
    for (const auto &s : argv) cargv.push_back(const_cast<char *>(s.c_str()));
    cargv.push_back(NULL);

    pid_t pid = 0;
    int rc = posix_spawn(&pid, cargv[0], &fa, NULL, cargv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    if (rc != 0) {
        close(pfd[0]);
        exit_code = 127;
        return std::string("spawn failed: ") + strerror(rc) + "\n";
    }
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(pfd[0], buf, sizeof(buf))) > 0) {
        if (out.size() < 2u * 1024u * 1024u) out.append(buf, (size_t)n);
    }
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : (128 + WTERMSIG(st));
    return out;
}

static std::string run_builtin(const std::vector<std::string> &toks, int &exit_code) {
    exit_code = 0;
    if (toks.empty()) return "";
    const std::string &cmd = toks[0];
    if (cmd == "help") {
        return "Built-ins: ls [dir], cat <file>, stat <path>, mkdir <dir>, rm <path>, id, uname, reboot, exec <abs_bin> [args...]\n";
    }
    if (cmd == "id") {
        char buf[128];
        snprintf(buf, sizeof(buf), "uid=%u gid=%u\n", (unsigned)getuid(), (unsigned)getgid());
        return buf;
    }
    if (cmd == "uname") {
        char buf[256];
        size_t len = sizeof(buf);
        if (sysctlbyname("kern.version", buf, &len, NULL, 0) == 0) return std::string(buf) + "\n";
        return "Darwin arm64e\n";
    }
    if (cmd == "ls") {
        std::string dir = toks.size() >= 2 ? toks[1] : "/";
        DIR *d = opendir(dir.c_str());
        if (!d) { exit_code = 1; return std::string("ls: ") + strerror(errno) + "\n"; }
        std::vector<std::string> names;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            names.push_back(e->d_name);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        std::string out;
        for (const auto &n : names) out += n + "\n";
        return out;
    }
    if (cmd == "cat" && toks.size() >= 2) {
        int fd = open(toks[1].c_str(), O_RDONLY);
        if (fd < 0) { exit_code = 1; return std::string("cat: ") + strerror(errno) + "\n"; }
        std::string out;
        char buf[4096];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0 && out.size() < 262144) out.append(buf, (size_t)n);
        close(fd);
        return out;
    }
    if (cmd == "stat" && toks.size() >= 2) {
        struct stat st;
        if (lstat(toks[1].c_str(), &st) != 0) { exit_code = 1; return std::string("stat: ") + strerror(errno) + "\n"; }
        char buf[256];
        snprintf(buf, sizeof(buf), "mode=0%o uid=%u gid=%u size=%lld\n",
                 (unsigned)(st.st_mode & 07777), (unsigned)st.st_uid, (unsigned)st.st_gid, (long long)st.st_size);
        return buf;
    }
    if (cmd == "mkdir" && toks.size() >= 2) {
        std::string p = toks.back();
        if (mkdir(p.c_str(), 0755) != 0 && errno != EEXIST) {
            exit_code = 1; return std::string("mkdir: ") + strerror(errno) + "\n";
        }
        return "";
    }
    if (cmd == "rm" && toks.size() >= 2) {
        std::string p = toks.back();
        if (unlink(p.c_str()) != 0) { exit_code = 1; return std::string("rm: ") + strerror(errno) + "\n"; }
        return "";
    }
    if (cmd == "reboot") {
        reboot(RB_AUTOBOOT);
        return "rebooting...\n";
    }
    if (cmd == "exec" && toks.size() >= 2) {
        std::vector<std::string> sub(toks.begin() + 1, toks.end());
        return exec_spawn(sub, exit_code);
    }
    if (!cmd.empty() && cmd[0] == '/' && access(cmd.c_str(), X_OK) == 0) {
        return exec_spawn(toks, exit_code);
    }
    exit_code = 127;
    return "unknown command (no /bin/sh on stock iOS; type 'help' for built-ins)\n";
}

static std::string handle_exec(const std::string &line, int &exit_code) {
    std::istringstream iss(line);
    std::vector<std::string> toks;
    std::string t;
    while (iss >> t) toks.push_back(t);
    if (toks.empty()) { exit_code = 0; return ""; }

    if (toks[0].size() >= 11 && toks[0].compare(toks[0].size() - 11, 11, "orientprobe") == 0) {
        return probe_orientation(exit_code);
    }
    if (toks[0].find("anntouch") != std::string::npos) {
        return handle_anntouch(toks, exit_code);
    }
    if (access("/bin/sh", X_OK) == 0) {
        return exec_spawn({"/bin/sh", "-c", line}, exit_code);
    }
    return run_builtin(toks, exit_code);
}

static void mkdirs_for_file(const std::string &path) {
    for (size_t i = 1; i < path.size(); ++i) {
        if (path[i] == '/') {
            std::string sub = path.substr(0, i);
            (void)mkdir(sub.c_str(), 0755);
        }
    }
}

static void handle_client(int cfd) {
    int one = 1;
    (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    (void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = {60, 0};
    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    while (!g_stop) {
        uint8_t hdr[16];
        if (!read_all(cfd, hdr, sizeof(hdr))) break;
        if (hdr[0] != 'K' || hdr[1] != '9' || hdr[2] != '0' || hdr[3] != 'M') break;
        uint16_t ver = rd16(hdr + 4);
        uint16_t op = rd16(hdr + 6);
        uint32_t flags = rd32(hdr + 8);
        uint32_t len = rd32(hdr + 12);
        if (ver != kVer || len > kMaxReq) {
            send_err(cfd, op, EINVAL, "bad header");
            break;
        }
        std::vector<uint8_t> req(len);
        if (len > 0 && !read_all(cfd, req.data(), len)) break;

        @autoreleasepool {
            if (op == kOpInfo) {
                const char *info = "board=dada\nprotocol=1\nproduct=iPhone18,3\nversion=27.0.1\n";
                if (!send_rsp(cfd, op, 0, info, strlen(info))) break;
            } else if (op == kOpScreenshot) {
                std::vector<uint8_t> shot;
                std::string err;
                if (capture_screen((flags & kFlagShotZlib) != 0, shot, err)) {
                    if (!send_rsp(cfd, op, 0, shot.data(), shot.size())) break;
                } else {
                    if (!send_err(cfd, op, EIO, err)) break;
                }
            } else if (op == kOpExec) {
                if (len < 4) { send_err(cfd, op, EINVAL, "short exec"); continue; }
                std::string cmd((const char *)req.data() + 4, len - 4);
                uint64_t t0 = now_ms();
                int rc = 0;
                std::string out = handle_exec(cmd, rc);
                uint32_t elapsed = (uint32_t)(now_ms() - t0);
                std::vector<uint8_t> rsp(8 + out.size());
                wr32(rsp.data() + 0, (uint32_t)rc);
                wr32(rsp.data() + 4, elapsed);
                if (!out.empty()) memcpy(rsp.data() + 8, out.data(), out.size());
                if (!send_rsp(cfd, op, 0, rsp.data(), rsp.size())) break;
            } else if (op == kOpPush) {
                if (len < 20) { send_err(cfd, op, EINVAL, "short push"); continue; }
                uint32_t mode = rd32(req.data() + 0);
                uint32_t uid = rd32(req.data() + 4);
                uint32_t gid = rd32(req.data() + 8);
                uint32_t want_crc = rd32(req.data() + 12);
                uint16_t plen = rd16(req.data() + 16);
                if (20u + plen > len) { send_err(cfd, op, EINVAL, "bad push path len"); continue; }
                std::string path((const char *)req.data() + 20, plen);
                const uint8_t *data = req.data() + 20 + plen;
                size_t dlen = len - 20u - plen;
                uint32_t got_crc = (uint32_t)crc32(0L, data, (uInt)dlen);
                if (got_crc != want_crc) { send_err(cfd, op, EIO, "crc32 mismatch"); continue; }
                mkdirs_for_file(path);
                int oflags = O_WRONLY | O_CREAT | ((flags & kFlagPushAppend) ? O_APPEND : O_TRUNC);
                int fd = open(path.c_str(), oflags, (mode_t)(mode ? (mode & 07777) : 0644));
                if (fd < 0) { send_err(cfd, op, errno, strerror(errno)); continue; }
                bool ok = true;
                size_t off = 0;
                while (off < dlen) {
                    ssize_t w = write(fd, data + off, dlen - off);
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) { ok = false; break; }
                    off += (size_t)w;
                }
                close(fd);
                if (!ok) { send_err(cfd, op, EIO, "write failed"); continue; }
                if (mode) (void)chmod(path.c_str(), (mode_t)(mode & 07777));
                (void)chown(path.c_str(), (uid_t)uid, (gid_t)gid);
                if (!send_rsp(cfd, op, 0, NULL, 0)) break;
            } else if (op == kOpPull) {
                std::string path((const char *)req.data(), len);
                while (!path.empty() && (path.back() == '\n' || path.back() == '\r' || path.back() == '\0')) path.pop_back();
                int fd = open(path.c_str(), O_RDONLY);
                if (fd < 0) { send_err(cfd, op, errno, strerror(errno)); continue; }
                struct stat st;
                if (fstat(fd, &st) != 0 || (uint64_t)st.st_size > kMaxRsp) {
                    close(fd);
                    send_err(cfd, op, EFBIG, "file too large or stat failed");
                    continue;
                }
                std::vector<uint8_t> buf((size_t)st.st_size);
                size_t off = 0;
                while (off < buf.size()) {
                    ssize_t r = read(fd, buf.data() + off, buf.size() - off);
                    if (r < 0 && errno == EINTR) continue;
                    if (r <= 0) break;
                    off += (size_t)r;
                }
                close(fd);
                if (!send_rsp(cfd, op, 0, buf.data(), off)) break;
            } else if (op == kOpReturnLoader) {
                (void)send_rsp(cfd, op, 0, NULL, 0);
                close(cfd);
                usleep(150000);
                int v = 1;
                if (sysctlbyname("hw.unixnu_reboot_bootloader", NULL, NULL, &v, sizeof(v)) != 0) {
                    reboot(RB_AUTOBOOT);
                }
                return;
            } else {
                send_err(cfd, op, ENOTSUP, "unsupported op");
            }
        }
    }
}

static void *client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    handle_client(cfd);
    close(cfd);
    return NULL;
}

int main() {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return 1;
    int reuse = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = sizeof(sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(kPort);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(lfd, 8) != 0) {
        close(lfd);
        return 1;
    }

    while (!g_stop) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, (void *)(intptr_t)cfd) == 0) {
            pthread_detach(th);
        } else {
            handle_client(cfd);
            close(cfd);
        }
    }
    close(lfd);
    return 0;
}
