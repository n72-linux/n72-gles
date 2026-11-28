/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite tile-accelerator backend.
 *
 * Builds the TA word stream for passthrough screen-space vertices and submits
 * it with DRM_IOCTL_APPLE_MBX_TA_FRAME: one scene per frame (or per glFlush /
 * glFinish / glReadPixels / texture hazard, later scenes loading the colour and
 * depth buffers left by earlier ones).
 *
 * Word encodings:
 *   state block   0x10000000 | present bits: 0 ISP, 1 TSP, 2 tex unit 0 (3
 *                 words), 4 region clip, 5 VGP input format, 6 blend state
 *   ISP           31:29 src blend, 28:26 dst blend, 25 blend unit, 24/23 fog,
 *                 22 Gouraud, 21 always set, 19:17 texture passes, 14:13
 *                 object type (01 translucent, 10 punch-through), 11:9 depth
 *                 func (GL order), 8 no colour write, 7 no depth write, 5
 *                 src alpha saturate, 4:3 blend equation
 *   TSP           31:29 alpha func, 28:21 alpha ref, 20:0 BLEND env colour
 *   primitive     31:28 type (4 strip, 7 list, 6 line strip, e points), 27
 *                 always, 19:18 cull (0x40000 CCW on screen, 0x80000 CW),
 *                 17 default, 16:0 polygon offset (16 = negative); then
 *                 (lines/points) float half width/size, then the VGP enables
 *                 word 0xb00e4000; vertices 0, x, y, z, colour[, u, v]; 2
 *                 ends a primitive inside a block, 3 ends the block
 *
 * Hardware transform & lighting (draw_tl):
 * object-space vertices straight from the client arrays, transformed, lit
 * and clipped by the VGPLite vertex processor:
 *   0x80000004, def              section slot 2: start/end address, constant page hint
 *   0x90000000 | first << 16 | last, 2 words per instruction
 *   0xa0000000 | first << 16 | last, 4 floats per constant register
 *   state block   bit 5 word = input format (a nibble per input register:
 *                 v0 position, v1 normal, v2 colour, v3 texture coordinates),
 *                 bit 7 the six window transform words, bit 8 1e-5f
 *   primitive     header (4 strip, 5 fan, 7 list) | cull bits, then
 *                 0xf0020004 (clipping on, first section 2, sections 0x4);
 *                 vertices 0, then the words of v0, v1, v2, v3 as declared
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <drm/apple_mbx_drm.h>
#include "be_mbx_priv.h"
#include <n72mbxmem.h>
#include "pixfmt.h"

/* texture combine words [unit][class][env] */
static const uint32_t combine_tab[2][5][5] = {
	{
		{ 0xc6084610, 0xc6087610, 0xc6084610, 0xc6087610, 0xc6084610 },	/* A8 */
		{ 0x86086610, 0xd6086610, 0x84e06610, 0xd6086610, 0xc6806610 },	/* L8 */
		{ 0x86084610, 0xd6086610, 0x84e04610, 0xd6087610, 0xc6804610 },	/* LA88 */
		{ 0x86086610, 0xd6086610, 0x84e06610, 0xd6086610, 0xc6806610 },	/* RGB */
		{ 0x86084610, 0xb1846610, 0x84e04610, 0xd6087610, 0xc6804610 },	/* RGBA */
	},
	{
		{ 0xce084e10, 0xce087610, 0xce084e10, 0xce087610, 0xce084e10 },	/* A8 */
		{ 0x8e086e10, 0xd6086e10, 0x8ce06e10, 0xd6086e10, 0xce806e10 },	/* L8 */
		{ 0x8e084e10, 0xd6086e10, 0x8ce04e10, 0xd6087610, 0xce804e10 },	/* LA88 */
		{ 0x8e086e10, 0xd6086e10, 0x8ce06e10, 0xd6086e10, 0xce806e10 },	/* RGB */
		{ 0x8e084e10, 0xb3846e10, 0x8ce04e10, 0xd6087610, 0xce804e10 },	/* RGBA */
	},
};

static const uint32_t texfmt_bits[] = {
	[BE_TEX_ARGB8888] = 0x18000, [BE_TEX_RGB565] = 0x04000, [BE_TEX_ARGB4444] = 0x08000,
	[BE_TEX_ARGB1555] = 0x00000, [BE_TEX_A8] = 0x14000, [BE_TEX_L8] = 0x14000, [BE_TEX_LA88] = 0x10000,
	[BE_TEX_PVRTC2] = 0x20000, [BE_TEX_PVRTC4] = 0x38000,
};

uint64_t mbx_now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

int mbx_env_int(const char *n, int def)
{
#if defined(N72_HOST) || defined(N72_GLES_DEBUG)
	const char *e = getenv(n);

	return e ? (int)strtol(e, NULL, 0) : def;
#else
	(void)n;
	return def;
#endif
}

/* ----------------------------------------------------------- the stream */

static int ta_ring_alloc(struct mbx_backend *m, unsigned idx, uint32_t cap_words)
{
	struct mbx_buf nb;
	uint32_t size = (cap_words * 4 + 4095u) & ~4095u;

	if (mbx_alloc(m->fd, size, MBX_ALLOC_CONTIG | MBX_ALLOC_CACHED | MBX_ALLOC_NO_GPU, &nb))
		return -1;
	if (m->ta_ring[idx].cpu) {
		if (idx == m->ta_ring_idx && m->nwords)
			memcpy(nb.cpu, m->ta_ring[idx].cpu, (size_t)m->nwords * 4);
		mbx_free(m->fd, &m->ta_ring[idx]);
	}
	m->ta_ring[idx] = nb;
	m->ta_ring_cap[idx] = cap_words;
	if (idx == m->ta_ring_idx) {
		m->words = nb.cpu;
		m->cap = cap_words;
	}
	return 0;
}

int mbx_reserve(struct mbx_backend *m, uint32_t n)
{
	if (m->nwords + n > m->cap) {
		uint32_t cap = m->cap ? m->cap * 2 : (TA_INITIAL_WORDS < m->max_words ? TA_INITIAL_WORDS : m->max_words);

		while (cap < m->nwords + n)
			cap *= 2;
		if (cap > m->max_words)
			return -1;
		if (ta_ring_alloc(m, m->ta_ring_idx, cap))
			return -1;
	}
	return 0;
}

void mbx_end_block(struct mbx_backend *m)
{
	if (m->block_tris) {
		put(m, 3);
		m->block_tris = 0;
	}
	m->block_strip = 0;
}

/* Scene start: region clip control, followed by the hardware dummy triangle. */
static void preamble(struct mbx_backend *m)
{
	m->nwords = 0;
	mbx_reserve(m, 64);
	put(m, 0x10000010); put(m, 0);
	put(m, 0x10000073); put(m, 0x22200e00); put(m, TSP_PLAIN); put(m, 0); put(m, FMT_XYZC); put(m, 0);
	put(m, HDR_LIST); put(m, VGP_ENABLES);
	put(m, 0); put(m, fbits(-2.f)); put(m, 0); put(m, 0); put(m, 0);
	put(m, 0); put(m, fbits(-2.f)); put(m, fbits(1.f)); put(m, 0); put(m, 0);
	put(m, 0); put(m, fbits(-1.f)); put(m, 0); put(m, 0); put(m, 0);
	put(m, 3);
	m->preamble_words = m->nwords;
#ifdef N72_GLES_DEBUG
	if (m->opt_stats)
		m->t_scene = mbx_now_us();
#endif
	m->drew = 0;
	m->scene_depth = 0;
	m->have_state = 0;
	m->last_ntex = 0;
	m->fog_color_sent = 0;
	m->b.state_epoch++;
	m->block_tris = 0;
	m->block_strip = 0;
	m->sc_sent = 0;
	m->full_clear_first = 0;
	m->bg_clear = 0;
	m->bb_w = m->bb_h = 0;
	m->clear_first = 0;
	/* nothing is known about the vertex processor's program and constants in a new scene */
	memset(m->tl_slot, 0, sizeof(m->tl_slot));
	m->tl_slots_used = 0;
	m->tl_addr_next = TL_ADDR;
	m->tl_vp_ok = 0;
	memset(m->tl_const_ok, 0, sizeof(m->tl_const_ok));
}

static void emit_state(struct mbx_backend *m, uint32_t isp, uint32_t tsp, const uint32_t *tex,
		       int ntex, uint32_t fmt)
{
	int same_tex = 1;

	if (ntex != m->last_ntex)
		same_tex = 0;
	else if (ntex >= 1 && (tex[0] != m->last_tex[0] || tex[1] != m->last_tex[1] || tex[2] != m->last_tex[2]))
		same_tex = 0;
	else if (ntex >= 2 && (tex[3] != m->last_tex[3] || tex[4] != m->last_tex[4] || tex[5] != m->last_tex[5]))
		same_tex = 0;
	if (m->have_state && isp == m->last_isp && tsp == m->last_tsp && fmt == m->last_fmt && same_tex)
		return;
	mbx_end_block(m);
	mbx_reserve(m, 24);
	put(m, 0x10000000u | 0x63u | (ntex >= 1 ? 0x4u : 0) | (ntex >= 2 ? 0x8u : 0));
	put(m, isp);
	put(m, tsp);
	if (ntex >= 1) {
		put(m, tex[0]);
		put(m, tex[1]);
		put(m, tex[2]);
		m->last_tex[0] = tex[0];
		m->last_tex[1] = tex[1];
		m->last_tex[2] = tex[2];
	}
	if (ntex >= 2) {
		put(m, tex[3]);
		put(m, tex[4]);
		put(m, tex[5]);
		m->last_tex[3] = tex[3];
		m->last_tex[4] = tex[4];
		m->last_tex[5] = tex[5];
	}
	put(m, fmt);
	put(m, 0);
	m->last_isp = isp;
	m->last_tsp = tsp;
	m->last_fmt = fmt;
	m->last_ntex = ntex;
	m->have_state = 1;
}

