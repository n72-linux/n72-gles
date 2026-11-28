/* SPDX-License-Identifier: MIT */
/* n72-gles: context init, enables, raster state, queries, errors, frames. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gl_context.h"

_Thread_local struct gl_context *gl_cur = NULL;
_Thread_local struct gl_context *gl_cur_int = NULL;

static struct gl_context fallback_null_ctx;	/* read-only fallback before a thread ever binds a context */
static _Thread_local struct gl_context tls_null_ctx;
static _Thread_local int tls_null_init;

void gl_set_error(GLenum e)
{
	if (gl_cur && gl_cur != &fallback_null_ctx && gl_cur->error == GL_NO_ERROR)
		gl_cur->error = e;
}

static int env_int(const char *name, int def)
{
#if defined(N72_HOST) || defined(N72_GLES_DEBUG)
	const char *e = getenv(name);

	return e ? atoi(e) : def;
#else
	(void)name;
	return def;
#endif
}

void gl_context_init(struct gl_context *c)
{
	int i;

	memset(c, 0, sizeof(*c));
	c->matrix_mode = GL_MODELVIEW;
	mat4_identity(c->mv[0]);
	mat4_identity(c->proj[0]);
	mat4_identity(c->tex[0][0]);
	mat4_identity(c->tex[1][0]);
	c->mv_dirty = c->proj_dirty = c->mv_derived_dirty = 1;
	c->tex_identity[0] = c->tex_identity[1] = 1;
	c->depth_near = 0.f;
	c->depth_far = 1.f;
	c->color[0] = c->color[1] = c->color[2] = c->color[3] = 1.f;
	c->normal[2] = 1.f;
	for (i = 0; i < GLES_MAX_TEX_UNITS; i++) {
		c->texcoord[i][3] = 1.f;
		c->va_tex[i].size = 4;
		c->va_tex[i].type = GL_FLOAT;
		c->tex_env_mode[i] = GL_MODULATE;
		c->tex_env_combine_rgb[i] = GL_MODULATE;
		c->tex_env_combine_alpha[i] = GL_MODULATE;
		c->tex_env_src_rgb[i][0] = GL_TEXTURE;
		c->tex_env_src_rgb[i][1] = GL_PREVIOUS;
		c->tex_env_src_rgb[i][2] = GL_CONSTANT;
		c->tex_env_src_alpha[i][0] = GL_TEXTURE;
		c->tex_env_src_alpha[i][1] = GL_PREVIOUS;
		c->tex_env_src_alpha[i][2] = GL_CONSTANT;
		c->tex_env_op_rgb[i][0] = GL_SRC_COLOR;
		c->tex_env_op_rgb[i][1] = GL_SRC_COLOR;
		c->tex_env_op_rgb[i][2] = GL_SRC_ALPHA;
		c->tex_env_op_alpha[i][0] = GL_SRC_ALPHA;
		c->tex_env_op_alpha[i][1] = GL_SRC_ALPHA;
		c->tex_env_op_alpha[i][2] = GL_SRC_ALPHA;
		c->tex_env_rgb_scale[i] = 1.f;
		c->tex_env_alpha_scale[i] = 1.f;
		c->default_tex[i].min_filter = GL_NEAREST_MIPMAP_LINEAR;
		c->default_tex[i].mag_filter = GL_LINEAR;
		c->default_tex[i].wrap_s = c->default_tex[i].wrap_t = GL_REPEAT;
	}
	c->point_size = c->line_width = 1.f;
	c->point_size_max = 64.f;
	c->point_size_min = 0.f;
	c->point_fade_threshold = 1.f;
	c->point_att[0] = 1.f;
	c->va_vertex.size = 4; c->va_vertex.type = GL_FLOAT;
	c->va_normal.size = 3; c->va_normal.type = GL_FLOAT;
	c->va_color.size = 4; c->va_color.type = GL_FLOAT;
	c->va_pointsize.size = 1; c->va_pointsize.type = GL_FLOAT;
	c->client_active_texture = c->active_texture = GL_TEXTURE0;
	c->sh = calloc(1, sizeof(*c->sh));
	if (c->sh) {
		pthread_mutex_init(&c->sh->lock, NULL);
		c->sh->refs = 1;
		c->sh->next_buffer_name = 1;
		c->sh->next_tex_name = 1;
		c->sh->members[c->sh->nmembers++] = c;
	}
	c->en_dither = GL_TRUE;
	c->en_multisample = GL_TRUE;
	c->cull_face = GL_BACK;
	c->front_face = GL_CCW;
	c->shade_model = GL_SMOOTH;
	c->depth_func = GL_LESS;
	c->depth_mask = GL_TRUE;
	c->stencil_func = GL_ALWAYS;
	c->stencil_val_mask = ~0u;
	c->stencil_writemask = ~0u;
	c->stencil_fail = c->stencil_zfail = c->stencil_zpass = GL_KEEP;
	c->color_mask[0] = c->color_mask[1] = c->color_mask[2] = c->color_mask[3] = GL_TRUE;
	c->blend_src = GL_ONE;
	c->blend_dst = GL_ZERO;
	c->alpha_func = GL_ALWAYS;
	c->clear_depth = 1.f;
	c->logic_op = GL_COPY;
	c->hint_perspective = c->hint_point_smooth = c->hint_line_smooth = c->hint_fog =
		c->hint_mipmap = GL_DONT_CARE;
	c->sample_coverage = 1.f;
	c->pack_align = c->unpack_align = 4;
	c->fog_mode = GL_EXP;
	c->fog_density = 1.f;
	c->fog_end = 1.f;
	c->light_model_ambient[0] = c->light_model_ambient[1] = c->light_model_ambient[2] = 0.2f;
	c->light_model_ambient[3] = 1.f;
	gl_light_init(c);
	c->state_dirty = 2;
	/* options */
	c->opt_hw_scissor = env_int("N72_GLES_HW_SCISSOR", 2);
	c->opt_vp_scissor = env_int("N72_GLES_VP_SCISSOR", 2);
	c->opt_vgp = env_int("N72_GLES_VGP", 1);
	c->guard_band = (float)env_int("N72_GLES_GUARD_PCT", 25) / 100.f + 1.f;
	c->vp_w = c->vp_h = 0;		/* set when a surface is made current */
}

static void share_leave(struct gl_context *c)
{
	struct gl_shared *sh = c->sh;
	int m;

	for (m = 0; m < sh->nmembers; m++)
		if (sh->members[m] == c) {
			sh->members[m] = sh->members[--sh->nmembers];
			break;
		}
}

int gl_context_share(struct gl_context *c, struct gl_context *with)
{
	struct gl_shared *own = c->sh, *dst = with->sh;

	if (!dst)
		return -1;
	pthread_mutex_lock(&dst->lock);
	if (dst->nmembers >= GLES_MAX_SHARE_MEMBERS) {
		pthread_mutex_unlock(&dst->lock);
		return -1;
	}
	/* a new context: its own group is still empty */
	share_leave(c);
	pthread_mutex_destroy(&own->lock);
	free(own);
	c->sh = dst;
	dst->refs++;
	dst->members[dst->nmembers++] = c;
	__atomic_store_n(&dst->shared, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&dst->lock);
	return 0;
}

void gl_context_destroy(struct gl_context *c)
{
	struct gl_shared *sh = c->sh;
	int drop = 0;

	gl_fbo_destroy_all(c);
	if (sh) {
		pthread_mutex_lock(&sh->lock);
		if (sh->refs > 1) {
			/* other contexts keep the objects; drop only this one's bindings */
			int u;

			for (u = 0; u < GLES_MAX_TEX_UNITS; u++)
				c->bound[u] = NULL;
			share_leave(c);
			sh->refs--;
			c->sh = NULL;
			pthread_mutex_unlock(&sh->lock);
		} else {
			drop = 1;
			pthread_mutex_unlock(&sh->lock);
		}
	}
	if (drop) {
		gl_tex_destroy_all(c);
		gl_buffers_destroy_all(c);
		pthread_mutex_destroy(&sh->lock);
		free(sh);
		c->sh = NULL;
	}
	free(c->xv);
	free(c->out);
	c->xv = NULL;
	c->out = NULL;
}

