/* SPDX-License-Identifier: MIT */
/* n72-gles: texture objects, image upload/conversion, texture environment, glReadPixels. */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "gl_context.h"
#include "pixfmt.h"

static int pow2_at_least(int v)
{
	int p = 1;

	while (p < v)
		p <<= 1;
	return p;
}

static int log2i(int v)
{
	int l = 0;

	while ((1 << l) < v)
		l++;
	return l;
}

struct gl_texture *gl_tex_lookup(struct gl_context *c, GLuint name)
{
	struct gl_texture *t;

	for (t = c->sh->tex_hash[name & 63]; t; t = t->next)
		if (t->name == name)
			return t;
	return NULL;
}

static struct gl_texture *tex_create(struct gl_context *c, GLuint name)
{
	struct gl_texture *t = calloc(1, sizeof(*t));

	if (!t)
		return NULL;
	t->name = name;
	t->min_filter = GL_NEAREST_MIPMAP_LINEAR;
	t->mag_filter = GL_LINEAR;
	t->wrap_s = t->wrap_t = GL_REPEAT;
	t->next = c->sh->tex_hash[name & 63];
	c->sh->tex_hash[name & 63] = t;
	if (name >= c->sh->next_tex_name)
		c->sh->next_tex_name = name + 1;
	return t;
}

static void tex_release_store(struct gl_context *c, struct gl_texture *t)
{
	if (t->store && c->be) {
		gl_gpu_sync(c);
		c->be->ops->tex_free(c->be, t);
	}
	t->store = NULL;
	t->store_size = 0;
	t->levels = 0;
	t->complete = 0;
	t->has_alpha = 0;
	t->rt = 0;		/* re-laid-out again if it is still attached (gl_tex_make_rt) */
}

static void tex_destroy(struct gl_context *c, struct gl_texture *t)
{
	struct gl_texture **pp = &c->sh->tex_hash[t->name & 63];
	int u;

	for (; *pp && *pp != t; pp = &(*pp)->next)
		;
	if (*pp)
		*pp = t->next;
	{
		int m;

		/* every context of the share group may have it bound or attached */
		for (m = 0; m < c->sh->nmembers; m++) {
			struct gl_context *o = c->sh->members[m];

			for (u = 0; u < GLES_MAX_TEX_UNITS; u++)
				if (o->bound[u] == t) {
					o->bound[u] = NULL;
					o->state_dirty = 1;
				}
		}
		tex_release_store(c, t);
		for (m = 0; m < c->sh->nmembers; m++)
			gl_fbo_texture_deleted(c->sh->members[m], t);
	}
	free(t);
	c->state_dirty = 1;
}

void gl_tex_destroy_all(struct gl_context *c)
{
	int i, u;

	for (i = 0; i < 64; i++)
		while (c->sh->tex_hash[i])
			tex_destroy(c, c->sh->tex_hash[i]);
	for (u = 0; u < GLES_MAX_TEX_UNITS; u++)
		tex_release_store(c, &c->default_tex[u]);
}

static struct gl_texture *unit_tex(struct gl_context *c, int u)
{
	return c->bound[u] ? c->bound[u] : &c->default_tex[u];
}

int gl_tex_class_of(enum be_texfmt f)
{
	switch (f) {
	case BE_TEX_A8: return BE_TEXCLASS_A;
	case BE_TEX_L8: return BE_TEXCLASS_L;
	case BE_TEX_LA88: return BE_TEXCLASS_LA;
	case BE_TEX_RGB565: return BE_TEXCLASS_RGB;
	default: return BE_TEXCLASS_RGBA;
	}
}

static int mip_filter(GLenum f)
{
	return f != GL_NEAREST && f != GL_LINEAR;
}

static void tex_check_complete(struct gl_texture *t)
{
	int need = mip_filter(t->min_filter) ? log2i(t->sw > t->sh ? t->sw : t->sh) + 1 : 1;

	t->complete = t->store && t->w && t->h && t->levels >= need;
	/* a mipmapped filter with only level 0: still usable, without mips */
	if (!t->complete && t->store && t->levels >= 1)
		t->complete = 1;
}

/* Before the CPU changes a texture the pending frame may reference: submit the frame. */
static void tex_before_modify(struct gl_context *c, struct gl_texture *t)
{
	if (c->frame_open && c->be && t->used_frame == c->be->frame_id) {
		gl_draw_flush_out(c);
		c->be->ops->flush(c->be);
	}
	gl_gpu_sync(c);		/* a frame still rendering may sample it */
}

/* The texture of unit 0 is about to be used: push pending CPU writes. */
void gl_tex_unit0_prepare(struct gl_context *c)
{
	struct gl_texture *t = c->bound[0];

	if (!c->en_tex[0])
		return;
	if (!t)
		t = &c->default_tex[0];
	if (c->bound[0] != t) {
		c->bound[0] = t;	/* (default texture object) */
		c->state_dirty = 1;
	}
	if (t->dirty && t->store) {
		c->be->ops->tex_dirty(c->be, t);
		t->dirty = 0;
	}
}

/* ------------------------------------------------------------- GL API */

GL_API void GL_APIENTRY glGenTextures(GLsizei n, GLuint *names)
{
	int i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	for (i = 0; i < n; i++)
		names[i] = gl_cur->sh->next_tex_name++;
}

GL_API GLboolean GL_APIENTRY glIsTexture(GLuint name)
{
	return name && gl_tex_lookup(gl_cur, name) != NULL;
}