/* Draw-mask rectangle (hardware scissor): bit 12 of the ISP word enables drawing inside. */
static void mask_rect(struct mbx_backend *m, int enable, float x, float y, float w, float h, int fullscreen_tri)
{
	mbx_end_block(m);
	mbx_reserve(m, 32);
	put(m, 0x10000073); put(m, ISP_MASK_RECT | (enable ? 0x1000 : 0)); put(m, TSP_PLAIN); put(m, 0);
	put(m, FMT_XYZ); put(m, 0);
	put(m, HDR_STRIP); put(m, VGP_ENABLES);
	if (fullscreen_tri) {
		put(m, 0); put(m, fbits(0)); put(m, fbits(0)); put(m, fbits(1.f));
		put(m, 0); put(m, fbits(2 * w)); put(m, fbits(0)); put(m, fbits(1.f));
		put(m, 0); put(m, fbits(0)); put(m, fbits(2 * h)); put(m, fbits(1.f));
	} else {
		put(m, 0); put(m, fbits(x)); put(m, fbits(y)); put(m, fbits(1.f));
		put(m, 0); put(m, fbits(x)); put(m, fbits(y + h)); put(m, fbits(1.f));
		put(m, 0); put(m, fbits(x + w)); put(m, fbits(y)); put(m, fbits(1.f));
		put(m, 0); put(m, fbits(x + w)); put(m, fbits(y + h)); put(m, fbits(1.f));
	}
	put(m, 3);
	m->have_state = 0;	/* the mask's state block replaced ours */
	m->b.state_epoch++;
}


static void apply_scissor(struct mbx_backend *m, const struct be_state *s)
{
	struct be_target *t = m->b.target;

	if (s->scissor_w <= 0) {
		if (m->sc_sent) {	/* back to everything */
			mask_rect(m, 1, 0, 0, (float)t->width, (float)t->height, 1);
			m->sc_sent = 0;
		}
		return;
	}
	if (m->sc_sent && m->sc_x == s->scissor_x && m->sc_y == s->scissor_y &&
	    m->sc_w == s->scissor_w && m->sc_h == s->scissor_h)
		return;
	mask_rect(m, 0, 0, 0, (float)t->width, (float)t->height, 1);
	mask_rect(m, 1, (float)s->scissor_x, (float)s->scissor_y, (float)s->scissor_w, (float)s->scissor_h, 0);
	m->sc_x = s->scissor_x; m->sc_y = s->scissor_y; m->sc_w = s->scissor_w; m->sc_h = s->scissor_h;
	m->sc_sent = 1;
}

/* ----------------------------------------------------------- textures */

static int mbx_level_stride(const struct gl_texture *t, int level)
{
	int w = t->sw >> level;

	return w < 16 ? 16 : w;
}

static uint32_t mbx_tex_index(const struct gl_texture *t, int level, int x, int y)
{
	if (t->twiddled) {
		int lw = t->lw - level, lh = t->lh - level;

		return pixfmt_twiddle(x, y, lw < 0 ? 0 : lw, lh < 0 ? 0 : lh);
	}
	return (uint32_t)y * mbx_level_stride(t, level) + x;
}

static int mbx_tex_alloc(struct backend *b, struct gl_texture *t)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct mbx_buf buf;
	int pvrtc = pixfmt_is_pvrtc(t->fmt);
	int twiddled = pvrtc || (m->opt_twiddle && !t->rt), i, ww, hh;
	uint32_t off = 0, bpp = pixfmt_bpp(t->fmt);

	if (t->levels > 1 && (!m->opt_mipmap || !twiddled))
		t->levels = 1;	/* mip chains only with the twiddled layout (where their placement is known) */
	for (i = 0, ww = t->sw, hh = t->sh; i < t->levels; i++) {
		t->level_off[i] = off;
		if (pvrtc)
			off += pvrtc_level_bytes(t->fmt, ww, hh);
		else
			off += (uint32_t)(twiddled ? ww * hh : (ww < 16 ? 16 : ww) * hh) * bpp;
		ww = ww > 1 ? ww / 2 : 1;
		hh = hh > 1 ? hh / 2 : 1;
	}
	t->store_size = off;
	/* render targets (FBO attachments) uncached: the CPU reads what the GPU wrote */
	if (mbx_alloc(m->fd, (off + 4095) & ~4095u, t->rt ? 0 : MBX_ALLOC_CACHED, &buf))
		return -1;
	t->store = buf.cpu;
	t->gpu = buf.gpu;
	t->handle = buf.handle;
	t->twiddled = twiddled;
	memset(t->store, 0, off);
	return 0;
}

static void mbx_tex_sync(struct backend *b, struct gl_texture *t);

static void mbx_tex_free(struct backend *b, struct gl_texture *t)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct mbx_buf buf = { .cpu = t->store, .gpu = t->gpu, .handle = t->handle,
			       .size = (t->store_size + 4095) & ~4095u, .cached = !t->rt };

	if (b->frame_open && t->used_frame == b->frame_id)
		b->ops->flush(b);
	mbx_tex_sync(b, t);	/* the memory must outlive the render that samples it */
	mbx_free(m->fd, &buf);
	t->store = NULL;
}

/*
 * Asynchronous frames (MBX_TA_ASYNC, N72_GLES_ASYNC=1, the default): the
 * ioctl returns after the TA phase and the GPU renders while the CPU goes
 * on. The kernel runs one job at a time and makes the next GPU operation
 * wait, so only CPU access to GPU memory has to wait here: texture writes,
 * target reads, glFinish and presenting (mbx_gpu_sync). One render runs at
 * a time for the whole process (one GPU), hence process-wide state.
 */
static pthread_mutex_t mbx_submit_lock = PTHREAD_MUTEX_INITIALIZER;
static int async_fd = -1;
static uint32_t async_seq;	/* the job still rendering, 0: none */
/*
 * The frames (backend.frame_id) of the last submissions: the kernel queues
 * asynchronous frames (apple-mbx: MBX_TA_QUEUE, three of them) and a
 * submission waits for a free slot, so a frame submitted longer ago than
 * that is complete; twice as many are remembered here, to be on the safe
 * side of a kernel with a longer queue. 0: none.
 */
#define ASYNC_FRAMES	8
static uint32_t async_frames[ASYNC_FRAMES];
static unsigned async_frames_at;
static uint32_t async_fenced_gpu;	/* the running job's target, fenced for the display (0: not) */

#ifdef N72_GLES_DEBUG
/*
 * N72_GLES_VGP_STATS=1 prints every 120 frames where frame time went, averaged:
 * submit ioctls, explicit GPU waits, and remaining CPU work.
 */
static struct {
	int on;				/* -1: not read yet */
	uint64_t last_end;
	uint32_t frames, scenes, sprites0;
	uint64_t frame_us, ioctl_us, ta_us, sync_us;
} tline = { -1, 0, 0, 0, 0, 0, 0, 0, 0 };

static int tline_on(void)
{
	if (tline.on < 0)
		tline.on = getenv("N72_GLES_VGP_STATS") != NULL;
	return tline.on;
}

static void tline_frame(void)
{
	uint64_t now = mbx_now_us();
	uint32_t n;

	if (tline.last_end) {
		tline.frame_us += now - tline.last_end;
		tline.frames++;
	}
	tline.last_end = now;
	n = tline.frames;
	if (n < 120)
		return;
	fprintf(stderr, "n72-gles timeline: %.1f ms a frame = submit %.1f (TA %.1f, copy and queue %.1f) + "
		"GPU waits %.1f + the rest %.1f; %.2f scenes and %.0f sprites a frame\n",
		tline.frame_us / 1000.0 / n, tline.ioctl_us / 1000.0 / n, tline.ta_us / 1000.0 / n,
		(tline.ioctl_us > tline.ta_us ? tline.ioctl_us - tline.ta_us : 0) / 1000.0 / n, tline.sync_us / 1000.0 / n,
		((double)tline.frame_us - (double)tline.ioctl_us - (double)tline.sync_us) / 1000.0 / n, (double)tline.scenes / n,
		(double)(gl_sprite_draws - tline.sprites0) / n);
	tline.sprites0 = gl_sprite_draws;
	tline.frames = tline.scenes = 0;
	tline.frame_us = tline.ioctl_us = tline.ta_us = tline.sync_us = 0;
}
#endif

