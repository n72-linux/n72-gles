/* SPDX-License-Identifier: MIT */
/* n72-gles: texture objects, image upload/conversion, texture environment, glReadPixels. */
#include <stdint.h>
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

static struct gl_texture *tex_lookup_locked(struct gl_context *c, GLuint name)
{
	struct gl_texture *t;

	for (t = c->sh->tex_hash[name & 63]; t; t = t->next)
		if (t->name == name)
			return t;
	return NULL;
}

struct gl_texture *gl_tex_lookup(struct gl_context *c, GLuint name)
{
	struct gl_texture *t;

	if (!__atomic_load_n(&c->sh->shared, __ATOMIC_ACQUIRE))
		return tex_lookup_locked(c, name);
	pthread_mutex_lock(&c->sh->lock);
	t = tex_lookup_locked(c, name);
	pthread_mutex_unlock(&c->sh->lock);
	return t;
}

static struct gl_texture *tex_create_locked(struct gl_context *c, GLuint name)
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
	return t;
}

/*
 * The CPU is about to write or free t's store: wait for a frame the GPU is
 * still rendering only if that frame uses the texture (the backend knows;
 * one without tex_sync waits for whatever is rendering).
 */
static void tex_sync(struct gl_context *c, struct gl_texture *t)
{
	if (!c->be)
		return;
	if (c->be->ops->tex_sync)
		c->be->ops->tex_sync(c->be, t);
	else
		gl_gpu_sync(c);
}

static void tex_release_store(struct gl_context *c, struct gl_texture *t)
{
	if (t->store && c->be) {
		tex_sync(c, t);
		c->be->ops->tex_free(c->be, t);
	}
	free(t->cpu_backup);
	t->cpu_backup = NULL;
	t->evicted = 0;
	t->store = NULL;
	t->gpu = 0;
	t->handle = 0;
	t->store_size = 0;
	t->levels = 0;
	t->mip_mask = 0;
	t->complete = 0;
	t->has_alpha = 0;
	t->rt = 0;		/* re-laid-out again if it is still attached (gl_tex_make_rt) */
	t->ext.valid = 0;
	t->gen++;
}

static void tex_unlink_locked(struct gl_context *c, struct gl_texture *t)
{
	struct gl_texture **pp = &c->sh->tex_hash[t->name & 63];
	int u, m;

	for (; *pp && *pp != t; pp = &(*pp)->next)
		;
	if (*pp)
		*pp = t->next;
	/* every context of the share group may have it bound or attached */
	for (m = 0; m < c->sh->nmembers; m++) {
		struct gl_context *o = c->sh->members[m];

		for (u = 0; u < GLES_MAX_TEX_UNITS; u++)
			if (o->bound[u] == t) {
				o->bound[u] = NULL;
				o->state_dirty |= 2;
			}
	}
	for (m = 0; m < c->sh->nmembers; m++)
		gl_fbo_texture_deleted(c->sh->members[m], t);
	if (t->name < c->sh->next_tex_name)
		c->sh->next_tex_name = t->name;	/* free again: the next glGenTextures gives it out */
}

static void tex_destroy(struct gl_context *c, struct gl_texture *t)
{
	pthread_mutex_lock(&c->sh->lock);
	tex_unlink_locked(c, t);
	pthread_mutex_unlock(&c->sh->lock);
	tex_release_store(c, t);
	free(t);
	c->state_dirty |= 2;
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
	int has_data = t->store != NULL || t->evicted;
	int need = mip_filter(t->min_filter) ? log2i(t->sw > t->sh ? t->sw : t->sh) + 1 : 1;

	t->complete = has_data && t->w && t->h && t->levels >= need;
	/* a mipmapped filter with only level 0: still usable, without mips */
	if (!t->complete && has_data && t->levels >= 1)
		t->complete = 1;
}

static uint32_t tex_lru_next(struct gl_context *c)
{
	if (!c || !c->sh)
		return 0;
	if (__atomic_load_n(&c->sh->shared, __ATOMIC_RELAXED))
		return __atomic_add_fetch(&c->sh->lru_seq, 1u, __ATOMIC_RELAXED);
	return ++c->sh->lru_seq;
}

static int tex_is_busy_locked(const struct gl_context *c, const struct gl_texture *t,
			      const struct gl_texture *skip, int allow_open_frame, uint32_t cur_frame)
{
	int m, u;

	if (t == skip)
		return 1;
	if (!allow_open_frame && cur_frame && t->used_frame == cur_frame)
		return 1;
	if (!c->sh)
		return 0;
	for (m = 0; m < c->sh->nmembers; m++) {
		const struct gl_context *o = c->sh->members[m];

		if (o != c && o->frame_open && o->be && t->used_frame == o->be->frame_id)
			return 1;
		for (u = 0; u < GLES_MAX_TEX_UNITS; u++)
			if (o->bound[u] == t)
				return 1;
	}
	return 0;
}

#ifdef N72_GLES_DEBUG
static unsigned long tex_lru_evictions, tex_lru_restores, tex_lru_forced_finishes;
static uint64_t tex_lru_evicted_bytes;
static int tex_lru_stats = -1;

static void tex_lru_stats_print(void)
{
	if (!tex_lru_evictions && !tex_lru_restores && !tex_lru_forced_finishes)
		return;
	fprintf(stderr, "n72-gles tex LRU: %lu evictions (%llu KiB), %lu restores, %lu forced finishes\n",
		tex_lru_evictions, (unsigned long long)(tex_lru_evicted_bytes >> 10),
		tex_lru_restores, tex_lru_forced_finishes);
}

static void tex_lru_stats_init(void)
{
	if (tex_lru_stats < 0) {
		tex_lru_stats = getenv("N72_GLES_VGP_STATS") != NULL;
		if (tex_lru_stats)
			atexit(tex_lru_stats_print);
	}
}
#endif

/*
 * Evict the least-recently-used resident non-RT texture into host RAM
 * (cpu_backup) so its GPU MMU pages are freed cleanly. Never evicts a bound
 * texture, one used in another context's open frame, or one used in this
 * context's still-open frame unless allow_open_frame is set.
 */
static int tex_evict_one(struct gl_context *c, const struct gl_texture *skip, int allow_open_frame,
			 uint32_t *freed_out)
{
	struct gl_texture *best = NULL;
	void *bak;
	int i, shared;
	uint32_t cur_frame;

	if (!c || !c->sh || !c->be)
		return -1;
	cur_frame = (c->frame_open && c->be) ? c->be->frame_id : 0;
	shared = __atomic_load_n(&c->sh->shared, __ATOMIC_ACQUIRE) != 0;
	if (shared)
		pthread_mutex_lock(&c->sh->lock);
	for (i = 0; i < 64; i++) {
		struct gl_texture *t;

		for (t = c->sh->tex_hash[i]; t; t = t->next) {
			if (!t->store || t->evicted || t->rt || !t->store_size)
				continue;
			if (tex_is_busy_locked(c, t, skip, allow_open_frame, cur_frame))
				continue;
			if (!best || t->lru_seq < best->lru_seq)
				best = t;
		}
	}
	if (!best) {
		if (shared)
			pthread_mutex_unlock(&c->sh->lock);
		return -1;
	}
	bak = malloc(best->store_size);
	if (!bak) {
		if (shared)
			pthread_mutex_unlock(&c->sh->lock);
		return -1;
	}
	tex_sync(c, best);
	memcpy(bak, best->store, best->store_size);
	c->be->ops->tex_free(c->be, best);
	best->store = NULL;
	best->gpu = 0;
	best->handle = 0;
	best->cpu_backup = bak;
	best->evicted = 1;
	best->dirty = 1;
	best->gen++;
#ifdef N72_GLES_DEBUG
	tex_lru_stats_init();
	tex_lru_evictions++;
	tex_lru_evicted_bytes += best->store_size;
#endif
	if (freed_out)
		*freed_out = best->store_size;
	if (shared)
		pthread_mutex_unlock(&c->sh->lock);
	return 0;
}

