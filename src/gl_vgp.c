/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: hardware transform & lighting front end.
 *
 * Decides whether a draw call can go to the backend's draw_tl (the MBX's
 * vertex processor: transform, clipping, culling, directional lights, one
 * texture coordinate set) and collects what it needs: the client arrays as
 * they are, the matrices and the light constants. Everything else keeps the
 * CPU path in gl_draw.c.
 *
 * Goes to the hardware: triangles, strips and fans; smooth shading (or one
 * colour); positions as float / fixed / short; float, fixed or short normals;
 * ubyte, float or fixed colours; float / fixed / short texture coordinates
 * with an affine texture matrix; lighting with directional lights (ambient,
 * diffuse, specular with the viewer at infinity), colour material, normalize
 * and rescale; back-face culling; depth range; a viewport covering the
 * target. Stays on the CPU: fog, the user clip plane, scissor without the
 * hardware scissor, flat shading with varying colours, positional and spot
 * lights, byte arrays, projective texture coordinates, points and lines.
 */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_context.h"

enum {
	R_DRAWN, R_PRIM, R_FOG, R_CLIP_PLANE, R_SCISSOR, R_FLAT, R_TWO_SIDE, R_VIEWPORT, R_POS_TYPE, R_TEX_PROJ, R_TEX_TYPE,
	R_COL_TYPE, R_NRM_TYPE, R_LOCAL_LIGHT, R_SHININESS, R_BACKEND, R_COUNT
};
#ifdef N72_GLES_DEBUG
/*
 * N72_GLES_VGP_STATS=1: every 20000 draws and at exit, print draw and vertex counts
 * routed to hardware T&L vs kept on the CPU.
 */
static const char *const reason_name[R_COUNT] = {
	"hardware T&L", "points or lines", "fog", "user clip plane", "scissor (without hardware scissor)",
	"flat shading", "two-sided lighting", "viewport smaller than the target", "position array type", "projective texture coordinates",
	"texture coordinate array type", "colour array type", "normal array type", "positional or spot light",
	"specular with shininess 0", "backend (no room in the scene, blend mode)",
};
static struct { unsigned long draws, verts; } vgp_stat[R_COUNT];
static int vgp_stats = -1;
/*
 * Small hardware T&L draws (sprites: at most six vertices) and how many of them
 * could join the previous draw in one batch.
 */
static unsigned long vgp_small, vgp_small_joins, vgp_small_affine;
/* textured T&L draws, and those whose texture asks for a mipmap minification filter */
static unsigned long vgp_textured, vgp_mip_asked;

static void vgp_small_count(const struct gl_context *c, const struct be_tl *tl)
{
	static struct be_state prev_state;
	static struct be_tl prev;
	static int have;
	const float *m = tl->mvp;
	int join;

	if (tl->count > 6) {
		have = 0;
		return;
	}
	join = have && !(tl->flags & BE_TL_LIT) && tl->flags == prev.flags && tl->mode == prev.mode &&
	       !memcmp(&c->bstate, &prev_state, sizeof(prev_state)) &&
	       tl->pos.type == prev.pos.type && tl->pos.stride == prev.pos.stride &&
	       tl->tex.type == prev.tex.type && tl->tex.stride == prev.tex.stride &&
	       !tl->col.ptr && !prev.col.ptr && !memcmp(tl->color, prev.color, sizeof(tl->color)) &&
	       !memcmp(tl->vp, prev.vp, sizeof(tl->vp)) &&
	       ((tl->flags & BE_TL_TEX_PLAIN) || !memcmp(tl->tex_rows, prev.tex_rows, sizeof(tl->tex_rows)));
	vgp_small++;
	vgp_small_joins += (unsigned long)join;
	vgp_small_affine += (unsigned long)(m[3] == 0.f && m[7] == 0.f && m[11] == 0.f && m[15] == 1.f);
	prev_state = c->bstate;
	prev = *tl;
	have = 1;
}

