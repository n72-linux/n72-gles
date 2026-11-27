/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: a minimal EGL 1.4 for one display (the MBX render node, or
 * host memory), four configs (XRGB8888 / ARGB8888 visuals, with
 * and without a depth buffer), GLES 1 contexts, window surfaces presented by
 * page flips, pixmaps and pbuffers.
 *
 * The GBM platform (EGL_KHR/MESA_platform_gbm, through EGL_EXT_platform_base
 * or eglGetDisplay(struct gbm_device *)): window surfaces on a gbm_surface
 * render into its buffers, and the client shows them with KMS
 * (gbm_surface_lock_front_buffer + drmModePageFlip), like on Mesa.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include "egl_plat.h"
#include "n72egl.h"
#include "gbm_int.h"

#define N72_EGL_MAGIC_DPY	0x4e377064
#define N72_EGL_MAGIC_CTX	0x4e377063
#define N72_EGL_MAGIC_SURF	0x4e377073

struct egl_config {
	EGLint id, depth_size, alpha_size, samples, visual;
};

#define FOURCC_XR24	0x34325258
#define FOURCC_AR24	0x34325241
#define NCONFIGS	12

/*
 * ARGB8888 configs expose EGL_ALPHA_SIZE = 8 (destination alpha in the
 * 32-bit colour buffer); XRGB8888 configs report EGL_ALPHA_SIZE = 0.
 * Configs 5..12 provide 2x and 4x hardware supersampled MSAA.
 */
static const struct egl_config configs[NCONFIGS] = {
	{  1, 24, 0, 0, FOURCC_XR24 },	/* XRGB8888 + depth */
	{  2,  0, 0, 0, FOURCC_XR24 },	/* XRGB8888 */
	{  3, 24, 8, 0, FOURCC_AR24 },	/* ARGB8888 + depth */
	{  4,  0, 8, 0, FOURCC_AR24 },	/* ARGB8888 */
	{  5, 24, 0, 2, FOURCC_XR24 },	/* XRGB8888 + depth + 2x MSAA */
	{  6,  0, 0, 2, FOURCC_XR24 },	/* XRGB8888 + 2x MSAA */
	{  7, 24, 8, 2, FOURCC_AR24 },	/* ARGB8888 + depth + 2x MSAA */
	{  8,  0, 8, 2, FOURCC_AR24 },	/* ARGB8888 + 2x MSAA */
	{  9, 24, 0, 4, FOURCC_XR24 },	/* XRGB8888 + depth + 4x MSAA */
	{ 10,  0, 0, 4, FOURCC_XR24 },	/* XRGB8888 + 4x MSAA */
	{ 11, 24, 8, 4, FOURCC_AR24 },	/* ARGB8888 + depth + 4x MSAA */
	{ 12,  0, 8, 4, FOURCC_AR24 },	/* ARGB8888 + 4x MSAA */
};

struct egl_display {
	uint32_t magic;
	int initialized;
	struct egl_display_plat plat;
	void *gbm;		/* struct gbm_device * of a GBM-platform display */
};

struct egl_surface {
	uint32_t magic;
	struct egl_display *dpy;
	const struct egl_config *cfg;
	int is_window;
	int is_pixmap;			/* external target: nothing of the target is ours */
	uint32_t width, height;
	struct be_target target;	/* display / single-sample target */
	struct be_target msaa_target;	/* 2x/4x supersample backing target when cfg->samples > 0 */
	struct present present;
	int cur_buf;
	int need_buffer;		/* swapped; the next frame's buffer is taken when it begins (late_acquire) */
	int swap_interval;
	int swap_behavior;		/* EGL_BUFFER_DESTROYED or EGL_BUFFER_PRESERVED */
	int have_preserved;
	struct be_target preserved_buf;
	int bound;
	struct egl_context *ctx;	/* current context drawing to it */
};

struct egl_context {
	uint32_t magic;
	struct egl_display *dpy;
	const struct egl_config *cfg;
	struct gl_context gl;
	struct egl_surface *draw;
	int ever_current;
};

static struct egl_display the_display = { .magic = N72_EGL_MAGIC_DPY };
static pthread_mutex_t egl_lock = PTHREAD_MUTEX_INITIALIZER;
int egl_plat_user_fd = -1;
static _Thread_local EGLint egl_error = EGL_SUCCESS;
static _Thread_local struct egl_context *cur_ctx;

static EGLBoolean fail(EGLint e)
{
	egl_error = e;
	return EGL_FALSE;
}

static struct egl_display *dpy_of(EGLDisplay d, int need_init)
{
	struct egl_display *dp = d;

	if (dp != &the_display) {
		egl_error = EGL_BAD_DISPLAY;
		return NULL;
	}
	if (need_init && !dp->initialized) {
		egl_error = EGL_NOT_INITIALIZED;
		return NULL;
	}
	return dp;
}

static const struct egl_config *cfg_of(EGLConfig c)
{
	const struct egl_config *k = c;

	if (k >= &configs[0] && k < &configs[NCONFIGS])
		return k;
	egl_error = EGL_BAD_CONFIG;
	return NULL;
}

static struct egl_surface *surf_of(EGLSurface s)
{
	struct egl_surface *sf = s;

	if (!sf || sf->magic != N72_EGL_MAGIC_SURF) {
		egl_error = EGL_BAD_SURFACE;
		return NULL;
	}
	return sf;
}

static struct egl_context *ctx_of(EGLContext c)
{
	struct egl_context *cx = c;

	if (!cx || cx->magic != N72_EGL_MAGIC_CTX) {
		egl_error = EGL_BAD_CONTEXT;
		return NULL;
	}
	return cx;
}

/* ------------------------------------------------------------- display */

EGLAPI EGLint EGLAPIENTRY eglGetError(void)
{
	EGLint e = egl_error;

	egl_error = EGL_SUCCESS;
	return e;
}

static EGLDisplay gbm_display(void *gbm)
{
	if (!n72_gbm_is_device(gbm)) {
		egl_error = EGL_BAD_PARAMETER;
		return EGL_NO_DISPLAY;
	}
	/* one display: a second, different gbm device while initialized is refused */
	if (the_display.initialized && the_display.gbm != gbm) {
		egl_error = EGL_BAD_ACCESS;
		return EGL_NO_DISPLAY;
	}
	the_display.gbm = gbm;
	return &the_display;
}

EGLAPI EGLDisplay EGLAPIENTRY eglGetDisplay(EGLNativeDisplayType id)
{
	if (id == EGL_DEFAULT_DISPLAY) {
		if (!the_display.initialized)
			the_display.gbm = NULL;
		return &the_display;
	}
	return gbm_display(id);	/* Mesa accepts a struct gbm_device * here too */
}