static void mbx_gpu_sync_locked(void)
{
	struct mbx_wait w = { 0 };
#ifdef N72_GLES_DEBUG
	uint64_t t0;
#endif

	if (!async_seq)
		return;
#ifdef N72_GLES_DEBUG
	t0 = tline_on() ? mbx_now_us() : 0;
#endif
	w.wait_seq = async_seq;
	w.timeout_ms = 1000;
	if (mbx_wait_jobs(async_fd, &w))
		fprintf(stderr, "be_mbx: waiting for frame %u failed: %s\n", async_seq, strerror(errno));
#ifdef N72_GLES_DEBUG
	if (t0)
		tline.sync_us += mbx_now_us() - t0;
#endif
	__atomic_store_n(&async_seq, 0u, __ATOMIC_RELEASE);
	async_fenced_gpu = 0;
	memset(async_frames, 0, sizeof(async_frames));
}

static void mbx_gpu_sync(void)
{
	if (!__atomic_load_n(&async_seq, __ATOMIC_ACQUIRE))
		return;
	pthread_mutex_lock(&mbx_submit_lock);
	mbx_gpu_sync_locked();
	pthread_mutex_unlock(&mbx_submit_lock);
}

/*
 * Frame ids are unique in the process (textures of a share group record
 * the frame that used them, whichever backend drew it), never 0.
 */
static uint32_t next_frame_id(void)
{
	static uint32_t ctr;
	uint32_t id = __atomic_add_fetch(&ctr, 1u, __ATOMIC_RELAXED);

	if (!id)
		id = __atomic_add_fetch(&ctr, 1u, __ATOMIC_RELAXED);
	return id;
}

/*
 * The CPU is about to write or free a texture's store. Only frames the
 * kernel has not finished can still read it: those are among the last few
 * submitted (async_frames: queued ones have not even been tiled yet). A
 * texture none of them used needs no wait. Render-target textures are also
 * written by the GPU (as a frame's target, by 2D copies): those wait for
 * whatever is queued or running.
 */
static void mbx_tex_sync(struct backend *b, struct gl_texture *t)
{
	unsigned i;

	(void)b;
	if (!__atomic_load_n(&async_seq, __ATOMIC_ACQUIRE))
		return;
	pthread_mutex_lock(&mbx_submit_lock);
	if (async_seq) {
		if (t->rt) {
			mbx_gpu_sync_locked();
		} else {
			for (i = 0; i < ASYNC_FRAMES; i++)
				if (async_frames[i] && async_frames[i] == t->used_frame) {
					mbx_gpu_sync_locked();
					break;
				}
		}
	}
	pthread_mutex_unlock(&mbx_submit_lock);
}

/*
 * About to present the buffer at @gpu: a frame still rendering into it has
 * a write fence the display waits for (MBX_TA_FENCE), so only an unfenced
 * one is waited for here. Overlaps a frame's render with the next one's CPU.
 */
static void mbx_be_sync_scanout(struct backend *b, uint32_t gpu)
{
	(void)b;
	if (!__atomic_load_n(&async_seq, __ATOMIC_ACQUIRE))
		return;
	pthread_mutex_lock(&mbx_submit_lock);
	if (!(async_seq && async_fenced_gpu && async_fenced_gpu == gpu))
		mbx_gpu_sync_locked();
	pthread_mutex_unlock(&mbx_submit_lock);
}

static void mbx_target_cpu_read(struct backend *b, struct be_target *t)
{
	mbx_gpu_sync();
	{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct mbx_buf buf = { .cpu = t->cpu, .gpu = t->gpu, .handle = t->handle,
			       .size = t->stride * t->height, .cached = 1 };

	if (t->cached)
		mbx_flush(m->fd, &buf, 0, t->stride * t->height);
	}
}

/* 2D engine copy: blit current target into a render-target texture */
static int mbx_copy_to_tex(struct backend *b, const struct be_target *src, int sx, int sy, int w, int h,
			   struct gl_texture *t)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t dstride = (uint32_t)(t->sw < 16 ? 16 : t->sw) * 4;
	uint32_t words[16] = {
		0xa0000000 | MBX_FMT_ARGB8888 | dstride, t->gpu,
		0x94000000 | MBX_FMT_ARGB8888 | src->stride, src->gpu,
		0x30000000 | (uint32_t)sx << 14 | (uint32_t)sy, 0x60800200, 0x8000cccc, 0xffffffff,
		0, (uint32_t)w << 16 | (uint32_t)h,
		0x70000000, 0x70000000, 0x70000000, 0x70000000, 0x70000000, 0x70000000,
	};

	if (!t->rt || !t->gpu || !src->gpu || dstride > 0x7fff || src->stride > 0x7fff)
		return -1;
	return mbx_submit_2d(m->fd, words, 16, 0) < 0 ? -1 : 0;
}

static void mbx_tex_dirty(struct backend *b, struct gl_texture *t)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct mbx_buf buf = { .cpu = t->store, .gpu = t->gpu, .handle = t->handle,
			       .size = t->store_size, .cached = !t->rt };

	mbx_clean(m->fd, &buf, 0, t->store_size);
}

/*
 * Build a hardware TSP combine word (word 3 of a texture unit state) for GL_COMBINE.
 * Hardware computes (A * B) <op> (C * D) separately for Color [31:15] and Alpha [14:0].
 */
static inline uint32_t comb_a_rgb(uint32_t src)
{
	return src == 3 ? 0u : src;	/* CONST->0, PREV->1, TEX->2 */
}

static uint32_t mbx_combine_word(int unit, const struct be_tex_combine *cb, int *use_env, int *is_dot3)
{
	uint32_t s[3], o[3], cw = 0, aw = 0;
	uint32_t a = 3, b = 0, c = 3, d = 0, inv = 0, op = cb->rgb_scale;
	int k, nargs = cb->rgb_op == 0 ? 1 : cb->rgb_op == 4 ? 3 : 2;

	for (k = 0; k < 3; k++) {
		s[k] = (!unit && cb->src_rgb[k] == 1) ? 0u : cb->src_rgb[k];
		o[k] = cb->op_rgb[k];
		if (k < nargs && s[k] == 3)
			*use_env = 1;
	}
	switch (cb->rgb_op) {
	case 0:	/* REPLACE */
		a = 3; b = (o[0] >= 2 ? 4u : 0u) | s[0]; c = 3; d = 0;
		inv = (uint32_t)((o[0] & 1u) << 2) | 2u;	/* invB=inv0, invC=1 */
		break;
	case 1:	/* MODULATE */
	case 6:	/* DOT3_RGB */
	case 7: {	/* DOT3_RGBA */
		int ca0 = (s[0] != 0 && o[0] < 2), ca1 = (s[1] != 0 && o[1] < 2);
		uint32_t u0 = s[0], op0 = o[0], u1 = s[1], op1 = o[1];

		if (!ca0 && ca1) {
			u0 = s[1]; op0 = o[1];
			u1 = s[0]; op1 = o[0];
			ca0 = 1;
		}
		if (ca0) {
			a = comb_a_rgb(u0);
			b = (op1 >= 2 ? 4u : 0u) | u1;
			c = 3;
			d = cb->rgb_op == 6 ? 3u : cb->rgb_op == 7 ? 1u : 0u;
			inv = (uint32_t)((op0 & 1u) << 3) | (uint32_t)((op1 & 1u) << 2) | 2u;
		} else {
			/* primary RGB * something (including primary * primary) */
			if (u0 != 0 && u1 == 0 && op1 < 2) {
				uint32_t ts = u0, to = op0; u0 = u1; op0 = op1; u1 = ts; op1 = to;
			}
			a = 3; b = 0; c = u0;
			d = (op1 >= 2 ? 4u : 0u) | u1;
			inv = 8u | (uint32_t)((op0 & 1u) << 1) | (op1 & 1u);	/* invA=1 -> 0 + C*D */
			if (cb->rgb_op >= 6) {
				/* DOT3 with PRIM as arg0: swap into TEX slot not needed, A=3,invA=1 */
				op = cb->rgb_scale;
			}
		}
		if (cb->rgb_op >= 6)
			*is_dot3 = 1;
		break;
	}
	case 2:	/* ADD */
	case 3:	/* ADD_SIGNED */
	case 5:	/* SUBTRACT */
		a = 3; b = (o[0] >= 2 ? 4u : 0u) | s[0];
		c = 3; d = (o[1] >= 2 ? 4u : 0u) | s[1];
		inv = (uint32_t)((o[0] & 1u) << 2) | (o[1] & 1u);
		if (cb->rgb_op == 3)
			op = 4u | cb->rgb_scale;
		else if (cb->rgb_op == 5)
			op = 3u;
		break;
	case 4: {	/* INTERPOLATE: s0*s2 + s1*(1-s2) */
		uint32_t ca0 = (s[0] != 0 && o[0] < 2), cc1 = (s[1] != 3 && o[1] < 2);
		uint32_t ca1 = (s[1] != 0 && o[1] < 2), cc0 = (s[0] != 3 && o[0] < 2);
		uint32_t b2 = (o[2] >= 2 ? 4u : 0u) | s[2], i2 = o[2] & 1u;

		if (ca0 && cc1) {
			a = comb_a_rgb(s[0]); b = b2; c = s[1]; d = b2;
			inv = (uint32_t)((o[0] & 1u) << 3) | (i2 << 2) | (uint32_t)((o[1] & 1u) << 1) | (i2 ^ 1u);
		} else if (ca1 && cc0) {
			a = comb_a_rgb(s[1]); b = b2; c = s[0]; d = b2;
			inv = (uint32_t)((o[1] & 1u) << 3) | ((i2 ^ 1u) << 2) | (uint32_t)((o[0] & 1u) << 1) | i2;
		} else {
			/* fallback modulate */
			a = 2; b = 0; c = 3; d = 0; inv = 2; op = 0;
		}
		break;
	}
	}
	cw = a << 30 | b << 27 | c << 25 | d << 22 | inv << 18 | (op & 7u) << 15;
	if (cb->rgb_op == 7)
		return cw | 0x0610u | (cb->rgb_scale & 3u);

	nargs = cb->alpha_op == 0 ? 1 : cb->alpha_op == 4 ? 3 : 2;
	for (k = 0; k < 3; k++) {
		s[k] = (!unit && cb->src_alpha[k] == 1) ? 0u : cb->src_alpha[k];
		o[k] = cb->op_alpha[k];
		if (k < nargs && s[k] == 3)
			*use_env = 1;
	}
	a = 3; b = 0; c = 3; d = 0; inv = 0; op = cb->alpha_scale;
	switch (cb->alpha_op) {
	case 0:	/* REPLACE */
		a = 3; b = s[0]; c = 3; d = 0;
		inv = (uint32_t)((o[0] & 1u) << 2) | 2u;
		break;
	case 1:	/* MODULATE */
		if (s[0] != 3) {
			a = s[0]; b = s[1]; c = 3; d = 0;
			inv = (uint32_t)((o[0] & 1u) << 3) | (uint32_t)((o[1] & 1u) << 2) | 2u;
		} else if (s[1] != 3) {
			a = s[1]; b = s[0]; c = 3; d = 0;
			inv = (uint32_t)((o[1] & 1u) << 3) | (uint32_t)((o[0] & 1u) << 2) | 2u;
		} else {
			a = 3; b = 3; c = 3; d = 0;
			inv = (uint32_t)((o[0] & 1u) << 2) | 2u;
		}
		break;
	case 2:	/* ADD */
	case 3:	/* ADD_SIGNED */
	case 5:	/* SUBTRACT */
		a = 3; b = s[0]; c = 3; d = s[1];
		inv = (uint32_t)((o[0] & 1u) << 2) | (o[1] & 1u);
		if (cb->alpha_op == 3)
			op = 4u | cb->alpha_scale;
		else if (cb->alpha_op == 5)
			op = 3u;
		break;
	case 4: {	/* INTERPOLATE */
		uint32_t u0 = s[0], u1 = s[1], u2 = s[2], i0 = o[0] & 1u, i1 = o[1] & 1u, i2 = o[2] & 1u;

		if (u0 != 3 && u1 != 3) {
			a = u0; b = u2; c = u1; d = u2;
			inv = (i0 << 3) | (i2 << 2) | (i1 << 1) | (i2 ^ 1u);
		} else {
			a = 2; b = 0; c = 3; d = 0; inv = 2; op = 0;
		}
		break;
	}
	}
	aw = a << 13 | b << 11 | c << 9 | d << 7 | inv << 3 | (op & 7u);
	return cw | aw;
}

