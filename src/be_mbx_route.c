/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite backend, the T&L word budget and routing, settled once a frame.
 */
#include <stdio.h>
#include <stdlib.h>
#include "be_mbx_priv.h"

/*
 * The T&L word budget (see struct mbx_backend), settled whenever a scene is
 * rendered for another reason than a full stream: the scenes since the last
 * such point are what one frame put into the stream.
 */
/*
 * T&L routing, settled with the budget once a frame (as mbx_tl_budget_update
 * counts frames: every scene rendered for another reason than a full stream).
 *
 * A frame that fits one scene with everything on the hardware needs none of
 * this, and nothing here changes for it. For one that does not there are
 * three ways out, and which is fastest depends on the application:
 *
 * 1. Small draws to the CPU path (tl_small_cpu). A quad through the vertex
 *    processor costs its setup, some tens of words; transformed here it is
 *    four vertices. Once a frame was tight (a draw was refused or a scene
 *    was split) draws of fewer than TL_SMALL vertices go to the CPU and
 *    the meshes get the room. Off again once the stream stays under a third
 *    full. Only in one scene: with 3 the small draws stay on the hardware
 *    (Galaxy on Fire's menu, 500 quads over split scenes: 15.2 FPS with
 *    them on the hardware, 14.9 on the CPU, 2026-11-24).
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
 * TL_SMALL is the size for 1.
 */
enum { TLR_IDLE, TLR_TRY, TLR_SPLIT, TLR_HELD };
#define TLR_WIN		16
#define TLR_SKIP	4
#define TLR_BIG		2000u
#define TLR_HOLD	600

#ifdef N72_HOST
uint64_t (*n72_host_clock)(void);	/* tests: the clock tl_route_update reads */
int n72_host_force_split;	/* tests: always split, no timed decision */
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
	if (tight) {
		if (!m->tl_small_cpu)
			tlr_log("small draws to the CPU path (vertices refused, words of the frame)", m->tl_denied, m->frame_words);
		m->tl_small_cpu = 1;
		m->tlr_loose = 0;
	} else if (m->tl_small_cpu && m->frame_words < m->max_words / 3 && ++m->tlr_loose >= 60) {
		m->tl_small_cpu = 0;
		tlr_log("small draws back on the hardware (words of the frame)", m->frame_words, 0);
	}
#ifdef N72_HOST
	if (n72_host_force_split) {
		m->tl_split = 1;
		goto out;
	}
#endif

	/* 2 or 3 */
#ifdef N72_HOST
	now = n72_host_clock ? n72_host_clock() : mbx_now_us();
#else
	now = mbx_now_us();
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
#ifdef N72_HOST
out:
#endif
	m->tl_denied = m->tl_denied_big = 0;
#ifdef N72_HOST
	n72_host_tl_split = m->tl_split;
	n72_host_tl_small_cpu = m->tl_small_cpu;
#endif
}

void mbx_tl_budget_update(struct mbx_backend *m)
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