static int tex_alloc_evict(struct gl_context *c, struct gl_texture *t)
{
	int pass, flushed = 0, hp;

	if (!c || !c->be)
		return -1;
	if (c->be->ops->tex_alloc(c->be, t) == 0) {
		t->lru_seq = tex_lru_next(c);
		return 0;
	}
	for (pass = 0; pass < 128; pass++) {
		if (tex_evict_one(c, t, flushed, NULL)) {
			if (!flushed && c->frame_open) {
				gl_draw_flush_out(c);
				c->be->ops->finish(c->be);
#ifdef N72_GLES_DEBUG
				tex_lru_stats_init();
				tex_lru_forced_finishes++;
#endif
				flushed = 1;
				continue;
			}
			return -1;
		}
		if (c->be->ops->tex_alloc(c->be, t) == 0) {
			uint64_t headroom = 0;

			t->lru_seq = tex_lru_next(c);
			/* Opportunistically free a small hysteresis buffer to avoid thrashing. */
			for (hp = 0; hp < 4 && headroom < 256u * 1024u; hp++) {
				uint32_t freed = 0;

				if (tex_evict_one(c, t, 0, &freed))
					break;
				headroom += freed;
			}
			return 0;
		}
	}
	return -1;
}

static int tex_ensure_resident(struct gl_context *c, struct gl_texture *t)
{
	void *bak;
	uint32_t bak_size;

	if (!t->evicted)
		return t->store ? 0 : -1;
	if (!c->be || !t->cpu_backup || !t->store_size)
		return -1;
	bak = t->cpu_backup;
	bak_size = t->store_size;
	if (tex_alloc_evict(c, t))
		return -1;
	memcpy(t->store, bak, bak_size < t->store_size ? bak_size : t->store_size);
	free(bak);
	t->cpu_backup = NULL;
	t->evicted = 0;
	t->dirty = 1;
	t->gen++;
	tex_check_complete(t);
	c->state_dirty |= 2;
#ifdef N72_GLES_DEBUG
	tex_lru_stats_init();
	tex_lru_restores++;
#endif
	return 0;
}

/*
 * Before the CPU changes a texture: if the pending frame references it,
 * submit the frame; then wait for the GPU if (and only if) the frame it is
 * rendering samples this texture. It used to wait for any frame in flight,
 * so every upload stalled behind the previous frame's render (about 4 ms a
 * full-screen frame) even into a texture that frame never drew.
 */
static void tex_before_modify(struct gl_context *c, struct gl_texture *t)
{
	if (c->frame_open && c->be && t->used_frame == c->be->frame_id) {
		gl_draw_flush_out(c);
		c->be->ops->flush(c->be);
	}
	tex_sync(c, t);
	t->ext.valid = 0;	/* (as a render target: no longer what the scenes left) */
}

/* Textures of enabled units are about to be used: make resident and push pending CPU writes. */
void gl_tex_units_prepare(struct gl_context *c)
{
	int u;

	for (u = 0; u < GLES_MAX_TEX_UNITS; u++) {
		struct gl_texture *t;

		if (!c->en_tex[u])
			continue;
		t = c->bound[u];
		if (!t) {
			t = &c->default_tex[u];
			c->bound[u] = t;
			c->state_dirty |= 2;
		}
		if (t->evicted && tex_ensure_resident(c, t)) {
			t->complete = 0;
			c->state_dirty |= 2;
			continue;
		}
		if (t->name)
			t->lru_seq = tex_lru_next(c);
		if (t->dirty && t->store) {
			c->be->ops->tex_dirty(c->be, t);
			t->dirty = 0;
		}
	}
}

/* ------------------------------------------------------------- GL API */

GL_API void GL_APIENTRY glGenTextures(GLsizei n, GLuint *names)
{
	struct gl_context *c = gl_cur;
	int i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	pthread_mutex_lock(&c->sh->lock);
	for (i = 0; i < n; i++) {
		GLuint name = c->sh->next_tex_name;
		struct gl_texture *t;

		while (tex_lookup_locked(c, name))
			name++;
		t = tex_create_locked(c, name);
		if (!t) {
			pthread_mutex_unlock(&c->sh->lock);
			GL_ERR(GL_OUT_OF_MEMORY);
		}
		t->gen_only = 1;
		c->sh->next_tex_name = name + 1;
		names[i] = name;
	}
	pthread_mutex_unlock(&c->sh->lock);
}

GL_API GLboolean GL_APIENTRY glIsTexture(GLuint name)
{
	struct gl_texture *t = name ? gl_tex_lookup(gl_cur, name) : NULL;

	return t && !t->gen_only;
}

