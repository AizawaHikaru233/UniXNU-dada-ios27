// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) AppleH16CamIn backend bridging OVX9100 RAW10 DMA + integer ISP
// to iOS 27.0.1 (24A446, V57AP) cameracaptured / AVFoundation / Camera.app / QR scanners.

#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>

#include "DadaCameraEngine.h"
#include "DadaCameraIsp.h"
#include "h16/FuxiAppleH16Abi.h"
#include "h16/FuxiAppleH16CamIn.h"
#include "h16/QcomCameraDarwin.h"

extern "C" {
extern vm_offset_t phystokv(uint64_t pa);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

volatile int32_t native_camera_stats[16];
volatile int32_t native_camera_hw_stats[12];
uint32_t qcom_cam_tele_choice = 0u;
FuxiH16AfWindows g_fuxi_h16_af_windows[4];
}

namespace {

constexpr uint32_t kMaxMappedSurfaces = 64u;
constexpr uint32_t kMaxSurfSegs       = 4096u; /* up to 16 MiB of 4 KiB pages (4K NV12) */
constexpr uint64_t kIovaBase          = 0x10000000ULL;
constexpr uint32_t kIovaShift         = 28u; /* 256 MiB stride per surface slot */
constexpr uint32_t kMaxJobQueue       = 32u;

struct MappedSurface {
    bool              used;
    uint32_t          seg_cnt;
    uint64_t          total_bytes;
    QcomCamSmmuSgSeg *segs;
};

struct PendingJob {
    uint32_t              stream_idx;
    QcomCamZeroCopyTarget tgt;
};

static IOLock        *gSurfLock = nullptr;
static MappedSurface  gSurfs[kMaxMappedSurfaces];

static IOLock        *gJobLock = nullptr;
static PendingJob     gJobQueue[kMaxJobQueue];
static uint32_t       gJobHead = 0u, gJobTail = 0u, gJobCount = 0u;
static bool           gWorkerStarted = false;
static volatile bool  gStreamWant = false;
static volatile bool  gSyntheticMode = false;
static volatile uint32_t gFramesDelivered = 0u;
static DadaIspState   gIspState;

/* Contrast-Based Auto-Focus (CDAF) driving Xiaomi 15 AK7316 VCM (pos 16..700) */
enum AfPhase { AF_IDLE = 0, AF_COARSE = 1, AF_FINE = 2, AF_LOCKED = 3 };
static volatile bool     gAfAuto = true;
static volatile bool     gAfRetrigger = true;
static volatile uint32_t gAfManualPos = 275u;
static volatile bool     gAfManualDirty = false;
static AfPhase           gAfPhase = AF_COARSE;
static uint32_t          gAfCurPos = 275u;
static uint32_t          gAfBestPos = 275u;
static uint32_t          gAfBestSharp = 0u;
static uint32_t          gAfLockedSharp = 0u;
static uint32_t          gAfStepIdx = 0u;
static uint32_t          gAfWaitFrames = 0u;
static uint32_t          gAfFineStart = 200u;

static void afResetSweep() {
    gAfPhase = AF_COARSE;
    gAfStepIdx = 0u;
    gAfBestPos = 275u;
    gAfBestSharp = 0u;
    gAfWaitFrames = 0u;
    gAfRetrigger = false;
}

static void afStepFrame(uint32_t sharpness) {
    if (gAfManualDirty) {
        gAfManualDirty = false;
        gAfCurPos = gAfManualPos;
        (void)dada_ak7316_set_pos(gAfCurPos);
        gAfPhase = AF_LOCKED;
        gAfLockedSharp = sharpness;
        return;
    }
    if (!gAfAuto) return;
    if (gAfRetrigger) {
        afResetSweep();
    }
    if (gAfPhase == AF_COARSE) {
        static const uint32_t kCoarse[] = { 100u, 160u, 220u, 280u, 340u, 400u, 460u, 520u, 580u };
        constexpr uint32_t kCoarseN = sizeof(kCoarse) / sizeof(kCoarse[0]);
        if (gAfWaitFrames == 0u) {
            gAfCurPos = kCoarse[gAfStepIdx];
            (void)dada_ak7316_set_pos(gAfCurPos);
            gAfWaitFrames = 2u; /* 1 settle + 1 measure */
            return;
        }
        if (--gAfWaitFrames > 0u) return;
        if (sharpness > gAfBestSharp) {
            gAfBestSharp = sharpness;
            gAfBestPos = gAfCurPos;
        }
        gAfStepIdx++;
        if (gAfStepIdx >= kCoarseN) {
            gAfPhase = AF_FINE;
            gAfStepIdx = 0u;
            gAfFineStart = (gAfBestPos > 45u) ? (gAfBestPos - 45u) : 16u;
            gAfBestSharp = 0u;
        }
    } else if (gAfPhase == AF_FINE) {
        constexpr uint32_t kFineN = 7u; /* fineStart + 0,15,30,45,60,75,90 */
        if (gAfWaitFrames == 0u) {
            uint32_t p = gAfFineStart + gAfStepIdx * 15u;
            if (p > 680u) p = 680u;
            gAfCurPos = p;
            (void)dada_ak7316_set_pos(gAfCurPos);
            gAfWaitFrames = 2u;
            return;
        }
        if (--gAfWaitFrames > 0u) return;
        if (sharpness > gAfBestSharp) {
            gAfBestSharp = sharpness;
            gAfBestPos = gAfCurPos;
        }
        gAfStepIdx++;
        if (gAfStepIdx >= kFineN) {
            gAfCurPos = gAfBestPos;
            (void)dada_ak7316_set_pos(gAfCurPos);
            gAfLockedSharp = gAfBestSharp;
            gAfPhase = AF_LOCKED;
            gAfWaitFrames = 20u;
            IOLog("[dada-cam-h16] AF locked pos=%u sharp=%u\n", gAfCurPos, gAfLockedSharp);
        }
    } else if (gAfPhase == AF_LOCKED) {
        if (gAfWaitFrames > 0u) {
            gAfWaitFrames--;
            return;
        }
        gAfWaitFrames = 15u;
        /* Re-focus automatically if scene contrast changes >35% (e.g. moving toward a QR code) */
        if (gAfLockedSharp > 2000u && (sharpness * 100u < gAfLockedSharp * 65u || sharpness * 65u > gAfLockedSharp * 100u)) {
            afResetSweep();
        }
    }
}

static QcomCamHwDoneFn gDoneCb  = nullptr;
static void           *gDoneCtx = nullptr;

static uint64_t readCntvct() {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

struct SgWriteCtx {
    const MappedSurface *surf;
};

static void sgWriteFn(void *vctx, uint64_t offset, const uint8_t *src, uint32_t len) {
    const SgWriteCtx *ctx = static_cast<const SgWriteCtx *>(vctx);
    if (!ctx || !ctx->surf || !ctx->surf->segs || !src || len == 0u) return;
    const MappedSurface *s = ctx->surf;

    uint64_t cur = 0;
    uint32_t written = 0;
    for (uint32_t i = 0; i < s->seg_cnt && written < len; i++) {
        const uint64_t segLen = s->segs[i].len;
        if (offset + written >= cur + segLen) {
            cur += segLen;
            continue;
        }
        const uint64_t inSeg = (offset + written) - cur;
        uint64_t avail = segLen - inSeg;
        uint32_t chunk = (len - written < avail) ? (len - written) : static_cast<uint32_t>(avail);
        const uint64_t pa = s->segs[i].pa + inSeg;
        if (pa >= 0x80000000ULL && pa < 0x1000000000ULL) {
            vm_offset_t dst = phystokv(pa);
            if (dst) {
                memcpy(reinterpret_cast<void *>(dst), src + written, chunk);
            }
        }
        written += chunk;
        cur += segLen;
    }
}

static void flushSurfaceSg(const MappedSurface *s) {
    if (!s || !s->segs) return;
    for (uint32_t i = 0; i < s->seg_cnt; i++) {
        const uint64_t pa = s->segs[i].pa;
        if (pa >= 0x80000000ULL && pa < 0x1000000000ULL && s->segs[i].len) {
            vm_offset_t va = phystokv(pa);
            if (va) {
                FlushPoC_DcacheRegion(va, static_cast<size_t>(s->segs[i].len));
            }
        }
    }
}

static bool resolveIova(uint64_t iova, uint32_t *outSlot, uint64_t *outOff) {
    if (iova < kIovaBase) return false;
    uint64_t rel = iova - kIovaBase;
    uint32_t slot = static_cast<uint32_t>(rel >> kIovaShift);
    uint64_t off  = rel & ((1ULL << kIovaShift) - 1ULL);
    if (slot >= kMaxMappedSurfaces) return false;
    *outSlot = slot;
    *outOff = off;
    return true;
}

static void renderTargetNv12(const uint8_t *raw, uint64_t y_iova, uint64_t uv_iova,
                             uint32_t y_stride, uint32_t uv_stride,
                             uint32_t width, uint32_t height, uint32_t fmt) {
    uint32_t ySlot = 0, uvSlot = 0;
    uint64_t yOff = 0, uvOff = 0;
    if (!resolveIova(y_iova, &ySlot, &yOff)) return;
    if (!resolveIova(uv_iova, &uvSlot, &uvOff)) {
        uvSlot = ySlot;
        uvOff = yOff + static_cast<uint64_t>(y_stride) * height;
    }
    if (ySlot != uvSlot) return;

    IOLockLock(gSurfLock);
    MappedSurface *surf = gSurfs[ySlot].used ? &gSurfs[ySlot] : nullptr;
    if (surf && width >= 2u && height >= 2u) {
        SgWriteCtx wctx{ surf };
        const bool videoRange = (fmt == QCOM_CAM_PX_420V);
        dada_isp_raw10_to_nv12_sg(
            &gIspState, raw,
            DADA_CAM_WIDTH, DADA_CAM_HEIGHT, DADA_CAM_STRIDE,
            sgWriteFn, &wctx,
            yOff, y_stride, uvOff, uv_stride,
            width, height, videoRange);
        flushSurfaceSg(surf);
    }
    IOLockUnlock(gSurfLock);
}

static void renderSyntheticNv12(uint32_t frameNo, uint64_t y_iova, uint64_t uv_iova,
                                uint32_t y_stride, uint32_t uv_stride,
                                uint32_t width, uint32_t height) {
    uint32_t ySlot = 0, uvSlot = 0;
    uint64_t yOff = 0, uvOff = 0;
    if (!resolveIova(y_iova, &ySlot, &yOff)) return;
    if (!resolveIova(uv_iova, &uvSlot, &uvOff)) {
        uvSlot = ySlot;
        uvOff = yOff + static_cast<uint64_t>(y_stride) * height;
    }
    if (ySlot != uvSlot || width < 2u || height < 2u || width > 4096u) return;

    static uint8_t yBuf[4096];
    static uint8_t uvBuf[4096];
    IOLockLock(gSurfLock);
    MappedSurface *surf = gSurfs[ySlot].used ? &gSurfs[ySlot] : nullptr;
    if (surf) {
        SgWriteCtx wctx{ surf };
        for (uint32_t y = 0; y < height; y++) {
            uint8_t base = (((y + frameNo * 4u) >> 6) & 1u) ? 200u : 80u;
            for (uint32_t x = 0; x < width; x++) {
                yBuf[x] = (((x >> 6) & 1u) ^ (((y + frameNo * 4u) >> 6) & 1u)) ? 220u : base;
            }
            sgWriteFn(&wctx, yOff + static_cast<uint64_t>(y) * y_stride, yBuf, width);
        }
        memset(uvBuf, 128, width);
        for (uint32_t y = 0; y < (height >> 1); y++) {
            sgWriteFn(&wctx, uvOff + static_cast<uint64_t>(y) * uv_stride, uvBuf, width);
        }
        flushSurfaceSg(surf);
    }
    IOLockUnlock(gSurfLock);
}

static void publishIspNub();

static void h16WorkerThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "dada-cam-h16");
    /* Let platform / IOSurfaceRoot / USB settle before registering AppleH16CamIn */
    IOSleep(3000u);
    publishIspNub();
    fuxi_apple_h16_camin_start();
    IOLog("[dada-cam-h16] AppleH16CamIn registered for Xiaomi 15 OVX9100 (V57AP)\n");

