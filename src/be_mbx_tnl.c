/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite backend, hardware transform & lighting (draw_tl; see be_mbx.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "be_mbx_priv.h"
#include "vgp_asm.h"

typedef uint32_t __attribute__((may_alias)) tl_u32;	/* a word of an array of anything */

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
	m->b.state_epoch++;	/* a state block of the T&L input format: the next CPU-path draw sends its own */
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

/*
 * Loads at any address: ARMv6 with the kernel's unaligned access on, so the
 * compiler makes single ldr/ldrh of these (a memcpy of a variable size was a
 * libc call per attribute and vertex: 7.6 % of Galaxy on Fire's main thread).
 */
static inline uint32_t tl_ld32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return v;
}

static inline uint32_t tl_ld16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, 2);
	return v;
}

static inline __attribute__((always_inline)) uint32_t *tl_vertex_u(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	*w++ = 0;
	do {
		const uint8_t *p = s->ptr + e * s->stride;

		/* what the arrays come as (gl_vgp.c attr): floats, fixed and shorts of 2 to 4 */
		switch (s->bytes) {
		case 16: w[3] = tl_ld32(p + 12);	/* fall through */
		case 12: w[2] = tl_ld32(p + 8);	/* fall through */
		case 8: w[1] = tl_ld32(p + 4);	/* fall through */
		case 4: w[0] = tl_ld32(p);
			break;
		case 6: w[0] = tl_ld32(p);	/* three shorts and the fill's upper half */
			w[1] = tl_ld16(p + 4) | (s->fill & 0xffff0000u);
			break;
		default:
			w[s->words - 1] = s->fill;
			memcpy(w, p, s->bytes);
			break;
		}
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

#define TL_PLD_AHEAD	18	/* vertices (three pairs) */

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
		 */
		for (k = 0; k < ns; k++) {
			const uint8_t *ahead = s[k].ptr + (e + TL_PLD_AHEAD) * s[k].stride;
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

int mbx_draw_tl(struct backend *b, const struct be_tl *tl)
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

	if (!b->frame_open || !tl->pos.ptr)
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
	 * (tl_route_update). Not while scenes are split: there is room for
	 * everything then, and the CPU would only add its own time.
	 */
	if (m->tl_small_cpu && !m->tl_split && count < TL_SMALL)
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
	/*
	 * (strips: at worst a word after every triangle). Most draws fit an empty
	 * scene many times over, and a division is a library call on the ARM1176:
	 * chunk is the draw then, which makes the same pieces (one).
	 */
	if (tl->mode == GL_TRIANGLES)
		chunk = (uint32_t)count * (3 * (uint32_t)vw + 1) <= 3 * room && count >= 6 ? count
			: (int)(room / (3 * (uint32_t)vw + 1)) * 3;
	else
		chunk = ((uint32_t)count + 1) * (uint32_t)vw <= room && count >= 6 ? (count + 1) & ~1
			: (int)(room / (uint32_t)vw) & ~1;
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
			if (count >= TL_SMALL)
				m->tl_denied_big += (uint32_t)count;
			return -1;
		}
	}
	words_before = m->nwords;
	for (start = 0; start + 2 < count; start += step) {
		int n = count - start < chunk ? count - start : chunk;
		uint32_t need = TL_SETUP_WORDS + (uint32_t)n * (uint32_t)vw + (strips ? (uint32_t)n / 3 : 0) + 16, before;

		step = tl->mode == GL_TRIANGLE_STRIP && start + n < count ? n - 2 : n;
		mbx_end_block(m);
		if (mbx_reserve(m, need)) {
			/* the scene is full: render what it holds and go on in a new one */
			if (m->drew) {
				m->splitting = 1;
				b->ops->flush(b);
				mbx_state(b, &m->cur_state);
				mbx_end_block(m);
			}
			if (mbx_reserve(m, need))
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
		static const char *dump_dir;

		if (min < 0) {
			min = mbx_env_int("N72_GLES_LOG_BIG", 0);
			dump_dir = getenv("N72_GLES_DUMP_BIG");
		}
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
			if (dump_dir) {
				/* the whole arrays, for looking at the mesh offline: count, attributes, then per
				 * attribute its element size and count elements */
				char name[256];
				FILE *f;

				snprintf(name, sizeof(name), "%s/big_%d_%d.bin", dump_dir, count, left);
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