GL_API void GL_APIENTRY glBindTexture(GLenum target, GLuint name)
{
	struct gl_context *c = gl_cur_int;
	struct gl_texture *t;
	int u = c->active_texture - GL_TEXTURE0;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (name) {
		if (c->bound[u] && c->bound[u]->name == name) {
			c->bound[u]->lru_seq = tex_lru_next(c);
			return;
		}
		t = NULL;
		if (!__atomic_load_n(&c->sh->shared, __ATOMIC_ACQUIRE))
			t = tex_lookup_locked(c, name);
		if (t) {
			t->gen_only = 0;
		} else {
			pthread_mutex_lock(&c->sh->lock);
			t = tex_lookup_locked(c, name);
			if (!t)
				t = tex_create_locked(c, name);
			if (t)
				t->gen_only = 0;
			pthread_mutex_unlock(&c->sh->lock);
			if (!t)
				GL_ERR(GL_OUT_OF_MEMORY);
		}
		t->lru_seq = tex_lru_next(c);
	} else {
		t = &c->default_tex[u];
		if (c->bound[u] == t)
			return;
	}
	c->bound[u] = t;
	c->state_dirty |= 2;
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

#ifdef N72_GLES_DEBUG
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
#endif

/*
 * Uploads without arithmetic. Most client formats are the store's format
 * bit for bit (RGB565, LA88, A8, L8, BGRA8888) or the same bits moved
 * (RGBA4444 / RGBA5551 rotate into ARGB4444 / ARGB1555, RGBA8888 swaps R and
 * B), so their texels are copied a word at a time instead of going through
 * read_gl_pixel() and pixfmt_write() one by one. Results are identical.
 */
enum { CONV_NONE = 0, CONV_COPY, CONV_ROT4, CONV_ROT1, CONV_SWAP_RB };

int gl_opt_fast_upload = -1;	/* 1: direct word copy path; tests compare both paths */

static int direct_conv(const struct gl_texture *t, GLenum format, GLenum type)
{
	enum be_texfmt src;

	if (format_of(format, type, &src) || src != t->fmt)
		return CONV_NONE;	/* (a render target keeps ARGB8888 whatever is uploaded) */
	switch (src) {
	case BE_TEX_RGB565: case BE_TEX_LA88: case BE_TEX_A8: case BE_TEX_L8: return CONV_COPY;
	case BE_TEX_ARGB4444: return CONV_ROT4;
	case BE_TEX_ARGB1555: return CONV_ROT1;
	case BE_TEX_ARGB8888:
		return format == GL_BGRA_EXT ? CONV_COPY : format == GL_RGBA ? CONV_SWAP_RB : CONV_NONE;
	case BE_TEX_PVRTC2:
	case BE_TEX_PVRTC4:
		return CONV_NONE;
	}
	return CONV_NONE;
}

/*
 * The word loops load the client's rows a word at a time, so they are for
 * word-aligned rows only (nearly all are; this build takes an unaligned
 * load a byte at a time, and a loop written for both ends up doing that
 * for aligned rows too). Other rows keep the texel path.
 */
typedef uint32_t __attribute__((may_alias)) u32a;
typedef uint16_t __attribute__((may_alias)) u16a;

static inline uint32_t ld32(const void *p)
{
	return *(const u32a *)p;
}

/* two 16-bit texels in one word */
static inline uint32_t conv16x2(uint32_t v, int conv)
{
	if (conv == CONV_ROT4)
		return (v >> 4 & 0x0fff0fffu) | (v << 12 & 0xf000f000u);
	if (conv == CONV_ROT1)
		return (v >> 1 & 0x7fff7fffu) | (v << 15 & 0x80008000u);
	return v;
}

static inline uint32_t conv32(uint32_t v, int conv)
{
	return conv == CONV_SWAP_RB ? (v & 0xff00ff00u) | (v >> 16 & 0xff) | (v & 0xff) << 16 : v;
}

#define ALWAYS_INLINE static inline __attribute__((always_inline))

ALWAYS_INLINE void row32(uint32_t *d, const uint8_t *s, int w, int conv)
{
	int x;

	for (x = 0; x < w; x++)
		d[x] = conv32(ld32(s + x * 4), conv);
}

ALWAYS_INLINE void row16(u16a *d, const u16a *s, int w, int conv)
{
	int x;

	for (x = 0; x < w; x++)
		d[x] = (uint16_t)conv16x2(s[x], conv);
}

/*
 * Linear store: a row of the image is a row of the store. Plain copies are
 * one memcpy a row (sequential, whole words: what the write buffer and an
 * uncached store want). Rows that are converted are word aligned.
 */
static void store_rows(struct gl_context *c, struct gl_texture *t, int level, int x0, int y0,
		       int w, int h, int conv, const uint8_t *src, int row)
{
	const struct be_ops *ops = c->be->ops;
	int bpp = pixfmt_bpp(t->fmt), y;
	uint8_t *base = (uint8_t *)t->store + t->level_off[level];

	for (y = 0; y < h; y++) {
		const uint8_t *s = src + (size_t)y * row;
		uint8_t *d = base + (size_t)ops->tex_index(t, level, x0, y0 + y) * bpp;

		if (conv == CONV_COPY)
			memcpy(d, s, (size_t)w * bpp);
		else if (bpp == 4)
			row32((uint32_t *)d, s, w, CONV_SWAP_RB);
		else if (conv == CONV_ROT4)
			row16((u16a *)d, (const u16a *)s, w, CONV_ROT4);
		else
			row16((u16a *)d, (const u16a *)s, w, CONV_ROT1);
	}
}

/*
 * Twiddled store, 16- and 32-bit texels: a 4x4 block of the image is 16
 * consecutive texels of the store (y in the even index bits, x in the odd
 * ones), i.e. one 32-byte line of 16-bit texels. Each block is put
 * together from its four image rows in registers and written front to back
 * in whole words; only the jump from block to block follows the Morton
 * order (a column table). Against the per-texel path this drops the
 * conversions, the index lookup per texel and the scattered 16-bit stores.
 */

/* one row of nb blocks, 16-bit texels; drow: the block row in the store, col[]: word offset of each block */
ALWAYS_INLINE void blocks16(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, const uint8_t *s1,
			    const uint8_t *s2, const uint8_t *s3, int conv)
{
	int bx;

	for (bx = 0; bx < nb; bx++, s0 += 8, s1 += 8, s2 += 8, s3 += 8) {
		uint32_t *d = drow + col[bx];
		uint32_t a, b;

		if (!(bx & 3)) {	/* a 32-byte line of each image row is four blocks */
			__builtin_prefetch(s0 + 64);
			__builtin_prefetch(s1 + 64);
			__builtin_prefetch(s2 + 64);
			__builtin_prefetch(s3 + 64);
		}
		/* a = texels (x, y) (x+1, y), b = the row below; a store word is (x, y) (x, y+1) */
		a = ld32(s0); b = ld32(s1);
		d[0] = conv16x2((a & 0xffff) | b << 16, conv);
		d[1] = conv16x2(a >> 16 | (b & 0xffff0000u), conv);
		a = ld32(s2); b = ld32(s3);
		d[2] = conv16x2((a & 0xffff) | b << 16, conv);
		d[3] = conv16x2(a >> 16 | (b & 0xffff0000u), conv);
		a = ld32(s0 + 4); b = ld32(s1 + 4);
		d[4] = conv16x2((a & 0xffff) | b << 16, conv);
		d[5] = conv16x2(a >> 16 | (b & 0xffff0000u), conv);
		a = ld32(s2 + 4); b = ld32(s3 + 4);
		d[6] = conv16x2((a & 0xffff) | b << 16, conv);
		d[7] = conv16x2(a >> 16 | (b & 0xffff0000u), conv);
	}
}

ALWAYS_INLINE void blocks32(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, const uint8_t *s1,
			    const uint8_t *s2, const uint8_t *s3, int conv)
{
	int bx;

	for (bx = 0; bx < nb; bx++, s0 += 16, s1 += 16, s2 += 16, s3 += 16) {
		uint32_t *d = drow + col[bx];

		if (!(bx & 1)) {
			__builtin_prefetch(s0 + 64);
			__builtin_prefetch(s1 + 64);
			__builtin_prefetch(s2 + 64);
			__builtin_prefetch(s3 + 64);
		}
		d[0] = conv32(ld32(s0), conv);       d[1] = conv32(ld32(s1), conv);
		d[2] = conv32(ld32(s0 + 4), conv);   d[3] = conv32(ld32(s1 + 4), conv);
		d[4] = conv32(ld32(s2), conv);       d[5] = conv32(ld32(s3), conv);
		d[6] = conv32(ld32(s2 + 4), conv);   d[7] = conv32(ld32(s3 + 4), conv);
		d[8] = conv32(ld32(s0 + 8), conv);   d[9] = conv32(ld32(s1 + 8), conv);
		d[10] = conv32(ld32(s0 + 12), conv); d[11] = conv32(ld32(s1 + 12), conv);
		d[12] = conv32(ld32(s2 + 8), conv);  d[13] = conv32(ld32(s3 + 8), conv);
		d[14] = conv32(ld32(s2 + 12), conv); d[15] = conv32(ld32(s3 + 12), conv);
	}
}

#if defined(__arm__) && !defined(N72_HOST)
void n72_blocks16_copy(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, size_t row);
void n72_blocks32_copy(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, size_t row);
#endif

/* (x0, y0, w, h) are multiples of 4; the level is at least 4x4; src and row are word aligned */
static void store_blocks(struct gl_context *c, struct gl_texture *t, int level, int x0, int y0,
			 int w, int h, int conv, const uint8_t *src, int row)
{
	const struct be_ops *ops = c->be->ops;
	int bpp = pixfmt_bpp(t->fmt), nb = w / 4, bx, y;
	uint32_t *base = (uint32_t *)((uint8_t *)t->store + t->level_off[level]);
	uint32_t col[GLES_MAX_TEX_SIZE / 4];
	uint32_t wpb = bpp == 4 ? 16 : 8;		/* words per block */
	int kind = bpp == 4 ? 4 + (conv == CONV_SWAP_RB) : conv == CONV_ROT4 ? 1 : conv == CONV_ROT1 ? 2 : 0;

	for (bx = 0; bx < nb; bx++)
		col[bx] = ops->tex_index(t, level, x0 + bx * 4, 0) / 16 * wpb;
	for (y = 0; y < h; y += 4) {
		const uint8_t *s0 = src + (size_t)y * row, *s1 = s0 + row, *s2 = s1 + row, *s3 = s2 + row;
		uint32_t *drow = base + ops->tex_index(t, level, 0, y0 + y) / 16 * wpb;

		/* each call is its own loop, with the conversion a constant */
		switch (kind) {
		case 0:
#if defined(__arm__) && !defined(N72_HOST)
			/* (the block in registers, stored as one burst: tex_blocks_arm.S) */
			n72_blocks16_copy(drow, col, nb, s0, (size_t)row);
#else
			blocks16(drow, col, nb, s0, s1, s2, s3, CONV_COPY);
#endif
			break;
		case 1: blocks16(drow, col, nb, s0, s1, s2, s3, CONV_ROT4); break;
		case 2: blocks16(drow, col, nb, s0, s1, s2, s3, CONV_ROT1); break;
		case 4:
#if defined(__arm__) && !defined(N72_HOST)
			n72_blocks32_copy(drow, col, nb, s0, (size_t)row);
#else
			blocks32(drow, col, nb, s0, s1, s2, s3, CONV_COPY);
#endif
			break;
		default: blocks32(drow, col, nb, s0, s1, s2, s3, CONV_SWAP_RB); break;
		}
	}
}

/* Any format into any layout, a texel at a time (also the replicated small images). */
static void store_texels(struct gl_context *c, struct gl_texture *t, int level, int x0, int y0,
			 int w, int h, GLenum format, GLenum type, const uint8_t *src, int row)
{
	const struct be_ops *ops = c->be->ops;
	int ps = gl_pixel_size(format, type);
	int bpp = pixfmt_bpp(t->fmt), x, y;
	uint8_t *base = (uint8_t *)t->store + t->level_off[level];
	int lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
	int repx = (t->sw >> level) / lw, repy = (t->sh >> level) / lh, i, j;

	if (repx < 1) repx = 1;
	if (repy < 1) repy = 1;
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

static void store_rect(struct gl_context *c, struct gl_texture *t, int level, int x0, int y0,
		       int w, int h, GLenum format, GLenum type, const void *pixels)
{
	int ps = gl_pixel_size(format, type), align = c->unpack_align;
	/* (GL_EXT_unpack_subimage: rows of the client's own length, some rows and pixels skipped) */
	int row = ((c->unpack_row_length ? c->unpack_row_length : w) * ps + align - 1) & ~(align - 1);
	const uint8_t *src = (const uint8_t *)pixels + (size_t)c->unpack_skip_rows * (size_t)row +
			     (size_t)c->unpack_skip_pixels * (size_t)ps;
	int conv;

#ifdef N72_GLES_DEBUG
	{
		static int stats = -1;

		if (stats < 0)
			stats = getenv("N72_GLES_STATE_STATS") != NULL;
		if (stats && !t->has_alpha)
			t->has_alpha = image_has_alpha(format, type, src, w, h, row);
	}
#endif
	if (w <= 0 || h <= 0)
		return;
	if (gl_opt_fast_upload < 0) {
#if defined(N72_HOST) || defined(N72_GLES_DEBUG)
		const char *e = getenv("N72_GLES_FAST_UPLOAD");

		gl_opt_fast_upload = e ? atoi(e) != 0 : 1;
#else
		gl_opt_fast_upload = 1;
#endif
	}
	conv = gl_opt_fast_upload ? direct_conv(t, format, type) : CONV_NONE;
	{
		/* images below 8 px are replicated into their storage: a texel at a time */
		int lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;

		if ((t->sw >> level) / lw > 1 || (t->sh >> level) / lh > 1)
			conv = CONV_NONE;
	}
	if (conv && !t->twiddled && (conv == CONV_COPY || !(((uintptr_t)src | (uintptr_t)row) & 3))) {
		store_rows(c, t, level, x0, y0, w, h, conv, src, row);
		return;
	}
	if (conv && t->twiddled && !(((uintptr_t)src | (uintptr_t)row) & 3) && pixfmt_bpp(t->fmt) >= 2 && (t->sw >> level) >= 4 && (t->sh >> level) >= 4) {
		/* whole 4x4 blocks in the middle, the texels around them one by one */
		int xa = (x0 + 3) & ~3, xb = (x0 + w) & ~3, ya = (y0 + 3) & ~3, yb = (y0 + h) & ~3;

		if (xa < xb && ya < yb) {
#define SUB(x, y) (src + (size_t)((y) - y0) * row + (size_t)((x) - x0) * ps)
			store_blocks(c, t, level, xa, ya, xb - xa, yb - ya, conv, SUB(xa, ya), row);
			if (ya > y0)
				store_texels(c, t, level, x0, y0, w, ya - y0, format, type, src, row);
			if (yb < y0 + h)
				store_texels(c, t, level, x0, yb, w, y0 + h - yb, format, type, SUB(x0, yb), row);
			if (xa > x0)
				store_texels(c, t, level, x0, ya, xa - x0, yb - ya, format, type, SUB(x0, ya), row);
			if (xb < x0 + w)
				store_texels(c, t, level, xb, ya, x0 + w - xb, yb - ya, format, type, SUB(xb, ya), row);
#undef SUB
			return;
		}
	}
	store_texels(c, t, level, x0, y0, w, h, format, type, src, row);
}

/* Box-filter level-1 from level into level+1 (GL_GENERATE_MIPMAP). */
static void gen_mip_level(struct gl_context *c, struct gl_texture *t, int level)
{
	const struct be_ops *ops = c->be->ops;
	int w = t->sw >> level ? t->sw >> level : 1, h = t->sh >> level ? t->sh >> level : 1;
	int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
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

/* Grow a single-level power-of-two texture store to hold its full mipmap chain. */
static int tex_grow_mips(struct gl_context *c, struct gl_texture *t)
{
	uint32_t keep_size;
	void *keep;

	if (t->evicted && tex_ensure_resident(c, t))
		return -1;
	if (!t->store || t->levels > 1)
		return 0;
	if (t->rt || t->sw != t->w || t->sh != t->h)
		return 0;
	keep_size = t->store_size;
	keep = malloc(keep_size);
	if (!keep)
		return -1;
	memcpy(keep, t->store, keep_size);
	c->be->ops->tex_free(c->be, t);
	t->store = NULL;
	t->levels = (t->lw > t->lh ? t->lw : t->lh) + 1;
	if (tex_alloc_evict(c, t)) {
		free(keep);
		t->complete = 0;
		return -1;
	}
	memcpy(t->store, keep, keep_size);
	free(keep);
	t->gen++;
	c->state_dirty |= 2;
	return 0;
}

/* ---------------------------------------------------------- tex image */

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
		if ((t->store || t->evicted) &&
		    (t->w != w || t->h != h || (t->fmt != fmt && !(t->rt && w && h))))
			tex_release_store(c, t);
		else if (t->evicted && tex_ensure_resident(c, t))
			GL_ERR(GL_OUT_OF_MEMORY);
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
			t->levels = t->generate_mipmap && sw == w && sh == h ? maxlevels : 1;
			/* the backend lays the levels out (linear or twiddled) and allocates the store */
			if (tex_alloc_evict(c, t))
				GL_ERR(GL_OUT_OF_MEMORY);
		} else if (t->name) {
			t->lru_seq = tex_lru_next(c);
		}
		/* a texture re-specified again and again at one size is a stream of
		 * frames (touchHLE's composition, video): keep it linear so each
		 * upload is a row copy (gl_tex_make_rt also makes it ARGB8888) */
		if (!realloced && t->twiddled && fmt == BE_TEX_ARGB8888 && pixels &&
		    t->levels == 1 && !t->generate_mipmap && ++t->uploads >= 3 && w * h >= 64 * 64)
			gl_tex_make_rt(c, t);
		t->texclass = fmt == BE_TEX_ARGB8888 && format == GL_RGB ? BE_TEXCLASS_RGB : gl_tex_class_of(fmt);
		if (t->rt)	/* a render target keeps its ARGB8888 storage; colours convert */
			t->texclass = format == GL_RGB || format == GL_LUMINANCE ? BE_TEXCLASS_RGB : BE_TEXCLASS_RGBA;
		t->mip_mask = realloced ? 1u : (uint16_t)(t->mip_mask | 1u);
		if (pixels)
			store_rect(c, t, 0, 0, 0, w, h, format, type, pixels);
		if (t->generate_mipmap && pixels) {
			if (t->levels == 1 && tex_grow_mips(c, t))
				GL_ERR(GL_OUT_OF_MEMORY);
			for (i = 0; i + 1 < t->levels; i++) {
				gen_mip_level(c, t, i);
				t->mip_mask |= (uint16_t)(1u << (i + 1));
			}
		}
		t->dirty = 1;
		t->ext.valid = 0;
		t->gen++;
		tex_check_complete(t);
		c->state_dirty |= 2;
		if (realloced)
			gl_fbo_texture_respecified(c, t);
		return;
	}
	/* a mip level: must match level 0's chain */
	if (!(t->store || t->evicted) || (fmt != t->fmt && !t->rt) ||
	    w != (t->w >> level ? t->w >> level : 1) ||
	    h != (t->h >> level ? t->h >> level : 1))
		GL_ERR(GL_INVALID_OPERATION);
	tex_before_modify(c, t);
	if (t->evicted && tex_ensure_resident(c, t))
		GL_ERR(GL_OUT_OF_MEMORY);
	if (t->name)
		t->lru_seq = tex_lru_next(c);
	if (level >= t->levels) {
		if (tex_grow_mips(c, t))
			GL_ERR(GL_OUT_OF_MEMORY);
		if (level >= t->levels)
			return;		/* the backend keeps level 0 only */
	}
	if (pixels)
		store_rect(c, t, level, 0, 0, w, h, format, type, pixels);
	t->mip_mask |= (uint16_t)(1u << level);
	t->dirty = 1;
	t->ext.valid = 0;
	t->gen++;
	tex_check_complete(t);
	c->state_dirty |= 2;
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
	if (!(t->store || t->evicted) || level < 0 || level >= 11)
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
	if (t->evicted && tex_ensure_resident(c, t))
		GL_ERR(GL_OUT_OF_MEMORY);
	if (t->name)
		t->lru_seq = tex_lru_next(c);
	store_rect(c, t, level, x, y, w, h, format, type, pixels);
	if (t->generate_mipmap && level == 0) {
		int i;

		if (t->levels == 1 && tex_grow_mips(c, t))
			GL_ERR(GL_OUT_OF_MEMORY);
		t->mip_mask |= 1u;
		for (i = 0; i + 1 < t->levels; i++) {
			gen_mip_level(c, t, i);
			t->mip_mask |= (uint16_t)(1u << (i + 1));
		}
		t->gen++;
		tex_check_complete(t);
		c->state_dirty |= 2;
	}
	t->dirty = 1;
	t->ext.valid = 0;
}

