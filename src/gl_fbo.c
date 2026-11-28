/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: GL_OES_framebuffer_object (with GL_OES_rgb8_rgba8, GL_OES_depth24).
 *
 * A framebuffer object's target is a be_target like a window surface's, so
 * the backends draw into it unchanged:
 *   - colour: a renderbuffer (render target memory from EGL's platform layer,
 *     ARGB8888, like a pbuffer) or level 0 of a texture (re-laid-out linear,
 *     ARGB8888 and uncached when attached: gl_tex_make_rt);
 *   - depth: a depth renderbuffer (the MBX tile depth buffer, sized for the
 *     colour attachment's dimensions).
 * FBO targets have y_up set: row 0 is the bottom, as GL defines texture and
 * renderbuffer contents, so a texture rendered to samples the right way up
 * and glReadPixels/glCopyTexImage2D read GL rows directly.
 *
 * Stencil renderbuffers are accepted (STENCIL_INDEX8) but there is no stencil
 * hardware path, as for window surfaces.
 */
#include <stdlib.h>
#include <string.h>
#include "gl_context.h"

/* ---------------------------------------------------------- name tables */

static struct gl_renderbuffer *rb_lookup(struct gl_context *c, GLuint name)
{
	struct gl_renderbuffer *r;

	for (r = name ? c->rb_hash[name & 15] : NULL; r; r = r->next)
		if (r->name == name)
			return r;
	return NULL;
}

static struct gl_framebuffer *fb_lookup(struct gl_context *c, GLuint name)
{
	struct gl_framebuffer *f;

	for (f = name ? c->fb_hash[name & 15] : NULL; f; f = f->next)
		if (f->name == name)
			return f;
	return NULL;
}

static struct gl_renderbuffer *rb_create(struct gl_context *c, GLuint name)
{
	struct gl_renderbuffer *r = calloc(1, sizeof(*r));

	if (!r)
		return NULL;
	r->name = name;
	r->next = c->rb_hash[name & 15];
	c->rb_hash[name & 15] = r;
	return r;
}

static struct gl_framebuffer *fb_create(struct gl_context *c, GLuint name)
{
	struct gl_framebuffer *f = calloc(1, sizeof(*f));

	if (!f)
		return NULL;
	f->name = name;
	f->dirty = 1;
	f->next = c->fb_hash[name & 15];
	c->fb_hash[name & 15] = f;
	return f;
}

static int is_depth_format(GLenum f)
{
	return f == GL_DEPTH_COMPONENT16_OES || f == GL_DEPTH_COMPONENT24_OES;
}

static int is_color_format(GLenum f)
{
	return f == GL_RGBA4_OES || f == GL_RGB5_A1_OES || f == GL_RGB565_OES ||
	       f == GL_RGBA8_OES || f == GL_RGB8_OES;
}

static void rb_release(struct gl_context *c, struct gl_renderbuffer *r)
{
	if (!c->rt_ops)
		return;
	if (r->store.cpu || r->store.depth_cpu)
		gl_gpu_sync(c);
	if (r->store.cpu)
		c->rt_ops->color_free(c->rt_opaque, &r->store);
	if (r->store.depth_cpu)
		c->rt_ops->depth_free(c->rt_opaque, &r->store);
	if (r->store.stencil_cpu && c->rt_ops->stencil_free)
		c->rt_ops->stencil_free(c->rt_opaque, &r->store);
	memset(&r->store, 0, sizeof(r->store));
	r->format = 0;
	r->w = r->h = 0;
	r->samples = r->scale_x = r->scale_y = 0;
}

/* Everything that renders into or samples an attachment must see it settled:
 * end the open frame before attachments or bindings change. */
static void settle(struct gl_context *c)
{
	gl_end_frame(c, 0);
}

static void mark_fbs_using(struct gl_context *c, GLuint rb, GLuint tex)
{
	int i;
	struct gl_framebuffer *f;

	for (i = 0; i < 16; i++)
		for (f = c->fb_hash[i]; f; f = f->next)
			if ((rb && (f->color_rb == rb || f->depth_rb == rb || f->stencil_rb == rb)) ||
			    (tex && f->color_tex == tex))
				f->dirty = 1;
}

/* Point drawing at the bound framebuffer (or the window). */
static void retarget(struct gl_context *c)
{
	struct be_target *t = c->bound_fb ? (c->bound_fb->status == GL_FRAMEBUFFER_COMPLETE_OES ?
					     &c->bound_fb->target : NULL) : c->win_target;

	if (t != c->target) {
		gl_end_frame(c, 0);
		c->target = t;
	}
	gl_viewport_update(c);
	c->state_dirty |= 2;
}

/* Rebuild f->target from its attachments and decide completeness. */
static void compose(struct gl_context *c, struct gl_framebuffer *f)
{
	struct gl_renderbuffer *crb = rb_lookup(c, f->color_rb), *drb = rb_lookup(c, f->depth_rb);
	struct gl_renderbuffer *srb = rb_lookup(c, f->stencil_rb);
	struct gl_texture *tex = f->color_tex ? gl_tex_lookup(c, f->color_tex) : NULL;
	struct be_target *t = &f->target;
	int w = 0, h = 0, samples = 0, sx = 1, sy = 1;

	f->dirty = 0;
	f->win_gen = 0;
	memset(t, 0, sizeof(*t));
	t->y_up = 1;
	if (!crb && !tex) {
		f->status = GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT_OES;
		return;
	}
	if (crb && crb->win && crb->format && crb->win->cpu &&
	    ((crb->win_rot & 1)
		 ? (crb->win->width == (uint32_t)crb->h && crb->win->height == (uint32_t)crb->w)
		 : (crb->win->width == (uint32_t)crb->w && crb->win->height == (uint32_t)crb->h))) {
		/* window-backed: the window's current buffer, in its (y down) order */
		t->cpu = crb->win->cpu;
		t->gpu = crb->win->gpu;
		t->handle = crb->win->handle;
		t->stride = crb->win->stride;
		t->cached = crb->win->cached;
		t->undefined = crb->win->undefined;
		t->no_alpha = crb->win->no_alpha;
		crb->win->undefined = 0;	/* the framebuffer owns the buffer's first scene now */
		t->y_up = 0;
		t->rot = crb->win_rot;
		f->win_gen = __atomic_load_n(&gl_window_gen, __ATOMIC_RELAXED) | 1;
		w = crb->w;
		h = crb->h;
	} else if (crb) {
		if (!crb->format || !crb->store.cpu) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
			return;
		}
		t->cpu = crb->store.cpu;
		t->gpu = crb->store.gpu;
		t->handle = crb->store.handle;
		t->stride = crb->store.stride;
		t->cached = crb->store.cached;
		t->no_alpha = (crb->format == GL_RGB8_OES || crb->format == GL_RGB565_OES);
		w = crb->w;
		h = crb->h;
		samples = crb->samples;
		sx = crb->scale_x > 1 ? crb->scale_x : 1;
		sy = crb->scale_y > 1 ? crb->scale_y : 1;
	} else {
		if (!(tex->store || tex->evicted) || !tex->w || !tex->h || f->color_level != 0) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
			return;
		}
		if (!tex->rt && gl_tex_make_rt(c, tex)) {
			f->status = GL_FRAMEBUFFER_UNSUPPORTED_OES;
			return;
		}
		t->cpu = tex->store;
		t->gpu = tex->gpu;
		t->handle = tex->handle;
		t->stride = (uint32_t)(tex->sw < 16 ? 16 : tex->sw) * 4;
		t->ext = &tex->ext;
		t->no_alpha = (tex->texclass == BE_TEXCLASS_RGB);
		w = tex->w;
		h = tex->h;
	}
	t->samples = samples;
	t->scale_x = sx;
	t->scale_y = sy;
	if (t->rot & 1) {
		t->width = (uint32_t)h * (uint32_t)sy;
		t->height = (uint32_t)w * (uint32_t)sx;
	} else {
		t->width = (uint32_t)w * (uint32_t)sx;
		t->height = (uint32_t)h * (uint32_t)sy;
	}
	if (drb) {
		if (!drb->format || !drb->store.depth_cpu) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
			return;
		}
		if (drb->w != w || drb->h != h) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_OES;
			return;
		}
		if (drb->samples != samples) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_MULTISAMPLE_APPLE;
			return;
		}
		if (t->rot & 1) {
			uint32_t need = ((t->width + 15) / 16 * 2) * ((t->height + 15) / 16) * 512;

			if (drb->store.depth_size < need) {
				f->status = GL_FRAMEBUFFER_UNSUPPORTED_OES;
				return;
			}
		}
		t->depth_cpu = drb->store.depth_cpu;
		t->depth_gpu = drb->store.depth_gpu;
		t->depth_handle = drb->store.depth_handle;
		t->depth_size = drb->store.depth_size;
	}
	if (srb) {
		if (!srb->format || srb->format != GL_STENCIL_INDEX8_OES) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT_OES;
			return;
		}
		if (srb->w != w || srb->h != h) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_OES;
			return;
		}
		if (srb->samples != samples) {
			f->status = GL_FRAMEBUFFER_INCOMPLETE_MULTISAMPLE_APPLE;
			return;
		}
		t->stencil_cpu = srb->store.stencil_cpu;
	}
	f->status = GL_FRAMEBUFFER_COMPLETE_OES;
}

