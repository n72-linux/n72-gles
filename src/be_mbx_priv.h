/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite tile-accelerator backend shared state and helpers.
 * be_mbx.c: stream, state, plain draws, scenes, backend entry points;
 * be_mbx_tnl.c: hardware transform & lighting.
 */
#ifndef BE_MBX_PRIV_H
#define BE_MBX_PRIV_H

#include <stdint.h>
#include <string.h>
#include "gl_context.h"
#include <n72mbxmem.h>

#define TA_INITIAL_WORDS	(64 * 1024)
#define TA_MAX_WORDS		262144		/* apple-mbx rejects longer streams: scenes split at max_words */
#define TA_RING_BUFS		4		/* MBX_TA_QUEUE + 1: next slot is idle once submit returns */
#define BLOCK_TRIS		32		/* triangles per list block */

#define HDR_STRIP	0x48000000u
#define HDR_LIST	0x78020000u
#define HDR_LINE_STRIP	0x68020000u
#define HDR_POINTS	0xe8020000u
#define VGP_ENABLES	0xb00e4000u
#define FMT_XYZ		0x3u
#define FMT_XYZC	0x503u
#define FMT_XYZCUV	0x2503u
#define FMT_XYZCUV2	0x22503u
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
#define TL_C_TEX1	0x10		/* 2 rows: stage 1 u, v */
#define TL_C_CLIP0	0x12		/* user clip plane 0 (object space) */
#define TL_C_MV_Z	0x13		/* modelview row 2 for fog distance */
#define TL_C_FOG	0x14		/* fog parameters */
#define TL_C_LIGHT	0x30		/* 4 per light: direction, half vector, diffuse, specular */
#define TL_WIN		96		/* vertices per non-indexed quad window */
#define TL_MESH_SLOTS	4

struct tl_mesh {
	int count, first, ns;		/* what it was made for */
	uint32_t stride[5], bytes[5];
	uint16_t *rep;			/* [count]: the first vertex equal to vertex i (i: none before) */
	uint16_t *idx;			/* the triangles in strip order, three elements each */
	int nidx;			/* 0: not worth it (too few shared vertices) */
	uint32_t used, skipped;
};

/* a program for the vertex processor (tl_build): position independent, no jumps */
struct tl_prog {
	uint32_t code[2 * TL_MAX_INS];
	int n, page, err;
};

struct mbx_backend {
	struct backend b;
	int fd;
	uint32_t *words;
	uint32_t nwords, cap;
	struct mbx_buf ta_ring[TA_RING_BUFS];
	uint32_t ta_ring_cap[TA_RING_BUFS];
	unsigned ta_ring_idx;
	uint32_t preamble_words;
	/* per frame */
	int submitted;		/* scenes already rendered for this frame (later ones load the buffers) */
	int drew;		/* something after the preamble */
	/*
	 * The depth buffer in memory: a scene gets it (loads and stores it) only
	 * when one of its draws tests or writes depth or it clears depth; the
	 * others leave it as it is. depth_stored: a scene of this frame stored
	 * it, so the next one that needs it loads it.
	 */
	int scene_depth, depth_stored;
	int full_clear_first;	/* the first thing in the scene is a full colour clear */
	int bg_clear;		/* clear colour (+ depth) via kernel MBX_TA_CLEAR_BG */
	uint32_t bg_clear_argb, bg_clear_depth;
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
	int last_ntex;
	int have_state;
	int fog_color_sent;
	uint32_t last_fog_color;
	struct be_state cur_state;	/* as set by the front end (re-applied after a mid-draw flush) */
	uint32_t cur_isp, cur_tsp, cur_fmt, cur_tex[6];	/* its words (emitted lazily by mbx_draw / draw_tl) */
	int cur_ntex;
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
	uint32_t tl_mvp_raw[16];	/* raw column-major MVP last sent to TL_C_MVP..TL_C_FAR (valid when tl_const_ok[0]) */
	uint32_t tl_color_raw[4];	/* raw tl->color last sent to TL_C_COLOR (valid when tl_const_ok[TL_C_COLOR]) */
	uint8_t tl_const_ok[TL_NCONST];
	float tl_vp[6];
	int tl_vp_ok;
	uint16_t tl_win0[TL_WIN];	/* scratch for a single-window non-indexed quad list */
	int opt_tl_strips;
	int opt_tl_quads, opt_tl_mesh;
	struct mbx_buf dummy_tex;	/* 8x8 white L8 dummy texture for untextured partial glColorMask */
	struct tl_mesh tl_meshes[TL_MESH_SLOTS];
	uint32_t tl_mesh_clock, tl_mesh_draws, tl_mesh_builds, tl_mesh_off;
	int sc_x, sc_y, sc_w, sc_h, sc_sent;
	/* options */
	int opt_quad_strips, block_strip;
	int opt_async;
	int opt_twiddle, opt_mipmap;
	uint32_t max_words;
#ifdef N72_GLES_DEBUG
	int opt_state_stats, opt_verbose, opt_stats;
	uint64_t t_scene;
#endif
};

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
	if (m->cur_state.flags & (BE_DEPTH_TEST | BE_DEPTH_WRITE))
		m->scene_depth = 1;
	if (!m->b.ext_w)
		bb_all(m);
	else
		bb_add(m, m->b.ext_w, m->b.ext_h);
}

/*
 * Hidden: a visible global of a -fPIC build is interposable, which would keep the
 * compiler from inlining mbx_end_block, mbx_reserve and mbx_state into their callers in be_mbx.c.
 */
#pragma GCC visibility push(hidden)

/* be_mbx.c */
uint64_t mbx_now_us(void);
int mbx_env_int(const char *n, int def);
int mbx_reserve(struct mbx_backend *m, uint32_t n);
void mbx_end_block(struct mbx_backend *m);
void mbx_state(struct backend *b, const struct be_state *s);

/* be_mbx_tnl.c */
int mbx_draw_tl(struct backend *b, const struct be_tl *tl);
void mbx_tl_meshes_free(struct mbx_backend *m);

#pragma GCC visibility pop

#endif
