/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite tile-accelerator backend.
 *
 * Builds the TA word stream MBXGLEngine would build for the passthrough
 * vertex format (screen-space vertices, see n72-ramboot/GPU.md "Real 3D")
 * and submits it with MBX_IOC_TA_FRAME: one scene per frame (or per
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
#include "gl_context.h"
#include "mbxmem.h"
#include "pixfmt.h"
#include "vgp_asm.h"

#ifndef MBX_TA_ASYNC
#define MBX_TA_ASYNC		(1 << 8)	/* apple-mbx: return once the render phase starts; seq in render_us */
#endif
#ifndef MBX_TA_FENCE
#define MBX_TA_FENCE		(1 << 9)	/* apple-mbx: write fence on the target's GEM object */
#define MBX_TA_STATUS_FENCED	(1u << 31)
#endif

#define TA_INITIAL_WORDS	(64 * 1024)
#define TA_MAX_WORDS		65536		/* apple-mbx refuses longer streams (MBX_TA_MAX_WORDS): the scene is split (N72_GLES_MAX_WORDS) */

#define HDR_STRIP	0x48000000u
#define HDR_LIST	0x78020000u
#define HDR_LINES	0x68020000u
#define HDR_POINTS	0xe8020000u
#define VGP_ENABLES	0xb00e4000u
#define FMT_XYZ		0x3u
#define FMT_XYZC	0x503u
#define FMT_XYZCUV	0x2503u
#define FMT_XYZCUV2	0x22503u	/* two texture coordinate sets */
#define DEST_TEX_SIZE	1024.f		/* the blit path declares the target as a 1024x1024 texture */
#define TSP_PLAIN	0xe0000000u
#define ISP_CLEAR_COLOR	0x22200e80u	/* flat, always, no depth write */
#define ISP_CLEAR_DEPTH	0x22200f00u	/* always, depth write, no colour write */
#define ISP_CLEAR_BOTH	0x22200e00u
#define ISP_MASK_RECT	0x22206f80u	/* draw-mask object; | 0x1000 enables drawing inside */

/*
 * Hardware T&L: our section and constant registers. The firmware's
 * passthrough program (section 14, instructions 125-128, constant 0x29) is
 * what every other vertex goes through: stay clear of it.
 */
#define TL_SLOT		2		/* our sections: TL_SLOT .. TL_SLOT + TL_NSLOTS - 1 */
#define TL_NSLOTS	4		/* programs kept loaded in a scene */
#define TL_NBUILT	4		/* built programs remembered (from scene to scene too) */
#define TL_ADDR		16
#define TL_MAX_INS	104		/* 16 .. 119 */
#define TL_NCONST	0x50
#define TL_C_MVP	0x00		/* 4 rows */
#define TL_C_NEAR	0x04		/* MVP row 2 + row 3: distance to the near plane */
#define TL_C_FAR	0x05		/* row 3 - row 2 */
#define TL_C_TEX	0x06		/* 2 rows: u, v */
#define TL_C_COLOR	0x08		/* constant colour, B G R A, times 256/255 */
#define TL_C_NMAT	0x09		/* 3 rows */
#define TL_C_BASE	0x0c		/* lit colour before the lights */
#define TL_C_EMIS	0x0d		/* colour material: emission */
#define TL_C_SHIN	0x0e		/* x = shininess */
#define TL_C_K		0x0f		/* (0, 256/255, 0, 1) */
#define TL_C_LIGHT	0x30		/* 4 per light: direction, half vector, diffuse, specular */

typedef uint32_t __attribute__((may_alias)) tl_u32;	/* a word of an array of anything */

/* a program for the vertex processor (tl_build): position independent, no jumps */
struct tl_prog {
	uint32_t code[2 * TL_MAX_INS];
	int n, page, err;
};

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
};

struct mbx_backend {
	struct backend b;
	int fd;
	uint32_t *words;
	uint32_t nwords, cap;
	uint32_t preamble_words;
	/* per frame */
	int submitted;		/* scenes already rendered for this frame (later ones load the buffers) */
	int drew;		/* something after the preamble */
	int full_clear_first;	/* the first thing in the scene is a full colour clear */
	/*
	 * Small frames (N72_GLES_SMALL_FRAMES, mbx_be_flush): what the scene can
	 * have changed is [0, bb_w) x [0, bb_h) of the target, apart from a full
	 * colour clear it opened with (clear_first, to clear_abgr).
	 */
	uint32_t bb_w, bb_h;
	int clear_first;
	uint32_t clear_abgr;
	int ending;		/* the flush is end()'s: the frame's last scene */
	int opt_small_frames;
	uint32_t block_tris;	/* triangles in the open list block */
	/* last emitted state */
	uint32_t last_isp, last_tsp, last_fmt, last_tex[6], last_hdr;
	int have_state;
	struct be_state cur_state;	/* as set by the front end (re-applied after a mid-draw flush) */
	uint32_t cur_isp, cur_tsp, cur_tex[6];	/* its words (draw_tl re-emits them with its own vertex format) */
	/* hardware T&L: what the vertex processor holds in this scene */
	/*
	 * Programs: a game alternates between a few kinds of draw (with and
	 * without a colour array, lit and unlit), each with a program of its
	 * own. Up to TL_NSLOTS of them stay loaded, each in a section and an
	 * address range of its own, and a draw only names its section; before,
	 * every change of kind built its program anew and sent it again (a
	 * third of Spore's draws).
	 */
	struct {
		uint32_t key;		/* 0: free */
		uint8_t start, n;	/* instructions start .. start + n - 1 */
	} tl_slot[TL_NSLOTS];
	int tl_slots_used, tl_addr_next;
	int tl_cur_slot;		/* the section of the draw being set up */
	struct {
		uint32_t key;		/* 0: none */
		struct tl_prog p;
	} tl_built[TL_NBUILT];
	int tl_built_next;
	float tl_const[TL_NCONST][4];
	uint8_t tl_const_ok[TL_NCONST];
	float tl_vp[6];
	int tl_vp_ok;
	int opt_tl_strips, opt_tl_split;	/* opt_tl_split: N72_GLES_VGP_SPLIT 0 never, 1 always, unset (-1) decided while running */
	/*
	 * Untransformed vertices take more words than the culled, clipped
	 * triangles of the CPU path, and a scene holds max_words: a frame that
	 * had to be split because of them costs a whole extra render. So T&L
	 * draws get a budget of words per frame, cut when a frame was split and
	 * raised again while frames fit.
	 */
	uint32_t tl_budget, tl_frame_words, frame_words;
	/*
	 * Routing of T&L draws when a frame does not fit one scene (see
	 * tl_route_update): which draws get the hardware, and whether a frame
	 * is split into scenes for them. Decided per frame from what the last
	 * frames needed and how long they took, not per application.
	 */
	int tl_split;			/* T&L draws may start new scenes (and go in pieces): no budget */
	int tl_small_cpu;		/* draws of fewer than opt_tl_small vertices take the CPU path */
	int opt_tl_small;		/* (N72_GLES_VGP_SMALL; 0: never) */
	uint32_t tl_denied, tl_denied_big;	/* this frame: vertices of T&L draws refused for room (all, not small) */
	int tlr_state, tlr_n, tlr_skip, tlr_quiet, tlr_hold, tlr_off, tlr_loose;
	uint32_t tlr_sum, tlr_max, tlr_base, tlr_denied, tlr_words, tlr_sig;
	uint64_t tlr_t;
	int opt_tl_quads, opt_tl_mesh, opt_state_stats;
	int frame_splits;	/* scenes rendered early because the stream was full */
	int splitting;		/* the flush under way is one of those */
	int sc_x, sc_y, sc_w, sc_h, sc_sent;
	/* options */
	int opt_quad_strips, block_strip;
	int opt_async;
	int opt_preamble, opt_discard, opt_dither, opt_twiddle, opt_mipmap, opt_block_tris, opt_verbose;
	int opt_blend_type, opt_xyzw, opt_clkgate;
	int opt_blend_mode;	/* 0 translucent object (GL), 1 punch-through object, 2 destination as a texture (MBX2D style) */
	int opt_blend_scene;	/* with a depth buffer: 0 same scene (default), 1 own scene (DEPTH_LOAD), 2 own scene without the depth buffer */
	int opt_depth_load, opt_no_depth_clear;
	uint32_t opt_taflags;
	int blend_scene;	/* the open scene holds blended objects only (opt_blend_scene 2: rendered without depth) */
	int opt_vp_words;	/* first state block of a scene carries the viewport words + epsilon, like GL's 0x100001ff */
	long opt_combine0, opt_combine1;	/* combine word overrides for the blend-by-texture path (-1: defaults) */
	int dest_unit;		/* blend-by-texture: texture unit sampling the target (-1 none) */
	int vp_sent;
	uint32_t timeout_ms, max_words;
	int opt_stats;
	uint64_t t_scene;	/* scene start (N72_GLES_STATS) */
};

static uint64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int env_int(const char *n, int def)
{
	const char *e = getenv(n);

	return e ? (int)strtol(e, NULL, 0) : def;
}

/* ----------------------------------------------------------- the stream */

static int reserve(struct mbx_backend *m, uint32_t n)
{
	if (m->nwords + n > m->cap) {
		uint32_t cap = m->cap ? m->cap * 2 : (TA_INITIAL_WORDS < m->max_words ? TA_INITIAL_WORDS : m->max_words);
		uint32_t *p;

		while (cap < m->nwords + n)
			cap *= 2;
		if (cap > m->max_words)
			return -1;
		p = realloc(m->words, cap * sizeof(uint32_t));
		if (!p)
			return -1;
		m->words = p;
		m->cap = cap;
	}
	return 0;
}

static inline void put(struct mbx_backend *m, uint32_t w)
{
	m->words[m->nwords++] = w;
}

static inline uint32_t fbits(float v)
{
	uint32_t u;

	memcpy(&u, &v, 4);
	return u;
}

static void end_block(struct mbx_backend *m)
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
	reserve(m, 64);
	put(m, 0x10000010); put(m, 0);
	if (m->opt_preamble) {
		put(m, 0x10000073); put(m, 0x22200e00); put(m, TSP_PLAIN); put(m, 0); put(m, FMT_XYZC); put(m, 0);
		put(m, HDR_LIST); put(m, VGP_ENABLES);
		put(m, 0); put(m, fbits(-2.f)); put(m, 0); put(m, 0); put(m, 0);
		put(m, 0); put(m, fbits(-2.f)); put(m, fbits(1.f)); put(m, 0); put(m, 0);
		put(m, 0); put(m, fbits(-1.f)); put(m, 0); put(m, 0); put(m, 0);
		put(m, 3);
	}
	m->preamble_words = m->nwords;
	if (m->opt_stats)
		m->t_scene = now_us();
	m->drew = 0;
	m->have_state = 0;
	m->block_tris = 0;
	m->block_strip = 0;
	m->sc_sent = 0;
	m->full_clear_first = 0;
	m->bb_w = m->bb_h = 0;
	m->clear_first = 0;
	m->vp_sent = 0;
	/* nothing is known about the vertex processor's program and constants in a new scene */
	memset(m->tl_slot, 0, sizeof(m->tl_slot));
	m->tl_slots_used = 0;
	m->tl_addr_next = TL_ADDR;
	m->tl_vp_ok = 0;
	memset(m->tl_const_ok, 0, sizeof(m->tl_const_ok));
}