void gl_fbo_validate(struct gl_context *c)
{
	if (c->bound_fb && c->bound_fb->dirty) {
		settle(c);	/* the open frame must not see the target change under it */
		compose(c, c->bound_fb);
		retarget(c);
	}
	if (c->bound_read_fb && c->bound_read_fb != c->bound_fb && c->bound_read_fb->dirty)
		compose(c, c->bound_read_fb);
}

/* ------------------------------------------------------------ EGL side */

unsigned gl_window_gen = 2;	/* even; a composed window-backed FBO records it | 1 */

/* Do draws go to the window surface's buffer (no framebuffer object, or a window-backed one)? */
int gl_fbo_on_window(struct gl_context *c)
{
	struct gl_framebuffer *f = c->bound_fb;
	struct gl_renderbuffer *crb;

	if (!f)
		return 1;
	crb = rb_lookup(c, f->color_rb);
	return crb && crb->win;
}

void gl_fbo_window_check(struct gl_context *c)
{
	struct gl_framebuffer *f = c->bound_fb;

	if (f && f->win_gen && f->win_gen != (__atomic_load_n(&gl_window_gen, __ATOMIC_RELAXED) | 1)) {
		f->dirty = 1;
		gl_fbo_validate(c);
	}
}

void gl_set_window_target(struct gl_context *c, struct be_target *t)
{
	c->win_target = t;
	if (!c->bound_fb)
		c->target = t;
}

