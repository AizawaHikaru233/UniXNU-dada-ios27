// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) OVX9100 rear wide RAW10 DMA streaming engine.
#ifndef DADA_CAMERA_ENGINE_H
#define DADA_CAMERA_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <mach/vm_types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DADA_CAM_WIDTH   2560u
#define DADA_CAM_HEIGHT  1920u
#define DADA_CAM_STRIDE  3200u
#define DADA_CAM_BYTES   (DADA_CAM_STRIDE * DADA_CAM_HEIGHT) /* 6,144,000 B */

/* Low-level sensor hooks provided by DadaCamera.c */
bool dada_ovx9100_power_up_and_init(bool ofilm);
bool dada_ovx9100_stream_on(void);
bool dada_ovx9100_stream_off(void);
bool dada_ovx9100_write8(uint16_t reg, uint8_t val);
bool dada_ak7316_set_pos(uint32_t pos);
void dada_ovx9100_power_down(void);

/* Platform / DMA helpers provided by DadaCameraShim.cpp */
bool dada_cam_alloc_dma(size_t bytes, vm_offset_t *out_va, uint64_t *out_pa, void **out_handle);
void dada_cam_free_dma(void *handle);
void dada_cam_flush_dcache(vm_offset_t va, size_t bytes);
uint64_t dada_cam_now_us(void);

/* Streaming engine provided by DadaCameraStream.c */
bool dada_cam_stream_start(void);
bool dada_cam_stream_grab(const uint8_t **out_raw, uint32_t *out_seq, uint64_t *out_ts_us);
void dada_cam_stream_stop(void);
bool dada_cam_stream_is_running(void);
bool dada_cam_set_exposure(uint32_t exposure_lines, uint32_t gain_q8);

/* Self-test invoked when dadacam=5 */
void dada_cam_probe_stream_test(void);

#ifdef __cplusplus
}
#endif

#endif /* DADA_CAMERA_ENGINE_H */