static void emit_state(struct mbx_backend *m, uint32_t isp, uint32_t tsp, const uint32_t *tex, uint32_t fmt)
{
	int textured = tex != NULL, ntex = fmt == FMT_XYZCUV2 ? 6 : 3;
	uint32_t bits;

	if (m->have_state && isp == m->last_isp && tsp == m->last_tsp && fmt == m->last_fmt &&
	    (!textured || !memcmp(tex, m->last_tex, ntex * 4)))
		return;
	end_block(m);
	reserve(m, 24);
	bits = 0x63 | (textured ? (ntex == 6 ? 0xc : 0x4) : 0);
	if (m->opt_vp_words && !m->vp_sent) {
		/*
		 * GL's first state block of a scene (0x100001ff): region clip control
		 * (bit 4), the six viewport words (bit 7: x offset, x scale, y
		 * offset, y scale, z offset, z scale; GL's window transform) and
		 * the depth epsilon 1e-5f (bit 8).
		 */
		struct be_target *t = m->b.target;

		bits |= 0x10 | 0x80 | 0x100;
		m->vp_sent = 1;
		put(m, 0x10000000 | bits);
		put(m, isp);
		put(m, tsp);
		if (textured) {
			int i;

			for (i = 0; i < ntex; i++)
				put(m, tex[i]);
		}
		put(m, 0);			/* region clip */
		put(m, fmt);
		put(m, 0);
		put(m, fbits(t->width * 0.5f)); put(m, fbits(t->width * 0.5f));
		put(m, fbits(t->height * 0.5f)); put(m, fbits(-(float)t->height * 0.5f));
		put(m, fbits(0.5f)); put(m, fbits(0.5f));
		put(m, 0x3727c5ac);
	} else {
		put(m, 0x10000000 | bits);
		put(m, isp);
		put(m, tsp);
		if (textured) {
			int i;

			for (i = 0; i < ntex; i++)
				put(m, tex[i]);
		}
		put(m, fmt);
		put(m, 0);
	}
	if (textured)
		memcpy(m->last_tex, tex, ntex * 4);
	m->last_isp = isp;
	m->last_tsp = tsp;
	m->last_fmt = fmt;
	m->have_state = 1;
}

/* Draw-mask rectangle (hardware scissor): bit 12 of the ISP word enables drawing inside. */
static void mask_rect(struct mbx_backend *m, int enable, float x, float y, float w, float h, int fullscreen_tri)
{
	end_block(m);
	reserve(m, 32);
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
}

/* Small frames: the scene changes pixels in [0, w) x [0, h) ... */
static inline void bb_add(struct mbx_backend *m, uint32_t w, uint32_t h)
{
	if (w > m->bb_w)
		m->bb_w = w;
	if (h > m->bb_h)
		m->bb_h = h;
}

/* ... or anywhere */
static inline void bb_all(struct mbx_backend *m)
{
	m->bb_w = m->bb_h = ~0u;
}

/* triangles the front end clipped to its viewport and scissor box */
static inline void bb_draw(struct mbx_backend *m)
{
	if (!m->b.ext_w || m->dest_unit >= 0)
		bb_all(m);
	else
		bb_add(m, m->b.ext_w, m->b.ext_h);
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
	int twiddled = m->opt_twiddle && !t->rt && !t->linear, i, ww, hh;
	uint32_t off = 0, bpp = pixfmt_bpp(t->fmt);

	if (t->levels > 1 && (!m->opt_mipmap || !twiddled))
		t->levels = 1;	/* mip chains only with the twiddled layout (where their placement is known) */
	for (i = 0, ww = t->sw, hh = t->sh; i < t->levels; i++) {
		t->level_off[i] = off;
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
static int async_off;		/* the kernel has no MBX_TA_ASYNC */
static int fence_off;		/* ... or no MBX_TA_FENCE */
static uint32_t async_fenced_gpu;	/* the running job's target, fenced for the display (0: not) */

static void mbx_gpu_sync(void)
{
	struct mbx_wait w = { 0 };

	if (!async_seq)
		return;
	w.wait_seq = async_seq;
	w.timeout_ms = 1000;
	if (mbx_wait_jobs(async_fd, &w))
		fprintf(stderr, "be_mbx: waiting for frame %u failed: %s\n", async_seq, strerror(errno));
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
	(void)b;
	if (async_seq && async_fenced_gpu && async_fenced_gpu == gpu && !getenv("N72_GLES_NO_FENCE_PRESENT"))
		return;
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
	if (t->levels > 1) {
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
		if (m->opt_blend_type && !(sc == 1 && dc == 0) && !(sc == 0 && dc == 1))
			w |= 0x2000;
	} else {
		w |= 0x22000000;
	}
	if (s->flags & BE_ALPHA_TEST) {
		w = (w & ~0x2000u) | 0x4000;
		*tsp = (uint32_t)s->alpha_func << 29 | (uint32_t)s->alpha_ref << 21;
	} else if (blend && m->opt_blend_mode == 1) {
		/*
		 * MBXGLEngine's own encoding for blended objects on surfaces without
		 * a depth buffer (_SetupControlWords): punch-through object type with
		 * an alpha test "GREATER 0" in the TSP word, blend factors in the ISP.
		 */
		w = (w & ~0x2000u) | 0x4000;
		*tsp = 0x80000000;
	} else {
		*tsp = TSP_PLAIN;
	}
	m->dest_unit = -1;
	if (blend && m->opt_blend_mode == 2) {
		/*
		 * MBX2D's way (the kernel's type 7/9 blits, proven on the device):
		 * an opaque object that samples the target as a texture and blends
		 * in the TSP combine stage. The target is declared 1024x1024, linear,
		 * clamp; texture coordinates are pixel / 1024. The scene so far is
		 * rendered first (mbx_state), so the sampled target is up to date.
		 */
		struct be_target *t = m->b.target;
		uint32_t stride_px = t->stride / 4, dw1, dw2;

		dw1 = 0x18000 | 0xa7700000 | (stride_px & 8 ? 1 : 0);
		dw2 = (t->gpu >> 7 & 0x3ffff) | (stride_px >> 4) << 18 | 0x0e000000;
		w &= 0x03ffffff;		/* no ISP blend factors: ONE/ZERO + unit on */
		w |= 0x22000000;
		w &= ~0x2000u;
		if (s->flags & BE_TEXTURE) {
			tex_words(m, s, tex, &passes);
			tex[2] = m->opt_combine0 >= 0 ? (uint32_t)m->opt_combine0 :
				 s->tex->texclass == BE_TEXCLASS_A ? 0xe6887610 : 0xa6887610;
			tex[3] = dw1;
			tex[4] = dw2;
			tex[5] = m->opt_combine1 >= 0 ? (uint32_t)m->opt_combine1 : 0xab504ea0;
			w |= 2u << 17 | 0x10000;
			*fmt = FMT_XYZCUV2;
			m->dest_unit = 1;
		} else {
			tex[0] = dw1;
			tex[1] = dw2;
			tex[2] = m->opt_combine0 >= 0 ? (uint32_t)m->opt_combine0 : 0xa1104620;
			w |= 1u << 17;
			*fmt = FMT_XYZCUV;
			m->dest_unit = 0;
		}
	} else if (s->flags & BE_TEXTURE) {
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
	if (blend) {			/* debugging the blend encoding */
		static long set = -2, x = -2;

		if (set == -2) {
			const char *e = getenv("N72_GLES_ISP_SET");
			const char *f = getenv("N72_GLES_ISP_XOR");

			set = e ? (long)strtoul(e, NULL, 0) : -1;
			x = f ? (long)strtoul(f, NULL, 0) : 0;
		}
		if (set >= 0)
			w = (uint32_t)set;
		w ^= (uint32_t)x;
	}
	*isp = w;

	*hdr = HDR_LIST;
	if (s->flags & BE_CULL_CCW)
		*hdr |= 0x40000;
	if (s->flags & BE_CULL_CW)
		*hdr |= 0x80000;
	if (s->flags & BE_POLY_OFFSET) {
		int u = s->poly_offset;

		*hdr |= u < 0 ? 0x10000 | (uint32_t)(-u & 0xffff) : (uint32_t)(u & 0xffff);
	}
}

static void mbx_state(struct backend *b, const struct be_state *s)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t isp, tsp, tex[6] = { 0 }, fmt, hdr;

	m->cur_state = *s;
	if ((s->flags & BE_BLEND) && m->opt_blend_mode == 2 && m->drew) {
		/* the blended object samples the target: what was drawn before must be in it */
		end_block(m);
		b->ops->flush(b);
	}
	if (b->target->depth_gpu && m->opt_blend_scene) {
		/*
		 * Blended objects vanish from scenes that carry the depth buffer
		 * (device result); render them in scenes of their own: with the depth
		 * buffer loaded (policy 1, experiment) or without any depth buffer
		 * (policy 2: works, but the depth test is skipped for them).
		 */
		int want = (s->flags & BE_BLEND) != 0;

		if (want != m->blend_scene && m->drew) {
			end_block(m);
			b->ops->flush(b);
		}
		m->blend_scene = want;
	}
	build_words(m, s, &isp, &tsp, tex, &fmt, &hdr);
	m->cur_isp = isp;
	m->cur_tsp = tsp;
	memcpy(m->cur_tex, tex, sizeof(m->cur_tex));
	apply_scissor(m, s);
	emit_state(m, isp, tsp, ((s->flags & BE_TEXTURE) || m->dest_unit >= 0) ? tex : NULL, fmt);
	if (hdr != m->last_hdr) {
		end_block(m);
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
		if (m->dest_unit == 0) {	/* the target as the only texture: pixel / 1024 */
			put(m, fbits(v->x * (1.f / DEST_TEX_SIZE)));
			put(m, fbits(v->y * (1.f / DEST_TEX_SIZE)));
		} else {
			put(m, fbits(v->u));
			put(m, fbits(v->v));
		}
	} else if (fmt == FMT_XYZCUV2) {
		put(m, fbits(v->u));
		put(m, fbits(v->v));
		put(m, fbits(v->x * (1.f / DEST_TEX_SIZE)));
		put(m, fbits(v->y * (1.f / DEST_TEX_SIZE)));
	}
}

static void mbx_draw(struct backend *b, enum be_prim prim, const struct be_vertex *v, int n, float size)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	uint32_t fmt = m->last_fmt;
	int vw = fmt == FMT_XYZCUV2 ? 9 : fmt == FMT_XYZCUV ? 7 : 5, i;

	if (!b->frame_open)
		return;
	m->drew = 1;
	if (prim == BE_TRIANGLES)
		bb_draw(m);
	else
		bb_all(m);	/* wide lines and points reach past the box their centres are clipped to */
	if (prim == BE_TRIANGLES && m->opt_state_stats) {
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
		if (reserve(m, (uint32_t)n * vw + n / 3 * 4 + 8))
			goto full;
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
					end_block(m);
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
				if (m->block_tris >= (uint32_t)m->opt_block_tris)
					end_block(m);
				continue;
			}
			if (m->block_strip)
				end_block(m);
			if (!m->block_tris) {
				put(m, m->last_hdr);
				put(m, VGP_ENABLES);
			}
			put_vertex(m, &v[i], fmt);
			put_vertex(m, &v[i + 1], fmt);
			put_vertex(m, &v[i + 2], fmt);
			if (++m->block_tris >= (uint32_t)m->opt_block_tris)
				end_block(m);
		}
		b->stat_tris += n / 3;
		break;
	case BE_LINES:
		end_block(m);
		if (reserve(m, (uint32_t)n * vw + n + 8))
			goto full;
		put(m, HDR_LINES | (m->last_hdr & 0x1ffff));
		put(m, fbits(size * 0.5f));
		put(m, VGP_ENABLES);
		for (i = 0; i + 1 < n; i += 2) {
			if (i)
				put(m, 2);
			put_vertex(m, &v[i], fmt);
			put_vertex(m, &v[i + 1], fmt);
		}
		put(m, 3);
		break;
	case BE_POINTS:
		end_block(m);
		if (reserve(m, (uint32_t)n * (vw + 4) + 8))
			goto full;
		for (i = 0; i < n; i++) {
			put(m, HDR_POINTS | (m->last_hdr & 0x1ffff));
			put(m, fbits(size * 0.5f));
			put(m, VGP_ENABLES);
			put_vertex(m, &v[i], fmt);
			put(m, 3);
		}
		break;
	}
	return;