EGLAPI EGLDisplay EGLAPIENTRY eglGetPlatformDisplayEXT(EGLenum platform, void *native_display,
						       const EGLint *attribs)
{
	if (attribs && attribs[0] != EGL_NONE) {
		egl_error = EGL_BAD_ATTRIBUTE;
		return EGL_NO_DISPLAY;
	}
	if (platform != EGL_PLATFORM_GBM_KHR) {
		egl_error = EGL_BAD_PARAMETER;
		return EGL_NO_DISPLAY;
	}
	return eglGetDisplay(native_display);
}

EGLAPI EGLDisplay EGLAPIENTRY eglGetPlatformDisplay(EGLenum platform, void *native_display,
						    const EGLAttrib *attribs)
{
	if (attribs && attribs[0] != EGL_NONE) {
		egl_error = EGL_BAD_ATTRIBUTE;
		return EGL_NO_DISPLAY;
	}
	return eglGetPlatformDisplayEXT(platform, native_display, NULL);
}

static EGLBoolean make_current_locked(struct egl_display *dp, EGLSurface draw, EGLSurface read,
					EGLContext context);

EGLAPI EGLBoolean EGLAPIENTRY eglInitialize(EGLDisplay d, EGLint *major, EGLint *minor)
{
	struct egl_display *dp = dpy_of(d, 0);

	if (!dp)
		return EGL_FALSE;
	pthread_mutex_lock(&egl_lock);
	if (!dp->initialized) {
		int user_fd = egl_plat_user_fd, r;

		if (dp->gbm)
			egl_plat_user_fd = n72_gbm_gpu_fd(dp->gbm);	/* the bos' GPU fd */
		r = egl_plat_open(&dp->plat);
		egl_plat_user_fd = user_fd;
		if (r) {
			pthread_mutex_unlock(&egl_lock);
			return fail(EGL_NOT_INITIALIZED);
		}
		dp->initialized = 1;
	}
	pthread_mutex_unlock(&egl_lock);
	if (major) *major = 1;
	if (minor) *minor = 4;
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglTerminate(EGLDisplay d)
{
	struct egl_display *dp = dpy_of(d, 0);

	if (!dp)
		return EGL_FALSE;
	pthread_mutex_lock(&egl_lock);
	if (dp->initialized) {
		if (cur_ctx)
			make_current_locked(dp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		egl_plat_close(&dp->plat);
		dp->initialized = 0;
	}
	dp->gbm = NULL;
	pthread_mutex_unlock(&egl_lock);
	return EGL_TRUE;
}

EGLAPI const char *EGLAPIENTRY eglQueryString(EGLDisplay d, EGLint name)
{
	if (d == EGL_NO_DISPLAY && name == EGL_EXTENSIONS) {
#ifndef N72_HOST
		return "EGL_EXT_client_extensions EGL_EXT_platform_base EGL_KHR_platform_gbm "
		       "EGL_MESA_platform_gbm";
#else
		return "EGL_EXT_client_extensions";
#endif
	}
	if (!dpy_of(d, 1))
		return NULL;
	switch (name) {
	case EGL_CLIENT_APIS: return "OpenGL_ES";
	case EGL_VENDOR: return "n72-gles";
	case EGL_VERSION: return "1.4 n72-gles";
	case EGL_EXTENSIONS: return "";
	default: egl_error = EGL_BAD_PARAMETER; return NULL;
	}
}

EGLAPI EGLBoolean EGLAPIENTRY eglBindAPI(EGLenum api)
{
	if (api != EGL_OPENGL_ES_API)
		return fail(EGL_BAD_PARAMETER);
	return EGL_TRUE;
}

EGLAPI EGLenum EGLAPIENTRY eglQueryAPI(void) { return EGL_OPENGL_ES_API; }
EGLAPI EGLBoolean EGLAPIENTRY eglReleaseThread(void)
{
	if (cur_ctx)
		eglMakeCurrent(&the_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	gl_release_thread();
	egl_error = EGL_SUCCESS;
	return EGL_TRUE;
}

/* ------------------------------------------------------------- configs */

static EGLint config_attr(const struct egl_config *c, EGLint attr, EGLint *v)
{
	switch (attr) {
	case EGL_BUFFER_SIZE: *v = 24 + c->alpha_size; break;
	case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE: *v = 8; break;
	case EGL_ALPHA_SIZE: *v = c->alpha_size; break;
	case EGL_LUMINANCE_SIZE: case EGL_ALPHA_MASK_SIZE: *v = 0; break;
	case EGL_DEPTH_SIZE: *v = c->depth_size; break;
	case EGL_STENCIL_SIZE: *v = 0; break;
	case EGL_CONFIG_ID: *v = c->id; break;
	case EGL_CONFIG_CAVEAT: *v = EGL_NONE; break;
	case EGL_COLOR_BUFFER_TYPE: *v = EGL_RGB_BUFFER; break;
	case EGL_SURFACE_TYPE:
		*v = EGL_WINDOW_BIT | EGL_PBUFFER_BIT | EGL_PIXMAP_BIT | EGL_SWAP_BEHAVIOR_PRESERVED_BIT;
		break;
	case EGL_RENDERABLE_TYPE: case EGL_CONFORMANT: *v = EGL_OPENGL_ES_BIT; break;
	case EGL_NATIVE_RENDERABLE: *v = EGL_TRUE; break;
	case EGL_NATIVE_VISUAL_ID: *v = c->visual; break;
	case EGL_NATIVE_VISUAL_TYPE: *v = EGL_NONE; break;
	case EGL_SAMPLES: *v = c->samples; break;
	case EGL_SAMPLE_BUFFERS: *v = c->samples > 0 ? 1 : 0; break;
	case EGL_LEVEL: *v = 0; break;
	case EGL_MAX_PBUFFER_WIDTH: case EGL_MAX_PBUFFER_HEIGHT: *v = 1024; break;
	case EGL_MAX_PBUFFER_PIXELS: *v = 1024 * 1024; break;
	case EGL_MIN_SWAP_INTERVAL: *v = 0; break;
	case EGL_MAX_SWAP_INTERVAL: *v = 1; break;
	case EGL_TRANSPARENT_TYPE: *v = EGL_NONE; break;
	case EGL_TRANSPARENT_RED_VALUE: case EGL_TRANSPARENT_GREEN_VALUE: case EGL_TRANSPARENT_BLUE_VALUE: *v = 0; break;
	case EGL_BIND_TO_TEXTURE_RGB: case EGL_BIND_TO_TEXTURE_RGBA: *v = EGL_FALSE; break;
	default: return 0;
	}
	return 1;
}

EGLAPI EGLBoolean EGLAPIENTRY eglGetConfigAttrib(EGLDisplay d, EGLConfig config, EGLint attr, EGLint *v)
{
	const struct egl_config *c;

	if (!dpy_of(d, 1) || !(c = cfg_of(config)))
		return EGL_FALSE;
	if (!config_attr(c, attr, v))
		return fail(EGL_BAD_ATTRIBUTE);
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglGetConfigs(EGLDisplay d, EGLConfig *cfgs, EGLint size, EGLint *num)
{
	int i;

	if (!dpy_of(d, 1))
		return EGL_FALSE;
	if (!num)
		return fail(EGL_BAD_PARAMETER);
	if (!cfgs) {
		*num = NCONFIGS;
		return EGL_TRUE;
	}
	for (i = 0; i < NCONFIGS && i < size; i++)
		cfgs[i] = (EGLConfig)&configs[i];
	*num = i;
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglChooseConfig(EGLDisplay d, const EGLint *attribs, EGLConfig *cfgs,
					      EGLint size, EGLint *num)
{
	EGLint want_depth = 0, want_stencil = 0, want_alpha = 0, want_id = 0, surf = EGL_WINDOW_BIT;
	EGLint want_r = 0, want_g = 0, want_b = 0, want_buf = 0;
	EGLint rtype = EGL_OPENGL_ES_BIT, want_samples = 0, want_sb = 0, want_visual = EGL_DONT_CARE, i, n = 0;
	int order[NCONFIGS] = { 1, 3, 0, 2, 5, 7, 4, 6, 9, 11, 8, 10 };	/* 0x first, smaller depth first (EGL sort rule) */

	if (!dpy_of(d, 1))
		return EGL_FALSE;
	if (!num)
		return fail(EGL_BAD_PARAMETER);
	for (i = 0; attribs && attribs[i] != EGL_NONE; i += 2) {
		EGLint v = attribs[i + 1];

		switch (attribs[i]) {
		case EGL_DEPTH_SIZE: want_depth = v; break;
		case EGL_STENCIL_SIZE: want_stencil = v; break;
		case EGL_ALPHA_SIZE: want_alpha = v; break;
		case EGL_CONFIG_ID: want_id = v; break;
		case EGL_NATIVE_VISUAL_ID: want_visual = v; break;
		case EGL_SURFACE_TYPE: surf = v; break;
		case EGL_RENDERABLE_TYPE: rtype = v; break;
		case EGL_SAMPLES: want_samples = v; break;
		case EGL_SAMPLE_BUFFERS: want_sb = v; break;
		case EGL_RED_SIZE: want_r = v; break;
		case EGL_GREEN_SIZE: want_g = v; break;
		case EGL_BLUE_SIZE: want_b = v; break;
		case EGL_BUFFER_SIZE: want_buf = v; break;
		case EGL_LEVEL: case EGL_NATIVE_RENDERABLE: case EGL_CONFIG_CAVEAT:
		case EGL_NATIVE_VISUAL_TYPE: case EGL_TRANSPARENT_TYPE: case EGL_MIN_SWAP_INTERVAL:
		case EGL_MAX_SWAP_INTERVAL: case EGL_BIND_TO_TEXTURE_RGB: case EGL_BIND_TO_TEXTURE_RGBA:
		case EGL_LUMINANCE_SIZE: case EGL_ALPHA_MASK_SIZE: case EGL_COLOR_BUFFER_TYPE:
		case EGL_CONFORMANT: case EGL_MATCH_NATIVE_PIXMAP:
			break;
		default:
			return fail(EGL_BAD_ATTRIBUTE);
		}
		if (v < EGL_DONT_CARE && attribs[i] != EGL_NATIVE_VISUAL_ID &&
		    attribs[i] != EGL_NATIVE_VISUAL_TYPE && attribs[i] != EGL_CONFIG_CAVEAT &&
		    attribs[i] != EGL_TRANSPARENT_TYPE && attribs[i] != EGL_COLOR_BUFFER_TYPE)
			return fail(EGL_BAD_ATTRIBUTE);
	}
	if (want_r > 8 || want_g > 8 || want_b > 8 || want_buf > 32 ||
	    want_stencil > 0 || want_alpha > 8 || want_sb > 1 || want_samples > 4 ||
	    (rtype & ~EGL_OPENGL_ES_BIT) ||
	    (surf & ~(EGL_WINDOW_BIT | EGL_PBUFFER_BIT | EGL_PIXMAP_BIT | EGL_SWAP_BEHAVIOR_PRESERVED_BIT))) {
		*num = 0;
		return EGL_TRUE;
	}
	for (i = 0; i < NCONFIGS; i++) {
		int k = order[i];

		if (want_depth > 0 && configs[k].depth_size < want_depth)
			continue;	/* only the depth configs satisfy it */
		if (want_alpha > 0 && configs[k].alpha_size < want_alpha)
			continue;
		if (want_buf > 0 && 24 + configs[k].alpha_size < want_buf)
			continue;
		if (want_sb > 0 && configs[k].samples == 0)
			continue;
		if (want_samples > 0 && configs[k].samples < want_samples)
			continue;
		if (want_id && configs[k].id != want_id)
			continue;
		if (want_visual != EGL_DONT_CARE && configs[k].visual != want_visual)
			continue;
		if (cfgs && n < size)
			cfgs[n] = (EGLConfig)&configs[k];
		n++;
	}
	*num = cfgs ? (n < size ? n : size) : n;
	return EGL_TRUE;
}

/* ------------------------------------------------------------ surfaces */

static struct egl_surface *surface_new(struct egl_display *dp, const struct egl_config *cfg)
{
	struct egl_surface *s = calloc(1, sizeof(*s));

	if (!s)
		return NULL;
	s->magic = N72_EGL_MAGIC_SURF;
	s->dpy = dp;
	s->cfg = cfg;
	s->swap_interval = 1;
	s->swap_behavior = EGL_BUFFER_DESTROYED;
	return s;
}

static void surface_copy_preserved(const struct be_target *src, struct be_target *dst)
{
	uint32_t j, rowbytes;

	if (!src->cpu || !dst->cpu)
		return;
	rowbytes = dst->width * 4u;
	if (src->stride == dst->stride && src->stride == rowbytes) {
		memcpy(dst->cpu, src->cpu, (size_t)rowbytes * dst->height);
	} else {
		for (j = 0; j < dst->height; j++)
			memcpy((uint8_t *)dst->cpu + (size_t)j * dst->stride,
			       (const uint8_t *)src->cpu + (size_t)j * src->stride, rowbytes);
	}
	dst->undefined = 0;
}

static int surface_msaa_alloc(struct egl_display *dp, struct egl_surface *s)
{
	int sx, sy;

	if (s->cfg->samples <= 0 || !s->width || !s->height)
		return 0;
	sx = 2;
	sy = s->cfg->samples >= 3 ? 2 : 1;
	if (egl_plat_target_alloc(&dp->plat, &s->msaa_target, s->width * (uint32_t)sx, s->height * (uint32_t)sy))
		return -1;
	s->msaa_target.samples = s->cfg->samples;
	s->msaa_target.scale_x = sx;
	s->msaa_target.scale_y = sy;
	s->msaa_target.no_alpha = s->cfg->alpha_size == 0;
	s->msaa_target.undefined = 1;
	if (s->cfg->depth_size && egl_plat_depth_alloc(&dp->plat, &s->msaa_target)) {
		egl_plat_target_free(&dp->plat, &s->msaa_target);
		return -1;
	}
	return 0;
}

static struct be_target *surface_active_target(struct egl_surface *s)
{
	if (s->cfg->samples > 0 && s->msaa_target.cpu)
		return &s->msaa_target;
	return s->target.cpu ? &s->target : NULL;
}

static void surface_set_buffer(struct egl_surface *s, int idx)
{
	struct be_target *b = &s->present.buf[idx];

	s->cur_buf = idx;
	s->target.cpu = b->cpu;
	s->target.gpu = b->gpu;
	s->target.handle = b->handle;
	s->target.stride = b->stride;
	/*
	 * EGL_BUFFER_DESTROYED (the default swap behaviour): a newly acquired
	 * buffer holds an older frame nobody may rely on, so its first scene
	 * skips the background load.
	 */
	if (s->have_preserved) {
		surface_copy_preserved(&s->preserved_buf, &s->target);
		s->have_preserved = 0;
	} else {
		s->target.undefined = 1;
	}
}

/*
 * The first draw (or clear) after a swap on a late_acquire surface: take the
 * frame's buffer now. A client that flips itself releases the buffer that
 * left the screen only after the swap, so this is the earliest point where
 * all it promised (gbm_surface_has_free_buffers) holds. Until then the
 * target keeps naming the swapped buffer, which is only ever read.
 */
static int surface_prepare(struct be_target *t)
{
	struct egl_surface *s = (struct egl_surface *)((char *)t - offsetof(struct egl_surface, target));
	int idx;

	if (!s->need_buffer)
		return 0;
	idx = s->present.ops->acquire(&s->present);
	if (idx < 0)
		return -1;	/* the client holds every buffer: this frame is not drawn */
	surface_set_buffer(s, idx);
	s->need_buffer = 0;
	__atomic_add_fetch(&gl_window_gen, 2u, __ATOMIC_RELAXED);	/* window-backed renderbuffers follow the new buffer */
	return 0;
}

/* a window surface on a gbm_surface: renders into its bos, the client flips */
static EGLSurface gbm_window_surface(struct egl_display *dp, const struct egl_config *cfg,
				     struct gbm_surface *gs)
{
	struct egl_surface *s;
	uint32_t w, h, format;

	/* the bos must belong to the GPU fd this display renders with */
	if (n72_gbm_gpu_fd(n72_gbm_surface_device(gs)) != dp->plat.fd) {
		egl_error = EGL_BAD_NATIVE_WINDOW;
		return EGL_NO_SURFACE;
	}
	n72_gbm_surface_size(gs, &w, &h, &format);
	if (format != (uint32_t)cfg->visual && format != FOURCC_XR24 && format != FOURCC_AR24) {
		egl_error = EGL_BAD_MATCH;
		return EGL_NO_SURFACE;
	}
	s = surface_new(dp, cfg);
	if (!s) {
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_SURFACE;
	}
	s->is_window = 1;
	s->width = w;
	s->height = h;
	s->present.ops = &present_gbm_ops;
	s->present.priv = gs;
	s->present.fd = dp->plat.fd;
	s->present.width = w;
	s->present.height = h;
	if (s->present.ops->init(&s->present)) {
		free(s);
		egl_error = EGL_BAD_ALLOC;	/* or a second EGL surface on the same gbm_surface */
		return EGL_NO_SURFACE;
	}
	s->target.width = w;
	s->target.height = h;
	s->target.no_alpha = cfg->alpha_size == 0;
	surface_set_buffer(s, s->present.ops->acquire(&s->present));	/* all three are free: cannot fail */
	if (s->present.ops->late_acquire)
		s->target.prepare = surface_prepare;
	if (cfg->samples > 0 ? surface_msaa_alloc(dp, s) : (cfg->depth_size && egl_plat_depth_alloc(&dp->plat, &s->target))) {
		s->present.ops->destroy(&s->present);
		free(s);
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_SURFACE;
	}
	return s;
}

EGLAPI EGLSurface EGLAPIENTRY eglCreateWindowSurface(EGLDisplay d, EGLConfig config, EGLNativeWindowType win,
						     const EGLint *attribs)
{
	struct egl_display *dp = dpy_of(d, 1);
	const struct egl_config *cfg;
	struct egl_surface *s;
	uint32_t w, h, flags = 0;

	if (!dp || !(cfg = cfg_of(config)))
		return EGL_NO_SURFACE;
	(void)attribs;
	if (n72_gbm_is_surface(win))
		return gbm_window_surface(dp, cfg, (struct gbm_surface *)win);
	if (win) {
		w = win->width;
		h = win->height;
		flags = win->flags;
	} else {
		w = h = 0;
	}
	if (!w) w = dp->plat.screen_w;
	if (!h) h = dp->plat.screen_h;
	if (w > dp->plat.screen_w || h > dp->plat.screen_h) {
		egl_error = EGL_BAD_NATIVE_WINDOW;
		return EGL_NO_SURFACE;
	}
	s = surface_new(dp, cfg);
	if (!s) {
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_SURFACE;
	}
	s->is_window = 1;
	s->width = w;
	s->height = h;
	s->present.ops = egl_plat_present(&dp->plat, flags);
	s->present.fd = dp->plat.fd;
	s->present.width = dp->plat.screen_w;
	s->present.height = dp->plat.screen_h;
	if (s->present.ops->init(&s->present) &&
	    (s->present.ops = egl_plat_present(&dp->plat, flags | N72_WINDOW_NO_KMS),
	     s->present.ops->init(&s->present))) {
		const struct present_ops *fallback = egl_plat_present(&dp->plat, N72_WINDOW_NO_FLIP);

		if (s->present.ops != fallback) {
			s->present.ops = fallback;	/* no page flipping: copy */
			if (s->present.ops->init(&s->present))
				goto fail;
		} else {
			goto fail;
		}
	}
	s->target.width = w;
	s->target.height = h;
	s->target.no_alpha = cfg->alpha_size == 0;
	surface_set_buffer(s, s->present.ops->acquire(&s->present));
	if (cfg->samples > 0 ? surface_msaa_alloc(dp, s) : (cfg->depth_size && egl_plat_depth_alloc(&dp->plat, &s->target))) {
		s->present.ops->destroy(&s->present);
		goto fail;
	}
	return s;
fail:
	free(s);
	egl_error = EGL_BAD_ALLOC;
	return EGL_NO_SURFACE;
}

EGLAPI EGLSurface EGLAPIENTRY eglCreatePbufferSurface(EGLDisplay d, EGLConfig config, const EGLint *attribs)
{
	struct egl_display *dp = dpy_of(d, 1);
	const struct egl_config *cfg;
	struct egl_surface *s;
	EGLint w = 0, h = 0, i;

	if (!dp || !(cfg = cfg_of(config)))
		return EGL_NO_SURFACE;
	for (i = 0; attribs && attribs[i] != EGL_NONE; i += 2) {
		switch (attribs[i]) {
		case EGL_WIDTH: w = attribs[i + 1]; break;
		case EGL_HEIGHT: h = attribs[i + 1]; break;
		case EGL_LARGEST_PBUFFER: case EGL_TEXTURE_FORMAT: case EGL_TEXTURE_TARGET:
		case EGL_MIPMAP_TEXTURE: case EGL_VG_COLORSPACE: case EGL_VG_ALPHA_FORMAT:
			break;
		default:
			egl_error = EGL_BAD_ATTRIBUTE;
			return EGL_NO_SURFACE;
		}
	}
	if (w < 0 || h < 0 || w > 1024 || h > 1024) {
		egl_error = EGL_BAD_ATTRIBUTE;
		return EGL_NO_SURFACE;
	}
	s = surface_new(dp, cfg);
	if (!s) {
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_SURFACE;
	}
	s->width = w;
	s->height = h;
	s->target.no_alpha = cfg->alpha_size == 0;
	if (w && h) {
		if (egl_plat_target_alloc(&dp->plat, &s->target, w, h)) {
			free(s);
			egl_error = EGL_BAD_ALLOC;
			return EGL_NO_SURFACE;
		}
		s->target.no_alpha = cfg->alpha_size == 0;
		if (cfg->samples > 0 ? surface_msaa_alloc(dp, s) : (cfg->depth_size && egl_plat_depth_alloc(&dp->plat, &s->target))) {
			egl_plat_target_free(&dp->plat, &s->target);
			free(s);
			egl_error = EGL_BAD_ALLOC;
			return EGL_NO_SURFACE;
		}
	}
	return s;
}

static int pixmap_ok(const struct n72_native_pixmap *p)
{
	return p && p->width && p->height && p->width <= 1024 && p->height <= 1024 &&
	       !(p->stride & 63) && !(p->gpu_addr & 127) && p->stride >= p->width * 4 &&
	       (p->format == N72_PIXMAP_XRGB8888 || p->format == N72_PIXMAP_ARGB8888);
}

static void pixmap_target(struct egl_surface *s, const struct n72_native_pixmap *p)
{
	memset(&s->target, 0, sizeof(s->target));
	s->target.cpu = p->cpu;
	s->target.gpu = p->gpu_addr;
	s->target.handle = p->handle;
	s->target.width = p->width;
	s->target.height = p->height;
	s->target.stride = p->stride;
	s->target.no_alpha = p->format == N72_PIXMAP_XRGB8888;
	s->target.sync = 1;	/* read back by its owner: no asynchronous frames */
	s->width = p->width;
	s->height = p->height;
}

EGLAPI EGLSurface EGLAPIENTRY eglCreatePixmapSurface(EGLDisplay d, EGLConfig config, EGLNativePixmapType pixmap,
						     const EGLint *attribs)
{
	struct egl_display *dp = dpy_of(d, 1);
	const struct egl_config *cfg;
	struct egl_surface *s;

	(void)attribs;
	if (!dp || !(cfg = cfg_of(config)))
		return EGL_NO_SURFACE;
	if (!pixmap_ok(pixmap)) {
		egl_error = EGL_BAD_NATIVE_PIXMAP;
		return EGL_NO_SURFACE;
	}
	s = surface_new(dp, cfg);
	if (!s) {
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_SURFACE;
	}
	s->is_pixmap = 1;
	pixmap_target(s, pixmap);	/* no depth buffer, whatever the config says */
	return s;
}

EGLAPI EGLSurface EGLAPIENTRY eglCreatePlatformWindowSurfaceEXT(EGLDisplay d, EGLConfig config, void *win,
								 const EGLint *attribs)
{
	return eglCreateWindowSurface(d, config, win, attribs);
}

EGLAPI EGLSurface EGLAPIENTRY eglCreatePlatformWindowSurface(EGLDisplay d, EGLConfig config, void *win,
							      const EGLAttrib *attribs)
{
	(void)attribs;		/* none are taken (EGL_RENDER_BUFFER is always back) */
	return eglCreateWindowSurface(d, config, win, NULL);
}

EGLAPI EGLSurface EGLAPIENTRY eglCreatePlatformPixmapSurfaceEXT(EGLDisplay d, EGLConfig config, void *pixmap,
								 const EGLint *attribs)
{
	return eglCreatePixmapSurface(d, config, pixmap, attribs);
}

EGLAPI EGLSurface EGLAPIENTRY eglCreatePlatformPixmapSurface(EGLDisplay d, EGLConfig config, void *pixmap,
							      const EGLAttrib *attribs)
{
	(void)attribs;
	return eglCreatePixmapSurface(d, config, pixmap, NULL);
}

int n72_egl_pixmap_retarget(void *surface, const struct n72_native_pixmap *p)
{
	struct egl_surface *s = surf_of(surface);

	if (!s)
		return -1;
	if (!s->is_pixmap || !pixmap_ok(p)) {
		egl_error = EGL_BAD_NATIVE_PIXMAP;
		return -1;
	}
	if (s->ctx)
		gl_end_frame(&s->ctx->gl, 1);
	pixmap_target(s, p);
	if (s->ctx) {
		gl_set_window_target(&s->ctx->gl, &s->target);
		gl_viewport_update(&s->ctx->gl);
		s->ctx->gl.state_dirty |= 2;
	}
	return 0;
}

void n72_egl_set_mbx_fd(int fd)
{
	egl_plat_user_fd = fd;
}

EGLAPI EGLBoolean EGLAPIENTRY eglDestroySurface(EGLDisplay d, EGLSurface surface)
{
	struct egl_display *dp = dpy_of(d, 1);
	struct egl_surface *s;

	if (!dp || !(s = surf_of(surface)))
		return EGL_FALSE;
	pthread_mutex_lock(&egl_lock);
	if (s->ctx) {
		/* current: destroyed when released (keep it simple: release now) */
		if (cur_ctx == s->ctx)
			make_current_locked(dp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	}
	if (s->msaa_target.depth_cpu)
		egl_plat_depth_free(&dp->plat, &s->msaa_target);
	if (s->msaa_target.cpu)
		egl_plat_target_free(&dp->plat, &s->msaa_target);
	if (s->is_window) {
		s->present.ops->finish(&s->present);
		s->present.ops->destroy(&s->present);
	} else if (s->target.cpu && !s->is_pixmap) {
		egl_plat_target_free(&dp->plat, &s->target);
	}
	if (s->target.depth_cpu)
		egl_plat_depth_free(&dp->plat, &s->target);
	s->magic = 0;
	free(s);
	pthread_mutex_unlock(&egl_lock);
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglQuerySurface(EGLDisplay d, EGLSurface surface, EGLint attr, EGLint *v)
{
	struct egl_surface *s;

	if (!dpy_of(d, 1) || !(s = surf_of(surface)))
		return EGL_FALSE;
	switch (attr) {
	case EGL_WIDTH: *v = s->width; break;
	case EGL_HEIGHT: *v = s->height; break;
	case EGL_CONFIG_ID: *v = s->cfg->id; break;
	case EGL_LARGEST_PBUFFER: *v = EGL_FALSE; break;
	case EGL_TEXTURE_FORMAT: *v = EGL_NO_TEXTURE; break;
	case EGL_TEXTURE_TARGET: *v = EGL_NO_TEXTURE; break;
	case EGL_MIPMAP_TEXTURE: case EGL_MIPMAP_LEVEL: *v = 0; break;
	case EGL_RENDER_BUFFER: *v = s->is_window ? EGL_BACK_BUFFER : EGL_SINGLE_BUFFER; break;
	case EGL_SWAP_BEHAVIOR: *v = s->swap_behavior; break;
	case EGL_MULTISAMPLE_RESOLVE: *v = EGL_MULTISAMPLE_RESOLVE_DEFAULT; break;
	case EGL_HORIZONTAL_RESOLUTION: case EGL_VERTICAL_RESOLUTION: *v = EGL_UNKNOWN; break;
	case EGL_PIXEL_ASPECT_RATIO: *v = EGL_DISPLAY_SCALING; break;
	case EGL_VG_COLORSPACE: *v = EGL_VG_COLORSPACE_sRGB; break;
	case EGL_VG_ALPHA_FORMAT: *v = EGL_VG_ALPHA_FORMAT_NONPRE; break;
	default: return fail(EGL_BAD_ATTRIBUTE);
	}
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglSurfaceAttrib(EGLDisplay d, EGLSurface surface, EGLint a, EGLint v)
{
	struct egl_surface *s;

	if (!dpy_of(d, 1) || !(s = surf_of(surface)))
		return EGL_FALSE;
	if (a == EGL_SWAP_BEHAVIOR) {
		if (v != EGL_BUFFER_PRESERVED && v != EGL_BUFFER_DESTROYED)
			return fail(EGL_BAD_PARAMETER);
		s->swap_behavior = v;
		return EGL_TRUE;
	}
	if (a == EGL_MULTISAMPLE_RESOLVE || a == EGL_MIPMAP_LEVEL)
		return EGL_TRUE;
	return fail(EGL_BAD_ATTRIBUTE);
}

EGLAPI EGLBoolean EGLAPIENTRY eglBindTexImage(EGLDisplay d, EGLSurface s, EGLint b)
{
	(void)b;
	if (!dpy_of(d, 1) || !surf_of(s))
		return EGL_FALSE;
	return fail(EGL_BAD_MATCH);
}

EGLAPI EGLBoolean EGLAPIENTRY eglReleaseTexImage(EGLDisplay d, EGLSurface s, EGLint b)
{
	(void)b;
	if (!dpy_of(d, 1) || !surf_of(s))
		return EGL_FALSE;
	return fail(EGL_BAD_MATCH);
}

EGLAPI EGLBoolean EGLAPIENTRY eglCopyBuffers(EGLDisplay d, EGLSurface s, EGLNativePixmapType t)
{
	(void)t;
	if (!dpy_of(d, 1) || !surf_of(s))
		return EGL_FALSE;
	return fail(EGL_BAD_NATIVE_PIXMAP);
}

/* ------------------------------------------------------------ contexts */

/* Render target memory for framebuffer objects (gl_fbo.c), from the platform. */
static int rt_color_alloc(void *p, struct be_target *t, uint32_t w, uint32_t h)
{
	return egl_plat_rt_alloc(p, t, w, h);
}

static void rt_color_free(void *p, struct be_target *t)
{
	egl_plat_target_free(p, t);
}

static int rt_depth_alloc(void *p, struct be_target *t)
{
	return egl_plat_depth_alloc(p, t);
}

static void rt_depth_free(void *p, struct be_target *t)
{
	egl_plat_depth_free(p, t);
}

static int rt_stencil_alloc(void *p, struct be_target *t)
{
	return egl_plat_stencil_alloc(p, t);
}

static void rt_stencil_free(void *p, struct be_target *t)
{
	egl_plat_stencil_free(p, t);
}

static const struct gl_rt_ops egl_rt_ops = {
	.color_alloc = rt_color_alloc,
	.color_free = rt_color_free,
	.depth_alloc = rt_depth_alloc,
	.depth_free = rt_depth_free,
	.stencil_alloc = rt_stencil_alloc,
	.stencil_free = rt_stencil_free,
};

EGLAPI EGLContext EGLAPIENTRY eglCreateContext(EGLDisplay d, EGLConfig config, EGLContext share,
					       const EGLint *attribs)
{
	struct egl_display *dp = dpy_of(d, 1);
	const struct egl_config *cfg;
	struct egl_context *c;
	int i;

	if (!dp || !(cfg = cfg_of(config)))
		return EGL_NO_CONTEXT;
	for (i = 0; attribs && attribs[i] != EGL_NONE; i += 2) {
		if (attribs[i] == EGL_CONTEXT_CLIENT_VERSION) {
			if (attribs[i + 1] != 1) {
				egl_error = EGL_BAD_CONFIG;	/* no GLES 2: the MBX has no shaders */
				return EGL_NO_CONTEXT;
			}
		} else {
			egl_error = EGL_BAD_ATTRIBUTE;
			return EGL_NO_CONTEXT;
		}
	}
	c = calloc(1, sizeof(*c));
	if (!c) {
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_CONTEXT;
	}
	pthread_mutex_lock(&egl_lock);
	if (share != EGL_NO_CONTEXT) {
		struct egl_context *s = ctx_of(share);

		if (!s || s->dpy != dp) {
			pthread_mutex_unlock(&egl_lock);
			free(c);
			egl_error = EGL_BAD_CONTEXT;
			return EGL_NO_CONTEXT;
		}
	}
	c->magic = N72_EGL_MAGIC_CTX;
	c->dpy = dp;
	c->cfg = cfg;
	gl_context_init(&c->gl);
	c->gl.rt_ops = &egl_rt_ops;	/* framebuffer object storage */
	c->gl.rt_opaque = &dp->plat;
	c->gl.be = egl_plat_backend(&dp->plat);
	if (!c->gl.be) {
		pthread_mutex_unlock(&egl_lock);
		gl_context_destroy(&c->gl);
		free(c);
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_CONTEXT;
	}
	/* share texture and buffer objects (EGL 1.4 share_context) */
	if (share != EGL_NO_CONTEXT && gl_context_share(&c->gl, &ctx_of(share)->gl)) {
		pthread_mutex_unlock(&egl_lock);
		c->gl.be->ops->destroy(c->gl.be);
		gl_context_destroy(&c->gl);
		free(c);
		egl_error = EGL_BAD_ALLOC;
		return EGL_NO_CONTEXT;
	}
	pthread_mutex_unlock(&egl_lock);
	return c;
}

EGLAPI EGLBoolean EGLAPIENTRY eglDestroyContext(EGLDisplay d, EGLContext context)
{
	struct egl_display *dp = dpy_of(d, 1);
	struct egl_context *c;

	if (!dp || !(c = ctx_of(context)))
		return EGL_FALSE;
	pthread_mutex_lock(&egl_lock);
	if (cur_ctx == c)
		make_current_locked(dp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	gl_context_destroy(&c->gl);
	if (c->gl.be)
		c->gl.be->ops->destroy(c->gl.be);
	c->gl.be = NULL;
	c->magic = 0;
	free(c);
	pthread_mutex_unlock(&egl_lock);
	return EGL_TRUE;
}

static EGLBoolean make_current_locked(struct egl_display *dp, EGLSurface draw, EGLSurface read, EGLContext context)
{
	struct egl_context *c = NULL;
	struct egl_surface *s = NULL;

	if (context != EGL_NO_CONTEXT) {
		if (!dp->initialized)
			return fail(EGL_NOT_INITIALIZED);
		c = ctx_of(context);
		if (!c)
			return EGL_FALSE;
		if (draw == EGL_NO_SURFACE || read == EGL_NO_SURFACE)
			return fail(EGL_BAD_MATCH);
		s = surf_of(draw);
		if (!s || !surf_of(read))
			return EGL_FALSE;
		if (read != draw)
			return fail(EGL_BAD_MATCH);
		if (s->cfg != c->cfg)
			return fail(EGL_BAD_MATCH);
		/* EGL: BAD_ACCESS only when the surface is current to a context of
		 * another thread. Switching this thread's surface to another context
		 * is fine (the old one is released below); SDL apps with two
		 * contexts on one window do it every frame (touchHLE). */
		if (c->draw && c != cur_ctx)
			return fail(EGL_BAD_ACCESS);
		if (s->ctx && s->ctx != c && s->ctx != cur_ctx)
			return fail(EGL_BAD_ACCESS);
	} else if (draw != EGL_NO_SURFACE || read != EGL_NO_SURFACE) {
		return fail(EGL_BAD_MATCH);
	}
	/* release the old binding */
	if (cur_ctx) {
		gl_end_frame(&cur_ctx->gl, 0);
		if (cur_ctx->draw) {
			cur_ctx->draw->ctx = NULL;
			cur_ctx->draw = NULL;
		}
		gl_set_window_target(&cur_ctx->gl, NULL);
	}
	cur_ctx = c;
	if (c) {
		c->draw = s;
		s->ctx = c;
		gl_set_window_target(&c->gl, surface_active_target(s));
		gl_set_cur(&c->gl);
		if (!c->ever_current) {
			c->ever_current = 1;
			c->gl.vp_x = c->gl.vp_y = 0;
			c->gl.vp_w = s->width;
			c->gl.vp_h = s->height;
			c->gl.sc_x = c->gl.sc_y = 0;
			c->gl.sc_w = s->width;
			c->gl.sc_h = s->height;
		}
		gl_viewport_update(&c->gl);
		c->gl.state_dirty |= 2;
	} else {
		gl_make_none_current();
	}
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext context)
{
	struct egl_display *dp = dpy_of(d, 0);
	EGLBoolean ok;

	if (!dp)
		return EGL_FALSE;
	pthread_mutex_lock(&egl_lock);
	ok = make_current_locked(dp, draw, read, context);
	pthread_mutex_unlock(&egl_lock);
	return ok;
}

EGLAPI EGLContext EGLAPIENTRY eglGetCurrentContext(void)
{
	return cur_ctx ? (EGLContext)cur_ctx : EGL_NO_CONTEXT;
}

EGLAPI EGLSurface EGLAPIENTRY eglGetCurrentSurface(EGLint which)
{
	if (which != EGL_DRAW && which != EGL_READ) {
		egl_error = EGL_BAD_PARAMETER;
		return EGL_NO_SURFACE;
	}
	return cur_ctx && cur_ctx->draw ? (EGLSurface)cur_ctx->draw : EGL_NO_SURFACE;
}

EGLAPI EGLDisplay EGLAPIENTRY eglGetCurrentDisplay(void)
{
	return cur_ctx ? (EGLDisplay)cur_ctx->dpy : EGL_NO_DISPLAY;
}

EGLAPI EGLBoolean EGLAPIENTRY eglQueryContext(EGLDisplay d, EGLContext context, EGLint attr, EGLint *v)
{
	struct egl_context *c;

	if (!dpy_of(d, 1) || !(c = ctx_of(context)))
		return EGL_FALSE;
	switch (attr) {
	case EGL_CONFIG_ID: *v = c->cfg->id; break;
	case EGL_CONTEXT_CLIENT_TYPE: *v = EGL_OPENGL_ES_API; break;
	case EGL_CONTEXT_CLIENT_VERSION: *v = 1; break;
	case EGL_RENDER_BUFFER: *v = c->draw ? (c->draw->is_window ? EGL_BACK_BUFFER : EGL_SINGLE_BUFFER) : EGL_NONE; break;
	default: return fail(EGL_BAD_ATTRIBUTE);
	}
	return EGL_TRUE;
}

/* ------------------------------------------------------------- swapping */

EGLAPI EGLBoolean EGLAPIENTRY eglSwapBuffers(EGLDisplay d, EGLSurface surface)
{
	gl_pgo_tick();
	struct egl_surface *s;

	if (!dpy_of(d, 1) || !(s = surf_of(surface)))
		return EGL_FALSE;
	if (!s->ctx || s->ctx != cur_ctx)
		return fail(EGL_BAD_SURFACE);
	gl_end_frame(&s->ctx->gl, 0);
	if (s->is_window) {
		int preserved = s->swap_behavior == EGL_BUFFER_PRESERVED;

		/* swapped again without drawing: a (stale) buffer is presented all the same, as Mesa does */
		if (s->need_buffer && surface_prepare(&s->target))
			return fail(EGL_BAD_ALLOC);	/* the client holds every buffer */
		if (s->cfg->samples > 0 && s->msaa_target.cpu && s->ctx->gl.be && s->ctx->gl.be->ops->resolve_msaa) {
			s->ctx->gl.be->ops->resolve_msaa(s->ctx->gl.be, &s->msaa_target, &s->target);
			s->msaa_target.undefined = preserved ? 0 : 1;
		}
		/* the display must not scan out a frame still rendering (a fenced one waits in the kernel) */
		if (s->ctx->gl.be && s->ctx->gl.be->ops->sync_scanout)
			s->ctx->gl.be->ops->sync_scanout(s->ctx->gl.be, s->target.gpu);
		else
			gl_gpu_sync(&s->ctx->gl);
		if (preserved && s->cfg->samples == 0) {
			gl_gpu_sync(&s->ctx->gl);
			s->preserved_buf = s->target;
			s->have_preserved = 1;
		}
		s->present.ops->present(&s->present, s->cur_buf, s->swap_interval);
		if (s->present.ops->late_acquire) {
			s->need_buffer = 1;	/* taken when the next frame begins (surface_prepare) */
		} else {
			surface_set_buffer(s, s->present.ops->acquire(&s->present));
			__atomic_add_fetch(&gl_window_gen, 2u, __ATOMIC_RELAXED);	/* window-backed renderbuffers follow the new buffer */
		}
	} else if (s->cfg->samples > 0 && s->msaa_target.cpu && s->ctx->gl.be && s->ctx->gl.be->ops->resolve_msaa) {
		s->ctx->gl.be->ops->resolve_msaa(s->ctx->gl.be, &s->msaa_target, &s->target);
		s->msaa_target.undefined = (s->swap_behavior != EGL_BUFFER_PRESERVED);
	}
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglSwapInterval(EGLDisplay d, EGLint interval)
{
	if (!dpy_of(d, 1))
		return EGL_FALSE;
	if (!cur_ctx || !cur_ctx->draw)
		return fail(EGL_BAD_CONTEXT);
	cur_ctx->draw->swap_interval = interval < 0 ? 0 : interval > 1 ? 1 : interval;
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglWaitGL(void)
{
	if (cur_ctx)
		gl_end_frame(&cur_ctx->gl, 1);
	return EGL_TRUE;
}

EGLAPI EGLBoolean EGLAPIENTRY eglWaitClient(void) { return eglWaitGL(); }

EGLAPI EGLBoolean EGLAPIENTRY eglWaitNative(EGLint engine)
{
	(void)engine;
	if (cur_ctx && cur_ctx->draw && cur_ctx->draw->is_window)
		cur_ctx->draw->present.ops->finish(&cur_ctx->draw->present);
	return EGL_TRUE;
}

EGLAPI __eglMustCastToProperFunctionPointerType EGLAPIENTRY eglGetProcAddress(const char *name)
{
	static const struct { const char *name; __eglMustCastToProperFunctionPointerType f; } fns[] = {
		{ "eglGetPlatformDisplayEXT", (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplayEXT },
		{ "eglCreatePlatformWindowSurfaceEXT",
		  (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurfaceEXT },
		{ "eglCreatePlatformPixmapSurfaceEXT",
		  (__eglMustCastToProperFunctionPointerType)eglCreatePlatformPixmapSurfaceEXT },
		{ "eglGetPlatformDisplay", (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplay },
		{ "eglCreatePlatformWindowSurface",
		  (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurface },
		{ "eglCreatePlatformPixmapSurface",
		  (__eglMustCastToProperFunctionPointerType)eglCreatePlatformPixmapSurface },
		/* extension functions (also exported, for loaders that only ask EGL) */
#define FN(f) { #f, (__eglMustCastToProperFunctionPointerType)f }
		FN(glGenFramebuffersOES), FN(glDeleteFramebuffersOES), FN(glBindFramebufferOES),
		FN(glIsFramebufferOES), FN(glCheckFramebufferStatusOES), FN(glFramebufferRenderbufferOES),
		FN(glFramebufferTexture2DOES), FN(glGetFramebufferAttachmentParameterivOES),
		FN(glGenRenderbuffersOES), FN(glDeleteRenderbuffersOES), FN(glBindRenderbufferOES),
		FN(glIsRenderbufferOES), FN(glRenderbufferStorageOES), FN(glGetRenderbufferParameterivOES),
		FN(glGenerateMipmapOES), FN(glDiscardFramebufferEXT),
		FN(glRenderbufferWindowBackedN72), FN(glRenderbufferWindowBackedRotatedN72),
		FN(glGetRenderbufferWindowBackedRotatedN72),
		FN(glRenderbufferStorageMultisampleAPPLE), FN(glResolveMultisampleFramebufferAPPLE),
		FN(glDrawTexsOES), FN(glDrawTexiOES), FN(glDrawTexxOES), FN(glDrawTexfOES),
		FN(glDrawTexsvOES), FN(glDrawTexivOES), FN(glDrawTexxvOES), FN(glDrawTexfvOES),
#undef FN
	};
	unsigned int i;

	if (!name)
		return NULL;
	for (i = 0; i < sizeof(fns) / sizeof(fns[0]); i++)
		if (!strcmp(name, fns[i].name))
			return fns[i].f;
	return NULL;
}

int present_write_ppm(const char *path, const struct be_target *t)
{
	FILE *f = fopen(path, "wb");
	uint32_t x, y;

	if (!f)
		return -1;
	fprintf(f, "P6\n%u %u\n255\n", t->width, t->height);
	for (y = 0; y < t->height; y++) {
		const uint32_t *row = (const uint32_t *)((const uint8_t *)t->cpu + (size_t)y * t->stride);

		for (x = 0; x < t->width; x++) {
			uint8_t rgb[3] = { row[x] >> 16 & 0xff, row[x] >> 8 & 0xff, row[x] & 0xff };

			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
	return 0;
}

/* n72 extra: the current draw target's pixels (for tests and frame dumps) */
const struct be_target *n72_egl_current_target(void)
{
	return cur_ctx && cur_ctx->draw ? &cur_ctx->draw->target : NULL;
}
