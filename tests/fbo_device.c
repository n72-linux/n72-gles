/* SPDX-License-Identifier: MIT */
/*
 * n72-gles on the device: framebuffer objects on the MBX, offscreen (EGL
 * pbuffer, no display needed). The same checks as the host test_fbo, through
 * the TA backend: renderbuffer colour + depth, GL row order, depth test,
 * CopyTexImage2D out of an FBO, render to a texture sampled upright, BGRA.
 *
 *   fbo_device            prints PASS/FAIL lines, exit status = failures
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GLES/gl.h>
#include <GLES/glext.h>

static int fails;
static const int W = 64, H = 64;

static void check(int ok, const char *what, unsigned v)
{
	printf("%s  %s (%08x)\n", ok ? "PASS" : "FAIL", what, v);
	fails += !ok;
}

struct mt_dev_arg {
	EGLDisplay d;
	EGLConfig cfg;
	float r, g, b;
	int er, eg, eb;
	int ok;
};

static void *mt_dev_worker(void *arg)
{
	struct mt_dev_arg *m = arg;
	EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
	EGLSurface s = eglCreatePbufferSurface(m->d, m->cfg, pb);
	EGLContext c = eglCreateContext(m->d, m->cfg, EGL_NO_CONTEXT, NULL);
	unsigned char px[4];

	m->ok = 0;
	if (!s || !c || !eglMakeCurrent(m->d, s, s, c))
		return NULL;
	glViewport(0, 0, 16, 16);
	glClearColor(m->r, m->g, m->b, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	m->ok = abs((int)px[0] - m->er) <= 2 && abs((int)px[1] - m->eg) <= 2 && abs((int)px[2] - m->eb) <= 2;
	eglMakeCurrent(m->d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(m->d, s);
	eglDestroyContext(m->d, c);
	eglReleaseThread();
	return NULL;
}

static unsigned pixel(int x, int y)
{
	unsigned char p[4];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	return (unsigned)p[3] << 24 | (unsigned)p[2] << 16 | (unsigned)p[1] << 8 | p[0];
}

static int near(unsigned v, int r, int g, int b)
{
	return abs((int)(v & 0xff) - r) <= 2 && abs((int)(v >> 8 & 0xff) - g) <= 2 &&
	       abs((int)(v >> 16 & 0xff) - b) <= 2;
}

static void ortho(int w, int h)
{
	glViewport(0, 0, w, h);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, w, 0, h, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
}

static void quad(float x0, float y0, float x1, float y1, float z)
{
	GLfloat v[] = { x0, y0, z, x1, y0, z, x1, y1, z, x0, y1, z };

	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, v);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
}

static void tex_quad(float x0, float y0, float x1, float y1)
{
	GLfloat v[] = { x0, y0, x1, y0, x1, y1, x0, y1 };
	GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, v);
	glTexCoordPointer(2, GL_FLOAT, 0, tc);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisable(GL_TEXTURE_2D);
}

int main(void)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
	EGLint pb[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
	EGLConfig cfg;
	EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLContext ctx;
	EGLSurface s;
	GLuint fb, rb[2], tex, tex2;
	unsigned char img[8 * 8 * 4];
	int i;

	if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, attribs, &cfg, 1, &n) || n < 1) {
		printf("FAIL  EGL init/config\n");
		return 1;
	}
	ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
	s = eglCreatePbufferSurface(d, cfg, pb);
	if (!ctx || !s || !eglMakeCurrent(d, s, s, ctx)) {
		printf("FAIL  EGL context/pbuffer\n");
		return 1;
	}
	printf("      %s / %s\n      %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION),
	       glGetString(GL_EXTENSIONS));
	check(strstr((const char *)glGetString(GL_EXTENSIONS), "GL_OES_framebuffer_object") != NULL,
	      "OES_framebuffer_object advertised", 0);
	check(eglGetProcAddress("glGenFramebuffersOES") != NULL, "eglGetProcAddress finds the OES functions", 0);

	ortho(W, H);
	glClearColor(0.25f, 0.25f, 0.25f, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	glGenFramebuffersOES(1, &fb);
	glGenRenderbuffersOES(2, rb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb[0]);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, 32, 16);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, rb[0]);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb[1]);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_DEPTH_COMPONENT16_OES, 32, 16);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, rb[1]);
	check(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES,
	      "renderbuffer FBO complete", glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES));

	ortho(32, 16);
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glColor4f(0, 1, 0, 1);
	quad(0, 0, 8, 4, 0);
	check(near(pixel(2, 1), 0, 255, 0), "MBX into an FBO: quad at the bottom-left", pixel(2, 1));
	check(near(pixel(20, 12), 255, 0, 0), "MBX into an FBO: clear colour elsewhere", pixel(20, 12));
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glColor4f(1, 0, 1, 1);
	quad(16, 0, 32, 16, 0.5f);	/* nearer */
	glColor4f(0, 0, 1, 1);
	quad(16, 0, 32, 16, -0.5f);
	check(near(pixel(24, 8), 255, 0, 255), "FBO depth buffer on the MBX", pixel(24, 8));
	glDisable(GL_DEPTH_TEST);
	glEnable(GL_SCISSOR_TEST);
	glScissor(0, 12, 4, 4);
	glClearColor(0, 1, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	check(near(pixel(1, 14), 0, 255, 255) && near(pixel(1, 2), 0, 255, 0),
	      "scissored clear on GL rows", pixel(1, 14));

	/* touchHLE's present path */
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 32, 16, 0);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	ortho(W, H);
	check(near(pixel(40, 40), 64, 64, 64), "pbuffer untouched by FBO drawing", pixel(40, 40));
	tex_quad(0, 0, 64, 32);
	check(near(pixel(4, 2), 0, 255, 0), "CopyTexImage2D from the FBO: upright (green bottom-left)", pixel(4, 2));
	check(near(pixel(2, 29), 0, 255, 255), "CopyTexImage2D from the FBO: cyan top-left", pixel(2, 29));

	/* end-of-frame depth clear + GL_DEPTH_TEST without a mid-frame glReadPixels */
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	ortho(32, 16);
	glClearColor(0.2f, 0.2f, 0.2f, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glColor4f(1, 0, 0, 1);
	quad(16, 0, 32, 16, 0.5f);	/* nearer */
	glColor4f(0, 0, 1, 1);
	quad(16, 0, 32, 16, -0.5f);	/* farther */
	glDisable(GL_DEPTH_TEST);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	check(near(pixel(24, 8), 255, 0, 0), "FBO end-of-frame depth clear + GL_DEPTH_TEST", pixel(24, 8));
	check(near(pixel(4, 4), 51, 51, 51), "FBO end-of-frame clear colour", pixel(4, 4));

	/* render to a texture */
	glGenTextures(1, &tex2);
	glBindTexture(GL_TEXTURE_2D, tex2);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 32, 32, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex2, 0);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, 0);
	check(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES,
	      "texture FBO complete", glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES));
	ortho(32, 32);
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 1, 1, 1);
	quad(0, 0, 16, 16, 0);
	check(near(pixel(4, 4), 255, 255, 255), "MBX into a texture: read back", pixel(4, 4));
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	ortho(W, H);
	glBindTexture(GL_TEXTURE_2D, tex2);
	tex_quad(0, 32, 64, 64);
	check(near(pixel(8, 36), 255, 255, 255), "rendered texture sampled upright: white bottom-left", pixel(8, 36));
	check(near(pixel(56, 60), 0, 0, 255), "rendered texture sampled upright: blue top-right", pixel(56, 60));

	/* BGRA */
	for (i = 0; i < 64; i++) {
		img[i * 4] = 200;
		img[i * 4 + 1] = 100;
		img[i * 4 + 2] = 10;
		img[i * 4 + 3] = 255;
	}
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, 8, 8, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, img);
	tex_quad(0, 0, 64, 64);
	check(near(pixel(32, 32), 10, 100, 200), "BGRA texture", pixel(32, 32));

	/* a non-uniform twiddled texture: every texel a function of (x, y) */
	{
		static unsigned char g[64 * 32 * 4];
		int x, y, bad = 0;
		GLuint gt;

		for (y = 0; y < 32; y++)
			for (x = 0; x < 64; x++) {
				unsigned char *p = g + (y * 64 + x) * 4;

				p[0] = (unsigned char)(x * 4); p[1] = (unsigned char)(y * 8); p[2] = (unsigned char)((x ^ y) * 3);
				p[3] = 255;
			}
		glGenTextures(1, &gt);
		glBindTexture(GL_TEXTURE_2D, gt);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, g);
		tex_quad(0, 0, 64, 32);		/* 1:1 into the bottom 64x32 of the pbuffer */
		for (y = 1; y < 32; y += 6)
			for (x = 1; x < 64; x += 9) {
				unsigned v = pixel(x, y);
				const unsigned char *p = g + (y * 64 + x) * 4;

				if (!near(v, p[0], p[1], p[2]))
					bad++;
			}
		check(bad == 0, "non-uniform twiddled texture samples right (bad samples)", (unsigned)bad);
		glDeleteTextures(1, &gt);
	}

	/* hardware mipmap sampling: distinct solid colors per level + trilinear blend + non-square gen */
	{
		static const unsigned char cols[7][4] = {
			{ 255,   0,   0, 255 },	/* L0: 64x64 red */
			{   0, 255,   0, 255 },	/* L1: 32x32 green */
			{   0,   0, 255, 255 },	/* L2: 16x16 blue */
			{ 255, 255,   0, 255 },	/* L3:  8x8  yellow */
			{   0, 255, 255, 255 },	/* L4:  4x4  cyan */
			{ 255,   0, 255, 255 },	/* L5:  2x2  magenta */
			{ 255, 255, 255, 255 },	/* L6:  1x1  white */
		};
		static unsigned char lv[64 * 64 * 4];
		GLuint mt;
		int l;
		unsigned tri_px;

		glGenTextures(1, &mt);
		glBindTexture(GL_TEXTURE_2D, mt);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		for (l = 0; l < 7; l++) {
			int sz = 64 >> l, k;

			for (k = 0; k < sz * sz; k++)
				memcpy(lv + k * 4, cols[l], 4);
			glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, sz, sz, 0, GL_RGBA, GL_UNSIGNED_BYTE, lv);
		}
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 64, 64);
		check(near(pixel(32, 32), 255, 0, 0), "HW mipmap 64x64 -> L0 red", pixel(32, 32));

		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 16, 16);
		check(near(pixel(8, 8), 0, 0, 255), "HW mipmap 16x16 -> L2 blue", pixel(8, 8));

		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 8, 8);
		check(near(pixel(4, 4), 255, 255, 0), "HW mipmap 8x8 -> L3 yellow", pixel(4, 4));

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 22, 22);
		tri_px = pixel(11, 11);
		check((tri_px & 0xff) < 20 && (tri_px >> 8 & 0xff) > 40 && (tri_px >> 16 & 0xff) > 40,
		      "HW trilinear 22x22 blends L1 green + L2 blue", tri_px);

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 16, 16);
		check(near(pixel(8, 8), 255, 0, 0), "HW mipmap disabled with GL_LINEAR -> L0 red", pixel(8, 8));

		/* non-square 64x16 distinct solid colors per level (verify HW non-square offsets + max_level) */
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_FALSE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		for (l = 0; l < 7; l++) {
			int w = (64 >> l) ? (64 >> l) : 1;
			int h = (16 >> l) ? (16 >> l) : 1;
			int k;

			for (k = 0; k < w * h; k++)
				memcpy(lv + k * 4, cols[l], 4);
			glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, lv);
		}
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 64, 16);
		check(near(pixel(32, 8), 255, 0, 0), "non-square 64x16 -> L0 red", pixel(32, 8));
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 16, 4);
		check(near(pixel(8, 2), 0, 0, 255), "non-square 16x4 -> L2 blue", pixel(8, 2));

		/* glTexSubImage2D + GL_GENERATE_MIPMAP activates mipmaps after initial NULL upload */
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 16, 16);
		for (i = 0; i < 64 * 64; i++)
			memcpy(lv + i * 4, cols[1], 4);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, lv);
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 16, 16);
		check(glGetError() == GL_NO_ERROR && near(pixel(8, 8), 0, 255, 0),
		      "glTexSubImage2D GL_GENERATE_MIPMAP 16x16 -> green", pixel(8, 8));

		/* PVRTC4 32x32 6-level solid color mipmap chain */
		{
			static const unsigned pv_cols[6] = {
				0xfc00fc00u, /* L0 32x32: red */
				0x83e083e0u, /* L1 16x16: green */
				0x801f801eu, /* L2  8x8:  blue */
				0xffe0ffe0u, /* L3  4x4:  yellow */
				0xffe0ffe0u, /* L4  2x2:  yellow */
				0xffe0ffe0u, /* L5  1x1:  yellow */
			};
			static unsigned pv_buf[64 * 2];
			GLuint pt;

			glGenTextures(1, &pt);
			glBindTexture(GL_TEXTURE_2D, pt);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			for (l = 0; l < 6; l++) {
				int sz = 32 >> l;
				int bw = (sz >> 2) < 2 ? 2 : (sz >> 2);
				int nb = bw * bw, k;

				for (k = 0; k < nb; k++) {
					pv_buf[k * 2 + 0] = 0x00000000u;
					pv_buf[k * 2 + 1] = pv_cols[l];
				}
				glCompressedTexImage2D(GL_TEXTURE_2D, l, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG,
						       sz, sz, 0, nb * 8, pv_buf);
			}
			glClear(GL_COLOR_BUFFER_BIT);
			tex_quad(0, 0, 32, 32);
			check(near(pixel(16, 16), 255, 0, 0), "HW PVRTC4 mipmap 32x32 -> L0 red", pixel(16, 16));
			glClear(GL_COLOR_BUFFER_BIT);
			tex_quad(0, 0, 8, 8);
			check(near(pixel(4, 4), 0, 0, 255), "HW PVRTC4 mipmap 8x8 -> L2 blue", pixel(4, 4));
			glDeleteTextures(1, &pt);
			glBindTexture(GL_TEXTURE_2D, mt);
		}
		glDeleteTextures(1, &mt);
	}

	/* multitexturing + GL_COMBINE DOT3_RGBA + glDrawTexOES + 4x MSAA resolve on hardware */
	{
		GLuint t0, t1, fb_ms, crb_ms, fb_res, crb_res;
		static unsigned char a[8 * 8 * 4], b[8 * 8 * 4];
		static const GLfloat v[] = { 0, 0, 16, 0, 16, 16, 0, 16 };
		static const GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };
		GLint crop[4] = { 0, 0, 8, 8 };

		for (i = 0; i < 64; i++) {
			a[i * 4 + 0] = 200; a[i * 4 + 1] = 80;  a[i * 4 + 2] = 40;  a[i * 4 + 3] = 255;
			b[i * 4 + 0] = 20;  b[i * 4 + 1] = 100; b[i * 4 + 2] = 120; b[i * 4 + 3] = 255;
		}
		glGenTextures(1, &t0);
		glGenTextures(1, &t1);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, t0);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, a);
		glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_CROP_RECT_OES, crop);

		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, t1);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, b);

		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glActiveTexture(GL_TEXTURE0);
		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glActiveTexture(GL_TEXTURE1);
		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
		glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD);
		glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_PREVIOUS);
		glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_TEXTURE);

		glEnableClientState(GL_VERTEX_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, v);
		glClientActiveTexture(GL_TEXTURE0);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glClientActiveTexture(GL_TEXTURE1);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		check(near(pixel(8, 8), 220, 180, 160), "HW 2-unit ADD combine -> (220,180,160)", pixel(8, 8));

		glDisable(GL_TEXTURE_2D);
		glClientActiveTexture(GL_TEXTURE1);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glClientActiveTexture(GL_TEXTURE0);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);

		glActiveTexture(GL_TEXTURE0);
		glDrawTexiOES(20, 0, 0, 16, 16);
		check(near(pixel(28, 8), 200, 80, 40), "glDrawTexiOES matches tex0", pixel(28, 8));
		glDisable(GL_TEXTURE_2D);

		/* 4x MSAA FBO + HW bilinear resolve (solid + subpixel edge) + 2x MSAA */
		glGenFramebuffersOES(1, &fb_ms);
		glGenFramebuffersOES(1, &fb_res);
		glGenRenderbuffersOES(1, &crb_ms);
		glGenRenderbuffersOES(1, &crb_res);
		glBindRenderbufferOES(GL_RENDERBUFFER_OES, crb_ms);
		glRenderbufferStorageMultisampleAPPLE(GL_RENDERBUFFER_OES, 4, GL_RGBA8_OES, 16, 16);
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_ms);
		glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, crb_ms);
		glBindRenderbufferOES(GL_RENDERBUFFER_OES, crb_res);
		glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, 16, 16);
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_res);
		glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, crb_res);

		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_ms);
		ortho(16, 16);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glColor4f(1, 0, 0, 1);
		quad(0, 0, 8.5f, 16, 0);
		glBindFramebufferOES(GL_READ_FRAMEBUFFER_APPLE, fb_ms);
		glBindFramebufferOES(GL_DRAW_FRAMEBUFFER_APPLE, fb_res);
		glResolveMultisampleFramebufferAPPLE();
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_res);
		{
			unsigned ep = pixel(8, 8);
			check(near(pixel(4, 8), 255, 0, 0), "HW 4x MSAA solid fill", pixel(4, 8));
			check((ep & 0xff) > 90 && (ep & 0xff) < 170, "HW 4x MSAA subpixel edge AA (~128)", ep);
		}

		glBindRenderbufferOES(GL_RENDERBUFFER_OES, crb_ms);
		glRenderbufferStorageMultisampleAPPLE(GL_RENDERBUFFER_OES, 2, GL_RGBA8_OES, 16, 16);
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_ms);
		glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, crb_ms);
		ortho(16, 16);
		glClearColor(0, 1, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glBindFramebufferOES(GL_READ_FRAMEBUFFER_APPLE, fb_ms);
		glBindFramebufferOES(GL_DRAW_FRAMEBUFFER_APPLE, fb_res);
		glResolveMultisampleFramebufferAPPLE();
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_res);
		check(near(pixel(8, 8), 0, 255, 0), "HW 2x MSAA resolve", pixel(8, 8));

		glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
		ortho(W, H);
		glDeleteFramebuffersOES(1, &fb_ms);
		glDeleteFramebuffersOES(1, &fb_res);
		glDeleteRenderbuffersOES(1, &crb_ms);
		glDeleteRenderbuffersOES(1, &crb_res);
		glDeleteTextures(1, &t0);
		glDeleteTextures(1, &t1);
	}

	/* DOT3_RGB combine on hardware */
	{
		GLuint dt;
		unsigned char nm[8 * 8 * 4];

		for (i = 0; i < 64; i++) {
			nm[i * 4 + 0] = 128; nm[i * 4 + 1] = 128; nm[i * 4 + 2] = 255; nm[i * 4 + 3] = 255;
		}
		glGenTextures(1, &dt);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, dt);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, nm);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
		glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_DOT3_RGB);
		glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_TEXTURE);
		glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_PRIMARY_COLOR);
		glColor4f(0.5f, 0.5f, 1.0f, 1.0f);
		{
			static const GLfloat v[] = { 0, 0, 32, 0, 32, 32, 0, 32 };
			static const GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_TEXTURE_COORD_ARRAY);
			glVertexPointer(2, GL_FLOAT, 0, v);
			glTexCoordPointer(2, GL_FLOAT, 0, tc);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			check(near(pixel(16, 16), 255, 255, 255), "HW DOT3_RGB (0,0,1) dot (0,0,1) -> ~255", pixel(16, 16));
			for (i = 0; i < 64; i++) {
				nm[i * 4 + 0] = 255; nm[i * 4 + 1] = 128; nm[i * 4 + 2] = 128;
			}
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, nm);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			check(near(pixel(16, 16), 0, 0, 0), "HW DOT3_RGB (1,0,0) dot (0,0,1) -> ~0", pixel(16, 16));
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			glDisableClientState(GL_VERTEX_ARRAY);
		}
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glDisable(GL_TEXTURE_2D);
		glDeleteTextures(1, &dt);
	}

	/* Hardware fog (LINEAR untextured + textured, EXP, EXP2) on VGP */
	{
		static const GLfloat fc[4] = { 0.f, 0.f, 1.f, 1.f };
		GLuint ft;
		unsigned char wt[8 * 8 * 4];
		unsigned px_lin, px_tex, px_exp, px_exp2;

		memset(wt, 255, sizeof(wt));
		glGenTextures(1, &ft);
		glBindTexture(GL_TEXTURE_2D, ft);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, wt);

		glMatrixMode(GL_PROJECTION);
		glLoadIdentity();
		glOrthof(0, W, 0, H, 0, 20);	/* z_eye = -5 -> z_ndc = -0.5 */
		glMatrixMode(GL_MODELVIEW);
		glLoadIdentity();
		glEnable(GL_FOG);
		glFogfv(GL_FOG_COLOR, fc);

		glFogf(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 0.f);
		glFogf(GL_FOG_END, 10.f);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glColor4f(1, 0, 0, 1);
		quad(0, 0, 64, 64, -5.f);
		px_lin = pixel(32, 32);
		check(abs((int)(px_lin & 0xff) - 128) <= 8 && (px_lin >> 8 & 0xff) <= 4 &&
		      abs((int)(px_lin >> 16 & 0xff) - 128) <= 8,
		      "HW VGP fog GL_LINEAR untextured z=-5 -> ~purple", px_lin);

		glClear(GL_COLOR_BUFFER_BIT);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glEnable(GL_TEXTURE_2D);
		{
			static const GLfloat v[] = { 0, 0, -5, 64, 0, -5, 64, 64, -5, 0, 64, -5 };
			static const GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_TEXTURE_COORD_ARRAY);
			glVertexPointer(3, GL_FLOAT, 0, v);
			glTexCoordPointer(2, GL_FLOAT, 0, tc);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			glDisableClientState(GL_VERTEX_ARRAY);
		}
		glDisable(GL_TEXTURE_2D);
		px_tex = pixel(32, 32);
		check(abs((int)(px_tex & 0xff) - 128) <= 8 && (px_tex >> 8 & 0xff) <= 4 &&
		      abs((int)(px_tex >> 16 & 0xff) - 128) <= 8,
		      "HW VGP fog GL_LINEAR textured z=-5 -> ~purple", px_tex);

		glFogf(GL_FOG_MODE, GL_EXP);
		glFogf(GL_FOG_DENSITY, 0.2f);	/* exp(-0.2*5) = exp(-1) ~= 0.368 -> ~94 red, ~161 blue */
		glClear(GL_COLOR_BUFFER_BIT);
		quad(0, 0, 64, 64, -5.f);
		px_exp = pixel(32, 32);
		check(abs((int)(px_exp & 0xff) - 94) <= 12 && abs((int)(px_exp >> 16 & 0xff) - 161) <= 12,
		      "HW VGP fog GL_EXP z=-5 -> exp(-1) blend", px_exp);

		glFogf(GL_FOG_MODE, GL_EXP2);
		glFogf(GL_FOG_DENSITY, 0.2f);	/* exp(-1) ~= 0.368 */
		glClear(GL_COLOR_BUFFER_BIT);
		quad(0, 0, 64, 64, -5.f);
		px_exp2 = pixel(32, 32);
		check(abs((int)(px_exp2 & 0xff) - 94) <= 12 && abs((int)(px_exp2 >> 16 & 0xff) - 161) <= 12,
		      "HW VGP fog GL_EXP2 z=-5 -> exp(-1) blend", px_exp2);

		glDisable(GL_FOG);
		glDeleteTextures(1, &ft);
		ortho(W, H);
	}

	/* VGP user clip plane GL_CLIP_PLANE0 */
	{
		GLfloat plane[4] = { 1.f, 0.f, 0.f, -32.f };

		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glClipPlanef(GL_CLIP_PLANE0, plane);
		glEnable(GL_CLIP_PLANE0);
		glColor4f(0, 1, 0, 1);
		quad(0, 0, 64, 64, 0);
		glDisable(GL_CLIP_PLANE0);
		check(near(pixel(16, 32), 0, 0, 0), "VGP GL_CLIP_PLANE0 clips x<32", pixel(16, 32));
		check(near(pixel(48, 32), 0, 255, 0), "VGP GL_CLIP_PLANE0 keeps x>32", pixel(48, 32));
	}

	/* Native hardware lines & points */
	{
		static const GLfloat lv[] = { 8, 16, 56, 16, 8, 48, 56, 48 };
		static const GLfloat lsv[] = { 8, 24, 32, 24, 56, 40 };
		static const GLfloat pv[] = { 16, 32, 48, 32 };

		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glLineWidth(4.0f);
		glColor4f(1, 0, 0, 1);
		glEnableClientState(GL_VERTEX_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, lv);
		glDrawArrays(GL_LINES, 0, 4);
		check(near(pixel(32, 16), 255, 0, 0), "HW GL_LINES seg 0 red", pixel(32, 16));
		check(near(pixel(32, 48), 255, 0, 0), "HW GL_LINES seg 1 red", pixel(32, 48));
		check(near(pixel(32, 32), 0, 0, 0), "HW GL_LINES gap black", pixel(32, 32));

		glClear(GL_COLOR_BUFFER_BIT);
		glColor4f(0, 1, 0, 1);
		glVertexPointer(2, GL_FLOAT, 0, lsv);
		glDrawArrays(GL_LINE_STRIP, 0, 3);
		check(near(pixel(20, 24), 0, 255, 0), "HW GL_LINE_STRIP seg 0 green", pixel(20, 24));
		check(near(pixel(44, 32), 0, 255, 0), "HW GL_LINE_STRIP seg 1 green", pixel(44, 32));

		glClear(GL_COLOR_BUFFER_BIT);
		glPointSize(8.0f);
		glColor4f(0, 0, 1, 1);
		glVertexPointer(2, GL_FLOAT, 0, pv);
		glDrawArrays(GL_POINTS, 0, 2);
		glDisableClientState(GL_VERTEX_ARRAY);
		check(near(pixel(16, 32), 0, 0, 255), "HW GL_POINTS[0] blue", pixel(16, 32));
		check(near(pixel(48, 32), 0, 0, 255), "HW GL_POINTS[1] blue", pixel(48, 32));
		check(near(pixel(8, 8), 0, 0, 0), "HW point outside black", pixel(8, 8));
	}

	/* Destination alpha (EGL_ALPHA_SIZE = 8) */
	{
		EGLint aa[] = { EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
		EGLint apb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
		EGLConfig acfg;
		EGLint an = 0;
		EGLSurface as;
		EGLContext ac;

		eglChooseConfig(d, aa, &acfg, 1, &an);
		as = an ? eglCreatePbufferSurface(d, acfg, apb) : EGL_NO_SURFACE;
		ac = an ? eglCreateContext(d, acfg, EGL_NO_CONTEXT, NULL) : EGL_NO_CONTEXT;
		if (as && ac && eglMakeCurrent(d, as, as, ac)) {
			GLint abits = 0;
			glGetIntegerv(GL_ALPHA_BITS, &abits);
			check(abits == 8, "EGL_ALPHA_SIZE=8 gives GL_ALPHA_BITS==8", (unsigned)abits);
			ortho(16, 16);
			glClearColor(0, 0, 0, 0.5f);
			glClear(GL_COLOR_BUFFER_BIT);
			glEnable(GL_BLEND);
			glBlendFunc(GL_DST_ALPHA, GL_ZERO);
			glColor4f(1, 0, 0, 1);
			quad(0, 0, 16, 16, 0);
			glDisable(GL_BLEND);
			{
				unsigned dp = pixel(8, 8);
				check(abs((int)(dp & 0xff) - 128) <= 6, "HW GL_DST_ALPHA blend against 0.5 alpha", dp);
			}

			/* Hardware partial glColorMask (untextured, masked clear, alpha-tested, textured) */
			{
				GLuint cmt;
				static unsigned char cpx[8 * 8 * 4];
				unsigned p;
				int k;

				for (k = 0; k < 64; k++) {
					cpx[k * 4 + 0] = 200; cpx[k * 4 + 1] = 210;
					cpx[k * 4 + 2] = 220; cpx[k * 4 + 3] = 230;
				}
				glGenTextures(1, &cmt);
				glBindTexture(GL_TEXTURE_2D, cmt);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
				glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, cpx);

				glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
				glClearColor(10.f / 255.f, 20.f / 255.f, 30.f / 255.f, 40.f / 255.f);
				glClear(GL_COLOR_BUFFER_BIT);
				glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
				glColor4f(200.f / 255.f, 210.f / 255.f, 220.f / 255.f, 230.f / 255.f);
				quad(0, 0, 16, 16, 0);
				p = pixel(8, 8);
				check(abs((int)(p & 0xff) - 200) <= 2 && abs((int)(p >> 8 & 0xff) - 20) <= 2 &&
				      abs((int)(p >> 16 & 0xff) - 220) <= 2 && abs((int)(p >> 24 & 0xff) - 40) <= 2,
				      "HW partial glColorMask untextured preserves G/A", p);

				glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
				tex_quad(0, 0, 16, 16);
				p = pixel(8, 8);
				check(abs((int)(p & 0xff) - 200) <= 2 && abs((int)(p >> 8 & 0xff) - 210) <= 2 &&
				      abs((int)(p >> 16 & 0xff) - 220) <= 2 && abs((int)(p >> 24 & 0xff) - 230) <= 2,
				      "HW partial glColorMask textured preserves R/B", p);

				glEnable(GL_ALPHA_TEST);
				glAlphaFunc(GL_GREATER, 0.5f);
				glColorMask(GL_TRUE, GL_FALSE, GL_FALSE, GL_FALSE);
				glColor4f(50.f / 255.f, 60.f / 255.f, 70.f / 255.f, 240.f / 255.f);
				quad(0, 0, 16, 16, 0);
				p = pixel(8, 8);
				check(abs((int)(p & 0xff) - 50) <= 2 && abs((int)(p >> 8 & 0xff) - 210) <= 2 &&
				      abs((int)(p >> 16 & 0xff) - 220) <= 2 && abs((int)(p >> 24 & 0xff) - 230) <= 2,
				      "HW partial glColorMask + alpha test preserves G/B/A", p);
				glDisable(GL_ALPHA_TEST);

				glColorMask(GL_FALSE, GL_FALSE, GL_TRUE, GL_FALSE);
				glClearColor(1.f, 1.f, 99.f / 255.f, 1.f);
				glClear(GL_COLOR_BUFFER_BIT);
				p = pixel(8, 8);
				check(abs((int)(p & 0xff) - 50) <= 2 && abs((int)(p >> 8 & 0xff) - 210) <= 2 &&
				      abs((int)(p >> 16 & 0xff) - 99) <= 2 && abs((int)(p >> 24 & 0xff) - 230) <= 2,
				      "HW masked glClear updates B only", p);

				glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
				glColor4f(1, 1, 1, 1);
				glDeleteTextures(1, &cmt);
			}

			/* Hardware glLogicOp: test all 16 opcodes + overriding GL_BLEND */
			{
				static const struct { GLenum op; const char *name; } ops[16] = {
					{ GL_CLEAR, "CLEAR" }, { GL_AND, "AND" }, { GL_AND_REVERSE, "AND_REVERSE" }, { GL_COPY, "COPY" },
					{ GL_AND_INVERTED, "AND_INVERTED" }, { GL_NOOP, "NOOP" }, { GL_XOR, "XOR" }, { GL_OR, "OR" },
					{ GL_NOR, "NOR" }, { GL_EQUIV, "EQUIV" }, { GL_INVERT, "INVERT" }, { GL_OR_REVERSE, "OR_REVERSE" },
					{ GL_COPY_INVERTED, "COPY_INVERTED" }, { GL_OR_INVERTED, "OR_INVERTED" }, { GL_NAND, "NAND" }, { GL_SET, "SET" },
				};
				unsigned dst = 0x55f055aau, src = 0xaa0f33ccu; /* ABGR: R=aa/cc G=55/33 B=f0/0f A=55/aa */
				int oi, bad = 0;

				glEnable(GL_COLOR_LOGIC_OP);
				glEnable(GL_BLEND);
				glBlendFunc(GL_ZERO, GL_ZERO);
				for (oi = 0; oi < 16; oi++) {
					unsigned exp = 0, got;

					switch (oi) {
					case 0:  exp = 0u; break;
					case 1:  exp = src & dst; break;
					case 2:  exp = src & ~dst; break;
					case 3:  exp = src; break;
					case 4:  exp = ~src & dst; break;
					case 5:  exp = dst; break;
					case 6:  exp = src ^ dst; break;
					case 7:  exp = src | dst; break;
					case 8:  exp = ~(src | dst); break;
					case 9:  exp = ~(src ^ dst); break;
					case 10: exp = ~dst; break;
					case 11: exp = src | ~dst; break;
					case 12: exp = ~src; break;
					case 13: exp = ~src | dst; break;
					case 14: exp = ~(src & dst); break;
					case 15: exp = 0xffffffffu; break;
					}
					glClearColor((dst & 0xff) / 255.f, (dst >> 8 & 0xff) / 255.f,
						     (dst >> 16 & 0xff) / 255.f, (dst >> 24 & 0xff) / 255.f);
					glClear(GL_COLOR_BUFFER_BIT);
					glLogicOp(ops[oi].op);
					glColor4f((src & 0xff) / 255.f, (src >> 8 & 0xff) / 255.f,
						  (src >> 16 & 0xff) / 255.f, (src >> 24 & 0xff) / 255.f);
					quad(0, 0, 16, 16, 0);
					got = pixel(8, 8);
					/* Check RGB channels (24-bit); also log full word if mismatch */
					if ((got & 0xffffffu) != (exp & 0xffffffu)) {
						printf("  logicop %s: got=%08x exp=%08x\n", ops[oi].name, got, exp);
						bad++;
					}
				}
				glLogicOp(GL_COPY);
				glDisable(GL_COLOR_LOGIC_OP);
				glDisable(GL_BLEND);
				glColor4f(1, 1, 1, 1);
				check(bad == 0, "HW glLogicOp all 16 ops match bitwise RGB (bad count)", (unsigned)bad);
			}
			eglMakeCurrent(d, s, s, ctx);
			eglDestroySurface(d, as);
			eglDestroyContext(d, ac);
		} else {
			check(0, "EGL_ALPHA_SIZE=8 config/context", 0);
		}
		ortho(W, H);
	}

	/* Paletted texture GL_PALETTE4_RGBA8_OES */
	{
		GLuint pt;
		unsigned char pdata[16 * 4 + 8 * 8 / 2];

		memset(pdata, 0, sizeof(pdata));
		/* index 3 = (40, 160, 220, 255) */
		pdata[3 * 4 + 0] = 40; pdata[3 * 4 + 1] = 160; pdata[3 * 4 + 2] = 220; pdata[3 * 4 + 3] = 255;
		memset(pdata + 16 * 4, 0x33, 8 * 8 / 2);
		glGenTextures(1, &pt);
		glBindTexture(GL_TEXTURE_2D, pt);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_PALETTE4_RGBA8_OES, 8, 8, 0, sizeof(pdata), pdata);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		tex_quad(0, 0, 64, 64);
		check(near(pixel(32, 32), 40, 160, 220), "GL_PALETTE4_RGBA8_OES unpacked & sampled", pixel(32, 32));
		glDeleteTextures(1, &pt);
	}

	/* Two-sided lighting */
	{
		static const GLfloat ldir[] = { 0, 0, 1, 0 };
		static const GLfloat ldiff[] = { 1, 1, 1, 1 };
		static const GLfloat lamb[] = { 0, 0, 0, 1 };
		static const GLfloat mamb[] = { 0, 0, 0, 1 };
		static const GLfloat mdiff[] = { 0.8f, 0.4f, 0.2f, 1 };
		static const GLfloat bqv[] = { 0, 0, 0, 0, 64, 0, 64, 64, 0, 64, 0, 0 };	/* clockwise -> back-facing */
		unsigned px_off, px_on;

		glClearColor(0, 0, 0, 1);
		glEnable(GL_LIGHTING);
		glEnable(GL_LIGHT0);
		glLightModelfv(GL_LIGHT_MODEL_AMBIENT, lamb);
		glLightfv(GL_LIGHT0, GL_POSITION, ldir);
		glLightfv(GL_LIGHT0, GL_DIFFUSE, ldiff);
		glLightfv(GL_LIGHT0, GL_AMBIENT, lamb);
		glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, mamb);
		glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, mdiff);
		glNormal3f(0, 0, 1);
		glEnableClientState(GL_VERTEX_ARRAY);
		glVertexPointer(3, GL_FLOAT, 0, bqv);

		glLightModelf(GL_LIGHT_MODEL_TWO_SIDE, 0.f);
		glClear(GL_COLOR_BUFFER_BIT);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		px_off = pixel(32, 32);

		glLightModelf(GL_LIGHT_MODEL_TWO_SIDE, 1.f);
		glClear(GL_COLOR_BUFFER_BIT);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		px_on = pixel(32, 32);

		glDisableClientState(GL_VERTEX_ARRAY);
		glLightModelf(GL_LIGHT_MODEL_TWO_SIDE, 0.f);
		glDisable(GL_LIGHT0);
		glDisable(GL_LIGHTING);
		check(near(px_off, 204, 102, 51), "two-sided off: back face +Z normal still faces light", px_off);
		/* With two-sided lighting on and clockwise winding, normal is flipped to (0,0,-1), away from +Z light */
		check(near(px_on, 0, 0, 0), "two-sided on: flipped back-face normal faces away -> dark", px_on);
	}

	/* Multi-threaded contexts */
	{
		pthread_t th[2];
		struct mt_dev_arg ma[2] = {
			{ d, cfg, 1, 0, 0, 255, 0, 0, 0 },
			{ d, cfg, 0, 1, 1, 0, 255, 255, 0 },
		};
		pthread_create(&th[0], NULL, mt_dev_worker, &ma[0]);
		pthread_create(&th[1], NULL, mt_dev_worker, &ma[1]);
		pthread_join(th[0], NULL);
		pthread_join(th[1], NULL);
		check(ma[0].ok && ma[1].ok, "multi-threaded contexts + eglReleaseThread", ((unsigned)ma[0].ok << 1) | (unsigned)ma[1].ok);
	}

	/* STENCIL_INDEX8_OES renderbuffer reports 0 stencil bits on MBX (unbacked) */
	{
		GLuint srb = 0;
		GLint sbits = -1;

		glGenRenderbuffersOES(1, &srb);
		glBindRenderbufferOES(GL_RENDERBUFFER_OES, srb);
		glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_STENCIL_INDEX8_OES, 16, 16);
		glGetRenderbufferParameterivOES(GL_RENDERBUFFER_OES, GL_RENDERBUFFER_STENCIL_SIZE_OES, &sbits);
		glDeleteRenderbuffersOES(1, &srb);
		check(sbits == 0, "MBX STENCIL_INDEX8_OES reports 0 stencil bits", (unsigned)sbits);
	}

	glDeleteFramebuffersOES(1, &fb);
	glDeleteRenderbuffersOES(2, rb);
	glDeleteTextures(1, &tex);
	glDeleteTextures(1, &tex2);
	check(glGetError() == GL_NO_ERROR, "no GL error", glGetError());
	eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglTerminate(d);
	printf("RESULT %d failure(s)\n", fails);
	return fails;
}
