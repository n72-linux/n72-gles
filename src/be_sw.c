/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: software backend. A small rasteriser that draws what the MBX
 * backend would draw from the same be_vertex stream (screen-space
 * triangles with linearly interpolated attributes, like the TA's
 * passthrough path), into an ARGB8888 target with a float depth buffer.
 * Used by the host tests and the host builds of the demos.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "gl_context.h"
#include "pixfmt.h"

struct sw_backend {
	struct backend b;
	struct be_state st;
	uint32_t *color;
	float *depth;
	uint8_t *stencil;
	int w, h, stride;	/* stride in pixels */
};

/* ------------------------------------------------------------ textures */

static int sw_level_stride(const struct gl_texture *t, int level)
{
	int w = t->sw >> level;

	return w < 16 ? 16 : w;
}

static uint32_t sw_tex_index(const struct gl_texture *t, int level, int x, int y)
{
	return (uint32_t)y * sw_level_stride(t, level) + x;
}

static int sw_tex_alloc(struct backend *b, struct gl_texture *t)
{
	uint32_t off = 0;
	int pvrtc = pixfmt_is_pvrtc(t->fmt), i, ww, hh;

	(void)b;
	for (i = 0, ww = t->sw, hh = t->sh; i < t->levels; i++) {
		t->level_off[i] = off;
		if (pvrtc)
			off += pvrtc_level_bytes(t->fmt, ww, hh);
		else
			off += (uint32_t)(ww < 16 ? 16 : ww) * hh * pixfmt_bpp(t->fmt);
		ww = ww > 1 ? ww / 2 : 1;
		hh = hh > 1 ? hh / 2 : 1;
	}
	t->store_size = off;
	t->store = calloc(1, off);
	if (!t->store)
		return -1;
	t->twiddled = pvrtc;
	return 0;
}

static void sw_tex_free(struct backend *b, struct gl_texture *t)
{
	(void)b;
	free(t->store);
	t->store = NULL;
}

static void sw_tex_dirty(struct backend *b, struct gl_texture *t) { (void)b; (void)t; }

/* the MBX's 2D copy, in software (same layouts) */
static int sw_copy_to_tex(struct backend *b, const struct be_target *src, int sx, int sy, int w, int h,
			  struct gl_texture *t)
{
	uint32_t dstride = (uint32_t)(t->sw < 16 ? 16 : t->sw) * 4;
	int j;

	(void)b;
	if (!t->rt || !src->cpu)
		return -1;
	for (j = 0; j < h; j++)
		memcpy((uint8_t *)t->store + (size_t)j * dstride,
		       (const uint8_t *)src->cpu + (size_t)(sy + j) * src->stride + (size_t)sx * 4, (size_t)w * 4);
	return 0;
}

/* ------------------------------------------------------------- sampling */

static inline uint32_t fetch_texel(const struct gl_texture *t, int level, int x, int y)
{
	int w = t->sw >> level ? t->sw >> level : 1, h = t->sh >> level ? t->sh >> level : 1;
	const uint8_t *base = (const uint8_t *)t->store + t->level_off[level];

	if (t->wrap_s == GL_REPEAT)
		x &= w - 1;
	else
		x = x < 0 ? 0 : x >= w ? w - 1 : x;
	if (t->wrap_t == GL_REPEAT)
		y &= h - 1;
	else
		y = y < 0 ? 0 : y >= h ? h - 1 : y;
	if (pixfmt_is_pvrtc(t->fmt))
		return 0xff000000u;
	return pixfmt_read(t->fmt, base + (size_t)sw_tex_index(t, level, x, y) * pixfmt_bpp(t->fmt));
}

static inline uint32_t lerp_abgr(uint32_t a, uint32_t b, int t)	/* t in 0..256 */
{
	uint32_t rb = ((a & 0xff00ffu) * (256 - t) + (b & 0xff00ffu) * t) >> 8;
	uint32_t ga = (((a >> 8) & 0xff00ffu) * (256 - t) + ((b >> 8) & 0xff00ffu) * t) >> 8;

	return (rb & 0xff00ffu) | (ga & 0xff00ffu) << 8;
}

