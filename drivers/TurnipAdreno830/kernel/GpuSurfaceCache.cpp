/* SPDX-License-Identifier: MIT */
#include "GpuSurfaceCache.h"
#include <libkern/c++/OSObject.h>

namespace {
void *watch(void *surface) { return surface; }
void written(void *) {}
void done(void *surface, void *) {
    if (surface) static_cast<OSObject *>(surface)->release();
}
}  // namespace

void GpuSurfaceCachesStart(GpuDevice *, void *, GpuServices *services) {
    services->surface_watch = watch;
    services->surface_written = written;
    services->surface_done = done;
}