full:
	/* stream full: render what we have and continue in a new scene */
	end_block(m);
	m->splitting = 1;
	b->ops->flush(b);
	if (reserve(m, (uint32_t)n * 8 + 64) == 0) {
		mbx_state(b, &m->cur_state);
		mbx_draw(b, prim, v, n, size);
	}
}

/* ------------------------------------------- hardware transform & lighting */

static void tl_ins(struct tl_prog *p, int op, int dst, int mask, vgp_src a, vgp_src b, vgp_src c)
{
	vgp_src s[3] = { a, b, c };
	int i;

	if (p->n >= TL_MAX_INS || vgp_ins(&p->code[2 * p->n], 0, op, dst, mask, a, b, c)) {
		p->err = 1;
		return;
	}
	for (i = 0; i < 3; i++)
		if (s[i] && (s[i] >> 8 & 3) == 1 && (int)(s[i] & 0x7f) >> 4 > p->page)
			p->page = (int)(s[i] & 0x7f) >> 4;
	p->n++;
}

/* What selects the program: the flags, the light count and which inputs exist. */
static uint32_t tl_prog_key(const struct be_tl *tl, int tex_plain)
{
	return 0x80000000u |
	       (tl->flags & (BE_TL_LIT | BE_TL_COLOR_MATERIAL | BE_TL_NORMALIZE | BE_TL_SPECULAR | BE_TL_TEX)) |
	       (tl->col.ptr ? 1u << 8 : 0) | (tex_plain ? 1u << 9 : 0) | (uint32_t)tl->nlights << 12;
}

/*
 * The program: clip-space position and the distances to the near and far
 * planes (the hardware clips; x and y it clips to the target itself),
 * texture coordinates, and either the colour as it comes or the lit colour:
 * base + sum over the directional lights of max(N.L, 0) * diffuse
 * [+ (N.H)^shininess * specular]. Temporaries start at zero for every vertex;
 * an instruction can read one constant register only.
 */
static void tl_build(struct tl_prog *p, const struct be_tl *tl, int tex_plain)
{
	const vgp_src pos = VGP_V(0), nrm = VGP_V(1), col = VGP_V(2), tc = VGP_V(3);
	const vgp_src n = VGP_R(1), acc = VGP_R(2), t5 = VGP_R(5), t6 = VGP_R(6), t7 = VGP_R(7);
	const vgp_src k_zero = VGP_SWZ(VGP_C(TL_C_K), VGP_XXXX), k_adj = VGP_SWZ(VGP_C(TL_C_K), VGP_YYYY);
	int lit = (tl->flags & BE_TL_LIT) != 0, cm = (tl->flags & BE_TL_COLOR_MATERIAL) != 0;
	int spec = (tl->flags & BE_TL_SPECULAR) != 0, i;

	p->n = p->page = p->err = 0;
	/*
	 * Order: an instruction that reads what the one before it wrote stalls
	 * the pipeline (24 to 46 ns, VGP.md), independent ones cost next to
	 * nothing, so the normal goes first and the position's dot products
	 * sit between it and its users.
	 */
	if (lit)	/* four components: (normal, 1) with the bias of normalised shorts in the fourth column */
		for (i = 0; i < 3; i++)
			tl_ins(p, VGP_DP4, VGP_TMP(1), 1 << i, nrm, VGP_C(TL_C_NMAT + i), 0);
	for (i = 0; i < 4; i++)
		tl_ins(p, VGP_DP4, VGP_OPOS, 1 << i, pos, VGP_C(TL_C_MVP + i), 0);
	tl_ins(p, VGP_DP4, VGP_OCLIP, VGP_MX, pos, VGP_C(TL_C_NEAR), 0);
	tl_ins(p, VGP_DP4, VGP_OCLIP, VGP_MY, pos, VGP_C(TL_C_FAR), 0);
	if (tl->flags & BE_TL_TEX) {
		if (tex_plain) {
			tl_ins(p, VGP_MOV, VGP_OT0, VGP_MALL, tc, 0, 0);
		} else {
			tl_ins(p, VGP_DP4, VGP_OT0, VGP_MX, tc, VGP_C(TL_C_TEX), 0);
			tl_ins(p, VGP_DP4, VGP_OT0, VGP_MY, tc, VGP_C(TL_C_TEX + 1), 0);
		}
	}
	if (!lit) {
		if (tl->col.ptr)
			tl_ins(p, VGP_MUL, VGP_OD0, VGP_MALL, VGP_SWZ(col, VGP_ZYXW), k_adj, 0);
		else
			tl_ins(p, VGP_MOV, VGP_OD0, VGP_MALL, VGP_C(TL_C_COLOR), 0, 0);
		return;
	}
	if (tl->flags & BE_TL_NORMALIZE)
		tl_ins(p, VGP_DP3, VGP_TMP(8), VGP_MALL, n, n, 0);
	if (cm) {	/* colour * (scene + light ambient) + emission; alpha = the colour's */
		tl_ins(p, VGP_MOV, VGP_TMP(5), VGP_MALL, VGP_C(TL_C_EMIS), 0, 0);
		if (tl->flags & BE_TL_NORMALIZE)
			tl_ins(p, VGP_RSQ, VGP_TMP(8), VGP_MALL, VGP_R(8), 0, 0);
		tl_ins(p, VGP_MAD, VGP_TMP(2), VGP_MALL, col, VGP_C(TL_C_BASE), t5);
	} else {
		tl_ins(p, VGP_MOV, VGP_TMP(2), VGP_MALL, VGP_C(TL_C_BASE), 0, 0);
		if (tl->flags & BE_TL_NORMALIZE)
			tl_ins(p, VGP_RSQ, VGP_TMP(8), VGP_MALL, VGP_R(8), 0, 0);
	}
	if (spec)
		tl_ins(p, VGP_MOV, VGP_TMP(6), VGP_MW, VGP_SWZ(VGP_C(TL_C_SHIN), VGP_XXXX), 0, 0);
	if (tl->flags & BE_TL_NORMALIZE)
		tl_ins(p, VGP_MUL, VGP_TMP(1), VGP_MX | VGP_MY | VGP_MZ, n, VGP_R(8), 0);
	for (i = 0; i < tl->nlights; i++) {
		int l = TL_C_LIGHT + 4 * i;
		vgp_src dif = VGP_C(l + 2), d;

		if (cm) {	/* colour * light diffuse (w = 0) */
			tl_ins(p, VGP_MUL, VGP_TMP(5), VGP_MALL, col, VGP_C(l + 2), 0);
			dif = t5;
		}
		if (spec) {	/* LIT: (1, max(x, 0), x > 0 ? max(y, 0)^w : 0, 1) */
			tl_ins(p, VGP_DP3, VGP_TMP(6), VGP_MX, n, VGP_C(l), 0);
			tl_ins(p, VGP_DP3, VGP_TMP(6), VGP_MY, n, VGP_C(l + 1), 0);
			tl_ins(p, VGP_LIT, VGP_TMP(7), VGP_MALL, t6, 0, 0);
			d = VGP_SWZ(t7, VGP_YYYY);
		} else {
			tl_ins(p, VGP_DP3, VGP_TMP(6), VGP_MALL, n, VGP_C(l), 0);
			tl_ins(p, VGP_MAX, VGP_TMP(6), VGP_MALL, t6, k_zero, 0);
			d = t6;
		}
		tl_ins(p, VGP_MAD, VGP_TMP(2), VGP_MALL, d, dif, acc);
		if (spec)
			tl_ins(p, VGP_MAD, VGP_TMP(2), VGP_MALL, VGP_SWZ(t7, VGP_ZZZZ), VGP_C(l + 3), acc);
	}
	tl_ins(p, VGP_MUL, VGP_OD0, VGP_MALL, VGP_SWZ(acc, VGP_ZYXW), k_adj, 0);
}

/* Constant registers first .. first + n - 1, sent only if the vertex processor does not hold them already. */
static void tl_consts(struct mbx_backend *m, int first, const float *v, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		const tl_u32 *have = (const tl_u32 *)m->tl_const[first + i], *want = (const tl_u32 *)(v + 4 * i);

		if (!m->tl_const_ok[first + i] || have[0] != want[0] || have[1] != want[1] ||
		    have[2] != want[2] || have[3] != want[3])
			break;
	}
	if (i == n)
		return;
	put(m, VGP_CONST_WORD(first, first + n - 1));
	memcpy(&m->words[m->nwords], v, (size_t)n * 16);
	m->nwords += (uint32_t)n * 4;
	memcpy(m->tl_const[first], v, (size_t)n * 16);
	memset(&m->tl_const_ok[first], 1, (size_t)n);
}

/* state block with our input format (and the window transform when it changed) */
static void tl_state(struct mbx_backend *m, uint32_t fmt, const float *vp)
{
	int textured = (m->cur_state.flags & BE_TEXTURE) != 0, send_vp = !m->tl_vp_ok || memcmp(m->tl_vp, vp, sizeof(m->tl_vp));
	int i;

	if (!send_vp && m->have_state && m->cur_isp == m->last_isp && m->cur_tsp == m->last_tsp && fmt == m->last_fmt &&
	    (!textured || !memcmp(m->cur_tex, m->last_tex, 12)))
		return;
	put(m, 0x10000063 | (textured ? 0x4 : 0) | (send_vp ? 0x180 : 0));
	put(m, m->cur_isp);
	put(m, m->cur_tsp);
	if (textured) {
		for (i = 0; i < 3; i++)
			put(m, m->cur_tex[i]);
		memcpy(m->last_tex, m->cur_tex, 12);
	}
	put(m, fmt);
	put(m, 0);
	if (send_vp) {
		for (i = 0; i < 6; i++)
			put(m, fbits(vp[i]));
		put(m, 0x3727c5ac);	/* 1e-5f, as MBXGLEngine sends it */
		memcpy(m->tl_vp, vp, sizeof(m->tl_vp));
		m->tl_vp_ok = 1;
	}
	m->last_isp = m->cur_isp;
	m->last_tsp = m->cur_tsp;
	m->last_fmt = fmt;
	m->have_state = 1;
}

/* one input of the vertex stream: where element 0 is, and how its words are made */
struct tl_src {
	const uint8_t *ptr;
	uint32_t stride;
	uint32_t words;		/* words in the stream */
	uint32_t bytes, fill;	/* the element's bytes; what the last word holds beyond them */
};

/*
 * A vertex: the word 0, then every input's words. Two versions: word loads
 * when every array is word aligned and made of whole words (the usual
 * case), bytes otherwise (the toolchain turns unaligned word loads into
 * four byte loads).
 */