GL_API void GL_APIENTRY glBindTexture(GLenum target, GLuint name)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = NULL;
	int u = c->active_texture - GL_TEXTURE0;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (name) {
		t = gl_tex_lookup(c, name);
		if (!t) {
			t = tex_create(c, name);
			if (!t)
				GL_ERR(GL_OUT_OF_MEMORY);
		}
	} else {
		t = &c->default_tex[u];
	}
	c->bound[u] = t;
	c->state_dirty = 1;
}

GL_API void GL_APIENTRY glDeleteTextures(GLsizei n, const GLuint *names)
{
	struct gl_context *c = gl_cur;
	int i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	for (i = 0; i < n; i++) {
		struct gl_texture *t = names[i] ? gl_tex_lookup(c, names[i]) : NULL;

		if (t) {
			tex_before_modify(c, t);
			tex_destroy(c, t);
		}
	}
}

GL_API void GL_APIENTRY glActiveTexture(GLenum t)
{
	if (t < GL_TEXTURE0 || t >= GL_TEXTURE0 + GLES_MAX_TEX_UNITS)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur->active_texture = t;
}

/* --------------------------------------------------------- tex image */

static int format_of(GLenum format, GLenum type, enum be_texfmt *out)
{
	switch (type) {
	case GL_UNSIGNED_BYTE:
		switch (format) {
		case GL_RGBA: case GL_RGB: *out = BE_TEX_ARGB8888; return 0;
		case GL_BGRA_EXT: *out = BE_TEX_ARGB8888; return 0;	/* EXT_texture_format_BGRA8888 */
		case GL_LUMINANCE: *out = BE_TEX_L8; return 0;
		case GL_ALPHA: *out = BE_TEX_A8; return 0;
		case GL_LUMINANCE_ALPHA: *out = BE_TEX_LA88; return 0;
		default: return -1;
		}
	case GL_UNSIGNED_SHORT_5_6_5:
		if (format != GL_RGB) return -1;
		*out = BE_TEX_RGB565; return 0;
	case GL_UNSIGNED_SHORT_4_4_4_4:
		if (format != GL_RGBA) return -1;
		*out = BE_TEX_ARGB4444; return 0;
	case GL_UNSIGNED_SHORT_5_5_5_1:
		if (format != GL_RGBA) return -1;
		*out = BE_TEX_ARGB1555; return 0;
	default:
		return -1;
	}
}

static int gl_pixel_size(GLenum format, GLenum type)
{
	if (type != GL_UNSIGNED_BYTE)
		return 2;
	switch (format) {
	case GL_RGBA: case GL_BGRA_EXT: return 4;
	case GL_RGB: return 3;
	case GL_LUMINANCE_ALPHA: return 2;
	default: return 1;
	}
}

/* one source pixel -> 0xAABBGGRR */
static inline uint32_t read_gl_pixel(GLenum format, GLenum type, const uint8_t *p)
{
	switch (type) {
	case GL_UNSIGNED_BYTE:
		switch (format) {
		case GL_RGBA: return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
		case GL_BGRA_EXT: return (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
		case GL_RGB: return 0xff000000u | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
		case GL_LUMINANCE: return 0xff000000u | (uint32_t)p[0] << 16 | (uint32_t)p[0] << 8 | p[0];
		case GL_ALPHA: return (uint32_t)p[0] << 24 | 0xffffffu;
		default: return (uint32_t)p[1] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[0] << 8 | p[0];
		}
	case GL_UNSIGNED_SHORT_5_6_5: {
		uint32_t s = *(const uint16_t *)p, r = s >> 11, g = s >> 5 & 63, b = s & 31;

		return 0xff000000u | (b << 3 | b >> 2) << 16 | (g << 2 | g >> 4) << 8 | (r << 3 | r >> 2);
	}
	case GL_UNSIGNED_SHORT_4_4_4_4: {
		uint32_t s = *(const uint16_t *)p, r = s >> 12, g = s >> 8 & 15, b = s >> 4 & 15, a = s & 15;

		return (a * 17) << 24 | (b * 17) << 16 | (g * 17) << 8 | (r * 17);
	}
	default: {	/* 5551 */
		uint32_t s = *(const uint16_t *)p, r = s >> 11, g = s >> 6 & 31, b = s >> 1 & 31, a = s & 1;

		return (a ? 0xffu : 0) << 24 | (b << 3 | b >> 2) << 16 | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2);
	}
	}
}

/* the fast direct conversions (same layout apart from channel order) */
/* Does the client image hold a texel that is not fully opaque? */
static int image_has_alpha(GLenum format, GLenum type, const uint8_t *src, int w, int h, int row)
{
	int x, y;

	for (y = 0; y < h; y++) {
		const uint8_t *s = src + (size_t)y * row;

		if (type == GL_UNSIGNED_BYTE && (format == GL_RGBA || format == GL_BGRA_EXT)) {
			for (x = 0; x < w; x++)
				if (s[x * 4 + 3] != 0xff)
					return 1;
		} else if (type == GL_UNSIGNED_BYTE && format == GL_LUMINANCE_ALPHA) {
			for (x = 0; x < w; x++)
				if (s[x * 2 + 1] != 0xff)
					return 1;
		} else if (type == GL_UNSIGNED_BYTE && format == GL_ALPHA) {
			for (x = 0; x < w; x++)
				if (s[x] != 0xff)
					return 1;
		} else if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
			for (x = 0; x < w; x++)
				if ((s[x * 2] & 0xf) != 0xf)	/* little endian: A is the low nibble */
					return 1;
		} else if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
			for (x = 0; x < w; x++)
				if (!(s[x * 2] & 1))
					return 1;
		} else {
			return 0;		/* RGB, RGB565, LUMINANCE: no alpha channel */
		}
	}
	return 0;
}

