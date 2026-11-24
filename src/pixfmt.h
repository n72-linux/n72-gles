/* SPDX-License-Identifier: MIT */
/* n72-gles: hardware texture pixel formats <-> RGBA8 (R in the low byte of the uint32). */
#ifndef PIXFMT_H
#define PIXFMT_H

#include <stdint.h>
#include "gl_context.h"

static inline int pixfmt_is_pvrtc(enum be_texfmt f)
{
	return f == BE_TEX_PVRTC2 || f == BE_TEX_PVRTC4;
}

/*
 * PVRTC level size in bytes (IMG_texture_compression_pvrtc): 64-bit blocks,
 * at least 2x2 blocks (32 bytes) per level.
 */
static inline uint32_t pvrtc_level_bytes(enum be_texfmt f, int w, int h)
{
	uint32_t bw = f == BE_TEX_PVRTC2 ? (uint32_t)w >> 3 : (uint32_t)w >> 2;
	uint32_t bh = (uint32_t)h >> 2;

	if (bw < 2)
		bw = 2;
	if (bh < 2)
		bh = 2;
	return bw * bh * 8u;
}

static inline int pixfmt_bpp(enum be_texfmt f)
{
	switch (f) {
	case BE_TEX_ARGB8888: return 4;
	case BE_TEX_A8: case BE_TEX_L8: return 1;
	default: return 2;
	}
}

/* read one texel as 0xAABBGGRR (abgr: R low) */
static inline uint32_t pixfmt_read(enum be_texfmt f, const void *p)
{
	uint32_t v;

	switch (f) {
	case BE_TEX_ARGB8888:
		v = *(const uint32_t *)p;	/* 0xAARRGGBB */
		return (v & 0xff00ff00u) | (v & 0xff) << 16 | (v >> 16 & 0xff);
	case BE_TEX_RGB565: {
		uint32_t s = *(const uint16_t *)p, r = s >> 11, g = s >> 5 & 63, b = s & 31;

		return 0xff000000u | (b << 3 | b >> 2) << 16 | (g << 2 | g >> 4) << 8 | (r << 3 | r >> 2);
	}
	case BE_TEX_ARGB4444: {
		uint32_t s = *(const uint16_t *)p, a = s >> 12, r = s >> 8 & 15, g = s >> 4 & 15, b = s & 15;

		return (a * 17) << 24 | (b * 17) << 16 | (g * 17) << 8 | (r * 17);
	}
	case BE_TEX_ARGB1555: {
		uint32_t s = *(const uint16_t *)p, a = s >> 15, r = s >> 10 & 31, g = s >> 5 & 31, b = s & 31;

		return (a ? 0xffu : 0) << 24 | (b << 3 | b >> 2) << 16 | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2);
	}
	case BE_TEX_A8:
		return (uint32_t)*(const uint8_t *)p << 24 | 0xffffffu;
	case BE_TEX_L8: {
		uint32_t l = *(const uint8_t *)p;

		return 0xff000000u | l << 16 | l << 8 | l;
	}
	case BE_TEX_LA88: {
		uint32_t s = *(const uint16_t *)p, l = s & 0xff, a = s >> 8;

		return a << 24 | l << 16 | l << 8 | l;
	}
	case BE_TEX_PVRTC2:
	case BE_TEX_PVRTC4:
		return 0;
	}
	return 0;
}

/* write one texel from 0xAABBGGRR */
static inline void pixfmt_write(enum be_texfmt f, void *p, uint32_t abgr)
{
	uint32_t r = abgr & 0xff, g = abgr >> 8 & 0xff, b = abgr >> 16 & 0xff, a = abgr >> 24;

	switch (f) {
	case BE_TEX_ARGB8888: *(uint32_t *)p = a << 24 | r << 16 | g << 8 | b; break;
	case BE_TEX_RGB565: *(uint16_t *)p = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3); break;
	case BE_TEX_ARGB4444: *(uint16_t *)p = (uint16_t)((a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4); break;
	case BE_TEX_ARGB1555: *(uint16_t *)p = (uint16_t)((a >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3); break;
	case BE_TEX_A8: *(uint8_t *)p = (uint8_t)a; break;
	case BE_TEX_L8: *(uint8_t *)p = (uint8_t)r; break;
	case BE_TEX_LA88: *(uint16_t *)p = (uint16_t)(a << 8 | r); break;
	case BE_TEX_PVRTC2:
	case BE_TEX_PVRTC4:
		break;
	}
}

/*
 * Twiddled (Morton) index of (x, y) in a 2^lw x 2^lh texture: y in the even
 * bits, x in the odd bits, the longer side's remaining bits contiguous.
 */
static inline uint32_t pixfmt_twiddle(uint32_t x, uint32_t y, int lw, int lh)
{
	uint32_t out = 0, bit = 1;
	int shift = 0;

	while (lw || lh) {
		int got_y = 0;

		if (lh) {
			out |= (y & bit) << shift;
			lh--;
			got_y = 1;
		}
		if (lw) {
			out |= (x & bit) << (shift + got_y);
			lw--;
			shift += 1;
		}
		shift += got_y - 1;
		bit <<= 1;
	}
	return out;
}

#endif