static inline __attribute__((always_inline)) uint32_t *tl_vertex_a(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	*w++ = 0;
	do {
		const tl_u32 *p = (const tl_u32 *)(s->ptr + e * s->stride);

		switch (s->words) {
		case 4: w[3] = p[3];	/* fall through */
		case 3: w[2] = p[2];	/* fall through */
		case 2: w[1] = p[1];	/* fall through */
		default: w[0] = p[0];
			break;
		}
		w += s->words;
		s++;
	} while (--ns);
	return w;
}

static inline __attribute__((always_inline)) uint32_t *tl_vertex_u(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	*w++ = 0;
	do {
		w[s->words - 1] = s->fill;
		memcpy(w, s->ptr + e * s->stride, s->bytes);
		w += s->words;
		s++;
	} while (--ns);
	return w;
}

/* (out of line where the strip builder calls them from many places) */
static __attribute__((noinline)) uint32_t *tl_vertex_a_call(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	return tl_vertex_a(w, s, ns, e);
}

static __attribute__((noinline)) uint32_t *tl_vertex_u_call(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	return tl_vertex_u(w, s, ns, e);
}

/*
 * Indexed triangles as strips: a triangle that shares the strip's last edge
 * the right way round costs one vertex instead of three. The first triangle
 * of a strip is held back until the second one shows which of its edges
 * that is. Strip triangle k is (k, k + 1, k + 2), odd ones (k + 1, k, k + 2).
 */
#define TL_STRIPS(NAME, TYPE, VERTEX) \
static uint32_t *NAME(uint32_t *w, const struct tl_src *s, int ns, const TYPE *idx, int count) \
{ \
	uint32_t pend[3] = { 0, 0, 0 }, sa = 0, sb = 0; \
	int have_pend = 0, open = 0, k = 0, any = 0, i, r; \
 \
	for (i = 0; i + 2 < count; i += 3) { \
		uint32_t t0 = idx[i], t1 = idx[i + 1], t2 = idx[i + 2], e0, e1, n; \
 \
		if (open) { \
			e0 = k & 1 ? sb : sa; \
			e1 = k & 1 ? sa : sb; \
			if ((t0 == e0 && t1 == e1 && ((n = t2), 1)) || (t1 == e0 && t2 == e1 && ((n = t0), 1)) || \
			    (t2 == e0 && t0 == e1 && ((n = t1), 1))) { \
				w = VERTEX(w, s, ns, n); \
				sa = sb; sb = n; k++; \
				continue; \
			} \
			open = 0; \
		} \
		if (have_pend) { \
			for (r = 0; r < 3; r++) { \
				uint32_t a = pend[r], b = pend[(r + 1) % 3], c = pend[(r + 2) % 3]; \
 \
				/* the second triangle is (c, b, n) in some rotation */ \
				if ((t0 == c && t1 == b && ((n = t2), 1)) || (t1 == c && t2 == b && ((n = t0), 1)) || \
				    (t2 == c && t0 == b && ((n = t1), 1))) { \
					if (any) \
						*w++ = 2; \
					w = VERTEX(w, s, ns, a); \
					w = VERTEX(w, s, ns, b); \
					w = VERTEX(w, s, ns, c); \
					w = VERTEX(w, s, ns, n); \
					sa = c; sb = n; k = 2; \
					open = any = 1; \
					have_pend = 0; \
					break; \
				} \
			} \
			if (open) \
				continue; \
			if (any) \
				*w++ = 2; \
			w = VERTEX(w, s, ns, pend[0]); \
			w = VERTEX(w, s, ns, pend[1]); \
			w = VERTEX(w, s, ns, pend[2]); \
			any = 1; \
		} \
		pend[0] = t0; pend[1] = t1; pend[2] = t2; \
		have_pend = 1; \
	} \
	if (have_pend) { \
		if (any) \
			*w++ = 2; \
		w = VERTEX(w, s, ns, pend[0]); \
		w = VERTEX(w, s, ns, pend[1]); \
		w = VERTEX(w, s, ns, pend[2]); \
	} \
	return w; \
}
TL_STRIPS(tl_strips16_a, uint16_t, tl_vertex_a_call)
TL_STRIPS(tl_strips8_a, uint8_t, tl_vertex_a_call)
TL_STRIPS(tl_strips16_u, uint16_t, tl_vertex_u_call)
TL_STRIPS(tl_strips8_u, uint8_t, tl_vertex_u_call)

/*
 * A non-indexed triangle list (sprites and particles come as two triangles
 * a quad, six vertices): indices that give a vertex equal to one of the
 * previous triangle's that vertex's index, so the strip builder above sends
 * a quad as four vertices instead of six. Vertices are compared by their
 * array contents, position first (it nearly always decides). NULL when too
 * few vertices repeat for strips to pay (a strip costs a word a triangle
 * more than a list when nothing is shared), or the indices do not fit.
 */
static inline int tl_same_elem(const struct tl_src *s, uint32_t a, uint32_t b, int words_ok)
{
	const uint8_t *pa = s->ptr + a * s->stride, *pb = s->ptr + b * s->stride;
	uint32_t k;

	if (words_ok) {		/* whole, aligned words (the usual arrays): word compares */
		const tl_u32 *wa = (const tl_u32 *)pa, *wb = (const tl_u32 *)pb;

		if (wa[0] != wb[0])
			return 0;
		switch (s->words) {
		case 1: return 1;
		case 2: return wa[1] == wb[1];
		case 3: return wa[1] == wb[1] && wa[2] == wb[2];
		default: return wa[1] == wb[1] && wa[2] == wb[2] && wa[3] == wb[3];
		}
	}
	for (k = 0; k < s->bytes; k++)
		if (pa[k] != pb[k])
			return 0;
	return 1;
}

static inline int tl_same_vertex(const struct tl_src *s, int ns, uint32_t a, uint32_t b, int words_ok)
{
	int i;

	for (i = 0; i < ns; i++)
		if (s[i].stride && !tl_same_elem(&s[i], a, b, words_ok))
			return 0;
	return 1;
}

/* two of its positions are the same point: no area, nothing to draw */
static inline int tl_degenerate(const struct tl_src *pos, uint32_t e, int words_ok)
{
	if (!pos->stride)
		return 1;
	return tl_same_elem(pos, e, e + 1, words_ok) || tl_same_elem(pos, e + 1, e + 2, words_ok) ||
	       tl_same_elem(pos, e, e + 2, words_ok);
}

/*
 * Indices for a window of a non-indexed list (see above): @count vertices
 * from element @first, pairs of triangles. Returns the number of indices
 * made in @idx (at most @count): triangles without area, as pools of
 * sprites park their unused ones, are left out. @q carries the pattern of
 * the last pair from window to window, and counts what was found.
 *
 * Windows are small (TL_WIN vertices) and each is sent as soon as its
 * indices are made: the vertex arrays of a big batch are far larger than
 * the data cache, and a separate pass over all of them would miss on every
 * line a second time.
 */
#define TL_WIN	96

static int tl_pld_ahead = 18;	/* vertices (three pairs) */

struct tl_quads {
	int pat[3];		/* the last pair: second triangle's vertex k = first's pat[k], -2 = a new one */
	int learned;
	int shared, dropped;
};

static int tl_window_indices(uint16_t *idx, const struct tl_src *s, int ns, int words_ok,
			     int first, int count, struct tl_quads *q)
{
	int i, k, j, o = 0;

	for (i = 0; i + 5 < count; i += 6) {
		uint32_t e = (uint32_t)(first + i);
		int d0, d1, found = 0;

		/*
		 * The arrays of a big batch are not in the cache (far larger
		 * than it): start the lines of the pairs after next loading
		 * while this one is worked on (PLD; harmless past the end).
		 * N72_GLES_PLD: how many vertices ahead (0: no prefetch).
		 */
		if (tl_pld_ahead)
			for (k = 0; k < ns; k++) {
				const uint8_t *ahead = s[k].ptr + (e + (uint32_t)tl_pld_ahead) * s[k].stride;
				uint32_t span = 6 * s[k].stride, off;

				/* every cache line of the pair that far ahead (a PLD fetches one) */
				for (off = 0; off < span; off += 32)
					__builtin_prefetch(ahead + off);
			}
		d0 = tl_degenerate(&s[0], e, words_ok);
		d1 = tl_degenerate(&s[0], e + 3, words_ok);

		if (d0 || d1) {
			q->dropped += d0 + d1;
			if (!d0) {
				idx[o] = (uint16_t)e; idx[o + 1] = (uint16_t)(e + 1); idx[o + 2] = (uint16_t)(e + 2);
				o += 3;
			} else if (!d1) {
				idx[o] = (uint16_t)(e + 3); idx[o + 1] = (uint16_t)(e + 4); idx[o + 2] = (uint16_t)(e + 5);
				o += 3;
			}
			continue;
		}
		for (k = 0; k < 6; k++)
			idx[o + k] = (uint16_t)(e + (uint32_t)k);
		if (q->learned) {
			for (k = 0; k < 3; k++) {
				if (q->pat[k] < 0)
					continue;
				if (!tl_same_vertex(s, ns, e + 3 + (uint32_t)k, e + (uint32_t)q->pat[k], words_ok)) {
					q->learned = 0;
					break;
				}
				idx[o + 3 + k] = (uint16_t)(e + (uint32_t)q->pat[k]);
				found++;
			}
		}
		if (!q->learned) {
			found = 0;
			for (k = 0; k < 3; k++) {
				idx[o + 3 + k] = (uint16_t)(e + 3 + (uint32_t)k);
				q->pat[k] = -2;
				for (j = 0; j < 3; j++)
					if (tl_same_vertex(s, ns, e + 3 + (uint32_t)k, e + (uint32_t)j, words_ok)) {
						idx[o + 3 + k] = (uint16_t)(e + (uint32_t)j);
						q->pat[k] = j;
						found++;
						break;
					}
			}
			q->learned = found > 0;
		}
		q->shared += found;
		o += 6;
	}
	for (; i + 2 < count; i += 3)		/* an odd triangle at the end */
		if (!tl_degenerate(&s[0], (uint32_t)(first + i), words_ok)) {
			for (k = 0; k < 3; k++)
				idx[o + k] = (uint16_t)(first + i + k);
			o += 3;
		} else {
			q->dropped++;
		}
	return o;
}

/* Is the list worth it? The first pairs tell what kind of list this is. */
static int tl_list_as_strips(const struct tl_src *s, int ns, int words_ok, int first, int count)
{
	uint16_t idx[48];
	struct tl_quads q = { { -2, -2, -2 }, 0, 0, 0 };
	int n = count < 48 ? count - count % 3 : 48;

	if (first < 0 || first + count > 65535 || count < 6)
		return 0;
	tl_window_indices(idx, s, ns, words_ok, first, n, &q);
	return q.dropped || q.shared * 6 >= n / 3;
}

/* program, state block and constants of a draw: at most TL_SETUP_WORDS */
#define TL_SETUP_WORDS	(3 + 2 * TL_MAX_INS + 16 + 5 * TL_NCONST)