/* window transform: GL window y up -> target space (physical y down unless y_up) */
void gl_viewport_update(struct gl_context *c)
{
	int sx = target_sx(c->target), sy = target_sy(c->target);
	uint8_t rot = c->target ? c->target->rot : 0;
	float W = c->target ? (float)c->target->width : (float)(c->vp_w * sx);
	float H = c->target ? (float)c->target->height : (float)(c->vp_h * sy);

	if (rot == 1) {
		c->vp_sx = c->vp_h * sy * 0.5f;
		c->vp_ox = c->vp_y * sy + c->vp_sx;
		c->vp_sy = -c->vp_w * sx * 0.5f;
		c->vp_oy = c->vp_x * sx + c->vp_w * sx * 0.5f;
	} else if (rot == 2) {
		c->vp_sx = c->vp_w * sx * 0.5f;
		c->vp_ox = W - (c->vp_x * sx + c->vp_sx);
		c->vp_sy = -c->vp_h * sy * 0.5f;
		c->vp_oy = c->vp_y * sy + c->vp_h * sy * 0.5f;
	} else if (rot == 3) {
		c->vp_sx = c->vp_h * sy * 0.5f;
		c->vp_ox = W - (c->vp_y * sy + c->vp_sx);
		c->vp_sy = -c->vp_w * sx * 0.5f;
		c->vp_oy = H - (c->vp_x * sx + c->vp_w * sx * 0.5f);
	} else {
		c->vp_sx = c->vp_w * sx * 0.5f;
		c->vp_ox = c->vp_x * sx + c->vp_w * sx * 0.5f;
		if (c->target && c->target->y_up) {
			c->vp_sy = c->vp_h * sy * 0.5f;
			c->vp_oy = c->vp_y * sy + c->vp_h * sy * 0.5f;
		} else {
			c->vp_sy = -c->vp_h * sy * 0.5f;
			c->vp_oy = H - (c->vp_y * sy + c->vp_h * sy * 0.5f);
		}
	}
	c->vp_sz = (c->depth_far - c->depth_near) * 0.5f;
	c->vp_oz = (c->depth_far + c->depth_near) * 0.5f;
}

/* ------------------------------------------------------------- frames */

int gl_begin_frame(struct gl_context *c)
{
	if (!c->frame_open) {
		/* a window that takes its buffer per frame: before anything looks at the target */
		if (c->win_target && c->win_target->prepare && gl_fbo_on_window(c) &&
		    c->win_target->prepare(c->win_target))
			return -1;
		gl_fbo_window_check(c);
	}
	if (!c->target || !c->be)
		return -1;
	if (!c->frame_open) {
		c->be->ops->begin(c->be, c->target);
		c->frame_open = 1;
		c->state_dirty = 2;
	}
	return 0;
}

void gl_end_frame(struct gl_context *c, int wait)
{
	if (c->frame_open) {
		gl_draw_flush_out(c);
		c->be->ops->end(c->be);
		c->frame_open = 0;
	}
	if (wait)
		gl_gpu_sync(c);
}

static uint8_t stencil_op_code(GLenum op)
{
	switch (op) {
	case GL_KEEP: return 0;
	case GL_ZERO: return 1;
	case GL_REPLACE: return 2;
	case GL_INCR: return 3;
	case GL_DECR: return 4;
	case GL_INVERT: return 5;
	case GL_INCR_WRAP_OES: return 6;
	case GL_DECR_WRAP_OES: return 7;
	default: return 0;
	}
}

static uint8_t tex_env_code(GLenum mode)
{
	switch (mode) {
	case GL_DECAL: return 1;
	case GL_BLEND: return 2;
	case GL_REPLACE: return 3;
	case GL_ADD: return 4;
	case GL_COMBINE: return 5;
	default: return 0;	/* GL_MODULATE */
	}
}

static uint8_t comb_op_code(GLenum op)
{
	switch (op) {
	case GL_REPLACE: return 0;
	case GL_MODULATE: return 1;
	case GL_ADD: return 2;
	case GL_ADD_SIGNED: return 3;
	case GL_INTERPOLATE: return 4;
	case GL_SUBTRACT: return 5;
	case GL_DOT3_RGB: return 6;
	case GL_DOT3_RGBA: return 7;
	default: return 1;
	}
}

static uint8_t comb_src_code(GLenum src)
{
	switch (src) {
	case GL_PRIMARY_COLOR: return 0;
	case GL_PREVIOUS: return 1;
	case GL_TEXTURE: return 2;
	case GL_CONSTANT: return 3;
	default: return 2;
	}
}

static uint8_t comb_operand_code(GLenum op)
{
	switch (op) {
	case GL_SRC_COLOR: return 0;
	case GL_ONE_MINUS_SRC_COLOR: return 1;
	case GL_SRC_ALPHA: return 2;
	case GL_ONE_MINUS_SRC_ALPHA: return 3;
	default: return 0;
	}
}

static uint8_t comb_scale_code(float s)
{
	return s >= 3.5f ? 2 : s >= 1.5f ? 1 : 0;
}

static void fill_combine(const struct gl_context *c, int u, struct be_tex_combine *cb)
{
	int k;

	cb->rgb_op = comb_op_code(c->tex_env_combine_rgb[u]);
	cb->alpha_op = comb_op_code(c->tex_env_combine_alpha[u]);
	for (k = 0; k < 3; k++) {
		cb->src_rgb[k] = comb_src_code(c->tex_env_src_rgb[u][k]);
		cb->src_alpha[k] = comb_src_code(c->tex_env_src_alpha[u][k]);
		cb->op_rgb[k] = comb_operand_code(c->tex_env_op_rgb[u][k]);
		cb->op_alpha[k] = comb_operand_code(c->tex_env_op_alpha[u][k]);
	}
	cb->rgb_scale = comb_scale_code(c->tex_env_rgb_scale[u]);
	cb->alpha_scale = comb_scale_code(c->tex_env_alpha_scale[u]);
}