static void vgp_stats_print(void)
{
	unsigned long draws = 0, verts = 0;
	int i;

	for (i = 0; i < R_COUNT; i++) {
		draws += vgp_stat[i].draws;
		verts += vgp_stat[i].verts;
	}
	if (!draws)
		return;
	fprintf(stderr, "n72-gles VGP: %lu draws, %lu vertices\n", draws, verts);
	if (vgp_small)
		fprintf(stderr, "  small T&L draws (<= 6 vertices): %lu, %lu of them could join the one before "
			"(all the same but the matrix), %lu with an affine matrix\n", vgp_small, vgp_small_joins,
			vgp_small_affine);
	if (vgp_textured)
		fprintf(stderr, "  textured T&L draws: %lu, %lu of them with a mipmap minification filter\n",
			vgp_textured, vgp_mip_asked);
	for (i = 0; i < R_COUNT; i++)
		if (vgp_stat[i].draws)
			fprintf(stderr, "  %8lu draws %9lu vertices (%5.1f%%)  %s%s\n", vgp_stat[i].draws, vgp_stat[i].verts,
				100.0 * (double)vgp_stat[i].verts / (double)(verts ? verts : 1), i ? "CPU: " : "", reason_name[i]);
}

static __attribute__((noinline)) int vgp_count_slow(int reason, int count, int ret)
{
	if (vgp_stats < 0) {
		vgp_stats = getenv("N72_GLES_VGP_STATS") != NULL;
		if (vgp_stats)
			atexit(vgp_stats_print);
	}
	if (vgp_stats) {
		static unsigned long n;

		vgp_stat[reason].draws++;
		vgp_stat[reason].verts += (unsigned long)count;
		if (++n % 20000 == 0) {		/* also while running: apps are often killed */
			vgp_stats_print();
			memset(vgp_stat, 0, sizeof(vgp_stat));
			vgp_small = vgp_small_joins = vgp_small_affine = 0;
			vgp_textured = vgp_mip_asked = 0;
		}
	}
	return ret;
}

static inline int vgp_count(int reason, int count, int ret)
{
	return vgp_stats ? vgp_count_slow(reason, count, ret) : ret;
}
#else
static inline int vgp_count(int reason, int count, int ret)
{
	(void)reason; (void)count;
	return ret;
}
#endif
#define CPU(reason) return vgp_count(reason, count, 0)

static inline int attr(struct be_tl_attr *a, struct gl_context *c, const struct gl_array *arr, int w_one)
{
	const uint8_t *p = gl_array_ptr(c, arr);
	int n = arr->size;

	if (!p)
		return -1;
	a->ptr = p;
	a->stride = arr->real_stride;
	a->fill = 0;
	switch (arr->type) {
	case GL_FLOAT:
		a->type = (uint8_t)n; a->bytes = (uint8_t)(4 * n);
		break;
	case GL_FIXED:
		a->type = (uint8_t)(8 + n); a->bytes = (uint8_t)(4 * n);
		break;
	case GL_SHORT:
		if (n < 2)
			return -1;
		a->type = n == 2 ? 7 : 8; a->bytes = (uint8_t)(2 * n);
		if (n == 3 && w_one)
			a->fill = 0x00010000;	/* the missing fourth short: w (q) = 1 */
		break;
	default:
		return -1;
	}
	a->words = (uint8_t)((a->bytes + 3) / 4);
	return 0;
}