static void tex_words(struct mbx_backend *m, const struct gl_texture *t, int unit, uint8_t mode,
		      const struct be_tex_combine *cb, uint32_t *w, int *passes, int *use_env)
{
	uint32_t w1, w2, min_bits = 0, d_adjust;
	int lw = t->lw, lh = t->lh;	/* storage is at least 8x8: the front end replicates smaller images */
	int stride = (!t->twiddled && t->linear_stride) ? t->linear_stride : mbx_level_stride(t, 0);
	int mip_ok = t->levels > 1 && t->twiddled &&
		     (t->mip_mask & ((1u << t->levels) - 1u)) == ((1u << t->levels) - 1u);
	int max_level = 0, is_dot3 = 0;

	w1 = (t->wrap_s == GL_CLAMP_TO_EDGE ? 2u << 30 : 0) | (t->wrap_t == GL_CLAMP_TO_EDGE ? 2u << 28 : 0);
	w1 |= (uint32_t)(lw - 3) << 24 | (uint32_t)(lh - 3) << 20 | texfmt_bits[t->fmt];
	if (!t->twiddled && (stride & 8))
		w1 |= 1;
	/* filters: bit 31 bilinear, 30 trilinear (2 passes), 29 mipmap */
	*passes = 1;
	if (mip_ok) {
		switch (t->min_filter) {
		case GL_NEAREST_MIPMAP_NEAREST: min_bits = 0x20000000; max_level = t->levels - 1; break;
		case GL_LINEAR_MIPMAP_NEAREST: min_bits = 0xa0000000; max_level = t->levels - 1; break;
		case GL_NEAREST_MIPMAP_LINEAR: min_bits = 0x40000000; max_level = t->levels - 1; *passes = 2; break;
		case GL_LINEAR_MIPMAP_LINEAR: min_bits = 0xc0000000; max_level = t->levels - 1; *passes = 2; break;
		case GL_LINEAR: min_bits = 0x80000000; break;
		default: break;
		}
	} else if (t->min_filter == GL_LINEAR || t->min_filter == GL_LINEAR_MIPMAP_NEAREST ||
		   t->min_filter == GL_LINEAR_MIPMAP_LINEAR) {
		min_bits = 0x80000000;
	}
	if (max_level > 0)
		w1 |= (uint32_t)(max_level & 15) << 9;
	if (t->mag_filter == GL_LINEAR)
		min_bits |= 0x80000000;
	/* D_ADJUST (LOD bias): 9 for twiddled (7 for trilinear), 7 for linear */
	d_adjust = (!t->twiddled || (min_bits & 0x40000000u)) ? 7u : 9u;
	w2 = min_bits | d_adjust << 25 | (t->gpu >> 7);
	if (!t->twiddled)
		w2 |= ((uint32_t)stride & 0x7f0) << 14;
	if (mode == 5) {
		w[2] = mbx_combine_word(unit, cb, use_env, &is_dot3);
		if (is_dot3)
			w1 |= 0x2000u;
	} else {
		if (mode == 2)
			*use_env = 1;
		w[2] = combine_tab[unit][t->texclass][mode];
	}
	w[0] = w1;
	w[1] = w2;
	(void)m;
}

/* ---------------------------------------------------------------- state */

static const uint8_t src_code[11] = { 0, 1, 0, 0, 4, 5, 6, 7, 2, 3, 0 };	/* be_state codes -> hardware */
static const uint8_t dst_code[11] = { 0, 1, 2, 3, 4, 5, 6, 7, 0, 0, 0 };

static uint32_t mbx_color_mask_bits(uint8_t dis)
{
	return ((dis & 8u) ? 0x100u : 0u) | ((dis & 1u) ? 0x80u : 0u) |
	       ((dis & 2u) ? 0x40u : 0u) | ((dis & 4u) ? 0x20u : 0u);
}

static int mbx_ensure_dummy_tex(struct mbx_backend *m)
{
	if (m->dummy_tex.cpu)
		return 0;
	if (mbx_alloc(m->fd, 4096, 0, &m->dummy_tex))
		return -1;
	memset(m->dummy_tex.cpu, 0xff, 4096);
	return 0;
}

