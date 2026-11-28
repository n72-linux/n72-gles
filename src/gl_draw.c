/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: glDrawArrays / glDrawElements.
 *
 * Per draw call: fetch the vertex range, transform to clip space (and light
 * in eye space), then assemble primitives, clip them against the frustum
 * (with a guard band when the viewport covers the target), the scissor box
 * and the user clip plane, divide by w, map to the target's window space
 * (y down), cull, and append be_vertex triangles/lines/points to an output
 * buffer that is handed to the backend.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdio.h>
#include "gl_context.h"

#define OUT_CAP		(3 * 1024)	/* vertices per backend draw */
#define MAX_PLANES	12
#define MAX_POLY	(MAX_PLANES + 3)

/* outcode bits */
#define OC_XN	(1u << 0)
#define OC_XP	(1u << 1)
#define OC_YN	(1u << 2)
#define OC_YP	(1u << 3)
#define OC_ZN	(1u << 4)
#define OC_ZP	(1u << 5)
#define OC_GXN	(1u << 12)		/* guard band */
#define OC_GXP	(1u << 13)
#define OC_GYN	(1u << 14)
#define OC_GYP	(1u << 15)
#define OC_STRICT_Z (OC_ZN | OC_ZP)
#define OC_GUARD (OC_GXN | OC_GXP | OC_GYN | OC_GYP)

struct plane { float a, b, c, d; };

struct draw_env {
	struct gl_context *c;
	struct plane planes[MAX_PLANES];	/* 0-5 frustum, then extras */
	int nplanes;
	int use_guard;
	uint32_t reject_mask;			/* outcode bits that matter for rejection */
	uint32_t clip_mask;			/* bits that force clipping */
	int flat;
	int const_col;				/* one colour for every vertex (no array, light or fog) */
	uint32_t const_abgr;
	int textured;
	int tex1;
	int two_side;
	int fog_pass;				/* emit a second fogged pass */
	int cull;				/* 0 none, else cull_face */
	int front_ccw;
	float psize;
	struct be_vertex *fog_out;
	int fog_n;
};

/* ------------------------------------------------------------- fetch */

typedef void (*fetch_fn)(const uint8_t *p, int n, float *out);

static void fetch_float(const uint8_t *p, int n, float *o) { memcpy(o, p, n * 4); }
static void fetch_fixed(const uint8_t *p, int n, float *o)
{
	const int32_t *v = (const int32_t *)p;
	int i;

	for (i = 0; i < n; i++)
		o[i] = X_TO_F(v[i]);
}
static void fetch_short(const uint8_t *p, int n, float *o)
{
	const int16_t *v = (const int16_t *)p;
	int i;

	for (i = 0; i < n; i++)
		o[i] = v[i];
}
static void fetch_byte(const uint8_t *p, int n, float *o)
{
	const int8_t *v = (const int8_t *)p;
	int i;

	for (i = 0; i < n; i++)
		o[i] = v[i];
}
static void fetch_ubyte_norm(const uint8_t *p, int n, float *o)
{
	int i;

	for (i = 0; i < n; i++)
		o[i] = p[i] * (1.f / 255.f);
}
static void fetch_byte_norm(const uint8_t *p, int n, float *o)
{
	const int8_t *v = (const int8_t *)p;
	int i;

	for (i = 0; i < n; i++)
		o[i] = (2.f * v[i] + 1.f) * (1.f / 255.f);
}
static void fetch_short_norm(const uint8_t *p, int n, float *o)
{
	const int16_t *v = (const int16_t *)p;
	int i;

	for (i = 0; i < n; i++)
		o[i] = (2.f * v[i] + 1.f) * (1.f / 65535.f);
}

static fetch_fn fetcher(GLenum type, int normalized)
{
	switch (type) {
	case GL_FLOAT: return fetch_float;
	case GL_FIXED: return fetch_fixed;
	case GL_SHORT: return normalized ? fetch_short_norm : fetch_short;
	case GL_BYTE: return normalized ? fetch_byte_norm : fetch_byte;
	case GL_UNSIGNED_BYTE: return fetch_ubyte_norm;
	default: return fetch_float;
	}
}

/* ------------------------------------------------------------ transform */

static uint32_t outcode(const struct draw_env *e, const struct xvert *v)
{
	uint32_t oc = 0;
	float w = v->w, gw = w * e->c->guard_band;
	int i;

	if (v->x < -w) oc |= OC_XN;
	if (v->x > w) oc |= OC_XP;
	if (v->y < -w) oc |= OC_YN;
	if (v->y > w) oc |= OC_YP;
	if (v->z < -w) oc |= OC_ZN;
	if (v->z > w) oc |= OC_ZP;
	if (v->x < -gw) oc |= OC_GXN;
	if (v->x > gw) oc |= OC_GXP;
	if (v->y < -gw) oc |= OC_GYN;
	if (v->y > gw) oc |= OC_GYP;
	for (i = 6; i < e->nplanes; i++) {
		const struct plane *p = &e->planes[i];

		if (p->a * v->x + p->b * v->y + p->c * v->z + p->d * w < 0.f)
			oc |= 1u << i;
	}
	return oc;
}

/* fog factor from eye-space depth */
static float fog_factor(const struct gl_context *c, float eye_z)
{
	float d = eye_z < 0.f ? -eye_z : eye_z, f;

	switch (c->fog_mode) {
	case GL_LINEAR:
		f = c->fog_end != c->fog_start ? (c->fog_end - d) / (c->fog_end - c->fog_start) : 1.f;
		break;
	case GL_EXP2:
		f = expf(-(c->fog_density * d) * (c->fog_density * d));
		break;
	default:
		f = expf(-c->fog_density * d);
		break;
	}
	return clampf(f, 0.f, 1.f);
}

static inline void xform_tc(const struct gl_context *c, int unit, const float t_in[4],
			    float us, float vs, float *uo, float *vo)
{
	float t[4] = { t_in[0], t_in[1], t_in[2], t_in[3] };

	if (!c->tex_identity[unit]) {
		float tt[4];

		mat4_xform4(c->tex[unit][c->tex_sp[unit]], t, tt);
		if (tt[3] != 0.f && tt[3] != 1.f) {
			tt[0] /= tt[3]; tt[1] /= tt[3];
		}
		t[0] = tt[0]; t[1] = tt[1];
	} else if (t[3] != 1.f && t[3] != 0.f) {
		t[0] /= t[3]; t[1] /= t[3];
	}
	*uo = t[0] * us; *vo = t[1] * vs;
}

/*
 * Transform vertices [lo, hi] of the arrays into c->xv[0 .. hi - lo].
 */