static void store_rect(struct gl_context *c, struct gl_texture *t, int level, int x0, int y0,
		       int w, int h, GLenum format, GLenum type, const void *pixels)
{
	const struct be_ops *ops = c->be->ops;
	int ps = gl_pixel_size(format, type), align = c->unpack_align;
	int row = (w * ps + align - 1) & ~(align - 1);
	int bpp = pixfmt_bpp(t->fmt), x, y;
	uint8_t *base = (uint8_t *)t->store + t->level_off[level];
	const uint8_t *src = pixels;

	int lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
	int repx = (t->sw >> level) / lw, repy = (t->sh >> level) / lh, i, j;

	if (repx < 1) repx = 1;
	if (repy < 1) repy = 1;
	if (!t->has_alpha)
		t->has_alpha = image_has_alpha(format, type, src, w, h, row);
	{
		/* N72_GLES_LOG_UPLOADS=1: what is uploaded, and how often (per-frame uploads cost) */
		static int on = -1, n;

		if (on < 0)
			on = getenv("N72_GLES_LOG_UPLOADS") != NULL;
		if (on && (++n <= 40 || n % 200 == 0))
			fprintf(stderr, "n72-gles: upload #%d tex %u level %d %dx%d at %d,%d of %dx%d, format %x type %x, store fmt %d%s\n",
				n, t->name, level, w, h, x0, y0, t->w, t->h, format, type, (int)t->fmt,
				t->twiddled ? " twiddled" : "");
	}
	/* fast path: 8-bit RGBA/BGRA into a linear ARGB8888 store (streamed
	 * frames, render targets): one row at a time, no per-pixel index maths.
	 * ARGB8888 is 0xAARRGGBB, so B, G, R, A bytes in memory. */
	if (!t->twiddled && t->fmt == BE_TEX_ARGB8888 && type == GL_UNSIGNED_BYTE &&
	    (format == GL_RGBA || format == GL_BGRA_EXT) && repx == 1 && repy == 1) {
		for (y = 0; y < h; y++) {
			const uint8_t *s = src + (size_t)y * row;
			uint32_t *d = (uint32_t *)(base + (size_t)ops->tex_index(t, level, x0, y0 + y) * 4);

			if (format == GL_BGRA_EXT) {
				memcpy(d, s, (size_t)w * 4);
			} else {
				for (x = 0; x < w; x++, s += 4)
					d[x] = (uint32_t)s[3] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
			}
		}
		return;
	}
	/* Any layout (linear or twiddled) indexes a texel as an x part OR a y
	 * part (the twiddle interleaves disjoint bits), so one column table and a
	 * row offset per row replace the per-pixel tex_index call. */
	if (repx == 1 && repy == 1 && w > 0) {
		uint32_t *col = malloc((size_t)w * sizeof(*col));

		if (col) {
			uint32_t base0 = ops->tex_index(t, level, 0, 0);

			for (x = 0; x < w; x++)
				col[x] = ops->tex_index(t, level, x0 + x, 0) - base0;
			for (y = 0; y < h; y++) {
				const uint8_t *s = src + (size_t)y * row;
				uint32_t rowi = ops->tex_index(t, level, 0, y0 + y);

				if (t->fmt == BE_TEX_ARGB8888 && type == GL_UNSIGNED_BYTE &&
				    (format == GL_RGBA || format == GL_BGRA_EXT)) {
					uint32_t *d = (uint32_t *)base + rowi;

					if (format == GL_RGBA)
						for (x = 0; x < w; x++, s += 4)
							d[col[x]] = (uint32_t)s[3] << 24 | (uint32_t)s[0] << 16 |
								    (uint32_t)s[1] << 8 | s[2];
					else
						for (x = 0; x < w; x++, s += 4)
							d[col[x]] = (uint32_t)s[3] << 24 | (uint32_t)s[2] << 16 |
								    (uint32_t)s[1] << 8 | s[0];
				} else {
					for (x = 0; x < w; x++, s += ps)
						pixfmt_write(t->fmt, base + (size_t)(rowi + col[x]) * bpp,
							     read_gl_pixel(format, type, s));
				}
			}
			free(col);
			return;
		}
	}
	for (y = 0; y < h; y++) {
		const uint8_t *s = src + (size_t)y * row;

		for (x = 0; x < w; x++, s += ps) {
			uint32_t px = read_gl_pixel(format, type, s);

			/* images smaller than the storage are replicated (texcoords are scaled to match) */
			for (j = 0; j < repy; j++)
				for (i = 0; i < repx; i++) {
					uint32_t idx = ops->tex_index(t, level, x0 + x + i * lw, y0 + y + j * lh);

					pixfmt_write(t->fmt, base + (size_t)idx * bpp, px);
				}
		}
	}
}

