/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: MBX Lite backend, hardware transform & lighting (draw_tl; see be_mbx.c).
 */
#include <stddef.h>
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
static uint32_t tl_prog_key(const struct be_tl *tl, int tex_plain, int tex1_plain)
{
	uint32_t fog = tl->flags & BE_TL_FOG_MASK;
	uint32_t fbits_key = fog == BE_TL_FOG_LINEAR ? 1u : fog == BE_TL_FOG_EXP ? 2u : fog == BE_TL_FOG_EXP2 ? 3u : 0u;

	return 0x80000000u |
	       (tl->flags & (BE_TL_LIT | BE_TL_COLOR_MATERIAL | BE_TL_NORMALIZE | BE_TL_SPECULAR | BE_TL_TEX)) |
	       (tl->flags & BE_TL_CLIP0 ? 1u << 5 : 0) |
	       (fbits_key << 6) |
	       (tl->flags & BE_TL_TEX1 ? 1u << 10 : 0) |
	       (tl->col.ptr ? 1u << 8 : 0) | (tex_plain ? 1u << 9 : 0) |
	       (tex1_plain ? 1u << 11 : 0) | (uint32_t)tl->nlights << 12;
}

static void tl_emit_fog(struct tl_prog *p, const struct be_tl *tl)
{
	uint32_t fmode = tl->flags & BE_TL_FOG_MASK;
	const vgp_src pos = VGP_V(0), r8 = VGP_SWZ(VGP_R(8), VGP_WWWW);
	const vgp_src k_zero = VGP_SWZ(VGP_C(TL_C_K), VGP_XXXX), k_one = VGP_SWZ(VGP_C(TL_C_K), VGP_WWWW);

	if (!fmode)
		return;
	tl_ins(p, VGP_DP4, VGP_TMP(8), VGP_MW, pos, VGP_C(TL_C_MV_Z), 0);
	tl_ins(p, VGP_MAX, VGP_TMP(8), VGP_MW, r8, VGP_NEG(r8), 0);
	if (fmode == BE_TL_FOG_LINEAR) {
		tl_ins(p, VGP_MAD, VGP_TMP(8), VGP_MW, r8, VGP_SWZ(VGP_C(TL_C_FOG), VGP_YYYY), VGP_SWZ(VGP_C(TL_C_FOG), VGP_XXXX));
		tl_ins(p, VGP_MAX, VGP_TMP(8), VGP_MW, r8, k_zero, 0);
		tl_ins(p, VGP_MIN, VGP_OD1, VGP_MW, r8, k_one, 0);
	} else if (fmode == BE_TL_FOG_EXP) {
		tl_ins(p, VGP_MUL, VGP_TMP(8), VGP_MW, r8, VGP_NEG(VGP_SWZ(VGP_C(TL_C_FOG), VGP_ZZZZ)), 0);
		tl_ins(p, VGP_EXP, VGP_TMP(8), VGP_MW, r8, 0, 0);
		tl_ins(p, VGP_MIN, VGP_OD1, VGP_MW, r8, k_one, 0);
	} else {
		tl_ins(p, VGP_MUL, VGP_TMP(8), VGP_MW, r8, VGP_SWZ(VGP_C(TL_C_FOG), VGP_WWWW), 0);
		tl_ins(p, VGP_MUL, VGP_TMP(8), VGP_MW, r8, VGP_NEG(r8), 0);
		tl_ins(p, VGP_EXP, VGP_TMP(8), VGP_MW, r8, 0, 0);
		tl_ins(p, VGP_MIN, VGP_OD1, VGP_MW, r8, k_one, 0);
	}
}

/*
 * The program: clip-space position and the distances to the near and far
 * planes (the hardware clips; x and y it clips to the target itself),
 * texture coordinates, and either the colour as it comes or the lit colour:
 * base + sum over the directional lights of max(N.L, 0) * diffuse
 * [+ (N.H)^shininess * specular]. Temporaries start at zero for every vertex;
 * an instruction can read one constant register only.
 */