void gl_fbo_texture_deleted(struct gl_context *c, struct gl_texture *t)
{
	int i;
	struct gl_framebuffer *f;

	/* GL: deleting an attached texture detaches it from the bound FBO; we
	 * detach it everywhere (its storage is gone). */
	for (i = 0; i < 16; i++)
		for (f = c->fb_hash[i]; f; f = f->next)
			if (f->color_tex == t->name) {
				if (f == c->bound_fb)
					settle(c);
				f->color_tex = 0;
				f->dirty = 1;
			}
	gl_fbo_validate(c);
}

void gl_fbo_texture_respecified(struct gl_context *c, struct gl_texture *t)
{
	mark_fbs_using(c, 0, t->name);
	gl_fbo_validate(c);
}

void gl_fbo_destroy_all(struct gl_context *c)
{
	int i;

	for (i = 0; i < 16; i++) {
		while (c->rb_hash[i]) {
			struct gl_renderbuffer *r = c->rb_hash[i];

			c->rb_hash[i] = r->next;
			rb_release(c, r);
			free(r);
		}
		while (c->fb_hash[i]) {
			struct gl_framebuffer *f = c->fb_hash[i];

			c->fb_hash[i] = f->next;
			free(f);
		}
	}
	c->bound_fb = c->bound_read_fb = NULL;
	c->bound_rb = 0;
	c->target = c->win_target;
}

GL_API void GL_APIENTRY glResolveMultisampleFramebufferAPPLE(void)
{
	struct gl_context *c = gl_cur;
	struct be_target *src, *dst;
	uint32_t sw, sh, dw, dh;

	if (!c || !c->be || !c->be->ops->resolve_msaa)
		return;
	gl_fbo_validate(c);
	src = c->bound_read_fb ? (c->bound_read_fb->status == GL_FRAMEBUFFER_COMPLETE_OES ?
				  &c->bound_read_fb->target : NULL) : c->win_target;
	dst = c->bound_fb ? (c->bound_fb->status == GL_FRAMEBUFFER_COMPLETE_OES ?
			     &c->bound_fb->target : NULL) : c->win_target;
	if (!src || !dst)
		GL_ERR(GL_INVALID_FRAMEBUFFER_OPERATION_OES);
	if (src == dst)
		return;
	sw = src->width / (uint32_t)target_sx(src);
	sh = src->height / (uint32_t)target_sy(src);
	dw = dst->width / (uint32_t)target_sx(dst);
	dh = dst->height / (uint32_t)target_sy(dst);
	if (sw != dw || sh != dh || dst->samples > 0)
		GL_ERR(GL_INVALID_OPERATION);
	if (c->frame_open && (c->target == src || c->target == dst))
		gl_end_frame(c, 0);
	c->be->ops->resolve_msaa(c->be, src, dst);
}