/* Rebuild the backend state from the GL state. */
void gl_update_bstate(struct gl_context *c)
{
	struct be_state *s = &c->bstate, ns;
	struct gl_texture *t0, *t1;
	int en0, en1;

	memset(&ns, 0, sizeof(ns));
	ns.scissor_x = ns.scissor_y = ns.scissor_w = ns.scissor_h = 0;
	ns.stencil_func = 7;
	ns.stencil_val_mask = 0xff;
	ns.stencil_writemask = 0xff;

	if (c->en_depth && c->target && c->target->depth_cpu) {
		ns.flags |= BE_DEPTH_TEST;
		ns.depth_func = c->depth_func - GL_NEVER;
	} else {
		ns.depth_func = 7;
	}
	/* GL disables depth writes whenever depth testing is disabled. */
	if (c->en_depth && c->depth_mask && c->target && c->target->depth_cpu)
		ns.flags |= BE_DEPTH_WRITE;
	if (c->en_stencil && c->target && c->target->stencil_cpu) {
		ns.flags |= BE_STENCIL;
		ns.stencil_func = (uint8_t)(c->stencil_func - GL_NEVER);
		ns.stencil_ref = (uint8_t)(c->stencil_ref < 0 ? 0 : c->stencil_ref > 255 ? 255 : c->stencil_ref);
		ns.stencil_val_mask = (uint8_t)(c->stencil_val_mask & 0xffu);
		ns.stencil_writemask = (uint8_t)(c->stencil_writemask & 0xffu);
		ns.stencil_fail = stencil_op_code(c->stencil_fail);
		ns.stencil_zfail = stencil_op_code(c->stencil_zfail);
		ns.stencil_zpass = stencil_op_code(c->stencil_zpass);
	}
	if (c->en_logic_op) {
		ns.flags |= BE_LOGIC_OP;
		ns.logic_op = (uint8_t)(c->logic_op - GL_CLEAR);
		ns.blend_src = 1;
		ns.blend_dst = 0;
	} else if (c->en_blend && !(c->blend_src == GL_ONE && c->blend_dst == GL_ZERO)) {
		ns.flags |= BE_BLEND;
		ns.blend_src = c->blend_src >= 0x300 ? c->blend_src - 0x300 + 2 : c->blend_src;
		ns.blend_dst = c->blend_dst >= 0x300 ? c->blend_dst - 0x300 + 2 : c->blend_dst;
	} else {
		ns.blend_src = 1;
		ns.blend_dst = 0;
	}
	if (c->en_alpha && c->alpha_func != GL_ALWAYS) {
		ns.flags |= BE_ALPHA_TEST;
		ns.alpha_func = c->alpha_func - GL_NEVER;
		ns.alpha_ref = (uint8_t)clampf(c->alpha_ref * 255.f + 0.5f, 0.f, 255.f);
	}
	ns.color_disable = (uint8_t)((c->color_mask[0] ? 0u : 1u) | (c->color_mask[1] ? 0u : 2u) |
				     (c->color_mask[2] ? 0u : 4u) | (c->color_mask[3] ? 0u : 8u));
	if (ns.color_disable != 0xfu)
		ns.flags |= BE_COLOR_WRITE;
	if (c->shade_model == GL_SMOOTH)
		ns.flags |= BE_SMOOTH;
	t0 = c->bound[0];
	t1 = c->bound[1];
	en0 = c->en_tex[0] && t0 && t0->complete;
	en1 = c->en_tex[1] && t1 && t1->complete;
	if (en0 && en1) {
		c->n_active_tex = 2;
		c->active_tex_map[0] = 0;
		c->active_tex_map[1] = 1;
		ns.flags |= BE_TEXTURE | BE_TEXTURE1;
		ns.tex = t0;
		ns.tex_gen = t0->gen;
		ns.tex_env = tex_env_code(c->tex_env_mode[0]);
		ns.env_color = c->tex_env_color_abgr[0];
		if (ns.tex_env == 5)
			fill_combine(c, 0, &ns.combine[0]);
		ns.tex1 = t1;
		ns.tex1_gen = t1->gen;
		ns.tex1_env = tex_env_code(c->tex_env_mode[1]);
		ns.env_color1 = c->tex_env_color_abgr[1];
		if (ns.tex1_env == 5)
			fill_combine(c, 1, &ns.combine[1]);
	} else if (en0 || en1) {
		int u = en0 ? 0 : 1;
		struct gl_texture *t = en0 ? t0 : t1;

		c->n_active_tex = 1;
		c->active_tex_map[0] = u;
		c->active_tex_map[1] = -1;
		ns.flags |= BE_TEXTURE;
		ns.tex = t;
		ns.tex_gen = t->gen;
		ns.tex_env = tex_env_code(c->tex_env_mode[u]);
		ns.env_color = c->tex_env_color_abgr[u];
		if (ns.tex_env == 5)
			fill_combine(c, u, &ns.combine[0]);
	} else {
		c->n_active_tex = 0;
		c->active_tex_map[0] = -1;
		c->active_tex_map[1] = -1;
	}
	if (c->en_poly_offset) {
		float un = c->poly_units;

		ns.flags |= BE_POLY_OFFSET;
		ns.poly_offset = (int16_t)clampf(un, -32767.f, 32767.f);
	}
	if (c->target && c->be) {
		/* where draws can land (be->ext_w/h): the viewport, and the scissor box inside it */
		int sx = target_sx(c->target), sy = target_sy(c->target);
		int tw = (int)c->target->width, th = (int)c->target->height;
		int lx0 = c->vp_x * sx, lx1 = (c->vp_x + c->vp_w) * sx;
		int ly0 = c->vp_y * sy, ly1 = (c->vp_y + c->vp_h) * sy;
		int px0, py0, px1, py1;
		uint32_t ew, eh;

		if (c->en_scissor) {
			if (c->sc_x * sx > lx0) lx0 = c->sc_x * sx;
			if (c->sc_y * sy > ly0) ly0 = c->sc_y * sy;
			if ((c->sc_x + c->sc_w) * sx < lx1) lx1 = (c->sc_x + c->sc_w) * sx;
			if ((c->sc_y + c->sc_h) * sy < ly1) ly1 = (c->sc_y + c->sc_h) * sy;
		}
		target_map_rect(c->target, lx0, ly0, lx1, ly1, &px0, &py0, &px1, &py1);
		ew = px1 < 1 ? 1 : px1 > tw ? (uint32_t)tw : (uint32_t)px1;
		eh = py1 < 1 ? 1 : py1 > th ? (uint32_t)th : (uint32_t)py1;
		if (ew != c->be->ext_w || eh != c->be->ext_h) {
			gl_draw_flush_out(c);	/* triangles still held back were clipped to the old box */
			c->be->ext_w = ew;
			c->be->ext_h = eh;
		}
	}
	c->scissor_empty = 0;
	if (c->target && ((gl_hw_scissor(c) && c->en_scissor) || gl_vp_scissor(c))) {
		/*
		 * The hardware's scissor (a draw mask): GL's scissor box
		 * (N72_GLES_HW_SCISSOR, default auto) and the viewport when it
		 * does not cover the target (N72_GLES_VP_SCISSOR): the vertex
		 * processor clips to the target only, so without the mask such
		 * draws are clipped on the CPU (gl_vgp_draw). Both work on the
		 * hardware (tests/vgp_device.c "viewport"). The mask is two
		 * objects, one covering the frame, so on huge RT textures that
		 * cannot use small frames it stays on the CPU; on window/RB
		 * targets and small-frame RT textures it keeps draws on the VGP.
		 */
		int sx = target_sx(c->target), sy = target_sy(c->target);
		int tw = (int)c->target->width, th = (int)c->target->height;
		int lw = (int)target_logical_w(c->target), lh = (int)target_logical_h(c->target);
		int x0 = 0, y0 = 0, x1 = lw, y1 = lh;	/* logical target coordinates */
		int px0, py0, px1, py1;

		if (gl_hw_scissor(c) && c->en_scissor) {
			if (c->sc_x * sx > x0) x0 = c->sc_x * sx;
			if (c->sc_y * sy > y0) y0 = c->sc_y * sy;
			if ((c->sc_x + c->sc_w) * sx < x1) x1 = (c->sc_x + c->sc_w) * sx;
			if ((c->sc_y + c->sc_h) * sy < y1) y1 = (c->sc_y + c->sc_h) * sy;
		}
		if (gl_vp_scissor(c)) {
			if (c->vp_x * sx > x0) x0 = c->vp_x * sx;
			if (c->vp_y * sy > y0) y0 = c->vp_y * sy;
			if ((c->vp_x + c->vp_w) * sx < x1) x1 = (c->vp_x + c->vp_w) * sx;
			if ((c->vp_y + c->vp_h) * sy < y1) y1 = (c->vp_y + c->vp_h) * sy;
		}
		if (x1 <= x0 || y1 <= y0) {
			c->scissor_empty = 1;
		} else {
			target_map_rect(c->target, x0, y0, x1, y1, &px0, &py0, &px1, &py1);
			if (px0 > 0 || py0 > 0 || px1 < tw || py1 < th) {
				ns.scissor_x = px0;
				ns.scissor_y = py0;
				ns.scissor_w = px1 - px0;
				ns.scissor_h = py1 - py0;
			}
		}
	}
	c->bstate_en_blend = c->en_blend;
	c->bstate_en_tex0 = c->en_tex[0];
	c->bstate_en_tex1 = c->en_tex[1];
	c->state_dirty = 0;
	/* Only bump bstate_gen when the derived backend state actually changed (e.g. a disable/enable pair that netted to nothing). */
	if (memcmp(&ns, s, sizeof(ns)) != 0) {
		*s = ns;
		c->bstate_gen++;
	}
}

#ifdef N72_GLES_DEBUG
/*
 * N72_GLES_STATE_STATS=1: every 20000 draws, print draw and vertex counts by state.
 */
static double *gl_state_stats_area;	/* the current draw's class (CPU path: area in pixels) */

void gl_state_stats(struct gl_context *c, int count)
{
	static int on = -1;
	static struct { char key[112]; unsigned long draws, verts; double area; } tab[64];
	static unsigned long total;
	const struct be_state *s = &c->bstate;
	char key[112];
	int i;

	if (on < 0)
		on = getenv("N72_GLES_STATE_STATS") != NULL;
	if (!on)
		return;
	if (count < 0) {	/* from the CPU path: screen area of the triangles just drawn */
		if (gl_state_stats_area)
			*gl_state_stats_area += (double)(-count);
		return;
	}
	if (s->flags & BE_TEXTURE)
		snprintf(key, sizeof(key), "%s %d/%d %s d%s%s %s %s%s tex %dx%d f%d %s%s%s min %x env %d",
			 s->flags & BE_BLEND ? "blend" : "opaque", s->blend_src, s->blend_dst,
			 s->flags & BE_ALPHA_TEST ? "atest" : "-",
			 s->flags & BE_DEPTH_TEST ? "T" : "-", s->flags & BE_DEPTH_WRITE ? "W" : "-",
			 s->flags & BE_SMOOTH ? "sm" : "fl",
			 s->tex->has_alpha ? "texA" : "TEXOPAQUE",
			 c->va_color.enabled ? " colarray" : c->color[3] >= 1.f ? " a1" : " a<1",
			 s->tex->w, s->tex->h, (int)s->tex->fmt, s->tex->twiddled ? "twid" : "LINEAR",
			 s->tex->rt ? " RT" : "", s->tex->levels > 1 ? " mips" : "", s->tex->min_filter, s->tex_env);
	else
		snprintf(key, sizeof(key), "%s %d/%d %s d%s%s %s untextured",
			 s->flags & BE_BLEND ? "blend" : "opaque", s->blend_src, s->blend_dst,
			 s->flags & BE_ALPHA_TEST ? "atest" : "-",
			 s->flags & BE_DEPTH_TEST ? "T" : "-", s->flags & BE_DEPTH_WRITE ? "W" : "-",
			 s->flags & BE_SMOOTH ? "sm" : "fl");
	for (i = 0; i < 64 && tab[i].key[0] && strcmp(tab[i].key, key); i++)
		;
	if (i < 64) {
		if (!tab[i].key[0])
			snprintf(tab[i].key, sizeof(tab[i].key), "%s", key);
		tab[i].draws++;
		tab[i].verts += (unsigned long)count;
		gl_state_stats_area = &tab[i].area;
	} else {
		gl_state_stats_area = NULL;
	}
	if (++total % 20000 == 0) {
		fprintf(stderr, "n72-gles state stats (20000 draws):\n");
		for (i = 0; i < 64 && tab[i].key[0]; i++)
			fprintf(stderr, "  %7lu draws %8lu verts %9.0f kpx  %s\n", tab[i].draws, tab[i].verts,
				tab[i].area / 1000., tab[i].key);
		memset(tab, 0, sizeof(tab));
		gl_state_stats_area = NULL;
	}
}
#endif

/* ------------------------------------------------------------- enables */