static __attribute__((noinline)) int gl_vgp_lit(struct gl_context *c, struct be_tl *tl,
						const struct gl_array *ca, const struct gl_array *na, int count)
{
	const float *ma = c->mat.ambient, *md = c->mat.diffuse, *m3 = (gl_mv_derived(c), c->mv_inv3);
	float amb[3], spec_any = 0.f, s = 1.f, bias = 0.f;
	int cm = c->en_color_material && ca->enabled, i;

	if (c->en_color_material && !ca->enabled)
		ma = md = c->color;	/* the current colour is the material */
	if (na->enabled) {
		const uint8_t *p = gl_array_ptr(c, na);

		if (!p)
			return vgp_count(R_NRM_TYPE, count, -1);
		tl->nrm.ptr = p; tl->nrm.stride = na->real_stride; tl->nrm.bytes = 12; tl->nrm.words = 3; tl->nrm.fill = 0;
		switch (na->type) {
		case GL_FLOAT: tl->nrm.type = 3; break;
		case GL_FIXED: tl->nrm.type = 11; break;
		case GL_SHORT:
			/*
			 * Normalized signed 16-bit to [-1, 1] via (2 * n + 1) / 65535: the scale and
			 * bias go into the normal matrix, and the fourth short in the input register
			 * is padded to 1.
			 */
			tl->nrm.type = 8; tl->nrm.bytes = 6; tl->nrm.words = 2; tl->nrm.fill = 0x00010000;
			s = 2.f / 65535.f; bias = 0.5f;
			break;
		default: return vgp_count(R_NRM_TYPE, count, -1);
		}
	} else {
		tl->nrm.ptr = (const uint8_t *)c->normal;
		tl->nrm.stride = 0; tl->nrm.type = 3; tl->nrm.bytes = 12; tl->nrm.words = 3; tl->nrm.fill = 0;
	}
	if (c->en_normalize)
		tl->flags |= BE_TL_NORMALIZE;
	else if (c->en_rescale)
		s *= c->mv_scale;
	for (i = 0; i < 3; i++) {
		tl->nmat[i * 4] = m3[i * 3] * s; tl->nmat[i * 4 + 1] = m3[i * 3 + 1] * s;
		tl->nmat[i * 4 + 2] = m3[i * 3 + 2] * s;
		tl->nmat[i * 4 + 3] = (tl->nmat[i * 4] + tl->nmat[i * 4 + 1] + tl->nmat[i * 4 + 2]) * bias;
	}
	amb[0] = c->light_model_ambient[0]; amb[1] = c->light_model_ambient[1]; amb[2] = c->light_model_ambient[2];
	for (i = 0; i < GLES_MAX_LIGHTS; i++) {
		const struct gl_light *l = &c->light[i];
		struct be_tl_light *o;
		float hx, hy, hz, hl;
		int k;

		if (!c->light_on[i])
			continue;
		if (l->position[3] != 0.f)
			return vgp_count(R_LOCAL_LIGHT, count, -1);
		o = &tl->light[tl->nlights++];
		o->dir[3] = o->half[3] = o->diffuse[3] = o->specular[3] = 0.f;
		o->dir[0] = l->position[0]; o->dir[1] = l->position[1]; o->dir[2] = l->position[2];
		hx = o->dir[0]; hy = o->dir[1]; hz = o->dir[2] + 1.f;
		hl = sqrtf(hx * hx + hy * hy + hz * hz);
		hl = hl > 0.f ? 1.f / hl : 0.f;
		o->half[0] = hx * hl; o->half[1] = hy * hl; o->half[2] = hz * hl;
		for (k = 0; k < 3; k++) {
			amb[k] += l->ambient[k];
			o->diffuse[k] = cm ? l->diffuse[k] : md[k] * l->diffuse[k];
			o->specular[k] = c->mat.specular[k] * l->specular[k];
			spec_any += fabsf(o->specular[k]);
		}
	}
	if (spec_any != 0.f) {
		if (c->mat.shininess <= 0.f)
			return vgp_count(R_SHININESS, count, -1);	/* pow(0, 0): keep the CPU's answer */
		tl->flags |= BE_TL_SPECULAR;
		tl->shininess = c->mat.shininess;
	}
	if (cm) {
		tl->base[0] = amb[0]; tl->base[1] = amb[1]; tl->base[2] = amb[2]; tl->base[3] = 1.f;
		tl->emission[0] = c->mat.emission[0]; tl->emission[1] = c->mat.emission[1];
		tl->emission[2] = c->mat.emission[2]; tl->emission[3] = 0.f;
		tl->flags |= BE_TL_COLOR_MATERIAL;
	} else {
		tl->base[0] = c->mat.emission[0] + ma[0] * amb[0];
		tl->base[1] = c->mat.emission[1] + ma[1] * amb[1];
		tl->base[2] = c->mat.emission[2] + ma[2] * amb[2];
		tl->base[3] = md[3];
	}
	tl->flags |= BE_TL_LIT;
	return 0;
}