static void build_words(struct mbx_backend *m, const struct be_state *s, uint32_t *isp, uint32_t *tsp,
			uint32_t *tex /* [6] */, int *ntex, uint32_t *fmt, uint32_t *hdr)
{
	uint32_t w = 0x200000;
	uint32_t cm_bits = mbx_color_mask_bits(s->color_disable);
	int partial_cm = cm_bits != 0 && cm_bits != 0x1e0u;
	int passes = 0, blend = (s->flags & BE_BLEND) != 0, use_env0 = 0, use_env1 = 0;

	*ntex = 0;
	if (s->flags & BE_SMOOTH)
		w |= 0x400000;
	if (s->flags & BE_LOGIC_OP) {
		uint32_t op = (uint32_t)(s->logic_op & 15u);

		w |= 0x40000000u | (op << 26);
		if (op == (uint32_t)(GL_NOOP - GL_CLEAR))
			w |= 0x100u;
		else if (op != (uint32_t)(GL_COPY - GL_CLEAR))
			w |= 0x2000u;
	} else if (blend) {
		uint32_t sc = src_code[s->blend_src], dc = dst_code[s->blend_dst];

		w |= 0x02000000 | sc << 29 | dc << 26;
		if (s->blend_src == 10)
			w |= 0x20;
		if (!(sc == 1 && dc == 0) && !(sc == 0 && dc == 1))
			w |= 0x2000;
	} else {
		w |= 0x22000000;
	}
	if (s->flags & BE_ALPHA_TEST) {
		w = (w & ~0x2000u) | 0x4000;
		*tsp = (uint32_t)s->alpha_func << 29 | (uint32_t)s->alpha_ref << 21;
	} else {
		*tsp = TSP_PLAIN;
	}
	if (s->flags & BE_TEXTURE) {
		int p0 = 1, p1 = 0;

		tex_words(m, s->tex, 0, s->tex_env, &s->combine[0], tex, &p0, &use_env0);
		tex[0] |= cm_bits;
		*ntex = 1;
		passes = p0;
		*fmt = FMT_XYZCUV;
		if ((s->flags & BE_TEXTURE1) && s->tex1) {
			tex_words(m, s->tex1, 1, s->tex1_env, &s->combine[1], tex + 3, &p1, &use_env1);
			tex[3] |= cm_bits;
			*ntex = 2;
			passes += p1;
			w |= 0x10000u;	/* dual-texture bit */
			*fmt = FMT_XYZCUV2;
		}
		w |= (uint32_t)passes << 17;
		if (use_env0 || use_env1) {	/* BLEND / CONSTANT: A6 R5 G5 B5 in TSP low 21 bits */
			uint32_t e = use_env1 ? s->env_color1 : s->env_color;

			*tsp |= (e >> 26) << 15 | ((e & 0xff) >> 3) << 10 | ((e >> 8 & 0xff) >> 3) << 5 |
				((e >> 16 & 0xff) >> 3);
		}
	} else if (partial_cm && mbx_ensure_dummy_tex(m) == 0) {
		tex[0] = 0xa0015600u | cm_bits;
		tex[1] = 0xae000000u | (m->dummy_tex.gpu >> 7);
		tex[2] = 0x86086610u;
		*ntex = 1;
		w |= 1u << 17;
		*fmt = FMT_XYZCUV;
	} else {
		*fmt = FMT_XYZC;
	}
	w |= (uint32_t)s->depth_func << 9;
	if (!(s->flags & BE_DEPTH_WRITE))
		w |= 0x80;
	if (!(s->flags & BE_COLOR_WRITE))
		w |= 0x100;
	if (partial_cm && !(w & 0x6000u) && (w & 0x180u) != 0x180u)
		w |= 0x2000u;
	*isp = w;

	*hdr = HDR_LIST;
	if (s->flags & BE_POLY_OFFSET) {
		int u = s->poly_offset;

		*hdr |= u < 0 ? 0x10000 | (uint32_t)(-u & 0xffff) : (uint32_t)(u & 0xffff);
	}
}

void mbx_state(struct backend *b, const struct be_state *s)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t isp, tsp, tex[6] = { 0 }, fmt, hdr;
	int ntex = 0, i;

	m->cur_state = *s;
	build_words(m, s, &isp, &tsp, tex, &ntex, &fmt, &hdr);
	m->cur_isp = isp;
	m->cur_tsp = tsp;
	m->cur_fmt = fmt;
	m->cur_ntex = ntex;
	for (i = 0; i < 6; i++)
		m->cur_tex[i] = tex[i];
	apply_scissor(m, s);
	if (hdr != m->last_hdr) {
		mbx_end_block(m);
		m->last_hdr = hdr;
	}
	if ((s->flags & BE_TEXTURE) && s->tex)
		s->tex->used_frame = b->frame_id;
	if ((s->flags & BE_TEXTURE1) && s->tex1)
		s->tex1->used_frame = b->frame_id;
}

/* ----------------------------------------------------------------- draw */

static inline void put_vertex(struct mbx_backend *m, const struct be_vertex *v, uint32_t fmt)
{
	put(m, 0);
	put(m, fbits(v->x));
	put(m, fbits(v->y));
	put(m, fbits(v->z));
	put(m, v->abgr);
	if (fmt == FMT_XYZCUV || fmt == FMT_XYZCUV2) {
		put(m, fbits(v->u));
		put(m, fbits(v->v));
		if (fmt == FMT_XYZCUV2) {
			put(m, fbits(v->u1));
			put(m, fbits(v->v1));
		}
	}
}

static void mbx_draw(struct backend *b, enum be_prim prim, const struct be_vertex *v, int n, float size)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t fmt = m->cur_fmt;
	int vw = fmt == FMT_XYZCUV2 ? 9 : fmt == FMT_XYZCUV ? 7 : 5, i;

	if (!b->frame_open)
		return;
	if (prim == BE_TRIANGLES) {
		if (mbx_reserve(m, (uint32_t)n * vw + n / 3 * 4 + 32))
			goto full;
	} else {
		uint32_t extra = prim == BE_LINES ? (uint32_t)n / 2 : 0;

		if ((prim == BE_POINTS && n < 1) || ((prim == BE_LINES || prim == BE_LINE_STRIP) && n < 2))
			return;
		if (mbx_reserve(m, (uint32_t)n * vw + extra + 32))
			goto full;
	}
	emit_state(m, m->cur_isp, m->cur_tsp, m->cur_ntex ? m->cur_tex : NULL, m->cur_ntex, fmt);
	m->drew = 1;
	bb_draw(m);
	if (prim != BE_TRIANGLES)
		bb_all(m);
#ifdef N72_GLES_DEBUG
	if (m->opt_state_stats && prim == BE_TRIANGLES) {
		/* screen area of this draw, for the state statistics */
		double area = 0;

		for (i = 0; i + 2 < n; i += 3)
			area += fabs((double)(v[i + 1].x - v[i].x) * (v[i + 2].y - v[i].y) -
				     (double)(v[i + 2].x - v[i].x) * (v[i + 1].y - v[i].y)) * 0.5;
		if (area >= 1)
			gl_state_stats(NULL, -(int)area);
	}
#endif
	switch (prim) {
	case BE_TRIANGLES:
		for (i = 0; i + 2 < n; i += 3) {
			/*
			 * A quad as two triangles (a b c)(a c d), as text and
			 * images come: one four-vertex strip b c a d instead
			 * (29 words rather than 42). Strip headers carry no
			 * cull or polygon offset bits, so only for plain list
			 * headers.
			 */
			if (m->opt_quad_strips && i + 5 < n && m->last_hdr == HDR_LIST &&
			    !memcmp(&v[i + 3], &v[i], sizeof(*v)) &&
			    !memcmp(&v[i + 4], &v[i + 2], sizeof(*v))) {
				if (m->block_tris && (!m->block_strip || m->opt_quad_strips == 2))
					mbx_end_block(m);
				if (!m->block_tris) {
					put(m, HDR_STRIP);
					put(m, VGP_ENABLES);
					m->block_strip = 1;
				} else {
					put(m, 2);	/* ends the strip inside the block */
				}
				/* b c a d: (b c a)(c a d) keeps the a-c diagonal and both
				 * windings (a b d c would split along b-d) */
				put_vertex(m, &v[i + 1], fmt);
				put_vertex(m, &v[i + 2], fmt);
				put_vertex(m, &v[i], fmt);
				put_vertex(m, &v[i + 5], fmt);
				m->block_tris += 2;
				i += 3;
				if (m->block_tris >= BLOCK_TRIS)
					mbx_end_block(m);
				continue;
			}
			if (m->block_strip)
				mbx_end_block(m);
			if (!m->block_tris) {
				put(m, m->last_hdr);
				put(m, VGP_ENABLES);
			}
			put_vertex(m, &v[i], fmt);
			put_vertex(m, &v[i + 1], fmt);
			put_vertex(m, &v[i + 2], fmt);
			if (++m->block_tris >= BLOCK_TRIS)
				mbx_end_block(m);
		}
		b->stat_tris += n / 3;
		break;
	case BE_LINES:
		mbx_end_block(m);
		put(m, HDR_LINE_STRIP | (m->last_hdr & 0x1ffffu));
		put(m, fbits(size * 0.5f));
		put(m, VGP_ENABLES);
		for (i = 0; i + 1 < n; i += 2) {
			if (i > 0)
				put(m, 2);
			put_vertex(m, &v[i], fmt);
			put_vertex(m, &v[i + 1], fmt);
		}
		put(m, 3);
		break;
	case BE_LINE_STRIP:
		mbx_end_block(m);
		put(m, HDR_LINE_STRIP | (m->last_hdr & 0x1ffffu));
		put(m, fbits(size * 0.5f));
		put(m, VGP_ENABLES);
		for (i = 0; i < n; i++)
			put_vertex(m, &v[i], fmt);
		put(m, 3);
		break;
	case BE_POINTS:
		mbx_end_block(m);
		put(m, HDR_POINTS | (m->last_hdr & 0x1ffffu));
		put(m, fbits(size * 0.5f));
		put(m, VGP_ENABLES);
		for (i = 0; i < n; i++)
			put_vertex(m, &v[i], fmt);
		put(m, 3);
		break;
	}
	return;
full:
	/* stream full: render what we have and continue in a new scene */
	mbx_end_block(m);
	b->ops->flush(b);
	if (mbx_reserve(m, (uint32_t)n * (uint32_t)vw + 64) == 0) {
		mbx_state(b, &m->cur_state);
		mbx_draw(b, prim, v, n, size);
	}
}