static inline GLboolean *enable_slot(struct gl_context *c, GLenum cap)
{
	/*
	 * Texturing and blending first, as 2D drawing frequently toggles them around
	 * sprites; the switch below handles the remaining sparse capabilities.
	 */
	if (cap == GL_TEXTURE_2D)
		return &c->en_tex[c->active_texture - GL_TEXTURE0];
	if (cap == GL_BLEND)
		return &c->en_blend;
	switch (cap) {
	case GL_LIGHTING: return &c->en_lighting;
	case GL_CULL_FACE: return &c->en_cull;
	case GL_DEPTH_TEST: return &c->en_depth;
	case GL_BLEND: return &c->en_blend;
	case GL_ALPHA_TEST: return &c->en_alpha;
	case GL_SCISSOR_TEST: return &c->en_scissor;
	case GL_FOG: return &c->en_fog;
	case GL_NORMALIZE: return &c->en_normalize;
	case GL_RESCALE_NORMAL: return &c->en_rescale;
	case GL_COLOR_MATERIAL: return &c->en_color_material;
	case GL_DITHER: return &c->en_dither;
	case GL_TEXTURE_2D: return &c->en_tex[c->active_texture - GL_TEXTURE0];
	case GL_CLIP_PLANE0: return &c->en_clip[0];
	case GL_POLYGON_OFFSET_FILL: return &c->en_poly_offset;
	case GL_MULTISAMPLE: return &c->en_multisample;
	case GL_POINT_SMOOTH: return &c->en_point_smooth;
	case GL_LINE_SMOOTH: return &c->en_line_smooth;
	case GL_SAMPLE_ALPHA_TO_COVERAGE: return &c->en_sample_alpha_to_coverage;
	case GL_SAMPLE_ALPHA_TO_ONE: return &c->en_sample_alpha_to_one;
	case GL_SAMPLE_COVERAGE: return &c->en_sample_coverage;
	case GL_POINT_SPRITE_OES: return &c->en_point_sprite;
	case GL_COLOR_LOGIC_OP: return &c->en_logic_op;
	case GL_STENCIL_TEST: return &c->en_stencil;	/* no stencil buffer: state tracked, ignored at render */
	default:
		if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + GLES_MAX_LIGHTS)
			return &c->light_on[cap - GL_LIGHT0];
		return NULL;
	}
}

static void set_enable(GLenum cap, GLboolean v)
{
	struct gl_context *c = gl_cur_int;
	GLboolean *p;

	/* fast path for the two caps 2D sprite loops toggle around every draw */
	if (cap == GL_TEXTURE_2D) {
		int u = c->active_texture - GL_TEXTURE0;
		p = &c->en_tex[u];
		if (*p != v) {
			*p = v;
			c->state_dirty |= (u == 0 ? 1 : 2);
		}
		return;
	}
	if (cap == GL_BLEND) {
		if (c->en_blend != v) {
			c->en_blend = v;
			c->state_dirty |= 1;
		}
		return;
	}
	p = enable_slot(c, cap);
	if (!p) {
		gl_set_error(GL_INVALID_ENUM);
		return;
	}
	if (*p != v) {
		*p = v;
		if (cap == GL_DEPTH_TEST || cap == GL_ALPHA_TEST || cap == GL_SCISSOR_TEST ||
		    cap == GL_POLYGON_OFFSET_FILL || cap == GL_STENCIL_TEST || cap == GL_COLOR_LOGIC_OP)
			c->state_dirty |= 2;
	}
}

GL_API void GL_APIENTRY glEnable(GLenum cap) { set_enable(cap, GL_TRUE); }
GL_API void GL_APIENTRY glDisable(GLenum cap) { set_enable(cap, GL_FALSE); }

GL_API GLboolean GL_APIENTRY glIsEnabled(GLenum cap)
{
	struct gl_context *c = gl_cur;
	GLboolean *p;

	switch (cap) {
	case GL_VERTEX_ARRAY: return c->va_vertex.enabled;
	case GL_NORMAL_ARRAY: return c->va_normal.enabled;
	case GL_COLOR_ARRAY: return c->va_color.enabled;
	case GL_TEXTURE_COORD_ARRAY: return c->va_tex[c->client_active_texture - GL_TEXTURE0].enabled;
	case GL_POINT_SIZE_ARRAY_OES: return c->va_pointsize.enabled;
	default:
		p = enable_slot(c, cap);
		if (!p)
			GL_ERR_RET(GL_INVALID_ENUM, GL_FALSE);
		return *p;
	}
}

/* -------------------------------------------------------- raster state */

GL_API GLenum GL_APIENTRY glGetError(void)
{
	GLenum e = gl_cur->error;

	gl_cur->error = GL_NO_ERROR;
	return e;
}

GL_API const GLubyte *GL_APIENTRY glGetString(GLenum name)
{
	switch (name) {
	case GL_VENDOR: return (const GLubyte *)"n72-gles";
	case GL_RENDERER: return (const GLubyte *)(gl_cur->be ? gl_cur->be->ops->name : "none");
	case GL_VERSION: return (const GLubyte *)"OpenGL ES-CM 1.1";
	case GL_EXTENSIONS: return (const GLubyte *)"GL_OES_read_format GL_OES_point_size_array "
						"GL_OES_framebuffer_object GL_OES_rgb8_rgba8 GL_OES_depth24 "
						"GL_OES_compressed_paletted_texture GL_OES_draw_texture "
						"GL_OES_stencil_wrap GL_OES_stencil8 "
						"GL_EXT_texture_format_BGRA8888 GL_EXT_discard_framebuffer GL_EXT_unpack_subimage "
						"GL_APPLE_framebuffer_multisample GL_IMG_texture_compression_pvrtc";
	default: GL_ERR_RET(GL_INVALID_ENUM, NULL);
	}
}

GL_API void GL_APIENTRY glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
	gl_cur->clear_color[0] = clampf(r, 0.f, 1.f);
	gl_cur->clear_color[1] = clampf(g, 0.f, 1.f);
	gl_cur->clear_color[2] = clampf(b, 0.f, 1.f);
	gl_cur->clear_color[3] = clampf(a, 0.f, 1.f);
}

GL_API void GL_APIENTRY glClearDepthf(GLfloat d) { gl_cur->clear_depth = clampf(d, 0.f, 1.f); }
GL_API void GL_APIENTRY glClearStencil(GLint s) { gl_cur->clear_stencil = s; }

GL_API void GL_APIENTRY glClear(GLbitfield mask)
{
	struct gl_context *c = gl_cur;
	int x, y, w, h;
	uint32_t m = 0;

	if (mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT))
		GL_ERR(GL_INVALID_VALUE);
	if (gl_begin_frame(c))
		return;
	gl_draw_flush_out(c);
	if ((mask & GL_COLOR_BUFFER_BIT) &&
	    (c->color_mask[0] || c->color_mask[1] || c->color_mask[2] || c->color_mask[3]))
		m |= GL_COLOR_BUFFER_BIT;
	if ((mask & GL_DEPTH_BUFFER_BIT) && c->depth_mask && c->target->depth_cpu)
		m |= GL_DEPTH_BUFFER_BIT;
	if ((mask & GL_STENCIL_BUFFER_BIT) && c->target->stencil_cpu && (c->stencil_writemask & 0xffu)) {
		m |= GL_STENCIL_BUFFER_BIT;
		c->be->clear_stencil = (uint8_t)(c->clear_stencil & 0xff);
		c->be->clear_stencil_mask = (uint8_t)(c->stencil_writemask & 0xffu);
	}
	if (!m)
		return;
	x = 0; y = 0; w = c->target->width; h = c->target->height;
	if (c->en_scissor) {
		int sx = target_sx(c->target), sy = target_sy(c->target);
		int lw = (int)target_logical_w(c->target), lh = (int)target_logical_h(c->target);
		int x0 = c->sc_x * sx < 0 ? 0 : c->sc_x * sx, x1 = (c->sc_x + c->sc_w) * sx;
		int gy0 = c->sc_y * sy < 0 ? 0 : c->sc_y * sy, gy1 = (c->sc_y + c->sc_h) * sy;
		int px0, py0, px1, py1;

		if (x1 > lw) x1 = lw;
		if (gy1 > lh) gy1 = lh;
		if (x1 <= x0 || gy1 <= gy0)
			return;
		target_map_rect(c->target, x0, gy0, x1, gy1, &px0, &py0, &px1, &py1);
		x = px0; y = py0;
		w = px1 - px0; h = py1 - py0;
	}
	if ((m & GL_COLOR_BUFFER_BIT) &&
	    !(c->color_mask[0] && c->color_mask[1] && c->color_mask[2] && c->color_mask[3]))
		m |= BE_CLEAR_MASKED;
	c->be->clear_color_mask = (uint8_t)((c->color_mask[0] ? 1u : 0u) | (c->color_mask[1] ? 2u : 0u) |
					    (c->color_mask[2] ? 4u : 0u) | (c->color_mask[3] ? 8u : 0u));
	c->be->ops->clear(c->be, m, pack_abgr(c->clear_color[0], c->clear_color[1],
					       c->clear_color[2], c->clear_color[3]),
			  c->clear_depth, x, y, w, h);
}