/* Box-filter level-1 from level into level+1 (GL_GENERATE_MIPMAP). */
static void gen_mip_level(struct gl_context *c, struct gl_texture *t, int level)
{
	const struct be_ops *ops = c->be->ops;
	int w = t->sw >> level, h = t->sh >> level, nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
	int bpp = pixfmt_bpp(t->fmt), x, y;
	const uint8_t *sb = (const uint8_t *)t->store + t->level_off[level];
	uint8_t *db = (uint8_t *)t->store + t->level_off[level + 1];

	for (y = 0; y < nh; y++)
		for (x = 0; x < nw; x++) {
			uint32_t acc[4] = { 0, 0, 0, 0 }, n = 0, i, j, v;

			for (j = 0; j < 2; j++)
				for (i = 0; i < 2; i++) {
					int sx = x * 2 + i, sy = y * 2 + j;

					if (sx >= w || sy >= h)
						continue;
					v = pixfmt_read(t->fmt, sb + (size_t)ops->tex_index(t, level, sx, sy) * bpp);
					acc[0] += v & 0xff; acc[1] += v >> 8 & 0xff;
					acc[2] += v >> 16 & 0xff; acc[3] += v >> 24;
					n++;
				}
			v = (acc[3] / n) << 24 | (acc[2] / n) << 16 | (acc[1] / n) << 8 | (acc[0] / n);
			pixfmt_write(t->fmt, db + (size_t)ops->tex_index(t, level + 1, x, y) * bpp, v);
		}
}

GL_API void GL_APIENTRY glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei w,
				     GLsizei h, GLint border, GLenum format, GLenum type, const void *pixels)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);
	enum be_texfmt fmt;
	int maxlevels, realloced = 0;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (format_of(format, type, &fmt))
		GL_ERR(GL_INVALID_ENUM);
	if ((GLenum)internalformat != format)
		GL_ERR(GL_INVALID_OPERATION);
	if (level < 0 || level > 10 || border != 0 || w < 0 || h < 0 || w > GLES_MAX_TEX_SIZE ||
	    h > GLES_MAX_TEX_SIZE)
		GL_ERR(GL_INVALID_VALUE);
	/* Non-power-of-two sizes (level 0 only) are accepted like
	 * APPLE_texture_2D_limited_npot: stored in the next power-of-two size
	 * with scaled texture coordinates, no mipmaps; only clamp-to-edge
	 * wrapping is right. touchHLE's compositor and present path use
	 * 320x480 textures. */
	if (level > 0 && ((w & (w - 1)) || (h & (h - 1))))
		GL_ERR(GL_INVALID_VALUE);
	if (!c->be)
		return;
	if (w == 0 || h == 0) {
		if (level == 0) {
			tex_before_modify(c, t);
			tex_release_store(c, t);
			t->w = t->h = 0;
		}
		return;
	}
	if (level == 0) {
		int sw = pow2_at_least(w < 8 ? 8 : w), sh = pow2_at_least(h < 8 ? 8 : h), i;

		tex_before_modify(c, t);
		if (t->store && (t->w != w || t->h != h || (t->fmt != fmt && !(t->rt && w && h))))
			tex_release_store(c, t);
		if (!t->store) {
			realloced = 1;
			t->w = w; t->h = h;
			t->sw = sw; t->sh = sh;
			t->lw = log2i(sw); t->lh = log2i(sh);
			t->u_scale = (float)w / sw;
			t->v_scale = (float)h / sh;
			t->fmt = fmt;
			t->gl_format = format;
			maxlevels = (t->lw > t->lh ? t->lw : t->lh) + 1;
			t->levels = (t->generate_mipmap || mip_filter(t->min_filter)) && sw == w && sh == h ? maxlevels : 1;
			/* the backend lays the levels out (linear or twiddled) and allocates the store */
			if (c->be->ops->tex_alloc(c->be, t))
				GL_ERR(GL_OUT_OF_MEMORY);
		}
		/* a texture re-specified again and again at one size is a stream of
		 * frames (touchHLE's composition, video): keep it linear so each
		 * upload is a row copy (gl_tex_make_rt also makes it ARGB8888) */
		if (!realloced && t->twiddled && fmt == BE_TEX_ARGB8888 && pixels && ++t->uploads >= 3 &&
		    w * h >= 64 * 64)
			gl_tex_make_rt(c, t);
		t->texclass = fmt == BE_TEX_ARGB8888 && format == GL_RGB ? BE_TEXCLASS_RGB : gl_tex_class_of(fmt);
		if (t->rt)	/* a render target keeps its ARGB8888 storage; colours convert */
			t->texclass = format == GL_RGB || format == GL_LUMINANCE ? BE_TEXCLASS_RGB : BE_TEXCLASS_RGBA;
		if (pixels)
			store_rect(c, t, 0, 0, 0, w, h, format, type, pixels);
		if (t->generate_mipmap && pixels)
			for (i = 0; i + 1 < t->levels; i++)
				gen_mip_level(c, t, i);
		t->dirty = 1;
		tex_check_complete(t);
		c->state_dirty = 1;
		if (realloced)
			gl_fbo_texture_respecified(c, t);
		return;
	}
	/* a mip level: must match level 0's chain */
	if (!t->store || (fmt != t->fmt && !t->rt) || w != (t->w >> level ? t->w >> level : 1) ||
	    h != (t->h >> level ? t->h >> level : 1))
		GL_ERR(GL_INVALID_OPERATION);
	if (level >= t->levels)
		return;		/* the backend keeps level 0 only */
	tex_before_modify(c, t);
	if (pixels)
		store_rect(c, t, level, 0, 0, w, h, format, type, pixels);
	t->dirty = 1;
	tex_check_complete(t);
}