static int pvrtc_format_of(GLenum ifmt, enum be_texfmt *out, int *texclass, GLenum *gl_format)
{
	switch (ifmt) {
	case GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG:
		*out = BE_TEX_PVRTC4; *texclass = BE_TEXCLASS_RGB; *gl_format = GL_RGB; return 0;
	case GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG:
		*out = BE_TEX_PVRTC2; *texclass = BE_TEXCLASS_RGB; *gl_format = GL_RGB; return 0;
	case GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG:
		*out = BE_TEX_PVRTC4; *texclass = BE_TEXCLASS_RGBA; *gl_format = GL_RGBA; return 0;
	case GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG:
		*out = BE_TEX_PVRTC2; *texclass = BE_TEXCLASS_RGBA; *gl_format = GL_RGBA; return 0;
	default:
		return -1;
	}
}

static int paletted_format_of(GLenum ifmt, enum be_texfmt *be_fmt, int *texclass, GLenum *gl_format,
			      GLenum *entry_fmt, GLenum *entry_type, int *idx_bits, int *entry_bytes)
{
	int b8 = 0;

	switch (ifmt) {
	case GL_PALETTE8_RGB8_OES: b8 = 1;		/* fall through */
	case GL_PALETTE4_RGB8_OES:
		*be_fmt = BE_TEX_ARGB8888; *texclass = BE_TEXCLASS_RGB; *gl_format = GL_RGB;
		*entry_fmt = GL_RGB; *entry_type = GL_UNSIGNED_BYTE; *entry_bytes = 3; break;
	case GL_PALETTE8_RGBA8_OES: b8 = 1;		/* fall through */
	case GL_PALETTE4_RGBA8_OES:
		*be_fmt = BE_TEX_ARGB8888; *texclass = BE_TEXCLASS_RGBA; *gl_format = GL_RGBA;
		*entry_fmt = GL_RGBA; *entry_type = GL_UNSIGNED_BYTE; *entry_bytes = 4; break;
	case GL_PALETTE8_R5_G6_B5_OES: b8 = 1;		/* fall through */
	case GL_PALETTE4_R5_G6_B5_OES:
		*be_fmt = BE_TEX_RGB565; *texclass = BE_TEXCLASS_RGB; *gl_format = GL_RGB;
		*entry_fmt = GL_RGB; *entry_type = GL_UNSIGNED_SHORT_5_6_5; *entry_bytes = 2; break;
	case GL_PALETTE8_RGBA4_OES: b8 = 1;		/* fall through */
	case GL_PALETTE4_RGBA4_OES:
		*be_fmt = BE_TEX_ARGB4444; *texclass = BE_TEXCLASS_RGBA; *gl_format = GL_RGBA;
		*entry_fmt = GL_RGBA; *entry_type = GL_UNSIGNED_SHORT_4_4_4_4; *entry_bytes = 2; break;
	case GL_PALETTE8_RGB5_A1_OES: b8 = 1;		/* fall through */
	case GL_PALETTE4_RGB5_A1_OES:
		*be_fmt = BE_TEX_ARGB1555; *texclass = BE_TEXCLASS_RGBA; *gl_format = GL_RGBA;
		*entry_fmt = GL_RGBA; *entry_type = GL_UNSIGNED_SHORT_5_5_5_1; *entry_bytes = 2; break;
	default:
		return -1;
	}
	*idx_bits = b8 ? 8 : 4;
	return 0;
}

