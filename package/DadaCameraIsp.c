/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * DadaCameraIsp.c - 100% integer (-mgeneral-regs-only safe) GRBG RAW10 -> NV12 ISP
 * with Black-Level Subtraction, Grey-World AWB, sRGB Gamma LUT, and Auto-Exposure.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "DadaCameraIsp.h"

/* sRGB gamma LUT: maps 8-bit linear [0..255] -> 8-bit sRGB [0..255] */
static const uint8_t kSrgbLut[256] = {
	  0,  13,  22,  28,  34,  38,  42,  46,  50,  53,  56,  59,  61,  64,  66,  69,
	 71,  73,  75,  77,  79,  81,  83,  85,  86,  88,  90,  92,  93,  95,  96,  98,
	 99, 101, 102, 104, 105, 106, 108, 109, 110, 112, 113, 114, 115, 117, 118, 119,
	120, 121, 122, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136,
	137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 148, 149, 150, 151,
	152, 153, 154, 155, 155, 156, 157, 158, 159, 159, 160, 161, 162, 163, 163, 164,
	165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 173, 173, 174, 175, 175, 176,
	177, 178, 178, 179, 180, 180, 181, 182, 182, 183, 184, 185, 185, 186, 187, 187,
	188, 189, 189, 190, 190, 191, 192, 192, 193, 194, 194, 195, 196, 196, 197, 197,
	198, 199, 199, 200, 200, 201, 202, 202, 203, 203, 204, 205, 205, 206, 206, 207,
	208, 208, 209, 209, 210, 210, 211, 212, 212, 213, 213, 214, 214, 215, 215, 216,
	216, 217, 218, 218, 219, 219, 220, 220, 221, 221, 222, 222, 223, 223, 224, 224,
	225, 226, 226, 227, 227, 228, 228, 229, 229, 230, 230, 231, 231, 232, 232, 233,
	233, 234, 234, 235, 235, 236, 236, 237, 237, 238, 238, 238, 239, 239, 240, 240,
	241, 241, 242, 242, 243, 243, 244, 244, 245, 245, 246, 246, 246, 247, 247, 248,
	248, 249, 249, 250, 250, 251, 251, 251, 252, 252, 253, 253, 254, 254, 255, 255
};

static inline uint32_t clamp_u32(int32_t v, uint32_t lo, uint32_t hi) {
	if (v < (int32_t)lo) return lo;
	if (v > (int32_t)hi) return hi;
	return (uint32_t)v;
}

/* Read 2 adjacent MIPI RAW10 pixels at even x (4 pixels packed in 5 bytes) */
static inline void read_raw10_pair(const uint8_t *row, uint32_t x_even, uint32_t *p0, uint32_t *p1) {
	uint32_t grp = (x_even >> 2) * 5u;
	uint32_t sub = x_even & 2u; /* 0 or 2 */
	uint8_t lsb = row[grp + 4u];
	if (sub == 0u) {
		*p0 = ((uint32_t)row[grp + 0u] << 2) | (lsb & 3u);
		*p1 = ((uint32_t)row[grp + 1u] << 2) | ((lsb >> 2) & 3u);
	} else {
		*p0 = ((uint32_t)row[grp + 2u] << 2) | ((lsb >> 4) & 3u);
		*p1 = ((uint32_t)row[grp + 3u] << 2) | ((lsb >> 6) & 3u);
	}
}

void dada_isp_init(DadaIspState *st) {
	if (!st) return;
	st->r_gain_q8 = 384u;  /* ~1.5x daylight R gain */
	st->b_gain_q8 = 416u;  /* ~1.625x daylight B gain */
	st->exposure_lines = 1200u;
	st->gain_q8 = 512u;
	st->avg_luma10 = 180u;
	st->sharpness = 0u;
	st->frame_count = 0u;
}