static void transform_range(struct draw_env *e, int lo, int hi)
{
	struct gl_context *c = e->c;
	const struct gl_array *va = &c->va_vertex, *na = &c->va_normal, *ca = &c->va_color;
	int tex = e->textured, tex1 = (c->bstate.flags & BE_TEXTURE1) != 0;
	int u0 = tex ? c->active_tex_map[0] : 0, u1 = tex1 ? c->active_tex_map[1] : 1;
	const struct gl_array *ta = &c->va_tex[u0], *ta1 = &c->va_tex[u1];
	const uint8_t *vp = gl_array_ptr(c, va), *np = NULL, *cp = NULL, *tp = NULL, *tp1 = NULL;
	fetch_fn fv = fetcher(va->type, 0), fn = NULL, fc = NULL, ft = NULL, ft1 = NULL;
	const float *mvp = c->mvp, *mv = c->mv[c->mv_sp];
	int lit = c->en_lighting, need_eye = lit || c->en_fog || c->en_clip[0];
	int fog = c->en_fog, i, n = hi - lo + 1;
	float cur_col[4], cur_nrm[3];
	float us = tex ? c->bound[u0]->u_scale : 1.f, vs = tex ? c->bound[u0]->v_scale : 1.f;
	float us1 = tex1 ? c->bound[u1]->u_scale : 1.f, vs1 = tex1 ? c->bound[u1]->v_scale : 1.f;
	struct xvert *xv = c->xv;
	/* ortho / 2D: the w row is (0 0 0 1) */
	int affine = mvp[3] == 0.f && mvp[7] == 0.f && mvp[11] == 0.f && mvp[15] == 1.f;

	if (need_eye)
		gl_mv_derived(c);
	memcpy(cur_col, c->color, 16);
	memcpy(cur_nrm, c->normal, 12);
	if (lit && na->enabled) {
		np = gl_array_ptr(c, na);
		fn = fetcher(na->type, 1);
	}
	if (ca->enabled) {
		cp = gl_array_ptr(c, ca);
		fc = fetcher(ca->type, 1);
	}
	if (tex && ta->enabled) {
		tp = gl_array_ptr(c, ta);
		ft = fetcher(ta->type, 0);
	}
	if (tex1 && ta1->enabled) {
		tp1 = gl_array_ptr(c, ta1);
		ft1 = fetcher(ta1->type, 0);
	}
	if (!vp)
		return;
	vp += (size_t)lo * va->real_stride;
	if (np) np += (size_t)lo * na->real_stride;
	if (cp) cp += (size_t)lo * ca->real_stride;
	if (tp) tp += (size_t)lo * ta->real_stride;
	if (tp1) tp1 += (size_t)lo * ta1->real_stride;

	for (i = 0; i < n; i++) {
		struct xvert *o = &xv[i];
		float v[4] = { 0, 0, 0, 1 }, col[4], eye[4], eye_z = 0.f;

		fv(vp, va->size, v);
		vp += va->real_stride;
		o->x = mvp[0] * v[0] + mvp[4] * v[1] + mvp[8] * v[2] + mvp[12] * v[3];
		o->y = mvp[1] * v[0] + mvp[5] * v[1] + mvp[9] * v[2] + mvp[13] * v[3];
		o->z = mvp[2] * v[0] + mvp[6] * v[1] + mvp[10] * v[2] + mvp[14] * v[3];
		o->w = affine ? v[3] : mvp[3] * v[0] + mvp[7] * v[1] + mvp[11] * v[2] + mvp[15] * v[3];

		if (cp) {
			fc(cp, 4, col);
			cp += ca->real_stride;
		} else {
			memcpy(col, cur_col, 16);
		}
		if (need_eye) {
			if (c->mv_identity) {
				memcpy(eye, v, 16);
			} else {
				eye[0] = mv[0] * v[0] + mv[4] * v[1] + mv[8] * v[2] + mv[12] * v[3];
				eye[1] = mv[1] * v[0] + mv[5] * v[1] + mv[9] * v[2] + mv[13] * v[3];
				eye[2] = mv[2] * v[0] + mv[6] * v[1] + mv[10] * v[2] + mv[14] * v[3];
				eye[3] = mv[3] * v[0] + mv[7] * v[1] + mv[11] * v[2] + mv[15] * v[3];
			}
			if (eye[3] != 1.f && eye[3] != 0.f) {
				float iw = 1.f / eye[3];

				eye[0] *= iw; eye[1] *= iw; eye[2] *= iw;
			}
			eye_z = eye[2];
		}
		if (lit) {
			float nrm[3], en[3], lc[4];
			const float *m3 = c->mv_inv3;

			if (np) {
				fn(np, 3, nrm);
				np += na->real_stride;
			} else {
				memcpy(nrm, cur_nrm, 12);
			}
			en[0] = m3[0] * nrm[0] + m3[1] * nrm[1] + m3[2] * nrm[2];
			en[1] = m3[3] * nrm[0] + m3[4] * nrm[1] + m3[5] * nrm[2];
			en[2] = m3[6] * nrm[0] + m3[7] * nrm[1] + m3[8] * nrm[2];
			if (c->en_normalize) {
				float l = sqrtf(en[0] * en[0] + en[1] * en[1] + en[2] * en[2]);

				if (l > 0.f) {
					l = 1.f / l;
					en[0] *= l; en[1] *= l; en[2] *= l;
				}
			} else if (c->en_rescale) {
				en[0] *= c->mv_scale; en[1] *= c->mv_scale; en[2] *= c->mv_scale;
			}
			if (c->light_two_side) {
				float neg_en[3] = { -en[0], -en[1], -en[2] }, blc[4];

				gl_light_vertex(c, eye, neg_en, col, blc);
				o->br = blc[0]; o->bg = blc[1]; o->bb = blc[2]; o->ba = blc[3];
			}
			gl_light_vertex(c, eye, en, col, lc);
			memcpy(col, lc, 16);
		}
		o->r = col[0]; o->g = col[1]; o->b = col[2]; o->a = col[3];
		if (tex) {
			float t[4] = { 0, 0, 0, 1 };

			if (tp) {
				ft(tp, ta->size, t);
				tp += ta->real_stride;
			} else {
				memcpy(t, c->texcoord[u0], 16);
			}
			xform_tc(c, u0, t, us, vs, &o->u, &o->v);
		} else {
			o->u = o->v = 0.f;
		}
		if (tex1) {
			float t[4] = { 0, 0, 0, 1 };

			if (tp1) {
				ft1(tp1, ta1->size, t);
				tp1 += ta1->real_stride;
			} else {
				memcpy(t, c->texcoord[u1], 16);
			}
			xform_tc(c, u1, t, us1, vs1, &o->u1, &o->v1);
		} else {
			o->u1 = o->v1 = 0.f;
		}
		o->fog = fog ? fog_factor(c, eye_z) : 1.f;
		if (fog && !e->fog_pass) {	/* untextured: fold the fog into the colour */
			float f = o->fog, g = 1.f - f;

			o->r = o->r * f + c->fog_color[0] * g;
			o->g = o->g * f + c->fog_color[1] * g;
			o->b = o->b * f + c->fog_color[2] * g;
			if (lit && c->light_two_side) {
				o->br = o->br * f + c->fog_color[0] * g;
				o->bg = o->bg * f + c->fog_color[1] * g;
				o->bb = o->bb * f + c->fog_color[2] * g;
			}
		}
		/* (the user clip plane is plane 6 in clip space, see setup_planes) */
		o->oc = outcode(e, o);
	}
}

/* ------------------------------------------------------------- output */

static inline void out_push(struct gl_context *c, const struct be_vertex *v)
{
	if (c->out_n >= c->out_cap)
		gl_draw_flush_out(c);
	c->out[c->out_n++] = *v;
}

void gl_draw_flush_out(struct gl_context *c)
{
	if (c->out_n && c->frame_open)
		c->be->ops->draw(c->be, BE_TRIANGLES, c->out, c->out_n, 0.f);
	c->out_n = 0;
}

/* clip space -> window (target, y down) */
static inline void to_window(const struct gl_context *c, const struct xvert *v, struct be_vertex *o,
			     uint32_t flat_abgr, int flat)
{
	float iw = 1.f / v->w;
	float z = c->vp_oz + c->vp_sz * v->z * iw;

	o->x = c->vp_ox + c->vp_sx * v->x * iw;
	o->y = c->vp_oy + c->vp_sy * v->y * iw;
	o->z = z < 0.f ? 0.f : z > 1.f ? 1.f : z;
	o->abgr = flat ? flat_abgr : pack_abgr(v->r, v->g, v->b, v->a);
	o->u = v->u;
	o->v = v->v;
	o->u1 = v->u1;
	o->v1 = v->v1;
}

static inline void fog_vertex(const struct gl_context *c, const struct be_vertex *w, float f,
			      struct be_vertex *o)
{
	*o = *w;
	o->abgr = pack_abgr(c->fog_color[0], c->fog_color[1], c->fog_color[2], 1.f - f);
}

/* ------------------------------------------------------------ clipping */

static inline float plane_dist(const struct plane *p, const struct xvert *v)
{
	return p->a * v->x + p->b * v->y + p->c * v->z + p->d * v->w;
}

static void lerp_vert(struct xvert *o, const struct xvert *a, const struct xvert *b, float t,
		      int two_side, int tex1)
{
	o->x = a->x + (b->x - a->x) * t;
	o->y = a->y + (b->y - a->y) * t;
	o->z = a->z + (b->z - a->z) * t;
	o->w = a->w + (b->w - a->w) * t;
	o->r = a->r + (b->r - a->r) * t;
	o->g = a->g + (b->g - a->g) * t;
	o->b = a->b + (b->b - a->b) * t;
	o->a = a->a + (b->a - a->a) * t;
	if (two_side) {
		o->br = a->br + (b->br - a->br) * t;
		o->bg = a->bg + (b->bg - a->bg) * t;
		o->bb = a->bb + (b->bb - a->bb) * t;
		o->ba = a->ba + (b->ba - a->ba) * t;
	}
	o->u = a->u + (b->u - a->u) * t;
	o->v = a->v + (b->v - a->v) * t;
	if (tex1) {
		o->u1 = a->u1 + (b->u1 - a->u1) * t;
		o->v1 = a->v1 + (b->v1 - a->v1) * t;
	}
	o->fog = a->fog + (b->fog - a->fog) * t;
	o->oc = 0;
}

/* Sutherland-Hodgman against the planes whose bits are set in mask. Returns the vertex count. */
static int clip_polygon(const struct draw_env *e, struct xvert *poly, int n, uint32_t mask)
{
	struct xvert tmp[MAX_POLY];
	int pi;

	for (pi = 0; pi < e->nplanes && n >= 3; pi++) {
		const struct plane *p = &e->planes[pi];
		int i, m = 0;
		float dprev;
		const struct xvert *prev;

		if (!(mask & (1u << pi)))
			continue;
		prev = &poly[n - 1];
		dprev = plane_dist(p, prev);
		for (i = 0; i < n; i++) {
			const struct xvert *cur = &poly[i];
			float d = plane_dist(p, cur);

			if (d >= 0.f) {
				if (dprev < 0.f && m < MAX_POLY)
					lerp_vert(&tmp[m++], prev, cur, dprev / (dprev - d),
						  e->two_side, e->tex1);
				if (m < MAX_POLY)
					tmp[m++] = *cur;
			} else if (dprev >= 0.f && m < MAX_POLY) {
				lerp_vert(&tmp[m++], prev, cur, dprev / (dprev - d),
					  e->two_side, e->tex1);
			}
			prev = cur;
			dprev = d;
		}
		memcpy(poly, tmp, m * sizeof(*poly));
		n = m;
	}
	return n >= 3 ? n : 0;
}

/* Clip a segment; returns 0 if gone. a/b are overwritten with the clipped ends. */
static int clip_segment(const struct draw_env *e, struct xvert *a, struct xvert *b, uint32_t mask)
{
	float t0 = 0.f, t1 = 1.f;
	struct xvert na, nb;
	int pi;

	for (pi = 0; pi < e->nplanes; pi++) {
		const struct plane *p = &e->planes[pi];
		float d0, d1;

		if (!(mask & (1u << pi)))
			continue;
		d0 = plane_dist(p, a);
		d1 = plane_dist(p, b);
		if (d0 < 0.f && d1 < 0.f)
			return 0;
		if (d0 < 0.f) {
			float t = d0 / (d0 - d1);

			if (t > t0) t0 = t;
		} else if (d1 < 0.f) {
			float t = d0 / (d0 - d1);

			if (t < t1) t1 = t;
		}
	}
	if (t0 > t1)
		return 0;
	lerp_vert(&na, a, b, t0, e->two_side, e->tex1);
	lerp_vert(&nb, a, b, t1, e->two_side, e->tex1);
	*a = na;
	*b = nb;
	return 1;
}

/* ---------------------------------------------------------- triangles */

static inline float tri_area(const struct be_vertex *a, const struct be_vertex *b, const struct be_vertex *cc)
{
	return (b->x - a->x) * (cc->y - a->y) - (cc->x - a->x) * (b->y - a->y);
}

/*
 * tri_area is computed in the target's y-down space; flipping y negates it,
 * so area < 0 here means counter-clockwise in GL window space (y up).
 */
static inline int is_front_face(const struct draw_env *e, float area)
{
	int ccw_gl = area < 0.f;

	return e->front_ccw ? ccw_gl : !ccw_gl;
}