static void unpack_paletted(struct gl_context *c, struct gl_texture *t, int level,
			    const uint32_t *pal, int idx_bits, const uint8_t *src,
			    int w, int h)
{
	const struct be_ops *ops = c->be->ops;
	int bpp = pixfmt_bpp(t->fmt);
	uint8_t *base = (uint8_t *)t->store + t->level_off[level];
	int lw = t->w >> level ? t->w >> level : 1;
	int lh = t->h >> level ? t->h >> level : 1;
	int repx = (t->sw >> level) / lw, repy = (t->sh >> level) / lh;
	int x, y, i, j;

	if (repx < 1) repx = 1;
	if (repy < 1) repy = 1;
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			uint32_t k = (uint32_t)y * (uint32_t)w + (uint32_t)x;
			uint8_t idx = idx_bits == 4
				      ? ((k & 1u) ? (src[k >> 1] & 0xfu) : (src[k >> 1] >> 4))
				      : src[k];
			uint32_t px = pal[idx];

			for (j = 0; j < repy; j++)
				for (i = 0; i < repx; i++) {
					uint32_t off = ops->tex_index(t, level, x + i * lw, y + j * lh);

					pixfmt_write(t->fmt, base + (size_t)off * bpp, px);
				}
		}
	}
}

GL_API void GL_APIENTRY glCompressedTexImage2D(GLenum target, GLint level, GLenum ifmt, GLsizei w,
					       GLsizei h, GLint border, GLsizei size, const void *data)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);
	enum be_texfmt fmt;
	int texclass, realloced = 0;
	GLenum gl_format, entry_fmt, entry_type;
	int idx_bits, entry_bytes;
	uint32_t expected;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (paletted_format_of(ifmt, &fmt, &texclass, &gl_format, &entry_fmt, &entry_type, &idx_bits, &entry_bytes) == 0) {
		int nlevels, maxlevels, sw, sh, l;
		uint32_t pal_entries = idx_bits == 4 ? 16u : 256u;
		uint32_t pal_bytes = pal_entries * (uint32_t)entry_bytes;
		uint32_t total = pal_bytes;
		uint32_t pal[256];
		const uint8_t *p = data;

		if (level > 0 || border != 0 || w < 0 || h < 0 || w > GLES_MAX_TEX_SIZE ||
		    h > GLES_MAX_TEX_SIZE || size < 0)
			GL_ERR(GL_INVALID_VALUE);
		nlevels = 1 - level;
		if (nlevels > 11)
			GL_ERR(GL_INVALID_VALUE);
		if (w == 0 || h == 0) {
			tex_before_modify(c, t);
			tex_release_store(c, t);
			t->w = t->h = 0;
			return;
		}
		if (nlevels > 1 && ((w & (w - 1)) || (h & (h - 1))))
			GL_ERR(GL_INVALID_VALUE);
		for (l = 0; l < nlevels; l++) {
			uint32_t lw = (uint32_t)(w >> l ? w >> l : 1);
			uint32_t lh = (uint32_t)(h >> l ? h >> l : 1);

			total += idx_bits == 4 ? (lw * lh + 1u) / 2u : lw * lh;
		}
		if ((uint32_t)size < total)
			GL_ERR(GL_INVALID_VALUE);
		if (!c->be)
			return;
		sw = pow2_at_least(w < 8 ? 8 : w);
		sh = pow2_at_least(h < 8 ? 8 : h);
		tex_before_modify(c, t);
		if ((t->store || t->evicted) && (t->w != w || t->h != h || t->fmt != fmt || t->rt))
			tex_release_store(c, t);
		else if (t->evicted && tex_ensure_resident(c, t))
			GL_ERR(GL_OUT_OF_MEMORY);
		maxlevels = (log2i(sw) > log2i(sh) ? log2i(sw) : log2i(sh)) + 1;
		if (!t->store) {
			realloced = 1;
			t->w = w; t->h = h;
			t->sw = sw; t->sh = sh;
			t->lw = log2i(sw); t->lh = log2i(sh);
			t->u_scale = (float)w / sw;
			t->v_scale = (float)h / sh;
			t->fmt = fmt;
			t->gl_format = gl_format;
			t->levels = (nlevels > 1 || t->generate_mipmap) && sw == w && sh == h ? maxlevels : 1;
			if (tex_alloc_evict(c, t))
				GL_ERR(GL_OUT_OF_MEMORY);
		} else {
			if (t->name)
				t->lru_seq = tex_lru_next(c);
			if (nlevels > 1 && t->levels == 1 && tex_grow_mips(c, t))
				GL_ERR(GL_OUT_OF_MEMORY);
		}
		t->texclass = texclass;
		t->gl_format = gl_format;
		t->has_alpha = texclass == BE_TEXCLASS_RGBA;
		t->mip_mask = 0;
		if (p) {
			uint32_t i;

			for (i = 0; i < pal_entries; i++)
				pal[i] = read_gl_pixel(entry_fmt, entry_type, p + i * (uint32_t)entry_bytes);
			p += pal_bytes;
			for (l = 0; l < nlevels; l++) {
				int lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
				uint32_t lb = idx_bits == 4 ? ((uint32_t)lw * (uint32_t)lh + 1u) / 2u
							    : (uint32_t)lw * (uint32_t)lh;

				if (l < t->levels) {
					unpack_paletted(c, t, l, pal, idx_bits, p, lw, lh);
					t->mip_mask |= (uint16_t)(1u << l);
				}
				p += lb;
			}
			if (nlevels == 1 && t->generate_mipmap && t->levels > 1) {
				for (l = 0; l + 1 < t->levels; l++) {
					gen_mip_level(c, t, l);
					t->mip_mask |= (uint16_t)(1u << (l + 1));
				}
			}
		} else {
			for (l = 0; l < nlevels && l < t->levels; l++)
				t->mip_mask |= (uint16_t)(1u << l);
		}
		t->dirty = 1;
		t->ext.valid = 0;
		t->gen++;
		tex_check_complete(t);
		c->state_dirty |= 2;
		if (realloced)
			gl_fbo_texture_respecified(c, t);
		return;
	}
	if (pvrtc_format_of(ifmt, &fmt, &texclass, &gl_format))
		GL_ERR(GL_INVALID_ENUM);
	if (level < 0 || level > 10 || border != 0 || w < 0 || h < 0 || w > GLES_MAX_TEX_SIZE ||
	    h > GLES_MAX_TEX_SIZE || size < 0)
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
	if ((w & (w - 1)) || (h & (h - 1)))
		GL_ERR(GL_INVALID_VALUE);
	expected = pvrtc_level_bytes(fmt, w, h);
	if ((uint32_t)size != expected)
		GL_ERR(GL_INVALID_VALUE);
	if (level == 0) {
		if (w < 8 || h < 8)
			GL_ERR(GL_INVALID_VALUE);
		tex_before_modify(c, t);
		if ((t->store || t->evicted) && (t->w != w || t->h != h || t->fmt != fmt || t->rt))
			tex_release_store(c, t);
		else if (t->evicted && tex_ensure_resident(c, t))
			GL_ERR(GL_OUT_OF_MEMORY);
		if (!t->store) {
			realloced = 1;
			t->w = w; t->h = h;
			t->sw = w; t->sh = h;
			t->lw = log2i(w); t->lh = log2i(h);
			t->u_scale = 1.f;
			t->v_scale = 1.f;
			t->fmt = fmt;
			t->gl_format = gl_format;
			t->levels = 1;
			if (tex_alloc_evict(c, t))
				GL_ERR(GL_OUT_OF_MEMORY);
		} else if (t->name) {
			t->lru_seq = tex_lru_next(c);
		}
		t->texclass = texclass;
		t->gl_format = gl_format;
		t->has_alpha = texclass == BE_TEXCLASS_RGBA;
		t->mip_mask = 1;
		if (data)
			memcpy(t->store, data, expected);
		t->dirty = 1;
		t->ext.valid = 0;
		t->gen++;
		tex_check_complete(t);
		c->state_dirty |= 2;
		if (realloced)
			gl_fbo_texture_respecified(c, t);
		return;
	}
	/* mip level: must match level 0's format and dimensions */
	if (!(t->store || t->evicted) || t->fmt != fmt || t->texclass != texclass ||
	    w != (t->w >> level ? t->w >> level : 1) || h != (t->h >> level ? t->h >> level : 1))
		GL_ERR(GL_INVALID_OPERATION);
	tex_before_modify(c, t);
	if (t->evicted && tex_ensure_resident(c, t))
		GL_ERR(GL_OUT_OF_MEMORY);
	if (t->name)
		t->lru_seq = tex_lru_next(c);
	if (level >= t->levels) {
		if (tex_grow_mips(c, t))
			GL_ERR(GL_OUT_OF_MEMORY);
		if (level >= t->levels)
			return;
	}
	if (data)
		memcpy((uint8_t *)t->store + t->level_off[level], data, expected);
	t->mip_mask |= (uint16_t)(1u << level);
	t->dirty = 1;
	t->ext.valid = 0;
	t->gen++;
	tex_check_complete(t);
	c->state_dirty |= 2;
}

