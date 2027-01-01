// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) RPMh VRM/ARC + logging shim for DadaCamera.c (OVX9100 + OV32B40).
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "QcomRpmh.h"

extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

namespace {

constexpr uint64_t kCmdDbPhys = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize = 0x20000ULL;
constexpr uint64_t kRscDrv2Phys = 0x16520000ULL;
constexpr uint64_t kRscDrv2Size = 0x10000ULL;

constexpr uint32_t kTcsBase = 0xd00u;
constexpr uint32_t kTcsIrqEnable = 0x00u;
constexpr uint32_t kTcsIrqStatus = 0x04u;
constexpr uint32_t kTcsIrqClear = 0x08u;
constexpr uint32_t kMsgIdWrite4 = (1u << 16) | 8u;
constexpr uint32_t kMsgIdResponse = (1u << 8);
constexpr uint32_t kTcsControlEnable = (1u << 16);
constexpr uint32_t kTcsControlTrigger = (1u << 24);

struct CamMmio {
    IOMemoryDescriptor *desc = nullptr;
    IOMemoryMap *map = nullptr;
    vm_offset_t va = 0;
    bool open(uint64_t phys, uint64_t size, IOOptionBits cacheMode = kIOMapInhibitCache) {
        if (va) return true;
        desc = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
        if (!desc) return false;
        map = desc->map(kIOMapAnywhere | cacheMode);
        if (!map || !map->getVirtualAddress()) return false;
        va = map->getVirtualAddress();
        return true;
    }
};

static IOLock *gCamRpmhLock = nullptr;
static CamMmio gCamCmdDb, gCamRsc;
static char gDcamLogBuf[8192];
static size_t gDcamLogLen = 0;

static void appendDcamLog(const char *s, size_t n) {
    if (!s || n == 0) return;
    if (gDcamLogLen + n >= sizeof(gDcamLogBuf)) {
        n = sizeof(gDcamLogBuf) - 1 - gDcamLogLen;
    }
    if (n > 0) {
        memcpy(gDcamLogBuf + gDcamLogLen, s, n);
        gDcamLogLen += n;
        gDcamLogBuf[gDcamLogLen] = '\0';
    }
}

static inline uint32_t rd32(vm_offset_t a) { return *reinterpret_cast<volatile uint32_t *>(a); }
static inline void wr32(vm_offset_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(a) = v; }

static bool ensureInitLocked() {
    return gCamCmdDb.open(kCmdDbPhys, kCmdDbSize, kIOMapCopybackCache) &&
           gCamRsc.open(kRscDrv2Phys, kRscDrv2Size, kIOMapInhibitCache);
}

static bool rpmhWriteOneLocked(uint32_t addr, uint32_t data) {
    struct TcsLayout { uint32_t wait, control, status, cmdEnable, msgid, addrOff, dataOff; };
    TcsLayout tcs = { 0x10u, 0x14u, 0x18u, 0x1cu, 0x30u, 0x34u, 0x38u };
    const uint32_t id = rd32(gCamRsc.va);
    if (((id >> 16) & 0xffu) >= 3u) {
        tcs = { 0x20u, 0x24u, 0x28u, 0x2cu, 0x34u, 0x38u, 0x3cu };
    }
    auto reg = [&](uint32_t off) -> vm_offset_t { return gCamRsc.va + kTcsBase + off; };
    const uint32_t irqEn = rd32(reg(kTcsIrqEnable));
    for (int i = 0; rd32(reg(tcs.status)) == 0u; ++i) {
        if (i > 2000) return false;
        IODelay(100);
    }
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlTrigger);
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlEnable);
    wr32(reg(kTcsIrqClear), 1u);
    wr32(reg(tcs.msgid), kMsgIdWrite4 | kMsgIdResponse);
    wr32(reg(tcs.addrOff), addr);
    wr32(reg(tcs.dataOff), data);
    wr32(reg(tcs.wait), 1u);
    wr32(reg(tcs.cmdEnable), 1u);
    wr32(reg(kTcsIrqEnable), irqEn | 1u);
    wr32(reg(tcs.control), kTcsControlEnable);
    wr32(reg(tcs.control), kTcsControlEnable | kTcsControlTrigger);
    bool done = false;
    for (int i = 0; i < 2000; ++i) {
        if ((rd32(reg(kTcsIrqStatus)) & 1u) != 0u) {
            done = true;
            break;
        }
        IODelay(100);
    }
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlTrigger);
    wr32(reg(tcs.control), rd32(reg(tcs.control)) & ~kTcsControlEnable);
    wr32(reg(tcs.cmdEnable), 0u);
    wr32(reg(tcs.wait), 0u);
    wr32(reg(kTcsIrqClear), 1u);
    wr32(reg(kTcsIrqEnable), irqEn);
    return done;
}

} // namespace

