// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fast integer GRBG RAW10 -> NV12 ISP + Grey-World AWB + Auto-Exposure for Xiaomi 15 OVX9100.
#ifndef DADA_CAMERA_ISP_H
#define DADA_CAMERA_ISP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DadaIspState {
    uint32_t r_gain_q8;
    uint32_t b_gain_q8;
    uint32_t exposure_lines;
    uint32_t gain_q8;
    uint32_t avg_luma10;
    uint32_t sharpness;
    uint32_t frame_count;
} DadaIspState;

/* Callback to write one contiguous scanline of `len` bytes at `offset` within an IOSurface. */
typedef void (*DadaSurfWriteFn)(void *ctx, uint64_t offset, const uint8_t *src, uint32_t len);

void dada_isp_init(DadaIspState *st);

/*
 * Convert MIPI RAW10 GRBG (src_w x src_h, src_stride) into NV12 ('420f' or '420v')
 * written via `write_fn` at byte offsets `y_base + y * y_stride` and `uv_base + (y/2) * uv_stride`.
 * Updates AWB gains and returns recommended next (exposure_lines, gain_q8) in *st.
 */
void dada_isp_raw10_to_nv12_sg(
    DadaIspState *st,
    const uint8_t *raw,
    uint32_t src_w, uint32_t src_h, uint32_t src_stride,
    DadaSurfWriteFn write_fn, void *write_ctx,
    uint64_t y_base, uint32_t y_stride,
    uint64_t uv_base, uint32_t uv_stride,
    uint32_t dst_w, uint32_t dst_h,
    bool video_range);

#ifdef __cplusplus
}
#endif

#endif /* DADA_CAMERA_ISP_H */
