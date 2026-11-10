/* SPDX-License-Identifier: MIT */
/*
 * es1tri: the smallest GLES 1.1 test. Clears to dark grey and draws one
 * Gouraud triangle (red top, green bottom-left, blue bottom-right: the same
 * picture as `mbxta -S tri`), N frames, then dumps the last frame as
 * XRGB8888 320x480 (top row first) and prints a checksum and sample pixels.
 *
 *   es1tri [-n frames] [-o /tmp/es1tri.raw] [-D] [-s] [-q]
 *     -D  use the config without a depth buffer
 *     -s  swap interval 0
 *     -q  no frame dump
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <n72egl.h>

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
	const char *out = "/tmp/es1tri.raw";
	int frames = 60, depth = 1, interval = 1, quiet = 0, i, W, H;
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface surf;
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE };
	struct n72_native_window win = { 0, 0, 0 };
	double t0, t1;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc) frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
		else if (!strcmp(argv[i], "-D")) depth = 0;
		else if (!strcmp(argv[i], "-s")) interval = 0;
		else if (!strcmp(argv[i], "-q")) quiet = 1;
		else { fprintf(stderr, "usage: es1tri [-n frames] [-o file] [-D] [-s] [-q]\n"); return 2; }
	}
	if (!depth)
		attribs[3] = 0;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL)) {
		fprintf(stderr, "eglInitialize failed: %#x\n", eglGetError());
		return 1;
	}
	if (!eglChooseConfig(dpy, attribs, &cfg, 1, &n) || n < 1) {
		fprintf(stderr, "eglChooseConfig: no config\n");
		return 1;
	}
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreateWindowSurface(dpy, cfg, &win, NULL);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) {
		fprintf(stderr, "EGL setup failed: %#x\n", eglGetError());
		return 1;
	}
	eglSwapInterval(dpy, interval);
	eglQuerySurface(dpy, surf, EGL_WIDTH, &n); W = n;
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &n); H = n;
	printf("es1tri: %s / %s, %dx%d, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION), W, H,
	       depth ? "depth" : "no depth");

	{
		/* window coordinates, y up: (160,420) top, (40,60) and (280,60) */
		static const GLfloat verts[] = { 160, 420, 40, 60, 280, 60 };
		static const GLubyte colors[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255 };

		glViewport(0, 0, W, H);
		glMatrixMode(GL_PROJECTION);
		glLoadIdentity();
		glOrthof(0, 320, 0, 480, -1, 1);
		glMatrixMode(GL_MODELVIEW);
		glLoadIdentity();
		glClearColor(0x20 / 255.f, 0x20 / 255.f, 0x20 / 255.f, 1.f);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, verts);
		glColorPointer(4, GL_UNSIGNED_BYTE, 0, colors);
		if (depth)
			glEnable(GL_DEPTH_TEST);

		t0 = now();
		for (i = 0; i < frames; i++) {
			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			if (i == frames - 1)
				break;	/* keep the last frame in the back buffer for the dump */
			eglSwapBuffers(dpy, surf);
		}
		glFinish();
		t1 = now();
	}
	{
		GLenum e = glGetError();

		if (e != GL_NO_ERROR)
			printf("GL error %#x\n", e);
	}
	printf("%d frames in %.3f s (%.1f fps)\n", frames, t1 - t0, frames / (t1 - t0 > 0 ? t1 - t0 : 1e-9));

	if (!quiet) {
		uint8_t *rgba = malloc((size_t)W * H * 4);
		uint32_t *xrgb = malloc((size_t)W * H * 4);
		uint32_t sum = 0, cnt = 0;
		const struct { int x, y; const char *what; } s[] = {
			{ 160, 72, "near red vertex (expect ~ffxx0404)" }, { 54, 414, "near green (~ff04xx04)" },
			{ 266, 414, "near blue (~ff0404xx)" }, { 160, 300, "centroid (~ff555555)" },
			{ 2, 2, "corner (ff202020)" }, { 317, 477, "corner (ff202020)" },
		};
		int x, y;
		FILE *f;

		glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		for (y = 0; y < H; y++)
			for (x = 0; x < W; x++) {
				const uint8_t *p = rgba + ((size_t)(H - 1 - y) * W + x) * 4;
				uint32_t v = 0xff000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];

				xrgb[(size_t)y * W + x] = v;
				sum = sum * 31 + v;
				cnt += v != 0xff202020u;
			}
		f = fopen(out, "wb");
		if (f) {
			fwrite(xrgb, 4, (size_t)W * H, f);
			fclose(f);
			printf("wrote %s (%dx%d XRGB8888, top row first)\n", out, W, H);
		}
		printf("checksum %08x, %u pixels changed (expect ~43200)\n", sum, cnt);
		for (i = 0; i < 6; i++)
			printf("  (%3d,%3d) %08x  %s\n", s[i].x, s[i].y, xrgb[(size_t)s[i].y * W + s[i].x], s[i].what);
		free(rgba);
		free(xrgb);
	}
	eglSwapBuffers(dpy, surf);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	return 0;
}