GL_API void GL_APIENTRY glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w,
					GLsizei h, GLenum format, GLenum type, const void *pixels)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);
	enum be_texfmt fmt;
	int lw, lh;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (format_of(format, type, &fmt))
		GL_ERR(GL_INVALID_ENUM);
	if (!t->store || level < 0 || level >= 11)
		GL_ERR(GL_INVALID_OPERATION);
	if (fmt != t->fmt)
		GL_ERR(GL_INVALID_OPERATION);
	lw = t->w >> level ? t->w >> level : 1;
	lh = t->h >> level ? t->h >> level : 1;
	if (x < 0 || y < 0 || w < 0 || h < 0 || x + w > lw || y + h > lh)
		GL_ERR(GL_INVALID_VALUE);
	if (level >= t->levels || !pixels)
		return;
	tex_before_modify(c, t);
	store_rect(c, t, level, x, y, w, h, format, type, pixels);
	if (t->generate_mipmap && level == 0) {
		int i;

		for (i = 0; i + 1 < t->levels; i++)
			gen_mip_level(c, t, i);
	}
	t->dirty = 1;
}

GL_API void GL_APIENTRY glCompressedTexImage2D(GLenum target, GLint level, GLenum ifmt, GLsizei w,
					       GLsizei h, GLint border, GLsizei size, const void *data)
{
	(void)target; (void)level; (void)ifmt; (void)w; (void)h; (void)border; (void)size; (void)data;
	gl_set_error(GL_INVALID_ENUM);	/* no compressed formats */
}

GL_API void GL_APIENTRY glCompressedTexSubImage2D(GLenum target, GLint level, GLint x, GLint y,
						  GLsizei w, GLsizei h, GLenum fmt, GLsizei size, const void *data)
{
	(void)target; (void)level; (void)x; (void)y; (void)w; (void)h; (void)fmt; (void)size; (void)data;
	gl_set_error(GL_INVALID_ENUM);
}

void gl_tex_generate_mipmap(struct gl_context *c, struct gl_texture *t)
{
	int i;

	if (!t->store)
		return;
	tex_before_modify(c, t);
	for (i = 0; i + 1 < t->levels; i++)
		gen_mip_level(c, t, i);
	t->dirty = 1;
	c->state_dirty = 1;
}

/*
 * Re-lay a texture out for rendering into it (framebuffer objects): level 0
 * only, linear, ARGB8888, uncached (the CPU reads what the GPU wrote, for
 * glReadPixels and glCopyTexImage2D). Its pixels are kept.
 */
int gl_tex_make_rt(struct gl_context *c, struct gl_texture *t)
{
	const struct be_ops *ops;
	uint32_t *keep;
	int x, y, bpp, oldclass = t->texclass;

	if (!c->be || !t->store)
		return -1;
	if (t->rt)
		return 0;
	ops = c->be->ops;
	tex_before_modify(c, t);
	keep = malloc((size_t)t->sw * t->sh * 4);
	if (!keep)
		return -1;
	bpp = pixfmt_bpp(t->fmt);
	for (y = 0; y < t->sh; y++)
		for (x = 0; x < t->sw; x++)
			keep[(size_t)y * t->sw + x] = pixfmt_read(t->fmt, (const uint8_t *)t->store + t->level_off[0] +
								  (size_t)ops->tex_index(t, 0, x, y) * bpp);
	ops->tex_free(c->be, t);
	t->store = NULL;
	t->fmt = BE_TEX_ARGB8888;
	t->levels = 1;
	t->rt = 1;
	t->has_alpha = 1;	/* whatever gets rendered into it */
	if (ops->tex_alloc(c->be, t)) {
		free(keep);
		t->store = NULL;
		t->rt = 0;
		t->complete = 0;
		return -1;
	}
	for (y = 0; y < t->sh; y++)
		for (x = 0; x < t->sw; x++)
			pixfmt_write(BE_TEX_ARGB8888, (uint8_t *)t->store + (size_t)ops->tex_index(t, 0, x, y) * 4,
				     keep[(size_t)y * t->sw + x]);
	free(keep);
	t->texclass = oldclass == BE_TEXCLASS_RGB || oldclass == BE_TEXCLASS_L ? BE_TEXCLASS_RGB : BE_TEXCLASS_RGBA;
	t->dirty = 1;
	tex_check_complete(t);
	c->state_dirty = 1;
	return 0;
}

/* ---------------------------------------------------------- read back */

/* Read the current target (after finishing the frame) into 0xAABBGGRR rows, y up. */
static int read_target(struct gl_context *c, int x, int y, int w, int h, uint32_t *out)
{
	struct be_target *t = c->target;
	int i, j;

	if (!t || !t->cpu)
		return -1;
	if (c->frame_open) {
		gl_draw_flush_out(c);
		c->be->ops->finish(c->be);
	}
	if (c->be->ops->target_cpu_read)
		c->be->ops->target_cpu_read(c->be, t);
	for (j = 0; j < h; j++) {
		int ty = t->y_up ? y + j : (int)t->height - 1 - (y + j);
		const uint32_t *row;

		if (ty < 0 || ty >= (int)t->height) {
			memset(out + (size_t)j * w, 0, (size_t)w * 4);
			continue;
		}
		row = (const uint32_t *)((const uint8_t *)t->cpu + (size_t)ty * t->stride);
		for (i = 0; i < w; i++) {
			int tx = x + i;
			uint32_t v = tx >= 0 && tx < (int)t->width ? row[tx] : 0;

			out[(size_t)j * w + i] = (v & 0xff00ff00u) | (v & 0xff) << 16 | (v >> 16 & 0xff);
		}
	}
	return 0;
}