static uint32_t sample(const struct gl_texture *t, float u, float v, int linear)
{
	float fx = u * t->sw, fy = v * t->sh;

	if (!linear) {
		return fetch_texel(t, 0, (int)floorf(fx), (int)floorf(fy));
	} else {
		float x0f = floorf(fx - 0.5f), y0f = floorf(fy - 0.5f);
		int x0 = (int)x0f, y0 = (int)y0f;
		int tx = (int)((fx - 0.5f - x0f) * 256.f), ty = (int)((fy - 0.5f - y0f) * 256.f);
		uint32_t a = fetch_texel(t, 0, x0, y0), b = fetch_texel(t, 0, x0 + 1, y0);
		uint32_t c = fetch_texel(t, 0, x0, y0 + 1), d = fetch_texel(t, 0, x0 + 1, y0 + 1);

		return lerp_abgr(lerp_abgr(a, b, tx), lerp_abgr(c, d, tx), ty);
	}
}

/* texture combine argument in [0, 255] */
static inline int comb_arg(int ch, uint8_t src, uint8_t op, uint32_t prim, uint32_t prev,
			   uint32_t tex, uint32_t env, int cls)
{
	uint32_t v;
	int val, has_alpha = cls == BE_TEXCLASS_A || cls == BE_TEXCLASS_LA || cls == BE_TEXCLASS_RGBA;

	switch (src) {
	case 0: v = prim; break;
	case 1: v = prev; break;
	case 2: v = tex; break;
	default: v = env; break;
	}
	if (src == 2) {
		if (!has_alpha)
			v |= 0xff000000u;
		if (cls == BE_TEXCLASS_A)
			v &= 0xff000000u;
	}
	val = (op >= 2) ? (int)(v >> 24 & 0xffu) : (int)(v >> (ch * 8) & 0xffu);
	return (op & 1) ? 255 - val : val;
}

static uint32_t tex_combine(const struct gl_texture *t, const struct be_tex_combine *cb,
			    uint32_t env, int stage, uint32_t prim, uint32_t prev, uint32_t tex)
{
	uint32_t out = 0;
	int cls = t->texclass, i, dot3 = 0;
	uint8_t s_rgb[3], s_a[3];
	int rscale = 1 << cb->rgb_scale, ascale = 1 << cb->alpha_scale;

	for (i = 0; i < 3; i++) {
		s_rgb[i] = (!stage && cb->src_rgb[i] == 1) ? 0 : cb->src_rgb[i];
		s_a[i] = (!stage && cb->src_alpha[i] == 1) ? 0 : cb->src_alpha[i];
	}
	if (cb->rgb_op == 6 || cb->rgb_op == 7) {
		float dp = 0.f;
		int val;

		for (i = 0; i < 3; i++) {
			float a0 = comb_arg(i, s_rgb[0], cb->op_rgb[0], prim, prev, tex, env, cls) / 255.f;
			float a1 = comb_arg(i, s_rgb[1], cb->op_rgb[1], prim, prev, tex, env, cls) / 255.f;

			dp += (2.f * a0 - 1.f) * (2.f * a1 - 1.f);
		}
		dp *= (float)(1 << cb->rgb_scale);
		val = (int)(dp * 255.f + 0.5f);
		val = val < 0 ? 0 : val > 255 ? 255 : val;
		dot3 = val;
		if (cb->rgb_op == 7)
			return (uint32_t)dot3 * 0x01010101u;
		out = (uint32_t)dot3 | (uint32_t)dot3 << 8 | (uint32_t)dot3 << 16;
	} else {
		for (i = 0; i < 3; i++) {
			int a0 = comb_arg(i, s_rgb[0], cb->op_rgb[0], prim, prev, tex, env, cls);
			int a1 = comb_arg(i, s_rgb[1], cb->op_rgb[1], prim, prev, tex, env, cls);
			int a2 = comb_arg(i, s_rgb[2], cb->op_rgb[2], prim, prev, tex, env, cls);
			int r;

			switch (cb->rgb_op) {
			case 0: r = a0; break;					/* REPLACE */
			case 1: r = (a0 * a1 + 127) / 255; break;		/* MODULATE */
			case 2: r = a0 + a1; break;				/* ADD */
			case 3: r = a0 + a1 - 128; break;			/* ADD_SIGNED */
			case 4: r = (a0 * a2 + a1 * (255 - a2) + 127) / 255; break; /* INTERPOLATE */
			default: r = a0 - a1; break;				/* SUBTRACT */
			}
			r *= rscale;
			r = r < 0 ? 0 : r > 255 ? 255 : r;
			out |= (uint32_t)r << (i * 8);
		}
	}
	{
		int a0 = comb_arg(3, s_a[0], cb->op_alpha[0], prim, prev, tex, env, cls);
		int a1 = comb_arg(3, s_a[1], cb->op_alpha[1], prim, prev, tex, env, cls);
		int a2 = comb_arg(3, s_a[2], cb->op_alpha[2], prim, prev, tex, env, cls);
		int r;

		switch (cb->alpha_op) {
		case 0: r = a0; break;
		case 1: r = (a0 * a1 + 127) / 255; break;
		case 2: r = a0 + a1; break;
		case 3: r = a0 + a1 - 128; break;
		case 4: r = (a0 * a2 + a1 * (255 - a2) + 127) / 255; break;
		default: r = a0 - a1; break;
		}
		r *= ascale;
		r = r < 0 ? 0 : r > 255 ? 255 : r;
		out |= (uint32_t)r << 24;
	}
	return out;
}