/* -------------------------------------------------------- renderbuffers */

GL_API void GL_APIENTRY glGenRenderbuffersOES(GLsizei n, GLuint *names)
{
	struct gl_context *c = gl_cur;
	GLsizei i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	for (i = 0; i < n; i++) {
		/* the lowest free name (next_rb_name: the lowest that may be free): see glGenTextures */
		GLuint name = c->next_rb_name ? c->next_rb_name : 1;
		struct gl_renderbuffer *r;

		while (rb_lookup(c, name))
			name++;
		r = rb_create(c, name);
		if (!r)
			GL_ERR(GL_OUT_OF_MEMORY);
		r->gen_only = 1;
		c->next_rb_name = name + 1;
		names[i] = name;
	}
}

GL_API GLboolean GL_APIENTRY glIsRenderbufferOES(GLuint name)
{
	struct gl_renderbuffer *r = name ? rb_lookup(gl_cur, name) : NULL;

	return r && !r->gen_only ? GL_TRUE : GL_FALSE;
}

GL_API void GL_APIENTRY glBindRenderbufferOES(GLenum target, GLuint name)
{
	struct gl_context *c = gl_cur;

	if (target != GL_RENDERBUFFER_OES)
		GL_ERR(GL_INVALID_ENUM);
	if (name) {
		struct gl_renderbuffer *r = rb_lookup(c, name);

		if (!r)
			r = rb_create(c, name);
		if (!r)
			GL_ERR(GL_OUT_OF_MEMORY);
		r->gen_only = 0;
	}
	c->bound_rb = name;
}

GL_API void GL_APIENTRY glDeleteRenderbuffersOES(GLsizei n, const GLuint *names)
{
	struct gl_context *c = gl_cur;
	GLsizei i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	for (i = 0; i < n; i++) {
		struct gl_renderbuffer **pp, *r = rb_lookup(c, names[i]);
		struct gl_framebuffer *f;
		int k;

		if (!r)
			continue;
		if (c->bound_fb && (c->bound_fb->color_rb == r->name || c->bound_fb->depth_rb == r->name ||
				    c->bound_fb->stencil_rb == r->name))
			settle(c);
		/* detach from the bound framebuffer (GL) and, since the storage goes,
		 * from every other one too */
		for (k = 0; k < 16; k++)
			for (f = c->fb_hash[k]; f; f = f->next) {
				if (f->color_rb == r->name)
					f->color_rb = 0, f->dirty = 1;
				if (f->depth_rb == r->name)
					f->depth_rb = 0, f->dirty = 1;
				if (f->stencil_rb == r->name)
					f->stencil_rb = 0, f->dirty = 1;
			}
		if (c->bound_rb == r->name)
			c->bound_rb = 0;
		for (pp = &c->rb_hash[r->name & 15]; *pp != r; pp = &(*pp)->next)
			;
		*pp = r->next;
		rb_release(c, r);
		if (r->name < c->next_rb_name)
			c->next_rb_name = r->name;
		free(r);
	}
	gl_fbo_validate(c);
}