GL_API void GL_APIENTRY glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
				     GLenum type, void *pixels)
{
	struct gl_context *c = gl_cur;
	uint32_t *tmp;
	int i, j, ps, row;
	uint8_t *dst = pixels;

	if (w < 0 || h < 0)
		GL_ERR(GL_INVALID_VALUE);
	if (!((format == GL_RGBA && type == GL_UNSIGNED_BYTE) ||
	      (format == GL_RGB && type == GL_UNSIGNED_SHORT_5_6_5) ||
	      (format == GL_RGBA && type == GL_UNSIGNED_SHORT_4_4_4_4) ||
	      (format == GL_RGBA && type == GL_UNSIGNED_SHORT_5_5_5_1) ||
	      (format == GL_RGB && type == GL_UNSIGNED_BYTE)))
		GL_ERR(GL_INVALID_OPERATION);
	if (!w || !h || !c->target)
		return;
	tmp = malloc((size_t)w * h * 4);
	if (!tmp)
		GL_ERR(GL_OUT_OF_MEMORY);
	if (read_target(c, x, y, w, h, tmp)) {
		free(tmp);
		return;
	}
	ps = gl_pixel_size(format, type);
	row = (w * ps + c->pack_align - 1) & ~(c->pack_align - 1);
	for (j = 0; j < h; j++) {
		uint8_t *d = dst + (size_t)j * row;

		for (i = 0; i < w; i++, d += ps) {
			uint32_t v = tmp[(size_t)j * w + i], r = v & 0xff, g = v >> 8 & 0xff, b = v >> 16 & 0xff, a = v >> 24;

			switch (type) {
			case GL_UNSIGNED_BYTE:
				d[0] = r; d[1] = g; d[2] = b;
				if (format == GL_RGBA)
					d[3] = a;
				break;
			case GL_UNSIGNED_SHORT_5_6_5:
				*(uint16_t *)d = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
				break;
			case GL_UNSIGNED_SHORT_4_4_4_4:
				*(uint16_t *)d = (uint16_t)((r >> 4) << 12 | (g >> 4) << 8 | (b >> 4) << 4 | a >> 4);
				break;
			default:
				*(uint16_t *)d = (uint16_t)((r >> 3) << 11 | (g >> 3) << 6 | (b >> 3) << 1 | a >> 7);
				break;
			}
		}
	}
	free(tmp);
}

GL_API void GL_APIENTRY glCopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
					 GLsizei w, GLsizei h, GLint border)
{
	struct gl_context *c = gl_cur;
	uint32_t *tmp;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (ifmt != GL_RGBA && ifmt != GL_RGB && ifmt != GL_LUMINANCE && ifmt != GL_ALPHA &&
	    ifmt != GL_LUMINANCE_ALPHA)
		GL_ERR(GL_INVALID_ENUM);
	if (w < 0 || h < 0 || border)
		GL_ERR(GL_INVALID_VALUE);
	/* fast path: out of a framebuffer object (GL row order) into a linear
	 * ARGB8888 texture on the GPU, no CPU copy (touchHLE copies every app
	 * frame like this for composition) */
	if (c->target && c->target->y_up && c->be && c->be->ops->copy_to_tex && level == 0 &&
	    (ifmt == GL_RGBA || ifmt == GL_RGB) && w > 0 && h > 0 && x >= 0 && y >= 0 &&
	    x + w <= (int)c->target->width && y + h <= (int)c->target->height) {
		struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);

		if (!(t->store && t->rt && t->w == w && t->h == h)) {
			glTexImage2D(target, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			if (t->store && !t->rt)
				gl_tex_make_rt(c, t);
		}
		if (t->store && t->rt && t->w == w && t->h == h) {
			tex_before_modify(c, t);
			if (c->frame_open) {
				gl_draw_flush_out(c);
				c->be->ops->finish(c->be);
			}
			if (c->be->ops->copy_to_tex(c->be, c->target, x, y, w, h, t) == 0) {
				t->gl_format = ifmt;
				t->texclass = ifmt == GL_RGB ? BE_TEXCLASS_RGB : BE_TEXCLASS_RGBA;
				t->dirty = 0;
				tex_check_complete(t);
				c->state_dirty = 1;
				return;
			}
		}
	}
	tmp = malloc((size_t)(w ? w : 1) * (h ? h : 1) * 4);
	if (!tmp)
		GL_ERR(GL_OUT_OF_MEMORY);
	if (w && h && read_target(c, x, y, w, h, tmp)) {
		free(tmp);
		return;
	}
	/* tmp is RGBA8 (R first in memory) */
	if (ifmt == GL_RGBA) {
		glTexImage2D(target, level, ifmt, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
	} else {
		uint8_t *conv = malloc((size_t)w * h * 3 + 1);
		int i, n = w * h, ps = ifmt == GL_LUMINANCE_ALPHA ? 2 : ifmt == GL_RGB ? 3 : 1;

		if (!conv) {
			free(tmp);
			GL_ERR(GL_OUT_OF_MEMORY);
		}
		for (i = 0; i < n; i++) {
			uint32_t v = tmp[i];

			switch (ifmt) {
			case GL_ALPHA: conv[i] = v >> 24; break;
			case GL_LUMINANCE: conv[i] = v & 0xff; break;
			case GL_LUMINANCE_ALPHA: conv[i * 2] = v & 0xff; conv[i * 2 + 1] = v >> 24; break;
			default: conv[i * 3] = v & 0xff; conv[i * 3 + 1] = v >> 8 & 0xff; conv[i * 3 + 2] = v >> 16 & 0xff; break;
			}
		}
		(void)ps;
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glTexImage2D(target, level, ifmt, w, h, 0, ifmt, GL_UNSIGNED_BYTE, conv);
		glPixelStorei(GL_UNPACK_ALIGNMENT, c->unpack_align);
		free(conv);
	}
	free(tmp);
}

GL_API void GL_APIENTRY glCopyTexSubImage2D(GLenum target, GLint level, GLint xo, GLint yo, GLint x,
					    GLint y, GLsizei w, GLsizei h)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);
	uint32_t *tmp;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (!t->store)
		GL_ERR(GL_INVALID_OPERATION);
	tmp = malloc((size_t)(w ? w : 1) * (h ? h : 1) * 4);
	if (!tmp)
		GL_ERR(GL_OUT_OF_MEMORY);
	if (w && h && !read_target(c, x, y, w, h, tmp))
		glTexSubImage2D(target, level, xo, yo, w, h, t->gl_format == GL_RGB ? GL_RGBA : t->gl_format,
				GL_UNSIGNED_BYTE, tmp);	/* (only RGBA/RGB targets convert exactly) */
	free(tmp);
}