static inline uint32_t *put_vertex_ptr(uint32_t *w, const struct be_vertex *v, uint32_t fmt)
{
	w[0] = 0;
	w[1] = fbits(v->x);
	w[2] = fbits(v->y);
	w[3] = fbits(v->z);
	w[4] = v->abgr;
	if (fmt == FMT_XYZCUV || fmt == FMT_XYZCUV2) {
		w[5] = fbits(v->u);
		w[6] = fbits(v->v);
		if (fmt == FMT_XYZCUV2) {
			w[7] = fbits(v->u1);
			w[8] = fbits(v->v1);
			return w + 9;
		}
		return w + 7;
	}
	return w + 5;
}

static void mbx_draw_quad(struct backend *b, const struct be_vertex q[4], int exact_nearest)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t fmt = m->cur_fmt;
	int vw = fmt == FMT_XYZCUV2 ? 9 : fmt == FMT_XYZCUV ? 7 : 5;
	int textured = (m->cur_state.flags & BE_TEXTURE) != 0;
	uint32_t tex1 = (textured && exact_nearest) ? (m->cur_tex[1] & ~0x80000000u) : m->cur_tex[1];
	uint32_t *w;

	if (!b->frame_open)
		return;
	if (!m->opt_quad_strips || m->last_hdr != HDR_LIST) {
		struct be_vertex tri[6] = { q[0], q[1], q[2], q[2], q[1], q[3] };

		mbx_draw(b, BE_TRIANGLES, tri, 6, 0.f);
		return;
	}
	if (mbx_reserve(m, (uint32_t)(4 * vw + 32))) {
		mbx_end_block(m);
		b->ops->flush(b);
		if (mbx_reserve(m, (uint32_t)(4 * vw + 32)) == 0) {
			mbx_state(b, &m->cur_state);
			mbx_draw_quad(b, q, exact_nearest);
		}
		return;
	}
	if (!m->have_state || m->cur_isp != m->last_isp || m->cur_tsp != m->last_tsp || fmt != m->last_fmt ||
	    m->cur_ntex != m->last_ntex ||
	    (m->cur_ntex >= 1 && (m->cur_tex[0] != m->last_tex[0] || tex1 != m->last_tex[1] ||
				  m->cur_tex[2] != m->last_tex[2])) ||
	    (m->cur_ntex >= 2 && (m->cur_tex[3] != m->last_tex[3] || m->cur_tex[4] != m->last_tex[4] ||
				  m->cur_tex[5] != m->last_tex[5]))) {
		uint32_t tex[6] = { m->cur_tex[0], tex1, m->cur_tex[2], m->cur_tex[3], m->cur_tex[4], m->cur_tex[5] };

		emit_state(m, m->cur_isp, m->cur_tsp, m->cur_ntex ? tex : NULL, m->cur_ntex, fmt);
	}
	m->drew = 1;
	bb_draw(m);
#ifdef N72_GLES_DEBUG
	if (m->opt_state_stats) {
		double area = fabs((double)(q[1].x - q[0].x) * (q[2].y - q[0].y) -
				   (double)(q[2].x - q[0].x) * (q[1].y - q[0].y)) * 0.5 +
			      fabs((double)(q[1].x - q[2].x) * (q[3].y - q[2].y) -
				   (double)(q[3].x - q[2].x) * (q[1].y - q[2].y)) * 0.5;

		if (area >= 1)
			gl_state_stats(NULL, -(int)area);
	}
#endif
	if (m->block_tris && (!m->block_strip || m->opt_quad_strips == 2))
		mbx_end_block(m);
	w = &m->words[m->nwords];
	if (!m->block_tris) {
		*w++ = HDR_STRIP;
		*w++ = VGP_ENABLES;
		m->block_strip = 1;
	} else {
		*w++ = 2;	/* ends previous strip inside the block */
	}
	w = put_vertex_ptr(w, &q[0], fmt);
	w = put_vertex_ptr(w, &q[1], fmt);
	w = put_vertex_ptr(w, &q[2], fmt);
	w = put_vertex_ptr(w, &q[3], fmt);
	m->nwords = (uint32_t)(w - m->words);
	m->block_tris += 2;
	if (m->block_tris >= BLOCK_TRIS)
		mbx_end_block(m);
	b->stat_tris += 2;
}

static void mbx_clear(struct backend *b, uint32_t mask, uint32_t abgr, float depth, int x, int y, int w, int h)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct be_target *t = b->target;
	uint32_t isp = (mask & GL_COLOR_BUFFER_BIT) ? ((mask & GL_DEPTH_BUFFER_BIT) ? ISP_CLEAR_BOTH : ISP_CLEAR_COLOR)
						  : ISP_CLEAR_DEPTH;
	int full = x <= 0 && y <= 0 && x + w >= (int)t->width && y + h >= (int)t->height;
	float z = (mask & GL_DEPTH_BUFFER_BIT) ? depth : 0.5f;

	int partial_cm = (mask & GL_COLOR_BUFFER_BIT) && (mask & BE_CLEAR_MASKED) &&
			 b->clear_color_mask != 0 && b->clear_color_mask != 0xfu;

	if (!b->frame_open)
		return;
	/*
	 * Hardware background clear (MBX_TA_CLEAR_BG) only for targets without
	 * a depth buffer: on MBX Lite the PB header background object does not
	 * initialize the on-chip depth buffer cleanly for depth-tested 3D
	 * geometry when the ISP_CLEAR_BOTH triangle is omitted.
	 */
	if (!m->drew && !m->submitted && full && !(mask & BE_CLEAR_MASKED) &&
	    (mask & GL_COLOR_BUFFER_BIT) && !t->depth_gpu) {
		uint32_t argb = (abgr & 0xff00ff00u) | ((abgr & 0xffu) << 16) | ((abgr >> 16) & 0xffu);

		m->bg_clear = 1;
		m->bg_clear_argb = argb;
		m->bg_clear_depth = fbits(z);
		m->drew = 1;
		m->full_clear_first = 1;
		m->clear_first = 1;
		m->clear_abgr = abgr;
		return;
	}
	if (mask & GL_DEPTH_BUFFER_BIT)
		m->scene_depth = 1;
	/*
	 * Stream full: render what we have and clear in a new scene, as
	 * mbx_draw does. (Without this the words below go past the end of
	 * the stream: reachable by a scene that is never swapped, as
	 * touchHLE's was while the movie player had the display.)
	 */
	if (m->nwords + 96 > m->cap && mbx_reserve(m, 96)) {
		mbx_end_block(m);
		b->ops->flush(b);
	}
	if (!m->drew && (mask & GL_COLOR_BUFFER_BIT) && !(mask & BE_CLEAR_MASKED) && full && !m->submitted)
		m->full_clear_first = 1;
	if (mask & GL_COLOR_BUFFER_BIT) {
		if (!m->drew && !(mask & BE_CLEAR_MASKED) && full) {
			m->clear_first = 1;
			m->clear_abgr = abgr;
		} else if (full) {
			bb_all(m);
		} else {
			bb_add(m, (uint32_t)(x + w), (uint32_t)(y + h));
		}
	}
	m->drew = 1;
	mbx_end_block(m);
	mbx_reserve(m, 64);
	/* the clear must ignore a hardware scissor mask; the front end clips the rect itself */
	if (m->sc_sent) {
		mask_rect(m, 1, 0, 0, (float)t->width, (float)t->height, 1);
		m->sc_sent = 0;
	}
	if (partial_cm && mbx_ensure_dummy_tex(m) == 0) {
		/* punch-through textured quad with dummy white texture carrying [8:5] write disable bits */
		isp = (isp & ~0xe000u) | 0x24000u;
		put(m, 0x10000067u); put(m, isp); put(m, TSP_PLAIN);
		put(m, 0xa0015600u | mbx_color_mask_bits((uint8_t)(~b->clear_color_mask & 0xfu)));
		put(m, 0xae000000u | (m->dummy_tex.gpu >> 7));
		put(m, 0x86086610u);
		put(m, FMT_XYZCUV); put(m, 0);
		put(m, HDR_STRIP); put(m, VGP_ENABLES);
		if (full) {
			put(m, 0); put(m, fbits(0)); put(m, fbits(0)); put(m, fbits(z)); put(m, abgr); put(m, 0); put(m, 0);
			put(m, 0); put(m, fbits(2.f * t->width)); put(m, fbits(0)); put(m, fbits(z)); put(m, abgr); put(m, 0); put(m, 0);
			put(m, 0); put(m, fbits(0)); put(m, fbits(2.f * t->height)); put(m, fbits(z)); put(m, abgr); put(m, 0); put(m, 0);
		} else {
			float x0 = (float)x, y0 = (float)y, x1 = (float)(x + w), y1 = (float)(y + h);

			put(m, 0); put(m, fbits(x0)); put(m, fbits(y0)); put(m, fbits(z)); put(m, abgr); put(m, 0); put(m, 0);
			put(m, 0); put(m, fbits(x0)); put(m, fbits(y1)); put(m, fbits(z)); put(m, abgr); put(m, 0); put(m, 0);
			put(m, 0); put(m, fbits(x1)); put(m, fbits(y0)); put(m, fbits(z)); put(m, abgr); put(m, 0); put(m, 0);
			put(m, 0); put(m, fbits(x1)); put(m, fbits(y1)); put(m, fbits(z)); put(m, abgr); put(m, 0); put(m, 0);
		}
	} else {
		put(m, 0x10000063); put(m, isp); put(m, TSP_PLAIN); put(m, FMT_XYZC); put(m, 0);
		put(m, HDR_STRIP); put(m, VGP_ENABLES);
		if (full) {
			put(m, 0); put(m, fbits(0)); put(m, fbits(0)); put(m, fbits(z)); put(m, abgr);
			put(m, 0); put(m, fbits(2.f * t->width)); put(m, fbits(0)); put(m, fbits(z)); put(m, abgr);
			put(m, 0); put(m, fbits(0)); put(m, fbits(2.f * t->height)); put(m, fbits(z)); put(m, abgr);
		} else {
			float x0 = (float)x, y0 = (float)y, x1 = (float)(x + w), y1 = (float)(y + h);

			put(m, 0); put(m, fbits(x0)); put(m, fbits(y0)); put(m, fbits(z)); put(m, abgr);
			put(m, 0); put(m, fbits(x0)); put(m, fbits(y1)); put(m, fbits(z)); put(m, abgr);
			put(m, 0); put(m, fbits(x1)); put(m, fbits(y0)); put(m, fbits(z)); put(m, abgr);
			put(m, 0); put(m, fbits(x1)); put(m, fbits(y1)); put(m, fbits(z)); put(m, abgr);
		}
	}
	put(m, 3);
	m->have_state = 0;
	m->last_ntex = 0;
	m->fog_color_sent = 0;
	m->b.state_epoch++;
}