static void rb_storage(struct gl_context *c, GLenum target, GLsizei samples, GLenum format,
		       GLsizei w, GLsizei h)
{
	struct gl_renderbuffer *r = rb_lookup(c, c->bound_rb);
	int eff = 0, sx = 1, sy = 1;

	if (target != GL_RENDERBUFFER_OES)
		GL_ERR(GL_INVALID_ENUM);
	if (!is_color_format(format) && !is_depth_format(format) && format != GL_STENCIL_INDEX8_OES)
		GL_ERR(GL_INVALID_ENUM);
	if (w < 0 || h < 0 || w > GLES_MAX_RB_SIZE || h > GLES_MAX_RB_SIZE || samples < 0 || samples > 4)
		GL_ERR(GL_INVALID_VALUE);
	if (!r)
		GL_ERR(GL_INVALID_OPERATION);
	if (!c->rt_ops)
		GL_ERR(GL_OUT_OF_MEMORY);
	if (samples >= 3) {
		eff = 4; sx = 2; sy = 2;
	} else if (samples == 2) {
		eff = 2; sx = 2; sy = 1;
	}
	if ((c->bound_fb && (c->bound_fb->color_rb == r->name || c->bound_fb->depth_rb == r->name ||
			     c->bound_fb->stencil_rb == r->name)) ||
	    (c->bound_read_fb && (c->bound_read_fb->color_rb == r->name || c->bound_read_fb->depth_rb == r->name ||
				  c->bound_read_fb->stencil_rb == r->name)))
		settle(c);
	rb_release(c, r);
	if (w && h) {
		uint32_t sw = (uint32_t)w * (uint32_t)sx, sh = (uint32_t)h * (uint32_t)sy;
		int err;

		if (is_color_format(format)) {
			err = c->rt_ops->color_alloc(c->rt_opaque, &r->store, sw, sh);
		} else if (is_depth_format(format)) {
			memset(&r->store, 0, sizeof(r->store));
			r->store.width = sw;
			r->store.height = sh;
			err = c->rt_ops->depth_alloc(c->rt_opaque, &r->store);
		} else if (c->rt_ops->stencil_alloc) {
			memset(&r->store, 0, sizeof(r->store));
			r->store.width = sw;
			r->store.height = sh;
			err = c->rt_ops->stencil_alloc(c->rt_opaque, &r->store);
		} else {
			err = 0;
		}
		if (err) {
			memset(&r->store, 0, sizeof(r->store));
			mark_fbs_using(c, r->name, 0);
			gl_fbo_validate(c);
			GL_ERR(GL_OUT_OF_MEMORY);
		}
	}
	r->format = format;
	r->w = w;
	r->h = h;
	r->samples = eff;
	r->scale_x = sx;
	r->scale_y = sy;
	mark_fbs_using(c, r->name, 0);
	gl_fbo_validate(c);
}

GL_API void GL_APIENTRY glRenderbufferStorageOES(GLenum target, GLenum format, GLsizei w, GLsizei h)
{
	rb_storage(gl_cur, target, 0, format, w, h);
}

GL_API void GL_APIENTRY glRenderbufferStorageMultisampleAPPLE(GLenum target, GLsizei samples, GLenum format,
							     GLsizei w, GLsizei h)
{
	rb_storage(gl_cur, target, samples, format, w, h);
}