static int tl_setup(struct mbx_backend *m, const struct be_tl *tl, uint32_t key, int tex_plain, uint32_t fmt)
{
	const float *mm = tl->mvp;
	float c[4 * 6];
	int i, k;

	for (i = 0; i < m->tl_slots_used; i++)
		if (m->tl_slot[i].key == key)
			break;
	if (i == m->tl_slots_used) {
		/* not loaded in this scene: its code, built before or now */
		const struct tl_prog *p = NULL;
		int start;

		for (k = 0; k < TL_NBUILT; k++)
			if (m->tl_built[k].key == key)
				p = &m->tl_built[k].p;
		if (!p) {
			k = m->tl_built_next;
			m->tl_built[k].key = 0;
			tl_build(&m->tl_built[k].p, tl, tex_plain);
			if (m->tl_built[k].p.err)
				return -1;
			m->tl_built[k].key = key;
			m->tl_built_next = (k + 1) % TL_NBUILT;
			p = &m->tl_built[k].p;
		}
		if (m->tl_slots_used == TL_NSLOTS || m->tl_addr_next + p->n > TL_ADDR + TL_MAX_INS) {
			/*
			 * No section or no room left: start over. (A load counts
			 * for the vertices after it; those already sent keep the
			 * programs they were sent with.)
			 */
			memset(m->tl_slot, 0, sizeof(m->tl_slot));
			m->tl_slots_used = 0;
			m->tl_addr_next = TL_ADDR;
		}
		i = m->tl_slots_used++;
		start = m->tl_addr_next;
		m->tl_addr_next += p->n;
		put(m, VGP_SECTION_WORD(TL_SLOT + i));
		put(m, VGP_SECTION_DEF(start, start + p->n - 1, 0, 1, p->page));
		put(m, VGP_CODE_WORD(start, start + p->n - 1));
		memcpy(&m->words[m->nwords], p->code, (size_t)p->n * 8);
		m->nwords += (uint32_t)p->n * 2;
		m->tl_slot[i].key = key;
		m->tl_slot[i].start = (uint8_t)start;
		m->tl_slot[i].n = (uint8_t)p->n;
	}
	m->tl_cur_slot = TL_SLOT + i;
	tl_state(m, fmt, tl->vp);

	/* matrices: GL keeps columns, a constant register holds a row */
	for (i = 0; i < 4; i++)
		for (k = 0; k < 4; k++)
			c[i * 4 + k] = mm[k * 4 + i];
	for (k = 0; k < 4; k++) {
		c[16 + k] = mm[k * 4 + 3] + mm[k * 4 + 2];
		c[20 + k] = mm[k * 4 + 3] - mm[k * 4 + 2];
	}
	tl_consts(m, TL_C_MVP, c, 6);
	if ((tl->flags & BE_TL_TEX) && !tex_plain)
		tl_consts(m, TL_C_TEX, tl->tex_rows, 2);
	c[0] = 0.f; c[1] = 256.f / 255.f; c[2] = 0.f; c[3] = 1.f;
	tl_consts(m, TL_C_K, c, 1);
	if (!(tl->flags & BE_TL_LIT)) {
		if (!tl->col.ptr) {
			c[0] = tl->color[2] * (256.f / 255.f); c[1] = tl->color[1] * (256.f / 255.f);
			c[2] = tl->color[0] * (256.f / 255.f); c[3] = tl->color[3] * (256.f / 255.f);
			tl_consts(m, TL_C_COLOR, c, 1);
		}
	} else {
		tl_consts(m, TL_C_NMAT, tl->nmat, 3);
		tl_consts(m, TL_C_BASE, tl->base, 1);
		if (tl->flags & BE_TL_COLOR_MATERIAL)
			tl_consts(m, TL_C_EMIS, tl->emission, 1);
		if (tl->flags & BE_TL_SPECULAR) {
			c[0] = tl->shininess; c[1] = c[2] = c[3] = 0.f;
			tl_consts(m, TL_C_SHIN, c, 1);
		}
		for (i = 0; i < tl->nlights; i++)
			tl_consts(m, TL_C_LIGHT + 4 * i, tl->light[i].dir, 4);
	}
	return 0;
}

/*
 * A big non-indexed list (a game's model: Spore's creature is 658 triangles
 * as 1974 vertices of which 397 differ, drawn twice a frame): its triangles
 * in an order in which each shares an edge with the one before, with every
 * vertex replaced by the first one equal to it, as an index list. The strip
 * builder (TL_STRIPS) then sends 720 vertices where the pairs of triangles
 * the windows find make 1316.
 *
 * The order is found once per mesh and kept. Every draw checks that it
 * still holds, i.e. that each vertex still equals the one it stands for
 * (the game animates the arrays in place, the equal ones stay equal): one
 * pass over the arrays, as the windows make, ended by the first difference.
 * A mesh that turns out different is laid out anew; when that happens draw
 * after draw the lists go back to the windows for a while.
 *
 * Which triangle follows which decides only how long the strips get: the
 * strip builder checks every step itself, so no order can draw a triangle
 * wrongly, twice or turned over.
 */
#define TL_MESH_MIN	600		/* vertices; shorter lists: the windows */
#define TL_MESH_MAX	16384
#define TL_MESH_SLOTS	4

struct tl_mesh {
	int count, first, ns;		/* what it was made for */
	uint32_t stride[4], bytes[4];
	uint16_t *rep;			/* [count]: the first vertex equal to vertex i (i: none before) */
	uint16_t *idx;			/* the triangles in strip order, three elements each */
	int nidx;			/* 0: not worth it (too few shared vertices) */
	uint32_t used, skipped;
};

static struct tl_mesh tl_meshes[TL_MESH_SLOTS];
static uint32_t tl_mesh_clock, tl_mesh_draws, tl_mesh_builds, tl_mesh_off;

static int tl_mesh_valid(const struct tl_mesh *me, const struct tl_src *s, int ns, int words_ok)
{
	uint32_t first = (uint32_t)me->first;
	int i, k;

	for (i = 0; i < me->count; i++) {
		uint32_t r = me->rep[i];

		if (!(i & 7))
			for (k = 0; k < ns; k++)
				__builtin_prefetch(s[k].ptr + (first + (uint32_t)i + 24) * s[k].stride);
		if (r != (uint32_t)i && !tl_same_vertex(s, ns, first + (uint32_t)i, first + r, words_ok))
			return 0;
	}
	return 1;
}

/* the triangle with the directed edge a -> b (edge table: key + 1, triangle), or -1 */
static int tl_mesh_edge(const uint32_t *ekey, const uint16_t *etri, uint32_t emask, uint32_t a, uint32_t b)
{
	uint32_t key = (a << 16 | b) + 1, h = (key * 2654435761u) >> 12 & emask;

	while (ekey[h]) {
		if (ekey[h] == key)
			return etri[h];
		h = (h + 1) & emask;
	}
	return -1;
}

static void tl_mesh_build(struct tl_mesh *me, const struct tl_src *s, int ns, int words_ok, int first, int count)
{
	uint32_t hsize = 64, emask, i, k, uniq = 0, ntri = (uint32_t)count / 3, nout = 0;
	uint16_t *htab, *rep, *idx, *etri, *seen = NULL, stamp = 0;
	uint32_t *ekey;
	uint8_t *used;

	me->count = count; me->first = first; me->ns = ns;
	for (i = 0; i < 4; i++) {
		me->stride[i] = (int)i < ns ? s[i].stride : 0;
		me->bytes[i] = (int)i < ns ? s[i].bytes : 0;
	}
	me->nidx = 0;
	me->skipped = 0;
	while (hsize < (uint32_t)count * 2)
		hsize <<= 1;
	rep = realloc(me->rep, (size_t)count * sizeof(*rep));
	if (rep)
		me->rep = rep;
	idx = realloc(me->idx, (size_t)count * sizeof(*idx));
	if (idx)
		me->idx = idx;
	htab = malloc(hsize * sizeof(*htab));
	ekey = calloc(hsize * 2, sizeof(*ekey));
	etri = malloc(hsize * 2 * sizeof(*etri));
	used = calloc(ntri ? ntri : 1, 1);
	if (!rep || !idx || !htab || !ekey || !etri || !used)
		goto out;
	/* the first vertex equal to each */
	memset(htab, 0xff, hsize * sizeof(*htab));
	for (i = 0; i < (uint32_t)count; i++) {
		uint32_t h = 2166136261u, e = (uint32_t)first + i;
		int a;

		for (a = 0; a < ns; a++) {
			const uint8_t *p = s[a].ptr + e * s[a].stride;

			if (s[a].stride)
				for (k = 0; k < s[a].bytes; k++)
					h = (h ^ p[k]) * 16777619u;
		}
		h &= hsize - 1;
		while (htab[h] != 0xffff && !tl_same_vertex(s, ns, (uint32_t)first + htab[h], e, words_ok))
			h = (h + 1) & (hsize - 1);
		if (htab[h] == 0xffff) {
			htab[h] = (uint16_t)i;
			uniq++;
		}
		rep[i] = htab[h];
	}
	if (uniq * 2 > (uint32_t)count)
		goto out;		/* less than a vertex in two is shared: the windows do as well */
	/* directed edges of the triangles that have an area */
	emask = hsize * 2 - 1;
	for (i = 0; i < ntri; i++) {
		uint32_t t[3] = { rep[i * 3], rep[i * 3 + 1], rep[i * 3 + 2] };

		if (t[0] == t[1] || t[1] == t[2] || t[0] == t[2]) {
			used[i] = 1;	/* (left out) */
			continue;
		}
		for (k = 0; k < 3; k++) {
			uint32_t key = (t[k] << 16 | t[(k + 1) % 3]) + 1, h = (key * 2654435761u) >> 12 & emask;

			while (ekey[h] && ekey[h] != key)
				h = (h + 1) & emask;
			if (!ekey[h]) {
				ekey[h] = key;
				etri[h] = (uint16_t)i;
			}
		}
	}
#define TL_MESH_EMIT(tri) do { \
		idx[nout++] = (uint16_t)((uint32_t)first + rep[(tri) * 3]); \
		idx[nout++] = (uint16_t)((uint32_t)first + rep[(tri) * 3 + 1]); \
		idx[nout++] = (uint16_t)((uint32_t)first + rep[(tri) * 3 + 2]); \
		used[tri] = 1; \
	} while (0)