GL_API void GL_APIENTRY glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
	gl_cur_int->color_mask[0] = r; gl_cur_int->color_mask[1] = g;
	gl_cur_int->color_mask[2] = b; gl_cur_int->color_mask[3] = a;
	gl_cur_int->state_dirty |= 2;
}

GL_API void GL_APIENTRY glDepthMask(GLboolean f)
{
	gl_cur_int->depth_mask = f;
	gl_cur_int->state_dirty |= 2;
}

GL_API void GL_APIENTRY glDepthFunc(GLenum f)
{
	if (f < GL_NEVER || f > GL_ALWAYS)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur_int->depth_func = f;
	gl_cur_int->state_dirty |= 2;
}

GL_API void GL_APIENTRY glDepthRangef(GLfloat n, GLfloat f)
{
	gl_cur_int->depth_near = clampf(n, 0.f, 1.f);
	gl_cur_int->depth_far = clampf(f, 0.f, 1.f);
	gl_viewport_update(gl_cur_int);
}

GL_API void GL_APIENTRY glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
	if (w < 0 || h < 0)
		GL_ERR(GL_INVALID_VALUE);
	if (w > GLES_MAX_VIEWPORT) w = GLES_MAX_VIEWPORT;
	if (h > GLES_MAX_VIEWPORT) h = GLES_MAX_VIEWPORT;
	gl_cur_int->vp_x = x; gl_cur_int->vp_y = y; gl_cur_int->vp_w = w; gl_cur_int->vp_h = h;
	gl_cur_int->state_dirty |= 2;	/* (the hardware scissor may follow the viewport) */
	gl_viewport_update(gl_cur_int);
}

GL_API void GL_APIENTRY glScissor(GLint x, GLint y, GLsizei w, GLsizei h)
{
	if (w < 0 || h < 0)
		GL_ERR(GL_INVALID_VALUE);
	gl_cur_int->sc_x = x; gl_cur_int->sc_y = y; gl_cur_int->sc_w = w; gl_cur_int->sc_h = h;
	gl_cur_int->state_dirty |= 2;
}

static int blend_factor_ok(GLenum f, int dst)
{
	switch (f) {
	case GL_ZERO: case GL_ONE: case GL_SRC_ALPHA: case GL_ONE_MINUS_SRC_ALPHA:
	case GL_DST_ALPHA: case GL_ONE_MINUS_DST_ALPHA:
		return 1;
	case GL_DST_COLOR: case GL_ONE_MINUS_DST_COLOR: case GL_SRC_ALPHA_SATURATE:
		return !dst;
	case GL_SRC_COLOR: case GL_ONE_MINUS_SRC_COLOR:
		return dst;
	default:
		return 0;
	}
}

GL_API void GL_APIENTRY glBlendFunc(GLenum s, GLenum d)
{
	if (!blend_factor_ok(s, 0) || !blend_factor_ok(d, 1))
		GL_ERR(GL_INVALID_ENUM);
	gl_cur_int->blend_src = s;
	gl_cur_int->blend_dst = d;
	gl_cur_int->state_dirty |= 2;
}

GL_API void GL_APIENTRY glAlphaFunc(GLenum f, GLclampf ref)
{
	if (f < GL_NEVER || f > GL_ALWAYS)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur_int->alpha_func = f;
	gl_cur_int->alpha_ref = clampf(ref, 0.f, 1.f);
	gl_cur_int->state_dirty |= 2;
}

GL_API void GL_APIENTRY glCullFace(GLenum m)
{
	if (m != GL_FRONT && m != GL_BACK && m != GL_FRONT_AND_BACK)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur_int->cull_face = m;
}

GL_API void GL_APIENTRY glFrontFace(GLenum m)
{
	if (m != GL_CW && m != GL_CCW)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur_int->front_face = m;
}

GL_API void GL_APIENTRY glShadeModel(GLenum m)
{
	if (m != GL_FLAT && m != GL_SMOOTH)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur_int->shade_model = m;
	gl_cur_int->state_dirty |= 2;
}

GL_API void GL_APIENTRY glPolygonOffset(GLfloat factor, GLfloat units)
{
	gl_cur_int->poly_factor = factor;
	gl_cur_int->poly_units = units;
	gl_cur_int->state_dirty |= 2;
}

GL_API void GL_APIENTRY glLogicOp(GLenum op)
{
	if (op < GL_CLEAR || op > GL_SET)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur->logic_op = op;
	gl_cur->state_dirty |= 2;
}