extern "C" void redwood_tl(const char *format, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)n >= sizeof(buf) ? sizeof(buf) - 1 : (size_t)n;
        appendDcamLog(buf, len);
        IOLog("%s", buf);
    }
}

extern "C" void dada_camera_dump_log(uint32_t sec) {
    static uint32_t lastSec = 0;
    if (sec < 30 || (lastSec != 0 && sec - lastSec < 30)) return;
    lastSec = sec;
    if (gDcamLogLen == 0) {
        printf("[dada-cam t=%us] log empty (len=0)\n", sec);
        return;
    }
    const char *p = gDcamLogBuf;
    const char *end = gDcamLogBuf + gDcamLogLen;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t lineLen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (lineLen > 0) {
            printf("[dada-cam t=%us] %.*s\n", sec, (int)lineLen, p);
        }
        p = nl ? (nl + 1) : end;
    }
}

extern "C" bool hakios_rpmh_regulator(const char *name, uint32_t mv, bool enable, uint32_t mode) {
    if (!name || !*name) return false;
    if (!gCamRpmhLock) gCamRpmhLock = IOLockAlloc();
    if (!gCamRpmhLock) return false;

    IOLockLock(gCamRpmhLock);
    if (!ensureInitLocked()) {
        IOLockUnlock(gCamRpmhLock);
        return false;
    }
    QcomRpmhResource res = {};
    const int rc = qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(gCamCmdDb.va), kCmdDbSize, name, &res);
    if (rc != QcomRpmhOk || res.address == 0u) {
        IOLockUnlock(gCamRpmhLock);
        IOLog("dcam-rpmh: resource '%s' not found in cmd-db (rc=%d)\n", name, rc);
        return false;
    }
    bool ok = true;
    if (mode == 0xffffffffu) {
        ok = rpmhWriteOneLocked(res.address, mv);
    } else {
        if (mv != 0u) ok = rpmhWriteOneLocked(res.address + 0u, mv) && ok;
        if (mode != 0u) ok = rpmhWriteOneLocked(res.address + 8u, mode) && ok;
        ok = rpmhWriteOneLocked(res.address + 4u, enable ? 1u : 0u) && ok;
    }
    IOLockUnlock(gCamRpmhLock);
    return ok;
}

extern "C" bool hakios_rpmh_write(const char *name, uint32_t value) {
    return hakios_rpmh_regulator(name, value, false, 0xffffffffu);
}

extern "C" bool hakios_rpmh_level(const char *name, uint32_t level) {
    if (!name || !*name) return false;
    if (!gCamRpmhLock) gCamRpmhLock = IOLockAlloc();
    if (!gCamRpmhLock) return false;

    IOLockLock(gCamRpmhLock);
    if (!ensureInitLocked()) {
        IOLockUnlock(gCamRpmhLock);
        return false;
    }
    QcomRpmhResource res = {};
    const int rc = qcom_cmd_db_find(reinterpret_cast<const uint8_t *>(gCamCmdDb.va), kCmdDbSize, name, &res);
    if (rc != QcomRpmhOk || res.address == 0u) {
        IOLockUnlock(gCamRpmhLock);
        return false;
    }
    uint32_t idx = 0u;
    if (qcom_rpmh_level_index(&res, level, &idx) != QcomRpmhOk) {
        IOLockUnlock(gCamRpmhLock);
        return false;
    }
    const bool ok = rpmhWriteOneLocked(res.address, idx);
    IOLockUnlock(gCamRpmhLock);
    return ok;
}

extern "C" bool dada_cam_alloc_dma(size_t bytes, vm_offset_t *out_va, uint64_t *out_pa, void **out_handle) {
    if (!out_va || !out_pa || !out_handle || bytes == 0) return false;
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        bytes,
        0x0000000FFFFFF000ULL);
    if (!desc) return false;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return false;
    }
    void *va = desc->getBytesNoCopy();
    IOByteCount segLen = 0;
    IOPhysicalAddress pa = desc->getPhysicalSegment(0, &segLen);
    if (!va || !pa || segLen < bytes || (pa & 511ULL) != 0) {
        desc->complete(kIODirectionInOut);
        desc->release();
        return false;
    }
    *out_va = reinterpret_cast<vm_offset_t>(va);
    *out_pa = static_cast<uint64_t>(pa);
    *out_handle = desc;
    return true;
}

extern "C" void dada_cam_free_dma(void *handle) {
    if (!handle) return;
    IOBufferMemoryDescriptor *desc = reinterpret_cast<IOBufferMemoryDescriptor *>(handle);
    desc->complete(kIODirectionInOut);
    desc->release();
}

extern "C" void dada_cam_flush_dcache(vm_offset_t va, size_t bytes) {
    if (va && bytes) {
        FlushPoC_DcacheRegion(va, bytes);
    }
}

extern "C" uint64_t dada_cam_now_us(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}
