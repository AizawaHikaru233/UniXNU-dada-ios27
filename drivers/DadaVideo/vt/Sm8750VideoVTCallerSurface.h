// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// A client's IOSurface as AppleAVD, AppleAVE2 and AppleVideoToolboxParavirtualization reach theirs:
// IOSurfaceRoot::lookupSurface with the task that opened the user client admits only what that task may see.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "Sm8750VideoVTContract.h"

extern "C" {
extern OSObject *native_legacy_surface_lookup(OSObject *root, uint32_t id, task_t task);
extern IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *surface);
extern uint32_t native_legacy_surface_format(OSObject *surface);
extern uint32_t native_legacy_surface_planes(OSObject *surface);
extern uint64_t fuxi_surface_plane_width(OSObject *surface, uint32_t plane);
extern uint64_t fuxi_surface_plane_height(OSObject *surface, uint32_t plane);
extern uint64_t fuxi_surface_plane_offset(OSObject *surface, uint32_t plane);
extern uint64_t fuxi_surface_plane_stride(OSObject *surface, uint32_t plane);
extern IOReturn native_legacy_surface_device_unlock(OSObject *surface, uint32_t options);
}

namespace sm8750video {
namespace vtsurface {

inline OSObject *rootLookupSurface(OSObject *root, uint32_t id, task_t task) {
  return native_legacy_surface_lookup(root, id, task);
}
inline IOMemoryDescriptor *surfaceMemory(const OSObject *surface) {
  return native_legacy_surface_descriptor(const_cast<OSObject *>(surface));
}
inline uint64_t surfaceAllocOffset(const OSObject *) { return 0; }
inline uint64_t surfaceAllocSize(const OSObject *surface) {
  IOMemoryDescriptor *md = surfaceMemory(surface);
  return md ? static_cast<uint64_t>(md->getLength()) : 0;
}
inline uint32_t surfacePixelFormat(const OSObject *surface) {
  return native_legacy_surface_format(const_cast<OSObject *>(surface));
}
inline uint32_t surfacePlaneCount(const OSObject *surface) {
  return native_legacy_surface_planes(const_cast<OSObject *>(surface));
}
inline uint64_t surfacePlaneWidth(const OSObject *surface, uint32_t plane) {
  return fuxi_surface_plane_width(const_cast<OSObject *>(surface), plane);
}
inline uint64_t surfacePlaneHeight(const OSObject *surface, uint32_t plane) {
  return fuxi_surface_plane_height(const_cast<OSObject *>(surface), plane);
}
inline uint64_t surfacePlaneOffset(const OSObject *surface, uint32_t plane) {
  return fuxi_surface_plane_offset(const_cast<OSObject *>(surface), plane);
}
inline uint64_t surfacePlaneBytesPerRow(const OSObject *surface, uint32_t plane) {
  return fuxi_surface_plane_stride(const_cast<OSObject *>(surface), plane);
}
inline uint8_t surfacePlaneCompression(const OSObject *, uint32_t) { return 0; }
inline IOReturn deviceLockSurface(OSObject *, uint32_t) { return kIOReturnSuccess; }
inline IOReturn deviceUnlockSurface(OSObject *surface, uint32_t options) {
  (void)native_legacy_surface_device_unlock(surface, options);
  return kIOReturnSuccess;
}

constexpr uint32_t kLockWrite = 0;
constexpr uint32_t kLockReadOnly = 1;  // kIOSurfaceLockReadOnly, IOSurfaceTypes.h

// Held from resolve() to release(); layout's plane offsets count from `offset` in the surface's own memory.
struct Caller {
  OSObject *surface = nullptr;
  IOMemoryDescriptor *memory = nullptr;
  uint64_t offset = 0;
  vtcontract::Surface layout;
  uint32_t lockOptions = 0;
  bool locked = false;
};

inline bool lock(Caller &c, uint32_t options)
{
  if (!c.surface) return false;
  if (c.locked) return true;
  if (deviceLockSurface(c.surface, options) != kIOReturnSuccess) return false;
  c.lockOptions = options;
  c.locked = true;
  return true;
}

inline void unlock(Caller &c)
{
  if (!c.locked) return;
  deviceUnlockSurface(c.surface, c.lockOptions);
  c.locked = false;
}

inline void release(Caller &c)
{
  unlock(c);
  OSSafeReleaseNULL(c.surface);
  c = Caller();
}

#ifdef KERNEL
// Single strong definition in Sm8750VideoVTHost.cpp because kc_native.py does
// not coalesce weak inline-static definitions across .o files in Sm8750Video.
extern "C" IOService **sm8750_video_surface_root_slot(void);
inline IOService **surfaceRootSlot() { return sm8750_video_surface_root_slot(); }
#else
inline IOService **surfaceRootSlot()
{
  static IOService *sRoot = nullptr;
  return &sRoot;
}
#endif

// Cache the boot-time IOSurfaceRoot service to avoid an IORegistry dictionary
// allocation and tree walk on every decode/encode frame.
inline IOService *cachedSurfaceRoot()
{
  IOService **slot = surfaceRootSlot();
  IOService *root = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  if (root) return root;
  OSDictionary *matching = IOService::nameMatching("IOSurfaceRoot");
  IOService *found = matching ? IOService::copyMatchingService(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!found) return nullptr;
  if (!found->metaCast("IOSurfaceRoot")) {
    found->release();
    return nullptr;
  }
  IOService *expected = nullptr;
  if (!__atomic_compare_exchange_n(slot, &expected, found, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
    found->release();
    return expected;
  }
  return found;
}

inline void releaseSurfaceRoot()
{
  IOService *old = __atomic_exchange_n(surfaceRootSlot(), nullptr, __ATOMIC_ACQ_REL);
  OSSafeReleaseNULL(old);
}

// False with nothing held when IOSurface refuses the task or the allocation lies outside its memory.
inline bool resolve(task_t task, uint32_t id, Caller &c)
{
  c = Caller();
  if (!task || !id) return false;
  IOService *root = cachedSurfaceRoot();
  OSObject *surface = root ? rootLookupSurface(root, id, task) : nullptr;
  if (!surface) return false;
  c.surface = surface;
  c.memory = surfaceMemory(surface);
  c.offset = surfaceAllocOffset(surface);
  vtcontract::Surface &v = c.layout;
  v.id = id;
  v.size = surfaceAllocSize(surface);
  v.format = surfacePixelFormat(surface);
  v.planes = surfacePlaneCount(surface);
  for (uint32_t p = 0; p < 2 && p < v.planes; ++p)
    v.plane[p] = {surfacePlaneWidth(surface, p), surfacePlaneHeight(surface, p), surfacePlaneOffset(surface, p),
                  surfacePlaneBytesPerRow(surface, p), surfacePlaneCompression(surface, p)};
  if (c.memory && c.offset <= c.memory->getLength() && v.size <= c.memory->getLength() - c.offset) return true;
  release(c);
  return false;
}

} // namespace vtsurface
} // namespace sm8750video
