/* SPDX-License-Identifier: MIT */
/*
 * es1gbm: the GBM/KMS path a third-party client takes (what SDL2's kmsdrm
 * driver and kmscube do), with raw DRM ioctls instead of libdrm:
 * open /dev/dri/card0, gbm_create_device, gbm_surface_create, EGL through
 * eglGetPlatformDisplayEXT(EGL_PLATFORM_GBM_KHR), a config whose
 * EGL_NATIVE_VISUAL_ID matches the surface format, then per frame:
 * render, eglSwapBuffers, gbm_surface_lock_front_buffer, ADDFB (cached in
 * the bo's user data), page flip with an event, release the previous bo.
 *
 *   es1gbm [-n frames] [-f xrgb|argb] [-d 0|1 depth]
 */
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES/gl.h>
#include <gbm.h>

static int drm;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void fb_destroy(struct gbm_bo *bo, void *data)
{
	uint32_t id = (uint32_t)(uintptr_t)data;

	(void)bo;
	ioctl(drm, DRM_IOCTL_MODE_RMFB, &id);
}

static uint32_t fb_of(struct gbm_bo *bo)
{
	struct drm_mode_fb_cmd c = { 0 };

	if (gbm_bo_get_user_data(bo))
		return (uint32_t)(uintptr_t)gbm_bo_get_user_data(bo);
	c.width = gbm_bo_get_width(bo);
	c.height = gbm_bo_get_height(bo);
	c.pitch = gbm_bo_get_stride(bo);
	c.bpp = 32;
	c.depth = 24;
	c.handle = gbm_bo_get_handle(bo).u32;
	if (ioctl(drm, DRM_IOCTL_MODE_ADDFB, &c)) {
		perror("ADDFB");
		return 0;
	}
	gbm_bo_set_user_data(bo, (void *)(uintptr_t)c.fb_id, fb_destroy);
	return c.fb_id;
}

static void wait_flip(void)
{
	struct pollfd p = { .fd = drm, .events = POLLIN };
	char buf[256];

	if (poll(&p, 1, 500) > 0 && read(drm, buf, sizeof(buf)) < 0)
		perror("read event");
}