    dada_isp_init(&gIspState);
    uint32_t lastAppliedExp = 0, lastAppliedGain = 0;

    for (;;) {
        if (!gStreamWant) {
            if (dada_cam_stream_is_running()) {
                dada_cam_stream_stop();
                native_camera_stats[2] = 0;
            }
            /* Drain any lingering jobs with error */
            IOLockLock(gJobLock);
            while (gJobCount > 0u) {
                PendingJob j = gJobQueue[gJobHead];
                gJobHead = (gJobHead + 1u) % kMaxJobQueue;
                gJobCount--;
                IOLockUnlock(gJobLock);
                if (gDoneCb) gDoneCb(gDoneCtx, j.stream_idx, &j.tgt, -ECANCELED);
                IOLockLock(gJobLock);
            }
            IOLockUnlock(gJobLock);
            IOSleep(20);
            continue;
        }

        if (gSyntheticMode) {
            IOSleep(33);
            PendingJob job{};
            bool haveJob = false;
            IOLockLock(gJobLock);
            if (gJobCount > 0u) {
                job = gJobQueue[gJobHead];
                gJobHead = (gJobHead + 1u) % kMaxJobQueue;
                gJobCount--;
                haveJob = true;
            }
            IOLockUnlock(gJobLock);
            if (haveJob) {
                const uint32_t deliv = __atomic_add_fetch(&gFramesDelivered, 1u, __ATOMIC_RELAXED);
                renderSyntheticNv12(deliv, job.tgt.y_iova, job.tgt.uv_iova,
                                    job.tgt.y_stride, job.tgt.uv_stride,
                                    job.tgt.width, job.tgt.height);
                if (deliv <= 3u || (deliv % 60u) == 0u) {
                    IOLog("[dada-cam-h16] SYNTH frame #%u (%ux%u fmt=%#x)\n",
                          deliv, job.tgt.width, job.tgt.height, job.tgt.pixel_format);
                }
                native_camera_stats[10] = static_cast<int32_t>(deliv);
                if (gDoneCb) gDoneCb(gDoneCtx, job.stream_idx, &job.tgt, 0);
            }
            continue;
        }

        if (!dada_cam_stream_is_running()) {
            IOLog("[dada-cam-h16] starting OVX9100 stream...\n");
            if (!dada_cam_stream_start()) {
                IOLog("[dada-cam-h16] OVX9100 stream_start failed\n");
                IOSleep(200);
                continue;
            }
            dada_isp_init(&gIspState);
            afResetSweep();
            lastAppliedExp = 0;
            lastAppliedGain = 0;
            native_camera_stats[0] = 1;
            native_camera_stats[2] = 1;
            native_camera_stats[3] = 0x5650;
        }

        /* Grab next live OVX9100 frame */
        const uint8_t *raw = nullptr;
        uint32_t seq = 0;
        uint64_t tsUs = 0;
        if (!dada_cam_stream_grab(&raw, &seq, &tsUs) || !raw) {
            IOSleep(5);
            continue;
        }

        /* Pop one queued IOSurface job (if any) and render NV12 into it */
        PendingJob job{};
        bool haveJob = false;
        IOLockLock(gJobLock);
        if (gJobCount > 0u) {
            job = gJobQueue[gJobHead];
            gJobHead = (gJobHead + 1u) % kMaxJobQueue;
            gJobCount--;
            haveJob = true;
        }
        IOLockUnlock(gJobLock);

        if (haveJob) {
            renderTargetNv12(raw, job.tgt.y_iova, job.tgt.uv_iova,
                             job.tgt.y_stride, job.tgt.uv_stride,
                             job.tgt.width, job.tgt.height, job.tgt.pixel_format);
            if (job.tgt.video_y_iova != 0ULL && job.tgt.video_width >= 2u && job.tgt.video_height >= 2u) {
                renderTargetNv12(raw, job.tgt.video_y_iova, job.tgt.video_uv_iova,
                                 job.tgt.video_y_stride, job.tgt.video_uv_stride,
                                 job.tgt.video_width, job.tgt.video_height, job.tgt.video_pixel_format);
            }
            afStepFrame(gIspState.sharpness);
            if ((gIspState.frame_count % 3u) == 0u &&
                (gIspState.exposure_lines != lastAppliedExp || gIspState.gain_q8 != lastAppliedGain)) {
                if (dada_cam_set_exposure(gIspState.exposure_lines, gIspState.gain_q8)) {
                    lastAppliedExp = gIspState.exposure_lines;
                    lastAppliedGain = gIspState.gain_q8;
                }
            }
            const uint32_t deliv = __atomic_add_fetch(&gFramesDelivered, 1u, __ATOMIC_RELAXED);
            if (deliv <= 3u || (deliv % 60u) == 0u) {
                IOLog("[dada-cam-h16] delivered frame #%u (%ux%u fmt=%#x luma=%u sharp=%u af=%u)\n",
                      deliv, job.tgt.width, job.tgt.height, job.tgt.pixel_format,
                      gIspState.avg_luma10, gIspState.sharpness, gAfCurPos);
            }
            native_camera_stats[10] = static_cast<int32_t>(deliv);
            native_camera_hw_stats[0] = 1;
            native_camera_hw_stats[4] = static_cast<int32_t>(seq);
            native_camera_hw_stats[7] = static_cast<int32_t>(gFramesDelivered);
            if (gDoneCb) {
                gDoneCb(gDoneCtx, job.stream_idx, &job.tgt, 0);
            }
        }
    }
}