static inline int cull_test(const struct draw_env *e, float area)
{
	int is_front;

	if (!e->cull)
		return 0;
	if (e->cull == GL_FRONT_AND_BACK)
		return 1;
	is_front = is_front_face(e, area);
	return e->cull == GL_BACK ? !is_front : is_front;
}

static void emit_tri(struct draw_env *e, const struct be_vertex *a, const struct be_vertex *b,
		     const struct be_vertex *cc, const float *fog3)
{
	struct gl_context *c = e->c;

	out_push(c, a);
	out_push(c, b);
	out_push(c, cc);
	if (e->fog_pass) {
		if (e->fog_n + 3 > OUT_CAP)
			return;		/* (dropped: fog pass buffer full; flushed per draw call) */
		fog_vertex(c, a, fog3[0], &e->fog_out[e->fog_n++]);
		fog_vertex(c, b, fog3[1], &e->fog_out[e->fog_n++]);
		fog_vertex(c, cc, fog3[2], &e->fog_out[e->fog_n++]);
	}
}

static void process_tri(struct draw_env *e, const struct xvert *v0, const struct xvert *v1,
			const struct xvert *v2)
{
	struct gl_context *c = e->c;
	uint32_t oc_and = v0->oc & v1->oc & v2->oc, oc_or = v0->oc | v1->oc | v2->oc;
	int flat = e->flat || e->const_col;
	int two_side = e->two_side;
	uint32_t flat_abgr = e->const_col ? e->const_abgr : e->flat ? pack_abgr(v2->r, v2->g, v2->b, v2->a) : 0;
	struct be_vertex w[MAX_POLY];
	float fog[MAX_POLY];
	int i, n;

	if (oc_and & e->reject_mask)
		return;
	if (!(oc_or & e->clip_mask) && v0->w > 0.f && v1->w > 0.f && v2->w > 0.f) {
		float area;

		to_window(c, v0, &w[0], flat_abgr, flat);
		to_window(c, v1, &w[1], flat_abgr, flat);
		to_window(c, v2, &w[2], flat_abgr, flat);
		area = tri_area(&w[0], &w[1], &w[2]);
		if (cull_test(e, area))
			return;
		if (two_side && !is_front_face(e, area)) {
			uint32_t back_flat = e->flat ? pack_abgr(v2->br, v2->bg, v2->bb, v2->ba) : flat_abgr;

			w[0].abgr = flat ? back_flat : pack_abgr(v0->br, v0->bg, v0->bb, v0->ba);
			w[1].abgr = flat ? back_flat : pack_abgr(v1->br, v1->bg, v1->bb, v1->ba);
			w[2].abgr = flat ? back_flat : pack_abgr(v2->br, v2->bg, v2->bb, v2->ba);
		}
		fog[0] = v0->fog; fog[1] = v1->fog; fog[2] = v2->fog;
		emit_tri(e, &w[0], &w[1], &w[2], fog);
		return;
	}
	{
		struct xvert poly[MAX_POLY];
		uint32_t mask = oc_or;
		float area = 0.f;

		poly[0] = *v0; poly[1] = *v1; poly[2] = *v2;
		/* guard-band bits only select the strict planes */
		if (mask & (OC_GXN | OC_GXP)) mask |= OC_XN | OC_XP;
		if (mask & (OC_GYN | OC_GYP)) mask |= OC_YN | OC_YP;
		if (v0->w <= 0.f || v1->w <= 0.f || v2->w <= 0.f)
			mask |= 0x3f;
		n = clip_polygon(e, poly, 3, mask & ((1u << e->nplanes) - 1));
		if (n < 3)
			return;
		for (i = 0; i < n; i++) {
			if (poly[i].w <= 0.f)
				return;
			to_window(c, &poly[i], &w[i], flat_abgr, flat);
			fog[i] = poly[i].fog;
		}
		for (i = 1; i + 1 < n; i++)
			area += tri_area(&w[0], &w[i], &w[i + 1]);
		if (cull_test(e, area))
			return;
		if (two_side && !is_front_face(e, area)) {
			uint32_t back_flat = e->flat ? pack_abgr(v2->br, v2->bg, v2->bb, v2->ba) : flat_abgr;

			for (i = 0; i < n; i++)
				w[i].abgr = flat ? back_flat :
					    pack_abgr(poly[i].br, poly[i].bg, poly[i].bb, poly[i].ba);
		}
		for (i = 1; i + 1 < n; i++) {
			float f3[3] = { fog[0], fog[i], fog[i + 1] };

			emit_tri(e, &w[0], &w[i], &w[i + 1], f3);
		}
	}
}

/* -------------------------------------------------------------- lines */

static void emit_line_quad(struct draw_env *e, const struct be_vertex *a, const struct be_vertex *b,
			   float width, const float *fog2)
{
	float dx = b->x - a->x, dy = b->y - a->y, len = sqrtf(dx * dx + dy * dy), nx, ny;
	struct be_vertex q[4];
	float f3a[3] = { fog2[0], fog2[0], fog2[1] }, f3b[3] = { fog2[0], fog2[1], fog2[1] };

	if (len == 0.f) {
		dx = 1.f; dy = 0.f;
	} else {
		dx /= len; dy /= len;
	}
	nx = -dy * width * 0.5f;
	ny = dx * width * 0.5f;
	q[0] = *a; q[0].x += nx; q[0].y += ny;
	q[1] = *a; q[1].x -= nx; q[1].y -= ny;
	q[2] = *b; q[2].x += nx; q[2].y += ny;
	q[3] = *b; q[3].x -= nx; q[3].y -= ny;
	emit_tri(e, &q[0], &q[1], &q[2], f3a);
	emit_tri(e, &q[1], &q[3], &q[2], f3b);
}

static void process_line(struct draw_env *e, const struct xvert *v0, const struct xvert *v1)
{
	struct gl_context *c = e->c;
	struct xvert a = *v0, b = *v1;
	uint32_t flat_abgr = e->flat ? pack_abgr(v1->r, v1->g, v1->b, v1->a) : 0;
	uint32_t mask = (a.oc | b.oc);
	struct be_vertex wa, wb;
	float fog2[2];

	if ((a.oc & b.oc) & e->reject_mask)
		return;
	if (mask & (OC_GXN | OC_GXP)) mask |= OC_XN | OC_XP;
	if (mask & (OC_GYN | OC_GYP)) mask |= OC_YN | OC_YP;
	if (a.w <= 0.f || b.w <= 0.f)
		mask |= 0x3f;
	if ((mask & e->clip_mask) || a.w <= 0.f || b.w <= 0.f) {
		if (!clip_segment(e, &a, &b, mask & ((1u << e->nplanes) - 1)))
			return;
		if (a.w <= 0.f || b.w <= 0.f)
			return;
	}
	to_window(c, &a, &wa, flat_abgr, e->flat);
	to_window(c, &b, &wb, flat_abgr, e->flat);
	fog2[0] = a.fog; fog2[1] = b.fog;
	emit_line_quad(e, &wa, &wb, c->line_width * (float)target_sx(c->target), fog2);
}

/* ------------------------------------------------------------- points */

static void process_point(struct draw_env *e, const struct xvert *v, float size)
{
	struct gl_context *c = e->c;
	struct be_vertex w, q[4];
	float h = size * 0.5f * (float)target_sx(c->target), fog3[3];

	if (v->oc & (e->reject_mask | 0x3f))
		return;
	if (v->w <= 0.f)
		return;
	to_window(c, v, &w, 0, 0);
	fog3[0] = fog3[1] = fog3[2] = v->fog;
	q[0] = w; q[0].x -= h; q[0].y -= h;
	q[1] = w; q[1].x -= h; q[1].y += h;
	q[2] = w; q[2].x += h; q[2].y -= h;
	q[3] = w; q[3].x += h; q[3].y += h;
	if (c->en_point_sprite && c->tex_coord_replace[0]) {
		q[0].u = 0; q[0].v = 0; q[1].u = 0; q[1].v = 1;
		q[2].u = 1; q[2].v = 0; q[3].u = 1; q[3].v = 1;
	}
	emit_tri(e, &q[0], &q[1], &q[2], fog3);
	emit_tri(e, &q[1], &q[3], &q[2], fog3);
}

/* ---------------------------------------------------------- the draw */