static __attribute__((noinline)) void tl_build(struct tl_prog *p, const struct be_tl *tl, int tex_plain, int tex1_plain)
{
	const vgp_src pos = VGP_V(0), nrm = VGP_V(1), col = VGP_V(2), tc = VGP_V(3), tc1 = VGP_V(4);
	const vgp_src n = VGP_R(1), acc = VGP_R(2), t5 = VGP_R(5), t6 = VGP_R(6), t7 = VGP_R(7);
	const vgp_src k_zero = VGP_SWZ(VGP_C(TL_C_K), VGP_XXXX), k_adj = VGP_SWZ(VGP_C(TL_C_K), VGP_YYYY);
	int lit = (tl->flags & BE_TL_LIT) != 0, cm = (tl->flags & BE_TL_COLOR_MATERIAL) != 0;
	int spec = (tl->flags & BE_TL_SPECULAR) != 0, i;

	p->n = p->page = p->err = 0;
	/*
	 * Order: an instruction that reads what the previous one wrote stalls the
	 * pipeline (24 to 46 ns); independent ones cost next to nothing, so normals
	 * go first and position dot products sit between them and their users.
	 */
	if (lit)	/* four components: (normal, 1) with the bias of normalised shorts in the fourth column */
		for (i = 0; i < 3; i++)
			tl_ins(p, VGP_DP4, VGP_TMP(1), 1 << i, nrm, VGP_C(TL_C_NMAT + i), 0);
	for (i = 0; i < 4; i++)
		tl_ins(p, VGP_DP4, VGP_OPOS, 1 << i, pos, VGP_C(TL_C_MVP + i), 0);
	tl_ins(p, VGP_DP4, VGP_OCLIP, VGP_MX, pos, VGP_C(TL_C_NEAR), 0);
	tl_ins(p, VGP_DP4, VGP_OCLIP, VGP_MY, pos, VGP_C(TL_C_FAR), 0);
	if (tl->flags & BE_TL_CLIP0)
		tl_ins(p, VGP_DP4, VGP_OCLIP, VGP_MZ, pos, VGP_C(TL_C_CLIP0), 0);
	if (tl->flags & BE_TL_TEX) {
		if (tex_plain) {
			tl_ins(p, VGP_MOV, VGP_OT0, VGP_MALL, tc, 0, 0);
		} else {
			tl_ins(p, VGP_DP4, VGP_OT0, VGP_MX, tc, VGP_C(TL_C_TEX), 0);
			tl_ins(p, VGP_DP4, VGP_OT0, VGP_MY, tc, VGP_C(TL_C_TEX + 1), 0);
		}
	}
	if (tl->flags & BE_TL_TEX1) {
		if (tex1_plain) {
			tl_ins(p, VGP_MOV, VGP_OT1, VGP_MALL, tc1, 0, 0);
		} else {
			tl_ins(p, VGP_DP4, VGP_OT1, VGP_MX, tc1, VGP_C(TL_C_TEX1), 0);
			tl_ins(p, VGP_DP4, VGP_OT1, VGP_MY, tc1, VGP_C(TL_C_TEX1 + 1), 0);
		}
	}
	if (!lit) {
		if (tl->col.ptr)
			tl_ins(p, VGP_MUL, VGP_OD0, VGP_MALL, VGP_SWZ(col, VGP_ZYXW), k_adj, 0);
		else
			tl_ins(p, VGP_MOV, VGP_OD0, VGP_MALL, VGP_C(TL_C_COLOR), 0, 0);
		tl_emit_fog(p, tl);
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
	tl_emit_fog(p, tl);
}

/* Constant registers first .. first + n - 1, sent only if the vertex processor does not hold them already. */
static void tl_consts(struct mbx_backend *m, int first, const float *v, int n)
{
	int i;
	uint32_t *dst, *cache;
	const tl_u32 *src;

	for (i = 0; i < n; i++) {
		const tl_u32 *have = (const tl_u32 *)m->tl_const[first + i], *want = (const tl_u32 *)(v + 4 * i);

		if (!m->tl_const_ok[first + i] || have[0] != want[0] || have[1] != want[1] ||
		    have[2] != want[2] || have[3] != want[3])
			break;
	}
	if (i == n)
		return;
	put(m, VGP_CONST_WORD(first, first + n - 1));
	dst = &m->words[m->nwords];
	cache = (uint32_t *)m->tl_const[first];
	src = (const tl_u32 *)v;
	for (i = 0; i < n; i++) {
		uint32_t w0 = src[0], w1 = src[1], w2 = src[2], w3 = src[3];

		dst[0] = w0; dst[1] = w1; dst[2] = w2; dst[3] = w3;
		cache[0] = w0; cache[1] = w1; cache[2] = w2; cache[3] = w3;
		dst += 4; cache += 4; src += 4;
		m->tl_const_ok[first + i] = 1;
	}
	m->nwords += (uint32_t)n * 4;
}

/* MVP + near/far clip rows (TL_C_MVP..TL_C_FAR): compare raw column-major MVP and transpose directly into the stream. */
static void tl_send_mvp(struct mbx_backend *m, const float *mm)
{
	const tl_u32 *raw = (const tl_u32 *)mm;
	uint32_t *w;
	int i;

	if (m->tl_const_ok[TL_C_MVP]) {
		for (i = 0; i < 16; i++)
			if (m->tl_mvp_raw[i] != raw[i])
				break;
		if (i == 16)
			return;
	}
	w = &m->words[m->nwords];
	w[0] = VGP_CONST_WORD(TL_C_MVP, TL_C_MVP + 5);
	/* row 0..3 (transpose of column-major mm) */
	w[1]  = raw[0];  w[2]  = raw[4];  w[3]  = raw[8];  w[4]  = raw[12];
	w[5]  = raw[1];  w[6]  = raw[5];  w[7]  = raw[9];  w[8]  = raw[13];
	w[9]  = raw[2];  w[10] = raw[6];  w[11] = raw[10]; w[12] = raw[14];
	w[13] = raw[3];  w[14] = raw[7];  w[15] = raw[11]; w[16] = raw[15];
	/* near (row 3 + row 2) and far (row 3 - row 2) */
	w[17] = fbits(mm[3]  + mm[2]);  w[18] = fbits(mm[7]  + mm[6]);
	w[19] = fbits(mm[11] + mm[10]); w[20] = fbits(mm[15] + mm[14]);
	w[21] = fbits(mm[3]  - mm[2]);  w[22] = fbits(mm[7]  - mm[6]);
	w[23] = fbits(mm[11] - mm[10]); w[24] = fbits(mm[15] - mm[14]);
	m->nwords += 25;
	for (i = 0; i < 16; i++)
		m->tl_mvp_raw[i] = raw[i];
	m->tl_const_ok[TL_C_MVP] = 1;
}

static void mbx_emit_fog_color(struct mbx_backend *m, uint32_t col)
{
	struct be_target *t = m->b.target;
	float w = (float)(t && t->width ? t->width : 320);
	int h = (int)(t && t->height ? t->height : 480), y, first = 1;
	uint32_t nstrips = (uint32_t)(h + 15) / 16u;

	if (nstrips < 1)
		nstrips = 1;
	mbx_end_block(m);
	if (mbx_reserve(m, 8u + nstrips * 21u))
		return;
	put(m, 0x10000063u);
	put(m, 0x14202e80u);
	put(m, TSP_PLAIN);
	put(m, FMT_XYZC);
	put(m, 0);
	put(m, HDR_STRIP);
	put(m, VGP_ENABLES);
	for (y = 0; y < h; y += 16) {
		float y0 = (float)y, y1 = (float)(y + 1);

		if (!first)
			put(m, 2);
		first = 0;
		put(m, 0); put(m, fbits(0.f)); put(m, fbits(y0)); put(m, 0); put(m, col);
		put(m, 0); put(m, fbits(w));   put(m, fbits(y0)); put(m, 0); put(m, col);
		put(m, 0); put(m, fbits(0.f)); put(m, fbits(y1)); put(m, 0); put(m, col);
		put(m, 0); put(m, fbits(w));   put(m, fbits(y1)); put(m, 0); put(m, col);
	}
	put(m, 3);
	m->fog_color_sent = 1;
	m->last_fog_color = col;
	m->have_state = 0;
	m->last_ntex = 0;
	m->b.state_epoch++;
}

/* state block with our input format (and the window transform when it changed) */
static void tl_state(struct mbx_backend *m, uint32_t fmt, const float *vp, int fog_on)
{
	int ntex = m->cur_ntex;
	uint32_t isp = m->cur_isp | (fog_on ? 0x01800000u : 0u);
	int send_vp = !m->tl_vp_ok ||
		      fbits(m->tl_vp[0]) != fbits(vp[0]) || fbits(m->tl_vp[1]) != fbits(vp[1]) ||
		      fbits(m->tl_vp[2]) != fbits(vp[2]) || fbits(m->tl_vp[3]) != fbits(vp[3]) ||
		      fbits(m->tl_vp[4]) != fbits(vp[4]) || fbits(m->tl_vp[5]) != fbits(vp[5]);
	int i;

	if (!send_vp && m->have_state && isp == m->last_isp && m->cur_tsp == m->last_tsp && fmt == m->last_fmt &&
	    ntex == m->last_ntex &&
	    (ntex < 1 || (m->cur_tex[0] == m->last_tex[0] && m->cur_tex[1] == m->last_tex[1] && m->cur_tex[2] == m->last_tex[2])) &&
	    (ntex < 2 || (m->cur_tex[3] == m->last_tex[3] && m->cur_tex[4] == m->last_tex[4] && m->cur_tex[5] == m->last_tex[5])))
		return;
	put(m, 0x10000063 | (ntex >= 1 ? 0x4u : 0) | (ntex >= 2 ? 0x8u : 0) | (send_vp ? 0x180u : 0));
	put(m, isp);
	put(m, m->cur_tsp);
	for (i = 0; i < ntex * 3; i++) {
		put(m, m->cur_tex[i]);
		m->last_tex[i] = m->cur_tex[i];
	}
	m->last_ntex = ntex;
	put(m, fmt);
	put(m, 0);
	if (send_vp) {
		for (i = 0; i < 6; i++) {
			put(m, fbits(vp[i]));
			m->tl_vp[i] = vp[i];
		}
		put(m, 0x3727c5ac);	/* 1e-5f epsilon */
		m->tl_vp_ok = 1;
	}
	m->last_isp = isp;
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
		uint32_t b = s->bytes;

		/* ordered by frequency (avoids a jump table that mispredicts when attributes differ) */
		if (b == 4) {
			w[0] = tl_ld32(p);
		} else if (b == 6) {
			w[0] = tl_ld32(p);
			w[1] = tl_ld16(p + 4) | (s->fill & 0xffff0000u);
		} else if (b == 8) {
			w[0] = tl_ld32(p);
			w[1] = tl_ld32(p + 4);
		} else if (b == 12) {
			w[0] = tl_ld32(p);
			w[1] = tl_ld32(p + 4);
			w[2] = tl_ld32(p + 8);
		} else if (b == 16) {
			w[0] = tl_ld32(p);
			w[1] = tl_ld32(p + 4);
			w[2] = tl_ld32(p + 8);
			w[3] = tl_ld32(p + 12);
		} else {
			w[s->words - 1] = s->fill;
			memcpy(w, p, b);
		}
		w += s->words;
		s++;
	} while (--ns);
	return w;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a31(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * s[0].stride);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * s[1].stride);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0];
	return w + 5;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a31_t(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * 12u);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * 4u);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0];
	return w + 5;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a32(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * s[0].stride);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * s[1].stride);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0]; w[5] = b[1];
	return w + 6;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a331(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * s[0].stride);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * s[1].stride);
	const tl_u32 *c = (const tl_u32 *)(s[2].ptr + e * s[2].stride);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0]; w[5] = b[1]; w[6] = b[2];
	w[7] = c[0];
	return w + 8;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a332(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * s[0].stride);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * s[1].stride);
	const tl_u32 *c = (const tl_u32 *)(s[2].ptr + e * s[2].stride);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0]; w[5] = b[1]; w[6] = b[2];
	w[7] = c[0]; w[8] = c[1];
	return w + 9;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_u64(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const uint8_t *a = s[0].ptr + e * s[0].stride;
	const uint8_t *b = s[1].ptr + e * s[1].stride;

	(void)ns;
	w[0] = 0;
	w[1] = tl_ld32(a);
	w[2] = tl_ld16(a + 4) | (s[0].fill & 0xffff0000u);
	w[3] = tl_ld32(b);
	return w + 4;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_u6_8(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const uint8_t *a = s[0].ptr + e * s[0].stride;
	const uint8_t *b = s[1].ptr + e * s[1].stride;

	(void)ns;
	w[0] = 0;
	w[1] = tl_ld32(a);
	w[2] = tl_ld16(a + 4) | (s[0].fill & 0xffff0000u);
	w[3] = tl_ld32(b);
	w[4] = tl_ld32(b + 4);
	return w + 5;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_u664(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const uint8_t *a = s[0].ptr + e * s[0].stride;
	const uint8_t *b = s[1].ptr + e * s[1].stride;
	const uint8_t *c = s[2].ptr + e * s[2].stride;

	(void)ns;
	w[0] = 0;
	w[1] = tl_ld32(a);
	w[2] = tl_ld16(a + 4) | (s[0].fill & 0xffff0000u);
	w[3] = tl_ld32(b);
	w[4] = tl_ld16(b + 4) | (s[1].fill & 0xffff0000u);
	w[5] = tl_ld32(c);
	return w + 6;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_u12_6_4(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const uint8_t *a = s[0].ptr + e * s[0].stride;
	const uint8_t *b = s[1].ptr + e * s[1].stride;
	const uint8_t *c = s[2].ptr + e * s[2].stride;

	(void)ns;
	w[0] = 0;
	w[1] = tl_ld32(a);
	w[2] = tl_ld32(a + 4);
	w[3] = tl_ld32(a + 8);
	w[4] = tl_ld32(b);
	w[5] = tl_ld16(b + 4) | (s[1].fill & 0xffff0000u);
	w[6] = tl_ld32(c);
	return w + 7;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_u12_6_4_t(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const uint8_t *a = s[0].ptr + e * 12u;
	const uint8_t *b = s[1].ptr + e * 6u;
	const uint8_t *c = s[2].ptr + e * 4u;

	(void)ns;
	w[0] = 0;
	w[1] = tl_ld32(a);
	w[2] = tl_ld32(a + 4);
	w[3] = tl_ld32(a + 8);
	w[4] = tl_ld32(b);
	w[5] = tl_ld16(b + 4) | (s[1].fill & 0xffff0000u);
	w[6] = tl_ld32(c);
	return w + 7;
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

/* Emit 4 vertices of a single indexed quad (e0..e3) with branch-free fast paths for common 2-attribute layouts. */
static uint32_t *tl_emit_quad4(uint32_t *w, const struct tl_src *s, int ns, int aligned,
			       uint32_t e0, uint32_t e1, uint32_t e2, uint32_t e3)
{
	uint32_t idx[4] = { e0, e1, e2, e3 };
	int k;

	if (ns == 2) {
		const uint8_t *p0 = s[0].ptr, *p1 = s[1].ptr;
		uint32_t st0 = s[0].stride, st1 = s[1].stride;

		if (s[0].bytes == 6 && s[1].bytes == 4) {
			uint32_t fill0 = s[0].fill & 0xffff0000u;

			for (k = 0; k < 4; k++) {
				const uint8_t *a = p0 + idx[k] * st0, *b = p1 + idx[k] * st1;

				w[0] = 0;
				w[1] = tl_ld32(a);
				w[2] = tl_ld16(a + 4) | fill0;
				w[3] = tl_ld32(b);
				w += 4;
			}
			return w;
		}
		if (aligned && s[0].words == 3 && s[1].words == 2) {
			for (k = 0; k < 4; k++) {
				const tl_u32 *a = (const tl_u32 *)(p0 + idx[k] * st0);
				const tl_u32 *b = (const tl_u32 *)(p1 + idx[k] * st1);

				w[0] = 0;
				w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
				w[4] = b[0]; w[5] = b[1];
				w += 6;
			}
			return w;
		}
		if (aligned && s[0].words == 2 && s[1].words == 2) {
			for (k = 0; k < 4; k++) {
				const tl_u32 *a = (const tl_u32 *)(p0 + idx[k] * st0);
				const tl_u32 *b = (const tl_u32 *)(p1 + idx[k] * st1);

				w[0] = 0;
				w[1] = a[0]; w[2] = a[1];
				w[3] = b[0]; w[4] = b[1];
				w += 5;
			}
			return w;
		}
	}
	if (aligned) {
		for (k = 0; k < 4; k++)
			w = tl_vertex_a_call(w, s, ns, idx[k]);
		return w;
	}
	for (k = 0; k < 4; k++)
		w = tl_vertex_u_call(w, s, ns, idx[k]);
	return w;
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
	uint32_t p0 = 0, p1 = 0, p2 = 0, sa = 0, sb = 0; \
	int have_pend = 0, open = 0, k = 0, any = 0, i; \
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
			uint32_t a, b, c; \
 \
			if (((t0 == p2 && t1 == p1 && ((n = t2), 1)) || (t1 == p2 && t2 == p1 && ((n = t0), 1)) || \
			     (t2 == p2 && t0 == p1 && ((n = t1), 1))) && ((a = p0), (b = p1), (c = p2), 1)) { \
				open = 1; \
			} else if (((t0 == p0 && t1 == p2 && ((n = t2), 1)) || (t1 == p0 && t2 == p2 && ((n = t0), 1)) || \
				    (t2 == p0 && t0 == p2 && ((n = t1), 1))) && ((a = p1), (b = p2), (c = p0), 1)) { \
				open = 1; \
			} else if (((t0 == p1 && t1 == p0 && ((n = t2), 1)) || (t1 == p1 && t2 == p0 && ((n = t0), 1)) || \
				    (t2 == p1 && t0 == p0 && ((n = t1), 1))) && ((a = p2), (b = p0), (c = p1), 1)) { \
				open = 1; \
			} \
			if (open) { \
				if (any) \
					*w++ = 2; \
				w = VERTEX(w, s, ns, a); \
				w = VERTEX(w, s, ns, b); \
				w = VERTEX(w, s, ns, c); \
				w = VERTEX(w, s, ns, n); \
				sa = c; sb = n; k = 2; \
				any = 1; \
				have_pend = 0; \
				continue; \
			} \
			if (any) \
				*w++ = 2; \
			w = VERTEX(w, s, ns, p0); \
			w = VERTEX(w, s, ns, p1); \
			w = VERTEX(w, s, ns, p2); \
			any = 1; \
		} \
		p0 = t0; p1 = t1; p2 = t2; \
		have_pend = 1; \
	} \
	if (have_pend) { \
		if (any) \
			*w++ = 2; \
		w = VERTEX(w, s, ns, p0); \
		w = VERTEX(w, s, ns, p1); \
		w = VERTEX(w, s, ns, p2); \
	} \
	return w; \
}
TL_STRIPS(tl_strips16_a, uint16_t, tl_vertex_a_call)
TL_STRIPS(tl_strips16_a31, uint16_t, tl_vtx_a31)
TL_STRIPS(tl_strips16_a31_t, uint16_t, tl_vtx_a31_t)
TL_STRIPS(tl_strips16_a32, uint16_t, tl_vtx_a32)
TL_STRIPS(tl_strips16_a331, uint16_t, tl_vtx_a331)
TL_STRIPS(tl_strips16_a332, uint16_t, tl_vtx_a332)
TL_STRIPS(tl_strips8_a, uint8_t, tl_vertex_a_call)
TL_STRIPS(tl_strips16_u, uint16_t, tl_vertex_u_call)
TL_STRIPS(tl_strips16_u64, uint16_t, tl_vtx_u64)
TL_STRIPS(tl_strips16_u6_8, uint16_t, tl_vtx_u6_8)
TL_STRIPS(tl_strips16_u664, uint16_t, tl_vtx_u664)
TL_STRIPS(tl_strips16_u12_6_4, uint16_t, tl_vtx_u12_6_4)
TL_STRIPS(tl_strips16_u12_6_4_t, uint16_t, tl_vtx_u12_6_4_t)
TL_STRIPS(tl_strips8_u, uint8_t, tl_vertex_u_call)

static __attribute__((noinline)) uint32_t *tl_draw_strips16_a(uint32_t *w, const struct tl_src *s, int ns, const uint16_t *idx, int count)
{
	if (ns == 2 && s[0].words == 3) {
		if (s[1].words == 1)
			return (s[0].stride == 12 && s[1].stride == 4)
			       ? tl_strips16_a31_t(w, s, ns, idx, count)
			       : tl_strips16_a31(w, s, ns, idx, count);
		if (s[1].words == 2)
			return tl_strips16_a32(w, s, ns, idx, count);
	}
	if (ns == 3 && s[0].words == 3 && s[1].words == 3) {
		if (s[2].words == 1)
			return tl_strips16_a331(w, s, ns, idx, count);
		if (s[2].words == 2)
			return tl_strips16_a332(w, s, ns, idx, count);
	}
	return tl_strips16_a(w, s, ns, idx, count);
}

static __attribute__((noinline)) uint32_t *tl_draw_strips16_u(uint32_t *w, const struct tl_src *s, int ns, const uint16_t *idx, int count)
{
	if (ns == 2 && s[0].bytes == 6 && s[0].words == 2) {
		if (s[1].bytes == 4 && s[1].words == 1)
			return tl_strips16_u64(w, s, ns, idx, count);
		if (s[1].bytes == 8 && s[1].words == 2)
			return tl_strips16_u6_8(w, s, ns, idx, count);
	}
	if (ns == 3 && s[1].bytes == 6 && s[1].words == 2 && s[2].bytes == 4 && s[2].words == 1) {
		if (s[0].bytes == 6 && s[0].words == 2)
			return tl_strips16_u664(w, s, ns, idx, count);
		if (s[0].bytes == 12 && s[0].words == 3)
			return (s[0].stride == 12 && s[1].stride == 6 && s[2].stride == 4)
			       ? tl_strips16_u12_6_4_t(w, s, ns, idx, count)
			       : tl_strips16_u12_6_4(w, s, ns, idx, count);
	}
	return tl_strips16_u(w, s, ns, idx, count);
}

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
/* TL_WIN is defined in be_mbx_priv.h */

#define TL_PLD_AHEAD	18	/* vertices (three pairs) */

struct tl_quads {
	int pat[3];		/* the last pair: second triangle's vertex k = first's pat[k], -2 = a new one */
	int learned;
	int shared, dropped;
};

static __attribute__((noinline)) int tl_window_indices(uint16_t *idx, const struct tl_src *s, int ns, int words_ok,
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
static __attribute__((noinline)) int tl_list_as_strips(const struct tl_src *s, int ns, int words_ok, int first, int count)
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

static __attribute__((noinline)) int tl_load_prog(struct mbx_backend *m, const struct be_tl *tl, uint32_t key,
						    int tex_plain, int tex1_plain)
{
	const struct tl_prog *p = NULL;
	int i, k, start;

	for (k = 0; k < TL_NBUILT; k++)
		if (m->tl_built[k].key == key)
			p = &m->tl_built[k].p;
	if (!p) {
		k = m->tl_built_next;
		m->tl_built[k].key = 0;
		tl_build(&m->tl_built[k].p, tl, tex_plain, tex1_plain);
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
	return i;
}

static __attribute__((noinline)) void tl_setup_lit_consts(struct mbx_backend *m, const struct be_tl *tl)
{
	int i;

	tl_consts(m, TL_C_NMAT, tl->nmat, 3);
	tl_consts(m, TL_C_BASE, tl->base, 1);
	if (tl->flags & BE_TL_COLOR_MATERIAL)
		tl_consts(m, TL_C_EMIS, tl->emission, 1);
	if (tl->flags & BE_TL_SPECULAR) {
		float c[4] = { tl->shininess, 0.f, 0.f, 0.f };

		tl_consts(m, TL_C_SHIN, c, 1);
	}
	for (i = 0; i < tl->nlights; i++)
		tl_consts(m, TL_C_LIGHT + 4 * i, tl->light[i].dir, 4);
}

static int tl_setup(struct mbx_backend *m, const struct be_tl *tl, uint32_t key,
		    int tex_plain, int tex1_plain, uint32_t fmt)
{
	int i, fog_on = (tl->flags & BE_TL_FOG_MASK) != 0;

	for (i = 0; i < m->tl_slots_used; i++)
		if (m->tl_slot[i].key == key)
			break;
	if (i == m->tl_slots_used) {
		i = tl_load_prog(m, tl, key, tex_plain, tex1_plain);
		if (i < 0)
			return -1;
	}
	if (fog_on && (!m->fog_color_sent || m->last_fog_color != tl->fog_color))
		mbx_emit_fog_color(m, tl->fog_color);
	m->tl_cur_slot = TL_SLOT + i;
	tl_state(m, fmt, tl->vp, fog_on);

	tl_send_mvp(m, tl->mvp);
	if ((tl->flags & BE_TL_TEX) && !tex_plain)
		tl_consts(m, TL_C_TEX, tl->tex_rows, 2);
	if ((tl->flags & BE_TL_TEX1) && !tex1_plain)
		tl_consts(m, TL_C_TEX1, tl->tex1_rows, 2);
	if (tl->flags & BE_TL_CLIP0)
		tl_consts(m, TL_C_CLIP0, tl->clip_plane0, 1);
	if (fog_on) {
		tl_consts(m, TL_C_MV_Z, tl->mv_z, 1);
		tl_consts(m, TL_C_FOG, tl->fog_params, 1);
	}
	if (!m->tl_const_ok[TL_C_K]) {
		uint32_t *w = &m->words[m->nwords];

		w[0] = VGP_CONST_WORD(TL_C_K, TL_C_K);
		w[1] = 0;
		w[2] = fbits(256.f / 255.f);
		w[3] = 0;
		w[4] = 0x3f800000u;	/* 1.f */
		m->nwords += 5;
		m->tl_const_ok[TL_C_K] = 1;
	}
	if (!(tl->flags & BE_TL_LIT)) {
		if (!tl->col.ptr) {
			const tl_u32 *cr = (const tl_u32 *)tl->color;

			if (!m->tl_const_ok[TL_C_COLOR] ||
			    m->tl_color_raw[0] != cr[0] || m->tl_color_raw[1] != cr[1] ||
			    m->tl_color_raw[2] != cr[2] || m->tl_color_raw[3] != cr[3]) {
				uint32_t *w = &m->words[m->nwords];

				w[0] = VGP_CONST_WORD(TL_C_COLOR, TL_C_COLOR);
				w[1] = fbits(tl->color[2] * (256.f / 255.f));
				w[2] = fbits(tl->color[1] * (256.f / 255.f));
				w[3] = fbits(tl->color[0] * (256.f / 255.f));
				w[4] = fbits(tl->color[3] * (256.f / 255.f));
				m->nwords += 5;
				m->tl_color_raw[0] = cr[0]; m->tl_color_raw[1] = cr[1];
				m->tl_color_raw[2] = cr[2]; m->tl_color_raw[3] = cr[3];
				m->tl_const_ok[TL_C_COLOR] = 1;
			}
		}
	} else {
		tl_setup_lit_consts(m, tl);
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
void mbx_tl_meshes_free(struct mbx_backend *m)
{
	int i;

	for (i = 0; i < TL_MESH_SLOTS; i++) {
		free(m->tl_meshes[i].rep);
		free(m->tl_meshes[i].idx);
	}
	memset(m->tl_meshes, 0, sizeof(m->tl_meshes));
	m->tl_mesh_clock = m->tl_mesh_draws = m->tl_mesh_builds = m->tl_mesh_off = 0;
}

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
	for (i = 0; i < 5; i++) {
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
#define TL_MESH_MIN	600		/* vertices; shorter lists: the windows */
#define TL_MESH_MAX	16384

static __attribute__((noinline)) const struct tl_mesh *tl_mesh_get(struct mbx_backend *m, const struct tl_src *s,
								    int ns, int words_ok, int first, int count)
{
	struct tl_mesh *me, *victim = &m->tl_meshes[0];
	int i, k;

	if (m->tl_mesh_off) {
		m->tl_mesh_off--;
		return NULL;
	}
	if (++m->tl_mesh_draws >= 64) {
		/* laid out anew again and again: these arrays do not keep a mesh */
		if (m->tl_mesh_builds > 8)
			m->tl_mesh_off = 2048;
		m->tl_mesh_draws = m->tl_mesh_builds = 0;
	}
	m->tl_mesh_clock++;
	for (i = 0; i < TL_MESH_SLOTS; i++) {
		me = &m->tl_meshes[i];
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
				me->used = m->tl_mesh_clock;
				return NULL;
			}
			victim = me;
			break;
		}
		if (tl_mesh_valid(me, s, ns, words_ok)) {
			me->used = m->tl_mesh_clock;
			return me;
		}
	}
	m->tl_mesh_builds++;
	tl_mesh_build(victim, s, ns, words_ok, first, count);
	victim->used = m->tl_mesh_clock;
	return victim->nidx ? victim : NULL;
}

static __attribute__((noinline)) uint32_t *tl_emit_quads_win(uint32_t *w, const struct tl_src *src, int nattr,
							     int aligned, int first, int n,
							     const uint16_t *win0, int win0_n, int full)
{
	uint16_t win[TL_WIN];
	struct tl_quads q = { { -2, -2, -2 }, 0, 0, 0 };
	uint32_t *w0 = w;
	int pos;

	if (win0_n >= 0 && full) {
		if (win0_n >= 3)
			w = aligned ? tl_strips16_a(w, src, nattr, win0, win0_n)
				    : tl_strips16_u(w, src, nattr, win0, win0_n);
		return w;
	}
	for (pos = 0; pos < n; pos += TL_WIN) {
		int wn = n - pos < TL_WIN ? n - pos : TL_WIN;
		int ni = tl_window_indices(win, src, nattr, aligned, first + pos, wn, &q);

		if (ni < 3)
			continue;
		if (w != w0)
			*w++ = 2;	/* a new strip */
		w = aligned ? tl_strips16_a(w, src, nattr, win, ni) : tl_strips16_u(w, src, nattr, win, ni);
	}
	return w;
}

/* Fast vertex emitters for aligned indexed/sequential draws & stitched GL_TRIANGLE_STRIPs. */
struct tl_interleave {
	const uint8_t *base;
	uint32_t stride;
	ptrdiff_t d1, d2, d3;
};

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig3(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2];
	return w + 4;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig4(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2]; w[4] = p[3];
	return w + 5;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig5(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2]; w[4] = p[3]; w[5] = p[4];
	return w + 6;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig6(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2]; w[4] = p[3]; w[5] = p[4]; w[6] = p[5];
	return w + 7;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig7(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2]; w[4] = p[3]; w[5] = p[4]; w[6] = p[5]; w[7] = p[6];
	return w + 8;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig8(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2]; w[4] = p[3];
	w[5] = p[4]; w[6] = p[5]; w[7] = p[6]; w[8] = p[7];
	return w + 9;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig9(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2]; w[4] = p[3];
	w[5] = p[4]; w[6] = p[5]; w[7] = p[6]; w[8] = p[7]; w[9] = p[8];
	return w + 10;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_contig10(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const tl_u32 *p = (const tl_u32 *)(iv->base + e * iv->stride);
	w[0] = 0; w[1] = p[0]; w[2] = p[1]; w[3] = p[2]; w[4] = p[3];
	w[5] = p[4]; w[6] = p[5]; w[7] = p[6]; w[8] = p[7]; w[9] = p[8]; w[10] = p[9];
	return w + 11;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_iv3312(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const uint8_t *v = iv->base + e * iv->stride;
	const tl_u32 *a = (const tl_u32 *)v;
	const tl_u32 *b = (const tl_u32 *)(v + iv->d1);
	const tl_u32 *c = (const tl_u32 *)(v + iv->d2);
	const tl_u32 *d = (const tl_u32 *)(v + iv->d3);
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0]; w[5] = b[1]; w[6] = b[2];
	w[7] = c[0];
	w[8] = d[0]; w[9] = d[1];
	return w + 10;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_iv312(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const uint8_t *v = iv->base + e * iv->stride;
	const tl_u32 *a = (const tl_u32 *)v;
	const tl_u32 *b = (const tl_u32 *)(v + iv->d1);
	const tl_u32 *c = (const tl_u32 *)(v + iv->d2);
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0];
	w[5] = c[0]; w[6] = c[1];
	return w + 7;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_iv332(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const uint8_t *v = iv->base + e * iv->stride;
	const tl_u32 *a = (const tl_u32 *)v;
	const tl_u32 *b = (const tl_u32 *)(v + iv->d1);
	const tl_u32 *c = (const tl_u32 *)(v + iv->d2);
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0]; w[5] = b[1]; w[6] = b[2];
	w[7] = c[0]; w[8] = c[1];
	return w + 9;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_iv32(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const uint8_t *v = iv->base + e * iv->stride;
	const tl_u32 *a = (const tl_u32 *)v;
	const tl_u32 *b = (const tl_u32 *)(v + iv->d1);
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0]; w[5] = b[1];
	return w + 6;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_iv31(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const uint8_t *v = iv->base + e * iv->stride;
	const tl_u32 *a = (const tl_u32 *)v;
	const tl_u32 *b = (const tl_u32 *)(v + iv->d1);
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0];
	return w + 5;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_iv22(uint32_t *w, const struct tl_interleave *iv, uint32_t e)
{
	const uint8_t *v = iv->base + e * iv->stride;
	const tl_u32 *a = (const tl_u32 *)v;
	const tl_u32 *b = (const tl_u32 *)(v + iv->d1);
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1];
	w[3] = b[0]; w[4] = b[1];
	return w + 5;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a3312(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * s[0].stride);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * s[1].stride);
	const tl_u32 *c = (const tl_u32 *)(s[2].ptr + e * s[2].stride);
	const tl_u32 *d = (const tl_u32 *)(s[3].ptr + e * s[3].stride);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0]; w[5] = b[1]; w[6] = b[2];
	w[7] = c[0];
	w[8] = d[0]; w[9] = d[1];
	return w + 10;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a312(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * s[0].stride);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * s[1].stride);
	const tl_u32 *c = (const tl_u32 *)(s[2].ptr + e * s[2].stride);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1]; w[3] = a[2];
	w[4] = b[0];
	w[5] = c[0]; w[6] = c[1];
	return w + 7;
}

static inline __attribute__((always_inline)) uint32_t *tl_vtx_a22(uint32_t *w, const struct tl_src *s, int ns, uint32_t e)
{
	const tl_u32 *a = (const tl_u32 *)(s[0].ptr + e * s[0].stride);
	const tl_u32 *b = (const tl_u32 *)(s[1].ptr + e * s[1].stride);

	(void)ns;
	w[0] = 0;
	w[1] = a[0]; w[2] = a[1];
	w[3] = b[0]; w[4] = b[1];
	return w + 5;
}

static inline int tl_strip_degen(const uint16_t *idx, int k)
{
	uint32_t a = idx[k], b = idx[k + 1], c = idx[k + 2];

	return a == b || b == c || a == c;
}

#define TL_EMIT_IDX16_FN(NAME, CTX_TYPE, EMIT_VTX) \
static __attribute__((noinline)) uint32_t *NAME(uint32_t *w, const CTX_TYPE *ctx, int ns, \
						const uint16_t *idx, int n, int strip_split) \
{ \
	int i, k, end_v; \
	(void)ns; \
	if (!strip_split || n < 6) { \
		for (i = 0; i < n; i++) \
			w = EMIT_VTX(w, ctx, ns, idx[i]); \
		return w; \
	} \
	k = 0; \
	while (k + 2 < n && tl_strip_degen(idx, k)) \
		k++; \
	if (k + 2 >= n) \
		return w; \
	if (k & 1) \
		w = EMIT_VTX(w, ctx, ns, idx[k]); \
	w = EMIT_VTX(w, ctx, ns, idx[k]); \
	w = EMIT_VTX(w, ctx, ns, idx[k + 1]); \
	w = EMIT_VTX(w, ctx, ns, idx[k + 2]); \
	end_v = k + 2; \
	k++; \
	while (k + 2 < n) { \
		if (tl_strip_degen(idx, k)) { \
			k++; \
			continue; \
		} \
		if (end_v == k + 1) { \
			w = EMIT_VTX(w, ctx, ns, idx[k + 2]); \
			end_v = k + 2; \
		} else if (k - end_v >= 2 + (k & 1)) { \
			*w++ = 2; \
			if (k & 1) \
				w = EMIT_VTX(w, ctx, ns, idx[k]); \
			w = EMIT_VTX(w, ctx, ns, idx[k]); \
			w = EMIT_VTX(w, ctx, ns, idx[k + 1]); \
			w = EMIT_VTX(w, ctx, ns, idx[k + 2]); \
			end_v = k + 2; \
		} else { \
			int j; \
			for (j = end_v + 1; j <= k + 2; j++) \
				w = EMIT_VTX(w, ctx, ns, idx[j]); \
			end_v = k + 2; \
		} \
		k++; \
	} \
	return w; \
}

#define TL_IV_WRAP(NAME, FN) \
static inline __attribute__((always_inline)) uint32_t *NAME(uint32_t *w, const struct tl_interleave *iv, int ns, uint32_t e) \
{ (void)ns; return FN(w, iv, e); }

TL_IV_WRAP(tl_w_c3, tl_vtx_contig3)
TL_IV_WRAP(tl_w_c4, tl_vtx_contig4)
TL_IV_WRAP(tl_w_c5, tl_vtx_contig5)
TL_IV_WRAP(tl_w_c6, tl_vtx_contig6)
TL_IV_WRAP(tl_w_c7, tl_vtx_contig7)
TL_IV_WRAP(tl_w_c8, tl_vtx_contig8)
TL_IV_WRAP(tl_w_c9, tl_vtx_contig9)
TL_IV_WRAP(tl_w_c10, tl_vtx_contig10)
TL_IV_WRAP(tl_w_iv3312, tl_vtx_iv3312)
TL_IV_WRAP(tl_w_iv312, tl_vtx_iv312)
TL_IV_WRAP(tl_w_iv332, tl_vtx_iv332)
TL_IV_WRAP(tl_w_iv32, tl_vtx_iv32)
TL_IV_WRAP(tl_w_iv31, tl_vtx_iv31)
TL_IV_WRAP(tl_w_iv22, tl_vtx_iv22)

TL_EMIT_IDX16_FN(tl_idx16_c3, struct tl_interleave, tl_w_c3)
TL_EMIT_IDX16_FN(tl_idx16_c4, struct tl_interleave, tl_w_c4)
TL_EMIT_IDX16_FN(tl_idx16_c5, struct tl_interleave, tl_w_c5)
TL_EMIT_IDX16_FN(tl_idx16_c6, struct tl_interleave, tl_w_c6)
TL_EMIT_IDX16_FN(tl_idx16_c7, struct tl_interleave, tl_w_c7)
TL_EMIT_IDX16_FN(tl_idx16_c8, struct tl_interleave, tl_w_c8)
TL_EMIT_IDX16_FN(tl_idx16_c9, struct tl_interleave, tl_w_c9)
TL_EMIT_IDX16_FN(tl_idx16_c10, struct tl_interleave, tl_w_c10)
TL_EMIT_IDX16_FN(tl_idx16_iv3312, struct tl_interleave, tl_w_iv3312)
TL_EMIT_IDX16_FN(tl_idx16_iv312, struct tl_interleave, tl_w_iv312)
TL_EMIT_IDX16_FN(tl_idx16_iv332, struct tl_interleave, tl_w_iv332)
TL_EMIT_IDX16_FN(tl_idx16_iv32, struct tl_interleave, tl_w_iv32)
TL_EMIT_IDX16_FN(tl_idx16_iv31, struct tl_interleave, tl_w_iv31)
TL_EMIT_IDX16_FN(tl_idx16_iv22, struct tl_interleave, tl_w_iv22)

TL_EMIT_IDX16_FN(tl_idx16_a3312, struct tl_src, tl_vtx_a3312)
TL_EMIT_IDX16_FN(tl_idx16_a312, struct tl_src, tl_vtx_a312)
TL_EMIT_IDX16_FN(tl_idx16_a332, struct tl_src, tl_vtx_a332)
TL_EMIT_IDX16_FN(tl_idx16_a32, struct tl_src, tl_vtx_a32)
TL_EMIT_IDX16_FN(tl_idx16_a31, struct tl_src, tl_vtx_a31)
TL_EMIT_IDX16_FN(tl_idx16_a22, struct tl_src, tl_vtx_a22)
TL_EMIT_IDX16_FN(tl_idx16_agen, struct tl_src, tl_vertex_a_call)

static uint32_t *tl_emit_idx16_a(uint32_t *w, const struct tl_src *s, int ns, int vwords,
				 const uint16_t *idx, int n, int strip_split)
{
	int j, same_stride = ns >= 2, contig;

	for (j = 1; j < ns; j++) {
		if (s[j].stride != s[0].stride) {
			same_stride = 0;
			break;
		}
	}
	contig = same_stride;
	for (j = 1; j < ns && contig; j++) {
		if (s[j].ptr != s[j - 1].ptr + s[j - 1].words * 4u)
			contig = 0;
	}
	if (contig && vwords >= 3 && vwords <= 10) {
		struct tl_interleave iv = { s[0].ptr, s[0].stride, 0, 0, 0 };

		switch (vwords) {
		case 3: return tl_idx16_c3(w, &iv, ns, idx, n, strip_split);
		case 4: return tl_idx16_c4(w, &iv, ns, idx, n, strip_split);
		case 5: return tl_idx16_c5(w, &iv, ns, idx, n, strip_split);
		case 6: return tl_idx16_c6(w, &iv, ns, idx, n, strip_split);
		case 7: return tl_idx16_c7(w, &iv, ns, idx, n, strip_split);
		case 8: return tl_idx16_c8(w, &iv, ns, idx, n, strip_split);
		case 9: return tl_idx16_c9(w, &iv, ns, idx, n, strip_split);
		case 10: return tl_idx16_c10(w, &iv, ns, idx, n, strip_split);
		}
	}
	if (same_stride) {
		struct tl_interleave iv = {
			s[0].ptr, s[0].stride,
			ns > 1 ? (ptrdiff_t)((uintptr_t)s[1].ptr - (uintptr_t)s[0].ptr) : 0,
			ns > 2 ? (ptrdiff_t)((uintptr_t)s[2].ptr - (uintptr_t)s[0].ptr) : 0,
			ns > 3 ? (ptrdiff_t)((uintptr_t)s[3].ptr - (uintptr_t)s[0].ptr) : 0,
		};

		if (ns == 4 && s[0].words == 3 && s[1].words == 3 && s[2].words == 1 && s[3].words == 2)
			return tl_idx16_iv3312(w, &iv, ns, idx, n, strip_split);
		if (ns == 3 && s[0].words == 3 && s[1].words == 1 && s[2].words == 2)
			return tl_idx16_iv312(w, &iv, ns, idx, n, strip_split);
		if (ns == 3 && s[0].words == 3 && s[1].words == 3 && s[2].words == 2)
			return tl_idx16_iv332(w, &iv, ns, idx, n, strip_split);
		if (ns == 2 && s[0].words == 3) {
			if (s[1].words == 2) return tl_idx16_iv32(w, &iv, ns, idx, n, strip_split);
			if (s[1].words == 1) return tl_idx16_iv31(w, &iv, ns, idx, n, strip_split);
		}
		if (ns == 2 && s[0].words == 2 && s[1].words == 2)
			return tl_idx16_iv22(w, &iv, ns, idx, n, strip_split);
	}
	if (ns == 4 && s[0].words == 3 && s[1].words == 3 && s[2].words == 1 && s[3].words == 2)
		return tl_idx16_a3312(w, s, ns, idx, n, strip_split);
	if (ns == 3 && s[0].words == 3 && s[1].words == 1 && s[2].words == 2)
		return tl_idx16_a312(w, s, ns, idx, n, strip_split);
	if (ns == 3 && s[0].words == 3 && s[1].words == 3 && s[2].words == 2)
		return tl_idx16_a332(w, s, ns, idx, n, strip_split);
	if (ns == 2 && s[0].words == 3) {
		if (s[1].words == 2) return tl_idx16_a32(w, s, ns, idx, n, strip_split);
		if (s[1].words == 1) return tl_idx16_a31(w, s, ns, idx, n, strip_split);
	}
	if (ns == 2 && s[0].words == 2 && s[1].words == 2)
		return tl_idx16_a22(w, s, ns, idx, n, strip_split);
	return tl_idx16_agen(w, s, ns, idx, n, strip_split);
}

static uint32_t *tl_emit_seq_a(uint32_t *w, const struct tl_src *s, int ns, int vwords, int first, int n)
{
	int i, j, contig = ns >= 2;

	for (j = 1; j < ns && contig; j++) {
		if (s[j].stride != s[0].stride || s[j].ptr != s[j - 1].ptr + s[j - 1].words * 4u)
			contig = 0;
	}
	if (contig && vwords >= 3 && vwords <= 10) {
		const uint8_t *p = s[0].ptr + (size_t)first * s[0].stride;
		uint32_t st = s[0].stride;

		for (i = 0; i < n; i++, p += st) {
			const tl_u32 *q = (const tl_u32 *)p;

			w[0] = 0;
			for (j = 0; j < vwords; j++)
				w[1 + j] = q[j];
			w += 1 + vwords;
		}
		return w;
	}
	for (i = 0; i < n; i++)
		w = tl_vertex_a(w, s, ns, (uint32_t)(first + i));
	return w;
}

/* Single indexed 6-index quad (2 triangles): fast path for 2D sprite draws, matching TL_STRIPS bit-for-bit. */
static uint32_t *tl_strip_quad16(uint32_t *w, const struct tl_src *src, int nattr, int aligned, const uint16_t *idx)
{
	uint32_t p0 = idx[0], p1 = idx[1], p2 = idx[2];
	uint32_t t0 = idx[3], t1 = idx[4], t2 = idx[5], e0, e1, e2, e3;

	if ((t0 == p2 && t1 == p1 && ((e3 = t2), 1)) || (t1 == p2 && t2 == p1 && ((e3 = t0), 1)) ||
	    (t2 == p2 && t0 == p1 && ((e3 = t1), 1))) {
		e0 = p0; e1 = p1; e2 = p2;
	} else if ((t0 == p0 && t1 == p2 && ((e3 = t2), 1)) || (t1 == p0 && t2 == p2 && ((e3 = t0), 1)) ||
		   (t2 == p0 && t0 == p2 && ((e3 = t1), 1))) {
		e0 = p1; e1 = p2; e2 = p0;
	} else if ((t0 == p1 && t1 == p0 && ((e3 = t2), 1)) || (t1 == p1 && t2 == p0 && ((e3 = t0), 1)) ||
		   (t2 == p1 && t0 == p0 && ((e3 = t1), 1))) {
		e0 = p2; e1 = p0; e2 = p1;
	} else {
		return aligned ? tl_strips16_a(w, src, nattr, idx, 6) : tl_strips16_u(w, src, nattr, idx, 6);
	}
	return tl_emit_quad4(w, src, nattr, aligned, e0, e1, e2, e3);
}

int mbx_draw_tl(struct backend *b, const struct be_tl *tl)
{
	struct mbx_backend *m = (struct mbx_backend *)b;
	struct tl_src src[5];
	int lit = (tl->flags & BE_TL_LIT) != 0, textured = (tl->flags & BE_TL_TEX) != 0;
	int textured1 = (tl->flags & BE_TL_TEX1) != 0;
	int is_tri = tl->mode == GL_TRIANGLES || tl->mode == GL_TRIANGLE_STRIP || tl->mode == GL_TRIANGLE_FAN;
	int min_verts = tl->mode == GL_POINTS ? 1 : is_tri ? 3 : 2;
	int tex_plain, tex1_plain, nattr = 0, vw = 1, i, count = tl->count, strips, quads = 0, aligned = 1, start, step, chunk, drawn = 0;
	uint32_t fmt, key, hdr, room, *w, clip_en = (tl->flags & BE_TL_CLIP0) ? 1u : 0u;
	const uint16_t *idx16 = tl->idx16;
	int win0_n = -1;

	if (!b->frame_open || !tl->pos.ptr)
		return -1;
	if (textured != ((m->cur_state.flags & BE_TEXTURE) != 0) ||
	    (!textured && m->cur_ntex > 0) ||
	    textured1 != ((m->cur_state.flags & BE_TEXTURE1) != 0) ||
	    (lit && !tl->nrm.ptr) || (textured && !tl->tex.ptr) ||
	    (textured1 && (!tl->tex1.ptr || !textured)))
		return -1;
	if (tl->mode == GL_TRIANGLES && count != 6)
		count -= count % 3;
	else if (tl->mode == GL_LINES)
		count &= ~1;
	if (count < min_verts)
		return 0;
	fmt = tl->pos.type;
#define ADD_ATTR(a) do { \
	const struct be_tl_attr *_a = &(a); \
	struct tl_src *_s = &src[nattr++]; \
	_s->ptr = _a->ptr; _s->stride = (uint32_t)_a->stride; \
	_s->words = _a->words; _s->bytes = _a->bytes; _s->fill = _a->fill; \
	if (_a->bytes != _a->words * 4 || (((uintptr_t)_a->ptr | (uintptr_t)_a->stride) & 3)) \
		aligned = 0; \
	vw += _a->words; \
} while (0)
	ADD_ATTR(tl->pos);
	if (lit) {
		fmt |= (uint32_t)tl->nrm.type << 4;
		ADD_ATTR(tl->nrm);
	}
	if (tl->col.ptr) {
		fmt |= (uint32_t)tl->col.type << 8;
		ADD_ATTR(tl->col);
	}
	if (textured) {
		fmt |= (uint32_t)tl->tex.type << 12;
		ADD_ATTR(tl->tex);
	}
	if (textured1) {
		fmt |= (uint32_t)tl->tex1.type << 16;
		ADD_ATTR(tl->tex1);
	}
#undef ADD_ATTR
	tex_plain = textured && ((tl->flags & BE_TL_TEX_PLAIN) ||
		    (tl->tex_rows[0] == 1.f && tl->tex_rows[1] == 0.f && tl->tex_rows[2] == 0.f &&
		     tl->tex_rows[3] == 0.f && tl->tex_rows[4] == 0.f && tl->tex_rows[5] == 1.f &&
		     tl->tex_rows[6] == 0.f && tl->tex_rows[7] == 0.f));
	tex1_plain = textured1 && ((tl->flags & BE_TL_TEX1_PLAIN) ||
		     (tl->tex1_rows[0] == 1.f && tl->tex1_rows[1] == 0.f && tl->tex1_rows[2] == 0.f &&
		      tl->tex1_rows[3] == 0.f && tl->tex1_rows[4] == 0.f && tl->tex1_rows[5] == 1.f &&
		      tl->tex1_rows[6] == 0.f && tl->tex1_rows[7] == 0.f));
	key = tl_prog_key(tl, tex_plain, tex1_plain);
	strips = tl->mode == GL_TRIANGLES && (tl->idx16 || tl->idx8) && m->opt_tl_strips;	/* an indexed list as strips */
	if (tl->mode == GL_TRIANGLES && !tl->idx16 && !tl->idx8 && m->opt_tl_strips && m->opt_tl_quads) {
		const struct tl_mesh *me = NULL;

		if (m->opt_tl_mesh && count >= TL_MESH_MIN && count <= TL_MESH_MAX && tl->first >= 0 &&
		    tl->first + count <= 65535)
			me = tl_mesh_get(m, src, nattr, aligned, tl->first, count);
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

			win0_n = tl_window_indices(m->tl_win0, src, nattr, aligned, tl->first, count, &q);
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
	else if (tl->mode == GL_POINTS)
		chunk = (uint32_t)count * (uint32_t)vw <= room ? count : (int)(room / (uint32_t)vw);
	else if (tl->mode == GL_LINES)
		chunk = (uint32_t)count * (2 * (uint32_t)vw + 1) <= 2 * room ? count
			: (int)(room / (2 * (uint32_t)vw + 1)) * 2;
	else if (tl->mode == GL_LINE_STRIP || tl->mode == GL_LINE_LOOP)
		chunk = ((uint32_t)count + 1) * (uint32_t)vw <= room ? count + (tl->mode == GL_LINE_LOOP)
			: (int)(room / (uint32_t)vw);
	else
		chunk = ((uint32_t)count + 1) * (uint32_t)vw <= room && count >= 6 ? (count + 1) & ~1
			: (int)(room / (uint32_t)vw) & ~1;
	if (chunk < min_verts || (tl->mode == GL_TRIANGLE_FAN && count > chunk) ||
	    (tl->mode == GL_LINE_LOOP && count + 1 > chunk))
		return -1;
	hdr = (m->last_hdr & 0x0803ffffu) |
	      (is_tri && (tl->flags & BE_TL_CULL_CCW) ? 0x40000u : 0) |
	      (is_tri && (tl->flags & BE_TL_CULL_CW) ? 0x80000u : 0);
	hdr |= strips || tl->mode == GL_TRIANGLE_STRIP ? 0x40000000u : tl->mode == GL_TRIANGLES ? 0x70000000u : 0x50000000u;

	for (start = 0; start + min_verts - 1 < count; start += step) {
		int n = count - start < chunk ? count - start : chunk;
		uint32_t extra = strips ? (n == 6 ? 2u : (uint32_t)n / 3) :
				 tl->mode == GL_LINES ? (uint32_t)n / 2 : tl->mode == GL_LINE_LOOP ? (uint32_t)vw : 0;
		uint32_t need = TL_SETUP_WORDS + (uint32_t)n * (uint32_t)vw + extra + 16;

		if (tl->mode == GL_TRIANGLE_STRIP && start + n < count)
			step = n - 2;
		else if (tl->mode == GL_LINE_STRIP && start + n < count)
			step = n - 1;
		else
			step = n;
		mbx_end_block(m);
		if (mbx_reserve(m, need)) {
			/* the scene is full: render what it holds and go on in a new one */
			if (m->drew) {
				b->ops->flush(b);
				mbx_state(b, &m->cur_state);
				mbx_end_block(m);
			}
			if (mbx_reserve(m, need))
				return drawn ? 0 : -1;
		}
		if (tl_setup(m, tl, key, tex_plain, tex1_plain, fmt))
			return drawn ? 0 : -1;
		m->drew = 1;
		bb_draw(m);
		if (!is_tri)
			bb_all(m);
		if (tl->mode == GL_POINTS) {
			put(m, HDR_POINTS | (m->last_hdr & 0x1ffffu));
			put(m, fbits(tl->prim_size * 0.5f));
		} else if (!is_tri) {
			put(m, HDR_LINE_STRIP | (m->last_hdr & 0x1ffffu));
			put(m, fbits(tl->prim_size * 0.5f));
		} else {
			put(m, hdr);
		}
		put(m, vgp_enables(1u << m->tl_cur_slot, clip_en));
		w = &m->words[m->nwords];
		if (quads) {
			uint32_t *w0 = w;

			w = tl_emit_quads_win(w, src, nattr, aligned, tl->first + start, n, m->tl_win0, win0_n, n == count);
			if (w == w0) {
				/* nothing but triangles without area: no primitive block at all */
				m->nwords -= 2;
				continue;
			}
		} else if (strips) {
			if (idx16 && n == 6)
				w = tl_strip_quad16(w, src, nattr, aligned, idx16 + start);
			else if (aligned)
				w = idx16 ? tl_draw_strips16_a(w, src, nattr, idx16 + start, n)
					  : tl_strips8_a(w, src, nattr, tl->idx8 + start, n);
			else
				w = idx16 ? tl_draw_strips16_u(w, src, nattr, idx16 + start, n)
					  : tl_strips8_u(w, src, nattr, tl->idx8 + start, n);
		} else if (tl->mode == GL_LINES) {
			for (i = 0; i < n; i += 2) {
				uint32_t e0 = tl->idx16 ? tl->idx16[start + i] :
					      tl->idx8 ? tl->idx8[start + i] : (uint32_t)(tl->first + start + i);
				uint32_t e1 = tl->idx16 ? tl->idx16[start + i + 1] :
					      tl->idx8 ? tl->idx8[start + i + 1] : (uint32_t)(tl->first + start + i + 1);

				if (i > 0)
					*w++ = 2;
				w = aligned ? tl_vertex_a(w, src, nattr, e0) : tl_vertex_u_call(w, src, nattr, e0);
				w = aligned ? tl_vertex_a(w, src, nattr, e1) : tl_vertex_u_call(w, src, nattr, e1);
			}
		} else if (aligned && tl->idx16) {
			uint32_t *w0 = w;

			w = tl_emit_idx16_a(w, src, nattr, vw - 1, tl->idx16 + start, n,
					    tl->mode == GL_TRIANGLE_STRIP);
			if (w == w0) {
				/* all triangles degenerate: omit empty primitive block */
				m->nwords -= 2;
				continue;
			}
			if (tl->mode == GL_LINE_LOOP)
				w = tl_vertex_a(w, src, nattr, tl->idx16[0]);
		} else if (aligned && !tl->idx8) {
			w = tl_emit_seq_a(w, src, nattr, vw - 1, tl->first + start, n);
			if (tl->mode == GL_LINE_LOOP)
				w = tl_vertex_a(w, src, nattr, (uint32_t)tl->first);
		} else {
			for (i = 0; i < n; i++)
				w = tl_vertex_u_call(w, src, nattr, tl->idx16 ? tl->idx16[start + i] :
						     tl->idx8 ? tl->idx8[start + i] : (uint32_t)(tl->first + start + i));
			if (tl->mode == GL_LINE_LOOP)
				w = tl_vertex_u_call(w, src, nattr, tl->idx16 ? tl->idx16[0] :
						     tl->idx8 ? tl->idx8[0] : (uint32_t)tl->first);
		}
		*w++ = 3;
		m->nwords = (uint32_t)(w - m->words);
		m->block_tris = 0;
		m->block_strip = 0;
		drawn = 1;
	}
	if (is_tri)
		b->stat_tris += tl->mode == GL_TRIANGLES ? (count == 6 ? 2 : count / 3) : count - 2;
	return 0;
}
