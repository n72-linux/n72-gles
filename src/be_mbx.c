/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite tile-accelerator backend.
 *
 * Builds the TA word stream MBXGLEngine would build for the passthrough
 * vertex format (screen-space vertices, see n72-ramboot/GPU.md "Real 3D")
 * and submits it with the render node's TA_FRAME ioctl: one scene per frame (or per
 * glFlush / glFinish / glReadPixels / texture hazard, the later scenes
 * loading the colour and depth buffers left by the earlier ones).
 *
 * Word encodings (GPU.md and the MBXGLEngine decompile):
 *   state block   0x10000000 | present bits: 0 ISP, 1 TSP, 2 tex unit 0 (3
 *                 words), 4 region clip, 5 VGP input format, 6 ctx+0x68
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
 * Hardware transform & lighting (draw_tl, N72_GLES_VGP=1; n72-ramboot/VGP.md):
 * object-space vertices straight from the client arrays, transformed, lit
 * and clipped by the vertex processor running one program of ours:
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <linux/apple-mbx.h>
#include "be_mbx_priv.h"
#include "mbxmem.h"
#include "pixfmt.h"

/* texture combine words [unit 0][class][env] (MBXGLEngine _aui32LayerBlendWord) */
static const uint32_t combine_tab[5][5] = {
	{ 0xc6084610, 0xc6087610, 0xc6084610, 0xc6087610, 0xc6084610 },	/* A8 */
	{ 0x86086610, 0xd6086610, 0x84e06610, 0xd6086610, 0xc6806610 },	/* L8 */
	{ 0x86084610, 0xd6086610, 0x84e04610, 0xd6087610, 0xc6804610 },	/* LA88 */
	{ 0x86086610, 0xd6086610, 0x84e06610, 0xd6086610, 0xc6806610 },	/* RGB */
	{ 0x86084610, 0xb1846610, 0x84e04610, 0xd6087610, 0xc6804610 },	/* RGBA */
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
	const char *e = getenv(n);

	return e ? (int)strtol(e, NULL, 0) : def;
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

/* The scene start iOS sends: region clip control, then the PRN739 dummy triangle. */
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
	if (m->opt_stats)
		m->t_scene = mbx_now_us();
	m->drew = 0;
	m->scene_depth = 0;
	m->have_state = 0;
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

static void emit_state(struct mbx_backend *m, uint32_t isp, uint32_t tsp, const uint32_t *tex, uint32_t fmt)
{
	int textured = tex != NULL;

	if (m->have_state && isp == m->last_isp && tsp == m->last_tsp && fmt == m->last_fmt &&
	    (!textured || (tex[0] == m->last_tex[0] && tex[1] == m->last_tex[1] && tex[2] == m->last_tex[2])))
		return;
	mbx_end_block(m);
	mbx_reserve(m, 24);
	put(m, 0x10000000 | 0x63 | (textured ? 0x4 : 0));
	put(m, isp);
	put(m, tsp);
	if (textured) {
		put(m, tex[0]);
		put(m, tex[1]);
		put(m, tex[2]);
		m->last_tex[0] = tex[0];
		m->last_tex[1] = tex[1];
		m->last_tex[2] = tex[2];
	}
	put(m, fmt);
	put(m, 0);
	m->last_isp = isp;
	m->last_tsp = tsp;
	m->last_fmt = fmt;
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
	int twiddled = pvrtc || (m->opt_twiddle && !t->rt && !t->linear), i, ww, hh;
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

/*
 * N72_GLES_VGP_STATS=1 also prints, every 120 frames, where a frame's time went, averaged:
 * the submit ioctls (a synchronous frame's include its TA phase; an
 * asynchronous one's are the stream's copy into the kernel and the wait for a
 * free slot in its queue), explicit waits for the GPU (texture writes,
 * glFinish, presenting an unfenced buffer), and the rest of the frame (the
 * caller's own work and the driver's on the CPU).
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

static void mbx_gpu_sync(void)
{
	struct mbx_wait w = { 0 };
	uint64_t t0;

	if (!async_seq)
		return;
	t0 = tline_on() ? mbx_now_us() : 0;
	w.wait_seq = async_seq;
	w.timeout_ms = 1000;
	if (mbx_wait_jobs(async_fd, &w))
		fprintf(stderr, "be_mbx: waiting for frame %u failed: %s\n", async_seq, strerror(errno));
	if (t0)
		tline.sync_us += mbx_now_us() - t0;
	async_seq = 0;
	async_fenced_gpu = 0;
	memset(async_frames, 0, sizeof(async_frames));
}

/*
 * Frame ids are unique in the process (textures of a share group record
 * the frame that used them, whichever backend drew it), never 0.
 */
static uint32_t next_frame_id(void)
{
	static uint32_t ctr;

	if (!++ctr)
		ctr = 1;
	return ctr;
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
	if (!async_seq)
		return;
	if (t->rt) {
		mbx_gpu_sync();
		return;
	}
	for (i = 0; i < ASYNC_FRAMES; i++)
		if (async_frames[i] && async_frames[i] == t->used_frame) {
			mbx_gpu_sync();
			return;
		}
}

/*
 * About to present the buffer at @gpu: a frame still rendering into it has
 * a write fence the display waits for (MBX_TA_FENCE), so only an unfenced
 * one is waited for here. Overlaps a frame's render with the next one's CPU.
 */
static void mbx_be_sync_scanout(struct backend *b, uint32_t gpu)
{
	static int no_fence = -1;	/* N72_GLES_NO_FENCE_PRESENT: wait anyway (read once) */

	(void)b;
	if (async_seq && async_fenced_gpu && async_fenced_gpu == gpu) {
		if (no_fence < 0)
			no_fence = getenv("N72_GLES_NO_FENCE_PRESENT") != NULL;
		if (!no_fence)
			return;
	}
	mbx_gpu_sync();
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

/* 2D engine copy (GPU.md "2D copy"): the target into a render-target texture */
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

static void tex_words(struct mbx_backend *m, const struct be_state *s, uint32_t *w, int *passes)
{
	const struct gl_texture *t = s->tex;
	uint32_t w1, w2, mode, min_bits = 0;
	int lw = t->lw, lh = t->lh;	/* storage is at least 8x8: the front end replicates smaller images */
	int stride = mbx_level_stride(t, 0);

	w1 = (t->wrap_s == GL_CLAMP_TO_EDGE ? 2u << 30 : 0) | (t->wrap_t == GL_CLAMP_TO_EDGE ? 2u << 28 : 0);
	w1 |= (uint32_t)(lw - 3) << 24 | (uint32_t)(lh - 3) << 20 | texfmt_bits[t->fmt];
	if (!t->twiddled && (stride & 8))
		w1 |= 1;
	/* filters: bit 31 bilinear, 30 trilinear (2 passes), 29 mipmap */
	*passes = 1;
	if (t->levels > 1 && (!pixfmt_is_pvrtc(t->fmt) ||
			      (t->mip_mask & ((1u << t->levels) - 1u)) == ((1u << t->levels) - 1u))) {
		switch (t->min_filter) {
		case GL_NEAREST_MIPMAP_NEAREST: min_bits = 0x20000000; break;
		case GL_LINEAR_MIPMAP_NEAREST: min_bits = 0xa0000000; break;
		case GL_NEAREST_MIPMAP_LINEAR: min_bits = 0x40000000; *passes = 2; break;
		case GL_LINEAR_MIPMAP_LINEAR: min_bits = 0xc0000000; *passes = 2; break;
		case GL_LINEAR: min_bits = 0x80000000; break;
		default: break;
		}
	} else if (t->min_filter == GL_LINEAR || t->min_filter == GL_LINEAR_MIPMAP_NEAREST ||
		   t->min_filter == GL_LINEAR_MIPMAP_LINEAR) {
		min_bits = 0x80000000;
	}
	if (t->mag_filter == GL_LINEAR)
		min_bits |= 0x80000000;
	w2 = min_bits | 7u << 25 | (t->gpu >> 7);
	if (!t->twiddled)
		w2 |= ((uint32_t)stride & 0x7f0) << 14;
	mode = s->tex_env;
	w[0] = w1;
	w[1] = w2;
	w[2] = combine_tab[t->texclass][mode];
	(void)m;
}

/* ---------------------------------------------------------------- state */

static const uint8_t src_code[11] = { 0, 1, 0, 0, 4, 5, 6, 7, 2, 3, 0 };	/* be_state codes -> hardware */
static const uint8_t dst_code[11] = { 0, 1, 2, 3, 4, 5, 6, 7, 0, 0, 0 };

static void build_words(struct mbx_backend *m, const struct be_state *s, uint32_t *isp, uint32_t *tsp,
			uint32_t *tex /* [6] */, uint32_t *fmt, uint32_t *hdr)
{
	uint32_t w = 0x200000;
	int passes = 1, blend = (s->flags & BE_BLEND) != 0;

	if (s->flags & BE_SMOOTH)
		w |= 0x400000;
	if (blend) {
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
		tex_words(m, s, tex, &passes);
		w |= (uint32_t)passes << 17;
		if (s->tex_env == 2) {	/* BLEND: env colour A6 R5 G5 B5 in the TSP word's low 21 bits */
			uint32_t e = s->env_color;

			*tsp |= (e >> 26) << 15 | ((e & 0xff) >> 3) << 10 | ((e >> 8 & 0xff) >> 3) << 5 |
				((e >> 16 & 0xff) >> 3);
		}
		*fmt = FMT_XYZCUV;
	} else {
		*fmt = FMT_XYZC;
	}
	if (m->blend_scene && m->opt_blend_scene == 2)
		w |= 7u << 9 | 0x80;	/* this scene is rendered without the depth buffer */
	else {
		w |= (uint32_t)s->depth_func << 9;
		if (!(s->flags & BE_DEPTH_WRITE))
			w |= 0x80;
	}
	if (!(s->flags & BE_COLOR_WRITE))
		w |= 0x100;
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
	uint32_t isp, tsp, tex[3] = { 0 }, fmt, hdr;

	m->cur_state = *s;
	if (b->target->depth_gpu && m->opt_blend_scene) {
		/*
		 * Blended objects vanish from scenes that carry the depth buffer
		 * (device result); render them in scenes of their own: with the depth
		 * buffer loaded (policy 1, experiment) or without any depth buffer
		 * (policy 2: works, but the depth test is skipped for them).
		 */
		int want = (s->flags & BE_BLEND) != 0;

		if (want != m->blend_scene && m->drew) {
			mbx_end_block(m);
			b->ops->flush(b);
		}
		m->blend_scene = want;
	}
	build_words(m, s, &isp, &tsp, tex, &fmt, &hdr);
	m->cur_isp = isp;
	m->cur_tsp = tsp;
	m->cur_fmt = fmt;
	m->cur_tex[0] = tex[0]; m->cur_tex[1] = tex[1]; m->cur_tex[2] = tex[2];
	apply_scissor(m, s);
	/*
	 * Do not emit a TA state block yet: hardware T&L draws (mbx_draw_tl)
	 * emit their own with the VGP input format, and CPU-path draws
	 * (mbx_draw) call emit_state() with m->cur_fmt. Emitting here made
	 * every T&L draw send a useless CPU-path state block first.
	 */
	if (hdr != m->last_hdr) {
		mbx_end_block(m);
		m->last_hdr = hdr;
	}
	if (s->flags & BE_TEXTURE)
		s->tex->used_frame = b->frame_id;
}

/* ----------------------------------------------------------------- draw */

static inline void put_vertex(struct mbx_backend *m, const struct be_vertex *v, uint32_t fmt)
{
	put(m, 0);
	put(m, fbits(v->x));
	put(m, fbits(v->y));
	put(m, fbits(v->z));
	put(m, v->abgr);
	if (fmt == FMT_XYZCUV) {
		put(m, fbits(v->u));
		put(m, fbits(v->v));
	}
}

static void mbx_draw(struct backend *b, enum be_prim prim, const struct be_vertex *v, int n, float size)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t fmt = m->cur_fmt;
	int vw = fmt == FMT_XYZCUV ? 7 : 5, i;

	if (!b->frame_open)
		return;
	if (prim == BE_TRIANGLES && mbx_reserve(m, (uint32_t)n * vw + n / 3 * 4 + 32))
		goto full;
	emit_state(m, m->cur_isp, m->cur_tsp, (m->cur_state.flags & BE_TEXTURE) ? m->cur_tex : NULL, fmt);
	m->drew = 1;
	bb_draw(m);
	if (m->opt_state_stats) {
		/* screen area of this draw, for the state statistics */
		double area = 0;

		for (i = 0; i + 2 < n; i += 3)
			area += fabs((double)(v[i + 1].x - v[i].x) * (v[i + 2].y - v[i].y) -
				     (double)(v[i + 2].x - v[i].x) * (v[i + 1].y - v[i].y)) * 0.5;
		if (area >= 1)
			gl_state_stats(NULL, -(int)area);
	}
	switch (prim) {
	case BE_TRIANGLES:
		for (i = 0; i + 2 < n; i += 3) {
			/*
			 * A quad as two triangles (a b c)(a c d), as text and
			 * images come: one four-vertex strip b c a d instead
			 * (29 words rather than 42). Strips carry no cull or
			 * offset bits (iOS: ctx[0x98] & 0x8000000 | 0x40000000),
			 * so only for the plain list header.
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
	}
	return;
full:
	/* stream full: render what we have and continue in a new scene */
	mbx_end_block(m);
	m->splitting = 1;
	b->ops->flush(b);
	if (mbx_reserve(m, (uint32_t)n * 8 + 64) == 0) {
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
	if (fmt == FMT_XYZCUV) {
		w[5] = fbits(v->u);
		w[6] = fbits(v->v);
		return w + 7;
	}
	return w + 5;
}

static void mbx_draw_quad(struct backend *b, const struct be_vertex q[4])
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t fmt = m->cur_fmt;
	int vw = fmt == FMT_XYZCUV ? 7 : 5;
	int textured = (m->cur_state.flags & BE_TEXTURE) != 0;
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
		m->splitting = 1;
		b->ops->flush(b);
		if (mbx_reserve(m, (uint32_t)(4 * vw + 32)) == 0) {
			mbx_state(b, &m->cur_state);
			mbx_draw_quad(b, q);
		}
		return;
	}
	if (!m->have_state || m->cur_isp != m->last_isp || m->cur_tsp != m->last_tsp || fmt != m->last_fmt ||
	    (textured && (m->cur_tex[0] != m->last_tex[0] || m->cur_tex[1] != m->last_tex[1] ||
			  m->cur_tex[2] != m->last_tex[2])))
		emit_state(m, m->cur_isp, m->cur_tsp, textured ? m->cur_tex : NULL, fmt);
	m->drew = 1;
	bb_draw(m);
	if (m->opt_state_stats) {
		double area = fabs((double)(q[1].x - q[0].x) * (q[2].y - q[0].y) -
				   (double)(q[2].x - q[0].x) * (q[1].y - q[0].y)) * 0.5 +
			      fabs((double)(q[1].x - q[2].x) * (q[3].y - q[2].y) -
				   (double)(q[3].x - q[2].x) * (q[1].y - q[2].y)) * 0.5;

		if (area >= 1)
			gl_state_stats(NULL, -(int)area);
	}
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
		m->splitting = 1;
		b->ops->flush(b);
	}
	if (m->blend_scene && m->drew) {	/* back to a normal scene first */
		mbx_end_block(m);
		b->ops->flush(b);
	}
	m->blend_scene = 0;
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
	mbx_reserve(m, 48);
	/* the clear must ignore a hardware scissor mask; the front end clips the rect itself */
	if (m->sc_sent) {
		mask_rect(m, 1, 0, 0, (float)t->width, (float)t->height, 1);
		m->sc_sent = 0;
	}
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
	put(m, 3);
	m->have_state = 0;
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
	m->blend_scene = 0;
	m->b.state_epoch++;
	m->splitting = 0;
	preamble(m);
}

static int mbx_be_flush(struct backend *b)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct be_target *t = b->target;
	struct mbx_ta_frame fr;
	uint64_t t_sub;
	int use_depth, ret;

	if (!b->frame_open || !m->drew) {
		m->splitting = 0;
		return 0;
	}
	mbx_end_block(m);
	use_depth = t->depth_gpu && m->scene_depth && !(m->blend_scene && m->opt_blend_scene == 2);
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
	if (!m->submitted && (m->full_clear_first || t->undefined))
		fr.flags |= MBX_TA_DISCARD;
	if (m->bg_clear) {
		fr.flags |= MBX_TA_CLEAR_BG | MBX_TA_DISCARD;
		fr.clear_color = m->bg_clear_argb;
		fr.clear_depth = m->bg_clear_depth;
	}
	if (m->opt_verbose) {
		uint32_t i;

		fprintf(stderr, "be_mbx: scene %u words, target %ux%u (frame %ux%u) stride %u at %08x, depth %08x, flags %#x\n",
			m->nwords, t->width, t->height, fr.width, fr.height, t->stride, t->gpu, fr.depth_gpu, fr.flags);
		if (m->opt_verbose > 1)
			for (i = 0; i < m->nwords; i++)
				fprintf(stderr, "  ta[%4u] = %08x\n", i, m->words[i]);
	}
	/*
	 * Pixmaps (n72-ui's labels) go synchronously: their owner reads them
	 * back at once, and the kernel runs a synchronous frame ahead of
	 * queued ones instead of behind a game's queue.
	 */
	if (m->opt_async && !t->sync)
		fr.flags |= MBX_TA_ASYNC | MBX_TA_FENCE;
	fr.flags |= MBX_TA_GEM_WORDS;
	t_sub = m->opt_stats || tline_on() ? mbx_now_us() : 0;
	ret = mbx_ta_submit(m->fd, &fr);
	if (tline.on > 0) {
		tline.ioctl_us += mbx_now_us() - t_sub;
		tline.ta_us += fr.ta_us;
		tline.scenes++;
	}
	b->stat_words += m->nwords;
	m->frame_words += m->nwords;
	if (m->splitting)
		m->frame_splits++;
	else
		mbx_tl_budget_update(m);
	m->splitting = 0;
	b->stat_ta_us += fr.ta_us;
	if (!(fr.flags & MBX_TA_ASYNC))
		b->stat_render_us += fr.render_us;
	if (ret)
		fprintf(stderr, "be_mbx: MBX_IOC_TA_FRAME failed: %s, stage %u status %08x (%u words)\n",
			strerror(errno), fr.stage, fr.status, m->nwords);
	else if (m->opt_stats)
		fprintf(stderr, "be_mbx: %u words, TA %u us, render %u us, ioctl %u us, since scene start %u us\n",
			m->nwords, fr.ta_us, fr.flags & MBX_TA_ASYNC ? 0 : fr.render_us, (unsigned)(mbx_now_us() - t_sub),
			(unsigned)(t_sub - m->t_scene));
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

		async_fd = m->fd;
		async_seq = fr.render_us;	/* seq */
		async_frames[async_frames_at++ % ASYNC_FRAMES] = b->frame_id;
		async_fenced_gpu = (fr.status & MBX_TA_STATUS_FENCED) ? fr.dst_gpu : 0;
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
	if (tline_on())
		tline_frame();
	b->frame_open = 0;
	b->target = NULL;
	b->frame_id = next_frame_id();
}

static void mbx_destroy(struct backend *b)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	unsigned i;

	if (async_fd == m->fd)
		mbx_gpu_sync();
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
	m->opt_twiddle = mbx_env_int("N72_GLES_TWIDDLE", 1);	/* iOS twiddles glTexImage2D textures: linear ones fetch far slower (bilinear full-screen quad 11.1 -> 5.4 ms) */
	m->opt_mipmap = mbx_env_int("N72_GLES_MIPMAP", 0);
	m->opt_quad_strips = mbx_env_int("N72_GLES_QUAD_STRIPS", 1);
	m->opt_tl_strips = mbx_env_int("N72_GLES_VGP_STRIPS", 1);	/* indexed lists: chain triangles that share an edge into strips */
	m->opt_state_stats = getenv("N72_GLES_STATE_STATS") != NULL;
	m->opt_tl_mesh = mbx_env_int("N72_GLES_VGP_MESH", 1);	/* big non-indexed lists: one index list per mesh, in strip order */
#ifdef N72_HOST
	m->tl_split = n72_host_force_split;
#endif
	m->opt_tl_quads = mbx_env_int("N72_GLES_VGP_QUADS", 1);	/* non-indexed lists: repeated vertices found by comparing, then strips */
	{
		const char *e = getenv("N72_GLES_BLEND_SCENE");

		/*
		 * Default: blended draws share the scene and its depth buffer
		 * (es1blendz: every depth function, depth writes on and off,
		 * plain, RGBA- and A8-textured, matches GL). "nodepth" / "load"
		 * keep the old workarounds for comparison.
		 */
		m->opt_blend_scene = e && !strcmp(e, "nodepth") ? 2 : e && !strcmp(e, "load") ? 1 : 0;
	}
	m->opt_small_frames = mbx_env_int("N72_GLES_SMALL_FRAMES", 1);
	m->b.small_frames = m->opt_small_frames;
	m->opt_verbose = mbx_env_int("N72_GLES_VERBOSE", 0);
	m->opt_stats = mbx_env_int("N72_GLES_STATS", 0);
	m->max_words = (uint32_t)mbx_env_int("N72_GLES_MAX_WORDS", TA_MAX_WORDS);
	if (m->max_words < 4096)
		m->max_words = 4096;
	m->tl_budget = m->max_words;
	if (mbx_reserve(m, 4096)) {
		free(m);
		return NULL;
	}
	return &m->b;
}