int gl_vgp_draw(struct gl_context *c, GLenum mode, GLint first, GLsizei count,
		const uint8_t *idx8, const uint16_t *idx16)
{
	struct be_tl *tl = &c->tl;
	const struct gl_array *ca = &c->va_color, *na = &c->va_normal;
	int textured = (c->bstate.flags & BE_TEXTURE) != 0, textured1 = (c->bstate.flags & BE_TEXTURE1) != 0;
	int lit = c->en_lighting;
	int is_point = mode == GL_POINTS;
	int is_line = mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP;
	int is_tri = mode == GL_TRIANGLES || mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN;
	const float *mv = c->mv[c->mv_sp];

	if (!c->opt_vgp || !c->be->ops->draw_tl || !c->target)
		return 0;
	if (!is_tri && !is_line && !is_point)
		CPU(R_PRIM);
	if (is_point && (c->en_point_sprite || c->va_pointsize.enabled ||
			 c->point_att[0] != 1.f || c->point_att[1] != 0.f || c->point_att[2] != 0.f))
		CPU(R_PRIM);
	if (c->en_fog && (mv[3] != 0.f || mv[7] != 0.f || mv[11] != 0.f || mv[15] != 1.f))
		CPU(R_FOG);
	if (gl_scissor_clips(c) && !gl_hw_scissor(c))
		CPU(R_SCISSOR);
	if (c->shade_model != GL_SMOOTH && (lit || ca->enabled))
		CPU(R_FLAT);
	if (lit && c->light_two_side)
		CPU(R_TWO_SIDE);
	/* the hardware clips to the target, GL to the viewport (viewport scissor mask handles smaller viewports) */
	if (!gl_vp_scissor(c) && (c->vp_x > 0 || c->vp_y > 0 ||
				   (c->vp_x + c->vp_w) * target_sx(c->target) < (int)target_logical_w(c->target) ||
				   (c->vp_y + c->vp_h) * target_sy(c->target) < (int)target_logical_h(c->target)))
		CPU(R_VIEWPORT);
	if (is_tri && c->en_cull && c->cull_face == GL_FRONT_AND_BACK)
		return 1;	/* nothing to draw */

	tl->flags = 0;
	tl->nlights = 0;
	tl->col.ptr = NULL;
	if (attr(&tl->pos, c, &c->va_vertex, 1))
		CPU(R_POS_TYPE);
	tl->mvp = c->mvp;
	tl->vp[0] = c->vp_ox; tl->vp[1] = c->vp_sx; tl->vp[2] = c->vp_oy; tl->vp[3] = c->vp_sy;
	tl->vp[4] = c->vp_oz; tl->vp[5] = c->vp_sz;
	tl->mode = mode; tl->first = first; tl->count = count; tl->idx8 = idx8; tl->idx16 = idx16;
	if (is_point)
		tl->prim_size = clampf(c->point_size, c->point_size_min > 1.f ? c->point_size_min : 1.f,
				       c->point_size_max) * (float)target_sx(c->target);
	else if (is_line)
		tl->prim_size = c->line_width * (float)target_sx(c->target);
	else
		tl->prim_size = 0.f;

	if (c->en_clip[0]) {
		int j;

		for (j = 0; j < 4; j++)
			tl->clip_plane0[j] = c->clip_plane[0][0] * mv[j * 4 + 0] +
					     c->clip_plane[0][1] * mv[j * 4 + 1] +
					     c->clip_plane[0][2] * mv[j * 4 + 2] +
					     c->clip_plane[0][3] * mv[j * 4 + 3];
		tl->flags |= BE_TL_CLIP0;
	}
	if (c->en_fog) {
		tl->mv_z[0] = mv[2]; tl->mv_z[1] = mv[6]; tl->mv_z[2] = mv[10]; tl->mv_z[3] = mv[14];
		if (c->fog_end != c->fog_start) {
			float inv = 1.f / (c->fog_end - c->fog_start);

			tl->fog_params[0] = c->fog_end * inv;
			tl->fog_params[1] = -inv;
		} else {
			tl->fog_params[0] = 1.f;
			tl->fog_params[1] = 0.f;
		}
		tl->fog_params[2] = c->fog_density * 1.4426950408889634f;
		tl->fog_params[3] = c->fog_density * 1.2011224087864498f;
		tl->fog_color = (pack_abgr(c->fog_color[0], c->fog_color[1], c->fog_color[2], 1.f) & 0x00ffffffu) |
				0x80000000u;
		tl->flags |= c->fog_mode == GL_LINEAR ? BE_TL_FOG_LINEAR :
			     c->fog_mode == GL_EXP2 ? BE_TL_FOG_EXP2 : BE_TL_FOG_EXP;
	}

	if (is_tri && c->en_cull) {
		/* as gl_update_bstate: GL front = CCW in GL window space = CW in a y-down target */
		int y_up = c->target->y_up;
		int front_is_cw = (c->front_face == GL_CCW) != y_up;
		int cull_cw = c->cull_face == GL_FRONT ? front_is_cw : !front_is_cw;

		tl->flags |= cull_cw ? BE_TL_CULL_CW : BE_TL_CULL_CCW;
	}

	if (textured) {
		int u0 = c->active_tex_map[0];
		const struct gl_array *ta0 = &c->va_tex[u0];
		float us = c->bound[u0]->u_scale, vs = c->bound[u0]->v_scale;

		if (c->tex_identity[u0] && us == 1.f && vs == 1.f) {
			tl->flags |= BE_TL_TEX_PLAIN;
		} else {
			const float *m = c->tex[u0][c->tex_sp[u0]];

			if (m[3] != 0.f || m[7] != 0.f || m[11] != 0.f || m[15] != 1.f)
				CPU(R_TEX_PROJ);
			tl->tex_rows[0] = m[0] * us; tl->tex_rows[1] = m[4] * us; tl->tex_rows[2] = m[8] * us; tl->tex_rows[3] = m[12] * us;
			tl->tex_rows[4] = m[1] * vs; tl->tex_rows[5] = m[5] * vs; tl->tex_rows[6] = m[9] * vs; tl->tex_rows[7] = m[13] * vs;
		}
		if (ta0->enabled) {
			if (ta0->size > 3)
				CPU(R_TEX_PROJ);
			if (attr(&tl->tex, c, ta0, 1))
				CPU(R_TEX_TYPE);
		} else {
			if (c->texcoord[u0][3] != 1.f)
				CPU(R_TEX_PROJ);
			tl->tex.ptr = (const uint8_t *)c->texcoord[u0];
			tl->tex.stride = 0; tl->tex.type = 3; tl->tex.bytes = 12; tl->tex.words = 3; tl->tex.fill = 0;
		}
		tl->flags |= BE_TL_TEX;
		if (textured1) {
			int u1 = c->active_tex_map[1];
			const struct gl_array *ta1 = &c->va_tex[u1];
			float us1 = c->bound[u1]->u_scale, vs1 = c->bound[u1]->v_scale;

			if (c->tex_identity[u1] && us1 == 1.f && vs1 == 1.f) {
				tl->flags |= BE_TL_TEX1_PLAIN;
			} else {
				const float *m = c->tex[u1][c->tex_sp[u1]];

				if (m[3] != 0.f || m[7] != 0.f || m[11] != 0.f || m[15] != 1.f)
					CPU(R_TEX_PROJ);
				tl->tex1_rows[0] = m[0] * us1; tl->tex1_rows[1] = m[4] * us1; tl->tex1_rows[2] = m[8] * us1; tl->tex1_rows[3] = m[12] * us1;
				tl->tex1_rows[4] = m[1] * vs1; tl->tex1_rows[5] = m[5] * vs1; tl->tex1_rows[6] = m[9] * vs1; tl->tex1_rows[7] = m[13] * vs1;
			}
			if (ta1->enabled) {
				if (ta1->size > 3)
					CPU(R_TEX_PROJ);
				if (attr(&tl->tex1, c, ta1, 1))
					CPU(R_TEX_TYPE);
			} else {
				if (c->texcoord[u1][3] != 1.f)
					CPU(R_TEX_PROJ);
				tl->tex1.ptr = (const uint8_t *)c->texcoord[u1];
				tl->tex1.stride = 0; tl->tex1.type = 3; tl->tex1.bytes = 12; tl->tex1.words = 3; tl->tex1.fill = 0;
			}
			tl->flags |= BE_TL_TEX1;
		}
	}

	if (ca->enabled && (!lit || c->en_color_material)) {
		const uint8_t *p = gl_array_ptr(c, ca);

		if (!p || ca->size != 4)
			CPU(R_COL_TYPE);
		tl->col.ptr = p; tl->col.stride = ca->real_stride; tl->col.bytes = 16; tl->col.words = 4; tl->col.fill = 0;
		switch (ca->type) {
		case GL_UNSIGNED_BYTE: tl->col.type = 5; tl->col.bytes = 4; tl->col.words = 1; break;
		case GL_FLOAT: tl->col.type = 4; break;
		case GL_FIXED: tl->col.type = 12; break;
		default: CPU(R_COL_TYPE);
		}
	}

	if (!lit) {
		if (!tl->col.ptr) {
			tl->color[0] = c->color[0]; tl->color[1] = c->color[1];
			tl->color[2] = c->color[2]; tl->color[3] = c->color[3];
		}
	} else if (gl_vgp_lit(c, tl, ca, na, count)) {
		return 0;
	}
	if (c->be->ops->draw_tl(c->be, tl))
		CPU(R_BACKEND);
#ifdef N72_GLES_DEBUG
	if (vgp_stats > 0) {
		vgp_small_count(c, tl);
		if (textured && c->bound[0]) {
			GLenum f = c->bound[0]->min_filter;

			vgp_textured++;
			vgp_mip_asked += (unsigned long)(f != GL_NEAREST && f != GL_LINEAR);
		}
	}
#endif
	return vgp_count(R_DRAWN, count, 1);
}