static void publishIspNub() {
    IORegistryEntry *armIo = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!armIo) return;

    IORegistryEntry *isp = IORegistryEntry::fromPath("/arm-io/isp", gIODTPlane);
    if (!isp) {
        IOService *nub = new IOService;
        OSDictionary *dict = OSDictionary::withCapacity(8);
        if (nub && dict && nub->init(dict)) {
            nub->setName("isp");
            nub->setName("isp", gIODTPlane);
            IOService *platform = IOService::getPlatform();
            if (platform) {
                (void)nub->attach(platform);
                (void)nub->start(platform);
            }
            if (nub->attachToParent(armIo, gIODTPlane)) {
                isp = nub;
            } else {
                nub->release();
            }
        } else if (nub) {
            nub->release();
        }
        if (dict) dict->release();
    }

    if (isp) {
        const uint32_t one = 1u;
        const uint32_t sensorType = FUXI_H16_PLATFORM_V57;
        static const char kCompat[]  = "isp,isp-generic-ex\0isp,s5l8960x";
        static const char kDevType[] = "isp";
        static const char kRole[]    = "ISP";

        auto setProp = [&](const char *k, const void *v, uint32_t sz) {
            if (OSData *d = OSData::withBytes(v, sz)) {
                isp->setProperty(k, d);
                d->release();
            }
        };
        setProp("compatible", kCompat, sizeof(kCompat));
        setProp("device_type", kDevType, sizeof(kDevType));
        setProp("role", kRole, sizeof(kRole));
        setProp("sensor-type", &sensorType, sizeof(sensorType));
        setProp("camera-rear", &one, sizeof(one));
        setProp("face-detection-support", &one, sizeof(one));
        setProp("has-sphere", &one, sizeof(one));
        isp->release();
    }
    armIo->release();
}