static void setup_planes(struct draw_env *e)
{
	struct gl_context *c = e->c;
	static const struct plane frustum[6] = {
		{ 1, 0, 0, 1 }, { -1, 0, 0, 1 }, { 0, 1, 0, 1 }, { 0, -1, 0, 1 }, { 0, 0, 1, 1 }, { 0, 0, -1, 1 },
	};
	int full_vp = c->target && c->vp_x <= 0 && c->vp_y <= 0 &&
		      (c->vp_x + c->vp_w) * target_sx(c->target) >= (int)target_logical_w(c->target) &&
		      (c->vp_y + c->vp_h) * target_sy(c->target) >= (int)target_logical_h(c->target);
	uint8_t rot = c->target ? c->target->rot : 0;

	memcpy(e->planes, frustum, sizeof(frustum));
	e->nplanes = 6;
	e->use_guard = full_vp;
	e->reject_mask = 0x3f;
	e->clip_mask = full_vp ? (OC_STRICT_Z | OC_GUARD) : 0x3f;

	if (c->en_clip[0]) {
		/*
		 * Eye-space plane P: P . eye >= 0. The outcode bit 6 was set per
		 * vertex from eye coordinates; for interpolation the clipper needs
		 * the plane in clip space: P_clip = P * MV * MVP^-1 ... Too costly
		 * here; instead we transform the plane with the projection inverse
		 * is also needed. We use the simpler route: a plane in clip space
		 * q such that q . clip = P . eye, where clip = Proj * eye, i.e.
		 * q = P * Proj^-1. Computed once per draw call below.
		 */
		const float *pm = c->proj[c->proj_sp];
		float m[16], inv[16], q[4];
		int i, j, k;

		/* invert the projection matrix (Gauss-Jordan on the column-major array, treating it transposed) */
		memcpy(m, pm, sizeof(m));
		mat4_identity(inv);
		for (i = 0; i < 4; i++) {
			int p = i;
			float piv, f;

			for (j = i + 1; j < 4; j++)
				if (fabsf(m[j * 4 + i]) > fabsf(m[p * 4 + i]))
					p = j;
			if (m[p * 4 + i] == 0.f)
				goto noplane;
			if (p != i)
				for (j = 0; j < 4; j++) {
					float t = m[i * 4 + j]; m[i * 4 + j] = m[p * 4 + j]; m[p * 4 + j] = t;
					t = inv[i * 4 + j]; inv[i * 4 + j] = inv[p * 4 + j]; inv[p * 4 + j] = t;
				}
			piv = 1.f / m[i * 4 + i];
			for (j = 0; j < 4; j++) {
				m[i * 4 + j] *= piv;
				inv[i * 4 + j] *= piv;
			}
			for (k = 0; k < 4; k++) {
				if (k == i)
					continue;
				f = m[k * 4 + i];
				for (j = 0; j < 4; j++) {
					m[k * 4 + j] -= f * m[i * 4 + j];
					inv[k * 4 + j] -= f * inv[i * 4 + j];
				}
			}
		}
		/* inv = (Proj^T)^-1 stored row-major = (Proj^-1)^T; q_j = sum_i P_i (Proj^-1)_ij = sum_i P_i inv[j*4+i] */
		for (j = 0; j < 4; j++)
			q[j] = c->clip_plane[0][0] * inv[j * 4 + 0] + c->clip_plane[0][1] * inv[j * 4 + 1] +
			       c->clip_plane[0][2] * inv[j * 4 + 2] + c->clip_plane[0][3] * inv[j * 4 + 3];
		e->planes[6].a = q[0]; e->planes[6].b = q[1]; e->planes[6].c = q[2]; e->planes[6].d = q[3];
		e->nplanes = 7;
		e->reject_mask |= 1u << 6;
		e->clip_mask |= 1u << 6;
noplane:
		;
	}
	if (c->en_scissor && !gl_hw_scissor(c) && c->vp_w > 0 && c->vp_h > 0) {
		/* scissor box in NDC: x_ndc in [ax, bx] -> planes x - ax w >= 0, bx w - x >= 0 */
		float ax = (c->sc_x - c->vp_x) * 2.f / c->vp_w - 1.f;
		float bx = (c->sc_x + c->sc_w - c->vp_x) * 2.f / c->vp_w - 1.f;
		float ay = (c->sc_y - c->vp_y) * 2.f / c->vp_h - 1.f;
		float by = (c->sc_y + c->sc_h - c->vp_y) * 2.f / c->vp_h - 1.f;
		int n = e->nplanes;

		if (ax > -1.f) { e->planes[n].a = 1; e->planes[n].b = 0; e->planes[n].c = 0; e->planes[n].d = -ax; n++; }
		if (bx < 1.f) { e->planes[n].a = -1; e->planes[n].b = 0; e->planes[n].c = 0; e->planes[n].d = bx; n++; }
		if (ay > -1.f) { e->planes[n].a = 0; e->planes[n].b = 1; e->planes[n].c = 0; e->planes[n].d = -ay; n++; }
		if (by < 1.f) { e->planes[n].a = 0; e->planes[n].b = -1; e->planes[n].c = 0; e->planes[n].d = by; n++; }
		while (e->nplanes < n) {
			e->reject_mask |= 1u << e->nplanes;
			e->clip_mask |= 1u << e->nplanes;
			e->nplanes++;
		}
	}
	if (rot && e->nplanes > 6) {
		int pi;

		for (pi = 6; pi < e->nplanes; pi++) {
			float a = e->planes[pi].a, b = e->planes[pi].b;

			if (rot == 1) {
				e->planes[pi].a = b;
				e->planes[pi].b = -a;
			} else if (rot == 2) {
				e->planes[pi].a = -a;
				e->planes[pi].b = -b;
			} else {
				e->planes[pi].a = -b;
				e->planes[pi].b = a;
			}
		}
	}
}

static int ensure_cap(struct gl_context *c, int nverts)
{
	if (nverts > c->xv_cap) {
		int cap = c->xv_cap ? c->xv_cap : 1024;
		void *p;

		while (cap < nverts)
			cap *= 2;
		p = realloc(c->xv, cap * sizeof(struct xvert));
		if (!p)
			return -1;
		c->xv = p;
		c->xv_cap = cap;
	}
	if (!c->out) {
		c->out = malloc(2 * OUT_CAP * sizeof(struct be_vertex));
		if (!c->out)
			return -1;
		c->out_cap = OUT_CAP;
	}
	return 0;
}

static void fog_pass_flush(struct draw_env *e)
{
	struct gl_context *c = e->c;
	struct be_state s = c->bstate;

	if (!e->fog_n)
		return;
	gl_draw_flush_out(c);
	s.flags &= ~(BE_TEXTURE | BE_TEXTURE1 | BE_ALPHA_TEST | BE_DEPTH_WRITE | BE_LOGIC_OP);
	s.flags |= BE_BLEND | BE_SMOOTH;
	s.blend_src = 2 + (GL_SRC_ALPHA - 0x300);
	s.blend_dst = 2 + (GL_ONE_MINUS_SRC_ALPHA - 0x300);
	if (s.flags & BE_DEPTH_TEST)
		s.depth_func = GL_LEQUAL - GL_NEVER;
	s.tex = s.tex1 = NULL;
	c->be->ops->state(c->be, &s);
	c->be->ops->draw(c->be, BE_TRIANGLES, e->fog_out, e->fog_n, 0.f);
	e->fog_n = 0;
	c->bstate_sent_be = NULL;
}

/*
 * 2D fast path (UI text and images): an affine transform (w = 1), one
 * colour, no lighting, fog or culling, float arrays. Vertices go straight
 * to window coordinates; only triangles that touch a clip plane (scissor,
 * guard band, z) take the general clipper.
 */
struct fast_aux { float x, y, z; uint32_t oc; };

#ifdef N72_GLES_DEBUG
static int state_stats = -1;		/* N72_GLES_STATE_STATS (gl_state_stats), read once */
#endif

static int fast_tris(struct draw_env *e, GLint first, GLsizei count, const uint8_t *idx8,
		     const uint16_t *idx16, int lo, int hi)
{
	struct gl_context *c = e->c;
	const struct gl_array *va = &c->va_vertex, *ta = &c->va_tex[0];
	const float *m = c->mvp;
	const uint8_t *vp, *tp = NULL;
	int n = hi - lo + 1, i, pi, vsz = va->size;
	/* xv holds 48 bytes a vertex: window vertices (24) then the clip data (16) */
	struct be_vertex *wv = (struct be_vertex *)c->xv;
	struct fast_aux *ax = (struct fast_aux *)(wv + n);
	float gb = c->guard_band, us = 1.f, vs = 1.f, tu = 0.f, tv = 0.f;

	if (!e->const_col || e->cull || e->fog_pass || c->en_clip[0] ||
	    c->n_active_tex > 1 || (c->n_active_tex == 1 && c->active_tex_map[0] != 0) ||
	    m[3] != 0.f || m[7] != 0.f || m[11] != 0.f || m[15] != 1.f ||
	    va->type != GL_FLOAT || vsz < 2 || vsz > 3)
		return 0;
	if (e->textured) {
		if (!c->tex_identity[0])
			return 0;
		us = c->bound[0]->u_scale;
		vs = c->bound[0]->v_scale;
		if (ta->enabled) {
			if (ta->type != GL_FLOAT || ta->size != 2)
				return 0;
			tp = gl_array_ptr(c, ta);
			if (!tp)
				return 0;
			tp += (size_t)lo * ta->real_stride;
		} else {
			if (c->texcoord[0][3] != 1.f)
				return 0;
			tu = c->texcoord[0][0] * us;
			tv = c->texcoord[0][1] * vs;
		}
	}
	vp = gl_array_ptr(c, va);
	if (!vp)
		return 0;
	vp += (size_t)lo * va->real_stride;
	for (i = 0; i < n; i++) {
		const float *f = (const float *)vp;
		float x = f[0], y = f[1], z = vsz == 3 ? f[2] : 0.f;
		float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
		float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
		float cz = m[2] * x + m[6] * y + m[10] * z + m[14];
		struct be_vertex *o = &wv[i];
		uint32_t oc = 0;

		if (cx < -1.f) oc |= OC_XN;
		if (cx > 1.f) oc |= OC_XP;
		if (cy < -1.f) oc |= OC_YN;
		if (cy > 1.f) oc |= OC_YP;
		if (cz < -1.f) oc |= OC_ZN;
		if (cz > 1.f) oc |= OC_ZP;
		if (oc & (OC_XN | OC_XP | OC_YN | OC_YP)) {
			if (cx < -gb) oc |= OC_GXN;
			if (cx > gb) oc |= OC_GXP;
			if (cy < -gb) oc |= OC_GYN;
			if (cy > gb) oc |= OC_GYP;
		}
		for (pi = 6; pi < e->nplanes; pi++) {
			const struct plane *p = &e->planes[pi];

			if (p->a * cx + p->b * cy + p->c * cz + p->d < 0.f)
				oc |= 1u << pi;
		}
		ax[i].x = cx; ax[i].y = cy; ax[i].z = cz; ax[i].oc = oc;
		o->x = c->vp_ox + c->vp_sx * cx;
		o->y = c->vp_oy + c->vp_sy * cy;
		o->z = c->vp_oz + c->vp_sz * cz;
		o->abgr = e->const_abgr;
		if (tp) {
			const float *t = (const float *)tp;

			o->u = t[0] * us;
			o->v = t[1] * vs;
			tp += ta->real_stride;
		} else {
			o->u = tu;
			o->v = tv;
		}
		vp += va->real_stride;
	}
	for (i = 0; i + 2 < count; i += 3) {
		int j[3], k;
		uint32_t oc_and = ~0u, oc_or = 0;

		for (k = 0; k < 3; k++) {
			j[k] = (idx8 ? idx8[i + k] : idx16 ? idx16[i + k] : first + i + k) - lo;
			oc_and &= ax[j[k]].oc;
			oc_or |= ax[j[k]].oc;
		}
		if (oc_and & e->reject_mask)
			continue;
		if (!(oc_or & e->clip_mask)) {
			out_push(c, &wv[j[0]]);
			out_push(c, &wv[j[1]]);
			out_push(c, &wv[j[2]]);
			continue;
		}
		{
			struct xvert xv[3];

			for (k = 0; k < 3; k++) {
				const struct be_vertex *w = &wv[j[k]];

				xv[k].x = ax[j[k]].x; xv[k].y = ax[j[k]].y; xv[k].z = ax[j[k]].z; xv[k].w = 1.f;
				xv[k].r = c->color[0]; xv[k].g = c->color[1]; xv[k].b = c->color[2]; xv[k].a = c->color[3];
				xv[k].u = w->u; xv[k].v = w->v;
				xv[k].fog = 1.f;
				xv[k].oc = ax[j[k]].oc;
			}
			process_tri(e, &xv[0], &xv[1], &xv[2]);
		}
	}
	gl_draw_flush_out(c);
	return 1;
}