GL_API void GL_APIENTRY glCompressedTexSubImage2D(GLenum target, GLint level, GLint x, GLint y,
						  GLsizei w, GLsizei h, GLenum fmt, GLsizei size, const void *data)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);
	enum be_texfmt be_fmt;
	int texclass, lw, lh;
	GLenum gl_format;
	uint32_t expected;

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (paletted_format_of(fmt, &be_fmt, &texclass, &gl_format, &gl_format, &gl_format, &lw, &lh) == 0)
		GL_ERR(GL_INVALID_OPERATION);
	if (pvrtc_format_of(fmt, &be_fmt, &texclass, &gl_format))
		GL_ERR(GL_INVALID_ENUM);
	if (!(t->store || t->evicted) || level < 0 || level >= 11 || t->fmt != be_fmt || t->texclass != texclass)
		GL_ERR(GL_INVALID_OPERATION);
	lw = t->w >> level ? t->w >> level : 1;
	lh = t->h >> level ? t->h >> level : 1;
	/* IMG_texture_compression_pvrtc allows whole-level updates only */
	if (x != 0 || y != 0 || w != lw || h != lh || size < 0)
		GL_ERR(GL_INVALID_VALUE);
	expected = pvrtc_level_bytes(be_fmt, w, h);
	if ((uint32_t)size != expected)
		GL_ERR(GL_INVALID_VALUE);
	if (level >= t->levels || !data)
		return;
	tex_before_modify(c, t);
	if (t->evicted && tex_ensure_resident(c, t))
		GL_ERR(GL_OUT_OF_MEMORY);
	if (t->name)
		t->lru_seq = tex_lru_next(c);
	memcpy((uint8_t *)t->store + t->level_off[level], data, expected);
	t->dirty = 1;
	t->ext.valid = 0;
}