GL_API void GL_APIENTRY glHint(GLenum target, GLenum mode)
{
	struct gl_context *c = gl_cur;

	if (mode != GL_FASTEST && mode != GL_NICEST && mode != GL_DONT_CARE)
		GL_ERR(GL_INVALID_ENUM);
	switch (target) {
	case GL_PERSPECTIVE_CORRECTION_HINT: c->hint_perspective = mode; break;
	case GL_POINT_SMOOTH_HINT: c->hint_point_smooth = mode; break;
	case GL_LINE_SMOOTH_HINT: c->hint_line_smooth = mode; break;
	case GL_FOG_HINT: c->hint_fog = mode; break;
	case GL_GENERATE_MIPMAP_HINT: c->hint_mipmap = mode; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glSampleCoverage(GLclampf v, GLboolean invert)
{
	gl_cur->sample_coverage = clampf(v, 0.f, 1.f);
	gl_cur->sample_invert = invert;
}

GL_API void GL_APIENTRY glLineWidth(GLfloat w)
{
	if (w <= 0.f)
		GL_ERR(GL_INVALID_VALUE);
	gl_cur->line_width = w;
}

GL_API void GL_APIENTRY glPointSize(GLfloat s)
{
	if (s <= 0.f)
		GL_ERR(GL_INVALID_VALUE);
	gl_cur->point_size = s;
}

GL_API void GL_APIENTRY glPointParameterf(GLenum pname, GLfloat v)
{
	float f[3] = { v, 0.f, 0.f };

	if (pname == GL_POINT_DISTANCE_ATTENUATION)
		GL_ERR(GL_INVALID_ENUM);
	glPointParameterfv(pname, f);
}

GL_API void GL_APIENTRY glPointParameterfv(GLenum pname, const GLfloat *v)
{
	struct gl_context *c = gl_cur;

	switch (pname) {
	case GL_POINT_SIZE_MIN: c->point_size_min = v[0]; break;
	case GL_POINT_SIZE_MAX: c->point_size_max = v[0]; break;
	case GL_POINT_FADE_THRESHOLD_SIZE: c->point_fade_threshold = v[0]; break;
	case GL_POINT_DISTANCE_ATTENUATION:
		c->point_att[0] = v[0]; c->point_att[1] = v[1]; c->point_att[2] = v[2]; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glPixelStorei(GLenum pname, GLint param)
{
	/*
	 * GL_EXT_unpack_subimage: the client's image is part of a larger one
	 * (a libretro frame in a buffer with a pitch of its own): rows of
	 * row_length pixels, the first skip_rows rows and skip_pixels pixels
	 * of each row left out. Uploads then read it in place.
	 */
	if (pname == GL_UNPACK_ROW_LENGTH_EXT || pname == GL_UNPACK_SKIP_ROWS_EXT || pname == GL_UNPACK_SKIP_PIXELS_EXT) {
		if (param < 0)
			GL_ERR(GL_INVALID_VALUE);
		if (pname == GL_UNPACK_ROW_LENGTH_EXT)
			gl_cur->unpack_row_length = param;
		else if (pname == GL_UNPACK_SKIP_ROWS_EXT)
			gl_cur->unpack_skip_rows = param;
		else
			gl_cur->unpack_skip_pixels = param;
		return;
	}
	if (param != 1 && param != 2 && param != 4 && param != 8)
		GL_ERR(GL_INVALID_VALUE);
	if (pname == GL_PACK_ALIGNMENT)
		gl_cur->pack_align = param;
	else if (pname == GL_UNPACK_ALIGNMENT)
		gl_cur->unpack_align = param;
	else
		GL_ERR(GL_INVALID_ENUM);
}

static int stencil_op_valid(GLenum op)
{
	switch (op) {
	case GL_KEEP: case GL_ZERO: case GL_REPLACE: case GL_INCR: case GL_DECR:
	case GL_INVERT: case GL_INCR_WRAP_OES: case GL_DECR_WRAP_OES:
		return 1;
	default:
		return 0;
	}
}

GL_API void GL_APIENTRY glStencilFunc(GLenum f, GLint r, GLuint m)
{
	struct gl_context *c = gl_cur;

	if (f < GL_NEVER || f > GL_ALWAYS)
		GL_ERR(GL_INVALID_ENUM);
	c->stencil_func = f;
	c->stencil_ref = r;
	c->stencil_val_mask = m;
	c->state_dirty |= 2;
}

GL_API void GL_APIENTRY glStencilMask(GLuint m)
{
	gl_cur->stencil_writemask = m;
	gl_cur->state_dirty |= 2;
}

GL_API void GL_APIENTRY glStencilOp(GLenum fail, GLenum zfail, GLenum zpass)
{
	struct gl_context *c = gl_cur;

	if (!stencil_op_valid(fail) || !stencil_op_valid(zfail) || !stencil_op_valid(zpass))
		GL_ERR(GL_INVALID_ENUM);
	c->stencil_fail = fail;
	c->stencil_zfail = zfail;
	c->stencil_zpass = zpass;
	c->state_dirty |= 2;
}

GL_API void GL_APIENTRY glClipPlanef(GLenum plane, const GLfloat *eq)
{
	struct gl_context *c = gl_cur;
	float m[16], inv_t[16];
	int i, j;

	if (plane != GL_CLIP_PLANE0)
		GL_ERR(GL_INVALID_ENUM);
	/*
	 * The plane is given in object space and transformed by the inverse
	 * transpose of the modelview matrix into eye space. We invert the
	 * 4x4 by Gauss-Jordan (rare call).
	 */
	memcpy(m, c->mv[c->mv_sp], sizeof(m));
	mat4_identity(inv_t);
	for (i = 0; i < 4; i++) {
		int p = i;
		float piv, f;

		for (j = i + 1; j < 4; j++)
			if (fabsf(m[j * 4 + i]) > fabsf(m[p * 4 + i]))	/* treating m as row-major rows = columns of GL: we invert the transpose */
				p = j;
		if (m[p * 4 + i] == 0.f)
			return;
		if (p != i)
			for (j = 0; j < 4; j++) {
				float t = m[i * 4 + j]; m[i * 4 + j] = m[p * 4 + j]; m[p * 4 + j] = t;
				t = inv_t[i * 4 + j]; inv_t[i * 4 + j] = inv_t[p * 4 + j]; inv_t[p * 4 + j] = t;
			}
		piv = 1.f / m[i * 4 + i];
		for (j = 0; j < 4; j++) {
			m[i * 4 + j] *= piv;
			inv_t[i * 4 + j] *= piv;
		}
		for (p = 0; p < 4; p++) {
			if (p == i)
				continue;
			f = m[p * 4 + i];
			for (j = 0; j < 4; j++) {
				m[p * 4 + j] -= f * m[i * 4 + j];
				inv_t[p * 4 + j] -= f * inv_t[i * 4 + j];
			}
		}
	}
	/* inv_t is the inverse of mv^T (row-major view of GL's column-major = transpose); eye plane = eq * mv^-1 */
	for (i = 0; i < 4; i++)
		c->clip_plane[0][i] = eq[0] * inv_t[i * 4 + 0] + eq[1] * inv_t[i * 4 + 1] +
				      eq[2] * inv_t[i * 4 + 2] + eq[3] * inv_t[i * 4 + 3];
}

GL_API void GL_APIENTRY glGetClipPlanef(GLenum plane, GLfloat *eq)
{
	if (plane != GL_CLIP_PLANE0)
		GL_ERR(GL_INVALID_ENUM);
	memcpy(eq, gl_cur->clip_plane[0], sizeof(vec4));
}

#ifdef N72_PGO_GEN
/*
 * The profile-generating build (make PGO_GEN=1): the counters go to
 * LLVM_PROFILE_FILE (clang) or to the .gcda files under the Makefile's
 * PGO_DIR (gcc) every 64 frames or glFinish calls, since the programs
 * profiled are usually killed rather than left to exit.
 */
#ifdef __clang__
int __llvm_profile_write_file(void);
void __llvm_profile_reset_counters(void);
#define pgo_write() ((void)__llvm_profile_write_file())
#define pgo_reset() __llvm_profile_reset_counters()
#else
/* libgcov: a dump adds the counters to the files, so they start from zero after it */
void __gcov_dump(void);
void __gcov_reset(void);
#define pgo_write() do { __gcov_dump(); __gcov_reset(); } while (0)
#define pgo_reset() __gcov_reset()
#endif

void gl_pgo_tick(void)
{
	static unsigned ticks;
	static time_t reset_at;

	if (!ticks) {
		/* N72_GLES_PGO_SKIP=seconds: count from then on only (a game without its loading) */
		const char *e = getenv("N72_GLES_PGO_SKIP");

		reset_at = e ? time(NULL) + atoi(e) : 0;
	}
	if (reset_at && time(NULL) >= reset_at) {
		pgo_reset();
		reset_at = 0;
	}
	if (!(++ticks & 63))
		pgo_write();
}
#endif

GL_API void GL_APIENTRY glFlush(void)
{
	struct gl_context *c = gl_cur;

	if (c->frame_open) {
		gl_draw_flush_out(c);
		c->be->ops->flush(c->be);
	}
}

GL_API void GL_APIENTRY glFinish(void)
{
	struct gl_context *c = gl_cur;

	gl_pgo_tick();
	if (c->frame_open) {
		gl_draw_flush_out(c);
		c->be->ops->finish(c->be);
	}
	gl_gpu_sync(c);
}

/* Wait for a frame the GPU may still be rendering (asynchronous TA frames). */
void gl_gpu_sync(struct gl_context *c)
{
	if (c && c->be && c->be->ops->sync)
		c->be->ops->sync(c->be);
}

/* ------------------------------------------------------------- queries */

/* Fill v[] with floats for pname; return the count, 0 for an unknown pname. */
static int get_float(struct gl_context *c, GLenum pname, float *v, int *is_int)
{
	int i, u = c->active_texture - GL_TEXTURE0;

	*is_int = 1;
	switch (pname) {
	case GL_MODELVIEW_MATRIX: *is_int = 0; memcpy(v, c->mv[c->mv_sp], 64); return 16;
	case GL_PROJECTION_MATRIX: *is_int = 0; memcpy(v, c->proj[c->proj_sp], 64); return 16;
	case GL_TEXTURE_MATRIX: *is_int = 0; memcpy(v, c->tex[u][c->tex_sp[u]], 64); return 16;
	case GL_MODELVIEW_STACK_DEPTH: v[0] = c->mv_sp + 1; return 1;
	case GL_PROJECTION_STACK_DEPTH: v[0] = c->proj_sp + 1; return 1;
	case GL_TEXTURE_STACK_DEPTH: v[0] = c->tex_sp[u] + 1; return 1;
	case GL_MAX_MODELVIEW_STACK_DEPTH: v[0] = GLES_MV_STACK; return 1;
	case GL_MAX_PROJECTION_STACK_DEPTH: v[0] = GLES_PROJ_STACK; return 1;
	case GL_MAX_TEXTURE_STACK_DEPTH: v[0] = GLES_TEX_STACK; return 1;
	case GL_MATRIX_MODE: v[0] = c->matrix_mode; return 1;
	case GL_VIEWPORT: v[0] = c->vp_x; v[1] = c->vp_y; v[2] = c->vp_w; v[3] = c->vp_h; return 4;
	case GL_DEPTH_RANGE: *is_int = 0; v[0] = c->depth_near; v[1] = c->depth_far; return 2;
	case GL_CURRENT_COLOR: *is_int = 0; memcpy(v, c->color, 16); return 4;
	case GL_CURRENT_NORMAL: *is_int = 0; memcpy(v, c->normal, 12); return 3;
	case GL_CURRENT_TEXTURE_COORDS: *is_int = 0; memcpy(v, c->texcoord[u], 16); return 4;
	case GL_POINT_SIZE: *is_int = 0; v[0] = c->point_size; return 1;
	case GL_LINE_WIDTH: *is_int = 0; v[0] = c->line_width; return 1;
	case GL_CULL_FACE_MODE: v[0] = c->cull_face; return 1;
	case GL_FRONT_FACE: v[0] = c->front_face; return 1;
	case GL_SHADE_MODEL: v[0] = c->shade_model; return 1;
	case GL_DEPTH_FUNC: v[0] = c->depth_func; return 1;
	case GL_DEPTH_WRITEMASK: v[0] = c->depth_mask; return 1;
	case GL_DEPTH_CLEAR_VALUE: *is_int = 0; v[0] = c->clear_depth; return 1;
	case GL_COLOR_CLEAR_VALUE: *is_int = 0; memcpy(v, c->clear_color, 16); return 4;
	case GL_COLOR_WRITEMASK: for (i = 0; i < 4; i++) v[i] = c->color_mask[i]; return 4;
	case GL_BLEND_SRC: v[0] = c->blend_src; return 1;
	case GL_BLEND_DST: v[0] = c->blend_dst; return 1;
	case GL_ALPHA_TEST_FUNC: v[0] = c->alpha_func; return 1;
	case GL_ALPHA_TEST_REF: *is_int = 0; v[0] = c->alpha_ref; return 1;
	case GL_SCISSOR_BOX: v[0] = c->sc_x; v[1] = c->sc_y; v[2] = c->sc_w; v[3] = c->sc_h; return 4;
	case GL_STENCIL_CLEAR_VALUE: v[0] = c->clear_stencil; return 1;
	case GL_STENCIL_FUNC: v[0] = c->stencil_func; return 1;
	case GL_STENCIL_VALUE_MASK: v[0] = (float)c->stencil_val_mask; return 1;
	case GL_STENCIL_REF: v[0] = (float)c->stencil_ref; return 1;
	case GL_STENCIL_FAIL: v[0] = c->stencil_fail; return 1;
	case GL_STENCIL_PASS_DEPTH_FAIL: v[0] = c->stencil_zfail; return 1;
	case GL_STENCIL_PASS_DEPTH_PASS: v[0] = c->stencil_zpass; return 1;
	case GL_STENCIL_WRITEMASK: v[0] = (float)c->stencil_writemask; return 1;
	case GL_LOGIC_OP_MODE: v[0] = c->logic_op; return 1;
	case GL_POLYGON_OFFSET_FACTOR: *is_int = 0; v[0] = c->poly_factor; return 1;
	case GL_POLYGON_OFFSET_UNITS: *is_int = 0; v[0] = c->poly_units; return 1;
	case GL_PERSPECTIVE_CORRECTION_HINT: v[0] = c->hint_perspective; return 1;
	case GL_POINT_SMOOTH_HINT: v[0] = c->hint_point_smooth; return 1;
	case GL_LINE_SMOOTH_HINT: v[0] = c->hint_line_smooth; return 1;
	case GL_FOG_HINT: v[0] = c->hint_fog; return 1;
	case GL_GENERATE_MIPMAP_HINT: v[0] = c->hint_mipmap; return 1;
	case GL_SAMPLE_COVERAGE_VALUE: *is_int = 0; v[0] = c->sample_coverage; return 1;
	case GL_SAMPLE_COVERAGE_INVERT: v[0] = c->sample_invert; return 1;
	case GL_PACK_ALIGNMENT: v[0] = c->pack_align; return 1;
	case GL_UNPACK_ALIGNMENT: v[0] = c->unpack_align; return 1;
	case GL_UNPACK_ROW_LENGTH_EXT: v[0] = c->unpack_row_length; return 1;
	case GL_UNPACK_SKIP_ROWS_EXT: v[0] = c->unpack_skip_rows; return 1;
	case GL_UNPACK_SKIP_PIXELS_EXT: v[0] = c->unpack_skip_pixels; return 1;
	case GL_LIGHT_MODEL_AMBIENT: *is_int = 0; memcpy(v, c->light_model_ambient, 16); return 4;
	case GL_LIGHT_MODEL_TWO_SIDE: v[0] = c->light_two_side; return 1;
	case GL_FOG_MODE: v[0] = c->fog_mode; return 1;
	case GL_FOG_DENSITY: *is_int = 0; v[0] = c->fog_density; return 1;
	case GL_FOG_START: *is_int = 0; v[0] = c->fog_start; return 1;
	case GL_FOG_END: *is_int = 0; v[0] = c->fog_end; return 1;
	case GL_FOG_COLOR: *is_int = 0; memcpy(v, c->fog_color, 16); return 4;
	case GL_POINT_SIZE_MIN: *is_int = 0; v[0] = c->point_size_min; return 1;
	case GL_POINT_SIZE_MAX: *is_int = 0; v[0] = c->point_size_max; return 1;
	case GL_POINT_FADE_THRESHOLD_SIZE: *is_int = 0; v[0] = c->point_fade_threshold; return 1;
	case GL_POINT_DISTANCE_ATTENUATION: *is_int = 0; memcpy(v, c->point_att, 12); return 3;
	case GL_ACTIVE_TEXTURE: v[0] = c->active_texture; return 1;
	case GL_CLIENT_ACTIVE_TEXTURE: v[0] = c->client_active_texture; return 1;
	case GL_TEXTURE_BINDING_2D: v[0] = c->bound[u] ? c->bound[u]->name : 0; return 1;
	case GL_ARRAY_BUFFER_BINDING: v[0] = c->array_buffer; return 1;
	case GL_ELEMENT_ARRAY_BUFFER_BINDING: v[0] = c->element_buffer; return 1;
	case GL_VERTEX_ARRAY_SIZE: v[0] = c->va_vertex.size; return 1;
	case GL_VERTEX_ARRAY_TYPE: v[0] = c->va_vertex.type; return 1;
	case GL_VERTEX_ARRAY_STRIDE: v[0] = c->va_vertex.stride; return 1;
	case GL_VERTEX_ARRAY_BUFFER_BINDING: v[0] = c->va_vertex.buffer; return 1;
	case GL_NORMAL_ARRAY_TYPE: v[0] = c->va_normal.type; return 1;
	case GL_NORMAL_ARRAY_STRIDE: v[0] = c->va_normal.stride; return 1;
	case GL_NORMAL_ARRAY_BUFFER_BINDING: v[0] = c->va_normal.buffer; return 1;
	case GL_COLOR_ARRAY_SIZE: v[0] = c->va_color.size; return 1;
	case GL_COLOR_ARRAY_TYPE: v[0] = c->va_color.type; return 1;
	case GL_COLOR_ARRAY_STRIDE: v[0] = c->va_color.stride; return 1;
	case GL_COLOR_ARRAY_BUFFER_BINDING: v[0] = c->va_color.buffer; return 1;
	case GL_TEXTURE_COORD_ARRAY_SIZE: v[0] = c->va_tex[c->client_active_texture - GL_TEXTURE0].size; return 1;
	case GL_TEXTURE_COORD_ARRAY_TYPE: v[0] = c->va_tex[c->client_active_texture - GL_TEXTURE0].type; return 1;
	case GL_TEXTURE_COORD_ARRAY_STRIDE: v[0] = c->va_tex[c->client_active_texture - GL_TEXTURE0].stride; return 1;
	case GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING: v[0] = c->va_tex[c->client_active_texture - GL_TEXTURE0].buffer; return 1;
	case GL_POINT_SIZE_ARRAY_TYPE_OES: v[0] = c->va_pointsize.type; return 1;
	case GL_POINT_SIZE_ARRAY_STRIDE_OES: v[0] = c->va_pointsize.stride; return 1;
	case GL_POINT_SIZE_ARRAY_BUFFER_BINDING_OES: v[0] = c->va_pointsize.buffer; return 1;
	case GL_MAX_LIGHTS: v[0] = GLES_MAX_LIGHTS; return 1;
	case GL_MAX_CLIP_PLANES: v[0] = GLES_MAX_CLIP_PLANES; return 1;
	case GL_MAX_TEXTURE_SIZE: v[0] = GLES_MAX_TEX_SIZE; return 1;
	case GL_MAX_RENDERBUFFER_SIZE_OES: v[0] = GLES_MAX_RB_SIZE; return 1;
	case GL_FRAMEBUFFER_BINDING_OES: v[0] = c->bound_fb ? (GLint)c->bound_fb->name : 0; return 1;
	case GL_READ_FRAMEBUFFER_BINDING_APPLE: v[0] = c->bound_read_fb ? (GLint)c->bound_read_fb->name : 0; return 1;
	case GL_RENDERBUFFER_BINDING_OES: v[0] = (GLint)c->bound_rb; return 1;
	case GL_MAX_SAMPLES_APPLE: v[0] = 4; return 1;
	case GL_MAX_TEXTURE_UNITS: v[0] = GLES_MAX_TEX_UNITS; return 1;
	case GL_MAX_VIEWPORT_DIMS: v[0] = GLES_MAX_VIEWPORT; v[1] = GLES_MAX_VIEWPORT; return 2;
	case GL_SUBPIXEL_BITS: v[0] = 4; return 1;
	case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: v[0] = 8; return 1;
	case GL_ALPHA_BITS: v[0] = (c->target && c->target->no_alpha) ? 0 : 8; return 1;
	case GL_DEPTH_BITS: v[0] = c->target && c->target->depth_cpu ? 24 : 0; return 1;
	case GL_STENCIL_BITS: v[0] = (c->target && c->target->stencil_cpu) ? 8 : 0; return 1;
	case GL_SAMPLE_BUFFERS: v[0] = (c->target && c->target->samples > 0) ? 1 : 0; return 1;
	case GL_SAMPLES: v[0] = c->target ? c->target->samples : 0; return 1;
	case GL_ALIASED_POINT_SIZE_RANGE: *is_int = 0; v[0] = 1; v[1] = 64; return 2;
	case GL_SMOOTH_POINT_SIZE_RANGE: *is_int = 0; v[0] = 1; v[1] = 1; return 2;
	case GL_ALIASED_LINE_WIDTH_RANGE: *is_int = 0; v[0] = 1; v[1] = 64; return 2;
	case GL_SMOOTH_LINE_WIDTH_RANGE: *is_int = 0; v[0] = 1; v[1] = 1; return 2;
	case GL_NUM_COMPRESSED_TEXTURE_FORMATS: v[0] = 14; return 1;
	case GL_COMPRESSED_TEXTURE_FORMATS:
		v[0] = GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG;
		v[1] = GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG;
		v[2] = GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG;
		v[3] = GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG;
		v[4] = GL_PALETTE4_RGB8_OES;
		v[5] = GL_PALETTE4_RGBA8_OES;
		v[6] = GL_PALETTE4_R5_G6_B5_OES;
		v[7] = GL_PALETTE4_RGBA4_OES;
		v[8] = GL_PALETTE4_RGB5_A1_OES;
		v[9] = GL_PALETTE8_RGB8_OES;
		v[10] = GL_PALETTE8_RGBA8_OES;
		v[11] = GL_PALETTE8_R5_G6_B5_OES;
		v[12] = GL_PALETTE8_RGBA4_OES;
		v[13] = GL_PALETTE8_RGB5_A1_OES;
		return 14;
	case GL_IMPLEMENTATION_COLOR_READ_TYPE_OES: v[0] = GL_UNSIGNED_BYTE; return 1;
	case GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES: v[0] = GL_RGBA; return 1;
	default:
		{
			GLboolean *e = enable_slot(c, pname);

			if (e) {
				v[0] = *e;
				return 1;
			}
		}
		if (pname == GL_VERTEX_ARRAY) { v[0] = c->va_vertex.enabled; return 1; }
		if (pname == GL_NORMAL_ARRAY) { v[0] = c->va_normal.enabled; return 1; }
		if (pname == GL_COLOR_ARRAY) { v[0] = c->va_color.enabled; return 1; }
		if (pname == GL_TEXTURE_COORD_ARRAY) { v[0] = c->va_tex[c->client_active_texture - GL_TEXTURE0].enabled; return 1; }
		if (pname == GL_POINT_SIZE_ARRAY_OES) { v[0] = c->va_pointsize.enabled; return 1; }
		return 0;
	}
}

GL_API void GL_APIENTRY glGetFloatv(GLenum pname, GLfloat *params)
{
	float v[16];
	int is_int, n = get_float(gl_cur, pname, v, &is_int);

	if (!n)
		GL_ERR(GL_INVALID_ENUM);
	memcpy(params, v, n * sizeof(float));
}

GL_API void GL_APIENTRY glGetIntegerv(GLenum pname, GLint *params)
{
	float v[16];
	int i, is_int, n = get_float(gl_cur, pname, v, &is_int);

	if (!n)
		GL_ERR(GL_INVALID_ENUM);
	for (i = 0; i < n; i++) {
		if (is_int)
			params[i] = (GLint)v[i];
		else if (pname == GL_DEPTH_RANGE || pname == GL_COLOR_CLEAR_VALUE ||
			 pname == GL_CURRENT_COLOR || pname == GL_DEPTH_CLEAR_VALUE ||
			 pname == GL_ALPHA_TEST_REF)
			params[i] = (GLint)floorf(v[i] * 2147483647.f);	/* colours/depths map [0,1] (and [-1,1]) to the int range */
		else
			params[i] = (GLint)(v[i] < 0 ? v[i] - 0.5f : v[i] + 0.5f);
	}
}

GL_API void GL_APIENTRY glGetBooleanv(GLenum pname, GLboolean *params)
{
	float v[16];
	int i, is_int, n = get_float(gl_cur, pname, v, &is_int);

	if (!n)
		GL_ERR(GL_INVALID_ENUM);
	for (i = 0; i < n; i++)
		params[i] = v[i] != 0.f;
}

static int is_enum_pname(GLenum pname)
{
	switch (pname) {
	case GL_MATRIX_MODE: case GL_CULL_FACE_MODE: case GL_FRONT_FACE: case GL_SHADE_MODEL:
	case GL_DEPTH_FUNC: case GL_BLEND_SRC: case GL_BLEND_DST: case GL_ALPHA_TEST_FUNC:
	case GL_STENCIL_FUNC: case GL_STENCIL_FAIL: case GL_STENCIL_PASS_DEPTH_FAIL:
	case GL_STENCIL_PASS_DEPTH_PASS:
	case GL_LOGIC_OP_MODE: case GL_PERSPECTIVE_CORRECTION_HINT: case GL_POINT_SMOOTH_HINT:
	case GL_LINE_SMOOTH_HINT: case GL_FOG_HINT: case GL_GENERATE_MIPMAP_HINT:
	case GL_FOG_MODE: case GL_ACTIVE_TEXTURE: case GL_CLIENT_ACTIVE_TEXTURE:
	case GL_VERTEX_ARRAY_TYPE: case GL_NORMAL_ARRAY_TYPE: case GL_COLOR_ARRAY_TYPE:
	case GL_TEXTURE_COORD_ARRAY_TYPE: case GL_POINT_SIZE_ARRAY_TYPE_OES:
	case GL_COMPRESSED_TEXTURE_FORMATS: case GL_IMPLEMENTATION_COLOR_READ_TYPE_OES:
	case GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES:
		return 1;
	default:
		return 0;
	}
}

GL_API void GL_APIENTRY glGetFixedv(GLenum pname, GLfixed *params)
{
	float v[16];
	int i, is_int, n = get_float(gl_cur, pname, v, &is_int);

	if (!n)
		GL_ERR(GL_INVALID_ENUM);
	if (is_int && is_enum_pname(pname)) {
		for (i = 0; i < n; i++)
			params[i] = (GLfixed)(GLint)v[i];
	} else {
		for (i = 0; i < n; i++)
			params[i] = gl_f2x(v[i]);
	}
}

GL_API void GL_APIENTRY glGetPointerv(GLenum pname, void **params)
{
	struct gl_context *c = gl_cur;

	switch (pname) {
	case GL_VERTEX_ARRAY_POINTER: *params = (void *)c->va_vertex.ptr; break;
	case GL_NORMAL_ARRAY_POINTER: *params = (void *)c->va_normal.ptr; break;
	case GL_COLOR_ARRAY_POINTER: *params = (void *)c->va_color.ptr; break;
	case GL_TEXTURE_COORD_ARRAY_POINTER:
		*params = (void *)c->va_tex[c->client_active_texture - GL_TEXTURE0].ptr; break;
	case GL_POINT_SIZE_ARRAY_POINTER_OES: *params = (void *)c->va_pointsize.ptr; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

/* fixed-point entry points for the state above */
GL_API void GL_APIENTRY glClearColorx(GLclampx r, GLclampx g, GLclampx b, GLclampx a)
{
	glClearColor(X_TO_F(r), X_TO_F(g), X_TO_F(b), X_TO_F(a));
}
GL_API void GL_APIENTRY glClearDepthx(GLclampx d) { glClearDepthf(X_TO_F(d)); }
GL_API void GL_APIENTRY glDepthRangex(GLclampx n, GLclampx f) { glDepthRangef(X_TO_F(n), X_TO_F(f)); }
GL_API void GL_APIENTRY glAlphaFuncx(GLenum f, GLclampx r) { glAlphaFunc(f, X_TO_F(r)); }
GL_API void GL_APIENTRY glLineWidthx(GLfixed w) { glLineWidth(X_TO_F(w)); }
GL_API void GL_APIENTRY glPointSizex(GLfixed s) { glPointSize(X_TO_F(s)); }
GL_API void GL_APIENTRY glPolygonOffsetx(GLfixed f, GLfixed u) { glPolygonOffset(X_TO_F(f), X_TO_F(u)); }
GL_API void GL_APIENTRY glSampleCoveragex(GLclampx v, GLboolean i) { glSampleCoverage(X_TO_F(v), i); }
GL_API void GL_APIENTRY glPointParameterx(GLenum p, GLfixed v) { glPointParameterf(p, X_TO_F(v)); }
GL_API void GL_APIENTRY glPointParameterxv(GLenum p, const GLfixed *v)
{
	float f[3] = { X_TO_F(v[0]), 0, 0 };

	if (p == GL_POINT_DISTANCE_ATTENUATION) {
		f[1] = X_TO_F(v[1]);
		f[2] = X_TO_F(v[2]);
	}
	glPointParameterfv(p, f);
}
GL_API void GL_APIENTRY glClipPlanex(GLenum p, const GLfixed *eq)
{
	float f[4] = { X_TO_F(eq[0]), X_TO_F(eq[1]), X_TO_F(eq[2]), X_TO_F(eq[3]) };

	glClipPlanef(p, f);
}
GL_API void GL_APIENTRY glGetClipPlanex(GLenum p, GLfixed *eq)
{
	float f[4] = { 0 };
	GLenum err = gl_cur->error;
	int i;

	glGetClipPlanef(p, f);
	if (gl_cur->error != err)
		return;
	for (i = 0; i < 4; i++)
		eq[i] = gl_f2x(f[i]);
}

/* the "no context" context: errors are swallowed, nothing draws */
void gl_make_none_current(void)
{
	if (tls_null_init && tls_null_ctx.sh)
		gl_context_destroy(&tls_null_ctx);
	gl_context_init(&tls_null_ctx);
	tls_null_init = 1;
	gl_set_cur(&tls_null_ctx);
}

void gl_release_thread(void)
{
	if (tls_null_init) {
		gl_context_destroy(&tls_null_ctx);
		tls_null_init = 0;
	}
	gl_set_cur(&fallback_null_ctx);
}

__attribute__((constructor)) static void init_null_ctx(void)
{
	gl_context_init(&fallback_null_ctx);
	gl_make_none_current();
}
