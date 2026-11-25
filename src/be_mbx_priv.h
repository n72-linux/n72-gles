/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite tile-accelerator backend, what its files share.
 * be_mbx.c: the stream, state, plain draws, scenes and the backend's entry
 * points; be_mbx_tnl.c: hardware transform & lighting; be_mbx_route.c: the
 * per-frame T&L routing and word budget.
 */
#ifndef BE_MBX_PRIV_H
#define BE_MBX_PRIV_H

#include <stdint.h>
#include <string.h>
#include "gl_context.h"
#include "mbxmem.h"

#define TA_INITIAL_WORDS	(64 * 1024)
#define TA_MAX_WORDS		262144		/* apple-mbx refuses longer streams (MBX_TA_MAX_WORDS): the scene is split (N72_GLES_MAX_WORDS) */
#define TA_RING_BUFS		4		/* MBX_TA_QUEUE + 1: next slot is idle once submit returns */
#define BLOCK_TRIS		32		/* triangles per list block */

#define HDR_STRIP	0x48000000u
#define HDR_LIST	0x78020000u
#define VGP_ENABLES	0xb00e4000u
#define FMT_XYZ		0x3u
#define FMT_XYZC	0x503u
#define FMT_XYZCUV	0x2503u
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
#define TL_WIN		96		/* vertices per non-indexed quad window */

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
	uint32_t last_isp, last_tsp, last_fmt, last_tex[3], last_hdr;
	int have_state;
	struct be_state cur_state;	/* as set by the front end (re-applied after a mid-draw flush) */
	uint32_t cur_isp, cur_tsp, cur_fmt, cur_tex[3];	/* its words (emitted lazily by mbx_draw / draw_tl) */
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
	uint32_t tl_denied;		/* this frame: vertices of T&L draws refused for room */
	int tlr_state, tlr_n, tlr_skip, tlr_quiet, tlr_hold, tlr_off;
	uint32_t tlr_sum, tlr_max, tlr_base, tlr_denied, tlr_words, tlr_sig;
	uint64_t tlr_t;
	int opt_tl_quads, opt_tl_mesh, opt_state_stats;
	int frame_splits;	/* scenes rendered early because the stream was full */
	int splitting;		/* the flush under way is one of those */
	int sc_x, sc_y, sc_w, sc_h, sc_sent;
	/* options */
	int opt_quad_strips, block_strip;
	int opt_async;
	int opt_twiddle, opt_mipmap, opt_verbose;
	int opt_blend_scene;	/* with a depth buffer: 0 same scene (default), 1 own scene (DEPTH_LOAD), 2 own scene without the depth buffer */
	int blend_scene;	/* the open scene holds blended objects only (opt_blend_scene 2: rendered without depth) */
	uint32_t max_words;
	int opt_stats;
	uint64_t t_scene;	/* scene start (N72_GLES_STATS) */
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
#ifdef N72_HOST
extern int n72_host_force_split;	/* tests: T&L draws always split (be_mbx_route.c) */
#endif
int mbx_env_int(const char *n, int def);
int mbx_reserve(struct mbx_backend *m, uint32_t n);
void mbx_end_block(struct mbx_backend *m);
void mbx_state(struct backend *b, const struct be_state *s);

/* be_mbx_tnl.c */
int mbx_draw_tl(struct backend *b, const struct be_tl *tl);

/* be_mbx_route.c */
void mbx_tl_budget_update(struct mbx_backend *m);

#pragma GCC visibility pop

#endif