/* texture environment on 0xAABBGGRR values */
static uint32_t tex_env(const struct gl_texture *t, uint8_t mode, const struct be_tex_combine *cb,
			uint32_t env, int stage, uint32_t prim, uint32_t frag, uint32_t tex)
{
	uint32_t out = 0;
	int i, cls = t->texclass;

	if (mode == 5)
		return tex_combine(t, cb, env, stage, prim, frag, tex);

	for (i = 0; i < 4; i++) {
		int sh = i * 8, cf = frag >> sh & 0xff, ct = tex >> sh & 0xff, ce = env >> sh & 0xff, r;
		int alpha = i == 3;
		int has_alpha = cls == BE_TEXCLASS_A || cls == BE_TEXCLASS_LA || cls == BE_TEXCLASS_RGBA;
		int has_rgb = cls != BE_TEXCLASS_A;

		switch (mode) {
		case 3:	/* REPLACE */
			r = alpha ? (has_alpha ? ct : cf) : (has_rgb ? ct : cf);
			break;
		case 1:	/* DECAL: rgb = cf*(1-at) + ct*at for RGBA, ct for RGB; alpha = cf */
			if (alpha) {
				r = cf;
			} else if (has_alpha) {
				int at = tex >> 24;

				r = (cf * (255 - at) + ct * at) / 255;
			} else {
				r = has_rgb ? ct : cf;
			}
			break;
		case 2:	/* BLEND: rgb = cf*(1-ct) + ce*ct; alpha = cf*at */
			if (alpha)
				r = has_alpha ? cf * ct / 255 : cf;
			else
				r = has_rgb ? (cf * (255 - ct) + ce * ct) / 255 : cf;
			break;
		case 4:	/* ADD: rgb = cf + ct; alpha = cf*at */
			if (alpha)
				r = has_alpha ? cf * ct / 255 : cf;
			else
				r = has_rgb ? (cf + ct > 255 ? 255 : cf + ct) : cf;
			break;
		default:	/* MODULATE */
			if (alpha)
				r = has_alpha ? cf * ct / 255 : cf;
			else
				r = has_rgb ? cf * ct / 255 : cf;
			break;
		}
		out |= (uint32_t)r << sh;
	}
	return out;
}

/* ------------------------------------------------------------- blending */

static inline int blend_factor_val(int code, int ch, int src, int dst, int sa, int da)
{
	switch (code) {
	case 0: return 0;
	case 1: return 255;
	case 2: return ch == 3 ? sa : src;			/* SRC_COLOR (dst factor) */
	case 3: return 255 - (ch == 3 ? sa : src);
	case 4: return sa;
	case 5: return 255 - sa;
	case 6: return da;
	case 7: return 255 - da;
	case 8: return ch == 3 ? da : dst;			/* DST_COLOR (src factor) */
	case 9: return 255 - (ch == 3 ? da : dst);
	case 10: return ch == 3 ? 255 : (sa < 255 - da ? sa : 255 - da);	/* SRC_ALPHA_SATURATE */
	default: return 255;
	}
}

static uint32_t blend(const struct be_state *s, uint32_t src, uint32_t dst)
{
	uint32_t out = 0;
	int i, sa = src >> 24, da = dst >> 24;

	for (i = 0; i < 4; i++) {
		int sh = i * 8, cs = src >> sh & 0xff, cd = dst >> sh & 0xff;
		int fs = blend_factor_val(s->blend_src, i, cs, cd, sa, da);
		int fd = blend_factor_val(s->blend_dst, i, cs, cd, sa, da);
		int r = (cs * fs + cd * fd + 127) / 255;

		out |= (uint32_t)(r > 255 ? 255 : r) << sh;
	}
	return out;
}