/* ---------------------------------------------------------- parameters */

GL_API void GL_APIENTRY glTexParameterf(GLenum target, GLenum pname, GLfloat v)
{
	glTexParameteri(target, pname, (GLint)v);
}

GL_API void GL_APIENTRY glTexParameteri(GLenum target, GLenum pname, GLint v)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	switch (pname) {
	case GL_TEXTURE_MIN_FILTER:
		if (v != GL_NEAREST && v != GL_LINEAR && v != GL_NEAREST_MIPMAP_NEAREST &&
		    v != GL_LINEAR_MIPMAP_NEAREST && v != GL_NEAREST_MIPMAP_LINEAR && v != GL_LINEAR_MIPMAP_LINEAR)
			GL_ERR(GL_INVALID_ENUM);
		t->min_filter = v;
		tex_check_complete(t);
		break;
	case GL_TEXTURE_MAG_FILTER:
		if (v != GL_NEAREST && v != GL_LINEAR)
			GL_ERR(GL_INVALID_ENUM);
		t->mag_filter = v;
		break;
	case GL_TEXTURE_WRAP_S:
		if (v != GL_REPEAT && v != GL_CLAMP_TO_EDGE)
			GL_ERR(GL_INVALID_ENUM);
		t->wrap_s = v;
		break;
	case GL_TEXTURE_WRAP_T:
		if (v != GL_REPEAT && v != GL_CLAMP_TO_EDGE)
			GL_ERR(GL_INVALID_ENUM);
		t->wrap_t = v;
		break;
	case GL_GENERATE_MIPMAP:
		t->generate_mipmap = v != 0;
		break;
	default:
		GL_ERR(GL_INVALID_ENUM);
	}
	c->state_dirty = 1;
}

GL_API void GL_APIENTRY glTexParameterfv(GLenum target, GLenum pname, const GLfloat *v)
{
	glTexParameteri(target, pname, (GLint)v[0]);
}

GL_API void GL_APIENTRY glTexParameteriv(GLenum target, GLenum pname, const GLint *v)
{
	glTexParameteri(target, pname, v[0]);
}

GL_API void GL_APIENTRY glTexParameterx(GLenum target, GLenum pname, GLfixed v)
{
	glTexParameteri(target, pname, pname == GL_GENERATE_MIPMAP ? (v != 0) : (GLint)v);
}

GL_API void GL_APIENTRY glTexParameterxv(GLenum target, GLenum pname, const GLfixed *v)
{
	glTexParameterx(target, pname, v[0]);
}

GL_API void GL_APIENTRY glGetTexParameterfv(GLenum target, GLenum pname, GLfloat *v)
{
	GLint i = 0;

	glGetTexParameteriv(target, pname, &i);
	v[0] = (GLfloat)i;
}