GL_API void GL_APIENTRY glGetRenderbufferParameterivOES(GLenum target, GLenum pname, GLint *v)
{
	struct gl_context *c = gl_cur;
	struct gl_renderbuffer *r = rb_lookup(c, c->bound_rb);
	int col = 0, d = 0, s = 0, rr = 0, g = 0, b = 0, a = 0;

	if (target != GL_RENDERBUFFER_OES)
		GL_ERR(GL_INVALID_ENUM);
	if (!r)
		GL_ERR(GL_INVALID_OPERATION);
	switch (r->format) {
	case GL_RGBA8_OES: rr = g = b = a = 8; col = 1; break;
	case GL_RGB8_OES: rr = g = b = 8; col = 1; break;
	/* stored as ARGB8888 whatever was asked; report what was asked */
	case GL_RGB565_OES: rr = 5; g = 6; b = 5; col = 1; break;
	case GL_RGBA4_OES: rr = g = b = a = 4; col = 1; break;
	case GL_RGB5_A1_OES: rr = g = b = 5; a = 1; col = 1; break;
	case GL_DEPTH_COMPONENT16_OES: d = 16; break;
	case GL_DEPTH_COMPONENT24_OES: d = 24; break;
	case GL_STENCIL_INDEX8_OES: s = r->store.stencil_cpu ? 8 : 0; break;
	}
	(void)col;
	switch (pname) {
	case GL_RENDERBUFFER_WIDTH_OES: *v = r->w; break;
	case GL_RENDERBUFFER_HEIGHT_OES: *v = r->h; break;
	case GL_RENDERBUFFER_INTERNAL_FORMAT_OES: *v = r->format ? (GLint)r->format : GL_RGBA4_OES; break;
	case GL_RENDERBUFFER_RED_SIZE_OES: *v = rr; break;
	case GL_RENDERBUFFER_GREEN_SIZE_OES: *v = g; break;
	case GL_RENDERBUFFER_BLUE_SIZE_OES: *v = b; break;
	case GL_RENDERBUFFER_ALPHA_SIZE_OES: *v = a; break;
	case GL_RENDERBUFFER_DEPTH_SIZE_OES: *v = d; break;
	case GL_RENDERBUFFER_STENCIL_SIZE_OES: *v = s; break;
	case GL_RENDERBUFFER_SAMPLES_APPLE: *v = r->samples; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

/* --------------------------------------------------------- framebuffers */

GL_API void GL_APIENTRY glGenFramebuffersOES(GLsizei n, GLuint *names)
{
	struct gl_context *c = gl_cur;
	GLsizei i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	for (i = 0; i < n; i++) {
		/* the lowest free name, as for renderbuffers */
		GLuint name = c->next_fb_name ? c->next_fb_name : 1;
		struct gl_framebuffer *f;

		while (fb_lookup(c, name))
			name++;
		f = fb_create(c, name);
		if (!f)
			GL_ERR(GL_OUT_OF_MEMORY);
		f->gen_only = 1;
		c->next_fb_name = name + 1;
		names[i] = name;
	}
}

GL_API GLboolean GL_APIENTRY glIsFramebufferOES(GLuint name)
{
	struct gl_framebuffer *f = name ? fb_lookup(gl_cur, name) : NULL;

	return f && !f->gen_only ? GL_TRUE : GL_FALSE;
}

static struct gl_framebuffer **fb_target_slot(struct gl_context *c, GLenum target)
{
	if (target == GL_FRAMEBUFFER_OES || target == GL_DRAW_FRAMEBUFFER_APPLE)
		return &c->bound_fb;
	if (target == GL_READ_FRAMEBUFFER_APPLE)
		return &c->bound_read_fb;
	return NULL;
}

GL_API void GL_APIENTRY glBindFramebufferOES(GLenum target, GLuint name)
{
	struct gl_context *c = gl_cur;
	struct gl_framebuffer *f = NULL;

	if (target != GL_FRAMEBUFFER_OES && target != GL_DRAW_FRAMEBUFFER_APPLE && target != GL_READ_FRAMEBUFFER_APPLE)
		GL_ERR(GL_INVALID_ENUM);
	if (name) {
		f = fb_lookup(c, name);
		if (!f && !(f = fb_create(c, name)))
			GL_ERR(GL_OUT_OF_MEMORY);
		f->gen_only = 0;
	}
	if (target == GL_READ_FRAMEBUFFER_APPLE) {
		c->bound_read_fb = f;
		if (f && f->dirty)
			compose(c, f);
		return;
	}
	if (target == GL_FRAMEBUFFER_OES)
		c->bound_read_fb = f;
	if (f == c->bound_fb)
		return;
	settle(c);
	c->bound_fb = f;
	if (f && f->dirty)
		compose(c, f);
	retarget(c);
}

GL_API void GL_APIENTRY glDeleteFramebuffersOES(GLsizei n, const GLuint *names)
{
	struct gl_context *c = gl_cur;
	GLsizei i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	for (i = 0; i < n; i++) {
		struct gl_framebuffer **pp, *f = fb_lookup(c, names[i]);

		if (!f)
			continue;
		if (f == c->bound_fb) {
			settle(c);
			c->bound_fb = NULL;
			retarget(c);
		}
		if (f == c->bound_read_fb)
			c->bound_read_fb = NULL;
		for (pp = &c->fb_hash[f->name & 15]; *pp != f; pp = &(*pp)->next)
			;
		*pp = f->next;
		if (f->name < c->next_fb_name)
			c->next_fb_name = f->name;
		free(f);
	}
}

GL_API GLenum GL_APIENTRY glCheckFramebufferStatusOES(GLenum target)
{
	struct gl_context *c = gl_cur;
	struct gl_framebuffer **slot = fb_target_slot(c, target);

	if (!slot)
		GL_ERR_RET(GL_INVALID_ENUM, 0);
	if (!*slot)
		return GL_FRAMEBUFFER_COMPLETE_OES;
	gl_fbo_validate(c);
	return (*slot)->status;
}

GL_API void GL_APIENTRY glFramebufferRenderbufferOES(GLenum target, GLenum attachment, GLenum rbtarget,
						     GLuint rb)
{
	struct gl_context *c = gl_cur;
	struct gl_framebuffer **slot = fb_target_slot(c, target);
	struct gl_framebuffer *f;

	if (!slot || (rb && rbtarget != GL_RENDERBUFFER_OES))
		GL_ERR(GL_INVALID_ENUM);
	f = *slot;
	if (!f || (rb && !rb_lookup(c, rb)))
		GL_ERR(GL_INVALID_OPERATION);
	if (f == c->bound_fb)
		settle(c);
	switch (attachment) {
	case GL_COLOR_ATTACHMENT0_OES:
		f->color_rb = rb;
		f->color_tex = 0;
		break;
	case GL_DEPTH_ATTACHMENT_OES:
		f->depth_rb = rb;
		break;
	case GL_STENCIL_ATTACHMENT_OES:
		f->stencil_rb = rb;
		break;
	default:
		GL_ERR(GL_INVALID_ENUM);
	}
	f->dirty = 1;
	gl_fbo_validate(c);
}

GL_API void GL_APIENTRY glFramebufferTexture2DOES(GLenum target, GLenum attachment, GLenum textarget,
						  GLuint texture, GLint level)
{
	struct gl_context *c = gl_cur;
	struct gl_framebuffer **slot = fb_target_slot(c, target);
	struct gl_framebuffer *f;

	if (!slot || (texture && textarget != GL_TEXTURE_2D))
		GL_ERR(GL_INVALID_ENUM);
	if (attachment != GL_COLOR_ATTACHMENT0_OES)
		GL_ERR(attachment == GL_DEPTH_ATTACHMENT_OES || attachment == GL_STENCIL_ATTACHMENT_OES ?
		       GL_INVALID_OPERATION : GL_INVALID_ENUM);	/* no depth textures */
	f = *slot;
	if (!f || (texture && !gl_tex_lookup(c, texture)))
		GL_ERR(GL_INVALID_OPERATION);
	if (level != 0 && texture)
		GL_ERR(GL_INVALID_VALUE);
	if (f == c->bound_fb)
		settle(c);
	f->color_tex = texture;
	f->color_level = 0;
	if (texture)
		f->color_rb = 0;
	f->dirty = 1;
	gl_fbo_validate(c);
}

GL_API void GL_APIENTRY glGetFramebufferAttachmentParameterivOES(GLenum target, GLenum attachment,
								 GLenum pname, GLint *v)
{
	struct gl_context *c = gl_cur;
	struct gl_framebuffer **slot = fb_target_slot(c, target);
	struct gl_framebuffer *f;
	GLenum type = GL_NONE_OES;
	GLuint name = 0;

	if (!slot)
		GL_ERR(GL_INVALID_ENUM);
	f = *slot;
	if (!f)
		GL_ERR(GL_INVALID_OPERATION);
	switch (attachment) {
	case GL_COLOR_ATTACHMENT0_OES:
		if (f->color_rb)
			type = GL_RENDERBUFFER_OES, name = f->color_rb;
		else if (f->color_tex)
			type = GL_TEXTURE, name = f->color_tex;
		break;
	case GL_DEPTH_ATTACHMENT_OES:
		if (f->depth_rb)
			type = GL_RENDERBUFFER_OES, name = f->depth_rb;
		break;
	case GL_STENCIL_ATTACHMENT_OES:
		if (f->stencil_rb)
			type = GL_RENDERBUFFER_OES, name = f->stencil_rb;
		break;
	default:
		GL_ERR(GL_INVALID_ENUM);
	}
	switch (pname) {
	case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES: *v = (GLint)type; break;
	case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_OES:
		if (type == GL_NONE_OES)
			GL_ERR(GL_INVALID_ENUM);
		*v = (GLint)name;
		break;
	case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_OES:
		if (type != GL_TEXTURE)
			GL_ERR(GL_INVALID_ENUM);
		*v = f->color_level;
		break;
	default:
		GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glGenerateMipmapOES(GLenum target)
{
	struct gl_context *c = gl_cur;
	struct gl_texture *t = c->bound[c->active_texture - GL_TEXTURE0];

	if (target != GL_TEXTURE_2D)
		GL_ERR(GL_INVALID_ENUM);
	if (!t)
		t = &c->default_tex[c->active_texture - GL_TEXTURE0];
	if (!t->store)
		GL_ERR(GL_INVALID_OPERATION);
	if (c->bound_fb && c->bound_fb->color_tex == t->name)
		gl_end_frame(c, 1);
	gl_tex_generate_mipmap(c, t);
}

/*
 * GL_EXT_discard_framebuffer: the colour contents are not needed any more
 * (applications call it before or after presenting), so the next scene on the
 * target need not load them. A scene still open keeps its draws: discarding
 * then only applies to depth, which a new scene never loads anyway.
 */
GL_API void GL_APIENTRY glDiscardFramebufferEXT(GLenum target, GLsizei n, const GLenum *attachments)
{
	struct gl_context *c = gl_cur;
	struct be_target *t;
	GLsizei i;

	if (!c)
		return;
	if (target != GL_FRAMEBUFFER_OES)
		GL_ERR(GL_INVALID_ENUM);
	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	t = c->bound_fb ? (c->bound_fb->status == GL_FRAMEBUFFER_COMPLETE_OES ? &c->bound_fb->target : NULL)
			: c->win_target;
	if (!t || c->frame_open)
		return;
	for (i = 0; i < n; i++) {
		struct gl_framebuffer *b = c->bound_fb, *f;
		int k;

		if (attachments[i] != (b ? GL_COLOR_ATTACHMENT0_OES : GL_COLOR_EXT))
			continue;
		t->undefined = 1;
		if (!b)
			continue;
		/* every framebuffer on the same colour storage (e.g. the app's, when
		 * the discard comes through a temporary one used to copy it out) */
		for (k = 0; k < 16; k++)
			for (f = c->fb_hash[k]; f; f = f->next)
				if (f != b && !f->dirty && f->status == GL_FRAMEBUFFER_COMPLETE_OES &&
				    ((b->color_rb && f->color_rb == b->color_rb) ||
				     (b->color_tex && f->color_tex == b->color_tex)))
					f->target.undefined = 1;
	}
}

/*
 * n72 extension: make a colour renderbuffer window-backed (on) or give it
 * its own storage back (off). While window-backed, drawing into a framebuffer
 * it is attached to goes straight into the current draw surface's back buffer
 * (which must have the renderbuffer's size), following it from swap to swap:
 * presenting the renderbuffer is then just eglSwapBuffers, with no copy and no
 * full-screen draw. The renderbuffer keeps its storage for when it is turned
 * off; its contents are undefined across a switch.
 */
GL_API void GL_APIENTRY glRenderbufferWindowBackedRotatedN72(GLuint name, GLint rotation)
{
	struct gl_context *c = gl_cur;
	struct gl_renderbuffer *r;
	struct be_target *wt;
	uint8_t rot;

	if (!c)
		return;
	if (rotation < -1 || rotation > 3)
		GL_ERR(GL_INVALID_VALUE);
	r = rb_lookup(c, name);
	if (!r || !is_color_format(r->format))
		GL_ERR(GL_INVALID_OPERATION);
	if (rotation >= 0) {
		uint32_t ew = (rotation & 1) ? (uint32_t)r->h : (uint32_t)r->w;
		uint32_t eh = (rotation & 1) ? (uint32_t)r->w : (uint32_t)r->h;

		if (r->samples != 0 || !c->win_target ||
		    c->win_target->width != ew || c->win_target->height != eh)
			GL_ERR(GL_INVALID_OPERATION);
		wt = c->win_target;
		rot = (uint8_t)rotation;
	} else {
		wt = NULL;
		rot = 0;
	}
	if (wt == r->win && (!wt || rot == r->win_rot))
		return;
	if (c->bound_fb && c->bound_fb->color_rb == r->name)
		settle(c);
	r->win = wt;
	r->win_rot = rot;
	mark_fbs_using(c, r->name, 0);
	gl_fbo_validate(c);
}

GL_API void GL_APIENTRY glRenderbufferWindowBackedN72(GLuint name, GLboolean on)
{
	glRenderbufferWindowBackedRotatedN72(name, on ? 0 : -1);
}

GL_API GLint GL_APIENTRY glGetRenderbufferWindowBackedRotatedN72(GLuint name)
{
	struct gl_context *c = gl_cur;
	struct gl_renderbuffer *r;

	if (!c)
		return -1;
	r = rb_lookup(c, name);
	if (!r || !r->win)
		return -1;
	return (GLint)r->win_rot;
}