/* the vertex of triangle tri that is not on its edge x -> y */
#define TL_MESH_THIRD(tri, x, y) \
	(rep[(tri) * 3] == (x) && rep[(tri) * 3 + 1] == (y) ? rep[(tri) * 3 + 2] : \
	 rep[(tri) * 3 + 1] == (x) && rep[(tri) * 3 + 2] == (y) ? rep[(tri) * 3] : rep[(tri) * 3 + 1])
	/*
	 * Strips, grown the way TL_STRIPS follows them: a strip starts with a
	 * triangle and the neighbour across one of its three edges, and from
	 * there every step is forced. So each start is tried across all three
	 * edges and the longest run taken; and strips start where the mesh
	 * ends (the triangle with the fewest neighbours still to go), so that
	 * they are not cut in two by starting in their middle. (That search
	 * looks at every triangle per strip: for meshes up to 2048 triangles.)
	 */
	seen = calloc(ntri ? ntri : 1, sizeof(*seen));
	if (!seen)
		goto out;
	for (;;) {
		uint32_t best = ntri, bestn = 4, sa = 0, sb = 0, kk, len[3] = { 0, 0, 0 };
		int nb[3], r, pick = -1;

		for (i = 0; i < ntri && bestn; i++) {
			uint32_t cnt = 0;

			if (used[i])
				continue;
			if (ntri > 2048) {
				best = i;	/* the first one left */
				break;
			}
			for (r = 0; r < 3; r++) {
				int u = tl_mesh_edge(ekey, etri, emask, rep[i * 3 + (uint32_t)(r + 2) % 3],
						     rep[i * 3 + (uint32_t)(r + 1) % 3]);

				cnt += u >= 0 && !used[u] && (uint32_t)u != i;
			}
			if (cnt < bestn) {
				bestn = cnt;
				best = i;
			}
		}
		if (best == ntri)
			break;
		i = best;
		/* how far the strip gets across each edge */
		for (r = 0; r < 3; r++) {
			uint32_t bb = rep[i * 3 + (uint32_t)(r + 1) % 3], c = rep[i * 3 + (uint32_t)(r + 2) % 3];

			nb[r] = tl_mesh_edge(ekey, etri, emask, c, bb);
			if (nb[r] >= 0 && (used[nb[r]] || (uint32_t)nb[r] == i))
				nb[r] = -1;
			if (nb[r] < 0)
				continue;
			if (++stamp == 0) {		/* (wrapped) */
				memset(seen, 0, ntri * sizeof(*seen));
				stamp = 1;
			}
			seen[i] = seen[nb[r]] = stamp;
			sa = c;
			sb = TL_MESH_THIRD((uint32_t)nb[r], c, bb);
			len[r] = 1;
			for (kk = 2;; kk++) {
				uint32_t e0 = kk & 1 ? sb : sa, e1 = kk & 1 ? sa : sb;
				int v = tl_mesh_edge(ekey, etri, emask, e0, e1);

				if (v < 0 || used[v] || seen[v] == stamp)
					break;
				seen[v] = stamp;
				len[r]++;
				sa = sb;
				sb = TL_MESH_THIRD((uint32_t)v, e0, e1);
			}
			if (pick < 0 || len[r] > len[pick])
				pick = r;
		}
		TL_MESH_EMIT(i);
		if (pick < 0)
			continue;
		{
			uint32_t bb = rep[i * 3 + (uint32_t)(pick + 1) % 3], c = rep[i * 3 + (uint32_t)(pick + 2) % 3];
			uint32_t u = (uint32_t)nb[pick];

			sa = c;
			sb = TL_MESH_THIRD(u, c, bb);
			TL_MESH_EMIT(u);
		}
		for (kk = 2;; kk++) {
			uint32_t e0 = kk & 1 ? sb : sa, e1 = kk & 1 ? sa : sb, n;
			int v = tl_mesh_edge(ekey, etri, emask, e0, e1);

			if (v < 0 || used[v])
				break;
			n = TL_MESH_THIRD((uint32_t)v, e0, e1);
			TL_MESH_EMIT((uint32_t)v);
			sa = sb;
			sb = n;
		}
	}
#undef TL_MESH_EMIT
#undef TL_MESH_THIRD
	me->nidx = (int)nout;
out:
	free(htab);
	free(ekey);
	free(etri);
	free(used);
	free(seen);
}

/* The index list for this draw's arrays, or NULL: the windows take it. */
static const struct tl_mesh *tl_mesh_get(const struct tl_src *s, int ns, int words_ok, int first, int count)
{
	struct tl_mesh *me, *victim = &tl_meshes[0];
	int i, k;

	if (tl_mesh_off) {
		tl_mesh_off--;
		return NULL;
	}
	if (++tl_mesh_draws >= 64) {
		/* laid out anew again and again: these arrays do not keep a mesh */
		if (tl_mesh_builds > 8)
			tl_mesh_off = 2048;
		tl_mesh_draws = tl_mesh_builds = 0;
	}
	tl_mesh_clock++;
	for (i = 0; i < TL_MESH_SLOTS; i++) {
		me = &tl_meshes[i];
		if (me->used < victim->used)
			victim = me;
		if (!me->rep || me->count != count || me->first != first || me->ns != ns)
			continue;
		for (k = 0; k < ns; k++)
			if (me->stride[k] != s[k].stride || me->bytes[k] != s[k].bytes)
				break;
		if (k < ns)
			continue;
		if (!me->nidx) {
			/* nothing to gain last time: look again now and then */
			if (++me->skipped < 512) {
				me->used = tl_mesh_clock;
				return NULL;
			}
			victim = me;
			break;
		}
		if (tl_mesh_valid(me, s, ns, words_ok)) {
			me->used = tl_mesh_clock;
			return me;
		}
	}
	tl_mesh_builds++;
	tl_mesh_build(victim, s, ns, words_ok, first, count);
	victim->used = tl_mesh_clock;
	return victim->nidx ? victim : NULL;
}

static int mbx_draw_tl(struct backend *b, const struct be_tl *tl)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	const struct be_tl_attr *attr[4];
	struct tl_src src[4];
	int lit = (tl->flags & BE_TL_LIT) != 0, textured = (tl->flags & BE_TL_TEX) != 0;
	int tex_plain, nattr = 0, vw = 1, i, count = tl->count, strips, quads = 0, aligned = 1, start, step, chunk, drawn = 0;
	uint32_t fmt, key, hdr, room, *w, words_before = 0;
	const uint16_t *idx16 = tl->idx16;
	uint16_t win0[TL_WIN];		/* the indices of a list that fits one window (win0_n of them; -1: not made) */
	int win0_n = -1;

	if (!b->frame_open || m->dest_unit >= 0 || !tl->pos.ptr)
		return -1;
	if (textured != ((m->cur_state.flags & BE_TEXTURE) != 0) || (lit && !tl->nrm.ptr) || (textured && !tl->tex.ptr))
		return -1;
	if (tl->mode == GL_TRIANGLES)
		count -= count % 3;
	if (count < 3)
		return 0;
	/*
	 * The frame does not fit one scene: a sprite or a glyph costs a program
	 * selection and its constants here, more words than its transformed
	 * vertices, so the CPU path takes those and the words go to the meshes
	 * (tl_route_update).
	 */
	if (m->tl_small_cpu && count < m->opt_tl_small)
		return -1;
	fmt = tl->pos.type;
	attr[nattr++] = &tl->pos;
	if (lit) {
		fmt |= (uint32_t)tl->nrm.type << 4;
		attr[nattr++] = &tl->nrm;
	}
	if (tl->col.ptr) {
		fmt |= (uint32_t)tl->col.type << 8;
		attr[nattr++] = &tl->col;
	}
	if (textured) {
		fmt |= (uint32_t)tl->tex.type << 12;
		attr[nattr++] = &tl->tex;
	}
	for (i = 0; i < nattr; i++) {
		src[i].ptr = attr[i]->ptr; src[i].stride = (uint32_t)attr[i]->stride;
		src[i].words = attr[i]->words; src[i].bytes = attr[i]->bytes; src[i].fill = attr[i]->fill;
		if (attr[i]->bytes != attr[i]->words * 4 || (((uintptr_t)attr[i]->ptr | (uintptr_t)attr[i]->stride) & 3))
			aligned = 0;
		vw += attr[i]->words;
	}
	tex_plain = textured && tl->tex_rows[0] == 1.f && tl->tex_rows[1] == 0.f && tl->tex_rows[2] == 0.f &&
		    tl->tex_rows[3] == 0.f && tl->tex_rows[4] == 0.f && tl->tex_rows[5] == 1.f &&
		    tl->tex_rows[6] == 0.f && tl->tex_rows[7] == 0.f;
	key = tl_prog_key(tl, tex_plain);
	strips = tl->mode == GL_TRIANGLES && (tl->idx16 || tl->idx8) && m->opt_tl_strips;	/* an indexed list as strips */
	if (tl->mode == GL_TRIANGLES && !tl->idx16 && !tl->idx8 && m->opt_tl_strips && m->opt_tl_quads) {
		const struct tl_mesh *me = NULL;

		if (m->opt_tl_mesh && count >= TL_MESH_MIN && count <= TL_MESH_MAX && tl->first >= 0 &&
		    tl->first + count <= 65535)
			me = tl_mesh_get(src, nattr, aligned, tl->first, count);
		/* a list of quads: the same, with indices made here */
		if (me) {
			/* a mesh: its own index list, in strip order */
			idx16 = me->idx;
			count = me->nidx;
			strips = 1;
		} else if (count <= TL_WIN && count >= 6 && tl->first >= 0 && tl->first + count <= 65535) {
			/*
			 * One window (most draws: a sprite or a few): its indices are
			 * made here, once, and say whether strips pay; the draw below
			 * uses them.
			 */
			struct tl_quads q = { { -2, -2, -2 }, 0, 0, 0 };

			win0_n = tl_window_indices(win0, src, nattr, aligned, tl->first, count, &q);
			if (q.dropped || q.shared * 6 >= count / 3)
				strips = quads = 1;
			else
				win0_n = -1;
		} else if (tl_list_as_strips(src, nattr, aligned, tl->first, count)) {
			strips = quads = 1;
		}
	}

	/*
	 * A scene holds max_words (the driver's limit): a draw that does not fit
	 * the rest of this one starts a new scene, and one that would not fit an
	 * empty scene goes in pieces (lists by triangles, strips overlapping by
	 * two vertices; a fan that long is left to the CPU path).
	 */
	if (m->max_words < m->preamble_words + TL_SETUP_WORDS + 256)
		return -1;
	room = m->max_words - m->preamble_words - TL_SETUP_WORDS - 128;
	if (tl->mode == GL_TRIANGLES)
		chunk = (int)(room / (3 * (uint32_t)vw + 1)) * 3;	/* (strips: at worst a word after every triangle) */
	else
		chunk = (int)(room / (uint32_t)vw) & ~1;
	if (chunk < 6 || (tl->mode == GL_TRIANGLE_FAN && count > chunk))
		return -1;
	hdr = (m->last_hdr & 0x0803ffffu) |
	      (tl->flags & BE_TL_CULL_CCW ? 0x40000u : 0) | (tl->flags & BE_TL_CULL_CW ? 0x80000u : 0);
	hdr |= strips || tl->mode == GL_TRIANGLE_STRIP ? 0x40000000u : tl->mode == GL_TRIANGLES ? 0x70000000u : 0x50000000u;

	if (!m->tl_split) {
		/*
		 * Do not start a new scene for a T&L draw: when it does not fit the
		 * rest of this one, or the frame's budget, the CPU path takes it
		 * (fewer words; it splits the scene only when it has to). What is
		 * refused is counted: tl_route_update decides from it whether
		 * splitting should be tried.
		 */
		uint32_t need = TL_SETUP_WORDS + (uint32_t)count * (uint32_t)vw + (strips ? (uint32_t)count / 3 : 0) + 16;

		if (count > chunk || m->nwords + need > m->max_words || m->tl_frame_words + need > m->tl_budget) {
			m->tl_denied += (uint32_t)count;
			if (!m->opt_tl_small || count >= m->opt_tl_small)
				m->tl_denied_big += (uint32_t)count;
			return -1;
		}
	}
	words_before = m->nwords;
	for (start = 0; start + 2 < count; start += step) {
		int n = count - start < chunk ? count - start : chunk;
		uint32_t need = TL_SETUP_WORDS + (uint32_t)n * (uint32_t)vw + (strips ? (uint32_t)n / 3 : 0) + 16, before;

		step = tl->mode == GL_TRIANGLE_STRIP && start + n < count ? n - 2 : n;
		end_block(m);
		if (reserve(m, need)) {
			/* the scene is full: render what it holds and go on in a new one */
			if (m->drew) {
				m->splitting = 1;
				b->ops->flush(b);
				mbx_state(b, &m->cur_state);
				end_block(m);
			}
			if (reserve(m, need))
				return drawn ? 0 : -1;
		}
		before = m->nwords;
		if (tl_setup(m, tl, key, tex_plain, fmt))
			return drawn ? 0 : -1;
		m->drew = 1;
		bb_draw(m);
		put(m, hdr);
		put(m, vgp_enables(1u << m->tl_cur_slot, 0));
		w = &m->words[m->nwords];
		if (quads) {
			/* indices a window at a time, each sent while its vertices are in the cache */
			uint16_t win[TL_WIN];
			struct tl_quads q = { { -2, -2, -2 }, 0, 0, 0 };
			uint32_t *w0 = w;
			int pos;

			if (win0_n >= 0 && n == count) {
				if (win0_n >= 3)
					w = aligned ? tl_strips16_a(w, src, nattr, win0, win0_n)
						    : tl_strips16_u(w, src, nattr, win0, win0_n);
			} else for (pos = 0; pos < n; pos += TL_WIN) {
				int wn = n - pos < TL_WIN ? n - pos : TL_WIN;
				int ni = tl_window_indices(win, src, nattr, aligned, tl->first + start + pos, wn, &q);

				if (ni < 3)
					continue;
				if (w != w0)
					*w++ = 2;	/* a new strip */
				w = aligned ? tl_strips16_a(w, src, nattr, win, ni) : tl_strips16_u(w, src, nattr, win, ni);
			}
			if (w == w0) {
				/* nothing but triangles without area: no primitive block at all */
				m->nwords -= 2;
				m->tl_frame_words += m->nwords - before;
				continue;
			}
		} else if (strips) {
			if (aligned)
				w = idx16 ? tl_strips16_a(w, src, nattr, idx16 + start, n)
					  : tl_strips8_a(w, src, nattr, tl->idx8 + start, n);
			else
				w = idx16 ? tl_strips16_u(w, src, nattr, idx16 + start, n)
					  : tl_strips8_u(w, src, nattr, tl->idx8 + start, n);
		} else if (aligned && tl->idx16) {
			for (i = 0; i < n; i++)
				w = tl_vertex_a(w, src, nattr, tl->idx16[start + i]);
		} else if (aligned && !tl->idx8) {
			for (i = 0; i < n; i++)
				w = tl_vertex_a(w, src, nattr, (uint32_t)(tl->first + start + i));
		} else {
			for (i = 0; i < n; i++)
				w = tl_vertex_u_call(w, src, nattr, tl->idx16 ? tl->idx16[start + i] :
						     tl->idx8 ? tl->idx8[start + i] : (uint32_t)(tl->first + start + i));
		}
		*w++ = 3;
		m->nwords = (uint32_t)(w - m->words);
		m->tl_frame_words += m->nwords - before;
		m->block_tris = 0;
		m->block_strip = 0;
		drawn = 1;
	}
	b->stat_tris += tl->mode == GL_TRIANGLES ? count / 3 : count - 2;
	{
		/*
		 * N72_GLES_LOG_BIG=n: the first few draws of n vertices or more,
		 * with the start of their positions: what kind of mesh a game
		 * sends (which vertices repeat, and where) decides how short its
		 * stream can be made.
		 */
		static int min = -1, left = 8;

		if (min < 0)
			min = env_int("N72_GLES_LOG_BIG", 0);
		count = tl->count;
		if (min > 0 && count >= min && left > 0 && src[0].stride && aligned) {
			left--;
			fprintf(stderr, "n72-gles big draw: mode %#x, %d vertices from %d, %s, %d attributes, strides",
				tl->mode, count, tl->first, tl->idx16 ? "16-bit indices" : tl->idx8 ? "8-bit indices" : "no indices",
				nattr);
			for (i = 0; i < nattr; i++)
				fprintf(stderr, " %u", src[i].stride);
			fprintf(stderr, "; as %s, %u words in the stream; positions:",
				idx16 && !tl->idx16 ? "strips from its mesh order" : quads ? "quad strips" : strips ? "strips" : "sent as it is",
				m->nwords - words_before);
			for (i = 0; i < 36 && i < count; i++) {
				const float *p = (const float *)(src[0].ptr + (uint32_t)(tl->first + i) * src[0].stride);

				fprintf(stderr, "%s(%.1f %.1f %.1f)", i % 3 ? " " : "\n   ", (double)p[0], (double)p[1],
					src[0].words > 2 ? (double)p[2] : 0.);
			}
			fprintf(stderr, "\n");
			if (getenv("N72_GLES_DUMP_BIG")) {
				/* the whole arrays, for looking at the mesh offline: count, attributes, then per
				 * attribute its element size and count elements */
				char name[256];
				FILE *f;

				snprintf(name, sizeof(name), "%s/big_%d_%d.bin", getenv("N72_GLES_DUMP_BIG"), count, left);
				f = fopen(name, "wb");
				if (f) {
					uint32_t hdr2[2] = { (uint32_t)count, (uint32_t)nattr };
					int a;

					fwrite(hdr2, 4, 2, f);
					for (a = 0; a < nattr; a++) {
						uint32_t bytes = src[a].words * 4;

						fwrite(&bytes, 4, 1, f);
						for (i = 0; i < count; i++)
							fwrite(src[a].ptr + (uint32_t)(tl->first + i) * src[a].stride, 1, bytes, f);
					}
					fclose(f);
				}
			}
		}
	}
	return 0;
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
	if (m->blend_scene && m->drew) {	/* back to a normal scene first */
		end_block(m);
		b->ops->flush(b);
	}
	m->blend_scene = 0;
	if (m->opt_no_depth_clear && (mask & GL_DEPTH_BUFFER_BIT)) {
		mask &= ~GL_DEPTH_BUFFER_BIT;	/* rely on the background depth register (0x6dc) */
		if (!(mask & GL_COLOR_BUFFER_BIT))
			return;
		isp = ISP_CLEAR_COLOR;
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
	end_block(m);
	reserve(m, 48);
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
}