static int sp_elem_bytes(GLenum type)
{
	switch (type) {
	case GL_FLOAT:
	case GL_FIXED: return 4;
	case GL_SHORT: return 2;
	case GL_BYTE: return 1;
	default: return 0;
	}
}

static inline int sp_same_vert(int a, int b, const uint8_t *vp, int vstride, int vbytes,
				const uint8_t *tp, int tstride, int tbytes,
				const uint8_t *cp, int cstride)
{
	if (memcmp(vp + (size_t)a * vstride, vp + (size_t)b * vstride, (size_t)vbytes))
		return 0;
	if (tp && memcmp(tp + (size_t)a * tstride, tp + (size_t)b * tstride, (size_t)tbytes))
		return 0;
	if (cp && memcmp(cp + (size_t)a * cstride, cp + (size_t)b * cstride, 4))
		return 0;
	return 1;
}

uint32_t gl_sprite_draws;
#ifdef N72_HOST
int n72_host_no_sprites;
#endif

static inline int sp_is_int(float f)
{
	float r, d;

	if (!(f > -1e6f && f < 1e6f))
		return 0;
	r = (float)(int)(f + (f >= 0.f ? 0.5f : -0.5f));
	d = f - r;
	return d >= -2e-3f && d <= 2e-3f;
}

static int sp_exact_nearest(const struct be_vertex q[4], const struct gl_texture *tex)
{
	float x0 = q[0].x, y0 = q[0].y;
	float dx1 = q[1].x - x0, dy1 = q[1].y - y0;
	float dx2 = q[2].x - x0, dy2 = q[2].y - y0;
	float sw, sh, u0, v0, du1, dv1, du2, dv2, dx, dy, dux, dvx, duy, dvy;
	int swap_edges;

	if (fabsf((q[3].x - x0) - (dx1 + dx2)) > 1e-3f ||
	    fabsf((q[3].y - y0) - (dy1 + dy2)) > 1e-3f)
		return 0;
	if (fabsf(dy1) < 1e-3f && fabsf(dx2) < 1e-3f)
		swap_edges = 0;
	else if (fabsf(dx1) < 1e-3f && fabsf(dy2) < 1e-3f)
		swap_edges = 1;
	else
		return 0;

	sw = (float)tex->sw; sh = (float)tex->sh;
	u0 = q[0].u * sw; v0 = q[0].v * sh;
	du1 = q[1].u * sw - u0; dv1 = q[1].v * sh - v0;
	du2 = q[2].u * sw - u0; dv2 = q[2].v * sh - v0;
	if (fabsf((q[3].u * sw - u0) - (du1 + du2)) > 1e-3f ||
	    fabsf((q[3].v * sh - v0) - (dv1 + dv2)) > 1e-3f)
		return 0;
	if (!swap_edges) {
		dx = dx1; dux = du1; dvx = dv1;
		dy = dy2; duy = du2; dvy = dv2;
	} else {
		dx = dx2; dux = du2; dvx = dv2;
		dy = dy1; duy = du1; dvy = dv1;
	}

	if (fabsf(dvx) < 1e-3f && fabsf(duy) < 1e-3f) {
		int u_ok = (fabsf(fabsf(dux) - fabsf(dx)) < 2e-3f)
			   ? sp_is_int((dux * dx > 0.f) ? (u0 - x0) : (u0 + x0))
			   : (fabsf(dux) < 1e-3f && sp_is_int(u0 - 0.5f));
		int v_ok = (fabsf(fabsf(dvy) - fabsf(dy)) < 2e-3f)
			   ? sp_is_int((dvy * dy > 0.f) ? (v0 - y0) : (v0 + y0))
			   : (fabsf(dvy) < 1e-3f && sp_is_int(v0 - 0.5f));
		return u_ok && v_ok;
	}
	if (fabsf(dux) < 1e-3f && fabsf(dvy) < 1e-3f) {
		int v_ok = (fabsf(fabsf(dvx) - fabsf(dx)) < 2e-3f)
			   ? sp_is_int((dvx * dx > 0.f) ? (v0 - x0) : (v0 + x0))
			   : (fabsf(dvx) < 1e-3f && sp_is_int(v0 - 0.5f));
		int u_ok = (fabsf(fabsf(duy) - fabsf(dy)) < 2e-3f)
			   ? sp_is_int((duy * dy > 0.f) ? (u0 - y0) : (u0 + y0))
			   : (fabsf(duy) < 1e-3f && sp_is_int(u0 - 0.5f));
		return u_ok && v_ok;
	}
	return 0;
}

/*
 * Lean affine quad/sprite batcher: avoids division (requires w == 1) and
 * emits directly to backend->ops->draw_quad so consecutive same-state quads
 * pack into one MBX HDR_STRIP block (29 words per quad).
 */