GL_API void GL_APIENTRY glGetTexParameteriv(GLenum target, GLenum pname, GLint *v)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	switch (pname) {
	case GL_TEXTURE_MIN_FILTER: *v = t->min_filter; break;
	case GL_TEXTURE_MAG_FILTER: *v = t->mag_filter; break;
	case GL_TEXTURE_WRAP_S: *v = t->wrap_s; break;
	case GL_TEXTURE_WRAP_T: *v = t->wrap_t; break;
	case GL_GENERATE_MIPMAP: *v = t->generate_mipmap; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glGetTexParameterxv(GLenum target, GLenum pname, GLfixed *v)
{
	GLint i = 0;

	glGetTexParameteriv(target, pname, &i);
	v[0] = i;
}

/* --------------------------------------------------------------- env */

GL_API void GL_APIENTRY glTexEnvfv(GLenum target, GLenum pname, const GLfloat *v)
{
	struct gl_context *c = gl_cur;
	int u = c->active_texture - GL_TEXTURE0;

	if (target == GL_POINT_SPRITE_OES) {
		if (pname != GL_COORD_REPLACE_OES)
			GL_ERR(GL_INVALID_ENUM);
		c->tex_coord_replace[u] = v[0] != 0.f;
		return;
	}
	if (target != GL_TEXTURE_ENV)
		GL_ERR(GL_INVALID_ENUM);
	switch (pname) {
	case GL_TEXTURE_ENV_MODE: {
		GLenum m = (GLenum)v[0];

		if (m != GL_MODULATE && m != GL_DECAL && m != GL_BLEND && m != GL_REPLACE &&
		    m != GL_ADD && m != GL_COMBINE)
			GL_ERR(GL_INVALID_ENUM);
		c->tex_env_mode[u] = m;
		break;
	}
	case GL_TEXTURE_ENV_COLOR:
		c->tex_env_color[u][0] = clampf(v[0], 0.f, 1.f); c->tex_env_color[u][1] = clampf(v[1], 0.f, 1.f);
		c->tex_env_color[u][2] = clampf(v[2], 0.f, 1.f); c->tex_env_color[u][3] = clampf(v[3], 0.f, 1.f);
		break;
	case GL_COMBINE_RGB: c->tex_env_combine_rgb[u] = (GLenum)v[0]; break;
	case GL_COMBINE_ALPHA: c->tex_env_combine_alpha[u] = (GLenum)v[0]; break;
	case GL_RGB_SCALE: case GL_ALPHA_SCALE: case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB:
	case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA: case GL_OPERAND0_RGB:
	case GL_OPERAND1_RGB: case GL_OPERAND2_RGB: case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA:
	case GL_OPERAND2_ALPHA:
		break;		/* GL_COMBINE is accepted but rendered as MODULATE */
	default:
		GL_ERR(GL_INVALID_ENUM);
	}
	c->state_dirty = 1;
}

GL_API void GL_APIENTRY glTexEnvf(GLenum target, GLenum pname, GLfloat v)
{
	if (pname == GL_TEXTURE_ENV_COLOR)
		GL_ERR(GL_INVALID_ENUM);
	glTexEnvfv(target, pname, &v);
}

GL_API void GL_APIENTRY glTexEnvi(GLenum target, GLenum pname, GLint v)
{
	glTexEnvf(target, pname, (GLfloat)v);
}

GL_API void GL_APIENTRY glTexEnviv(GLenum target, GLenum pname, const GLint *v)
{
	float f[4] = { (float)v[0], 0, 0, 0 };

	if (pname == GL_TEXTURE_ENV_COLOR) {
		f[0] = v[0] / 2147483647.f; f[1] = v[1] / 2147483647.f;
		f[2] = v[2] / 2147483647.f; f[3] = v[3] / 2147483647.f;
	}
	glTexEnvfv(target, pname, f);
}

GL_API void GL_APIENTRY glTexEnvx(GLenum target, GLenum pname, GLfixed v)
{
	float f = pname == GL_RGB_SCALE || pname == GL_ALPHA_SCALE ? X_TO_F(v) : (float)v;

	glTexEnvf(target, pname, f);
}

GL_API void GL_APIENTRY glTexEnvxv(GLenum target, GLenum pname, const GLfixed *v)
{
	float f[4] = { (float)v[0], 0, 0, 0 };

	if (pname == GL_TEXTURE_ENV_COLOR) {
		f[0] = X_TO_F(v[0]); f[1] = X_TO_F(v[1]); f[2] = X_TO_F(v[2]); f[3] = X_TO_F(v[3]);
	} else if (pname == GL_RGB_SCALE || pname == GL_ALPHA_SCALE) {
		f[0] = X_TO_F(v[0]);
	}
	glTexEnvfv(target, pname, f);
}

GL_API void GL_APIENTRY glGetTexEnvfv(GLenum target, GLenum pname, GLfloat *v)
{
	struct gl_context *c = gl_cur;
	int u = c->active_texture - GL_TEXTURE0;

	if (target == GL_POINT_SPRITE_OES && pname == GL_COORD_REPLACE_OES) {
		v[0] = c->tex_coord_replace[u];
		return;
	}
	if (target != GL_TEXTURE_ENV)
		GL_ERR(GL_INVALID_ENUM);
	switch (pname) {
	case GL_TEXTURE_ENV_MODE: v[0] = (float)c->tex_env_mode[u]; break;
	case GL_TEXTURE_ENV_COLOR: memcpy(v, c->tex_env_color[u], 16); break;
	case GL_COMBINE_RGB: v[0] = (float)c->tex_env_combine_rgb[u]; break;
	case GL_COMBINE_ALPHA: v[0] = (float)c->tex_env_combine_alpha[u]; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glGetTexEnviv(GLenum target, GLenum pname, GLint *v)
{
	float f[4] = { 0, 0, 0, 0 };

	glGetTexEnvfv(target, pname, f);
	if (pname == GL_TEXTURE_ENV_COLOR) {
		v[0] = (GLint)(f[0] * 2147483647.f); v[1] = (GLint)(f[1] * 2147483647.f);
		v[2] = (GLint)(f[2] * 2147483647.f); v[3] = (GLint)(f[3] * 2147483647.f);
	} else {
		v[0] = (GLint)f[0];
	}
}

GL_API void GL_APIENTRY glGetTexEnvxv(GLenum target, GLenum pname, GLfixed *v)
{
	float f[4] = { 0, 0, 0, 0 };

	glGetTexEnvfv(target, pname, f);
	if (pname == GL_TEXTURE_ENV_COLOR) {
		v[0] = (GLfixed)(f[0] * 65536.f); v[1] = (GLfixed)(f[1] * 65536.f);
		v[2] = (GLfixed)(f[2] * 65536.f); v[3] = (GLfixed)(f[3] * 65536.f);
	} else {
		v[0] = (GLfixed)f[0];
	}
}