/* --------------------------------------------------------------- frames */

static void mbx_begin(struct backend *b, struct be_target *t)
{
	struct mbx_backend *m = (struct mbx_backend *)b;

	b->target = t;
	b->frame_open = 1;
	m->submitted = 0;
	m->last_hdr = HDR_LIST;
	m->dest_unit = -1;
	m->blend_scene = 0;
	m->splitting = 0;
	preamble(m);
	b->stat_frames++;
}

/*
 * The T&L word budget (see struct mbx_backend), settled whenever a scene is
 * rendered for another reason than a full stream: the scenes since the last
 * such point are what one frame put into the stream.
 */
/*
 * T&L routing, settled with the budget once a frame (as tl_budget_update
 * counts frames: every scene rendered for another reason than a full stream).
 *
 * A frame that fits one scene with everything on the hardware needs none of
 * this, and nothing here changes for it. For one that does not there are
 * three ways out, and which is fastest depends on the application:
 *
 * 1. Small draws to the CPU path (tl_small_cpu). A quad through the vertex
 *    processor costs its setup, some tens of words; transformed here it is
 *    four vertices. Once a frame was tight (a draw was refused or a scene
 *    was split) draws of fewer than opt_tl_small vertices go to the CPU and
 *    the meshes get the room. Off again once the stream stays under a third
 *    full.
 *
 * 2. The rest of the big draws to the CPU path, in one scene (the budget:
 *    what this did alone before). Costs CPU time: some 4 us a vertex.
 *
 * 3. More scenes (tl_split). Costs the GPU a render pass a scene: about
 *    12 ms for a full screen, whatever the pass holds.
 *
 * Between 2 and 3 no rule decides: Galaxy on Fire's menus (500 quads over
 * lit meshes, 12000 vertices refused a frame) run at 9 frames a second with 2
 * and 19 with 3; Spore, with its main thread and the GPU both near their
 * limit, lost a whole render to 3. So both are timed. When the big draws
 * refused in TLR_WIN frames come to TLR_BIG vertices a frame or more, the
 * frames' times so far are the measure of 2; then 3 runs for as many frames
 * (after TLR_SKIP to settle) and stays if it is at least 6 % faster. The
 * loser is not tried again until the scene has changed (the words a frame
 * takes, smoothed, moved by 30 %) or, after a refusal, TLR_HOLD frames have
 * passed.
 *
 * N72_GLES_VGP_SPLIT=0 / 1 fix the answer (as before / always split);
 * N72_GLES_VGP_SMALL=n sets the size for 1 (0: off).
 */
enum { TLR_IDLE, TLR_TRY, TLR_SPLIT, TLR_HELD };
#define TLR_WIN		16
#define TLR_SKIP	4
#define TLR_BIG		2000u
#define TLR_HOLD	600

#ifdef N72_HOST
uint64_t (*n72_host_clock)(void);	/* tests: the clock tl_route_update reads */
int n72_host_tl_split, n72_host_tl_small_cpu;	/* tests: the routing in force */
#endif

static uint32_t tlr_window_time(struct mbx_backend *m)
{
	/* per frame, without the longest (a load, a stall) */
	return m->tlr_n > 1 ? (m->tlr_sum - m->tlr_max) / (uint32_t)(m->tlr_n - 1) : m->tlr_sum;
}

static void tlr_window_reset(struct mbx_backend *m)
{
	m->tlr_n = 0;
	m->tlr_sum = m->tlr_max = m->tlr_denied = 0;
}

static int tlr_scene_changed(struct mbx_backend *m)
{
	uint32_t a = m->tlr_words, b = m->tlr_sig, d = a > b ? a - b : b - a;

	if (d * 10 <= b * 3) {
		m->tlr_off = 0;
		return 0;
	}
	return ++m->tlr_off >= 8;
}

/* N72_GLES_VGP_STATS=1 also logs what the routing decides */
static void tlr_log(const char *what, uint32_t a, uint32_t b)
{
	static int on = -1;

	if (on < 0)
		on = getenv("N72_GLES_VGP_STATS") != NULL;
	if (on)
		fprintf(stderr, "n72-gles T&L routing: %s (%u, %u)\n", what, a, b);
}