static int sprite_quad(struct gl_context *c, GLenum mode, GLint first, GLsizei count,
		       const uint8_t *idx8, const uint16_t *idx16)
{
	static const int nxt3[3] = { 1, 2, 0 };
	static const int prv3[3] = { 2, 0, 1 };
	const struct gl_array *va = &c->va_vertex, *ta = &c->va_tex[0], *ca = &c->va_color;
	const float *m = c->mvp, *tm = NULL;
	const uint8_t *vp, *tp = NULL, *cp = NULL;
	int textured = (c->bstate.flags & BE_TEXTURE) != 0;
	int tex_affine = 0, vp_full, sc_full, vbytes, tbytes = 0, alpha_noop;
	float lim, us = 1.f, vs = 1.f, tu = 0.f, tv = 0.f, a0, a1;
	float cx0, cx1, cy0, cy1, minx, maxx, miny, maxy;
	uint32_t abgr = 0;
	int sv[4], k;
	struct be_vertex q[4];

#ifdef N72_HOST
	if (n72_host_no_sprites)
		return 0;
#endif
	if (!c->be->ops->draw_quad || !c->target || c->en_lighting || c->en_fog || c->en_clip[0] ||
	    c->n_active_tex > 1 || (c->n_active_tex == 1 && c->active_tex_map[0] != 0) ||
	    m[3] != 0.f || m[7] != 0.f || m[11] != 0.f || m[15] != 1.f ||
	    (va->size != 2 && va->size != 3) || !(vbytes = sp_elem_bytes(va->type)))
		return 0;
	sc_full = c->sc_x <= 0 && c->sc_y <= 0 &&
		  (c->sc_x + c->sc_w) * target_sx(c->target) >= (int)target_logical_w(c->target) &&
		  (c->sc_y + c->sc_h) * target_sy(c->target) >= (int)target_logical_h(c->target);
	if (c->en_scissor && !sc_full && !(c->be->ops->draw_tl && c->bstate.scissor_w > 0))
		return 0;
	vp_full = c->vp_x <= 0 && c->vp_y <= 0 &&
		  (c->vp_x + c->vp_w) * target_sx(c->target) >= (int)target_logical_w(c->target) &&
		  (c->vp_y + c->vp_h) * target_sy(c->target) >= (int)target_logical_h(c->target);
	lim = vp_full ? c->guard_band : 1.f;
	alpha_noop = (c->bstate.flags & BE_BLEND) && !(c->bstate.flags & BE_DEPTH_WRITE) &&
		     c->bstate.blend_src == 4 && (c->bstate.blend_dst == 5 || c->bstate.blend_dst == 1) &&
		     (!textured || c->bstate.tex_env == 0);
	if (ca->enabled) {
		if (ca->type != GL_UNSIGNED_BYTE || ca->size != 4 || c->shade_model != GL_SMOOTH)
			return 0;
		cp = gl_array_ptr(c, ca);
		if (!cp)
			return 0;
	} else {
		abgr = pack_abgr(c->color[0], c->color[1], c->color[2], c->color[3]);
		if (alpha_noop && (abgr >> 24) == 0)
			return 1;
	}
	if (textured) {
		us = c->bound[0]->u_scale;
		vs = c->bound[0]->v_scale;
		if (!c->tex_identity[0]) {
			tm = c->tex[0][c->tex_sp[0]];
			if (tm[3] != 0.f || tm[7] != 0.f || tm[11] != 0.f || tm[15] != 1.f)
				return 0;
			tex_affine = 1;
		}
		if (ta->enabled) {
			int eb = sp_elem_bytes(ta->type);

			if (ta->size != 2 || !eb)
				return 0;
			tbytes = 2 * eb;
			tp = gl_array_ptr(c, ta);
			if (!tp)
				return 0;
		} else {
			if (c->texcoord[0][3] != 1.f)
				return 0;
			if (tex_affine) {
				float s = c->texcoord[0][0], t = c->texcoord[0][1], r = c->texcoord[0][2];

				tu = (tm[0] * s + tm[4] * t + tm[8] * r + tm[12]) * us;
				tv = (tm[1] * s + tm[5] * t + tm[9] * r + tm[13]) * vs;
			} else {
				tu = c->texcoord[0][0] * us;
				tv = c->texcoord[0][1] * vs;
			}
		}
	}
	vp = gl_array_ptr(c, va);
	if (!vp)
		return 0;
	vbytes *= va->size;

	if (mode == GL_TRIANGLE_STRIP) {
		for (k = 0; k < 4; k++)
			sv[k] = idx8 ? idx8[k] : idx16 ? idx16[k] : first + k;
	} else if (mode == GL_TRIANGLE_FAN) {
		int i0 = idx8 ? idx8[0] : idx16 ? idx16[0] : first;

		sv[0] = idx8 ? idx8[1] : idx16 ? idx16[1] : first + 1;
		sv[1] = idx8 ? idx8[2] : idx16 ? idx16[2] : first + 2;
		sv[2] = i0;
		sv[3] = idx8 ? idx8[3] : idx16 ? idx16[3] : first + 3;
	} else if (idx8 || idx16) {
		int i0 = idx8 ? idx8[0] : idx16[0];
		int i1 = idx8 ? idx8[1] : idx16[1];
		int i2 = idx8 ? idx8[2] : idx16[2];
		int j0 = idx8 ? idx8[3] : idx16[3];
		int j1 = idx8 ? idx8[4] : idx16[4];
		int j2 = idx8 ? idx8[5] : idx16[5];

		if (i0 == j0 && i2 == j1) {
			sv[0] = i1; sv[1] = i2; sv[2] = i0; sv[3] = j2;
		} else if (i2 == j0 && i1 == j1) {
			sv[0] = i0; sv[1] = i1; sv[2] = i2; sv[3] = j2;
		} else {
			const int a[3] = { i0, i1, i2 };
			const int b[3] = { j0, j1, j2 };
			int p, r, matched = 0;

			for (p = 0; p < 3 && !matched; p++) {
				int u = a[p], v = a[nxt3[p]], w = a[prv3[p]];

				for (r = 0; r < 3; r++) {
					if ((b[r] == v && b[nxt3[r]] == u) ||
					    (!c->en_cull && b[r] == u && b[nxt3[r]] == v)) {
						sv[0] = w;
						sv[1] = u;
						sv[2] = v;
						sv[3] = b[prv3[r]];
						matched = 1;
						break;
					}
				}
			}
			if (!matched)
				return 0;
		}
	} else {
		uint8_t eq[3][3];
		int p, q, matched = 0;

		for (p = 0; p < 3; p++)
			for (q = 0; q < 3; q++)
				eq[p][q] = (uint8_t)sp_same_vert(first + p, first + 3 + q,
								 vp, va->real_stride, vbytes,
								 tp, ta->real_stride, tbytes,
								 cp, ca->real_stride);
		for (p = 0; p < 3 && !matched; p++) {
			int p1 = nxt3[p], p2 = prv3[p];

			for (q = 0; q < 3; q++) {
				int q1 = nxt3[q], q2 = prv3[q];

				if ((eq[p1][q] && eq[p][q1]) || (!c->en_cull && eq[p][q] && eq[p1][q1])) {
					sv[0] = first + p2;
					sv[1] = first + p;
					sv[2] = first + p1;
					sv[3] = first + 3 + q2;
					matched = 1;
					break;
				}
			}
		}
		if (!matched)
			return 0;
	}

	{
		int v3 = va->size == 3;
		int cz_const = m[2] == 0.f && m[6] == 0.f && (!v3 || m[10] == 0.f);
		float const_wz = 0.f;
		float sx = c->vp_sx, sy = c->vp_sy;
		float mx0 = sx * m[0], mx4 = sx * m[4], mx8 = sx * m[8], mx12 = c->vp_ox + sx * m[12];
		float my1 = sy * m[1], my5 = sy * m[5], my9 = sy * m[9], my13 = c->vp_oy + sy * m[13];
		float gx = fabsf(sx) * lim, gy = fabsf(sy) * lim;
		float glox = c->vp_ox - gx, ghix = c->vp_ox + gx;
		float gloy = c->vp_oy - gy, ghiy = c->vp_oy + gy;

		if (cz_const) {
			float cz = m[14], wz = c->vp_oz + c->vp_sz * cz;

			if (cz < -1.f || cz > 1.f)
				return 0;
			const_wz = wz < 0.f ? 0.f : wz > 1.f ? 1.f : wz;
		}
#define SP_XFORM(PX, PY, PZ) do { \
	float _x = (PX), _y = (PY), _z = (PZ), _wx, _wy, _wz; \
	_wx = v3 ? (mx0 * _x + mx4 * _y + mx8 * _z + mx12) : (mx0 * _x + mx4 * _y + mx12); \
	_wy = v3 ? (my1 * _x + my5 * _y + my9 * _z + my13) : (my1 * _x + my5 * _y + my13); \
	if (_wx < glox || _wx > ghix || _wy < gloy || _wy > ghiy) \
		return 0; \
	if (cz_const) { \
		_wz = const_wz; \
	} else { \
		float _cz = m[2] * _x + m[6] * _y + m[10] * _z + m[14]; \
		if (_cz < -1.f || _cz > 1.f) \
			return 0; \
		_wz = c->vp_oz + c->vp_sz * _cz; \
		_wz = _wz < 0.f ? 0.f : _wz > 1.f ? 1.f : _wz; \
	} \
	q[k].x = _wx; q[k].y = _wy; q[k].z = _wz; \
} while (0)
		switch (va->type) {
		case GL_FLOAT:
			for (k = 0; k < 4; k++) {
				const float *f = (const float *)(vp + (size_t)sv[k] * va->real_stride);

				SP_XFORM(f[0], f[1], v3 ? f[2] : 0.f);
			}
			break;
		case GL_FIXED:
			for (k = 0; k < 4; k++) {
				const int32_t *v = (const int32_t *)(vp + (size_t)sv[k] * va->real_stride);

				SP_XFORM(X_TO_F(v[0]), X_TO_F(v[1]), v3 ? X_TO_F(v[2]) : 0.f);
			}
			break;
		case GL_SHORT:
			for (k = 0; k < 4; k++) {
				const int16_t *v = (const int16_t *)(vp + (size_t)sv[k] * va->real_stride);

				SP_XFORM((float)v[0], (float)v[1], v3 ? (float)v[2] : 0.f);
			}
			break;
		default:
			for (k = 0; k < 4; k++) {
				const int8_t *v = (const int8_t *)(vp + (size_t)sv[k] * va->real_stride);

				SP_XFORM((float)v[0], (float)v[1], v3 ? (float)v[2] : 0.f);
			}
			break;
		}
#undef SP_XFORM
		if (cp) {
			for (k = 0; k < 4; k++) {
				const uint8_t *col = cp + (size_t)sv[k] * ca->real_stride;

				q[k].abgr = (uint32_t)col[0] | (uint32_t)col[1] << 8 |
					    (uint32_t)col[2] << 16 | (uint32_t)col[3] << 24;
			}
		} else {
			q[0].abgr = q[1].abgr = q[2].abgr = q[3].abgr = abgr;
		}
		if (tp) {
#define SP_UV(S, T) do { \
	float _s = (S), _t = (T); \
	if (tex_affine) { \
		q[k].u = (tm[0] * _s + tm[4] * _t + tm[12]) * us; \
		q[k].v = (tm[1] * _s + tm[5] * _t + tm[13]) * vs; \
	} else { \
		q[k].u = _s * us; \
		q[k].v = _t * vs; \
	} \
} while (0)
			switch (ta->type) {
			case GL_FLOAT:
				for (k = 0; k < 4; k++) {
					const float *f = (const float *)(tp + (size_t)sv[k] * ta->real_stride);

					SP_UV(f[0], f[1]);
				}
				break;
			case GL_FIXED:
				for (k = 0; k < 4; k++) {
					const int32_t *x = (const int32_t *)(tp + (size_t)sv[k] * ta->real_stride);

					SP_UV(X_TO_F(x[0]), X_TO_F(x[1]));
				}
				break;
			case GL_SHORT:
				for (k = 0; k < 4; k++) {
					const int16_t *s = (const int16_t *)(tp + (size_t)sv[k] * ta->real_stride);

					SP_UV((float)s[0], (float)s[1]);
				}
				break;
			default:
				for (k = 0; k < 4; k++) {
					const int8_t *b = (const int8_t *)(tp + (size_t)sv[k] * ta->real_stride);

					SP_UV((float)b[0], (float)b[1]);
				}
				break;
			}
#undef SP_UV
		} else {
			for (k = 0; k < 4; k++) {
				q[k].u = tu;
				q[k].v = tv;
			}
		}
	}

	if (cp && alpha_noop && (((q[0].abgr | q[1].abgr | q[2].abgr | q[3].abgr) & 0xff000000u) == 0))
		return 1;

	cx0 = 0.f; cx1 = (float)c->target->width;
	cy0 = 0.f; cy1 = (float)c->target->height;
	if (c->en_scissor) {
		int sx0 = c->sc_x, sx1 = c->sc_x + c->sc_w;
		int sy0 = c->sc_y, sy1 = c->sc_y + c->sc_h;
		int px0, py0, px1, py1;

		target_map_rect(c->target, sx0, sy0, sx1, sy1, &px0, &py0, &px1, &py1);
		if ((float)px0 > cx0) cx0 = (float)px0;
		if ((float)px1 < cx1) cx1 = (float)px1;
		if ((float)py0 > cy0) cy0 = (float)py0;
		if ((float)py1 < cy1) cy1 = (float)py1;
	}
	minx = maxx = q[0].x;
	miny = maxy = q[0].y;
	for (k = 1; k < 4; k++) {
		if (q[k].x < minx) minx = q[k].x;
		if (q[k].x > maxx) maxx = q[k].x;
		if (q[k].y < miny) miny = q[k].y;
		if (q[k].y > maxy) maxy = q[k].y;
	}
	if (cx1 <= cx0 || cy1 <= cy0 || maxx <= cx0 || minx >= cx1 || maxy <= cy0 || miny >= cy1)
		return 1;

	a0 = tri_area(&q[0], &q[1], &q[2]);
	a1 = tri_area(&q[2], &q[1], &q[3]);
	if (a0 == 0.f && a1 == 0.f)
		return 1;

	if (c->en_cull) {
		struct draw_env ce;
		int c0, c1;

		if (c->cull_face == GL_FRONT_AND_BACK) {
			gl_sprite_draws++;
			return 1;
		}
		ce.cull = (int)c->cull_face;
		ce.front_ccw = (c->front_face == GL_CCW) != c->target->y_up;
		c0 = cull_test(&ce, a0);
		c1 = cull_test(&ce, a1);
		if (c0 && c1) {
			gl_sprite_draws++;
			return 1;
		}
		if (c0 != c1)
			return 0;
	}

	{
		const struct gl_texture *tex = textured ? c->bound[0] : NULL;
		int exact_nearest = tex && tex->levels == 1 &&
				    (tex->min_filter == GL_LINEAR || tex->mag_filter == GL_LINEAR) &&
				    sp_exact_nearest(q, tex);

		c->be->ops->draw_quad(c->be, q, exact_nearest);
	}
	gl_sprite_draws++;
	return 1;
}