void gl_tex_generate_mipmap(struct gl_context *c, struct gl_texture *t)
{
	int i;

	if (!(t->store || t->evicted) || pixfmt_is_pvrtc(t->fmt))
		return;
	tex_before_modify(c, t);
	if (t->evicted && tex_ensure_resident(c, t))
		GL_ERR(GL_OUT_OF_MEMORY);
	if (t->levels == 1 && tex_grow_mips(c, t))
		GL_ERR(GL_OUT_OF_MEMORY);
	t->mip_mask |= 1u;
	for (i = 0; i + 1 < t->levels; i++) {
		gen_mip_level(c, t, i);
		t->mip_mask |= (uint16_t)(1u << (i + 1));
	}
	t->dirty = 1;
	t->ext.valid = 0;
	t->gen++;
	tex_check_complete(t);
	c->state_dirty |= 2;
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

	if (!c->be || !(t->store || t->evicted) || pixfmt_is_pvrtc(t->fmt))
		return -1;
	if (t->rt)
		return t->evicted ? -1 : 0;
	ops = c->be->ops;
	tex_before_modify(c, t);
	if (t->evicted && tex_ensure_resident(c, t))
		return -1;
	if (t->name)
		t->lru_seq = tex_lru_next(c);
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
	t->mip_mask = 1u;
	t->rt = 1;
	t->has_alpha = 1;	/* whatever gets rendered into it */
	if (tex_alloc_evict(c, t)) {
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
	t->ext.valid = 0;
	t->gen++;
	tex_check_complete(t);
	c->state_dirty |= 2;
	return 0;
}

/* ---------------------------------------------------------- read back */

/* Read the current target (after finishing the frame) into 0xAABBGGRR rows, y up. */
static int read_target(struct gl_context *c, int x, int y, int w, int h, uint32_t *out)
{
	struct be_target *t;
	int i, j, sx, sy, lw, lh;

	gl_fbo_validate(c);
	t = c->bound_read_fb ? (c->bound_read_fb->status == GL_FRAMEBUFFER_COMPLETE_OES ?
				&c->bound_read_fb->target : NULL) : c->win_target;
	if (!t || !t->cpu)
		return -1;
	if (c->frame_open) {
		gl_draw_flush_out(c);
		c->be->ops->finish(c->be);
	}
	if (c->be->ops->target_cpu_read)
		c->be->ops->target_cpu_read(c->be, t);
	sx = target_sx(t);
	sy = target_sy(t);
	lw = (int)target_logical_w(t) / sx;
	lh = (int)target_logical_h(t) / sy;
	if (t->rot) {
		int tw = (int)t->width, th = (int)t->height;

		for (j = 0; j < h; j++) {
			int ly = y + j;

			for (i = 0; i < w; i++) {
				int lx = x + i, kx, ky;

				if (lx < 0 || lx >= lw || ly < 0 || ly >= lh) {
					out[(size_t)j * w + i] = 0;
					continue;
				}
				if (sx == 1 && sy == 1) {
					int px, py;
					uint32_t v;

					if (t->rot == 1) { px = ly; py = lx; }
					else if (t->rot == 2) { px = tw - 1 - lx; py = ly; }
					else { px = tw - 1 - ly; py = th - 1 - lx; }
					v = ((const uint32_t *)((const uint8_t *)t->cpu + (size_t)py * t->stride))[px];
					out[(size_t)j * w + i] = (v & 0xff00ff00u) | (v & 0xff) << 16 | (v >> 16 & 0xff);
				} else {
					uint32_t sr = 0, sg = 0, sb = 0, sa = 0, n = 0;

					for (ky = 0; ky < sy; ky++) {
						int lys = ly * sy + ky;

						for (kx = 0; kx < sx; kx++) {
							int lxs = lx * sx + kx, px, py;
							uint32_t v;

							if (t->rot == 1) { px = lys; py = lxs; }
							else if (t->rot == 2) { px = tw - 1 - lxs; py = lys; }
							else { px = tw - 1 - lys; py = th - 1 - lxs; }
							v = ((const uint32_t *)((const uint8_t *)t->cpu + (size_t)py * t->stride))[px];
							sb += v & 0xffu; sg += (v >> 8) & 0xffu;
							sr += (v >> 16) & 0xffu; sa += (v >> 24) & 0xffu;
							n++;
						}
					}
					out[(size_t)j * w + i] = ((sa / n) << 24) | ((sb / n) << 16) |
								 ((sg / n) << 8) | (sr / n);
				}
			}
		}
		return 0;
	}
	for (j = 0; j < h; j++) {
		int ty = t->y_up ? y + j : lh - 1 - (y + j);

		if (ty < 0 || ty >= lh) {
			memset(out + (size_t)j * w, 0, (size_t)w * 4);
			continue;
		}
		if (sx == 1 && sy == 1) {
			const uint32_t *row = (const uint32_t *)((const uint8_t *)t->cpu + (size_t)ty * t->stride);

			for (i = 0; i < w; i++) {
				int tx = x + i;
				uint32_t v = tx >= 0 && tx < lw ? row[tx] : 0;

				out[(size_t)j * w + i] = (v & 0xff00ff00u) | (v & 0xff) << 16 | (v >> 16 & 0xff);
			}
		} else {
			for (i = 0; i < w; i++) {
				int tx = x + i, kx, ky;
				uint32_t sr = 0, sg = 0, sb = 0, sa = 0, n = 0;

				if (tx < 0 || tx >= lw) {
					out[(size_t)j * w + i] = 0;
					continue;
				}
				for (ky = 0; ky < sy; ky++) {
					const uint32_t *row = (const uint32_t *)((const uint8_t *)t->cpu +
							       (size_t)(ty * sy + ky) * t->stride);

					for (kx = 0; kx < sx; kx++) {
						uint32_t v = row[tx * sx + kx];

						sb += v & 0xffu; sg += (v >> 8) & 0xffu;
						sr += (v >> 16) & 0xffu; sa += (v >> 24) & 0xffu;
						n++;
					}
				}
				out[(size_t)j * w + i] = ((sa / n) << 24) | ((sb / n) << 16) |
							 ((sg / n) << 8) | (sr / n);
			}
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
	    !unit_tex(c, c->active_texture - GL_TEXTURE0)->generate_mipmap &&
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
				t->gen++;
				tex_check_complete(t);
				c->state_dirty |= 2;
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
		{
			/* our own tight image: none of the client's unpack state applies */
			GLint al = c->unpack_align, rl = c->unpack_row_length, sr = c->unpack_skip_rows, sp = c->unpack_skip_pixels;

			c->unpack_align = 1;
			c->unpack_row_length = c->unpack_skip_rows = c->unpack_skip_pixels = 0;
			glTexImage2D(target, level, ifmt, w, h, 0, ifmt, GL_UNSIGNED_BYTE, conv);
			c->unpack_align = al; c->unpack_row_length = rl; c->unpack_skip_rows = sr; c->unpack_skip_pixels = sp;
		}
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
	if (!t->store || pixfmt_is_pvrtc(t->fmt))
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
	t->gen++;
	c->state_dirty |= 2;
}

GL_API void GL_APIENTRY glTexParameterfv(GLenum target, GLenum pname, const GLfloat *v)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);

	if (target == GL_TEXTURE_2D && pname == GL_TEXTURE_CROP_RECT_OES) {
		int i;

		for (i = 0; i < 4; i++)
			t->crop_rect[i] = (GLint)(v[i] < 0.f ? v[i] - 0.5f : v[i] + 0.5f);
		return;
	}
	glTexParameteri(target, pname, (GLint)v[0]);
}

GL_API void GL_APIENTRY glTexParameteriv(GLenum target, GLenum pname, const GLint *v)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);

	if (target == GL_TEXTURE_2D && pname == GL_TEXTURE_CROP_RECT_OES) {
		memcpy(t->crop_rect, v, sizeof(t->crop_rect));
		return;
	}
	glTexParameteri(target, pname, v[0]);
}

