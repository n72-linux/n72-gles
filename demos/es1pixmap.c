/* SPDX-License-Identifier: MIT */
/*
 * es1pixmap: GL into memory the application owns (the n72 pixmap surface
 * n72-ui uses for GPU text). Allocates an XRGB8888 buffer through /dev/mbx,
 * fills it with a pattern on the CPU, draws blended A8-textured quads (a
 * glyph-atlas-like texture) over it through eglCreatePixmapSurface, finishes,
 * and checks pixels. -s shows the buffer on the display (2D copy).
 *
 *   es1pixmap [-s] [-n N] [-W w] [-H h]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <n72egl.h>
#ifndef N72_HOST
#include <sys/ioctl.h>
#include <linux/apple-mbx.h>
#include "../src/mbxmem.h"
#else
#include "../src/gl_context.h"	/* struct be_target for the PPM dump */
#endif

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
	int show = 0, frames = 1, i, bad = 0, x, y;
	uint32_t W = 320, H = 480, stride;
	uint32_t *px;
	struct n72_native_pixmap pm;
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface surf;
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_NONE };
	GLubyte atlas[32 * 32];
	GLuint tex;
	double t0;
#ifndef N72_HOST
	int fd;
	struct mbx_buf buf;
#endif

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-s")) show = 1;
		else if (!strcmp(argv[i], "-n") && i + 1 < argc) frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-W") && i + 1 < argc) W = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-H") && i + 1 < argc) H = atoi(argv[++i]);
		else { fprintf(stderr, "usage: es1pixmap [-s] [-n N] [-W w] [-H h]\n"); return 2; }
	}
	stride = (W * 4 + 63) & ~63u;
#ifndef N72_HOST
	fd = mbx_open();
	if (fd < 0 || mbx_alloc(fd, stride * H, 0, &buf)) {	/* uncached: no cache maintenance needed */
		perror("/dev/mbx");
		return 1;
	}
	px = buf.cpu;
	pm.gpu_addr = buf.gpu;
	pm.handle = buf.handle;
	n72_egl_set_mbx_fd(fd);			/* EGL shares our descriptor */
#else
	px = calloc(1, stride * H);
	pm.gpu_addr = 0x1000000;
	pm.handle = 0;
#endif
	pm.cpu = px;
	pm.width = W;
	pm.height = H;
	pm.stride = stride;
	pm.format = N72_PIXMAP_XRGB8888;

	/* CPU pattern: dark grey with a lighter 16-px grid */
	for (y = 0; y < (int)H; y++)
		for (x = 0; x < (int)W; x++)
			px[y * (stride / 4) + x] = (x % 16 == 0 || y % 16 == 0) ? 0xff404040 : 0xff202020;

	/* glyph-like atlas: 4 "glyphs" of 16x16 in a 32x32 A8 texture: filled box, ring, diagonal, dots */
	for (y = 0; y < 32; y++)
		for (x = 0; x < 32; x++) {
			int gx = x % 16, gy = y % 16, g = (y / 16) * 2 + x / 16, v = 0;

			switch (g) {
			case 0: v = gx > 1 && gx < 14 && gy > 1 && gy < 14 ? 255 : 0; break;
			case 1: v = (gx == 2 || gx == 13 || gy == 2 || gy == 13) && gx >= 2 && gx <= 13 && gy >= 2 && gy <= 13 ? 255 : 0; break;
			case 2: v = abs(gx - gy) <= 1 ? 255 : 0; break;
			default: v = (gx % 4 == 1 && gy % 4 == 1) ? 255 : 0; break;
			}
			atlas[y * 32 + x] = (GLubyte)v;
		}

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, attribs, &cfg, 1, &n) || n < 1) {
		fprintf(stderr, "EGL init failed: %#x\n", eglGetError());
		return 1;
	}
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreatePixmapSurface(dpy, cfg, &pm, NULL);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) {
		fprintf(stderr, "EGL setup failed: %#x\n", eglGetError());
		return 1;
	}
	printf("es1pixmap: %s, %ux%u stride %u at GPU %08x\n", glGetString(GL_RENDERER), W, H, stride, pm.gpu_addr);

	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, W, 0, H, -1, 1);		/* 1 unit = 1 pixel, y up */
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 32, 32, 0, GL_ALPHA, GL_UNSIGNED_BYTE, atlas);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glEnable(GL_TEXTURE_2D);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glEnable(GL_SCISSOR_TEST);
	glScissor(0, 0, W, H - 40);		/* nothing in the top 40 rows */

	t0 = now();
	for (i = 0; i < frames; i++) {
		int g;

		/* 4 glyphs, 64x64 each, in a row at y = 100..164 (GL, bottom-up), white/yellow/cyan/magenta */
		for (g = 0; g < 4; g++) {
			float x0 = 20 + g * 72, y0 = 100, x1 = x0 + 64, y1 = y0 + 64;
			float u0 = (g % 2) * 0.5f, v0 = (g / 2) * 0.5f, u1 = u0 + 0.5f, v1 = v0 + 0.5f;
			GLfloat v[] = { x0, y0, x1, y0, x1, y1, x0, y1 };
			GLfloat uv[] = { u0, v1, u1, v1, u1, v0, u0, v0 };	/* atlas row 0 at the top */
			static const GLfloat cols[4][4] = { { 1, 1, 1, 1 }, { 1, 1, 0, 1 }, { 0, 1, 1, 1 }, { 1, 0, 1, 0.5f } };

			glColor4f(cols[g][0], cols[g][1], cols[g][2], cols[g][3]);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glTexCoordPointer(2, GL_FLOAT, 0, uv);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		}
		/* one glyph into the scissored-out top band: must not appear */
		{
			GLfloat v[] = { 20, (float)H - 30, 84, (float)H - 30, 84, (float)H + 34, 20, (float)H + 34 };
			GLfloat uv[] = { 0, 0.5f, 0.5f, 0.5f, 0.5f, 0, 0, 0 };

			glColor4f(1, 1, 1, 1);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glTexCoordPointer(2, GL_FLOAT, 0, uv);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		}
		glFinish();		/* rendered and done: the CPU may read/write the buffer again */
	}
	printf("%d frame(s) in %.1f ms\n", frames, (now() - t0) * 1e3);
	{
		GLenum e = glGetError();

		if (e)
			printf("GL error %#x\n", e);
	}

	/* checks (buffer rows are top-down; GL y 100..164 -> rows H-164 .. H-100) */