/*
 * A client array pointer in the first page cannot be real memory: it is a
 * buffer-object offset whose buffer went missing, or a pointer that was never
 * set. Refuse the draw (GL_INVALID_OPERATION) instead of crashing, and say
 * which array, once per array.
 */
static __attribute__((noinline)) int array_warn_bad(struct gl_context *c, const struct gl_array *a,
						    const void *p, const char *name)
{
	static unsigned warned;
	unsigned bit = (unsigned)name[0] & 31;
	unsigned mask = 1u << bit;

	if (!(__atomic_fetch_or(&warned, mask, __ATOMIC_RELAXED) & mask)) {
		fprintf(stderr, "n72-gles: draw refused: %s array at %p (pointer %p, buffer %u, "
			"array buffer bound %u)\n", name, p, a->ptr, a->buffer, c->array_buffer);
	}
	return 0;
}

static inline int array_ok(struct gl_context *c, const struct gl_array *a, const char *name)
{
	const void *p = gl_array_ptr(c, a);

	if ((uintptr_t)p >= 4096)
		return 1;
	return array_warn_bad(c, a, p, name);
}

static inline int arrays_ok(struct gl_context *c)
{
	int u;

	if (!array_ok(c, &c->va_vertex, "vertex") ||
	    (c->en_lighting && c->va_normal.enabled && !array_ok(c, &c->va_normal, "normal")) ||
	    (c->va_color.enabled && !array_ok(c, &c->va_color, "color")))
		return 0;
	for (u = 0; u < 2; u++)
		if (c->en_tex[u] && c->bound[u] && c->bound[u]->complete &&
		    c->va_tex[u].enabled && !array_ok(c, &c->va_tex[u], "texcoord"))
			return 0;
	return 1;
}

static __attribute__((noinline)) void draw_cpu(struct gl_context *c, GLenum mode, GLint first, GLsizei count,
					       const uint8_t *idx8, const uint16_t *idx16)
{
	struct draw_env e;
	int lo, hi, i;
	float psize;

	/* the CPU path: the range of vertices the draw uses */
	if (idx8) {
		lo = hi = idx8[0];
		for (i = 1; i < count; i++) {
			if (idx8[i] < lo) lo = idx8[i];
			if (idx8[i] > hi) hi = idx8[i];
		}
	} else if (idx16) {
		lo = hi = idx16[0];
		for (i = 1; i < count; i++) {
			if (idx16[i] < lo) lo = idx16[i];
			if (idx16[i] > hi) hi = idx16[i];
		}
	} else {
		lo = first;
		hi = first + count - 1;
	}
	if (ensure_cap(c, hi - lo + 1))
		GL_ERR(GL_OUT_OF_MEMORY);

	memset(&e, 0, sizeof(e));
	e.c = c;
	e.flat = c->shade_model == GL_FLAT;
	e.const_col = !c->va_color.enabled && !c->en_lighting && !c->en_fog;
	if (e.const_col)
		e.const_abgr = pack_abgr(c->color[0], c->color[1], c->color[2], c->color[3]);
	e.textured = (c->bstate.flags & BE_TEXTURE) != 0;
	e.tex1 = (c->bstate.flags & BE_TEXTURE1) != 0;
	e.two_side = c->en_lighting && c->light_two_side;
	e.fog_pass = c->en_fog && e.textured;
	e.cull = c->en_cull ? (int)c->cull_face : 0;
	/* the software cull test assumes the y-down flip; a y-up FBO target
	 * mirrors the winding back */
	e.front_ccw = (c->front_face == GL_CCW) != (c->target && c->target->y_up);
	e.fog_out = c->out + OUT_CAP;
	setup_planes(&e);
	if (mode == GL_TRIANGLES && fast_tris(&e, first, count, idx8, idx16, lo, hi))
		return;
	transform_range(&e, lo, hi);

#define V(k) (&c->xv[(idx8 ? idx8[k] : idx16 ? idx16[k] : (first + (k))) - lo])
	switch (mode) {
	case GL_POINTS:
		psize = c->point_size;
		for (i = 0; i < count; i++) {
			if (c->va_pointsize.enabled) {
				const uint8_t *p = gl_array_ptr(c, &c->va_pointsize);
				int k = idx8 ? idx8[i] : idx16 ? idx16[i] : first + i;

				if (p) {
					p += (size_t)k * c->va_pointsize.real_stride;
					psize = c->va_pointsize.type == GL_FIXED ? X_TO_F(*(const int32_t *)p)
										 : *(const float *)p;
				}
			}
			process_point(&e, V(i), clampf(psize, c->point_size_min > 1.f ? c->point_size_min : 1.f,
						       c->point_size_max));
		}
		break;
	case GL_LINES:
		for (i = 0; i + 1 < count; i += 2)
			process_line(&e, V(i), V(i + 1));
		break;
	case GL_LINE_LOOP:
		for (i = 0; i + 1 < count; i++)
			process_line(&e, V(i), V(i + 1));
		if (count > 1)
			process_line(&e, V(count - 1), V(0));
		break;
	case GL_LINE_STRIP:
		for (i = 0; i + 1 < count; i++)
			process_line(&e, V(i), V(i + 1));
		break;
	case GL_TRIANGLES:
		for (i = 0; i + 2 < count; i += 3)
			process_tri(&e, V(i), V(i + 1), V(i + 2));
		break;
	case GL_TRIANGLE_STRIP:
		for (i = 0; i + 2 < count; i++) {
			if (i & 1)
				process_tri(&e, V(i + 1), V(i), V(i + 2));
			else
				process_tri(&e, V(i), V(i + 1), V(i + 2));
		}
		break;
	case GL_TRIANGLE_FAN:
		for (i = 1; i + 1 < count; i++)
			process_tri(&e, V(0), V(i), V(i + 1));
		break;
	}
#undef V
	gl_draw_flush_out(c);
	fog_pass_flush(&e);
}

static void draw(struct gl_context *c, GLenum mode, GLint first, GLsizei count,
		 int indexed, const void *indices, GLenum itype)
{
	const uint8_t *idx8 = NULL;
	const uint16_t *idx16 = NULL;

	if (mode > GL_TRIANGLE_FAN)
		GL_ERR(GL_INVALID_ENUM);
	if (count < 0 || first < 0)
		GL_ERR(GL_INVALID_VALUE);
	if (indexed && itype != GL_UNSIGNED_BYTE && itype != GL_UNSIGNED_SHORT)
		GL_ERR(GL_INVALID_ENUM);
	if (!c->va_vertex.enabled || count == 0 || !c->target)
		return;
	if (indexed && !indices && !c->element_buffer)
		return;
	if (!arrays_ok(c))
		GL_ERR(GL_INVALID_OPERATION);
	if (!c->frame_open && gl_begin_frame(c))
		return;

	if (indexed) {
		if (c->element_buffer) {
			struct gl_buffer *b = gl_buffer_lookup(c, c->element_buffer);

			if (!b || !b->data)
				return;
			indices = (const uint8_t *)b->data + (uintptr_t)indices;
		}
		if (itype == GL_UNSIGNED_BYTE)
			idx8 = indices;
		else
			idx16 = indices;
	}

	if (c->mv_dirty || c->proj_dirty || c->mvp_rot != (c->target ? c->target->rot : 0) ||
	    c->tex_identity[0] < 0 || c->tex_identity[1] < 0)
		gl_update_matrices(c);
	if ((c->en_tex[0] && (!c->bound[0] || c->bound[0]->dirty)) ||
	    (c->en_tex[1] && (!c->bound[1] || c->bound[1]->dirty)))
		gl_tex_units_prepare(c);
	if (c->state_dirty) {
		if (c->state_dirty == 1 && c->en_blend == c->bstate_en_blend &&
		    c->en_tex[0] == c->bstate_en_tex0 && c->en_tex[1] == c->bstate_en_tex1)
			c->state_dirty = 0;
		else
			gl_update_bstate(c);
	}
	if (c->scissor_empty)
		return;
#ifdef N72_GLES_DEBUG
	if (state_stats < 0)
		state_stats = getenv("N72_GLES_STATE_STATS") != NULL;
	if (state_stats)
		gl_state_stats(c, count);
#endif
	/* the backend holds this state already unless it or the state changed since it was sent */
	if (c->bstate_sent_be != c->be || c->bstate_sent_gen != c->bstate_gen || c->bstate_sent_epoch != c->be->state_epoch) {
		c->be->ops->state(c->be, &c->bstate);
		c->bstate_sent_be = c->be;
		c->bstate_sent_gen = c->bstate_gen;
		c->bstate_sent_epoch = c->be->state_epoch;
	}
	/* lean affine quad/sprite batcher: packs same-state sprites directly into HDR_STRIP blocks */
	if (((mode == GL_TRIANGLES && count == 6) ||
	     ((mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN) && count == 4)) &&
	    c->mvp[15] == 1.f && c->mvp[11] == 0.f && c->mvp[3] == 0.f && c->mvp[7] == 0.f &&
	    sprite_quad(c, mode, first, count, idx8, idx16))
		return;
	/* hardware transform & lighting, when the backend has it and the state allows */
	if (gl_vgp_draw(c, mode, first, count, idx8, idx16))
		return;

	draw_cpu(c, mode, first, count, idx8, idx16);
}