static uint32_t sw_logic_op(uint8_t op, uint32_t src, uint32_t dst)
{
	switch (op & 15u) {
	case 0:  return 0u;
	case 1:  return src & dst;
	case 2:  return src & ~dst;
	case 3:  return src;
	case 4:  return ~src & dst;
	case 5:  return dst;
	case 6:  return src ^ dst;
	case 7:  return src | dst;
	case 8:  return ~(src | dst);
	case 9:  return ~(src ^ dst);
	case 10: return ~dst;
	case 11: return src | ~dst;
	case 12: return ~src;
	case 13: return ~src | dst;
	case 14: return ~(src & dst);
	default: return 0xffffffffu;
	}
}

static uint32_t sw_argb_mask(uint8_t dis)
{
	return ~(((dis & 8u) ? 0xff000000u : 0u) | ((dis & 1u) ? 0x00ff0000u : 0u) |
		 ((dis & 2u) ? 0x0000ff00u : 0u) | ((dis & 4u) ? 0x000000ffu : 0u));
}

static int depth_pass(int func, float z, float d)
{
	switch (func) {
	case 0: return 0;
	case 1: return z < d;
	case 2: return z == d;
	case 3: return z <= d;
	case 4: return z > d;
	case 5: return z != d;
	case 6: return z >= d;
	default: return 1;
	}
}

/* ----------------------------------------------------------- rasterise */

struct frag_attr { float z, r, g, b, a, u, v, u1, v1; };

static uint8_t stencil_apply_op(int op, uint8_t s, uint8_t ref)
{
	switch (op) {
	case 0: return s;				/* KEEP */
	case 1: return 0;				/* ZERO */
	case 2: return ref;				/* REPLACE */
	case 3: return s < 255 ? (uint8_t)(s + 1) : 255;/* INCR */
	case 4: return s > 0 ? (uint8_t)(s - 1) : 0;	/* DECR */
	case 5: return (uint8_t)~s;			/* INVERT */
	case 6: return (uint8_t)(s + 1);		/* INCR_WRAP */
	case 7: return (uint8_t)(s - 1);		/* DECR_WRAP */
	default: return s;
	}
}

static int stencil_pass(int func, uint8_t ref, uint8_t val, uint8_t mask)
{
	uint8_t a = ref & mask, b = val & mask;

	switch (func) {
	case 0: return 0;
	case 1: return a < b;
	case 2: return a == b;
	case 3: return a <= b;
	case 4: return a > b;
	case 5: return a != b;
	case 6: return a >= b;
	default: return 1;
	}
}