#define PX(gx, gy) px[(H - 1 - (gy)) * (stride / 4) + (gx)]
	{
		struct { int x, y; uint32_t expect; const char *what; } s[] = {
			{ 52, 132, 0xffffffff, "glyph 0 (filled box) centre: white" },
			{ 24, 132, 0xff202020, "glyph 0 margin: background (alpha 0)" },
			{ 124, 132, 0xff202020, "glyph 1 (ring) centre: background" },
			{ 124, 109, 0xffffff00, "glyph 1 ring: yellow" },
			{ 196, 132, 0xff00ffff, "glyph 2 diagonal: cyan" },
			{ 52, H - 10, 0xff202020, "scissored top band: untouched" },
			{ 8, 8, 0xff202020, "corner: untouched" },
			{ 0, 16, 0xff404040, "grid line: untouched" },
		};
		int k;

		for (k = 0; k < 8; k++) {
			uint32_t v = PX(s[k].x, s[k].y);
			int ok = (v & 0xffffff) == (s[k].expect & 0xffffff);

			printf("  (%3d,%3d) %08x %s  %s\n", s[k].x, s[k].y, v, ok ? "ok      " : "MISMATCH", s[k].what);
			bad += !ok;
		}
		{
			uint32_t v = PX(241, 157);	/* a glyph 3 dot (4x4 px at (240..243, 156..159)): 50% magenta over grey */
			int ok = (v >> 16 & 0xff) > 0x60 && (v >> 8 & 0xff) < 0x30 && (v & 0xff) > 0x60;

			printf("  (%3d,%3d) %08x %s  glyph 3 dot: ~ff901090 (50%% magenta over 202020)\n", 241, 157, v,
			       ok ? "ok      " : "MISMATCH");
			bad += !ok;
		}
	}
	printf("%s\n", bad ? "SOME SAMPLES OFF" : "samples ok");
#ifndef N72_HOST
	if (show) {
		struct mbx_fb_info fb;
		uint32_t w[16];
		struct mbx_submit sb = { .words = (uintptr_t)w, .count = 16 };

		if (!ioctl(fd, MBX_IOC_FB_INFO, &fb)) {
			uint32_t cw = W < fb.width ? W : fb.width, ch = H < fb.height ? H : fb.height;

			w[0] = 0xa0000000 | MBX_FMT_ARGB8888 | fb.stride; w[1] = fb.gpu_addr;
			w[2] = 0x94000000 | MBX_FMT_ARGB8888 | stride; w[3] = pm.gpu_addr;
			w[4] = 0x30000000; w[5] = 0x60800200; w[6] = 0x8000cccc; w[7] = 0xffffffff;
			w[8] = 0; w[9] = cw << 16 | ch;
			for (i = 10; i < 16; i++)
				w[i] = 0x70000000;
			ioctl(fd, MBX_IOC_SUBMIT, &sb);
		}
	}
#else
	if (show) {
		struct be_target t = { .cpu = px, .width = W, .height = H, .stride = stride };

		present_write_ppm("/tmp/es1pixmap.ppm", &t);
		printf("wrote /tmp/es1pixmap.ppm\n");
	}
#endif
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	return bad != 0;
}