int main(int argc, char **argv)
{
	int frames = 300, depth = 1, i, n;
	uint32_t fmt = GBM_FORMAT_XRGB8888;
	struct drm_mode_card_res res = { 0 };
	uint32_t crtcs[2], conns[2], encs[2];
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_modeinfo modes[4];
	struct drm_mode_crtc set = { 0 };
	struct gbm_device *gbm;
	struct gbm_surface *gs;
	struct gbm_bo *bo, *prev = NULL;
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_dpy;
	EGLDisplay dpy;
	EGLConfig cfgs[8], cfg = NULL;
	EGLContext ctx;
	EGLSurface surf;
	const char *ext;
	double t0;
	unsigned int W, H;

	for (i = 1; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "-n")) frames = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-d")) depth = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-f")) fmt = strcmp(argv[i + 1], "argb") ? GBM_FORMAT_XRGB8888 : GBM_FORMAT_ARGB8888;
	}
	drm = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (drm < 0) {
		perror("/dev/dri/card0");
		return 1;
	}
	res.crtc_id_ptr = (uintptr_t)crtcs;
	res.connector_id_ptr = (uintptr_t)conns;
	res.encoder_id_ptr = (uintptr_t)encs;
	res.count_crtcs = res.count_connectors = res.count_encoders = 2;
	if (ioctl(drm, DRM_IOCTL_MODE_GETRESOURCES, &res) || !res.count_crtcs || !res.count_connectors)
		return 1;
	conn.connector_id = conns[0];
	conn.modes_ptr = (uintptr_t)modes;
	conn.count_modes = 4;
	if (ioctl(drm, DRM_IOCTL_MODE_GETCONNECTOR, &conn) || !conn.count_modes)
		return 1;
	W = modes[0].hdisplay;
	H = modes[0].vdisplay;

	gbm = gbm_create_device(drm);
	if (!gbm) {
		perror("gbm_create_device");
		return 1;
	}
	printf("gbm backend %s, %ux%u, XR24 %d AR24 %d AB24 %d\n", gbm_device_get_backend_name(gbm), W, H,
	       gbm_device_is_format_supported(gbm, GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING),
	       gbm_device_is_format_supported(gbm, GBM_FORMAT_ARGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING),
	       gbm_device_is_format_supported(gbm, GBM_FORMAT_ABGR8888, GBM_BO_USE_SCANOUT));
	{	/* SDL's cursor bo */
		struct gbm_bo *c = gbm_bo_create(gbm, 64, 64, GBM_FORMAT_ARGB8888,
						 GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE | GBM_BO_USE_LINEAR);
		static uint32_t px[64 * 64];

		printf("cursor bo %s, stride %u, write %d\n", c ? "ok" : "FAILED", c ? gbm_bo_get_stride(c) : 0,
		       c ? gbm_bo_write(c, px, sizeof(px)) : -1);
		gbm_bo_destroy(c);
	}
	gs = gbm_surface_create(gbm, W, H, fmt, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (!gs)
		return 1;

	ext = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
	printf("client extensions: %s\n", ext ? ext : "(none)");
	get_dpy = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	dpy = get_dpy ? get_dpy(EGL_PLATFORM_GBM_KHR, gbm, NULL) : EGL_NO_DISPLAY;
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
		fprintf(stderr, "EGL display failed (%#x)\n", eglGetError());
		return 1;
	}
	{
		EGLint attribs[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
				     EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, depth ? 16 : 0, EGL_NONE };

		if (!eglChooseConfig(dpy, attribs, cfgs, 8, &n))
			return 1;
		for (i = 0; i < n; i++) {
			EGLint vid;

			eglGetConfigAttrib(dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &vid);
			if ((uint32_t)vid == fmt) {
				cfg = cfgs[i];
				break;
			}
		}
	}
	if (!cfg) {
		fprintf(stderr, "no config with the surface's visual\n");
		return 1;
	}
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) {
		fprintf(stderr, "EGL surface/context failed (%#x)\n", eglGetError());
		return 1;
	}
	printf("GL_RENDERER %s, free buffers %d\n", glGetString(GL_RENDERER), gbm_surface_has_free_buffers(gs));

	glViewport(0, 0, W, H);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	if (depth)
		glEnable(GL_DEPTH_TEST);
	t0 = now();
	for (i = 0; i < frames; i++) {
		static const GLfloat v[] = { 0, .8f, 0, -.7f, -.6f, 0, .7f, -.6f, 0 };
		static const GLubyte c[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255 };
		uint32_t fb;

		glClearColor(.1f, .1f, .2f + .3f * (i % 60) / 60.f, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glLoadIdentity();
		glScalef(1, (float)W / H, 1);
		glRotatef(i * 3.f, 0, 0, 1);
		glVertexPointer(3, GL_FLOAT, 0, v);
		glColorPointer(4, GL_UNSIGNED_BYTE, 0, c);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		eglSwapBuffers(dpy, surf);

		bo = gbm_surface_lock_front_buffer(gs);
		if (!bo || !(fb = fb_of(bo))) {
			fprintf(stderr, "frame %d: no front buffer\n", i);
			return 1;
		}
		if (!prev) {
			set.crtc_id = crtcs[0];
			set.fb_id = fb;
			set.mode = modes[0];
			set.mode_valid = 1;
			set.set_connectors_ptr = (uintptr_t)conns;
			set.count_connectors = 1;
			if (ioctl(drm, DRM_IOCTL_MODE_SETCRTC, &set)) {
				perror("SETCRTC");
				return 1;
			}
		} else {
			struct drm_mode_crtc_page_flip pf = {
				.crtc_id = crtcs[0], .fb_id = fb, .flags = DRM_MODE_PAGE_FLIP_EVENT,
			};

			if (ioctl(drm, DRM_IOCTL_MODE_PAGE_FLIP, &pf))
				perror("PAGE_FLIP");
			else
				wait_flip();
			gbm_surface_release_buffer(gs, prev);
		}
		prev = bo;
	}
	printf("%d frames in %.2f s: %.1f fps\n", frames, now() - t0, frames / (now() - t0));
	{	/* read back a pixel of the shown buffer through the mapping-free path: GL */
		unsigned char px[4];

		glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		printf("centre pixel of the last frame rendered: %u %u %u\n", px[0], px[1], px[2]);
	}
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	gbm_surface_release_buffer(gs, prev);
	gbm_surface_destroy(gs);
	gbm_device_destroy(gbm);
	close(drm);
	return 0;
}