static void shade_pixel(struct sw_backend *s, int x, int y, const struct frag_attr *f)
{
	const struct be_state *st = &s->st;
	uint32_t *px = s->color + (size_t)y * s->stride + x, col, prim, argb;
	float *dp = s->depth ? s->depth + (size_t)y * s->w + x : NULL;
	uint8_t *sp = s->stencil ? s->stencil + (size_t)y * s->w + x : NULL;

	if (st->scissor_w > 0 && (x < st->scissor_x || x >= st->scissor_x + st->scissor_w ||
				  y < st->scissor_y || y >= st->scissor_y + st->scissor_h))
		return;
	col = prim = pack_abgr(f->r, f->g, f->b, f->a);
	if ((st->flags & BE_TEXTURE) && st->tex) {
		int linear = st->tex->mag_filter == GL_LINEAR;

		col = tex_env(st->tex, st->tex_env, &st->combine[0], st->env_color, 0, prim, col,
			      sample(st->tex, f->u, f->v, linear));
		if ((st->flags & BE_TEXTURE1) && st->tex1) {
			int linear1 = st->tex1->mag_filter == GL_LINEAR;

			col = tex_env(st->tex1, st->tex1_env, &st->combine[1], st->env_color1, 1, prim, col,
				      sample(st->tex1, f->u1, f->v1, linear1));
		}
	}
	if (st->flags & BE_ALPHA_TEST) {
		int a = col >> 24, ref = st->alpha_ref;

		if (!depth_pass(st->alpha_func, (float)a, (float)ref))
			return;
	}
	if (sp && (st->flags & BE_STENCIL)) {
		uint8_t old = *sp, wmask = st->stencil_writemask, nv;

		if (!stencil_pass(st->stencil_func, st->stencil_ref, old, st->stencil_val_mask)) {
			nv = stencil_apply_op(st->stencil_fail, old, st->stencil_ref);
			*sp = (uint8_t)((old & ~wmask) | (nv & wmask));
			return;
		}
		if (dp && (st->flags & BE_DEPTH_TEST) && !depth_pass(st->depth_func, f->z, *dp)) {
			nv = stencil_apply_op(st->stencil_zfail, old, st->stencil_ref);
			*sp = (uint8_t)((old & ~wmask) | (nv & wmask));
			return;
		}
		nv = stencil_apply_op(st->stencil_zpass, old, st->stencil_ref);
		*sp = (uint8_t)((old & ~wmask) | (nv & wmask));
	} else if (dp && (st->flags & BE_DEPTH_TEST) && !depth_pass(st->depth_func, f->z, *dp)) {
		return;
	}
	if (dp && (st->flags & BE_DEPTH_WRITE))
		*dp = f->z;
	if (!(st->flags & BE_COLOR_WRITE))
		return;
	if (st->flags & (BE_LOGIC_OP | BE_BLEND)) {
		uint32_t d = *px, dabgr = (d & 0xff00ff00u) | (d & 0xff) << 16 | (d >> 16 & 0xff);

		col = (st->flags & BE_LOGIC_OP) ? sw_logic_op(st->logic_op, col, dabgr) : blend(st, col, dabgr);
	}
	argb = (col & 0xff00ff00u) | (col & 0xff) << 16 | (col >> 16 & 0xff);
	{
		uint32_t wmask = sw_argb_mask(st->color_disable);

		*px = wmask == 0xffffffffu ? argb : ((*px & ~wmask) | (argb & wmask));
	}
}

static inline float edge(float ax, float ay, float bx, float by, float px, float py)
{
	return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static void unpack(const struct be_vertex *v, struct frag_attr *a)
{
	a->z = v->z;
	a->r = (v->abgr & 0xff) / 255.f;
	a->g = (v->abgr >> 8 & 0xff) / 255.f;
	a->b = (v->abgr >> 16 & 0xff) / 255.f;
	a->a = (v->abgr >> 24) / 255.f;
	a->u = v->u;
	a->v = v->v;
	a->u1 = v->u1;
	a->v1 = v->v1;
}

static void raster_tri(struct sw_backend *s, const struct be_vertex *v0, const struct be_vertex *v1,
		       const struct be_vertex *v2)
{
	float area = edge(v0->x, v0->y, v1->x, v1->y, v2->x, v2->y);
	float minx, maxx, miny, maxy;
	int x0, x1, y0, y1, x, y;
	struct frag_attr a0, a1, a2;

	if (area == 0.f)
		return;
	if (area < 0.f) {	/* make it counter-clockwise in y-down space for the edge functions */
		const struct be_vertex *t = v1; v1 = v2; v2 = t;
		area = -area;
	}
	minx = fminf(v0->x, fminf(v1->x, v2->x)); maxx = fmaxf(v0->x, fmaxf(v1->x, v2->x));
	miny = fminf(v0->y, fminf(v1->y, v2->y)); maxy = fmaxf(v0->y, fmaxf(v1->y, v2->y));
	x0 = (int)floorf(minx); x1 = (int)ceilf(maxx);
	y0 = (int)floorf(miny); y1 = (int)ceilf(maxy);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > s->w) x1 = s->w;
	if (y1 > s->h) y1 = s->h;
	unpack(v0, &a0); unpack(v1, &a1); unpack(v2, &a2);
	for (y = y0; y < y1; y++) {
		float py = y + 0.5f;

		for (x = x0; x < x1; x++) {
			float px = x + 0.5f;
			float w0 = edge(v1->x, v1->y, v2->x, v2->y, px, py);
			float w1 = edge(v2->x, v2->y, v0->x, v0->y, px, py);
			float w2 = edge(v0->x, v0->y, v1->x, v1->y, px, py);
			struct frag_attr f;

			/* top-left rule approximated: strict inside or on an edge with positive sign */
			if (w0 < 0.f || w1 < 0.f || w2 < 0.f)
				continue;
			if ((w0 == 0.f && (v2->y - v1->y) >= 0.f && !((v2->y == v1->y) && v2->x < v1->x)) ||
			    (w1 == 0.f && (v0->y - v2->y) >= 0.f && !((v0->y == v2->y) && v0->x < v2->x)) ||
			    (w2 == 0.f && (v1->y - v0->y) >= 0.f && !((v1->y == v0->y) && v1->x < v0->x)))
				continue;
			w0 /= area; w1 /= area; w2 /= area;
#define I(f) (a0.f * w0 + a1.f * w1 + a2.f * w2)
			f.z = I(z); f.r = I(r); f.g = I(g); f.b = I(b); f.a = I(a);
			f.u = I(u); f.v = I(v); f.u1 = I(u1); f.v1 = I(v1);
#undef I
			shade_pixel(s, x, y, &f);
		}
	}
}

