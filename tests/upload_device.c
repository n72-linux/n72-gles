/* SPDX-License-Identifier: MIT */
/*
 * n72-gles on the device: what an uploaded RGB565 image looks like when it
 * is drawn, as a checksum. Run it twice, with N72_GLES_FAST_UPLOAD=1 (word
 * and burst copies, tex_blocks_arm.S) and =0 (every texel through the
 * general path): the two lines must be the same.
 *
 *   upload_device          prints "upload <checksum> ..." for a 256x224
 *                          frame read from a 2048-byte pitch (as RetroArch
 *                          sends it) and for odd sub-rectangles on top,
 *                          then the time of one upload of the frame
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GLES/gl.h>
#include <GLES/glext.h>

#ifndef GL_UNPACK_ROW_LENGTH_EXT
#define GL_UNPACK_ROW_LENGTH_EXT 0x0CF2
#endif

int main(void)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
	EGLint pb[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
	static const int rects[][4] = { { 0, 0, 256, 224 }, { 3, 5, 201, 77 }, { 64, 32, 128, 64 }, { 250, 0, 6, 224 }, { 0, 219, 256, 5 } };
	static uint16_t frame[1024 * 240];
	static uint8_t out[256 * 256 * 4];
	static const GLfloat v[] = { 0, 0, 256, 0, 256, 256, 0, 256 }, tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };
	EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface s;
	GLuint tex, rt, fb;
	uint32_t seed = 99, h = 2166136261u;
	unsigned i, r;

	if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, attribs, &cfg, 1, &n) || n < 1)
		return 2;
	ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
	s = eglCreatePbufferSurface(d, cfg, pb);
	if (!ctx || !s || !eglMakeCurrent(d, s, s, ctx))
		return 2;
	for (i = 0; i < sizeof(frame) / sizeof(frame[0]); i++) {
		seed = seed * 1664525u + 1013904223u;
		frame[i] = (uint16_t)(seed >> 13);
	}
	glGenTextures(1, &rt);
	glBindTexture(GL_TEXTURE_2D, rt);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffersOES(1, &fb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, rt, 0);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 256, 256, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
	glViewport(0, 0, 256, 256);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 256, 0, 256, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, v);
	glTexCoordPointer(2, GL_FLOAT, 0, tc);
	glColor4f(1, 1, 1, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 1024);
	printf("upload");
	for (r = 0; r < sizeof(rects) / sizeof(rects[0]); r++) {
		const int *q = rects[r];

		/* (the part's own place in the frame buffer: a pointer into it) */
		glTexSubImage2D(GL_TEXTURE_2D, 0, q[0], q[1], q[2], q[3], GL_RGB, GL_UNSIGNED_SHORT_5_6_5,
				&frame[(q[1] + (int)r) * 1024 + q[0] + (r ? 2 * (int)r : 0)]);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, out);
		for (i = 0; i < sizeof(out); i++)
			h = (h ^ out[i]) * 16777619u;
		printf(" %08x", h);
	}
	printf("\n");
	{
		/* the time of the upload alone: the 256x224 frame 300 times, nothing drawn in between */
		struct timespec t0, t1;

		glFinish();
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (i = 0; i < 300; i++)
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame + (i & 7) * 1024);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		printf("256x224 RGB565 from a 2048-byte pitch: %.3f ms an upload\n",
		       ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 300);
	}
	{
		/* an emulator's XRGB8888 frame: BGRA, 256x240, tight rows (NES) */
		static uint32_t f32[256 * 240];
		struct timespec t0, t1;
		GLuint t32;

		for (i = 0; i < sizeof(f32) / sizeof(f32[0]); i++) {
			seed = seed * 1664525u + 1013904223u;
			f32[i] = seed | 0xff000000u;
		}
		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
		glGenTextures(1, &t32);
		glBindTexture(GL_TEXTURE_2D, t32);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, 256, 256, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, NULL);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 240, GL_BGRA_EXT, GL_UNSIGNED_BYTE, f32);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 5, 7, 201, 77, GL_BGRA_EXT, GL_UNSIGNED_BYTE, f32 + 1000);
		glClear(GL_COLOR_BUFFER_BIT);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, out);
		for (h = 2166136261u, i = 0; i < sizeof(out); i++)
			h = (h ^ out[i]) * 16777619u;
		printf("upload32 %08x\n", h);
		glFinish();
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (i = 0; i < 200; i++)
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 240, GL_BGRA_EXT, GL_UNSIGNED_BYTE, f32);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		printf("256x240 BGRA8888, tight rows: %.3f ms an upload\n",
		       ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 200);
	}
	return 0;
}