static const QcomCamSensorDesc kOvx9100Desc = {
    .id = QCOM_CAM_REAR_MAIN,
    .name = "OVX9100",
    .facing = 1,
    .is_cphy = 1,
    .csi_lanes = 3,
    .lane_assign = 0x0210u,
    .mclk_hz = 19200000u,
    .link_freq_hz = 2264502857ULL,
    .raw_width = DADA_CAM_WIDTH,
    .raw_height = DADA_CAM_HEIGHT,
    .raw_stride = DADA_CAM_STRIDE,
};

static const QcomCamSensorModeDesc kOvx9100Mode = {
    .mode_id = QCOM_CAM_MODE_VIDEO_16_9_30,
    .raw_width = DADA_CAM_WIDTH,
    .raw_height = DADA_CAM_HEIGHT,
    .raw_stride = DADA_CAM_STRIDE,
    .raw_bytes = DADA_CAM_BYTES,
    .line_length_pclk = 900u,
    .frame_length_lines = 2774u,
    .max_fps = 30u,
    .raw_dt = 0x2bu,
    .csi_lanes = 3u,
    .mount_roll_deg = 90u,
};

} // namespace

extern "C" {

void dada_camera_h16_probe(void) {
    uint32_t cam = 0;
    PE_parse_boot_argn("cam", &cam, sizeof(cam));
    if (cam == 0) return;
    gSyntheticMode = (cam == 2u);

    if (!gSurfLock) gSurfLock = IOLockAlloc();
    if (!gJobLock)  gJobLock  = IOLockAlloc();
    if (!gSurfLock || !gJobLock) return;

    native_camera_stats[0] = 1;
    native_camera_stats[3] = 0x5650;

    if (!gWorkerStarted) {
        gWorkerStarted = true;
        thread_t th = nullptr;
        if (kernel_thread_start(h16WorkerThread, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        }
    }
}

/* ---- QcomCameraDarwin.h implementation ---- */
int qcom_camera_probe(void) { return 0; }
void qcom_camera_shutdown(void) { gStreamWant = false; }

int qcom_camera_start(uint32_t idx) {
    IOLog("[dada-cam-h16] start(idx=%u)\n", idx);
    gStreamWant = true;
    return 0;
}
int qcom_camera_start_stream(uint32_t idx, QcomCamModeId mode) {
    IOLog("[dada-cam-h16] start_stream(idx=%u, mode=%u)\n", idx, static_cast<unsigned>(mode));
    gStreamWant = true;
    return 0;
}
void qcom_camera_stop(uint32_t idx) {
    IOLog("[dada-cam-h16] stop(idx=%u)\n", idx);
    gStreamWant = false;
}
void qcom_camera_stop_stream(uint32_t idx) {
    IOLog("[dada-cam-h16] stop_stream(idx=%u)\n", idx);
    gStreamWant = false;
}
void qcom_camera_idle(void) { gStreamWant = false; }
int qcom_camera_select_rear(QcomCamSensorId) { return 0; }
QcomCamSensorId qcom_camera_get_rear_sensor(void) { return QCOM_CAM_REAR_MAIN; }
size_t qcom_camera_total_dma_bytes(void) { return DADA_CAM_BYTES * 2u; }
int qcom_camera_set_mode(uint32_t, QcomCamModeId) { return 0; }
QcomCamModeId qcom_camera_get_mode(uint32_t) { return QCOM_CAM_MODE_VIDEO_16_9_30; }

int qcom_camera_smmu_map_surface(const QcomCamSmmuSgSeg *segs, size_t seg_cnt,
                                 uint32_t, uint64_t *out_iova, uint64_t *out_bytes) {
    if (!segs || seg_cnt == 0 || seg_cnt > kMaxSurfSegs || !out_iova || !gSurfLock) {
        IOLog("[dada-cam-h16] map_surface reject seg_cnt=%zu\n", seg_cnt);
        return -EINVAL;
    }
    QcomCamSmmuSgSeg *copy = static_cast<QcomCamSmmuSgSeg *>(IOMalloc(seg_cnt * sizeof(QcomCamSmmuSgSeg)));
    if (!copy) return -ENOMEM;
    uint64_t tot = 0;
    for (size_t s = 0; s < seg_cnt; s++) {
        copy[s] = segs[s];
        tot += segs[s].len;
    }
    IOLockLock(gSurfLock);
    for (uint32_t i = 0; i < kMaxMappedSurfaces; i++) {
        if (!gSurfs[i].used) {
            gSurfs[i].used = true;
            gSurfs[i].seg_cnt = static_cast<uint32_t>(seg_cnt);
            gSurfs[i].segs = copy;
            gSurfs[i].total_bytes = tot;
            *out_iova = kIovaBase + (static_cast<uint64_t>(i) << kIovaShift);
            if (out_bytes) *out_bytes = tot;
            IOLockUnlock(gSurfLock);
            return 0;
        }
    }
    IOLockUnlock(gSurfLock);
    IOFree(copy, seg_cnt * sizeof(QcomCamSmmuSgSeg));
    return -ENOMEM;
}

int qcom_camera_smmu_unmap_surface(uint64_t iova, uint64_t, uint32_t) {
    uint32_t slot = 0;
    uint64_t off = 0;
    if (!resolveIova(iova, &slot, &off) || !gSurfLock) return -EINVAL;
    IOLockLock(gSurfLock);
    QcomCamSmmuSgSeg *old = gSurfs[slot].segs;
    uint32_t oldCnt = gSurfs[slot].seg_cnt;
    gSurfs[slot].used = false;
    gSurfs[slot].seg_cnt = 0;
    gSurfs[slot].segs = nullptr;
    gSurfs[slot].total_bytes = 0;
    IOLockUnlock(gSurfLock);
    if (old && oldCnt) {
        IOFree(old, oldCnt * sizeof(QcomCamSmmuSgSeg));
    }
    return 0;
}

void qcom_camera_set_completion_cb(QcomCamHwDoneFn cb, void *ctx) {
    gDoneCb = cb;
    gDoneCtx = ctx;
}

int qcom_camera_submit_zero_copy_job(uint32_t idx, const QcomCamZeroCopyTarget *target) {
    if (!target || !gJobLock) return -EINVAL;
    IOLockLock(gJobLock);
    if (gJobCount >= kMaxJobQueue) {
        IOLockUnlock(gJobLock);
        return -EAGAIN;
    }
    gJobQueue[gJobTail].stream_idx = idx;
    gJobQueue[gJobTail].tgt = *target;
    gJobTail = (gJobTail + 1u) % kMaxJobQueue;
    gJobCount++;
    IOLockUnlock(gJobLock);
    return 0;
}

int qcom_camera_attach_zero_copy_video(uint32_t, uint64_t, const QcomCamZeroCopyTarget *) { return -ENOENT; }

void qcom_camera_flush_zero_copy_jobs(uint32_t idx, int status) {
    if (!gJobLock) return;
    IOLockLock(gJobLock);
    uint32_t n = gJobCount;
    for (uint32_t k = 0; k < n; k++) {
        PendingJob j = gJobQueue[gJobHead];
        gJobHead = (gJobHead + 1u) % kMaxJobQueue;
        gJobCount--;
        if (j.stream_idx == idx) {
            IOLockUnlock(gJobLock);
            if (gDoneCb) gDoneCb(gDoneCtx, j.stream_idx, &j.tgt, status);
            IOLockLock(gJobLock);
        } else {
            gJobQueue[gJobTail] = j;
            gJobTail = (gJobTail + 1u) % kMaxJobQueue;
            gJobCount++;
        }
    }
    IOLockUnlock(gJobLock);
}

void qcom_camera_get_info(QcomCameraInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->powered_up    = 1u;
    out->sensors_awake = 1u;
    out->rear_probed   = 1u;
    out->rear_chip_id  = 0x5650u;
    out->rear_frames   = gFramesDelivered;
    out->rear_streaming = dada_cam_stream_is_running() ? 1u : 0u;
    out->hw_mode       = 1u;
    out->smmu_ready    = 1u;
    out->ife_frames    = gFramesDelivered;
    out->zero_copy_done = gFramesDelivered;
}

int qcom_camera_get_3a_telemetry(uint32_t, QcomCamera3ATelemetry *out) {
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    const uint32_t lines = gIspState.exposure_lines ? gIspState.exposure_lines : 1200u;
    out->shutter_lines   = lines;
    out->shutter_ns      = static_cast<uint64_t>(lines) * 11988ULL;
    out->again_q8        = gIspState.gain_q8 ? gIspState.gain_q8 : 512u;
    out->sensor_dgain_q8 = 256u;
    out->isp_dgain_q8    = 256u;
    out->lux             = 300u;
    out->lux_idx         = 200u;
    out->ae_settled      = 1u;
    out->avg_luma10      = gIspState.avg_luma10;
    out->target_luma8    = 128u;
    out->cct_kelvin      = 5000u;
    out->wb_gains_q12[0] = (gIspState.r_gain_q8 ? gIspState.r_gain_q8 : 384u) << 4;
    out->wb_gains_q12[1] = 4096u;
    out->wb_gains_q12[2] = (gIspState.b_gain_q8 ? gIspState.b_gain_q8 : 416u) << 4;
    out->rg_gain_q14     = (gIspState.r_gain_q8 ? gIspState.r_gain_q8 : 384u) << 6;
    out->bg_gain_q14     = (gIspState.b_gain_q8 ? gIspState.b_gain_q8 : 416u) << 6;
    out->ccm_q12[0] = 4096; out->ccm_q12[4] = 4096; out->ccm_q12[8] = 4096;
    return 0;
}

uint64_t qcom_camera_qtimer_ticks(void) { return readCntvct(); }

/* Stubs for optional controls */
int qcom_camera_capture_stills(uint32_t, const QcomCamStillFrame *, uint32_t) { return 0; }
int qcom_camera_frame_exposure(uint32_t, uint64_t, QcomCamAePending *out) {
    if (out) memset(out, 0, sizeof(*out));
    return 0;
}
int qcom_camera_flash_available(void) { return 0; }
int qcom_camera_set_flash_mode(uint32_t, QcomCamFlashMode) { return 0; }
int qcom_camera_set_torch_cct(uint32_t, uint32_t) { return 0; }
int qcom_camera_set_ae_auto(uint32_t, int) { return 0; }
int qcom_camera_set_ae_bias(uint32_t, int32_t) { return 0; }
int qcom_camera_set_ae_lock(uint32_t, int) { return 0; }
int qcom_camera_set_ae_max_gain(uint32_t, uint32_t) { return 0; }
int qcom_camera_set_ae_metering(uint32_t, QcomCamAeMeterMode) { return 0; }
int qcom_camera_set_ae_roi(uint32_t, const QcomCamAeRoi *) { return 0; }
int qcom_camera_set_af_roi(uint32_t, const QcomCamAfRoi *) { gAfRetrigger = true; return 0; }
int qcom_camera_set_awb_lock(uint32_t, int) { return 0; }
int qcom_camera_set_color_space(uint32_t, const QcomCamColorSpace *) { return 0; }
int qcom_camera_set_eis_enable(uint32_t, int) { return 0; }
int qcom_camera_set_focus_auto(uint32_t, int en) {
    gAfAuto = (en != 0);
    if (en) gAfRetrigger = true;
    return 0;
}
int qcom_camera_set_focus_dac(uint32_t, uint16_t dac) {
    gAfAuto = false;
    gAfManualPos = dac < 16u ? 16u : (dac > 700u ? 700u : dac);
    gAfManualDirty = true;
    return 0;
}
int qcom_camera_set_fps_limit(uint32_t, uint32_t) { return 0; }
int qcom_camera_set_frame_skip(uint32_t, uint32_t) { return 0; }
int qcom_camera_set_isp_quality(uint32_t, QcomCamIspQuality) { return 0; }
int qcom_camera_set_manual_ae(uint32_t, uint64_t, uint32_t) { return 0; }
int qcom_camera_set_manual_awb(uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
int qcom_camera_set_ois_gyro_role(uint32_t, int) { return 0; }
int qcom_camera_set_ois_mode(uint32_t, QcomCamOisMode) { return 0; }
void qcom_camera_set_three_rear(int) {}
int qcom_camera_set_wb_auto(uint32_t, int) { return 0; }
int qcom_camera_trigger_af(uint32_t) { gAfRetrigger = true; return 0; }
int qcom_camera_hint_af(uint32_t) { gAfRetrigger = true; return 0; }
int qcom_camera_update_face_roi(uint32_t, const QcomCamAfRoi *, int) { return 0; }
int qcom_camera_get_eeprom(QcomCamSensorId, QcomCamEepromCal *out) { if (out) memset(out, 0, sizeof(*out)); return -ENOENT; }
int qcom_camera_get_lsc(QcomCamSensorId, QcomCamLscTable *out) { if (out) memset(out, 0, sizeof(*out)); return -ENOENT; }
int qcom_camera_get_focus_state(uint32_t, QcomCamAfState *out) {
    if (out) {
        memset(out, 0, sizeof(*out));
        out->auto_enabled = gAfAuto ? 1u : 0u;
        out->has_vcm = 1u;
        out->vcm_data_bits = 12u;
    }
    return 0;
}
int qcom_camera_get_pdaf_telemetry(uint32_t, QcomCamPdafTelemetry *out) { if (out) memset(out, 0, sizeof(*out)); return 0; }
void qcom_camera_get_hw_telemetry(QcomCamHwTelemetry *out) { if (out) memset(out, 0, sizeof(*out)); }
void qcom_camera_get_hw_debug(QcomCamHwDebug *out, uint32_t out_isr[4]) {
    if (out) memset(out, 0, sizeof(*out));
    if (out_isr) memset(out_isr, 0, 4 * sizeof(uint32_t));
}
void qcom_camera_get_hw_fault(QcomCamHwFaultDiag *out) { if (out) memset(out, 0, sizeof(*out)); }
int qcom_camera_read_motion(uint32_t, QcomCamMotionBatch *out) { if (out) memset(out, 0, sizeof(*out)); return 0; }
int qcom_camera_read_ois_hall(uint32_t, QcomCamOisHallBatch *out) { if (out) memset(out, 0, sizeof(*out)); return 0; }

/* ---- Pure-math helpers required by FuxiAppleH16Abi.c ---- */
uint64_t qcom_cam_csid_qtimer_to_ns(uint64_t ticks) {
    /* 19.2 MHz QTimer: ticks * 125 / 2.4 -> (ticks * 125) / 2.4 = (ticks * 625) / 12 */
    return (ticks / 12ULL) * 625ULL + ((ticks % 12ULL) * 625ULL) / 12ULL;
}
const QcomCamSensorDesc *qcom_cam_sensor_desc(QcomCamSensorId) { return &kOvx9100Desc; }
const QcomCamSensorModeDesc *qcom_cam_sensor_mode_desc(QcomCamSensorId, QcomCamModeId) { return &kOvx9100Mode; }
void qcom_cam_sensor_ae_limits(QcomCamSensorId, const QcomCamSensorModeDesc *, QcomCamSensorAeLimits *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->min_lines = 4u;
    out->line_step = 2u;
    out->min_gain_q8 = 256u;
    out->max_gain_q8 = 4096u;
}
int qcom_cam_sensor_has_vcm(QcomCamSensorId) { return 1; }
int qcom_cam_sensor_has_ois(QcomCamSensorId) { return 0; }
uint32_t qcom_cam_af_distance_cm_q8(const QcomCamAfState *, uint16_t) { return 100u << 8; }
int qcom_cam_af_searching(const QcomCamAfState *) { return (gAfPhase == AF_COARSE || gAfPhase == AF_FINE) ? 1 : 0; }
void qcom_cam_ois_hall_to_um_q8(QcomCamSensorId, int16_t, int16_t, int32_t *dx, int32_t *dy) {
    if (dx) *dx = 0;
    if (dy) *dy = 0;
}
uint16_t qcom_cam_isp_black_level10(QcomCamSensorId) { return 64u; }
void qcom_cam_isp_golden_d50(QcomCamSensorId, uint16_t *rg, uint16_t *bg) {
    if (rg) *rg = 640u;
    if (bg) *bg = 580u;
}
void qcom_cam_isp_wb_gains_for_cct(QcomCamSensorId, uint32_t, uint32_t *rg, uint32_t *bg) {
    if (rg) *rg = 384u;
    if (bg) *bg = 416u;
}
void qcom_cam_isp_ccm_q13(QcomCamSensorId, QcomCamGamut, uint32_t, uint32_t, int16_t out[9]) {
    if (!out) return;
    memset(out, 0, 9 * sizeof(int16_t));
    out[0] = 8192; out[4] = 8192; out[8] = 8192;
}
void qcom_cam_isp_interp_ccm_q12(QcomCamSensorId, uint32_t, int16_t out[9]) {
    if (!out) return;
    memset(out, 0, 9 * sizeof(int16_t));
    out[0] = 4096; out[4] = 4096; out[8] = 4096;
}
void qcom_cam_isp_tone_curve(QcomCamSensorId, uint32_t, uint32_t, uint16_t out[65]) {
    if (!out) return;
    for (uint32_t i = 0; i < 65u; i++) out[i] = static_cast<uint16_t>(i * 64u);
}
void qcom_cam_isp_gamma_knots(QcomCamSensorId, QcomCamTransfer, uint32_t, uint16_t out[257]) {
    if (!out) return;
    for (uint32_t i = 0; i < 257u; i++) out[i] = static_cast<uint16_t>(i * 4u > 1023u ? 1023u : i * 4u);
}
uint32_t qcom_cam_chromatix_ev_bias_mult_q10(int32_t) { return 1024u; }

} // extern "C"
