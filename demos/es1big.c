/* SPDX-License-Identifier: MIT */
/*
 * es1big: one frame of many full-screen quads, to make a scene that is too
 * large for the 1 MiB parameter buffer (parameter buffer tests).
 *
 *   es1big [-n quads] [-f frames] [-b] [-r]
 *     -n  full-screen quads per frame (default 50)
 *     -f  frames (default 1); each frame ends with exactly one eglSwapBuffers
 *     -b  blend (SRC_ALPHA, ONE_MINUS_SRC_ALPHA, alpha 0.5)
 *     -r  read back before the last swap (default: after, contents then undefined)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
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

static void report(int W, int H)
{
	static const int sx[] = { 2, 160, 317, 80, 240 }, sy[] = { 2, 240, 477, 400, 100 };
	uint8_t *rgba = malloc((size_t)W * H * 4);
	uint32_t sum = 0;
	size_t k;
	int i;

	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	for (k = 0; k < (size_t)W * H * 4; k++)
		sum = sum * 31 + rgba[k];
	for (i = 0; i < 5; i++) {
		const uint8_t *p = rgba + ((size_t)sy[i] * W + sx[i]) * 4;

		printf("  (%3d,%3d) %02x%02x%02x%02x\n", sx[i], sy[i], p[0], p[1], p[2], p[3]);
	}
	printf("checksum %08x\n", sum);
	free(rgba);
}

int main(int argc, char **argv)
{
	int quads = 50, frames = 1, blend = 0, readfirst = 0, i, q, W, H;
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface surf;
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE };
	struct n72_native_window win = { 0, 0, 0 };
	static const GLfloat verts[] = { 0, 0, 320, 0, 0, 480, 320, 0, 320, 480, 0, 480 };
	GLubyte colors[6 * 4];
	double t0, t1;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc) quads = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-f") && i + 1 < argc) frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-b")) blend = 1;
		else if (!strcmp(argv[i], "-r")) readfirst = 1;
		else { fprintf(stderr, "usage: es1big [-n quads] [-f frames] [-b] [-r]\n"); return 2; }
	}
	if (quads < 1 || frames < 1)
		return 2;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, attribs, &cfg, 1, &n) || n < 1) {
		fprintf(stderr, "EGL init/config failed: %#x\n", eglGetError());
		return 1;
	}
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreateWindowSurface(dpy, cfg, &win, NULL);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) {
		fprintf(stderr, "EGL setup failed: %#x\n", eglGetError());
		return 1;
	}
	eglSwapInterval(dpy, 0);
	eglQuerySurface(dpy, surf, EGL_WIDTH, &n); W = n;
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &n); H = n;
	printf("es1big: %dx%d, %d frame(s) of clear + %d full-screen quads (%d triangles)%s, one swap per frame, no glFinish\n",
	       W, H, frames, quads, quads * 2, blend ? ", blended alpha 0.5" : "");
	fflush(stdout);

	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 320, 0, 480, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClearColor(0.f, 0.f, 0.f, 1.f);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, verts);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, colors);
	if (blend) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}

	t0 = now();
	for (i = 0; i < frames; i++) {
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		for (q = 0; q < quads; q++) {
			int v;

			for (v = 0; v < 6; v++) {	/* colours vary per quad and per vertex */
				colors[v * 4 + 0] = (q * 37 + v * 41) & 0xff;
				colors[v * 4 + 1] = (q * 71 + v * 13 + 50) & 0xff;
				colors[v * 4 + 2] = (q * 23 + v * 67 + 100) & 0xff;
				colors[v * 4 + 3] = blend ? 128 : 255;
			}
			glDrawArrays(GL_TRIANGLES, 0, 6);
		}
		if (i == frames - 1)
			break;	/* last frame stays in the back buffer for the readback */
		eglSwapBuffers(dpy, surf);
	}
	if (readfirst)
		report(W, H);	/* the readback, not the swap, ends the scene */
	eglSwapBuffers(dpy, surf);
	t1 = now();
	printf("%d frame(s) in %.3f s (%.3f s per frame)\n", frames, t1 - t0, (t1 - t0) / frames);
	if (!readfirst)
		report(W, H);	/* back buffer contents after a swap are undefined */

	{
		GLenum e = glGetError();

		if (e != GL_NO_ERROR)
			printf("GL error %#x\n", e);
	}
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	return 0;
}