/* --------------------------------------------------------------- frames */

static void mbx_begin(struct backend *b, struct be_target *t)
{
	struct mbx_backend *m = (struct mbx_backend *)b;

	b->target = t;
	b->frame_open = 1;
	m->submitted = 0;
	m->depth_stored = 0;
	m->last_hdr = HDR_LIST;
	m->b.state_epoch++;
	preamble(m);
}

static int mbx_be_flush(struct backend *b)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct be_target *t = b->target;
	struct mbx_ta_frame fr;
#ifdef N72_GLES_DEBUG
	uint64_t t_sub;
#endif
	int use_depth, ret;

	if (!b->frame_open || !m->drew)
		return 0;
	mbx_end_block(m);
	use_depth = t->depth_gpu && m->scene_depth;
	if (mbx_reserve(m, 2))
		return -1;
	put(m, 0xf0000000);
	memset(&fr, 0, sizeof(fr));
	fr.words = m->ta_ring[m->ta_ring_idx].handle;
	fr.count = m->nwords;
	fr.dst_gpu = t->gpu;
	fr.width = t->width;
	fr.height = t->height;
	if (t->ext) {
		/*
		 * A scene that changes a corner of a texture only (Spore: thirty
		 * sprites a frame in 32 x 48 pixels of a 512 x 512 one, after a
		 * clear of all of it) is rendered as a frame of that size: the
		 * hardware then sets up and renders 6 tiles instead of 1024. The
		 * clear is left to the pixels that may not hold its colour yet:
		 * those the scenes since the last such clear could draw to
		 * (t->ext). Whole 16-pixel tiles, as the hardware writes them.
		 *
		 * The depth buffer is laid out by the frame's tiles, so a scene
		 * that loads it must have the size of the one that stored it: with
		 * a depth buffer only a frame of one scene is made smaller.
		 */
		const struct be_extent *e = t->ext;
		uint32_t bw = m->bb_w < t->width ? m->bb_w : t->width, bh = m->bb_h < t->height ? m->bb_h : t->height;
		uint32_t nw = bw, nh = bh;

		if (m->clear_first) {
			if (e->valid && e->abgr == m->clear_abgr) {
				if (e->w > nw) nw = e->w;
				if (e->h > nh) nh = e->h;
			} else {
				nw = t->width;
				nh = t->height;
			}
		}
		if (m->opt_small_frames &&
		    (!t->depth_gpu || (m->ending && !m->submitted))) {
			nw = (nw + 15) & ~15u;
			nh = (nh + 15) & ~15u;
			fr.width = !nw ? 16 : nw < t->width ? nw : t->width;
			fr.height = !nh ? 16 : nh < t->height ? nh : t->height;
		}
	}
	fr.stride = t->stride;
	/*
	 * The depth buffer only for a scene that uses it: one that only draws
	 * without the depth test (2D on top of a 3D scene, after a split) need
	 * not load and store it (a 320 x 480 one is 600 KB each way), and
	 * leaves what an earlier scene stored for a later one.
	 */
	if (use_depth) {
		fr.flags |= MBX_TA_DEPTH;
		fr.depth_gpu = t->depth_gpu;
		if (m->depth_stored)
			fr.flags |= MBX_TA_DEPTH_LOAD;
		if (m->ending)
			fr.flags |= MBX_TA_DEPTH_NOSTORE;
		else
			m->depth_stored = 1;
	}
#ifdef N72_GLES_DEBUG
	if (t->depth_gpu) {
		/* N72_GLES_VGP_STATS=1: how many scenes of targets with a depth buffer went without it */
		static int on = -1;
		static unsigned with, without;

		if (on < 0)
			on = getenv("N72_GLES_VGP_STATS") != NULL;
		if (on) {
			if (fr.flags & MBX_TA_DEPTH)
				with++;
			else
				without++;
			if (with + without == 1000) {
				fprintf(stderr, "n72-gles depth buffer: %u of 1000 scenes with it, %u without\n", with, without);
				with = without = 0;
			}
		}
	}
#endif
	if (!m->submitted && (m->full_clear_first || t->undefined))
		fr.flags |= MBX_TA_DISCARD;
	if (m->bg_clear) {
		fr.flags |= MBX_TA_CLEAR_BG | MBX_TA_DISCARD;
		fr.clear_color = m->bg_clear_argb;
		fr.clear_depth = m->bg_clear_depth;
	}
#ifdef N72_GLES_DEBUG
	if (m->opt_verbose) {
		uint32_t i;

		fprintf(stderr, "be_mbx: scene %u words, target %ux%u (frame %ux%u) stride %u at %08x, depth %08x, flags %#x\n",
			m->nwords, t->width, t->height, fr.width, fr.height, t->stride, t->gpu, fr.depth_gpu, fr.flags);
		if (m->opt_verbose > 1)
			for (i = 0; i < m->nwords; i++)
				fprintf(stderr, "  ta[%4u] = %08x\n", i, m->words[i]);
	}
#endif
	/*
	 * Synchronous targets (e.g. external pixmaps) bypass the async queue so
	 * CPU readbacks see finished pixels immediately.
	 */
	if (m->opt_async && !t->sync)
		fr.flags |= MBX_TA_ASYNC | MBX_TA_FENCE;
	fr.flags |= MBX_TA_GEM_WORDS;
#ifdef N72_GLES_DEBUG
	t_sub = m->opt_stats || tline_on() ? mbx_now_us() : 0;
#endif
	pthread_mutex_lock(&mbx_submit_lock);
	ret = mbx_ta_submit(m->fd, &fr);
	if (!ret && (fr.flags & MBX_TA_ASYNC)) {
		async_fd = m->fd;
		async_frames[async_frames_at++ % ASYNC_FRAMES] = b->frame_id;
		async_fenced_gpu = (fr.status & MBX_TA_STATUS_FENCED) ? fr.dst_gpu : 0;
		__atomic_store_n(&async_seq, fr.seq, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&mbx_submit_lock);
#ifdef N72_GLES_DEBUG
	if (tline.on > 0) {
		tline.ioctl_us += mbx_now_us() - t_sub;
		tline.ta_us += fr.ta_us;
		tline.scenes++;
	}
#endif
	b->stat_words += m->nwords;
	b->stat_ta_us += fr.ta_us;
	if (!(fr.flags & MBX_TA_ASYNC))
		b->stat_render_us += fr.render_us;
	if (ret)
		fprintf(stderr, "be_mbx: DRM_IOCTL_APPLE_MBX_TA_FRAME failed: %s, stage %u status %08x (%u words)\n",
			strerror(errno), fr.stage, fr.status, m->nwords);
#ifdef N72_GLES_DEBUG
	else if (m->opt_stats)
		fprintf(stderr, "be_mbx: %u words, TA %u us, render %u us, ioctl %u us, since scene start %u us\n",
			m->nwords, fr.ta_us, fr.flags & MBX_TA_ASYNC ? 0 : fr.render_us, (unsigned)(mbx_now_us() - t_sub),
			(unsigned)(t_sub - m->t_scene));
#endif
	if (!ret)
		t->undefined = 0;
	if (t->ext) {
		struct be_extent *e = t->ext;

		if (ret) {
			e->valid = 0;
		} else if (m->clear_first) {
			/* all of the frame has the clear's colour but what was drawn after it */
			e->valid = 1;
			e->abgr = m->clear_abgr;
			e->w = m->bb_w < t->width ? m->bb_w : t->width;
			e->h = m->bb_h < t->height ? m->bb_h : t->height;
		} else if (e->valid) {
			/* what it drew to; all of its tiles when it did not load the old contents */
			uint32_t gw = m->bb_w < t->width ? m->bb_w : t->width, gh = m->bb_h < t->height ? m->bb_h : t->height;

			if (fr.flags & MBX_TA_DISCARD) {
				gw = fr.width;
				gh = fr.height;
			}
			if (gw > e->w) e->w = gw;
			if (gh > e->h) e->h = gh;
		}
	}
	if (!ret && (fr.flags & MBX_TA_ASYNC)) {
		unsigned next = (m->ta_ring_idx + 1) & (TA_RING_BUFS - 1);

		m->nwords = 0;
		if (m->ta_ring[next].cpu || !ta_ring_alloc(m, next, m->cap)) {
			m->ta_ring_idx = next;
			m->words = m->ta_ring[next].cpu;
			m->cap = m->ta_ring_cap[next];
		} else {
			mbx_gpu_sync();
		}
	}
	m->submitted++;
	preamble(m);
	return ret;
}