GL_API void GL_APIENTRY glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
	draw(gl_cur_int, mode, first, count, 0, NULL, 0);
}

GL_API void GL_APIENTRY glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
	draw(gl_cur_int, mode, 0, count, 1, indices, type);
}

/* GL_OES_draw_texture */
static void draw_tex(GLfloat x, GLfloat y, GLfloat z, GLfloat w, GLfloat h)
{
	struct gl_context *c = gl_cur_int;
	int sx = target_sx(c->target), sy = target_sy(c->target);
	float gx0 = x * (float)sx, gx1 = (x + w) * (float)sx;
	float gy0 = y * (float)sy, gy1 = (y + h) * (float)sy;
	float u0 = 0.f, u1 = 0.f, v0 = 0.f, v1 = 0.f, zw, th;
	float s0 = 0.f, s1 = 0.f, t0 = 0.f, t1 = 0.f;
	uint32_t abgr;
	struct be_vertex q[4];
	int exact = 0;

	if (w <= 0.f || h <= 0.f)
		GL_ERR(GL_INVALID_VALUE);
	if (!c->target)
		return;
	if (!c->frame_open && gl_begin_frame(c))
		return;
	if ((c->en_tex[0] && (!c->bound[0] || c->bound[0]->dirty)) ||
	    (c->en_tex[1] && (!c->bound[1] || c->bound[1]->dirty)))
		gl_tex_units_prepare(c);
	if (c->state_dirty) {
		if (c->state_dirty == 1 && c->en_blend == c->bstate_en_blend &&
		    c->en_tex[0] == c->bstate_en_tex0 && c->en_tex[1] == c->bstate_en_tex1)
			c->state_dirty = 0;
		else
			gl_update_bstate(c);
	}
	if (c->scissor_empty)
		return;
	if (c->bstate_sent_be != c->be || c->bstate_sent_gen != c->bstate_gen || c->bstate_sent_epoch != c->be->state_epoch) {
		c->be->ops->state(c->be, &c->bstate);
		c->bstate_sent_be = c->be;
		c->bstate_sent_gen = c->bstate_gen;
		c->bstate_sent_epoch = c->be->state_epoch;
	}
	if ((c->bstate.flags & BE_TEXTURE) && c->bstate.tex && c->bstate.tex->w > 0 && c->bstate.tex->h > 0) {
		const struct gl_texture *tex = c->bstate.tex;

		u0 = (float)tex->crop_rect[0] / (float)tex->w * tex->u_scale;
		u1 = (float)(tex->crop_rect[0] + tex->crop_rect[2]) / (float)tex->w * tex->u_scale;
		v0 = (float)tex->crop_rect[1] / (float)tex->h * tex->v_scale;
		v1 = (float)(tex->crop_rect[1] + tex->crop_rect[3]) / (float)tex->h * tex->v_scale;
	}
	if ((c->bstate.flags & BE_TEXTURE1) && c->bstate.tex1 && c->bstate.tex1->w > 0 && c->bstate.tex1->h > 0) {
		const struct gl_texture *tex1 = c->bstate.tex1;

		s0 = (float)tex1->crop_rect[0] / (float)tex1->w * tex1->u_scale;
		s1 = (float)(tex1->crop_rect[0] + tex1->crop_rect[2]) / (float)tex1->w * tex1->u_scale;
		t0 = (float)tex1->crop_rect[1] / (float)tex1->h * tex1->v_scale;
		t1 = (float)(tex1->crop_rect[1] + tex1->crop_rect[3]) / (float)tex1->h * tex1->v_scale;
	}
	/* clip against target bounds [0, width] x [0, height] (and scissor when CPU-clipped) */
	{
		float cx0 = 0.f, cy0 = 0.f, cx1 = (float)target_logical_w(c->target), cy1 = (float)target_logical_h(c->target);
		float dw = gx1 - gx0, dh = gy1 - gy0, du = u1 - u0, dv = v1 - v0, ds = s1 - s0, dt = t1 - t0;

		if (c->en_scissor && !gl_hw_scissor(c)) {
			if (c->sc_x * sx > cx0) cx0 = (float)(c->sc_x * sx);
			if (c->sc_y * sy > cy0) cy0 = (float)(c->sc_y * sy);
			if ((c->sc_x + c->sc_w) * sx < cx1) cx1 = (float)((c->sc_x + c->sc_w) * sx);
			if ((c->sc_y + c->sc_h) * sy < cy1) cy1 = (float)((c->sc_y + c->sc_h) * sy);
		}
		if (cx1 <= cx0 || cy1 <= cy0 || gx1 <= cx0 || gx0 >= cx1 || gy1 <= cy0 || gy0 >= cy1)
			return;
		if (gx0 < cx0) { float r = (cx0 - gx0) / dw; u0 += du * r; s0 += ds * r; gx0 = cx0; }
		if (gx1 > cx1) { float r = (gx1 - cx1) / dw; u1 -= du * r; s1 -= ds * r; gx1 = cx1; }
		if (gy0 < cy0) { float r = (cy0 - gy0) / dh; v0 += dv * r; t0 += dt * r; gy0 = cy0; }
		if (gy1 > cy1) { float r = (gy1 - cy1) / dh; v1 -= dv * r; t1 -= dt * r; gy1 = cy1; }
	}
	zw = c->depth_near + clampf(z, 0.f, 1.f) * (c->depth_far - c->depth_near);
	zw = clampf(zw, 0.f, 1.f);
	abgr = pack_abgr(c->color[0], c->color[1], c->color[2], c->color[3]);
	th = (float)c->target->height;
	{
		float tw = (float)c->target->width;
		uint8_t rot = c->target->rot;
		int y_up = c->target->y_up;
		struct be_vertex c00, c10, c01, c11;

#define DT_VERT(dst, lx, ly, U, V, S, T) do { \
	float _px, _py; \
	if (rot == 1) { _px = (ly); _py = (lx); } \
	else if (rot == 2) { _px = tw - (lx); _py = (ly); } \
	else if (rot == 3) { _px = tw - (ly); _py = th - (lx); } \
	else { _px = (lx); _py = y_up ? (ly) : th - (ly); } \
	(dst) = (struct be_vertex){ _px, _py, zw, abgr, (U), (V), (S), (T) }; \
} while (0)
		DT_VERT(c00, gx0, gy0, u0, v0, s0, t0);
		DT_VERT(c10, gx1, gy0, u1, v0, s1, t0);
		DT_VERT(c01, gx0, gy1, u0, v1, s0, t1);
		DT_VERT(c11, gx1, gy1, u1, v1, s1, t1);
#undef DT_VERT
		if (y_up) {
			q[0] = c00; q[1] = c10; q[2] = c01; q[3] = c11;
		} else {
			/* y down (rot preserves det +1): top row first, bottom row second */
			q[0] = c01; q[1] = c11; q[2] = c00; q[3] = c10;
		}
	}
	if ((c->bstate.flags & BE_TEXTURE) && !(c->bstate.flags & BE_TEXTURE1) &&
	    c->bstate.tex && c->bstate.tex->levels == 1 &&
	    (c->bstate.tex->min_filter == GL_LINEAR || c->bstate.tex->mag_filter == GL_LINEAR))
		exact = sp_exact_nearest(q, c->bstate.tex);
	gl_draw_flush_out(c);
	if (c->be->ops->draw_quad) {
		c->be->ops->draw_quad(c->be, q, exact);
	} else {
		struct be_vertex tri[6] = { q[0], q[1], q[2], q[2], q[1], q[3] };

		c->be->ops->draw(c->be, BE_TRIANGLES, tri, 6, 0.f);
	}
}

GL_API void GL_APIENTRY glDrawTexsOES(GLshort x, GLshort y, GLshort z, GLshort width, GLshort height)
{
	draw_tex((GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)width, (GLfloat)height);
}
GL_API void GL_APIENTRY glDrawTexiOES(GLint x, GLint y, GLint z, GLint width, GLint height)
{
	draw_tex((GLfloat)x, (GLfloat)y, (GLfloat)z, (GLfloat)width, (GLfloat)height);
}
GL_API void GL_APIENTRY glDrawTexxOES(GLfixed x, GLfixed y, GLfixed z, GLfixed width, GLfixed height)
{
	draw_tex(X_TO_F(x), X_TO_F(y), X_TO_F(z), X_TO_F(width), X_TO_F(height));
}
GL_API void GL_APIENTRY glDrawTexfOES(GLfloat x, GLfloat y, GLfloat z, GLfloat width, GLfloat height)
{
	draw_tex(x, y, z, width, height);
}
GL_API void GL_APIENTRY glDrawTexsvOES(const GLshort *coords)
{
	draw_tex((GLfloat)coords[0], (GLfloat)coords[1], (GLfloat)coords[2], (GLfloat)coords[3], (GLfloat)coords[4]);
}
GL_API void GL_APIENTRY glDrawTexivOES(const GLint *coords)
{
	draw_tex((GLfloat)coords[0], (GLfloat)coords[1], (GLfloat)coords[2], (GLfloat)coords[3], (GLfloat)coords[4]);
}
GL_API void GL_APIENTRY glDrawTexxvOES(const GLfixed *coords)
{
	draw_tex(X_TO_F(coords[0]), X_TO_F(coords[1]), X_TO_F(coords[2]), X_TO_F(coords[3]), X_TO_F(coords[4]));
}
GL_API void GL_APIENTRY glDrawTexfvOES(const GLfloat *coords)
{
	draw_tex(coords[0], coords[1], coords[2], coords[3], coords[4]);
}