void dada_isp_raw10_to_nv12_sg(
    DadaIspState *st,
    const uint8_t *raw,
    uint32_t src_w, uint32_t src_h, uint32_t src_stride,
    DadaSurfWriteFn write_fn, void *write_ctx,
    uint64_t y_base, uint32_t y_stride,
    uint64_t uv_base, uint32_t uv_stride,
    uint32_t dst_w, uint32_t dst_h,
    bool video_range)
{
	if (!raw || !write_fn || dst_w < 2u || dst_h < 2u || dst_w > 4096u) return;

	uint32_t r_gain = st ? st->r_gain_q8 : 384u;
	uint32_t b_gain = st ? st->b_gain_q8 : 416u;

	uint64_t sum_r = 0, sum_g = 0, sum_b = 0;
	uint64_t sharp_sum = 0;
	uint32_t stat_n = 0;

	/* Row staging buffers */
	static uint8_t y_row0[4096];
	static uint8_t y_row1[4096];
	static uint8_t uv_row[4096];

	const uint32_t black = 64u;
	const uint32_t y_lo = video_range ? 16u : 0u;
	const uint32_t y_hi = video_range ? 235u : 255u;

	for (uint32_t dy = 0; dy < dst_h; dy += 2u) {
		uint32_t sy0 = ((dy * src_h) / dst_h) & ~1u;
		uint32_t sy1 = (((dy + 1u) * src_h) / dst_h) & ~1u;
		if (sy0 + 1u >= src_h) sy0 = src_h - 2u;
		if (sy1 + 1u >= src_h) sy1 = src_h - 2u;

		const uint8_t *r0_even = raw + (size_t)sy0 * src_stride;
		const uint8_t *r0_odd  = r0_even + src_stride;
		const uint8_t *r1_even = raw + (size_t)sy1 * src_stride;
		const uint8_t *r1_odd  = r1_even + src_stride;

		bool in_center_y = (dy >= (dst_h >> 2) && dy < dst_h - (dst_h >> 2));
		bool collect_stats = in_center_y && ((dy & 15u) == 0u);
		bool collect_sharp = in_center_y && ((dy & 7u) == 0u);
		int32_t prev_y = -1;

		for (uint32_t dx = 0; dx < dst_w; dx += 2u) {
			uint32_t sx0 = ((dx * src_w) / dst_w) & ~1u;
			uint32_t sx1 = (((dx + 1u) * src_w) / dst_w) & ~1u;
			if (sx0 + 1u >= src_w) sx0 = src_w - 2u;
			if (sx1 + 1u >= src_w) sx1 = src_w - 2u;

			/* Xiaomi 15 OVX9100 Mode 24 effective Bayer phase is BGGR:
			 *   even row: B, Gb
			 *   odd  row: Gr, R */
			uint32_t b, gb, gr, r;
			read_raw10_pair(r0_even, sx0, &b, &gb);
			read_raw10_pair(r0_odd,  sx0, &gr, &r);
			uint32_t g = (gr + gb) >> 1;
			r = (r > black) ? (r - black) : 0u;
			g = (g > black) ? (g - black) : 0u;
			b = (b > black) ? (b - black) : 0u;

			if (collect_stats && ((dx & 15u) == 0u)) {
				sum_r += r; sum_g += g; sum_b += b; stat_n++;
			}

			/* White balance + scale 960 -> 255 + sRGB gamma */
			uint32_t rr = clamp_u32((int32_t)((r * r_gain) >> 10), 0u, 255u);
			uint32_t gg = clamp_u32((int32_t)((g * 256u)   >> 10), 0u, 255u);
			uint32_t bb = clamp_u32((int32_t)((b * b_gain) >> 10), 0u, 255u);
			uint32_t R = kSrgbLut[rr], G = kSrgbLut[gg], B = kSrgbLut[bb];

			/* BT.601 Y, Cb, Cr */
			int32_t y00 = (77 * (int32_t)R + 150 * (int32_t)G + 29 * (int32_t)B) >> 8;
			int32_t cb  = ((-43 * (int32_t)R - 85 * (int32_t)G + 128 * (int32_t)B) >> 8) + 128;
			int32_t cr  = ((128 * (int32_t)R - 107 * (int32_t)G - 21 * (int32_t)B) >> 8) + 128;
			if (video_range) y00 = 16 + ((y00 * 219) >> 8);
			y_row0[dx] = (uint8_t)clamp_u32(y00, y_lo, y_hi);
			uv_row[dx]      = (uint8_t)clamp_u32(cb, 16u, 240u);
			uv_row[dx + 1u] = (uint8_t)clamp_u32(cr, 16u, 240u);

			if (collect_sharp && dx >= (dst_w >> 2) && dx < dst_w - (dst_w >> 2)) {
				if (prev_y >= 0) {
					int32_t diff = y00 - prev_y;
					sharp_sum += (uint64_t)(diff < 0 ? -diff : diff);
				}
				prev_y = y00;
			}

			/* Crisp luma for remaining 3 pixels of 2x2 block using actual Green channels (BGGR: p1 on even=Gb, p0 on odd=Gr) */
			uint32_t p0, p1;
			read_raw10_pair(r0_even, sx1, &p0, &p1);
			uint32_t g01 = (p1 > black) ? (p1 - black) : 0u;
			uint32_t y01 = kSrgbLut[clamp_u32((int32_t)(g01 >> 2), 0u, 255u)];
			if (video_range) y01 = 16u + ((y01 * 219u) >> 8);
			y_row0[dx + 1u] = (uint8_t)clamp_u32((int32_t)y01, y_lo, y_hi);

			read_raw10_pair(r1_odd, sx0, &p0, &p1);
			uint32_t g10 = (p0 > black) ? (p0 - black) : 0u;
			uint32_t y10 = kSrgbLut[clamp_u32((int32_t)(g10 >> 2), 0u, 255u)];
			if (video_range) y10 = 16u + ((y10 * 219u) >> 8);
			y_row1[dx] = (uint8_t)clamp_u32((int32_t)y10, y_lo, y_hi);

			read_raw10_pair(r1_even, sx1, &p0, &p1);
			uint32_t g11 = (p1 > black) ? (p1 - black) : 0u;
			uint32_t y11 = kSrgbLut[clamp_u32((int32_t)(g11 >> 2), 0u, 255u)];
			if (video_range) y11 = 16u + ((y11 * 219u) >> 8);
			y_row1[dx + 1u] = (uint8_t)clamp_u32((int32_t)y11, y_lo, y_hi);
		}

		write_fn(write_ctx, y_base + (uint64_t)dy * y_stride, y_row0, dst_w);
		if (dy + 1u < dst_h) {
			write_fn(write_ctx, y_base + (uint64_t)(dy + 1u) * y_stride, y_row1, dst_w);
		}
		write_fn(write_ctx, uv_base + (uint64_t)(dy >> 1) * uv_stride, uv_row, dst_w);
	}

	if (st && stat_n > 16u) {
		uint32_t mr = (uint32_t)(sum_r / stat_n);
		uint32_t mg = (uint32_t)(sum_g / stat_n);
		uint32_t mb = (uint32_t)(sum_b / stat_n);
		st->avg_luma10 = mg;
		st->sharpness = (uint32_t)(sharp_sum > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : sharp_sum);
		st->frame_count++;

		/* Smooth Grey-World AWB */
		if (mr > 8u && mg > 8u && mb > 8u) {
			uint32_t target_r = clamp_u32((int32_t)((mg * 256u) / mr), 220u, 640u);
			uint32_t target_b = clamp_u32((int32_t)((mg * 256u) / mb), 220u, 640u);
			st->r_gain_q8 = (st->r_gain_q8 * 7u + target_r) >> 3;
			st->b_gain_q8 = (st->b_gain_q8 * 7u + target_b) >> 3;
		}

		/* Simple smooth Auto-Exposure targeting mg ~= 180 (10-bit linear) */
		if (mg < 140u || mg > 230u) {
			uint32_t cur_ev = st->exposure_lines * (st->gain_q8 >> 4);
			uint32_t denom = mg > 4u ? mg : 4u;
			uint32_t want_ev = (cur_ev * 180u) / denom;
			/* Damped 50% step to prevent oscillation */
			uint32_t next_ev = (cur_ev + want_ev) >> 1;
			if (next_ev < 64u) next_ev = 64u;
			if (next_ev > 2700u * 256u) next_ev = 2700u * 256u;
			if (next_ev <= 2700u * 16u) {
				st->gain_q8 = 256u;
				st->exposure_lines = clamp_u32((int32_t)(next_ev / 16u), 4u, 2700u);
			} else {
				st->exposure_lines = 2700u;
				st->gain_q8 = clamp_u32((int32_t)((next_ev / 2700u) << 4), 256u, 4096u);
			}
		}
	}
}