static void mbx_be_sync(struct backend *b)
{
	(void)b;
	mbx_gpu_sync();
}

static int mbx_finish(struct backend *b)
{
	int ret = mbx_be_flush(b);

	mbx_gpu_sync();
	return ret;
}

static void mbx_end(struct backend *b)
{
	struct mbx_backend *m = (struct mbx_backend *)b;

	m->ending = 1;
	mbx_be_flush(b);
	m->ending = 0;
#ifdef N72_GLES_DEBUG
	if (tline_on())
		tline_frame();
#endif
	b->frame_open = 0;
	b->target = NULL;
	b->frame_id = next_frame_id();
}

static int mbx_resolve_msaa(struct backend *b, struct be_target *src, struct be_target *dst)
{
	uint32_t sw = 8, sh = 8, lw = 3, lh = 3;
	uint32_t stride_px = src ? src->stride / 4 : 0;

	if (!src || !dst || !dst->width || !dst->height)
		return -1;
	while (sw < src->width) {
		sw <<= 1;
		lw++;
	}
	while (sh < src->height) {
		sh <<= 1;
		lh++;
	}
	if (src->gpu && dst->gpu && stride_px <= 2032 && sw <= 1024 && sh <= 1024) {
		struct gl_texture tex;
		struct be_state st;
		struct be_vertex q[4];
		float umax = (float)src->width / (float)sw, vmax = (float)src->height / (float)sh;
		int flip = src->y_up != dst->y_up;
		float tv0 = flip ? vmax : 0.f, tv1 = flip ? 0.f : vmax;
		float dw = (float)dst->width, dh = (float)dst->height;

		memset(&tex, 0, sizeof(tex));
		tex.w = (int)src->width; tex.h = (int)src->height;
		tex.sw = (int)sw; tex.sh = (int)sh;
		tex.lw = (int)lw; tex.lh = (int)lh;
		tex.linear_stride = (int)stride_px;
		tex.levels = 1; tex.mip_mask = 1;
		tex.fmt = BE_TEX_ARGB8888; tex.texclass = BE_TEXCLASS_RGBA;
		tex.min_filter = tex.mag_filter = GL_LINEAR;
		tex.wrap_s = tex.wrap_t = GL_CLAMP_TO_EDGE;
		tex.gpu = src->gpu;
		memset(&st, 0, sizeof(st));
		st.flags = BE_TEXTURE | BE_COLOR_WRITE | BE_SMOOTH;
		st.depth_func = 7;
		st.tex_env = 3;	/* REPLACE */
		st.tex = &tex;
		q[0] = (struct be_vertex){ 0.f, 0.f, 0.f, 0xffffffffu, 0.f, tv0, 0.f, 0.f };
		q[1] = (struct be_vertex){ dw,  0.f, 0.f, 0xffffffffu, umax, tv0, 0.f, 0.f };
		q[2] = (struct be_vertex){ 0.f, dh,  0.f, 0xffffffffu, 0.f, tv1, 0.f, 0.f };
		q[3] = (struct be_vertex){ dw,  dh,  0.f, 0xffffffffu, umax, tv1, 0.f, 0.f };
		dst->undefined = 1;
		mbx_begin(b, dst);
		mbx_state(b, &st);
		mbx_draw_quad(b, q, 0);
		mbx_end(b);
		return 0;
	}
	if (src->cpu && dst->cpu) {
		int sx = (int)(src->width / dst->width), sy = (int)(src->height / dst->height);
		int x, y, kx, ky, flip = src->y_up != dst->y_up;

		if (sx < 1) sx = 1;
		if (sy < 1) sy = 1;
		mbx_target_cpu_read(b, src);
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
						uint32_t p;

						if (sx_i < 0 || sx_i >= (int)src->width)
							continue;
						p = srow[sx_i];
						sb += p & 0xffu; sg += (p >> 8) & 0xffu;
						sr += (p >> 16) & 0xffu; sa += (p >> 24) & 0xffu;
						n++;
					}
				}
				if (n)
					drow[x] = ((sa / n) << 24) | ((sr / n) << 16) | ((sg / n) << 8) | (sb / n);
			}
		}
		if (dst->cached) {
			struct mbx_backend *m = (struct mbx_backend *)b;
			struct mbx_buf buf = { .cpu = dst->cpu, .gpu = dst->gpu, .handle = dst->handle,
					       .size = dst->stride * dst->height, .cached = 1 };
			mbx_clean(m->fd, &buf, 0, dst->stride * dst->height);
		}
		return 0;
	}
	return -1;
}

static void mbx_destroy(struct backend *b)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	unsigned i;

	pthread_mutex_lock(&mbx_submit_lock);
	if (async_fd == m->fd)
		mbx_gpu_sync_locked();
	pthread_mutex_unlock(&mbx_submit_lock);
	mbx_tl_meshes_free(m);
	if (m->dummy_tex.cpu)
		mbx_free(m->fd, &m->dummy_tex);
	for (i = 0; i < TA_RING_BUFS; i++)
		mbx_free(m->fd, &m->ta_ring[i]);
	free(m);
}

static const struct be_ops mbx_ops = {
	.name = "PowerVR MBX Lite (n72-gles TA backend)",
	.tex_alloc = mbx_tex_alloc,
	.tex_free = mbx_tex_free,
	.tex_dirty = mbx_tex_dirty,
	.tex_sync = mbx_tex_sync,
	.target_cpu_read = mbx_target_cpu_read,
	.sync = mbx_be_sync,
	.sync_scanout = mbx_be_sync_scanout,
	.copy_to_tex = mbx_copy_to_tex,
	.tex_index = mbx_tex_index,
	.begin = mbx_begin,
	.clear = mbx_clear,
	.state = mbx_state,
	.draw = mbx_draw,
	.draw_quad = mbx_draw_quad,
	.draw_tl = mbx_draw_tl,
	.flush = mbx_be_flush,
	.finish = mbx_finish,
	.end = mbx_end,
	.resolve_msaa = mbx_resolve_msaa,
	.destroy = mbx_destroy,
};

struct backend *be_mbx_create(int fd)
{
	struct mbx_backend *m = calloc(1, sizeof(*m));

	if (!m)
		return NULL;
	m->b.ops = &mbx_ops;
	m->b.frame_id = next_frame_id();
	m->fd = fd;
	m->opt_async = mbx_env_int("N72_GLES_ASYNC", 1);
	m->opt_twiddle = mbx_env_int("N72_GLES_TWIDDLE", 1);	/* twiddled layout is substantially faster for GPU sampling than linear */
	m->opt_mipmap = mbx_env_int("N72_GLES_MIPMAP", 1);
	m->opt_quad_strips = mbx_env_int("N72_GLES_QUAD_STRIPS", 1);
	m->opt_tl_strips = mbx_env_int("N72_GLES_VGP_STRIPS", 1);	/* indexed lists: chain triangles that share an edge into strips */
	m->opt_tl_mesh = mbx_env_int("N72_GLES_VGP_MESH", 1);	/* big non-indexed lists: one index list per mesh, in strip order */
	m->opt_tl_quads = mbx_env_int("N72_GLES_VGP_QUADS", 1);	/* non-indexed lists: repeated vertices found by comparing, then strips */
	m->opt_small_frames = mbx_env_int("N72_GLES_SMALL_FRAMES", 1);
	m->b.small_frames = m->opt_small_frames;
#ifdef N72_GLES_DEBUG
	m->opt_state_stats = getenv("N72_GLES_STATE_STATS") != NULL;
	m->opt_verbose = mbx_env_int("N72_GLES_VERBOSE", 0);
	m->opt_stats = mbx_env_int("N72_GLES_STATS", 0);
#endif
	m->max_words = (uint32_t)mbx_env_int("N72_GLES_MAX_WORDS", TA_MAX_WORDS);
	if (m->max_words < 4096)
		m->max_words = 4096;
	if (mbx_reserve(m, 4096)) {
		free(m);
		return NULL;
	}
	return &m->b;
}