GL_API void GL_APIENTRY glTexParameterx(GLenum target, GLenum pname, GLfixed v)
{
	glTexParameteri(target, pname, pname == GL_GENERATE_MIPMAP ? (v != 0) : (GLint)v);
}

GL_API void GL_APIENTRY glTexParameterxv(GLenum target, GLenum pname, const GLfixed *v)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = unit_tex(c, c->active_texture - GL_TEXTURE0);

	if (target == GL_TEXTURE_2D && pname == GL_TEXTURE_CROP_RECT_OES) {
		int i;

		for (i = 0; i < 4; i++)
			t->crop_rect[i] = v[i] >> 16;
		return;
	}
	glTexParameterx(target, pname, v[0]);
}

GL_API void GL_APIENTRY glGetTexParameterfv(GLenum target, GLenum pname, GLfloat *v)
{
	GLint iv[4] = { 0 };
	GLenum err = gl_cur->error;
	int i, n = pname == GL_TEXTURE_CROP_RECT_OES ? 4 : 1;

	glGetTexParameteriv(target, pname, iv);
	if (gl_cur->error != err)
		return;
	for (i = 0; i < n; i++)
		v[i] = (GLfloat)iv[i];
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
	case GL_TEXTURE_CROP_RECT_OES: memcpy(v, t->crop_rect, sizeof(t->crop_rect)); break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glGetTexParameterxv(GLenum target, GLenum pname, GLfixed *v)
{
	GLenum err = gl_cur->error;
	GLint iv[4] = { 0 };
	int i;

	glGetTexParameteriv(target, pname, iv);
	if (gl_cur->error != err)
		return;
	if (pname == GL_TEXTURE_CROP_RECT_OES) {
		for (i = 0; i < 4; i++)
			v[i] = iv[i] * 65536;
	} else {
		v[0] = pname == GL_GENERATE_MIPMAP ? (iv[0] ? 0x10000 : 0) : (GLfixed)iv[0];
	}
}

/* --------------------------------------------------------------- env */

static int comb_op_valid(GLenum op, int alpha)
{
	switch (op) {
	case GL_REPLACE: case GL_MODULATE: case GL_ADD:
	case GL_ADD_SIGNED: case GL_INTERPOLATE: case GL_SUBTRACT:
		return 1;
	case GL_DOT3_RGB: case GL_DOT3_RGBA:
		return !alpha;
	default:
		return 0;
	}
}

static int comb_src_valid(GLenum s)
{
	return s == GL_TEXTURE || s == GL_CONSTANT || s == GL_PRIMARY_COLOR || s == GL_PREVIOUS;
}

static int comb_operand_valid(GLenum op, int alpha)
{
	if (op == GL_SRC_ALPHA || op == GL_ONE_MINUS_SRC_ALPHA)
		return 1;
	if (!alpha && (op == GL_SRC_COLOR || op == GL_ONE_MINUS_SRC_COLOR))
		return 1;
	return 0;
}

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
		c->tex_env_color_abgr[u] = pack_abgr(c->tex_env_color[u][0], c->tex_env_color[u][1],
						     c->tex_env_color[u][2], c->tex_env_color[u][3]);
		break;
	case GL_COMBINE_RGB:
		if (!comb_op_valid((GLenum)v[0], 0))
			GL_ERR(GL_INVALID_ENUM);
		c->tex_env_combine_rgb[u] = (GLenum)v[0];
		break;
	case GL_COMBINE_ALPHA:
		if (!comb_op_valid((GLenum)v[0], 1))
			GL_ERR(GL_INVALID_ENUM);
		c->tex_env_combine_alpha[u] = (GLenum)v[0];
		break;
	case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB:
		if (!comb_src_valid((GLenum)v[0]))
			GL_ERR(GL_INVALID_ENUM);
		c->tex_env_src_rgb[u][pname - GL_SRC0_RGB] = (GLenum)v[0];
		break;
	case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA:
		if (!comb_src_valid((GLenum)v[0]))
			GL_ERR(GL_INVALID_ENUM);
		c->tex_env_src_alpha[u][pname - GL_SRC0_ALPHA] = (GLenum)v[0];
		break;
	case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB:
		if (!comb_operand_valid((GLenum)v[0], 0))
			GL_ERR(GL_INVALID_ENUM);
		c->tex_env_op_rgb[u][pname - GL_OPERAND0_RGB] = (GLenum)v[0];
		break;
	case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA:
		if (!comb_operand_valid((GLenum)v[0], 1))
			GL_ERR(GL_INVALID_ENUM);
		c->tex_env_op_alpha[u][pname - GL_OPERAND0_ALPHA] = (GLenum)v[0];
		break;
	case GL_RGB_SCALE:
		if (v[0] != 1.f && v[0] != 2.f && v[0] != 4.f)
			GL_ERR(GL_INVALID_VALUE);
		c->tex_env_rgb_scale[u] = v[0];
		break;
	case GL_ALPHA_SCALE:
		if (v[0] != 1.f && v[0] != 2.f && v[0] != 4.f)
			GL_ERR(GL_INVALID_VALUE);
		c->tex_env_alpha_scale[u] = v[0];
		break;
	default:
		GL_ERR(GL_INVALID_ENUM);
	}
	c->state_dirty |= 2;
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
	case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB:
		v[0] = (float)c->tex_env_src_rgb[u][pname - GL_SRC0_RGB]; break;
	case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA:
		v[0] = (float)c->tex_env_src_alpha[u][pname - GL_SRC0_ALPHA]; break;
	case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB:
		v[0] = (float)c->tex_env_op_rgb[u][pname - GL_OPERAND0_RGB]; break;
	case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA:
		v[0] = (float)c->tex_env_op_alpha[u][pname - GL_OPERAND0_ALPHA]; break;
	case GL_RGB_SCALE: v[0] = c->tex_env_rgb_scale[u]; break;
	case GL_ALPHA_SCALE: v[0] = c->tex_env_alpha_scale[u]; break;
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
	GLenum err = gl_cur->error;
	float f[4] = { 0, 0, 0, 0 };

	glGetTexEnvfv(target, pname, f);
	if (gl_cur->error != err)
		return;
	if (pname == GL_TEXTURE_ENV_COLOR) {
		v[0] = gl_f2x(f[0]); v[1] = gl_f2x(f[1]);
		v[2] = gl_f2x(f[2]); v[3] = gl_f2x(f[3]);
	} else if (pname == GL_RGB_SCALE || pname == GL_ALPHA_SCALE) {
		v[0] = gl_f2x(f[0]);
	} else {
		v[0] = (GLfixed)(GLint)f[0];
	}
}