/* ------------------------------------------------------------- frames */

static void sw_begin(struct backend *b, struct be_target *t)
{
	struct sw_backend *s = (struct sw_backend *)b;

	b->target = t;
	b->frame_open = 1;
	s->color = t->cpu;
	s->depth = t->depth_cpu;
	s->stencil = t->stencil_cpu;
	s->w = t->width;
	s->h = t->height;
	s->stride = t->stride / 4;
}

static void sw_clear(struct backend *b, uint32_t mask, uint32_t abgr, float depth, int x, int y, int w, int h)
{
	struct sw_backend *s = (struct sw_backend *)b;
	uint32_t argb = (abgr & 0xff00ff00u) | (abgr & 0xff) << 16 | (abgr >> 16 & 0xff);
	uint8_t s_val = b->clear_stencil & b->clear_stencil_mask, s_nmask = (uint8_t)~b->clear_stencil_mask;
	int i, j;

	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > s->w) w = s->w - x;
	if (y + h > s->h) h = s->h - y;
	for (j = 0; j < h; j++) {
		if (mask & GL_COLOR_BUFFER_BIT) {
			uint32_t *row = s->color + (size_t)(y + j) * s->stride + x;
			uint32_t wmask = (mask & BE_CLEAR_MASKED) ? sw_argb_mask((uint8_t)(~b->clear_color_mask & 0xfu))
								 : 0xffffffffu;

			if (wmask == 0xffffffffu) {
				for (i = 0; i < w; i++)
					row[i] = argb;
			} else if (wmask) {
				for (i = 0; i < w; i++)
					row[i] = (row[i] & ~wmask) | (argb & wmask);
			}
		}
		if ((mask & GL_DEPTH_BUFFER_BIT) && s->depth) {
			float *row = s->depth + (size_t)(y + j) * s->w + x;

			for (i = 0; i < w; i++)
				row[i] = depth;
		}
		if ((mask & GL_STENCIL_BUFFER_BIT) && s->stencil) {
			uint8_t *row = s->stencil + (size_t)(y + j) * s->w + x;

			for (i = 0; i < w; i++)
				row[i] = (uint8_t)((row[i] & s_nmask) | s_val);
		}
	}
}

static void sw_state(struct backend *b, const struct be_state *st)
{
	((struct sw_backend *)b)->st = *st;
}

static void sw_line_quad(struct sw_backend *s, const struct be_vertex *a, const struct be_vertex *b, float width)
{
	float dx = b->x - a->x, dy = b->y - a->y, len = sqrtf(dx * dx + dy * dy);
	float hw = (width > 1.f ? width : 1.f) * 0.5f, nx, ny;
	struct be_vertex q[4];

	if (len == 0.f)
		return;
	nx = -dy / len * hw;
	ny = dx / len * hw;
	q[0] = *a; q[0].x += nx; q[0].y += ny;
	q[1] = *a; q[1].x -= nx; q[1].y -= ny;
	q[2] = *b; q[2].x += nx; q[2].y += ny;
	q[3] = *b; q[3].x -= nx; q[3].y -= ny;
	raster_tri(s, &q[0], &q[1], &q[2]);
	raster_tri(s, &q[1], &q[3], &q[2]);
}