static void tl_route_update(struct mbx_backend *m)
{
	uint64_t now;
	uint32_t dt;
	int tight = m->tl_denied || m->frame_splits;

	/* 1: small draws */
	if (m->opt_tl_small) {
		if (tight) {
			if (!m->tl_small_cpu)
				tlr_log("small draws to the CPU path (vertices refused, words of the frame)", m->tl_denied, m->frame_words);
			m->tl_small_cpu = 1;
			m->tlr_loose = 0;
		} else if (m->tl_small_cpu && m->frame_words < m->max_words / 3 && ++m->tlr_loose >= 60) {
			m->tl_small_cpu = 0;
			tlr_log("small draws back on the hardware (words of the frame)", m->frame_words, 0);
		}
	}
	if (m->opt_tl_split >= 0)
		goto out;

	/* 2 or 3 */
#ifdef N72_HOST
	now = n72_host_clock ? n72_host_clock() : now_us();
#else
	now = now_us();
#endif
	dt = m->tlr_t && now - m->tlr_t < 250000u ? (uint32_t)(now - m->tlr_t) : 250000u;
	m->tlr_t = now;
	m->tlr_words += ((int32_t)m->frame_words - (int32_t)m->tlr_words) / 8;	/* smoothed: frames of several targets alternate */
	m->tlr_sum += dt;
	if (dt > m->tlr_max)
		m->tlr_max = dt;
	m->tlr_denied += m->tl_denied_big;
	m->tlr_n++;

	switch (m->tlr_state) {
	case TLR_IDLE:
		if (m->tlr_n < TLR_WIN)
			break;
		if (m->tlr_denied >= TLR_BIG * TLR_WIN) {
			m->tlr_base = tlr_window_time(m);
			m->tlr_sig = m->tlr_words;
			m->tlr_state = TLR_TRY;
			m->tlr_skip = TLR_SKIP;
			m->tl_split = 1;
			tlr_log("trying split frames (us a frame in one scene, big vertices refused a frame)", m->tlr_base,
				m->tlr_denied / TLR_WIN);
		}
		tlr_window_reset(m);
		break;
	case TLR_TRY:
		if (m->tlr_skip) {
			if (!--m->tlr_skip)
				tlr_window_reset(m);
			break;
		}
		if (m->tlr_n < TLR_WIN)
			break;
		tlr_log(tlr_window_time(m) * 100u < m->tlr_base * 94u ? "split frames kept (us a frame split, in one scene)" :
			"split frames dropped (us a frame split, in one scene)", tlr_window_time(m), m->tlr_base);
		if (tlr_window_time(m) * 100u < m->tlr_base * 94u) {
			m->tlr_state = TLR_SPLIT;
			m->tlr_sig = m->tlr_words;	/* (the words of split frames: more than before) */
			m->tlr_quiet = m->tlr_off = 0;
		} else {
			m->tlr_state = TLR_HELD;
			m->tlr_hold = TLR_HOLD;
			m->tlr_off = 0;
			m->tl_split = 0;
		}
		tlr_window_reset(m);
		break;
	case TLR_SPLIT:
		/* nothing split for a while, or another scene: decide again */
		m->tlr_quiet = m->frame_splits ? 0 : m->tlr_quiet + 1;
		if (m->tlr_quiet >= 60 || tlr_scene_changed(m)) {
			if (m->tlr_quiet >= 60)
				m->tl_budget = m->max_words;	/* everything fits one scene now */
			tlr_log("split frames ended (frames without a split, smoothed words)", (uint32_t)m->tlr_quiet, m->tlr_words);
			m->tlr_state = TLR_IDLE;
			m->tl_split = 0;
			tlr_window_reset(m);
		}
		break;
	case TLR_HELD:
		if (!--m->tlr_hold || tlr_scene_changed(m)) {
			m->tlr_state = TLR_IDLE;
			tlr_window_reset(m);
		}
		break;
	}
out:
	m->tl_denied = m->tl_denied_big = 0;
#ifdef N72_HOST
	n72_host_tl_split = m->tl_split;
	n72_host_tl_small_cpu = m->tl_small_cpu;
#endif
}

static void tl_budget_update(struct mbx_backend *m)
{
	int split = m->tl_split;	/* (as this frame was drawn) */

	tl_route_update(m);
	if (split) {
		/* no budget while frames are split for T&L: it is kept for afterwards */
	} else if (m->tl_frame_words) {
		if (m->frame_splits) {
			/* it overflowed with T&L draws in it: give them less next time */
			uint32_t used = m->tl_frame_words < m->tl_budget ? m->tl_frame_words : m->tl_budget;

			m->tl_budget = used / 4 * 3;
		} else if (m->frame_words < m->max_words / 4 * 3 && m->tl_budget < m->max_words) {
			m->tl_budget += m->max_words / 16;
		}
	} else if (!m->frame_splits && m->frame_words < m->max_words / 2 && m->tl_budget < m->max_words) {
		m->tl_budget += m->max_words / 16;	/* there was room: try again */
	}
	if (m->tl_budget > m->max_words)
		m->tl_budget = m->max_words;
	m->frame_splits = 0;
	m->tl_frame_words = m->frame_words = 0;
}

static int mbx_be_flush(struct backend *b)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct be_target *t = b->target;
	struct mbx_ta_frame fr;
	uint64_t t_sub;
	int ret;

	if (!b->frame_open || !m->drew) {
		m->splitting = 0;
		return 0;
	}
	end_block(m);
	if (reserve(m, 2))
		return -1;
	put(m, 0xf0000000);
	memset(&fr, 0, sizeof(fr));
	fr.words = (uintptr_t)m->words;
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
		    (!t->depth_gpu || (m->ending && !m->submitted && !m->opt_depth_load))) {
			nw = (nw + 15) & ~15u;
			nh = (nh + 15) & ~15u;
			fr.width = !nw ? 16 : nw < t->width ? nw : t->width;
			fr.height = !nh ? 16 : nh < t->height ? nh : t->height;
		}
	}
	fr.stride = t->stride;
	fr.timeout_ms = m->timeout_ms;
	if (t->depth_gpu && !(m->blend_scene && m->opt_blend_scene == 2)) {
		fr.flags |= MBX_TA_DEPTH;
		fr.depth_gpu = t->depth_gpu;
		if (m->submitted || m->opt_depth_load)
			fr.flags |= MBX_TA_DEPTH_LOAD;
	}
	fr.flags |= m->opt_taflags;
	if (!m->submitted && ((m->opt_discard && m->full_clear_first) || t->undefined))
		fr.flags |= MBX_TA_DISCARD;
	if (m->opt_dither)
		fr.flags |= MBX_TA_DITHER;
	if (m->opt_clkgate)
		fr.flags |= MBX_TA_CLKGATE;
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
	if (m->opt_async && !async_off && !t->sync)
		fr.flags |= MBX_TA_ASYNC | (fence_off ? 0 : MBX_TA_FENCE);
	t_sub = m->opt_stats ? now_us() : 0;
	ret = mbx_ta_submit(m->fd, &fr);
	if (ret && errno == EINVAL && (fr.flags & MBX_TA_FENCE)) {
		fence_off = 1;		/* an older kernel: no fences */
		fr.flags &= ~MBX_TA_FENCE;
		ret = mbx_ta_submit(m->fd, &fr);
	}
	if (ret && errno == EINVAL && (fr.flags & MBX_TA_ASYNC)) {
		async_off = 1;		/* ... nor asynchronous frames */
		fr.flags &= ~MBX_TA_ASYNC;
		ret = mbx_ta_submit(m->fd, &fr);
	}
	/*
	 * Kernels before vmemdup copy the stream with kmalloc: a large scene
	 * (order 5 for ~100 KB) can fail when memory is fragmented. Reclaim
	 * usually frees a block within a few milliseconds; a lost scene would
	 * be a garbage frame on a window-backed target.
	 */
	for (int tries = 0; ret && errno == ENOMEM && tries < 8; tries++) {
		struct timespec ts = { 0, 2000000 };

		nanosleep(&ts, NULL);
		ret = mbx_ta_submit(m->fd, &fr);
		b->stat_retries++;
	}
	b->stat_submits++;
	b->stat_words += m->nwords;
	m->frame_words += m->nwords;
	if (m->splitting)
		m->frame_splits++;
	else
		tl_budget_update(m);
	m->splitting = 0;
	b->stat_ta_us += fr.ta_us;
	if (!(fr.flags & MBX_TA_ASYNC))
		b->stat_render_us += fr.render_us;
	if (ret)
		fprintf(stderr, "be_mbx: MBX_IOC_TA_FRAME failed: %s, stage %u status %08x (%u words)\n",
			strerror(errno), fr.stage, fr.status, m->nwords);
	else if (m->opt_stats)
		fprintf(stderr, "be_mbx: %u words, TA %u us, render %u us, ioctl %u us, since scene start %u us\n",
			m->nwords, fr.ta_us, fr.flags & MBX_TA_ASYNC ? 0 : fr.render_us, (unsigned)(now_us() - t_sub),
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
		async_fd = m->fd;
		async_seq = fr.render_us;	/* seq */
		async_frames[async_frames_at++ % ASYNC_FRAMES] = b->frame_id;
		async_fenced_gpu = (fr.status & MBX_TA_STATUS_FENCED) ? fr.dst_gpu : 0;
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
	b->frame_open = 0;
	b->target = NULL;
	b->frame_id = next_frame_id();
}

static void mbx_destroy(struct backend *b)
{
	struct mbx_backend *m = (struct mbx_backend *)b;

	free(m->words);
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
	m->opt_async = env_int("N72_GLES_ASYNC", 1);
	m->opt_preamble = env_int("N72_GLES_PREAMBLE", 1);
	m->opt_discard = env_int("N72_GLES_DISCARD", 1);	/* a frame opening with a full colour clear skips the background load */
	m->opt_dither = env_int("N72_GLES_DITHER", 0);
	m->opt_twiddle = env_int("N72_GLES_TWIDDLE", 1);	/* iOS twiddles glTexImage2D textures: linear ones fetch far slower (bilinear full-screen quad 11.1 -> 5.4 ms) */
	m->opt_mipmap = env_int("N72_GLES_MIPMAP", 0);
	m->opt_block_tris = env_int("N72_GLES_BLOCK_TRIS", 32);
	m->opt_quad_strips = env_int("N72_GLES_QUAD_STRIPS", 1);
	m->opt_tl_strips = env_int("N72_GLES_VGP_STRIPS", 1);	/* indexed lists: chain triangles that share an edge into strips */
	m->opt_state_stats = getenv("N72_GLES_STATE_STATS") != NULL;
	tl_pld_ahead = env_int("N72_GLES_PLD", 18);
	m->opt_tl_mesh = env_int("N72_GLES_VGP_MESH", 1);	/* big non-indexed lists: one index list per mesh, in strip order */
	m->opt_tl_quads = env_int("N72_GLES_VGP_QUADS", 1);	/* non-indexed lists: repeated vertices found by comparing, then strips */
	m->opt_tl_split = env_int("N72_GLES_VGP_SPLIT", -1);	/* T&L draws may start new scenes (and go in pieces; no budget): 1 always, 0 never, unset: timed (tl_route_update) */
	m->tl_split = m->opt_tl_split > 0;
	m->opt_tl_small = env_int("N72_GLES_VGP_SMALL", 16);	/* draws below this many vertices: CPU path while frames are tight (0: never) */
	m->opt_blend_type = env_int("N72_GLES_BLEND_TYPE", 1);
	{
		const char *e = getenv("N72_GLES_BLEND_MODE");

		m->opt_blend_mode = e && !strcmp(e, "pt") ? 1 : e && !strcmp(e, "tex") ? 2 : 0;
	}
	m->opt_vp_words = env_int("N72_GLES_VIEWPORT_WORDS", 0);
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
	m->opt_depth_load = env_int("N72_GLES_DEPTH_LOAD", 0);
	m->opt_small_frames = env_int("N72_GLES_SMALL_FRAMES", 1);
	m->b.small_frames = m->opt_small_frames;
	m->opt_no_depth_clear = env_int("N72_GLES_NO_DEPTH_CLEAR", 0);
	m->opt_taflags = (uint32_t)env_int("N72_GLES_TAFLAGS", 0);
	m->opt_combine0 = getenv("N72_GLES_COMBINE0") ? strtol(getenv("N72_GLES_COMBINE0"), NULL, 0) : -1;
	m->opt_combine1 = getenv("N72_GLES_COMBINE1") ? strtol(getenv("N72_GLES_COMBINE1"), NULL, 0) : -1;
	m->dest_unit = -1;
	m->opt_clkgate = env_int("N72_GLES_CLKGATE", 0);
	m->opt_verbose = env_int("N72_GLES_VERBOSE", 0);
	m->opt_stats = env_int("N72_GLES_STATS", 0);
	m->timeout_ms = (uint32_t)env_int("N72_GLES_TIMEOUT_MS", 0);
	m->max_words = (uint32_t)env_int("N72_GLES_MAX_WORDS", TA_MAX_WORDS);
	if (m->max_words < 4096)
		m->max_words = 4096;
	m->tl_budget = m->max_words;
	if (m->opt_block_tris < 1)
		m->opt_block_tris = 1;
	if (reserve(m, 4096)) {
		free(m);
		return NULL;
	}
	return &m->b;
}