static void sw_draw(struct backend *b, enum be_prim prim, const struct be_vertex *v, int n, float size)
{
	struct sw_backend *s = (struct sw_backend *)b;
	int i;

	switch (prim) {
	case BE_TRIANGLES:
		for (i = 0; i + 2 < n; i += 3)
			raster_tri(s, &v[i], &v[i + 1], &v[i + 2]);
		b->stat_tris += n / 3;
		break;
	case BE_LINES:
		for (i = 0; i + 1 < n; i += 2)
			sw_line_quad(s, &v[i], &v[i + 1], size);
		break;
	case BE_LINE_STRIP:
		for (i = 0; i + 1 < n; i++)
			sw_line_quad(s, &v[i], &v[i + 1], size);
		break;
	case BE_POINTS: {
		float h = (size > 1.f ? size : 1.f) * 0.5f;

		for (i = 0; i < n; i++) {
			struct be_vertex q[4];

			q[0] = v[i]; q[0].x -= h; q[0].y -= h;
			q[1] = v[i]; q[1].x -= h; q[1].y += h;
			q[2] = v[i]; q[2].x += h; q[2].y -= h;
			q[3] = v[i]; q[3].x += h; q[3].y += h;
			raster_tri(s, &q[0], &q[1], &q[2]);
			raster_tri(s, &q[1], &q[3], &q[2]);
		}
		break;
	}
	}
}

static void sw_draw_quad(struct backend *b, const struct be_vertex q[4], int exact_nearest)
{
	struct sw_backend *s = (struct sw_backend *)b;

	(void)exact_nearest;

	raster_tri(s, &q[0], &q[1], &q[2]);
	raster_tri(s, &q[2], &q[1], &q[3]);
	b->stat_tris += 2;
}

static int sw_flush(struct backend *b) { return 0; }
static int sw_finish(struct backend *b) { (void)b; return 0; }

static void sw_end(struct backend *b)
{
	b->frame_open = 0;
	b->target = NULL;
	b->frame_id++;
}

static int sw_resolve_msaa(struct backend *b, struct be_target *src, struct be_target *dst)
{
	int sx, sy, x, y, kx, ky;
	int flip = src->y_up != dst->y_up;

	(void)b;
	if (!src || !dst || !src->cpu || !dst->cpu || !dst->width || !dst->height)
		return -1;
	sx = (int)(src->width / dst->width);
	sy = (int)(src->height / dst->height);
	if (sx < 1) sx = 1;
	if (sy < 1) sy = 1;
	for (y = 0; y < (int)dst->height; y++) {
		int src_y0 = (flip ? ((int)dst->height - 1 - y) : y) * sy;
		uint32_t *drow = (uint32_t *)((uint8_t *)dst->cpu + (size_t)y * dst->stride);

		for (x = 0; x < (int)dst->width; x++) {
			uint32_t sr = 0, sg = 0, sb = 0, sa = 0, n = 0;
			int src_x0 = x * sx;

			for (ky = 0; ky < sy; ky++) {
				int sy_i = src_y0 + ky;
				const uint32_t *srow;

				if (sy_i < 0 || sy_i >= (int)src->height)
					continue;
				srow = (const uint32_t *)((const uint8_t *)src->cpu + (size_t)sy_i * src->stride);
				for (kx = 0; kx < sx; kx++) {
					int sx_i = src_x0 + kx;

					if (sx_i < 0 || sx_i >= (int)src->width)
						continue;
					uint32_t p = srow[sx_i];

					sb += p & 0xffu;
					sg += (p >> 8) & 0xffu;
					sr += (p >> 16) & 0xffu;
					sa += (p >> 24) & 0xffu;
					n++;
				}
			}
			if (n) {
				drow[x] = ((sa / n) << 24) | ((sr / n) << 16) | ((sg / n) << 8) | (sb / n);
			}
		}
	}
	return 0;
}

static void sw_destroy(struct backend *b) { free(b); }

static const struct be_ops sw_ops = {
	.name = "n72-gles software rasteriser",
	.tex_alloc = sw_tex_alloc,
	.tex_free = sw_tex_free,
	.tex_dirty = sw_tex_dirty,
	.copy_to_tex = sw_copy_to_tex,
	.tex_index = sw_tex_index,
	.begin = sw_begin,
	.clear = sw_clear,
	.state = sw_state,
	.draw = sw_draw,
	.draw_quad = sw_draw_quad,
	.flush = sw_flush,
	.finish = sw_finish,
	.end = sw_end,
	.resolve_msaa = sw_resolve_msaa,
	.destroy = sw_destroy,
};

struct backend *be_sw_create(void)
{
	struct sw_backend *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->b.ops = &sw_ops;
	s->b.frame_id = 1;
	return &s->b;
}
