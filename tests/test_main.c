/* SPDX-License-Identifier: MIT */
/*
 * n72-gles host tests: the front end through the software backend (pixel
 * checks of transforms, clipping, lighting, textures, blending, scissor)
 * and the MBX backend's recorded TA word stream (state words, vertex
 * layout, clears, terminate).
 */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <n72egl.h>
#include <n72mbxmem.h>
#include "mbxmem_host.h"
#include "gl_context.h"
#include "gbm_int.h"
#include "vgp_emu.h"

static int failures, checks;
static EGLDisplay dpy;
static EGLContext ctx;
static EGLSurface surf;
static int W = 64, H = 64;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t pixel(int x, int y)	/* GL window coords (y up), returns 0xAABBGGRR */
{
	uint8_t p[4];

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
	return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static int near_rgb(uint32_t v, int r, int g, int b, int tol)
{
	return abs((int)(v & 0xff) - r) <= tol && abs((int)(v >> 8 & 0xff) - g) <= tol &&
	       abs((int)(v >> 16 & 0xff) - b) <= tol;
}

static void setup(int depth)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, depth ? 16 : 0, EGL_NONE };
	EGLint pb[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
	EGLConfig cfg;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	eglInitialize(dpy, NULL, NULL);
	eglChooseConfig(dpy, attribs, &cfg, 1, &n);
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreatePbufferSurface(dpy, cfg, pb);
	eglMakeCurrent(dpy, surf, surf, ctx);
	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
}

static void teardown(void)
{
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
}

static void ortho_pixels(void)	/* 1 unit = 1 pixel, origin bottom-left */
{
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, W, 0, H, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
}

static void draw_quad(float x0, float y0, float x1, float y1, float z)
{
	GLfloat v[] = { x0, y0, z, x1, y0, z, x1, y1, z, x0, y1, z };

	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, v);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
}

/* ------------------------------------------------------------- tests */

static void test_matrix(void)
{
	GLfloat m[16], v[4];

	printf("matrix\n");
	setup(1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glTranslatef(1, 2, 3);
	glScalef(2, 2, 2);
	glGetFloatv(GL_MODELVIEW_MATRIX, m);
	CHECK(m[0] == 2 && m[12] == 1 && m[13] == 2 && m[14] == 3, "translate*scale: %g %g %g %g", m[0], m[12], m[13], m[14]);
	glLoadIdentity();
	glRotatef(90, 0, 0, 1);
	glGetFloatv(GL_MODELVIEW_MATRIX, m);
	CHECK(fabsf(m[0]) < 1e-6f && fabsf(m[1] - 1) < 1e-6f && fabsf(m[4] + 1) < 1e-6f, "rotate 90 about z: %g %g %g", m[0], m[1], m[4]);
	glPushMatrix();
	glLoadIdentity();
	glPopMatrix();
	glGetFloatv(GL_MODELVIEW_MATRIX, v);
	CHECK(fabsf(v[1] - 1) < 1e-6f, "push/pop restores");
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustumf(-1, 1, -1, 1, 1, 10);
	glGetFloatv(GL_PROJECTION_MATRIX, m);
	CHECK(m[0] == 1 && m[11] == -1 && fabsf(m[10] + 11.f / 9.f) < 1e-5f, "frustum: %g %g %g", m[0], m[10], m[11]);
	glPushMatrix(); glPushMatrix();
	CHECK(glGetError() == GL_STACK_OVERFLOW, "projection stack depth 2 overflows");
	glPopMatrix(); glPopMatrix();
	CHECK(glGetError() == GL_STACK_UNDERFLOW, "underflow");
	{
		GLint depth;

		glGetIntegerv(GL_MAX_MODELVIEW_STACK_DEPTH, &depth);
		CHECK(depth == 16, "mv stack %d", depth);
	}
	{
		/* glLoadMatrixx: every element x / 65536 exactly, whatever its sign and size */
		static const GLfixed x[16] = { 0x10000, -0x10000, 0x18000, -1, 1, 0x7fffffff, (GLfixed)0x80000000, 0x4cccc,
					       -0x4cccc, 0, 3, 0x123456, -0x654321, 0x8000, -0x8000, 0x10001 };
		GLfloat got[16];
		int k, same = 1;

		glMatrixMode(GL_MODELVIEW);
		glLoadMatrixx(x);
		glGetFloatv(GL_MODELVIEW_MATRIX, got);
		for (k = 0; k < 16; k++)
			if (got[k] != (float)x[k] * (1.0f / 65536.0f))
				same = 0;
		CHECK(same, "glLoadMatrixx: each element x / 65536");
	}
	teardown();
}

static void test_clear_and_triangle(void)
{
	printf("clear + Gouraud triangle\n");
	setup(1);
	ortho_pixels();
	glClearColor(0.125f, 0.125f, 0.125f, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	CHECK(near_rgb(pixel(1, 1), 32, 32, 32, 1), "clear colour %08x", pixel(1, 1));
	{
		GLfloat v[] = { 32, 60, 4, 4, 60, 4 };
		GLubyte c[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255 };

		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_COLOR_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, v);
		glColorPointer(4, GL_UNSIGNED_BYTE, 0, c);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		CHECK(near_rgb(pixel(32, 56), 230, 12, 12, 30), "near red vertex %08x", pixel(32, 56));
		CHECK(near_rgb(pixel(7, 6), 12, 230, 12, 30), "near green vertex %08x", pixel(7, 6));
		CHECK(near_rgb(pixel(57, 6), 12, 12, 230, 30), "near blue vertex %08x", pixel(57, 6));
		CHECK(near_rgb(pixel(32, 23), 85, 85, 85, 8), "centroid %08x", pixel(32, 23));
		CHECK(near_rgb(pixel(2, 62), 32, 32, 32, 1), "outside untouched %08x", pixel(2, 62));
		glDisableClientState(GL_COLOR_ARRAY);
	}
	CHECK(glGetError() == GL_NO_ERROR, "no GL error");
	teardown();
}

static void test_depth(void)
{
	printf("depth test\n");
	setup(1);
	ortho_pixels();		/* eye looks down -z: larger z is nearer; window z = (1 - z) / 2 */
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glEnable(GL_DEPTH_TEST);
	glColor4f(1, 0, 0, 1);
	draw_quad(8, 8, 40, 40, 0.6f);		/* window z 0.2: near */
	glColor4f(0, 0, 1, 1);
	draw_quad(24, 24, 56, 56, 0.2f);	/* window z 0.4: behind the red one */
	CHECK(near_rgb(pixel(30, 30), 255, 0, 0, 1), "LESS keeps the nearer red: %08x", pixel(30, 30));
	CHECK(near_rgb(pixel(50, 50), 0, 0, 255, 1), "blue where alone: %08x", pixel(50, 50));
	glDepthFunc(GL_ALWAYS);
	draw_quad(24, 24, 56, 56, 0.2f);
	CHECK(near_rgb(pixel(30, 30), 0, 0, 255, 1), "ALWAYS overwrites: %08x", pixel(30, 30));
	glDepthFunc(GL_LESS);
	glDepthMask(GL_FALSE);
	glClear(GL_DEPTH_BUFFER_BIT);		/* masked: no effect */
	glColor4f(0, 1, 0, 1);
	draw_quad(8, 8, 40, 40, -0.5f);		/* window z 0.75: behind everything */
	CHECK(near_rgb(pixel(30, 30), 0, 0, 255, 1), "depth clear honours the mask: %08x", pixel(30, 30));
	glDepthMask(GL_TRUE);
	glClear(GL_DEPTH_BUFFER_BIT);
	draw_quad(8, 8, 40, 40, -0.5f);
	CHECK(near_rgb(pixel(30, 30), 0, 255, 0, 1), "after a real depth clear: %08x", pixel(30, 30));
	glDepthFunc(GL_GREATER);
	glColor4f(1, 1, 0, 1);
	draw_quad(8, 8, 40, 40, -0.2f);		/* window z 0.6 < 0.75: fails GREATER */
	CHECK(near_rgb(pixel(30, 30), 0, 255, 0, 1), "GREATER rejects nearer: %08x", pixel(30, 30));
	teardown();
}

static void test_clipping(void)
{
	GLfloat big[] = { -200, -200, 200, -200, 0, 400 };	/* far outside the window */

	printf("clipping\n");
	setup(1);
	ortho_pixels();
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 1, 0, 1);
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, big);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	CHECK(near_rgb(pixel(32, 32), 255, 255, 0, 1), "huge triangle fills the window (x/y clip): %08x", pixel(32, 32));
	CHECK(near_rgb(pixel(1, 62), 255, 255, 0, 1) && near_rgb(pixel(62, 62), 255, 255, 0, 1), "corners");
	/* near-plane clipping: a quad crossing z = -1 .. 1 of the ortho volume */
	glClear(GL_COLOR_BUFFER_BIT);
	{
		GLfloat v[] = { 8, 8, -3, 56, 8, -3, 56, 56, 3, 8, 56, 3 };	/* z from -3 to 3: only |z|<=1 visible */

		glColor4f(0, 1, 1, 1);
		glVertexPointer(3, GL_FLOAT, 0, v);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		/* z = -1 at y = 8 + 48 * (2/6) = 24, z = 1 at y = 40 */
		CHECK(near_rgb(pixel(32, 32), 0, 255, 255, 1), "inside the near/far band: %08x", pixel(32, 32));
		CHECK(near_rgb(pixel(32, 16), 0, 0, 0, 1), "clipped by near: %08x", pixel(32, 16));
		CHECK(near_rgb(pixel(32, 48), 0, 0, 0, 1), "clipped by far: %08x", pixel(32, 48));
		CHECK(near_rgb(pixel(32, 26), 0, 255, 255, 1) && near_rgb(pixel(32, 38), 0, 255, 255, 1), "band edges");
	}
	/* perspective: a triangle partly behind the eye must not blow up */
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustumf(-1, 1, -1, 1, 1, 100);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClear(GL_COLOR_BUFFER_BIT);
	{
		GLfloat v[] = { -1, -1, -2, 1, -1, -2, 0, 3, 2 };	/* apex behind the eye */

		glColor4f(1, 0, 1, 1);
		glVertexPointer(3, GL_FLOAT, 0, v);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		/* base at z=-2 projects to y_ndc -0.5 (row 16); the near-plane cut at z=-1 to y_ndc 0 (row 32) */
		CHECK(near_rgb(pixel(32, 24), 255, 0, 255, 1), "visible part drawn: %08x", pixel(32, 24));
		CHECK(near_rgb(pixel(32, 40), 0, 0, 0, 1), "beyond the near plane cut: %08x", pixel(32, 40));
		CHECK(near_rgb(pixel(32, 12), 0, 0, 0, 1), "below the base: %08x", pixel(32, 12));
	}
	CHECK(glGetError() == GL_NO_ERROR, "no error");
	teardown();
}

static void test_scissor_and_viewport(void)
{
	printf("scissor and viewport\n");
	setup(0);
	ortho_pixels();
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_SCISSOR_TEST);
	glScissor(16, 16, 16, 16);
	glClearColor(1, 1, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	CHECK(near_rgb(pixel(20, 20), 255, 255, 255, 0), "scissored clear inside: %08x", pixel(20, 20));
	CHECK(near_rgb(pixel(8, 8), 0, 0, 0, 0) && near_rgb(pixel(40, 40), 0, 0, 0, 0), "scissored clear outside");
	glColor4f(1, 0, 0, 1);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(20, 20), 255, 0, 0, 0), "scissored draw inside: %08x", pixel(20, 20));
	CHECK(near_rgb(pixel(15, 20), 0, 0, 0, 0) && near_rgb(pixel(32, 20), 0, 0, 0, 0), "scissored draw outside: %08x %08x", pixel(15, 20), pixel(32, 20));
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glViewport(32, 0, 32, 32);	/* bottom-right quarter */
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glColor4f(0, 1, 0, 1);
	draw_quad(-2, -2, 2, 2, 0);	/* covers the whole clip volume: must be confined to the viewport */
	CHECK(near_rgb(pixel(40, 8), 0, 255, 0, 0), "inside the viewport: %08x", pixel(40, 8));
	CHECK(near_rgb(pixel(8, 8), 0, 0, 0, 0) && near_rgb(pixel(40, 40), 0, 0, 0, 0), "outside the viewport");
	CHECK(near_rgb(pixel(32, 0), 0, 255, 0, 0) && near_rgb(pixel(63, 31), 0, 255, 0, 0), "viewport corners");
	teardown();
}

static void test_cull(void)
{
	printf("culling\n");
	setup(0);
	ortho_pixels();
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_CULL_FACE);
	glColor4f(1, 1, 1, 1);
	draw_quad(8, 8, 56, 56, 0);		/* CCW: front */
	CHECK(near_rgb(pixel(32, 32), 255, 255, 255, 0), "CCW front face drawn");
	glClear(GL_COLOR_BUFFER_BIT);
	draw_quad(56, 8, 8, 56, 0);		/* CW */
	CHECK(near_rgb(pixel(32, 32), 0, 0, 0, 0), "CW back face culled: %08x", pixel(32, 32));
	glFrontFace(GL_CW);
	draw_quad(56, 8, 8, 56, 0);
	CHECK(near_rgb(pixel(32, 32), 255, 255, 255, 0), "CW is front with glFrontFace(GL_CW)");
	glCullFace(GL_FRONT);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_quad(56, 8, 8, 56, 0);
	CHECK(near_rgb(pixel(32, 32), 0, 0, 0, 0), "cull front");
	teardown();
}

static void test_lighting(void)
{
	static const GLfloat dir[] = { 0, 0, 1, 0 }, white[] = { 1, 1, 1, 1 }, black[] = { 0, 0, 0, 1 };
	float v[4];

	printf("lighting\n");
	setup(0);
	ortho_pixels();
	glEnable(GL_LIGHTING);
	glEnable(GL_LIGHT0);
	glLightfv(GL_LIGHT0, GL_POSITION, dir);
	glLightfv(GL_LIGHT0, GL_DIFFUSE, white);
	glLightfv(GL_LIGHT0, GL_AMBIENT, black);
	glLightModelfv(GL_LIGHT_MODEL_AMBIENT, black);
	glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, black);
	{
		static const GLfloat d[] = { 1, 0.5f, 0, 1 };

		glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, d);
	}
	glNormal3f(0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 255, 128, 0, 1), "diffuse, normal towards the light: %08x", pixel(32, 32));
	glNormal3f(0.f, 0.70710678f, 0.70710678f);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 180, 90, 0, 2), "diffuse at 45 degrees: %08x", pixel(32, 32));
	glNormal3f(0, 0, -1);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 0, 0, 0, 1), "facing away: black: %08x", pixel(32, 32));
	/* the modelview rotates normals: rotate 90 about x maps +y to +z */
	glMatrixMode(GL_MODELVIEW);
	glPushMatrix();
	glRotatef(90, 1, 0, 0);
	glNormal3f(0, 1, 0);
	{
		GLfloat q[] = { 0, 0, 0, 64, 0, 0, 64, 0, -64, 0, 0, -64 };	/* rotated into the xy plane */

		glVertexPointer(3, GL_FLOAT, 0, q);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	}
	glPopMatrix();
	CHECK(near_rgb(pixel(32, 32), 255, 128, 0, 1), "normal transformed by the modelview: %08x", pixel(32, 32));
	/* GL_NORMALIZE with a scaled modelview */
	glPushMatrix();
	glScalef(0.1f, 0.1f, 0.1f);
	glNormal3f(0, 0, 1);
	glEnable(GL_NORMALIZE);
	draw_quad(0, 0, 640, 640, 0);
	glPopMatrix();
	CHECK(near_rgb(pixel(32, 32), 255, 128, 0, 1), "GL_NORMALIZE under scale: %08x", pixel(32, 32));
	glDisable(GL_NORMALIZE);
	/* specular highlight: light along +z, normal +z, shininess: white added */
	glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
	glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 10.f);
	glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, black);
	glNormal3f(0, 0, 1);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 255, 255, 255, 1), "specular: %08x", pixel(32, 32));
	/* colour material */
	glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, black);
	glEnable(GL_COLOR_MATERIAL);
	glColor4f(0, 0, 1, 1);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 0, 0, 255, 1), "colour material diffuse: %08x", pixel(32, 32));
	glDisable(GL_COLOR_MATERIAL);
	/* a point light with attenuation: half as bright at distance 1 with linear att 1 */
	{
		static const GLfloat p[] = { 32, 32, 1, 1 };
		static const GLfloat d[] = { 1, 1, 1, 1 };

		glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, d);
		glLightfv(GL_LIGHT0, GL_POSITION, p);
		glLightf(GL_LIGHT0, GL_LINEAR_ATTENUATION, 1.f);
		glClear(GL_COLOR_BUFFER_BIT);
		{
			GLfloat q[] = { 32, 32, 0 };	/* a point exactly below the light */

			glVertexPointer(3, GL_FLOAT, 0, q);
			glPointSize(4);
			glDrawArrays(GL_POINTS, 0, 1);
		}
		CHECK(near_rgb(pixel(32, 32), 128, 128, 128, 2), "point light attenuation: %08x", pixel(32, 32));
	}
	glGetLightfv(GL_LIGHT0, GL_LINEAR_ATTENUATION, v);
	CHECK(v[0] == 1.f, "glGetLight");
	CHECK(glGetError() == GL_NO_ERROR, "no error");
	teardown();
}

/*
 * Object names: glGen* gives the lowest free names (a deleted name comes
 * back), takes them at once, and glIsTexture/glIsBuffer say no until the
 * first bind.
 */
static void test_names(void)
{
	GLuint t[4], u, b[3], f[2], r[2], x;

	printf("object names (lowest free, reused)\n");
	setup(0);
	glGenTextures(3, t);
	CHECK(t[0] && t[1] == t[0] + 1 && t[2] == t[0] + 2, "three textures in a row (%u %u %u)", t[0], t[1], t[2]);
	glGenTextures(1, &t[3]);
	CHECK(t[3] != t[0] && t[3] != t[1] && t[3] != t[2], "a generated name is taken before it is bound");
	CHECK(!glIsTexture(t[1]), "not a texture before the first bind");
	glBindTexture(GL_TEXTURE_2D, t[1]);
	CHECK(glIsTexture(t[1]), "a texture after it");
	glDeleteTextures(1, &t[1]);
	glGenTextures(1, &u);
	CHECK(u == t[1], "the deleted name comes back (%u, was %u)", u, t[1]);
	glDeleteTextures(1, &t[0]);	/* never bound */
	glDeleteTextures(1, &t[2]);
	glGenTextures(1, &x);
	CHECK(x == t[0], "the lowest of two free names (%u, wanted %u)", x, t[0]);
	glBindTexture(GL_TEXTURE_2D, t[2]);	/* a name of the application's own choosing */
	glGenTextures(1, &t[0]);
	CHECK(t[0] != t[2] && t[0] != x && t[0] != u && t[0] != t[3], "a name made by binding is not given out (%u)", t[0]);
	glBindTexture(GL_TEXTURE_2D, 0);
	glDeleteTextures(1, &t[0]); glDeleteTextures(1, &t[2]); glDeleteTextures(1, &t[3]);
	glDeleteTextures(1, &u); glDeleteTextures(1, &x);

	glGenBuffers(3, b);
	CHECK(b[1] == b[0] + 1 && b[2] == b[0] + 2 && !glIsBuffer(b[0]), "three buffers in a row, none bound yet");
	glBindBuffer(GL_ARRAY_BUFFER, b[0]);
	CHECK(glIsBuffer(b[0]), "a buffer after the bind");
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glDeleteBuffers(1, &b[0]);
	glGenBuffers(1, &x);
	CHECK(x == b[0], "the deleted buffer name comes back");
	glDeleteBuffers(1, &x); glDeleteBuffers(2, &b[1]);

	glGenFramebuffersOES(2, f);
	glGenRenderbuffersOES(2, r);
	glDeleteFramebuffersOES(1, &f[0]);
	glDeleteRenderbuffersOES(1, &r[0]);
	glGenFramebuffersOES(1, &x);
	CHECK(x == f[0], "the deleted framebuffer name comes back");
	glDeleteFramebuffersOES(1, &x);
	glGenRenderbuffersOES(1, &x);
	CHECK(x == r[0], "the deleted renderbuffer name comes back");
	glDeleteRenderbuffersOES(1, &x);
	glDeleteFramebuffersOES(1, &f[1]);
	glDeleteRenderbuffersOES(1, &r[1]);
	CHECK(glGetError() == GL_NO_ERROR, "no error");
}

static void test_texture(void)
{
	static const GLfloat uv01[] = { 0, 0, 1, 0, 1, 1, 0, 1 }, uv02[] = { 0, 0, 2, 0, 2, 1, 0, 1 };
	GLubyte img[4 * 4 * 4];
	GLushort img565[16 * 16];
	GLuint t[2];
	int i;

	printf("textures\n");
	setup(0);
	ortho_pixels();
	for (i = 0; i < 16; i++) {	/* left half red, right half blue; 4x4 (replicated to 8x8 storage) */
		int x = i % 4;

		img[i * 4] = x < 2 ? 255 : 0; img[i * 4 + 1] = 0; img[i * 4 + 2] = x < 2 ? 0 : 255; img[i * 4 + 3] = 255;
	}
	glGenTextures(2, t);
	glBindTexture(GL_TEXTURE_2D, t[0]);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, uv01);	/* (client arrays must outlive the draw calls) */
	glColor4f(1, 1, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(16, 32), 255, 0, 0, 0), "REPLACE-like modulate by white, left: %08x", pixel(16, 32));
	CHECK(near_rgb(pixel(48, 32), 0, 0, 255, 0), "right: %08x", pixel(48, 32));
	glColor4f(0.5f, 0.5f, 0.5f, 1);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(16, 32), 128, 0, 0, 1), "MODULATE halves: %08x", pixel(16, 32));
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(16, 32), 255, 0, 0, 0), "REPLACE ignores the colour: %08x", pixel(16, 32));
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glColor4f(1, 1, 1, 1);
	/* repeat wrap: uv 0..2 tiles twice */
	{
		glTexCoordPointer(2, GL_FLOAT, 0, uv02);
		draw_quad(0, 0, 64, 64, 0);
		CHECK(near_rgb(pixel(8, 32), 255, 0, 0, 0) && near_rgb(pixel(24, 32), 0, 0, 255, 0) &&
		      near_rgb(pixel(40, 32), 255, 0, 0, 0) && near_rgb(pixel(56, 32), 0, 0, 255, 0), "GL_REPEAT tiles");
		/* clamp to edge: with an 8x8 image (a 4x4 one is replicated in its 8x8 storage, so clamping
		 * beyond u = 1 would show the replica: a documented limitation) */
		{
			GLubyte img8[8 * 8 * 4];
			int k;

			for (k = 0; k < 64; k++) {
				img8[k * 4] = (k % 8) < 4 ? 255 : 0; img8[k * 4 + 1] = 0;
				img8[k * 4 + 2] = (k % 8) < 4 ? 0 : 255; img8[k * 4 + 3] = 255;
			}
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, img8);
		}
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		draw_quad(0, 0, 64, 64, 0);
		CHECK(near_rgb(pixel(8, 32), 255, 0, 0, 0) && near_rgb(pixel(24, 32), 0, 0, 255, 0), "8x8 image");
		CHECK(near_rgb(pixel(40, 32), 0, 0, 255, 0) && near_rgb(pixel(56, 32), 0, 0, 255, 0), "CLAMP_TO_EDGE holds the edge: %08x %08x", pixel(40, 32), pixel(56, 32));
	}
	/* RGB565 upload */
	for (i = 0; i < 256; i++)
		img565[i] = (i % 16) < 8 ? 0x07e0 : 0xf800;	/* green | red */
	glBindTexture(GL_TEXTURE_2D, t[1]);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 16, 16, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, img565);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexCoordPointer(2, GL_FLOAT, 0, uv01);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(16, 32), 0, 255, 0, 0) && near_rgb(pixel(48, 32), 255, 0, 0, 0), "RGB565: %08x %08x", pixel(16, 32), pixel(48, 32));
	/* sub image */
	{
		GLushort blue[4] = { 0x001f, 0x001f, 0x001f, 0x001f };

		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2, 2, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, blue);
		draw_quad(0, 0, 64, 64, 0);
		CHECK(near_rgb(pixel(2, 2), 0, 0, 255, 0) && near_rgb(pixel(16, 32), 0, 255, 0, 0), "TexSubImage: %08x", pixel(2, 2));
	}
	/* alpha texture + blending */
	{
		GLubyte a[64];
		GLuint ta;

		for (i = 0; i < 64; i++)
			a[i] = (i % 8) < 4 ? 0 : 255;
		glGenTextures(1, &ta);
		glBindTexture(GL_TEXTURE_2D, ta);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 8, 8, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glColor4f(1, 1, 1, 1);
		draw_quad(0, 0, 64, 64, 0);
		CHECK(near_rgb(pixel(16, 32), 0, 0, 0, 1) && near_rgb(pixel(48, 32), 255, 255, 255, 1), "A8 texture modulates alpha: %08x %08x", pixel(16, 32), pixel(48, 32));
		glDisable(GL_BLEND);
	}
	CHECK(glGetError() == GL_NO_ERROR, "no error (%#x)", glGetError());
	glDeleteTextures(2, t);
	CHECK(!glIsTexture(t[0]), "deleted");
	teardown();
}

static void test_blend_alpha_fog(void)
{
	printf("blending, alpha test, fog\n");
	setup(0);
	ortho_pixels();
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glColor4f(1, 0, 0, 0.5f);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 128, 0, 127, 2), "50%% red over blue: %08x", pixel(32, 32));
	glBlendFunc(GL_ONE, GL_ONE);
	glColor4f(0, 1, 0, 1);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 128, 255, 127, 2), "additive: %08x", pixel(32, 32));
	glDisable(GL_BLEND);
	glEnable(GL_ALPHA_TEST);
	glAlphaFunc(GL_GREATER, 0.6f);
	glColor4f(1, 1, 1, 0.5f);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 128, 255, 127, 2), "alpha test rejects 0.5: %08x", pixel(32, 32));
	glColor4f(1, 1, 1, 0.7f);
	draw_quad(0, 0, 64, 64, 0);
	CHECK(near_rgb(pixel(32, 32), 255, 255, 255, 0), "alpha test passes 0.7");
	glDisable(GL_ALPHA_TEST);
	/* linear fog folded into the vertex colour: z = 0 (ortho eye z 0) -> fully in fog at start 0? use start -1 end 1 */
	{
		static const GLfloat fc[] = { 0, 1, 0, 1 };

		glEnable(GL_FOG);
		glFogf(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 0.f);
		glFogf(GL_FOG_END, 1.f);
		glFogfv(GL_FOG_COLOR, fc);
		glColor4f(1, 0, 0, 1);
		draw_quad(0, 0, 64, 64, -0.5f);	/* eye z = -0.5 -> f = 0.5 */
		CHECK(near_rgb(pixel(32, 32), 128, 128, 0, 2), "fog 50%%: %08x", pixel(32, 32));
		glDisable(GL_FOG);
	}
	teardown();
}

static void test_lines_points(void)
{
	printf("lines and points\n");
	setup(0);
	ortho_pixels();
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 1, 1, 1);
	{
		GLfloat v[] = { 8, 32, 56, 32 };

		glEnableClientState(GL_VERTEX_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, v);
		glLineWidth(4);
		glDrawArrays(GL_LINES, 0, 2);
		CHECK(near_rgb(pixel(32, 32), 255, 255, 255, 0) && near_rgb(pixel(32, 30), 255, 255, 255, 0), "4 px line: %08x", pixel(32, 32));
		CHECK(near_rgb(pixel(32, 36), 0, 0, 0, 0) && near_rgb(pixel(4, 32), 0, 0, 0, 0), "line extent");
	}
	{
		GLfloat p[] = { 48, 48 };

		glVertexPointer(2, GL_FLOAT, 0, p);
		glPointSize(6);
		glDrawArrays(GL_POINTS, 0, 1);
		CHECK(near_rgb(pixel(48, 48), 255, 255, 255, 0) && near_rgb(pixel(46, 46), 255, 255, 255, 0), "point");
		CHECK(near_rgb(pixel(52, 52), 0, 0, 0, 0), "point extent");
	}
	teardown();
}

static void test_vbo_elements(void)
{
	GLuint b[2];
	GLfloat v[] = { 8, 8, 56, 8, 56, 56, 8, 56 };
	GLushort idx[] = { 0, 1, 2, 0, 2, 3 };

	printf("VBOs and DrawElements\n");
	setup(0);
	ortho_pixels();
	glClear(GL_COLOR_BUFFER_BIT);
	glGenBuffers(2, b);
	glBindBuffer(GL_ARRAY_BUFFER, b[0]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[1]);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, (void *)0);
	glColor4f(0, 1, 1, 1);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (void *)0);
	CHECK(near_rgb(pixel(32, 32), 0, 255, 255, 0), "drawn from VBOs: %08x", pixel(32, 32));
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(float) * 2, (GLfloat[]){ 40, 40 });
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (void *)0);
	CHECK(near_rgb(pixel(12, 12), 0, 0, 0, 0), "BufferSubData moved the corner: %08x", pixel(12, 12));
	{
		GLint sz;

		glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &sz);
		CHECK(sz == (GLint)sizeof(v), "buffer size %d", sz);
	}
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	glDeleteBuffers(2, b);
	CHECK(!glIsBuffer(b[0]), "deleted");
	/* byte indices from client memory, fixed-point vertices */
	{
		GLfixed fv[] = { 8 << 16, 8 << 16, 56 << 16, 8 << 16, 56 << 16, 56 << 16 };
		GLubyte bi[] = { 0, 1, 2 };

		glVertexPointer(2, GL_FIXED, 0, fv);
		glColor4x(1 << 16, 0, 0, 1 << 16);
		glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_BYTE, bi);
		CHECK(near_rgb(pixel(40, 20), 255, 0, 0, 0), "fixed point + byte indices: %08x", pixel(40, 20));
	}
	CHECK(glGetError() == GL_NO_ERROR, "no error");
	teardown();
}

static void test_errors_and_gets(void)
{
	GLint i[4];
	GLboolean b;
	GLfloat f[4];

	printf("errors and queries\n");
	setup(1);
	glEnable(0x1234);
	CHECK(glGetError() == GL_INVALID_ENUM, "bad enable");
	CHECK(glGetError() == GL_NO_ERROR, "error cleared");
	glDepthFunc(GL_LINEAR);
	CHECK(glGetError() == GL_INVALID_ENUM, "bad depth func");
	glBlendFunc(GL_SRC_COLOR, GL_ONE);
	CHECK(glGetError() == GL_INVALID_ENUM, "SRC_COLOR as src factor");
	glBlendFunc(GL_DST_COLOR, GL_SRC_COLOR);
	CHECK(glGetError() == GL_NO_ERROR, "valid factors");
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 3, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	CHECK(glGetError() == GL_NO_ERROR, "non power of two at level 0 (limited NPOT)");
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	CHECK(glGetError() == GL_INVALID_OPERATION, "internalformat != format");
	glGetIntegerv(GL_MAX_TEXTURE_SIZE, i);
	CHECK(i[0] == 1024, "max texture size %d", i[0]);
	glGetIntegerv(GL_MAX_LIGHTS, i);
	CHECK(i[0] == 8, "max lights");
	glGetIntegerv(GL_VIEWPORT, i);
	CHECK(i[2] == W && i[3] == H, "initial viewport %d %d", i[2], i[3]);
	glGetIntegerv(GL_DEPTH_BITS, i);
	CHECK(i[0] == 24, "depth bits %d", i[0]);
	glGetBooleanv(GL_DEPTH_TEST, &b);
	CHECK(!b, "depth test off by default");
	glGetFloatv(GL_COLOR_CLEAR_VALUE, f);
	CHECK(f[0] == 0 && f[3] == 0, "clear colour default");
	CHECK(glIsEnabled(GL_DITHER), "dither on by default");
	CHECK(!glIsEnabled(GL_VERTEX_ARRAY), "vertex array off by default");
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glEnableClientState(GL_NORMAL_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	CHECK(glIsEnabled(GL_VERTEX_ARRAY) && glIsEnabled(GL_COLOR_ARRAY) &&
	      glIsEnabled(GL_NORMAL_ARRAY) && glIsEnabled(GL_TEXTURE_COORD_ARRAY),
	      "glIsEnabled reflects enabled client arrays");
	glClientActiveTexture(GL_TEXTURE1);
	CHECK(!glIsEnabled(GL_TEXTURE_COORD_ARRAY), "texcoord array on unit 1 off by default");
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	CHECK(glIsEnabled(GL_TEXTURE_COORD_ARRAY), "glIsEnabled reflects unit 1 texcoord array");
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glClientActiveTexture(GL_TEXTURE0);
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	CHECK(!glIsEnabled(GL_VERTEX_ARRAY) && !glIsEnabled(GL_TEXTURE_COORD_ARRAY),
	      "glIsEnabled reflects disabled client arrays");
	CHECK(glGetError() == GL_NO_ERROR, "no error before invalid glEnable");
	glEnable(GL_VERTEX_ARRAY);
	CHECK(glGetError() == GL_INVALID_ENUM, "glEnable rejects client array");
	CHECK(!strcmp((const char *)glGetString(GL_VERSION), "OpenGL ES-CM 1.1"), "version string");
	glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES, i);
	CHECK(i[0] == GL_RGBA, "read format");
	CHECK(glGetError() == GL_NO_ERROR, "no error");
	teardown();
}

/* ------------------------------------------------------ TA stream tests */

/* Build a frame through the real MBX backend (host stub) and inspect the words. */
static uint32_t fb(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }

static int find_word(uint32_t w, uint32_t from)
{
	uint32_t i;

	for (i = from; i < host_ta_count; i++)
		if (host_ta_words[i] == w)
			return (int)i;
	return -1;
}

static void test_ta_stream(void)
{
	struct gl_context *c = gl_cur;
	struct backend *be;
	struct be_target t;
	struct be_state s;
	struct be_vertex v[3] = {
		{ 160, 60, 0.5f, 0xff0000ff, 0, 0, 0, 0 },
		{ 40, 420, 0.5f, 0xff00ff00, 0, 0, 0, 0 },
		{ 280, 420, 0.5f, 0xffff0000, 0, 0, 0, 0 },
	};
	int i, k;

	printf("MBX TA stream\n");
	(void)c;
	/* the texture word checks below are for the linear layout (default: twiddled) */
	{
		struct backend *tw = be_mbx_create(1000);
		struct gl_texture tt;

		memset(&tt, 0, sizeof(tt));
		tt.w = tt.h = tt.sw = tt.sh = 64; tt.lw = tt.lh = 6; tt.levels = 1; tt.fmt = BE_TEX_ARGB8888;
		tw->ops->tex_alloc(tw, &tt);
		CHECK(tt.twiddled == 1, "textures are twiddled by default");
		tw->ops->tex_free(tw, &tt);
		tw->ops->destroy(tw);
	}
	setenv("N72_GLES_TWIDDLE", "0", 1);
	be = be_mbx_create(1000);
	memset(&t, 0, sizeof(t));
	t.width = 320; t.height = 480; t.stride = 1280; t.gpu = 0x400000;
	t.cpu = calloc(1, 1280 * 480);
	be->ops->begin(be, &t);
	be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff202020, 1.f, 0, 0, 320, 480);
	memset(&s, 0, sizeof(s));
	s.flags = BE_COLOR_WRITE | BE_SMOOTH;
	s.depth_func = 7;
	s.blend_src = 1;
	be->ops->state(be, &s);
	be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
	be->ops->end(be);
	CHECK(host_ta_submits == 1, "one submit");
	CHECK(host_ta_last.width == 320 && host_ta_last.height == 480 && host_ta_last.stride == 1280 &&
	      host_ta_last.dst_gpu == 0x400000 && host_ta_last.flags == (MBX_TA_DISCARD | MBX_TA_CLEAR_BG),
	      "frame geometry/flags %#x", host_ta_last.flags);
	CHECK(host_ta_count > 20 && host_ta_words[host_ta_count - 1] == 0xf0000000, "terminated");
	{
		/* background load: kept without a full clear, skipped for undefined contents */
		struct mbx_ta_frame keep = host_ta_last;

		be->ops->begin(be, &t);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		CHECK(host_ta_last.flags == 0, "no clear: background loaded (%#x)", host_ta_last.flags);
		t.undefined = 1;
		be->ops->begin(be, &t);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		CHECK(host_ta_last.flags == MBX_TA_DISCARD && !t.undefined, "undefined contents: discarded, flag consumed (%#x)", host_ta_last.flags);
		be->ops->begin(be, &t);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT | BE_CLEAR_MASKED, 0xff202020, 1.f, 0, 0, 320, 480);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		CHECK(host_ta_last.flags == 0, "masked full clear: background loaded (%#x)", host_ta_last.flags);
		be->ops->begin(be, &t);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff202020, 1.f, 0, 0, 320, 480);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		host_ta_last = keep;
	}
	/* asynchronous frames: submitted with MBX_TA_ASYNC, waited for on sync */
	{
		int a0 = host_ta_async, w0 = host_waits;

		be->ops->begin(be, &t);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		CHECK(host_ta_async == a0 + 1, "frame submitted asynchronously (%d)", host_ta_async - a0);
		be->ops->sync(be);
		CHECK(host_waits == w0 + 1 && host_seq_waited == host_seq_sub, "sync waits for its sequence number");
		be->ops->sync(be);
		CHECK(host_waits == w0 + 1, "nothing left to wait for");
		be->ops->target_cpu_read(be, &t);
		CHECK(host_waits == w0 + 1, "a CPU read after sync does not wait again");
		t.sync = 1;
		be->ops->begin(be, &t);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		CHECK(host_ta_async == a0 + 1, "a pixmap target (sync) is submitted synchronously");
		t.sync = 0;
		/* full-clear at scene start uses MBX_TA_CLEAR_BG (R/B swapped ARGB, depth 0.5 when no depth clear) */
		be->ops->begin(be, &t);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff112233, 1.f, 0, 0, 320, 480);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		be->ops->sync(be);
		CHECK(host_ta_last.flags == (MBX_TA_DISCARD | MBX_TA_CLEAR_BG) &&
		      host_ta_last.clear_color == 0xff332211u && host_ta_last.clear_depth == fb(0.5f),
		      "MBX_TA_CLEAR_BG colour/depth (%#x, %08x, %08x)",
		      host_ta_last.flags, host_ta_last.clear_color, host_ta_last.clear_depth);
		CHECK(find_word(0x22200e80, 0) < 0, "no software clear triangle emitted with MBX_TA_CLEAR_BG");
		/* a clear after a draw still emits the triangle clear (ISP 0x22200e80) */
		be->ops->begin(be, &t);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff202020, 1.f, 0, 0, 320, 480);
		be->ops->end(be);
		be->ops->sync(be);
	}
	CHECK(host_ta_words[0] == 0x10000010 && host_ta_words[1] == 0, "region clip control first");
	/* preamble: PRN739 triangle */
	CHECK(host_ta_words[2] == 0x10000073 && host_ta_words[3] == 0x22200e00 && host_ta_words[8] == 0x78020000 &&
	      host_ta_words[9] == 0xb00e4000, "PRN739 state + list header");
	/* the triangle: Gouraud ISP 0x22600e80 (no depth buffer: always, no z write), list header, 3 vertices, 3 */
	k = find_word(0x22600e80, 0);
	CHECK(k > 0 && host_ta_words[k - 1] == 0x10000063 && host_ta_words[k + 1] == 0xe0000000 &&
	      host_ta_words[k + 2] == 0x503 && host_ta_words[k + 3] == 0, "triangle state block (%d)", k);
	CHECK(host_ta_words[k + 4] == 0x78020000 && host_ta_words[k + 5] == 0xb00e4000, "list header %08x", host_ta_words[k + 4]);
	CHECK(host_ta_words[k + 6] == 0 && host_ta_words[k + 7] == fb(160) && host_ta_words[k + 8] == fb(60) &&
	      host_ta_words[k + 9] == fb(0.5f) && host_ta_words[k + 10] == 0xff0000ff, "vertex 0");
	CHECK(host_ta_words[k + 21] == 3, "triangle end block");
	/* the clear after draw: flat ISP 0x22200e80, full-screen strip (0,0) (640,0) (0,960) */
	i = find_word(0x22200e80, k + 21);
	CHECK(i > 0 && host_ta_words[i - 1] == 0x10000063 && host_ta_words[i + 1] == 0xe0000000 &&
	      host_ta_words[i + 2] == 0x503 && host_ta_words[i + 3] == 0 && host_ta_words[i + 4] == 0x48000000 &&
	      host_ta_words[i + 5] == 0xb00e4000, "clear state block + strip header (%d)", i);
	CHECK(host_ta_words[i + 6] == 0 && host_ta_words[i + 7] == fb(0) && host_ta_words[i + 8] == fb(0) &&
	      host_ta_words[i + 10] == 0xff202020 && host_ta_words[i + 12] == fb(640) && host_ta_words[i + 18] == fb(960) &&
	      host_ta_words[i + 21] == 3 && host_ta_words[i + 22] == 0xf0000000, "clear triangle + terminate");
	{
		int g0 = host_ta_gem_submits, j, m;
		uint32_t handles[4];
		struct mbx_buf nb;

		for (j = 0; j < 4; j++) {
			be->ops->begin(be, &t);
			be->ops->state(be, &s);
			be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
			be->ops->end(be);
			handles[j] = host_ta_last_handle;
			CHECK(handles[j] >= 0x8000u, "async GEM TA submit %d uses NO_GPU handle (%#x)", j, handles[j]);
			for (m = 0; m < j; m++)
				CHECK(handles[j] != handles[m], "async GEM ring slot %d distinct from %d", j, m);
		}
		CHECK(host_ta_gem_submits == g0 + 4, "all 4 frames submitted via MBX_TA_GEM_WORDS");
		CHECK(host_nogpu_allocs >= 4, "ta_ring allocates with MBX_ALLOC_NO_GPU (%d total)", host_nogpu_allocs);
		be->ops->begin(be, &t);
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		CHECK(host_ta_last_handle == handles[0], "5th async frame wraps back to slot 0 handle");
		be->ops->sync(be);
		CHECK(mbx_alloc(1000, 4096, MBX_ALLOC_CONTIG | MBX_ALLOC_CACHED | MBX_ALLOC_NO_GPU, &nb) == 0 &&
		      nb.gpu == 0 && nb.handle != 0, "MBX_ALLOC_NO_GPU leaves gpu == 0 with valid handle");
		mbx_free(1000, &nb);
	}
	free(t.cpu);

	/* with a depth buffer: depth clear object, depth func/mask in the ISP, DEPTH flag; blend + alpha + texture words */
	{
		struct gl_texture tex;

		memset(&tex, 0, sizeof(tex));
		tex.w = tex.h = tex.sw = tex.sh = 64; tex.lw = tex.lh = 6;
		tex.fmt = BE_TEX_ARGB8888; tex.texclass = BE_TEXCLASS_RGBA;
		tex.min_filter = GL_LINEAR; tex.mag_filter = GL_LINEAR;
		tex.wrap_s = GL_CLAMP_TO_EDGE; tex.wrap_t = GL_REPEAT;
		tex.levels = 1;
		CHECK(be->ops->tex_alloc(be, &tex) == 0, "tex alloc");
		memset(&t, 0, sizeof(t));
		t.width = 320; t.height = 480; t.stride = 1280; t.gpu = 0x400000; t.depth_gpu = 0x900000; t.depth_cpu = (void *)1;
		be->ops->begin(be, &t);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, 0xff000000, 1.f, 0, 0, 320, 480);
		s.flags = BE_COLOR_WRITE | BE_SMOOTH | BE_DEPTH_TEST | BE_DEPTH_WRITE | BE_BLEND | BE_ALPHA_TEST | BE_TEXTURE;
		s.depth_func = 1;	/* LESS */
		s.blend_src = 4;	/* SRC_ALPHA */
		s.blend_dst = 5;	/* ONE_MINUS_SRC_ALPHA */
		s.alpha_func = 4;	/* GREATER */
		s.alpha_ref = 128;
		s.tex = &tex;
		s.tex_env = 0;
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		CHECK(host_ta_last.flags == (MBX_TA_DISCARD | MBX_TA_DEPTH | MBX_TA_DEPTH_NOSTORE) &&
		      host_ta_last.depth_gpu == 0x900000, "MBX_TA_DEPTH, depth address (flags %#x)", host_ta_last.flags);
		CHECK(find_word(0x22200e00, 24) > 0, "depth target emits ISP_CLEAR_BOTH");
		/* ISP: src 4<<29 | dst 5<<26 | 0x2000000 blend | 0x4000 punch-through (alpha test) | 0x600000 | 1 pass << 17 | LESS<<9 */
		k = find_word(0x10000067, 24);
		CHECK(k > 0, "textured state block");
		CHECK(host_ta_words[k + 1] == (4u << 29 | 5u << 26 | 0x2000000 | 0x600000 | 1u << 17 | 0x4000 | 1u << 9),
		      "ISP %08x", host_ta_words[k + 1]);
		CHECK(host_ta_words[k + 2] == (4u << 29 | 128u << 21), "TSP alpha test %08x", host_ta_words[k + 2]);
		/* tex word 1: clamp S (2<<30), repeat T, 64x64 -> 3<<24 | 3<<20, ARGB8888 0x18000 */
		CHECK(host_ta_words[k + 3] == (2u << 30 | 3u << 24 | 3u << 20 | 0x18000), "tex word 1 %08x", host_ta_words[k + 3]);
		/* word 2: bilinear 0x80000000 | levels 7<<25 | stride 64/16 << 18 | addr >> 7 */
		CHECK(host_ta_words[k + 4] == (0x80000000u | 7u << 25 | (64u & 0x7f0) << 14 | tex.gpu >> 7), "tex word 2 %08x", host_ta_words[k + 4]);
		CHECK(host_ta_words[k + 5] == 0x86084610, "combine word (RGBA modulate) %08x", host_ta_words[k + 5]);
		CHECK(host_ta_words[k + 6] == 0x2503, "format xyz+colour+uv");
		CHECK(host_ta_words[k + 8] == 0x78020000 && host_ta_words[k + 16] == 0 && host_ta_words[k + 23] == 0,
		      "7-word vertices");
		be->ops->tex_free(be, &tex);
	}
	/* scissor mask rects */
	{
		memset(&t, 0, sizeof(t));
		t.width = 320; t.height = 480; t.stride = 1280; t.gpu = 0x400000;
		be->ops->begin(be, &t);
		s.flags = BE_COLOR_WRITE | BE_SMOOTH;
		s.depth_func = 7; s.blend_src = 1; s.blend_dst = 0; s.tex = NULL;
		s.scissor_x = 10; s.scissor_y = 20; s.scissor_w = 100; s.scissor_h = 200;
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		i = find_word(0x22206f80, 0);	/* mask clear rect (full screen) */
		CHECK(i > 0 && host_ta_words[i + 3] == 3 && host_ta_words[i + 5] == 0x48000000, "mask clear rect (%d)", i);
		k = find_word(0x22207f80, i);	/* mask enable rect */
		CHECK(k > 0 && host_ta_words[k + 7] == 0 && host_ta_words[k + 8] == fb(10) && host_ta_words[k + 9] == fb(20) &&
		      host_ta_words[k + 10] == fb(1.f) && host_ta_words[k + 20] == fb(110) && host_ta_words[k + 21] == fb(220), "mask enable rect (%d)", k);
	}
	be->ops->destroy(be);

	/* small frames: a scene in a corner of a texture is a frame of that corner */
	{
		struct be_extent ext = { 0, 0, 0, 0 };
		int n0;

#define SMALL_SCENE(clear_abgr, do_clear, ew, eh) do { \
		be->ops->begin(be, &t); \
		if (do_clear) \
			be->ops->clear(be, GL_COLOR_BUFFER_BIT, clear_abgr, 1.f, 0, 0, 512, 512); \
		be->ext_w = ew; be->ext_h = eh; \
		be->ops->state(be, &s); \
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0); \
		be->ops->end(be); \
	} while (0)
#define FRAME_IS(w, h, fl, what) \
		CHECK(host_ta_last.width == (w) && host_ta_last.height == (h) && host_ta_last.flags == (fl) && \
		      host_ta_last.stride == 2048 && host_ta_last.dst_gpu == 0x400000, \
		      what ": %u x %u, flags %#x", host_ta_last.width, host_ta_last.height, host_ta_last.flags)

		be = be_mbx_create(1000);
		memset(&t, 0, sizeof(t));
		t.width = 512; t.height = 512; t.stride = 2048; t.gpu = 0x400000; t.y_up = 1;
		t.ext = &ext;
		memset(&s, 0, sizeof(s));
		s.flags = BE_COLOR_WRITE | BE_SMOOTH;
		s.depth_func = 7; s.blend_src = 1;

		SMALL_SCENE(0xff000000, 1, 32, 48);
		FRAME_IS(512, 512, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "first clear of a texture: all of it");
		CHECK(ext.valid && ext.w == 32 && ext.h == 48 && ext.abgr == 0xff000000, "extent after it: %u x %u", ext.w, ext.h);
		SMALL_SCENE(0xff000000, 1, 32, 48);
		FRAME_IS(32, 48, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "the same clear and corner again: the corner only");
		SMALL_SCENE(0xff000000, 1, 100, 20);
		FRAME_IS(112, 48, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "another corner: both, in whole tiles");
		CHECK(ext.valid && ext.w == 100 && ext.h == 20, "extent after it: %u x %u", ext.w, ext.h);
		SMALL_SCENE(0, 0, 40, 40);
		FRAME_IS(48, 48, 0, "no clear: what the draws can reach, old contents loaded");
		CHECK(ext.valid && ext.w == 100 && ext.h == 40, "extent grows by what it drew to: %u x %u", ext.w, ext.h);
		SMALL_SCENE(0xff000000, 1, 8, 8);
		FRAME_IS(112, 48, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "clear again: everything drawn to since the last one");
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		FRAME_IS(512, 512, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "a clear to another colour: all of the texture");
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		FRAME_IS(16, 16, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "then the corner");
		ext.valid = 0;			/* (the texture was written otherwise) */
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		FRAME_IS(512, 512, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "contents no longer known: all of the texture");

		/* a clear of part of the target, a full clear later in the scene, wide points */
		be->ops->begin(be, &t);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff00ff00, 1.f, 64, 100, 10, 30);
		be->ops->end(be);
		FRAME_IS(80, 144, 0, "a clear of a box: the box");
		CHECK(ext.valid && ext.w == 74 && ext.h == 130, "extent after it: %u x %u", ext.w, ext.h);
		be->ops->begin(be, &t);
		be->ext_w = 8; be->ext_h = 8;
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff0000ff, 1.f, 0, 0, 512, 512);
		be->ops->end(be);
		FRAME_IS(512, 512, 0, "a full clear after a draw: all of the texture");
		CHECK(ext.valid && ext.w == 512 && ext.h == 512, "extent after it: everything (%u x %u)", ext.w, ext.h);
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		FRAME_IS(16, 16, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "(back to a corner)");
		be->ops->begin(be, &t);
		be->ext_w = 0; be->ext_h = 0;
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		FRAME_IS(512, 512, 0, "a front end that does not say where draws land: all of it");

		/* two scenes in a frame: each its own size (no depth buffer) */
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		n0 = host_ta_submits;
		be->ops->begin(be, &t);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff0000ff, 1.f, 0, 0, 512, 512);
		be->ext_w = 20; be->ext_h = 8;
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->flush(be);
		FRAME_IS(32, 16, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "first scene of two");
		be->ext_w = 8; be->ext_h = 40;
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		FRAME_IS(16, 48, 0, "second scene of two");
		CHECK(host_ta_submits == n0 + 2 && ext.valid && ext.w == 20 && ext.h == 40, "extent after both: %u x %u", ext.w, ext.h);

		/* with a depth buffer (laid out by the frame's tiles): only a frame of one scene */
		t.depth_gpu = 0x900000; t.depth_cpu = (void *)1;
		s.flags |= BE_DEPTH_TEST | BE_DEPTH_WRITE;	/* (scenes that do not use depth get no depth buffer: below) */
		s.depth_func = 1;
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		FRAME_IS(16, 16, MBX_TA_DISCARD | MBX_TA_DEPTH | MBX_TA_DEPTH_NOSTORE, "depth buffer, one scene: small");
		be->ops->begin(be, &t);
		be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff0000ff, 1.f, 0, 0, 512, 512);
		be->ext_w = 8; be->ext_h = 8;
		be->ops->state(be, &s);
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->flush(be);
		FRAME_IS(512, 512, MBX_TA_DISCARD | MBX_TA_DEPTH, "depth buffer, first scene of two: all of it");
		be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
		be->ops->end(be);
		FRAME_IS(512, 512, MBX_TA_DEPTH | MBX_TA_DEPTH_LOAD | MBX_TA_DEPTH_NOSTORE, "depth buffer, second scene of two: all of it");
		CHECK(ext.valid && ext.w == 8 && ext.h == 8, "the extent is kept all the same: %u x %u", ext.w, ext.h);
		/*
		 * The depth buffer only for scenes that use it: 3D, 2D on top, 3D
		 * again: the second scene neither loads nor stores it, the third
		 * loads what the first stored. 2D, then 3D: the 3D scene starts
		 * from the cleared depth, as the first scene of a frame does.
		 */
		{
			struct be_state flat = s;

			flat.flags &= ~(BE_DEPTH_TEST | BE_DEPTH_WRITE);
			flat.depth_func = 7;
			be->ops->begin(be, &t);
			be->ops->clear(be, GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, 0xff0000ff, 1.f, 0, 0, 512, 512);
			be->ops->state(be, &s);
			be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
			be->ops->flush(be);
			FRAME_IS(512, 512, MBX_TA_DISCARD | MBX_TA_DEPTH, "3D, 2D, 3D: the 3D scene");
			be->ops->state(be, &flat);
			be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
			be->ops->flush(be);
			FRAME_IS(512, 512, 0, "3D, 2D, 3D: the 2D scene, without the depth buffer");
			CHECK(host_ta_last.depth_gpu == 0, "(no depth address: %#x)", host_ta_last.depth_gpu);
			be->ops->state(be, &s);
			be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
			be->ops->end(be);
			FRAME_IS(512, 512, MBX_TA_DEPTH | MBX_TA_DEPTH_LOAD | MBX_TA_DEPTH_NOSTORE, "3D, 2D, 3D: the last 3D scene loads the first one's depth");

			be->ops->begin(be, &t);
			be->ops->clear(be, GL_COLOR_BUFFER_BIT, 0xff0000ff, 1.f, 0, 0, 512, 512);
			be->ext_w = 8; be->ext_h = 8;
			be->ops->state(be, &flat);
			be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
			be->ops->flush(be);
			CHECK(host_ta_last.flags == MBX_TA_DISCARD, "2D, then 3D: the 2D scene without the depth buffer (%#x)",
			      host_ta_last.flags);
			be->ops->state(be, &s);
			be->ops->draw(be, BE_TRIANGLES, v, 3, 0);
			be->ops->end(be);
			FRAME_IS(512, 512, MBX_TA_DEPTH | MBX_TA_DEPTH_NOSTORE, "2D, then 3D: the 3D scene starts from the cleared depth (no load)");
		}
		s.flags &= ~(BE_DEPTH_TEST | BE_DEPTH_WRITE);
		s.depth_func = 0;
		t.depth_gpu = 0; t.depth_cpu = NULL;

		/* a target without the record (a window), and the switch */
		t.ext = NULL;
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		FRAME_IS(512, 512, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "no extent record: all of the target");
		be->ops->destroy(be);
		setenv("N72_GLES_SMALL_FRAMES", "0", 1);
		be = be_mbx_create(1000);
		t.ext = &ext;
		ext.valid = 0;
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		SMALL_SCENE(0xff0000ff, 1, 8, 8);
		FRAME_IS(512, 512, MBX_TA_DISCARD | MBX_TA_CLEAR_BG, "N72_GLES_SMALL_FRAMES=0: all of the target");
		unsetenv("N72_GLES_SMALL_FRAMES");
		be->ops->destroy(be);
#undef SMALL_SCENE
#undef FRAME_IS
	}
	unsetenv("N72_GLES_TWIDDLE");
}

/* ------------------------------------------------------ pixmap surfaces */

static void test_pixmap(void)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_NONE };
	EGLConfig cfg;
	uint32_t *buf = malloc(64 * 64 * 4 + 64 * 32 * 4), *buf2 = malloc(32 * 32 * 4);
	struct n72_native_pixmap pm = { .gpu_addr = 0x1000000, .cpu = buf, .width = 64, .height = 64, .stride = 256,
					.format = N72_PIXMAP_XRGB8888 };
	struct n72_native_pixmap bad = pm, pm2 = { .gpu_addr = 0x2000000, .cpu = buf2, .width = 32, .height = 32,
						  .stride = 128, .format = N72_PIXMAP_ARGB8888 };
	EGLSurface ps;
	GLubyte a[8 * 8];
	GLuint t;
	int i;

	printf("pixmap surfaces\n");
	for (i = 0; i < 64 * 64; i++)	/* CPU pattern: rows alternate red / blue */
		buf[i] = (i / 64) & 1 ? 0xff0000ff : 0xffff0000;
	for (i = 0; i < 32 * 32; i++)
		buf2[i] = 0xff00ff00;
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	eglInitialize(dpy, NULL, NULL);
	eglChooseConfig(dpy, attribs, &cfg, 1, &n);
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	bad.stride = 96;
	CHECK(eglCreatePixmapSurface(dpy, cfg, &bad, NULL) == EGL_NO_SURFACE && eglGetError() == EGL_BAD_NATIVE_PIXMAP,
	      "stride not a multiple of 64 rejected");
	ps = eglCreatePixmapSurface(dpy, cfg, &pm, NULL);
	CHECK(ps != EGL_NO_SURFACE, "pixmap surface created");
	CHECK(eglMakeCurrent(dpy, ps, ps, ctx), "current");
	eglQuerySurface(dpy, ps, EGL_WIDTH, &n);
	CHECK(n == 64, "width %d", n);
	/* the background is the CPU pattern: untouched where nothing is drawn */
	ortho_pixels();
	CHECK(near_rgb(pixel(5, 63), 255, 0, 0, 0) && near_rgb(pixel(5, 62), 0, 0, 255, 0), "existing pixels are the background: %08x %08x", pixel(5, 63), pixel(5, 62));
	/* a blended A8 quad: alpha 0 left half, 255 right half, white */
	for (i = 0; i < 64; i++)
		a[i] = (i % 8) < 4 ? 0 : 255;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 8, 8, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glEnable(GL_TEXTURE_2D);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	{
		static const GLfloat uv[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glTexCoordPointer(2, GL_FLOAT, 0, uv);
	}
	glColor4f(1, 1, 1, 1);
	glEnable(GL_SCISSOR_TEST);
	glScissor(0, 0, 64, 32);		/* bottom half only */
	draw_quad(0, 0, 64, 64, 0);
	glFinish();
	CHECK(near_rgb(pixel(48, 10), 255, 255, 255, 0), "A8 alpha 255 half: white: %08x", pixel(48, 10));
	CHECK(near_rgb(pixel(16, 11), 255, 0, 0, 0) || near_rgb(pixel(16, 11), 0, 0, 255, 0), "alpha 0 half keeps the background: %08x", pixel(16, 11));
	CHECK(near_rgb(pixel(48, 50), 255, 0, 0, 0) || near_rgb(pixel(48, 50), 0, 0, 255, 0), "scissored out: %08x", pixel(48, 50));
	CHECK(buf[(63 - 10) * 64 + 48] == 0xffffffff, "written into the caller's memory: %08x", buf[(63 - 10) * 64 + 48]);
	/* retarget to another buffer */
	CHECK(n72_egl_pixmap_retarget(ps, &pm2) == 0, "retarget");
	glDisable(GL_SCISSOR_TEST);
	glViewport(0, 0, 32, 32);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 32, 0, 32, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glColor4f(1, 0, 0, 0.5f);
	glDisable(GL_TEXTURE_2D);
	draw_quad(0, 0, 32, 32, 0);
	glFinish();
	CHECK(near_rgb(pixel(10, 10), 128, 127, 0, 2), "half red over green in the second target: %08x", pixel(10, 10));
	CHECK(buf[(63 - 10) * 64 + 48] == 0xffffffff, "first target untouched");
	CHECK(glGetError() == GL_NO_ERROR, "no GL error");
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, ps);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	free(buf);
	free(buf2);
}

/* GL_OES_framebuffer_object: renderbuffers, render-to-texture, orientation. */
static void test_fbo(void)
{
	GLuint fb, rb[2], tex, tex2;
	GLint v;
	uint8_t px[4];

	printf("framebuffer objects\n");
	setup(1);
	CHECK(strstr((const char *)glGetString(GL_EXTENSIONS), "GL_OES_framebuffer_object") != NULL,
	      "extension advertised");
	/* the window: grey */
	glClearColor(0.25f, 0.25f, 0.25f, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	/* colour + depth renderbuffers, 32 x 16 */
	glGenFramebuffersOES(1, &fb);
	glGenRenderbuffersOES(2, rb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT_OES,
	      "empty FBO is incomplete");
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb[0]);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, 32, 16);
	glGetRenderbufferParameterivOES(GL_RENDERBUFFER_OES, GL_RENDERBUFFER_WIDTH_OES, &v);
	CHECK(v == 32, "renderbuffer width %d", v);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, rb[0]);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb[1]);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_DEPTH_COMPONENT16_OES, 32, 8);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, rb[1]);
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_OES,
	      "depth of another size: incomplete dimensions");
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_DEPTH_COMPONENT16_OES, 32, 16);
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES, "complete");
	glGetIntegerv(GL_FRAMEBUFFER_BINDING_OES, &v);
	CHECK(v == (GLint)fb, "framebuffer binding %d", v);
	glGetFramebufferAttachmentParameterivOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
						 GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES, &v);
	CHECK(v == GL_RENDERBUFFER_OES, "colour attachment type %#x", v);
	glGetIntegerv(GL_DEPTH_BITS, &v);
	CHECK(v > 0, "FBO has depth bits");

	glViewport(0, 0, 32, 16);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 32, 0, 16, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glColor4f(0, 1, 0, 1);
	draw_quad(0, 0, 8, 4, 0);		/* bottom-left in GL terms */
	CHECK(near_rgb(pixel(2, 1), 0, 255, 0, 1), "FBO: drawn quad at the bottom-left %08x", pixel(2, 1));
	CHECK(near_rgb(pixel(20, 12), 255, 0, 0, 1), "FBO: clear colour elsewhere %08x", pixel(20, 12));
	/* row order: glReadPixels row 0 is the bottom */
	glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[1] == 255 && px[0] == 0, "FBO bottom row is GL row 0");
	/* depth works in the FBO: nearer red, farther blue drawn after */
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glColor4f(1, 0, 1, 1);
	draw_quad(16, 0, 32, 16, 0.5f);		/* glOrthof(.., -1, 1): eye z +0.5 is nearer */
	glColor4f(0, 0, 1, 1);
	draw_quad(16, 0, 32, 16, -0.5f);
	CHECK(near_rgb(pixel(24, 8), 255, 0, 255, 1), "FBO depth test keeps the nearer %08x", pixel(24, 8));
	glDisable(GL_DEPTH_TEST);
	/* culling: CCW in GL is front; cull back keeps it */
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	glColor4f(1, 1, 0, 1);
	draw_quad(8, 8, 16, 16, 0);		/* CCW */
	CHECK(near_rgb(pixel(12, 12), 255, 255, 0, 1), "FBO: a front face survives back culling %08x",
	      pixel(12, 12));
	glDisable(GL_CULL_FACE);
	/* scissored clear lands on GL rows */
	glEnable(GL_SCISSOR_TEST);
	glScissor(0, 12, 4, 4);
	glClearColor(0, 1, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	CHECK(near_rgb(pixel(1, 14), 0, 255, 255, 1) && near_rgb(pixel(1, 2), 0, 255, 0, 1),
	      "FBO: scissored clear at the top-left only %08x %08x", pixel(1, 14), pixel(1, 2));

	/* touchHLE's present: copy the FBO into a texture, draw it in the window */
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 32, 16, 0);
	CHECK(glGetError() == GL_NO_ERROR, "copy from the FBO");

	/* back to the window: its contents are untouched */
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glViewport(0, 0, W, H);
	ortho_pixels();
	CHECK(near_rgb(pixel(40, 40), 64, 64, 64, 1), "window untouched by FBO drawing %08x", pixel(40, 40));
	{
		GLfloat vtx[] = { 0, 0, 64, 0, 64, 32, 0, 32 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisable(GL_TEXTURE_2D);
	}
	CHECK(near_rgb(pixel(4, 2), 0, 255, 0, 1), "copied FBO image upright: green bottom-left %08x", pixel(4, 2));
	CHECK(near_rgb(pixel(2, 29), 0, 255, 255, 1), "copied FBO image upright: cyan top-left %08x", pixel(2, 29));
	CHECK(near_rgb(pixel(40, 8), 255, 0, 0, 1) || near_rgb(pixel(40, 8), 255, 0, 255, 1),
	      "copied FBO image: right half %08x", pixel(40, 8));

	/* render to texture */
	glGenTextures(1, &tex2);
	glBindTexture(GL_TEXTURE_2D, tex2);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 16, 16, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex2, 0);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, 0);
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES,
	      "texture attachment complete (565 texture re-laid-out)");
	glViewport(0, 0, 16, 16);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 16, 0, 16, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 1, 1, 1);
	draw_quad(0, 0, 8, 8, 0);		/* white bottom-left quarter */
	{
		/* what the backend is told about where draws land (small frames) */
		struct backend *be = gl_cur->be;
		struct be_extent *e = gl_cur->target->ext;
		uint8_t texel[4] = { 255, 255, 255, 255 };

		CHECK(e != NULL, "a texture target carries its extent record");
		CHECK(be->ext_w == 16 && be->ext_h == 16, "draw extent: the viewport (%u x %u)", be->ext_w, be->ext_h);
		glViewport(0, 0, 8, 4);
		draw_quad(0, 0, 2, 2, 0);
		CHECK(be->ext_w == 8 && be->ext_h == 4, "draw extent: a smaller viewport, rows as stored (%u x %u)", be->ext_w, be->ext_h);
		glEnable(GL_SCISSOR_TEST);
		glScissor(2, 1, 3, 2);
		draw_quad(0, 0, 2, 2, 0);
		CHECK(be->ext_w == 5 && be->ext_h == 3, "draw extent: the scissor box inside it (%u x %u)", be->ext_w, be->ext_h);
		glDisable(GL_SCISSOR_TEST);
		glViewport(-4, -4, 100, 100);
		draw_quad(0, 0, 0.1f, 0.1f, 0);
		CHECK(be->ext_w == 16 && be->ext_h == 16, "draw extent: never past the target (%u x %u)", be->ext_w, be->ext_h);
		glViewport(0, 0, 16, 16);
		if (e) {
			e->valid = 1;
			glBindTexture(GL_TEXTURE_2D, tex2);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, texel);
			CHECK(!e->valid, "an upload into the texture ends what is known about its contents");
			glBindTexture(GL_TEXTURE_2D, 0);
		}
	}
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glViewport(0, 0, 16, 16);
	draw_quad(0, 0, 0.5f, 0.5f, 0);		/* (grey on grey? no: the window's corner, drawn over below) */
	CHECK(gl_cur->target && !gl_cur->target->ext, "the window has no extent record");
	CHECK(gl_cur->be->ext_w == 16 && gl_cur->be->ext_h == (uint32_t)H, "draw extent in a window: rows from the top (%u x %u)",
	      gl_cur->be->ext_w, gl_cur->be->ext_h);
	glViewport(0, 0, W, H);
	ortho_pixels();
	glBindTexture(GL_TEXTURE_2D, tex2);
	draw_quad(0, 0, 0, 0, 0);		/* (nothing) */
	{
		GLfloat vtx[] = { 0, 32, 64, 32, 64, 64, 0, 64 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnable(GL_TEXTURE_2D);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisable(GL_TEXTURE_2D);
	}
	CHECK(near_rgb(pixel(8, 36), 255, 255, 255, 1), "render-to-texture: white at bottom-left %08x", pixel(8, 36));
	CHECK(near_rgb(pixel(56, 60), 0, 0, 255, 1), "render-to-texture: blue at top-right %08x", pixel(56, 60));

	/* deleting the attached texture detaches it */
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glDeleteTextures(1, &tex2);
	glGetFramebufferAttachmentParameterivOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
						 GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES, &v);
	CHECK(v == GL_NONE_OES && glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) != GL_FRAMEBUFFER_COMPLETE_OES,
	      "deleted texture detached (type %#x)", v);
	glClear(GL_COLOR_BUFFER_BIT);		/* incomplete: ignored, no crash */
	draw_quad(0, 0, 4, 4, 0);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glDeleteFramebuffersOES(1, &fb);
	glDeleteRenderbuffersOES(2, rb);
	glDeleteTextures(1, &tex);
	CHECK(!glIsFramebufferOES(fb) && !glIsRenderbufferOES(rb[0]), "deleted names are gone");
	CHECK(glGetError() == GL_NO_ERROR, "no GL error (%#x)", glGetError());
	teardown();
}

/* EXT_texture_format_BGRA8888: B, G, R, A bytes sample as the right colour. */
static void test_bgra(void)
{
	GLuint tex;
	uint8_t img[8 * 8 * 4];
	int i;

	printf("BGRA textures\n");
	setup(0);
	for (i = 0; i < 64; i++) {
		img[i * 4 + 0] = 200;	/* B */
		img[i * 4 + 1] = 100;	/* G */
		img[i * 4 + 2] = 10;	/* R */
		img[i * 4 + 3] = 255;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, 8, 8, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, img);
	CHECK(glGetError() == GL_NO_ERROR, "BGRA upload accepted");
	ortho_pixels();
	{
		GLfloat vtx[] = { 0, 0, 64, 0, 64, 64, 0, 64 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisable(GL_TEXTURE_2D);
	}
	CHECK(near_rgb(pixel(32, 32), 10, 100, 200, 1), "BGRA texel colour %08x", pixel(32, 32));
	glDeleteTextures(1, &tex);
	teardown();
}

/* Non-power-of-two textures (limited, like APPLE_texture_2D_limited_npot). */
static void test_npot(void)
{
	GLuint tex;
	static uint8_t img[40 * 24 * 4];
	int x, y;

	printf("NPOT textures\n");
	setup(0);
	for (y = 0; y < 24; y++)
		for (x = 0; x < 40; x++) {
			uint8_t *p = img + (y * 40 + x) * 4;

			p[0] = x < 20 ? 255 : 0;	/* left half red, right half green */
			p[1] = x < 20 ? 0 : 255;
			p[2] = y < 12 ? 0 : 255;	/* top half (higher t) gets blue */
			p[3] = 255;
		}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 40, 24, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	CHECK(glGetError() == GL_NO_ERROR, "40x24 texture accepted");
	ortho_pixels();
	{
		GLfloat vtx[] = { 0, 0, 64, 0, 64, 64, 0, 64 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisable(GL_TEXTURE_2D);
	}
	CHECK(near_rgb(pixel(8, 8), 255, 0, 0, 1), "NPOT: red at the bottom-left %08x", pixel(8, 8));
	CHECK(near_rgb(pixel(56, 8), 0, 255, 0, 1), "NPOT: green at the bottom-right %08x", pixel(56, 8));
	CHECK(near_rgb(pixel(56, 56), 0, 255, 255, 1), "NPOT: whole image spans the quad %08x", pixel(56, 56));
	glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 20, 12, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	CHECK(glGetError() == GL_INVALID_VALUE, "NPOT mip levels refused");
	glDeleteTextures(1, &tex);
	teardown();
}

/* Two contexts taking turns on one surface (SDL: two GL contexts, one window). */
static void test_two_contexts(void)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_NONE };
	EGLConfig cfg;
	EGLContext c2;

	printf("two contexts on one surface\n");
	setup(0);
	eglGetConfigs(dpy, &cfg, 1, &n);
	eglChooseConfig(dpy, attribs, &cfg, 1, &n);
	c2 = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	CHECK(eglMakeCurrent(dpy, surf, surf, c2) == EGL_TRUE, "second context made current on the same surface (%#x)",
	      eglGetError());
	CHECK(near_rgb(pixel(5, 5), 255, 0, 0, 1), "the second context sees the surface %08x", pixel(5, 5));
	glClearColor(0, 1, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	CHECK(eglMakeCurrent(dpy, surf, surf, ctx) == EGL_TRUE, "and back to the first");
	CHECK(near_rgb(pixel(5, 5), 0, 255, 0, 1), "the first context sees the second's drawing %08x", pixel(5, 5));
	eglDestroyContext(dpy, c2);
	teardown();
}

/* A texture re-uploaded at one size (a stream of frames) goes linear after a
 * few uploads; every upload must still sample right. */
static void test_streamed_texture(void)
{
	GLuint tex;
	static uint8_t img[64 * 64 * 4];
	int i, k;

	printf("streamed texture\n");
	setup(0);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	ortho_pixels();
	for (k = 0; k < 6; k++) {
		uint8_t r = (uint8_t)(40 * k), g = (uint8_t)(250 - 40 * k), b = (uint8_t)(10 + 20 * k);
		GLfloat vtx[] = { 0, 0, 64, 0, 64, 64, 0, 64 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		for (i = 0; i < 64 * 64; i++) {
			img[i * 4] = r; img[i * 4 + 1] = g; img[i * 4 + 2] = b; img[i * 4 + 3] = 255;
		}
		img[0] = 255; img[1] = 255; img[2] = 255;	/* white texel (0, 0) */
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisable(GL_TEXTURE_2D);
		CHECK(near_rgb(pixel(32, 32), r, g, b, 1), "upload %d samples its own colour %08x", k, pixel(32, 32));
		CHECK(near_rgb(pixel(0, 0), 255, 255, 255, 1), "upload %d keeps texel (0,0) at the bottom-left %08x", k,
		      pixel(0, 0));
	}
	glDeleteTextures(1, &tex);
	teardown();
}

/*
 * A gbm_surface under a client that flips its own buffers. The loop is
 * RetroArch's KMS context with three buffers: eglSwapBuffers, then the
 * previous flip completes (its buffer is released), the new front buffer is
 * locked and its flip queued, and the client goes on without waiting when
 * gbm_surface_has_free_buffers() says so.
 */
static uint32_t bo_pixel(struct gbm_bo *bo)	/* XRGB8888 at (1, 1) */
{
	return *(const uint32_t *)((const uint8_t *)n72_gbm_bo_cpu(bo) + gbm_bo_get_stride(bo) + 4) & 0xffffff;
}

static void gbm_frame(int k)	/* frame k is one colour: 0x00RRGGBB = k * 0x101010 */
{
	glClearColor((float)(k * 16) / 255.f, (float)(k * 16) / 255.f, (float)(k * 16) / 255.f, 1);
	glClear(GL_COLOR_BUFFER_BIT);
}

static void test_gbm_surface(void)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_NONE };
	EGLConfig cfg;
	struct gbm_device *gd;
	struct gbm_surface *gs;
	struct gbm_bo *bo = NULL, *next = NULL, *third, *fourth;
	int k, blocked = 0, bad = 0, wrong = 0, same = 0;

	printf("GBM surfaces (client page flips)\n");
	gd = gbm_create_device(1000);
	gs = gbm_surface_create(gd, 64, 64, GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	CHECK(gbm_surface_has_free_buffers(gs), "a new surface has free buffers");
	dpy = eglGetDisplay((EGLNativeDisplayType)gd);
	CHECK(dpy != EGL_NO_DISPLAY && eglInitialize(dpy, NULL, NULL), "EGL on a gbm device");
	eglChooseConfig(dpy, attribs, &cfg, 1, &n);
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
	CHECK(surf != EGL_NO_SURFACE, "window surface on a gbm_surface");
	eglMakeCurrent(dpy, surf, surf, ctx);
	glViewport(0, 0, 64, 64);
	CHECK(gbm_surface_lock_front_buffer(gs) == NULL, "nothing to lock before the first swap");

	for (k = 1; k <= 9; k++) {
		void *target;

		gbm_frame(k);
		/* the frame is being drawn: never into a buffer the client holds */
		target = gl_cur->target->cpu;
		if ((bo && target == n72_gbm_bo_cpu(bo)) || (next && target == n72_gbm_bo_cpu(next)))
			bad++;
		if (!gbm_surface_has_free_buffers(gs))
			blocked++;	/* the buffer EGL draws into is not locked: it counts (Mesa) */
		if (eglSwapBuffers(dpy, surf) != EGL_TRUE)
			bad++;
		/* wait_flip: the flip queued last frame has completed, its predecessor leaves the screen */
		if (next) {
			if (bo)
				gbm_surface_release_buffer(gs, bo);
			bo = next;
		}
		/* queue_flip */
		next = gbm_surface_lock_front_buffer(gs);
		if (!next || next == bo) {
			same++;
			break;
		}
		if (bo_pixel(next) != (uint32_t)k * 0x101010)
			wrong++;
		if (!gbm_surface_has_free_buffers(gs))
			blocked++;	/* RetroArch would wait for the flip here */
	}
	CHECK(same == 0, "every swap gives the client a new front buffer to lock");
	CHECK(wrong == 0, "the locked buffer holds the frame just swapped (%d wrong)", wrong);
	CHECK(bad == 0, "no frame is rendered into a buffer the client holds (%d)", bad);
	CHECK(blocked == 0, "three buffers: has_free_buffers after every queued flip (%d of 9 frames would wait)", blocked);

	/* a swap with no drawing still queues a buffer (as Mesa: the client locks one after every swap) */
	CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE, "swap without drawing");
	gbm_surface_release_buffer(gs, bo);
	bo = next;
	next = gbm_surface_lock_front_buffer(gs);
	CHECK(next && next != bo, "... has a front buffer");

	/* a frame the client swaps but does not lock (dropped: flip still pending) is drawn over by the next one */
	gbm_frame(11);
	eglSwapBuffers(dpy, surf);
	CHECK(gbm_surface_has_free_buffers(gs), "an unlocked swapped buffer counts as free");
	gbm_frame(12);
	CHECK(gl_cur->target->cpu != n72_gbm_bo_cpu(bo) && gl_cur->target->cpu != n72_gbm_bo_cpu(next),
	      "the dropped frame's buffer is reused, not a locked one");
	eglSwapBuffers(dpy, surf);
	third = gbm_surface_lock_front_buffer(gs);
	CHECK(third && third != bo && third != next && bo_pixel(third) == 12 * 0x101010, "... and shows the newer frame %06x",
	      third ? bo_pixel(third) : 0);

	/* the client holds all four: no free buffer, and a frame begun anyway is dropped, not drawn over them */
	CHECK(gbm_surface_has_free_buffers(gs), "three locked: fourth buffer still free");
	gbm_frame(13);
	eglSwapBuffers(dpy, surf);
	fourth = gbm_surface_lock_front_buffer(gs);
	CHECK(fourth && fourth != bo && fourth != next && fourth != third && bo_pixel(fourth) == 13 * 0x101010,
	      "fourth buffer locked (%06x)", fourth ? bo_pixel(fourth) : 0);
	CHECK(!gbm_surface_has_free_buffers(gs), "all four locked: no free buffer");
	{
		uint32_t p0 = bo_pixel(bo), p1 = bo_pixel(next), p2 = bo_pixel(third), p3 = bo_pixel(fourth);

		gbm_frame(14);
		CHECK(eglSwapBuffers(dpy, surf) == EGL_FALSE && eglGetError() == EGL_BAD_ALLOC,
		      "a swap with every buffer locked fails with EGL_BAD_ALLOC");
		CHECK(gbm_surface_lock_front_buffer(gs) == NULL, "... and queues nothing");
		CHECK(bo_pixel(bo) == p0 && bo_pixel(next) == p1 && bo_pixel(third) == p2 && bo_pixel(fourth) == p3,
		      "the locked buffers are untouched");
	}
	gbm_surface_release_buffer(gs, bo);
	CHECK(gbm_surface_has_free_buffers(gs), "released one: free again");
	gbm_frame(15);
	CHECK(gl_cur->target->cpu == n72_gbm_bo_cpu(bo), "the next frame goes into the released buffer");
	CHECK(eglSwapBuffers(dpy, surf) == EGL_TRUE, "... and swaps");
	CHECK(gbm_surface_lock_front_buffer(gs) == bo && bo_pixel(bo) == 15 * 0x101010, "... and is the new front buffer");

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	gbm_surface_destroy(gs);
	gbm_device_destroy(gd);
}

/*
 * Uploads on the MBX backend (host stub: stores in malloc memory, twiddled
 * as on the device). The word-copy paths must leave exactly the bytes the
 * texel-by-texel path leaves, for every format and for rectangles that are
 * not whole 4x4 blocks.
 */
static const struct up_fmt {
	const char *name;
	GLenum format, type;
	int ps;
} up_fmts[] = {
	{ "RGB565", GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2 },
	{ "RGBA4444", GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2 },
	{ "RGBA5551", GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2 },
	{ "LA88", GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, 2 },
	{ "RGBA8888", GL_RGBA, GL_UNSIGNED_BYTE, 4 },
	{ "BGRA8888", GL_BGRA_EXT, GL_UNSIGNED_BYTE, 4 },
	{ "RGB888", GL_RGB, GL_UNSIGNED_BYTE, 3 },
	{ "A8", GL_ALPHA, GL_UNSIGNED_BYTE, 1 },
};

static uint32_t up_rand(void)
{
	static uint32_t x = 0x1234567;

	x ^= x << 13; x ^= x >> 17; x ^= x << 5;
	return x;
}

static void up_fill(uint8_t *p, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		p[i] = (uint8_t)(up_rand() >> 8);
}

/* the same uploads into two textures, one by each path (client rows at img + off); 1 if the stores are equal */
static int up_same(const struct up_fmt *f, int tw, int th, const int (*rects)[4], int nrects, int off, int *twiddled)
{
	static uint32_t img32[512 * 512 + 2];
	uint8_t *img = (uint8_t *)img32 + off;
	GLuint tex[2];
	struct gl_texture *t[2];
	uint32_t seed = up_rand() | 1;
	int k, r, same;

	glGenTextures(2, tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, f->ps == 3 ? 1 : f->ps);
	for (k = 0; k < 2; k++) {
		gl_opt_fast_upload = k;		/* 0: texel by texel (the reference) */
		glBindTexture(GL_TEXTURE_2D, tex[k]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		for (r = -1; r < nrects; r++) {
			int w = r < 0 ? tw : rects[r][2], h = r < 0 ? th : rects[r][3], i;
			uint32_t x = seed + (uint32_t)r * 977;

			for (i = 0; i < w * h * f->ps; i++) {	/* the same bytes for both textures */
				x ^= x << 13; x ^= x >> 17; x ^= x << 5;
				img[i] = (uint8_t)(x >> 8);
			}
			if (r < 0)
				glTexImage2D(GL_TEXTURE_2D, 0, f->format, tw, th, 0, f->format, f->type, img);
			else
				glTexSubImage2D(GL_TEXTURE_2D, 0, rects[r][0], rects[r][1], w, h, f->format, f->type, img);
		}
		t[k] = gl_tex_lookup(gl_cur, tex[k]);
	}
	gl_opt_fast_upload = 1;
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	same = t[0]->store && t[1]->store && t[0]->store_size == t[1]->store_size &&
	       t[0]->twiddled == t[1]->twiddled && t[0]->fmt == t[1]->fmt &&
	       !memcmp(t[0]->store, t[1]->store, t[0]->store_size) && t[0]->has_alpha == t[1]->has_alpha;
	*twiddled = t[1]->twiddled;
	glDeleteTextures(2, tex);
	return same;
}

static void test_uploads_mbx(void)
{
	static const int rects[][4] = {
		{ 0, 0, 256, 224 }, { 3, 5, 121, 67 }, { 4, 8, 64, 32 }, { 1, 1, 2, 2 }, { 0, 17, 256, 239 },
		{ 250, 0, 6, 256 }, { 0, 0, 256, 256 }, { 7, 7, 9, 9 },
	};
	static const int small[][4] = { { 0, 0, 64, 16 }, { 5, 3, 40, 11 }, { 60, 0, 4, 16 }, { 0, 12, 64, 4 } };
	static const int tall[][4] = { { 0, 0, 16, 64 }, { 3, 5, 11, 40 }, { 0, 60, 16, 4 }, { 12, 0, 4, 64 } };
	static const int npot[][4] = { { 0, 0, 320, 480 }, { 13, 21, 300, 401 } };
	static uint16_t frame[256 * 224];
	GLuint tex, other;
	struct gl_texture *t;
	unsigned i;
	int tw, x, y, bad;

	printf("uploads into MBX stores (word copies, streams, waits)\n");
	unsetenv("N72_GLES_TWIDDLE");
	setenv("N72_HOST_MBX", "1", 1);
	setup(0);
	for (i = 0; i < sizeof(up_fmts) / sizeof(up_fmts[0]); i++) {
		const struct up_fmt *f = &up_fmts[i];

		CHECK(up_same(f, 256, 256, rects, 8, 0, &tw) && tw, "%s 256x256 twiddled: word copies = texel path", f->name);
		CHECK(up_same(f, 64, 16, small, 4, 0, &tw) && tw, "%s 64x16 (x bits left over)", f->name);
		CHECK(up_same(f, 16, 64, tall, 4, 0, &tw) && tw, "%s 16x64 (y bits left over)", f->name);
		CHECK(up_same(f, 320, 480, npot, 2, 0, &tw) && tw, "%s 320x480 in 512x512", f->name);
		CHECK(up_same(f, 4, 4, NULL, 0, 0, &tw), "%s 4x4 (replicated into 8x8)", f->name);
		CHECK(up_same(f, 256, 256, rects, 8, f->ps == 2 && f->type != GL_UNSIGNED_BYTE ? 2 : 1, &tw) && tw,
		      "%s rows that are not word aligned", f->name);
	}
	/* and against the layout itself: RGB565 texel (x, y) is the client's, at its Morton index */
	up_fill((uint8_t *)frame, sizeof(frame));
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 256, 256, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
	t = gl_tex_lookup(gl_cur, tex);
	for (bad = 0, y = 0; y < 256; y++)
		for (x = 0; x < 256; x++) {
			uint32_t idx = 0;
			int b;

			for (b = 0; b < 8; b++)
				idx |= (uint32_t)(y >> b & 1) << (2 * b) | (uint32_t)(x >> b & 1) << (2 * b + 1);
			if (((const uint16_t *)t->store)[idx] != (y < 224 ? frame[y * 256 + x] : 0))
				bad++;
		}
	CHECK(t->twiddled && bad == 0, "RGB565 256x224 frame: every texel at its twiddled place (%d wrong)", bad);

	/* GL_EXT_unpack_subimage: the same frame read in place from a buffer with a longer pitch, and a part of it */
	{
		static uint16_t wide[1024 * 226];
		GLuint tx[3];
		struct gl_texture *tt[3];
		GLint v[3];
		int k;

		CHECK(strstr((const char *)glGetString(GL_EXTENSIONS), "GL_EXT_unpack_subimage") != NULL, "GL_EXT_unpack_subimage advertised");
		memset(wide, 0xa5, sizeof(wide));
		for (y = 0; y < 224; y++)
			memcpy(&wide[(y + 2) * 1024 + 6], &frame[y * 256], 256 * sizeof(uint16_t));
		glGenTextures(3, tx);
		for (k = 0; k < 3; k++) {
			glBindTexture(GL_TEXTURE_2D, tx[k]);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 256, 256, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
			tt[k] = gl_tex_lookup(gl_cur, tx[k]);
		}
		/* 0: a pitch of 1024 texels (2048 bytes, a libretro frame buffer), two rows and six texels skipped */
		glBindTexture(GL_TEXTURE_2D, tx[0]);
		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 1024);
		glPixelStorei(GL_UNPACK_SKIP_ROWS_EXT, 2);
		glPixelStorei(GL_UNPACK_SKIP_PIXELS_EXT, 6);
		glGetIntegerv(GL_UNPACK_ROW_LENGTH_EXT, &v[0]);
		glGetIntegerv(GL_UNPACK_SKIP_ROWS_EXT, &v[1]);
		glGetIntegerv(GL_UNPACK_SKIP_PIXELS_EXT, &v[2]);
		CHECK(v[0] == 1024 && v[1] == 2 && v[2] == 6, "unpack row length and skips are kept (%d %d %d)", v[0], v[1], v[2]);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, wide);
		CHECK(tt[0]->store_size == t->store_size && !memcmp(tt[0]->store, t->store, t->store_size),
		      "a frame read from a 1024-texel pitch, rows and texels skipped: the same store as from tight rows");
		/* 1 and 2: a 100 x 50 part at (8, 16), once through the skips, once through the pointer */
		glBindTexture(GL_TEXTURE_2D, tx[1]);
		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 256);
		glPixelStorei(GL_UNPACK_SKIP_ROWS_EXT, 16);
		glPixelStorei(GL_UNPACK_SKIP_PIXELS_EXT, 8);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 8, 16, 100, 50, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		glBindTexture(GL_TEXTURE_2D, tx[2]);
		glPixelStorei(GL_UNPACK_SKIP_ROWS_EXT, 0);
		glPixelStorei(GL_UNPACK_SKIP_PIXELS_EXT, 0);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 8, 16, 100, 50, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, &frame[16 * 256 + 8]);
		CHECK(!memcmp(tt[1]->store, tt[2]->store, tt[1]->store_size), "a part of an image: skips give what the pointer gives");
		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, -1);
		CHECK(glGetError() == GL_INVALID_VALUE, "a negative row length is refused");
		glDeleteTextures(3, tx);
		glBindTexture(GL_TEXTURE_2D, tex);
	}

	/* a streamed texture stays twiddled (fast layout for GPU sampling) */
	for (i = 0; i < 5; i++)
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
	CHECK(t->twiddled && t->fmt == BE_TEX_RGB565, "a streamed RGB565 texture stays twiddled");
	{
		static const GLfloat vtx[] = { -1, -1, 1, -1, 1, 1, -1, 1 };
		static const GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnable(GL_TEXTURE_2D);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		eglSwapBuffers(dpy, surf);
	}

	/*
	 * Waiting for the GPU before a texture is written: only when the frame
	 * still rendering used that texture. (The frame above is in flight: it
	 * was submitted asynchronously and nothing has waited for it.)
	 */
	{
		int w0 = host_waits;

		glGenTextures(1, &other);
		glBindTexture(GL_TEXTURE_2D, other);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 256, 256, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		CHECK(host_waits == w0, "an upload into a texture the rendering frame does not use: no wait (%d)",
		      host_waits - w0);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		CHECK(host_waits == w0 + 1 && host_seq_waited == host_seq_sub,
		      "an upload into the texture that frame samples waits for it (%d)", host_waits - w0);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		CHECK(host_waits == w0 + 1, "... once");

		/*
		 * Frame 2 draws `tex`, frame 3 draws `other`. The kernel queues
		 * frames (three of them): with 3 submitted, 2 may not even have
		 * been tiled yet, so `tex` still waits.
		 */
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		eglSwapBuffers(dpy, surf);
		glBindTexture(GL_TEXTURE_2D, other);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		eglSwapBuffers(dpy, surf);
		w0 = host_waits;
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		CHECK(host_waits == w0 + 1, "a texture drawn by a frame that may still be queued: wait (%d)", host_waits - w0);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		CHECK(host_waits == w0 + 1, "... once: nothing is pending after it");
		/* drawn again, then eight frames with the other texture: its frame has left any queue */
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		eglSwapBuffers(dpy, surf);
		glBindTexture(GL_TEXTURE_2D, other);
		for (i = 0; i < 8; i++) {
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			eglSwapBuffers(dpy, surf);
		}
		w0 = host_waits;
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		CHECK(host_waits == w0, "a texture last drawn eight frames ago: no wait (%d)", host_waits - w0);
		glDeleteTextures(1, &tex);
		CHECK(host_waits == w0, "... nor to delete it");
		glBindTexture(GL_TEXTURE_2D, other);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
		CHECK(host_waits == w0 + 1, "the one the frame in flight samples: wait");

		/* drawn in the frame still open: that frame is submitted, then waited for */
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		w0 = host_waits;
		{
			int sub0 = host_ta_submits;

			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 224, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame);
			CHECK(host_ta_submits == sub0 + 1 && host_waits == w0 + 1,
			      "a texture the open frame drew: the frame is submitted and waited for");
		}
		glDeleteTextures(1, &other);
	}
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisable(GL_TEXTURE_2D);
	teardown();
	unsetenv("N72_HOST_MBX");
	host_ta_submits = 0;	/* (the stream test counts from zero) */
}

/* Share groups: a texture made in one context is drawn from another. */
static void test_share_group(void)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_NONE };
	EGLConfig cfg;
	EGLContext c2;
	GLuint tex;
	GLint bound = -1;
	static uint8_t img[8 * 8 * 4];
	int i;

	printf("share groups\n");
	setup(0);
	eglChooseConfig(dpy, attribs, &cfg, 1, &n);
	c2 = eglCreateContext(dpy, cfg, ctx, NULL);
	CHECK(c2 != EGL_NO_CONTEXT, "context sharing with the first (%#x)", eglGetError());
	for (i = 0; i < 64; i++) {
		img[i * 4] = 30; img[i * 4 + 1] = 160; img[i * 4 + 2] = 220; img[i * 4 + 3] = 255;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	eglMakeCurrent(dpy, surf, surf, c2);
	CHECK(glIsTexture(tex), "the second context sees the texture name");
	ortho_pixels();
	glBindTexture(GL_TEXTURE_2D, tex);
	{
		GLfloat vtx[] = { 0, 0, 64, 0, 64, 64, 0, 64 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnable(GL_TEXTURE_2D);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, vtx);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisable(GL_TEXTURE_2D);
	}
	CHECK(near_rgb(pixel(32, 32), 30, 160, 220, 1), "drawn from the shared texture %08x", pixel(32, 32));
	glDeleteTextures(1, &tex);
	eglMakeCurrent(dpy, surf, surf, ctx);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	CHECK(!glIsTexture(tex) && bound == 0, "deleted in one: gone and unbound in the other (binding %d)", bound);
	eglDestroyContext(dpy, c2);
	glGenTextures(1, &tex);
	CHECK(glGetError() == GL_NO_ERROR, "first context fine after the second is destroyed");
	glDeleteTextures(1, &tex);
	teardown();
}

static void test_window_backed(void)
{
	GLuint fb, rb;
	const GLenum color = GL_COLOR_ATTACHMENT0_OES;

	printf("window-backed renderbuffers\n");
	setup(0);
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);		/* the surface: blue */
	glGenFramebuffersOES(1, &fb);
	glGenRenderbuffersOES(1, &rb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, W / 2, H);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, rb);
	glRenderbufferWindowBackedN72(rb, GL_TRUE);
	CHECK(glGetError() == GL_INVALID_OPERATION, "size must match the surface");
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, W, H);
	glRenderbufferWindowBackedN72(rb, GL_TRUE);
	CHECK(glGetError() == GL_NO_ERROR, "enabled");
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES, "complete");
	ortho_pixels();
	glViewport(0, 0, W, H);
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(0, 1, 0, 1);
	draw_quad(0, 0, 8, 4, 0);		/* bottom-left in GL terms */
	CHECK(near_rgb(pixel(2, 1), 0, 255, 0, 1), "through the FBO: quad at the bottom-left %08x", pixel(2, 1));
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	CHECK(near_rgb(pixel(2, 1), 0, 255, 0, 1), "the surface has the quad, same place %08x", pixel(2, 1));
	CHECK(near_rgb(pixel(W - 3, H - 3), 255, 0, 0, 1), "and the FBO's clear %08x", pixel(W - 3, H - 3));
	/* a new window buffer: the FBO recomposes on its next frame */
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	gl_window_gen += 2;
	glClearColor(1, 1, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	CHECK(near_rgb(pixel(2, 1), 255, 255, 0, 1), "followed the window buffer %08x", pixel(2, 1));
	/* off: own storage again, the surface is left alone */
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glRenderbufferWindowBackedN72(rb, GL_FALSE);
	glClearColor(1, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	CHECK(near_rgb(pixel(2, 1), 255, 0, 255, 1), "own storage %08x", pixel(2, 1));
	glDiscardFramebufferEXT(GL_FRAMEBUFFER_OES, 1, &color);
	CHECK(glGetError() == GL_NO_ERROR, "discard accepted");
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	CHECK(near_rgb(pixel(2, 1), 255, 255, 0, 1), "surface untouched %08x", pixel(2, 1));
	glDeleteFramebuffersOES(1, &fb);
	glDeleteRenderbuffersOES(1, &rb);
	teardown();
}

/* ------------------------------------------- hardware T&L (VGP) streams */

/*
 * The same scene twice through the MBX word emitter: once with the CPU
 * transforming and lighting (screen-space vertices for the passthrough
 * program), once with N72_GLES_VGP=1 (object-space vertices, our vertex
 * program, constants). The second stream is run through the model of the
 * vertex processor (vgp_emu.h) plus the divide and window transform the
 * hardware does, and must give the triangles of the first.
 */
struct ta_vert { float x, y, z, u, v; uint32_t abgr; };
struct ta_scene {
	struct ta_vert v[65536];
	int nv;			/* vertices of triangles, three each */
	int vgp_prims, pass_prims, vgp_verts, prog_loads, const_loads, vp_blocks, max_exec;
	int bad, two_consts, parse_error, scenes;
	uint32_t last_fmt, last_enables, last_hdr, last_isp;
};

/* hardware float -> 8 bit conversion: 8.8 truncation, then * 255 / 256 rounded */
static uint32_t hw_col8(float c)
{
	int f = c <= 0.f ? 0 : c >= 1.f ? 256 : (int)(c * 256.f);

	return (uint32_t)((f * 255 + 128) >> 8);
}

static void ta_walk(struct ta_scene *s)
{
	static struct vgp_emu emu;
	const uint32_t *w = host_ta_log;	/* every scene of the frame */
	uint32_t n = host_ta_log_count, i = 0, fmt = 0, cur_isp = 0, fog_abgr = 0;
	float vp[6] = { 0 };

	memset(s, 0, sizeof(*s));
	memset(&emu, 0, sizeof(emu));
	/* the firmware's passthrough constant, as the kernel loads it */
	emu.c[0x29][0] = 7.f; emu.c[0x29][1] = 256.f / 255.f; emu.c[0x29][2] = 7.f; emu.c[0x29][3] = 7.f;
	while (i < n) {
		uint32_t h = w[i], top = h >> 28;

		if (h == 0xf0000000) {	/* end of a scene: the next one starts over */
			s->scenes++;
			i++;
			continue;
		}
		if (top == 1) {
			static const int words[9] = { 1, 1, 3, 3, 1, 1, 1, 6, 1 };
			int b, k;

			i++;
			for (b = 0; b < 9; b++) {
				if (!(h >> b & 1))
					continue;
				if (b == 0) {
					cur_isp = w[i];
					if (cur_isp != 0x14202e80u)
						s->last_isp = cur_isp;
				}
				if (b == 5)
					fmt = w[i];
				if (b == 7) {
					for (k = 0; k < 6; k++)
						memcpy(&vp[k], &w[i + k], 4);
					s->vp_blocks++;
				}
				i += words[b];
			}
			s->last_fmt = fmt;
		} else if (top == 8 || top == 9 || top == 0xa) {
			int used = vgp_emu_load(&emu, &w[i]);

			if (top == 9)
				s->prog_loads++;
			if (top == 0xa)
				s->const_loads++;
			i += used;
		} else if (top == 4 || top == 5 || top == 7 || top == 6 || top == 0xe) {
			uint32_t en, type = top;
			int vgp, fog_pkt = cur_isp == 0x14202e80u;

			i++;
			if (type == 6 || type == 0xe)
				i++;	/* width / size */
			en = w[i++];
			vgp = en >> 28 == 0xf;
			if (!fog_pkt) {
				s->last_enables = en;
				s->last_hdr = h;
				if (vgp)
					s->vgp_prims++;
				else
					s->pass_prims++;
			}
			for (;;) {	/* primitives until the block ends */
				static struct ta_vert pv[16384];
				int np = 0, k;

				while (w[i] == 0 && i < n) {
					float in[8][4], out[8][4];
					struct ta_vert *o = &pv[np];

					memset(in, 0, sizeof(in));
					i++;
					i += vgp_emu_fetch(fmt, &w[i], in);
					if (fog_pkt) {
						fog_abgr = (uint32_t)(in[2][2] * 255.f + .5f) << 16 |
							   (uint32_t)(in[2][1] * 255.f + .5f) << 8 |
							   (uint32_t)(in[2][0] * 255.f + .5f);
						continue;
					}
					if (vgp) {
						float iw;
						uint32_t rr, gg, bb, aa;

						vgp_emu_vertex(&emu, en & 0xffff, in, out);
						if (emu.nexec > s->max_exec)
							s->max_exec = emu.nexec;
						iw = 1.f / out[0][3];
						o->x = vp[0] + vp[1] * out[0][0] * iw;
						o->y = vp[2] + vp[3] * out[0][1] * iw;
						o->z = vp[4] + vp[5] * out[0][2] * iw;
						rr = hw_col8(out[1][2]);
						gg = hw_col8(out[1][1]);
						bb = hw_col8(out[1][0]);
						aa = hw_col8(out[1][3]);
						if (cur_isp & 0x01800000u) {
							float ff = out[2][3] < 0.f ? 0.f : out[2][3] > 1.f ? 1.f : out[2][3];
							float g = 1.f - ff;

							rr = (uint32_t)(rr * ff + (float)(fog_abgr & 0xff) * g + 0.5f);
							gg = (uint32_t)(gg * ff + (float)(fog_abgr >> 8 & 0xff) * g + 0.5f);
							bb = (uint32_t)(bb * ff + (float)(fog_abgr >> 16 & 0xff) * g + 0.5f);
						}
						o->abgr = aa << 24 | bb << 16 | gg << 8 | rr;
						o->u = out[3][0]; o->v = out[3][1];
						s->vgp_verts++;
					} else {
						o->x = in[0][0]; o->y = in[0][1]; o->z = in[0][2];
						o->abgr = (uint32_t)(in[2][3] * 255.f + .5f) << 24 | (uint32_t)(in[2][2] * 255.f + .5f) << 16 |
							  (uint32_t)(in[2][1] * 255.f + .5f) << 8 | (uint32_t)(in[2][0] * 255.f + .5f);
						o->u = in[3][0]; o->v = in[3][1];
					}
					if (np < 16383)
						np++;
				}
/* (not the scene preamble's dummy triangle at x = -2 nor the full-target clear, which reaches x = 2 W) */
#define EMIT(a, b, c) do { if (s->nv + 3 <= 65536 && (vgp || (pv[a].x > -1.5f && pv[b].x < 1.5f * W))) { \
		s->v[s->nv++] = pv[a]; s->v[s->nv++] = pv[b]; s->v[s->nv++] = pv[c]; } } while (0)
				if (!fog_pkt) {
					if (type == 7)
						for (k = 0; k + 2 < np; k += 3)
							EMIT(k, k + 1, k + 2);
					else if (type == 4)
						for (k = 0; k + 2 < np; k++) {
							if (k & 1)
								EMIT(k + 1, k, k + 2);
							else
								EMIT(k, k + 1, k + 2);
						}
					else if (type == 5)
						for (k = 1; k + 1 < np; k++)
							EMIT(0, k, k + 1);
				}
#undef EMIT
				if (w[i] == 2) {
					i++;
					continue;
				}
				if (w[i] != 3)
					s->parse_error++;
				i++;
				break;
			}
		} else {
			s->parse_error++;
			break;
		}
	}
	s->bad = emu.bad;
	s->two_consts = emu.two_consts;
}

static const char *vgp_scene_name;

/* Draw `scene` on the CPU path and on the VGP path; returns the VGP stream's summary in *vs and the largest differences. */
static void vgp_compare(void (*scene)(void), struct ta_scene *vs, int expect_vgp)
{
	static struct ta_scene cs;
	int pass, i, col = 0;
	float dpos = 0, dz = 0, duv = 0;

	for (pass = 0; pass < 2; pass++) {
		setenv("N72_GLES_VGP", pass ? "1" : "0", 1);
		setup(1);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		host_ta_log_count = 0;
		scene();
		glFinish();
		ta_walk(pass ? vs : &cs);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
	}
	setenv("N72_GLES_VGP", "0", 1);
	CHECK(!cs.parse_error && !vs->parse_error, "%s: streams parse (%d %d)", vgp_scene_name, cs.parse_error, vs->parse_error);
	CHECK(cs.vgp_prims == 0, "%s: the CPU path sends passthrough vertices only", vgp_scene_name);
	if (!expect_vgp) {
		CHECK(vs->vgp_prims == 0 && vs->prog_loads == 0, "%s: stays on the CPU (%d VGP primitives)", vgp_scene_name, vs->vgp_prims);
		return;
	}
	CHECK(vs->vgp_prims > 0 && vs->prog_loads > 0, "%s: goes to the VGP (%d primitives, %d program loads)",
	      vgp_scene_name, vs->vgp_prims, vs->prog_loads);
	CHECK(vs->bad == 0 && vs->two_consts == 0, "%s: program within the measured instruction set (%d unknown, %d two-constant)",
	      vgp_scene_name, vs->bad, vs->two_consts);
	CHECK(cs.nv == vs->nv && cs.nv >= 6, "%s: same triangles (%d CPU, %d VGP vertices)", vgp_scene_name, cs.nv, vs->nv);
	if (cs.nv != vs->nv)
		return;
	for (i = 0; i < cs.nv; i++) {
		const struct ta_vert *a = &cs.v[i], *b = &vs->v[i];
		int k, t = i - i % 3, rot;

		/* the strip builder may have turned the triangle: (a b c) -> (b c a) or (c a b) */
		for (rot = 0; rot < 3; rot++)
			if (fabsf(cs.v[t].x - vs->v[t + rot].x) < 0.01f && fabsf(cs.v[t].y - vs->v[t + rot].y) < 0.01f &&
			    fabsf(cs.v[t + 1].x - vs->v[t + (rot + 1) % 3].x) < 0.01f &&
			    fabsf(cs.v[t + 1].y - vs->v[t + (rot + 1) % 3].y) < 0.01f)
				break;
		if (rot < 3)
			b = &vs->v[t + (i % 3 + rot) % 3];
		if (fabsf(a->x - b->x) > dpos) dpos = fabsf(a->x - b->x);
		if (fabsf(a->y - b->y) > dpos) dpos = fabsf(a->y - b->y);
		if (fabsf(a->z - b->z) > dz) dz = fabsf(a->z - b->z);
		if (fabsf(a->u - b->u) > duv) duv = fabsf(a->u - b->u);
		if (fabsf(a->v - b->v) > duv) duv = fabsf(a->v - b->v);
		for (k = 0; k < 32; k += 8) {
			int d = abs((int)(a->abgr >> k & 255) - (int)(b->abgr >> k & 255));

			if (d > col) col = d;
		}
	}
	CHECK(dpos < 0.01f && dz < 1e-4f, "%s: positions match (%.4f px, z %.6f)", vgp_scene_name, dpos, dz);
	CHECK(col <= 1, "%s: colours match (largest difference %d/255)", vgp_scene_name, col);
	CHECK(duv < 1e-4f, "%s: texture coordinates match (%.6f)", vgp_scene_name, duv);
}

#define GRID 6
static GLfloat vg_pos[GRID * GRID * 3], vg_nrm[GRID * GRID * 3], vg_tex[GRID * GRID * 2], vg_colf[GRID * GRID * 4];
static GLfixed vg_posx[GRID * GRID * 3], vg_nrmx[GRID * GRID * 3], vg_texx[GRID * GRID * 2];
static GLshort vg_poss[GRID * GRID * 3], vg_texs[GRID * GRID * 2], vg_nrms[GRID * GRID * 3];
static GLubyte vg_col[GRID * GRID * 4];
static GLushort vg_idx[(GRID - 1) * (GRID - 1) * 6];
static GLubyte vg_idx8[(GRID - 1) * (GRID - 1) * 6];
static int vg_nidx;

static void vgp_mesh(void)	/* a bumpy patch around the origin, about 2 x 2 x 0.6 */
{
	int x, y, k = 0;

	for (y = 0; y < GRID; y++)
		for (x = 0; x < GRID; x++) {
			int i = y * GRID + x;
			float fx = x / (float)(GRID - 1), fy = y / (float)(GRID - 1);
			float nx = 0.4f * sinf(5.f * fx), ny = 0.3f * cosf(4.f * fy), nz = 1.f;
			float l = sqrtf(nx * nx + ny * ny + nz * nz);

			vg_pos[i * 3] = 2 * fx - 1; vg_pos[i * 3 + 1] = 2 * fy - 1; vg_pos[i * 3 + 2] = 0.3f * sinf(3 * fx + 2 * fy);
			vg_nrm[i * 3] = nx / l; vg_nrm[i * 3 + 1] = ny / l; vg_nrm[i * 3 + 2] = nz / l;
			vg_tex[i * 2] = fx * 1.5f; vg_tex[i * 2 + 1] = fy * 0.75f + 0.1f;
			vg_col[i * 4] = (GLubyte)(40 + 37 * x); vg_col[i * 4 + 1] = (GLubyte)(250 - 41 * y);
			vg_col[i * 4 + 2] = (GLubyte)(17 * (x + y)); vg_col[i * 4 + 3] = (GLubyte)(255 - 20 * x);
			for (l = 0; l < 4; l++)
				vg_colf[i * 4 + (int)l] = vg_col[i * 4 + (int)l] / 255.f;
			for (l = 0; l < 3; l++) {
				vg_posx[i * 3 + (int)l] = (GLfixed)(vg_pos[i * 3 + (int)l] * 65536.f);
				vg_nrmx[i * 3 + (int)l] = (GLfixed)(vg_nrm[i * 3 + (int)l] * 65536.f);
				vg_poss[i * 3 + (int)l] = (GLshort)(vg_pos[i * 3 + (int)l] * 100.f);
				vg_nrms[i * 3 + (int)l] = (GLshort)(vg_nrm[i * 3 + (int)l] * 32767.f);
			}
			vg_texx[i * 2] = (GLfixed)(vg_tex[i * 2] * 65536.f); vg_texx[i * 2 + 1] = (GLfixed)(vg_tex[i * 2 + 1] * 65536.f);
			vg_texs[i * 2] = (GLshort)(x * 51); vg_texs[i * 2 + 1] = (GLshort)(y * 40);
		}
	for (y = 0; y < GRID - 1; y++)
		for (x = 0; x < GRID - 1; x++) {
			int a = y * GRID + x, b = a + GRID;

			vg_idx[k++] = (GLushort)a; vg_idx[k++] = (GLushort)(a + 1); vg_idx[k++] = (GLushort)b;
			vg_idx[k++] = (GLushort)(a + 1); vg_idx[k++] = (GLushort)(b + 1); vg_idx[k++] = (GLushort)b;
		}
	vg_nidx = k;
	for (k = 0; k < vg_nidx; k++)
		vg_idx8[k] = (GLubyte)vg_idx[k];
}

static void vgp_camera(void)
{
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustumf(-0.5f, 0.5f, -0.5f, 0.5f, 1.f, 20.f);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glTranslatef(0.1f, -0.05f, -4.f);
	glRotatef(33.f, 0.3f, 1.f, 0.2f);
	glDisable(GL_CULL_FACE);
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, vg_pos);
}

static void vgp_texture(void)
{
	static uint8_t img[16 * 8 * 4];
	GLuint tex;

	memset(img, 0xc0, sizeof(img));
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, vg_tex);
}

static void vgp_light0(void)
{
	static const GLfloat dir[] = { 0.3f, 0.5f, 0.8f, 0 }, amb[] = { 0.1f, 0.15f, 0.05f, 1 }, dif[] = { 0.9f, 0.8f, 0.7f, 1 };
	static const GLfloat mamb[] = { 0.4f, 0.5f, 0.6f, 1 }, mdif[] = { 0.7f, 0.6f, 0.9f, 0.8f }, memi[] = { 0.05f, 0.02f, 0, 1 };

	glEnable(GL_LIGHTING);
	glEnable(GL_LIGHT0);
	glLightfv(GL_LIGHT0, GL_POSITION, dir);
	glLightfv(GL_LIGHT0, GL_AMBIENT, amb);
	glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
	glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, mamb);
	glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, mdif);
	glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, memi);
	glEnableClientState(GL_NORMAL_ARRAY);
	glNormalPointer(GL_FLOAT, 0, vg_nrm);
}

static void vgp_light1_specular(void)
{
	static const GLfloat dir[] = { -0.6f, 0.2f, 0.5f, 0 }, dif[] = { 0.2f, 0.3f, 0.5f, 1 }, spec[] = { 0.9f, 0.9f, 0.6f, 1 };
	static const GLfloat mspec[] = { 0.8f, 0.7f, 0.9f, 1 };

	glEnable(GL_LIGHT1);
	glLightfv(GL_LIGHT1, GL_POSITION, dir);
	glLightfv(GL_LIGHT1, GL_DIFFUSE, dif);
	glLightfv(GL_LIGHT1, GL_SPECULAR, spec);
	glLightfv(GL_LIGHT0, GL_SPECULAR, spec);
	glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, mspec);
	glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 12.f);
}

static void sc_unlit_color(void)
{
	vgp_camera();
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, vg_col);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
/* the same mesh as a non-indexed list: six vertices a quad, as sprites and particles come */
static GLfloat vq_pos[(GRID - 1) * (GRID - 1) * 6 * 3];
static GLubyte vq_col[(GRID - 1) * (GRID - 1) * 6 * 4];

static void sc_unlit_color_arrays(void)
{
	int i;

	for (i = 0; i < vg_nidx; i++) {
		memcpy(&vq_pos[i * 3], &vg_pos[vg_idx[i] * 3], 3 * sizeof(GLfloat));
		memcpy(&vq_col[i * 4], &vg_col[vg_idx[i] * 4], 4);
	}
	vgp_camera();
	glVertexPointer(3, GL_FLOAT, 0, vq_pos);
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, vq_col);
	glDrawArrays(GL_TRIANGLES, 0, vg_nidx);
	glVertexPointer(3, GL_FLOAT, 0, vg_pos);
}
static void sc_unlit_const_strip(void)
{
	vgp_camera();
	glColor4f(0.25f, 0.5f, 0.75f, 0.6f);
	glDrawArrays(GL_TRIANGLE_STRIP, 3, 2 * GRID);
}
static void sc_fan_colorf(void)
{
	vgp_camera();
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_FLOAT, 0, vg_colf);
	glDrawElements(GL_TRIANGLE_FAN, 7, GL_UNSIGNED_BYTE, vg_idx8);
}
static void sc_textured(void)
{
	vgp_camera();
	vgp_texture();
	glColor4f(1, 0.9f, 0.8f, 1);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_BYTE, vg_idx8);
}
static void sc_texmatrix_fixed(void)
{
	vgp_camera();
	vgp_texture();
	glVertexPointer(3, GL_FIXED, 0, vg_posx);
	glTexCoordPointer(2, GL_FIXED, 0, vg_texx);
	glMatrixMode(GL_TEXTURE);
	glTranslatef(0.25f, 0.5f, 0);
	glScalef(0.5f, 2.f, 1);
	glRotatef(30, 0, 0, 1);
	glMatrixMode(GL_MODELVIEW);
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, vg_col);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_shorts(void)
{
	vgp_camera();
	vgp_texture();
	glScalef(0.01f, 0.01f, 0.01f);
	glVertexPointer(3, GL_SHORT, 0, vg_poss);
	glTexCoordPointer(2, GL_SHORT, 0, vg_texs);
	glMatrixMode(GL_TEXTURE);
	glScalef(1 / 255.f, 1 / 200.f, 1);
	glMatrixMode(GL_MODELVIEW);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_lit(void)
{
	vgp_camera();
	vgp_light0();
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_lit_textured_strip(void)
{
	vgp_camera();
	vgp_light0();
	vgp_texture();
	glDrawArrays(GL_TRIANGLE_STRIP, 0, GRID * 2);
}
static void sc_lit_specular_2(void)
{
	vgp_camera();
	vgp_light0();
	vgp_light1_specular();
	glNormalPointer(GL_FIXED, 0, vg_nrmx);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_lit_short_normals(void)
{
	vgp_camera();
	vgp_light0();
	glNormalPointer(GL_SHORT, 0, vg_nrms);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_lit_colormat_normalize(void)
{
	vgp_camera();
	glScalef(1.3f, 0.8f, 1.1f);
	vgp_light0();
	vgp_light1_specular();
	glEnable(GL_NORMALIZE);
	glEnable(GL_COLOR_MATERIAL);
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, vg_col);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_lit_colormat_current_rescale(void)
{
	vgp_camera();
	glScalef(0.5f, 0.5f, 0.5f);
	vgp_light0();
	glEnable(GL_RESCALE_NORMAL);
	glEnable(GL_COLOR_MATERIAL);
	glColor4f(0.9f, 0.4f, 0.2f, 0.7f);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_two_draws(void)	/* a second draw with other matrices and state: new constants, the same program */
{
	sc_unlit_color();
	glTranslatef(0.3f, 0.2f, -1.f);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
	glDisableClientState(GL_COLOR_ARRAY);
	glColor4f(0.2f, 0.9f, 0.4f, 1);
	glDrawArrays(GL_TRIANGLES, 0, 6);
}
/*
 * Six kinds of draw in one scene, the first two alternating: a kind's
 * program is loaded once and stays in its section while others are drawn
 * (four sections); the fifth kind starts the sections over, after which the
 * first kind is loaded again.
 */
static void sc_program_kinds(void)
{
	int i;

	vgp_camera();
	glColor4f(0.3f, 0.6f, 0.9f, 1);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, vg_col);
	for (i = 0; i < 4; i++) {			/* constant colour, colour array, and again */
		if (i & 1)
			glEnableClientState(GL_COLOR_ARRAY);
		else
			glDisableClientState(GL_COLOR_ARRAY);
		glTranslatef(0.05f, 0.02f, -0.1f);
		glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
	}
	glDisableClientState(GL_COLOR_ARRAY);
	vgp_light0();					/* one light */
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
	glEnable(GL_NORMALIZE);				/* normalised normals */
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
	glDisable(GL_NORMALIZE);
	glDisable(GL_LIGHTING);
	vgp_texture();					/* textured: no section left */
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
	glDisable(GL_TEXTURE_2D);			/* constant colour again */
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glTranslatef(-0.3f, 0.1f, 0.f);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
/* more than a scene holds (N72_GLES_MAX_WORDS=30000 here): lists split by triangles, strips overlap by two vertices */
#define NLONG 12000
static GLfloat vg_long[NLONG * 3];
static GLushort vg_long_idx[3000];
static void sc_long(void)
{
	int i;

	for (i = 0; i < NLONG; i++) {
		vg_long[i * 3] = -0.9f + 1.8f * (float)(i / 2) / (NLONG / 2);
		vg_long[i * 3 + 1] = (i & 1 ? 0.3f : -0.3f) + 0.2f * sinf(i * 0.05f);
		vg_long[i * 3 + 2] = 0.1f * cosf(i * 0.03f);
	}
	for (i = 0; i < 3000; i++)
		vg_long_idx[i] = (GLushort)((i * 7 + (i % 3) * 211) % NLONG);
	vgp_camera();
	glVertexPointer(3, GL_FLOAT, 0, vg_long);
	glColor4f(0.3f, 0.6f, 0.9f, 1);
	glDrawElements(GL_TRIANGLES, 3000, GL_UNSIGNED_SHORT, vg_long_idx);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, NLONG);
	glDrawArrays(GL_TRIANGLES, 3, NLONG - 3);
}
static void sc_fog(void)
{
	static const GLfloat fc[] = { 0.5f, 0.5f, 0.5f, 1 };

	sc_unlit_color();
	glEnable(GL_FOG);
	glFogfv(GL_FOG_COLOR, fc);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_point_light(void)
{
	static const GLfloat pos[] = { 1, 2, 3, 1 };

	vgp_camera();
	vgp_light0();
	glLightfv(GL_LIGHT0, GL_POSITION, pos);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_lines(void)
{
	vgp_camera();
	glDrawArrays(GL_LINE_STRIP, 0, 8);
}
static void sc_flat(void)
{
	vgp_camera();
	glShadeModel(GL_FLAT);
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, vg_col);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}
static void sc_small_viewport(void)
{
	vgp_camera();
	glViewport(8, 8, 32, 32);
	glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
}

/*
 * A model as games send it: a non-indexed triangle list, its triangles in no
 * particular order, every vertex repeated in each triangle that uses it.
 * A grid of MG x MG points; @seed shuffles the triangles.
 */
#define MG 14
#define MG_VERTS ((MG - 1) * (MG - 1) * 6)
static GLfloat mg_pos[MG_VERTS * 3], mg_nrm[MG_VERTS * 3], mg_tex[MG_VERTS * 2];
static float mg_bump = 0.3f;

static void mg_build(unsigned seed)
{
	static int order[MG_VERTS / 3];
	int ntri = MG_VERTS / 3, i, k;

	for (i = 0; i < ntri; i++)
		order[i] = i;
	for (i = ntri - 1; i > 0; i--) {
		int j, t;

		seed = seed * 1664525u + 1013904223u;
		j = (int)((seed >> 8) % (unsigned)(i + 1));
		t = order[i]; order[i] = order[j]; order[j] = t;
	}
	for (i = 0; i < ntri; i++) {
		int q = order[i] / 2, x = q % (MG - 1), y = q / (MG - 1);
		/* the cell's corners, two triangles (a b c) (a c d), counter-clockwise */
		static const int cx[2][3] = { { 0, 1, 1 }, { 0, 1, 0 } }, cy[2][3] = { { 0, 0, 1 }, { 0, 1, 1 } };

		for (k = 0; k < 3; k++) {
			int gx = x + cx[order[i] & 1][k], gy = y + cy[order[i] & 1][k];
			float fx = gx / (float)(MG - 1), fy = gy / (float)(MG - 1);
			float nx = 0.4f * sinf(5.f * fx), ny = 0.3f * cosf(4.f * fy), nz = 1.f, l = sqrtf(nx * nx + ny * ny + nz * nz);
			GLfloat *p = &mg_pos[(i * 3 + k) * 3], *n = &mg_nrm[(i * 3 + k) * 3], *t = &mg_tex[(i * 3 + k) * 2];

			p[0] = 2 * fx - 1; p[1] = 2 * fy - 1; p[2] = mg_bump * sinf(3 * fx + 2 * fy);
			n[0] = nx / l; n[1] = ny / l; n[2] = nz / l;
			t[0] = fx * 1.5f; t[1] = fy * 0.75f + 0.1f;
		}
	}
}

static void sc_model(void)
{
	vgp_camera();
	vgp_light0();
	glVertexPointer(3, GL_FLOAT, 0, mg_pos);
	glEnableClientState(GL_NORMAL_ARRAY);
	glNormalPointer(GL_FLOAT, 0, mg_nrm);
	glDrawArrays(GL_TRIANGLES, 0, MG_VERTS);
	glDisableClientState(GL_NORMAL_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, vg_pos);
}

/* the scene's triangles in an order of their own: each turned to start at its least vertex, then sorted */
static int tri_cmp(const void *pa, const void *pb)
{
	const struct ta_vert *a = pa, *b = pb;
	int i;

	for (i = 0; i < 3; i++) {
		long ax = lroundf(a[i].x * 8), bx = lroundf(b[i].x * 8), ay = lroundf(a[i].y * 8), by = lroundf(b[i].y * 8);

		if (ax != bx)
			return ax < bx ? -1 : 1;
		if (ay != by)
			return ay < by ? -1 : 1;
	}
	return 0;
}

static void tri_canon(struct ta_scene *s)
{
	int t, k;

	for (t = 0; t + 2 < s->nv; t += 3) {
		struct ta_vert *v = &s->v[t], c[3];
		int least = 0;

		for (k = 1; k < 3; k++)
			if (lroundf(v[k].x * 8) < lroundf(v[least].x * 8) ||
			    (lroundf(v[k].x * 8) == lroundf(v[least].x * 8) && lroundf(v[k].y * 8) < lroundf(v[least].y * 8)))
				least = k;
		for (k = 0; k < 3; k++)
			c[k] = v[(least + k) % 3];
		memcpy(v, c, sizeof(c));
	}
	qsort(s->v, (size_t)(s->nv / 3), 3 * sizeof(s->v[0]), tri_cmp);
}

/* CPU path against VGP path when the VGP path draws the triangles in another order */
static void vgp_compare_unordered(void (*scene)(void), struct ta_scene *vs)
{
	static struct ta_scene cs;
	int pass, i, col = 0;
	float dpos = 0, dz = 0;

	for (pass = 0; pass < 2; pass++) {
		setenv("N72_GLES_VGP", pass ? "1" : "0", 1);
		setup(1);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		host_ta_log_count = 0;
		scene();
		glFinish();
		ta_walk(pass ? vs : &cs);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
	}
	setenv("N72_GLES_VGP", "0", 1);
	CHECK(!cs.parse_error && !vs->parse_error && vs->vgp_prims > 0, "%s: streams parse, on the VGP (%d %d, %d primitives)",
	      vgp_scene_name, cs.parse_error, vs->parse_error, vs->vgp_prims);
	CHECK(cs.nv == vs->nv && cs.nv >= 6, "%s: as many triangles (%d CPU, %d VGP vertices)", vgp_scene_name, cs.nv, vs->nv);
	if (cs.nv != vs->nv)
		return;
	tri_canon(&cs);
	tri_canon(vs);
	for (i = 0; i < cs.nv; i++) {
		const struct ta_vert *a = &cs.v[i], *b = &vs->v[i];
		int k;

		if (fabsf(a->x - b->x) > dpos) dpos = fabsf(a->x - b->x);
		if (fabsf(a->y - b->y) > dpos) dpos = fabsf(a->y - b->y);
		if (fabsf(a->z - b->z) > dz) dz = fabsf(a->z - b->z);
		for (k = 0; k < 32; k += 8) {
			int d = abs((int)(a->abgr >> k & 255) - (int)(b->abgr >> k & 255));

			if (d > col) col = d;
		}
	}
	CHECK(dpos < 0.01f && dz < 1e-4f, "%s: the same triangles, each the same way round (%.4f px, z %.6f)", vgp_scene_name, dpos, dz);
	CHECK(col <= 1, "%s: colours match (largest difference %d/255)", vgp_scene_name, col);
}

static void test_vgp(void)
{
	static struct ta_scene vs;
	static const struct { const char *name; void (*fn)(void); int vgp; int ins; uint32_t fmt; } scenes[] = {
		{ "unlit colour array", sc_unlit_color, 1, 7, 0x503 },
		{ "unlit colour array, non-indexed quads", sc_unlit_color_arrays, 1, 7, 0x503 },
		{ "unlit constant colour strip", sc_unlit_const_strip, 1, 7, 0x3 },
		{ "fan, float colours", sc_fan_colorf, 1, 7, 0x403 },
		{ "textured", sc_textured, 1, 8, 0x2003 },
		{ "texture matrix, fixed point", sc_texmatrix_fixed, 1, 9, 0xa50b },
		{ "short positions and texcoords", sc_shorts, 1, 9, 0x7008 },
		{ "one directional light", sc_lit, 1, 14, 0x33 },
		{ "lit textured strip", sc_lit_textured_strip, 1, 15, 0x2033 },
		{ "two lights, specular, fixed normals", sc_lit_specular_2, 1, 22, 0xb3 },
		{ "short normals", sc_lit_short_normals, 1, 14, 0x83 },
		{ "colour material, normalize, specular", sc_lit_colormat_normalize, 1, 28, 0x533 },
		{ "colour material from the current colour, rescale", sc_lit_colormat_current_rescale, 1, 14, 0x33 },
		{ "several draws", sc_two_draws, 1, 7, 0x3 },
		{ "fog", sc_fog, 1, 12, 0x503 },
		{ "positional light", sc_point_light, 0, 0, 0 },
		{ "lines", sc_lines, -2, 7, 0x3 },
		{ "flat shading with a colour array", sc_flat, 0, 0, 0 },
		{ "viewport smaller than the target", sc_small_viewport, 0, 0, 0 },
	};
	unsigned i;

	printf("hardware T&L (VGP) streams\n");
	vgp_mesh();
	setenv("N72_HOST_MBX", "1", 1);
	setenv("N72_GLES_QUAD_STRIPS", "0", 1);
	setenv("N72_GLES_GUARD_PCT", "400", 1);
	for (i = 0; i < sizeof(scenes) / sizeof(scenes[0]); i++) {
		vgp_scene_name = scenes[i].name;
		if (scenes[i].vgp == -2) {	/* native line/point VGP primitive */
			setenv("N72_GLES_VGP", "1", 1);
			setup(1);
			glClearColor(0, 0, 0, 1);
			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
			host_ta_log_count = 0;
			scenes[i].fn();
			glFinish();
			ta_walk(&vs);
			glDisableClientState(GL_VERTEX_ARRAY);
			teardown();
			setenv("N72_GLES_VGP", "0", 1);
			CHECK(!vs.parse_error && vs.vgp_prims == 1 && vs.last_hdr == 0x68020000u &&
			      vs.vgp_verts == 8 && vs.max_exec == scenes[i].ins && vs.last_fmt == scenes[i].fmt,
			      "%s: hardware line strip on VGP (hdr %#x, verts %d, ins %d, fmt %#x)",
			      vgp_scene_name, vs.last_hdr, vs.vgp_verts, vs.max_exec, vs.last_fmt);
			continue;
		}
		vgp_compare(scenes[i].fn, &vs, scenes[i].vgp);
		if (!scenes[i].vgp)
			continue;
		CHECK(vs.max_exec == scenes[i].ins, "%s: %d instructions per vertex (expected %d)", vgp_scene_name,
		      vs.max_exec, scenes[i].ins);
		CHECK(vs.last_fmt == scenes[i].fmt, "%s: input format %#x (expected %#x)", vgp_scene_name, vs.last_fmt,
		      scenes[i].fmt);
		/* (a scene's second kind of draw runs the next section) */
		CHECK(vs.last_enables == ((scenes[i].fn == sc_two_draws || scenes[i].fn == sc_fog) ? 0xf0030008 : 0xf0020004),
		      "%s: enables word %08x", vgp_scene_name, vs.last_enables);
		CHECK(vs.vp_blocks == 1, "%s: the window transform is sent once (%d)", vgp_scene_name, vs.vp_blocks);
	}
	/* N72_GLES_VP_SCISSOR=1: a viewport smaller than the target stays on the VGP, behind a scissor mask */
	{
		setenv("N72_GLES_VP_SCISSOR", "1", 1);
		setenv("N72_GLES_VGP", "1", 1);
		setup(1);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		host_ta_log_count = 0;
		sc_small_viewport();
		glFinish();
		ta_walk(&vs);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
		unsetenv("N72_GLES_VP_SCISSOR");
		setenv("N72_GLES_VGP", "0", 1);
		CHECK(!vs.parse_error && vs.vgp_prims == 1, "viewport smaller than the target, scissored: on the VGP (%d primitives, parse %d)",
		      vs.vgp_prims, vs.parse_error);
		CHECK(vs.pass_prims >= 2, "viewport smaller than the target, scissored: the mask's two rectangles are there (%d passthrough primitives)",
		      vs.pass_prims);
	}
	/* by default: the same in a texture, whose scene is a frame of the viewport's corner; not in a window (above) */
	{
		GLuint fb, tex;

		setenv("N72_GLES_VGP", "1", 1);
		setup(1);
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glBindTexture(GL_TEXTURE_2D, 0);
		glGenFramebuffersOES(1, &fb);
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
		glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
		host_ta_log_count = 0;
		vgp_camera();
		glViewport(0, 0, 20, 30);
		glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
		glFinish();
		ta_walk(&vs);
		CHECK(!vs.parse_error && vs.vgp_prims == 1 && vs.pass_prims >= 2,
		      "viewport smaller than a texture target: on the VGP behind the mask by default (%d VGP, %d passthrough primitives)",
		      vs.vgp_prims, vs.pass_prims);
		CHECK(host_ta_last.width == 32 && host_ta_last.height == 32, "... as a frame of the corner (%u x %u)",
		      host_ta_last.width, host_ta_last.height);
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
		glDeleteFramebuffersOES(1, &fb);
		glDeleteTextures(1, &tex);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
		setenv("N72_GLES_VGP", "0", 1);
	}
	/* N72_GLES_HW_SCISSOR default (auto): partial GL_SCISSOR_TEST on window uses HW mask on VGP;
	 * full-target scissor stays on VGP with no mask even when N72_GLES_HW_SCISSOR=0 */
	{
		setenv("N72_GLES_VGP", "1", 1);
		setup(1);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		host_ta_log_count = 0;
		vgp_camera();
		glEnable(GL_SCISSOR_TEST);
		glScissor(10, 10, 40, 40);
		glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
		glDisable(GL_SCISSOR_TEST);
		glFinish();
		ta_walk(&vs);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
		CHECK(!vs.parse_error && vs.vgp_prims == 1 && vs.pass_prims == 4,
		      "auto HW scissor on window: on the VGP behind the mask (%d VGP, %d passthrough)",
		      vs.vgp_prims, vs.pass_prims);

		setenv("N72_GLES_HW_SCISSOR", "0", 1);
		setup(1);
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		host_ta_log_count = 0;
		vgp_camera();
		glEnable(GL_SCISSOR_TEST);
		glScissor(0, 0, W, H);
		glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
		glDisable(GL_SCISSOR_TEST);
		glFinish();
		ta_walk(&vs);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
		unsetenv("N72_GLES_HW_SCISSOR");
		setenv("N72_GLES_VGP", "0", 1);
		CHECK(!vs.parse_error && vs.vgp_prims == 1 && vs.pass_prims == 2,
		      "full-target scissor: on the VGP without a mask (%d VGP, %d passthrough)",
		      vs.vgp_prims, vs.pass_prims);
	}
	/* a model as a shuffled non-indexed list: long strips from its own index list */
	{
		int list_verts = MG_VERTS, first, again, moved, other, off;

		vgp_scene_name = "model as a non-indexed list";
		mg_bump = 0.3f;
		mg_build(1);
		vgp_compare_unordered(sc_model, &vs);
		first = vs.vgp_verts;
		CHECK(first * 10 < list_verts * 6, "%s: %d vertices sent for a list of %d (strips over the whole mesh)",
		      vgp_scene_name, first, list_verts);
		vgp_compare_unordered(sc_model, &vs);
		again = vs.vgp_verts;
		CHECK(again == first, "%s: the same again from the kept order (%d)", vgp_scene_name, again);
		/* animated in place: the same mesh with other positions keeps its order */
		mg_bump = 0.5f;
		mg_build(1);
		vgp_compare_unordered(sc_model, &vs);
		moved = vs.vgp_verts;
		CHECK(moved == first, "%s: moved vertices, same triangles: the kept order still holds (%d)", vgp_scene_name, moved);
		/* another list of the same length: found out by the check, laid out anew */
		mg_build(77);
		vgp_compare_unordered(sc_model, &vs);
		other = vs.vgp_verts;
		CHECK(other * 10 < list_verts * 6, "%s: triangles in another order: laid out anew (%d vertices)", vgp_scene_name, other);
		setenv("N72_GLES_VGP_MESH", "0", 1);
		vgp_compare_unordered(sc_model, &vs);
		off = vs.vgp_verts;
		unsetenv("N72_GLES_VGP_MESH");
		CHECK(off > first, "%s: N72_GLES_VGP_MESH=0: the windows' pairs (%d vertices against %d)", vgp_scene_name, off, first);
	}
	/* programs stay loaded, each in a section of its own, until the sections run out */
	vgp_scene_name = "six kinds of draw";
	vgp_compare(sc_program_kinds, &vs, 1);
	CHECK(vs.prog_loads == 6, "%s: %d program loads (two kinds alternating are loaded once each; six expected)",
	      vgp_scene_name, vs.prog_loads);
	CHECK(vs.last_enables == 0xf0030008, "%s: the last draw's enables word %08x (second section after starting over)",
	      vgp_scene_name, vs.last_enables);
	/* draws longer than a scene */
	setenv("N72_GLES_MAX_WORDS", "30000", 1);
	vgp_scene_name = "draws longer than a scene";
	vgp_compare(sc_long, &vs, 1);
	CHECK(vs.scenes >= 3 && vs.vgp_prims >= 5, "%s: in pieces over %d scenes (%d primitives)", vgp_scene_name, vs.scenes,
	      vs.vgp_prims);
	unsetenv("N72_GLES_MAX_WORDS");
	/* word-level checks on one stream: section definition, code load, state block with the window transform */
	{
		int k;

		vgp_scene_name = "words";
		setenv("N72_GLES_VGP", "1", 1);
		setenv("N72_GLES_VGP_STRIPS", "0", 1);
		setup(1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		sc_unlit_color();
		glFinish();
		k = find_word(0x80000004, 0);
		CHECK(k > 0 && host_ta_words[k + 1] == 0x00001610 && host_ta_words[k + 2] == 0x90100016,
		      "section 2 = instructions 16..22, page hint 0; code load (%d: %08x %08x)", k,
		      k > 0 ? host_ta_words[k + 1] : 0, k > 0 ? host_ta_words[k + 2] : 0);
		/* DP4 oPos.x, v0, c[0]  and  MUL oD0, v2.zyxw, c[0x0f].yyyy */
		CHECK(k > 0 && host_ta_words[k + 3] == 0xe4e4e408 && host_ta_words[k + 4] == 0x00440000,
		      "first instruction %08x %08x", host_ta_words[k + 3], host_ta_words[k + 4]);
		CHECK(k > 0 && host_ta_words[k + 15] == 0xe455c604 && host_ta_words[k + 16] == 0x07c400f2,
		      "colour instruction %08x %08x", host_ta_words[k + 15], host_ta_words[k + 16]);
		k = find_word(0x100001e3, 0);
		CHECK(k > 0 && host_ta_words[k + 3] == 0x503 && host_ta_words[k + 4] == 0 &&
		      host_ta_words[k + 5] == fb(W / 2) && host_ta_words[k + 6] == fb(W / 2) &&
		      host_ta_words[k + 7] == fb(H / 2) && host_ta_words[k + 8] == fb(-H / 2) &&
		      host_ta_words[k + 9] == fb(0.5f) && host_ta_words[k + 10] == fb(0.5f) &&
		      host_ta_words[k + 11] == 0x3727c5ac, "state block: format, window transform, epsilon (%d)", k);
		k = find_word(0xa0000005, 0);
		CHECK(k > 0, "MVP rows and clip rows in constants 0..5");
		k = find_word(0xf0020004, 0);
		CHECK(k > 0 && host_ta_words[k - 1] == 0x78020000 && host_ta_words[k + 1] == 0 &&
		      host_ta_words[k + 2] == fb(vg_pos[0]) && host_ta_words[k + 5] == 0xff00fa28 &&
		      host_ta_words[k + 6] == 0, "list header, enables, raw vertex 0, x y z colour (%d)", k);
		CHECK(host_ta_words[k + 1 + 5 * vg_nidx] == 3, "one block for the whole draw, ended by 3");
		/* the same draw with the strip builder: every two triangles of the grid share an edge -> a b c d, 2 */
		glFinish();
		teardown();
		unsetenv("N72_GLES_VGP_STRIPS");
		setup(1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		sc_unlit_color();
		glFinish();
		k = find_word(0xf0020004, 0);
		CHECK(k > 0 && host_ta_words[k - 1] == 0x48020000 && host_ta_words[k + 1 + 4 * 5] == 2 &&
		      host_ta_words[k + 1 + (vg_nidx / 6) * 21 - 1] == 3,
		      "indexed list as four-vertex strips: %08x, separator %x, end %x", host_ta_words[k - 1],
		      host_ta_words[k + 1 + 4 * 5], host_ta_words[k + 1 + (vg_nidx / 6) * 21 - 1]);
		/* a b c | b d c  ->  strip a b c d: second vertex of the first triangle first */
		CHECK(host_ta_words[k + 2] == fb(vg_pos[3 * vg_idx[0]]) && host_ta_words[k + 7] == fb(vg_pos[3 * vg_idx[1]]) &&
		      host_ta_words[k + 12] == fb(vg_pos[3 * vg_idx[2]]) && host_ta_words[k + 17] == fb(vg_pos[3 * vg_idx[4]]),
		      "strip order");
		/* a non-indexed list of the same quads: found by comparing vertices, sent the same way */
		glFinish();
		{
			int k0 = k, kq;
			uint32_t first4[4] = { host_ta_words[k + 2], host_ta_words[k + 7], host_ta_words[k + 12], host_ta_words[k + 17] };

			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
			sc_unlit_color_arrays();
			glFinish();
			kq = find_word(0xf0020004, 0);
			CHECK(kq > 0 && host_ta_words[kq - 1] == 0x48020000 && host_ta_words[kq + 1 + 4 * 5] == 2 &&
			      host_ta_words[kq + 1 + (vg_nidx / 6) * 21 - 1] == 3,
			      "non-indexed quads as four-vertex strips: %08x, separator %x", host_ta_words[kq - 1],
			      host_ta_words[kq + 1 + 4 * 5]);
			CHECK(host_ta_words[kq + 2] == first4[0] && host_ta_words[kq + 7] == first4[1] &&
			      host_ta_words[kq + 12] == first4[2] && host_ta_words[kq + 17] == first4[3],
			      "same strip order as the indexed draw");
			/* triangles without area (unused sprites of a pool) are left out */
			{
				static GLfloat dp[18 * 3];
				static GLubyte dc[18 * 4];
				int q;

				memcpy(dp, vq_pos, 6 * 3 * sizeof(GLfloat));			/* quad 0 */
				for (q = 6; q < 12; q++)
					memcpy(&dp[q * 3], &vq_pos[0], 3 * sizeof(GLfloat));	/* quad 1: one point */
				memcpy(&dp[12 * 3], &vq_pos[6 * 3], 6 * 3 * sizeof(GLfloat));	/* quad 2 */
				memset(dc, 0xff, sizeof(dc));
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				vgp_camera();
				glVertexPointer(3, GL_FLOAT, 0, dp);
				glEnableClientState(GL_COLOR_ARRAY);
				glColorPointer(4, GL_UNSIGNED_BYTE, 0, dc);
				glDrawArrays(GL_TRIANGLES, 0, 18);
				glFinish();
				kq = find_word(0xf0020004, 0);
				CHECK(kq > 0 && host_ta_words[kq - 1] == 0x48020000 && host_ta_words[kq + 1 + 20] == 2 &&
				      host_ta_words[kq + 1 + 41] == 3,
				      "a quad without area is left out: two strips (%x, %x)", host_ta_words[kq + 1 + 20],
				      host_ta_words[kq + 1 + 41]);
				for (q = 0; q < 18; q++)
					memcpy(&dp[q * 3], &vq_pos[0], 3 * sizeof(GLfloat));
				i = host_ta_submits;
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				glDrawArrays(GL_TRIANGLES, 0, 18);
				glFinish();
				CHECK(find_word(0xf0020004, 0) < 0, "a list of nothing but points draws nothing");
			}
			setenv("N72_GLES_VGP_QUADS", "0", 1);
			(void)k0;
		}
		unsetenv("N72_GLES_VGP_QUADS");
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glVertexPointer(3, GL_FLOAT, 0, vg_pos);
		glColorPointer(4, GL_UNSIGNED_BYTE, 0, vg_col);
		/* hardware culling: GL back faces (clockwise in GL, counter-clockwise in the y-down target) */
		glEnable(GL_CULL_FACE);
		glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
		glFrontFace(GL_CW);
		glDrawElements(GL_TRIANGLES, vg_nidx, GL_UNSIGNED_SHORT, vg_idx);
		glFinish();
		CHECK(find_word(0x48060000, 0) > 0 && find_word(0x480a0000, 0) > find_word(0x48060000, 0),
		      "cull bits in the primitive header: 0x40000 then 0x80000");
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
		setenv("N72_GLES_VGP", "0", 1);
	}
	unsetenv("N72_HOST_MBX");
	unsetenv("N72_GLES_QUAD_STRIPS");
	unsetenv("N72_GLES_GUARD_PCT");
}

/*
 * The front end gives the backend its state only when it changed or the
 * backend forgot what it sent: a clear in the middle of a frame sends a state
 * block of its own, so the next draw, with the same GL state, must send its
 * state again (CPU path; the clear is not the frame's first thing).
 */
static void test_state_resend(void)
{
	static const GLfloat tri[] = { 10, 10, 60, 10, 10, 60 };
	uint32_t i, blocks = 0;

	printf("state given to the backend again\n");
	setenv("N72_HOST_MBX", "1", 1);	/* the MBX word emitter */
	setenv("N72_GLES_VGP", "0", 1);
	setup(1);
	ortho_pixels();
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, tri);
	glColor4f(1, 0, 0, 1);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();
	host_ta_log_count = 0;
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();
	for (i = 0; i < host_ta_log_count; i++)
		if ((host_ta_log[i] & ~0x184u) == 0x10000063u)
			blocks++;
	/* the draw's, the clear's and the draw's again */
	CHECK(blocks >= 3, "a draw after a clear in mid frame sends its state again (%u state blocks in %u words)", blocks,
	      host_ta_log_count);
	glDisableClientState(GL_VERTEX_ARRAY);
	teardown();
	/* T&L draws with unchanged state (and no-op blend/bind toggles) must emit one state block, not two per draw */
	setenv("N72_GLES_VGP", "1", 1);
	setup(1);
	ortho_pixels();
	{
		static const GLfloat uv[] = { 0, 0, 1, 0, 0, 1 };
		static const uint32_t px[64] = { 0xffffffff };
		GLuint tex = 0;

		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		glEnable(GL_TEXTURE_2D);
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, tri);
		glTexCoordPointer(2, GL_FLOAT, 0, uv);
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glDisable(GL_BLEND);
		glBindTexture(GL_TEXTURE_2D, tex);
		glEnable(GL_BLEND);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		blocks = 0;
		for (i = 0; i < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x184u) == 0x10000063u)
				blocks++;
		CHECK(blocks == 1, "two T&L draws with unchanged net state emit 1 state block (got %u)", blocks);
		/* parameter change on already-bound texture must emit a new state block */
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		blocks = 0;
		for (i = 0; i < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x184u) == 0x10000063u)
				blocks++;
		CHECK(blocks == 2, "glTexParameteri on bound texture emits a new state block (got %u)", blocks);
		/* T&L -> CPU (point sprite) -> T&L with identical GL state must re-emit each path's format */
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glEnable(GL_POINT_SPRITE_OES);
		glDrawArrays(GL_POINTS, 0, 1);
		glDisable(GL_POINT_SPRITE_OES);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		blocks = 0;
		for (i = 0; i < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x184u) == 0x10000063u)
				blocks++;
		CHECK(blocks == 3, "T&L -> CPU -> T&L with same state emits 3 format state blocks (got %u)", blocks);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}
	teardown();
	unsetenv("N72_GLES_VGP");
	unsetenv("N72_HOST_MBX");
}

static void test_pvrtc(void)
{
	static const GLfloat tri[6] = { -1, -1, 1, -1, 0, 1 };
	static const GLfloat uv[6] = { 0, 0, 1, 0, 0.5f, 1 };
	uint8_t buf[2048];
	GLint nfmt = -1, fmts[16] = { 0 };
	GLuint tex, fb;
	const char *ext;
	unsigned i;

	printf("PVRTC compressed textures\n");
	setenv("N72_HOST_MBX", "1", 1);
	setup(0);
	ext = (const char *)glGetString(GL_EXTENSIONS);
	CHECK(ext && strstr(ext, "GL_IMG_texture_compression_pvrtc") != NULL, "GL_EXTENSIONS lists IMG_texture_compression_pvrtc");
	glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &nfmt);
	glGetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, fmts);
	CHECK(nfmt == 14 && fmts[0] == GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG &&
	      fmts[1] == GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG &&
	      fmts[2] == GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG &&
	      fmts[3] == GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG,
	      "compressed texture format queries (%d: %#x %#x %#x %#x)", nfmt, fmts[0], fmts[1], fmts[2], fmts[3]);

	memset(buf, 0x5a, sizeof(buf));
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

	/* validation errors */
	glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 64, 64, 0, 1024, buf);
	CHECK(glGetError() == GL_INVALID_VALUE, "PVRTC wrong imageSize -> GL_INVALID_VALUE");
	glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 48, 48, 0, 1152, buf);
	CHECK(glGetError() == GL_INVALID_VALUE, "PVRTC NPOT -> GL_INVALID_VALUE");
	glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 4, 4, 0, 32, buf);
	CHECK(glGetError() == GL_INVALID_VALUE, "PVRTC base < 8 -> GL_INVALID_VALUE");

	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, tri);
	glTexCoordPointer(2, GL_FLOAT, 0, uv);

	/* check TA texture words for all 4 PVRTC formats */
	{
		static const struct {
			GLenum ifmt;
			int w, h, size;
			uint32_t hw_fmt, combine;
		} cases[4] = {
			{ GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG,  64, 64, 2048, 0x38000, 0x86086610 },
			{ GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 64, 64, 2048, 0x38000, 0x86084610 },
			{ GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG,  32, 16,  128, 0x20000, 0x86086610 },
			{ GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG, 32, 32,  256, 0x20000, 0x86084610 },
		};
		int k;

		for (k = 0; k < 4; k++) {
			uint32_t w1 = 0, w2 = 0, w3 = 0;
			int found = 0;

			glCompressedTexImage2D(GL_TEXTURE_2D, 0, cases[k].ifmt, cases[k].w, cases[k].h, 0, cases[k].size, buf);
			CHECK(glGetError() == GL_NO_ERROR, "PVRTC case %d upload error", k);
			host_ta_log_count = 0;
			glDrawArrays(GL_TRIANGLES, 0, 3);
			glFinish();
			for (i = 0; i + 6 < host_ta_log_count; i++) {
				if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
					w1 = host_ta_log[i + 3];
					w2 = host_ta_log[i + 4];
					w3 = host_ta_log[i + 5];
					found = 1;
					break;
				}
			}
			CHECK(found && (w1 & 0x3c000u) == cases[k].hw_fmt && (w2 & (0x7fu << 18)) == 0 && w3 == cases[k].combine,
			      "PVRTC case %d TA words: w1=%08x (fmt %05x) w2=%08x w3=%08x",
			      k, w1, cases[k].hw_fmt, w2, w3);
		}
	}

	/* FBO attachment of a PVRTC texture must be unsupported */
	glGenFramebuffersOES(1, &fb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_UNSUPPORTED_OES,
	      "PVRTC FBO attachment unsupported (%#x)", glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES));
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glDeleteFramebuffersOES(1, &fb);

	/* whole-level glCompressedTexSubImage2D ok; partial rejected */
	glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 32, 32, GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG, 256, buf);
	CHECK(glGetError() == GL_NO_ERROR, "PVRTC whole-level CompressedTexSubImage2D");
	glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 4, 0, 16, 16, GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG, 64, buf);
	CHECK(glGetError() == GL_INVALID_VALUE, "PVRTC partial CompressedTexSubImage2D -> GL_INVALID_VALUE");

	/* mipmap chain (enabled by default): incomplete chain keeps HW mip bits off; complete chain enables w1 max-level + w2 mip/D_ADJUST */
	{
		uint32_t isp = 0, w1 = 0, w2 = 0;

		glDeleteTextures(1, &tex);
		teardown();
		setup(0);
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glEnable(GL_TEXTURE_2D);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, tri);
		glTexCoordPointer(2, GL_FLOAT, 0, uv);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 16, 16, 0, 128, buf);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
				w1 = host_ta_log[i + 3];
				w2 = host_ta_log[i + 4];
				break;
			}
		CHECK((w1 & 0x1e00u) == 0 && (w2 & 0x60000000u) == 0,
		      "PVRTC incomplete mip chain keeps HW mip bits off (w1=%08x w2=%08x)", w1, w2);

		/* upload levels 1..4 (grows store from 1 level -> 5 levels) */
		glCompressedTexImage2D(GL_TEXTURE_2D, 1, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 8, 8, 0, 32, buf);
		glCompressedTexImage2D(GL_TEXTURE_2D, 2, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 4, 4, 0, 32, buf);
		glCompressedTexImage2D(GL_TEXTURE_2D, 3, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 2, 2, 0, 32, buf);
		glCompressedTexImage2D(GL_TEXTURE_2D, 4, GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG, 1, 1, 0, 32, buf);
		CHECK(glGetError() == GL_NO_ERROR, "PVRTC mip chain levels 1..4 uploaded");
		{
			struct gl_texture *t = gl_tex_lookup(gl_cur, tex);

			CHECK(t && t->levels == 5 && t->store_size == 256 &&
			      t->level_off[0] == 0 && t->level_off[1] == 128 && t->level_off[2] == 160 &&
			      t->level_off[3] == 192 && t->level_off[4] == 224,
			      "PVRTC 16x16 4bpp mip offsets (%u: %u %u %u %u %u)", t ? t->store_size : 0,
			      t ? t->level_off[0] : 0, t ? t->level_off[1] : 0, t ? t->level_off[2] : 0,
			      t ? t->level_off[3] : 0, t ? t->level_off[4] : 0);
		}
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
				isp = host_ta_log[i + 1];
				w1 = host_ta_log[i + 3];
				w2 = host_ta_log[i + 4];
				break;
			}
		CHECK((w1 & 0x1e00u) == (4u << 9) && (w2 & 0xfe000000u) == (0xa0000000u | 9u << 25) &&
		      (isp >> 17 & 7) == 1,
		      "PVRTC complete mip chain enables max_level + mip + D_ADJUST=9 (w1=%08x w2=%08x isp=%08x)", w1, w2, isp);

		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
				isp = host_ta_log[i + 1];
				w1 = host_ta_log[i + 3];
				w2 = host_ta_log[i + 4];
				break;
			}
		CHECK((w1 & 0x1e00u) == (4u << 9) && (w2 & 0xfe000000u) == (0xc0000000u | 7u << 25) &&
		      (isp >> 17 & 7) == 2,
		      "PVRTC trilinear uses 2 passes and D_ADJUST=7 (w1=%08x w2=%08x isp=%08x)", w1, w2, isp);
	}

	/* uncompressed mipmap chains: lazy allocation, explicit uploads, non-square GL_GENERATE_MIPMAP, glGenerateMipmapOES */
	{
		unsigned char px64[64 * 16 * 4];
		uint32_t isp = 0, w1 = 0, w2 = 0;
		GLuint ut;
		struct gl_texture *t;

		memset(px64, 0xaa, sizeof(px64));
		glGenTextures(1, &ut);
		glBindTexture(GL_TEXTURE_2D, ut);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, px64);
		t = gl_tex_lookup(gl_cur, ut);
		CHECK(t && t->levels == 1 && t->mip_mask == 1,
		      "default NEAREST_MIPMAP_LINEAR allocates 1 level lazily (%d %#x)", t ? t->levels : 0, t ? t->mip_mask : 0);

		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
				w1 = host_ta_log[i + 3];
				w2 = host_ta_log[i + 4];
				break;
			}
		CHECK((w1 & 0x1e00u) == 0 && (w2 & 0x60000000u) == 0,
		      "uncompressed incomplete mip chain keeps HW mip bits off (w1=%08x w2=%08x)", w1, w2);

		/* explicit mip upload even when min_filter was GL_LINEAR grows store */
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, px64);
		glTexImage2D(GL_TEXTURE_2D, 2, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, px64);
		glTexImage2D(GL_TEXTURE_2D, 3, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, px64);
		glTexImage2D(GL_TEXTURE_2D, 4, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px64);
		t = gl_tex_lookup(gl_cur, ut);
		CHECK(glGetError() == GL_NO_ERROR && t && t->levels == 5 && t->mip_mask == 0x1fu,
		      "explicit uncompressed mip upload grows chain (levels=%d mask=%#x)",
		      t ? t->levels : 0, t ? t->mip_mask : 0);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
				isp = host_ta_log[i + 1];
				w1 = host_ta_log[i + 3];
				w2 = host_ta_log[i + 4];
				break;
			}
		CHECK((w1 & 0x1e00u) == (4u << 9) && (w2 & 0xfe000000u) == (0xa0000000u | 9u << 25) &&
		      (isp >> 17 & 7) == 1,
		      "uncompressed complete mip chain sets max_level + mip + D_ADJUST=9 (w1=%08x w2=%08x)", w1, w2);

		/* non-square 64x16 with GL_GENERATE_MIPMAP */
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, px64);
		t = gl_tex_lookup(gl_cur, ut);
		CHECK(glGetError() == GL_NO_ERROR && t && t->levels == 7 && t->mip_mask == 0x7fu,
		      "non-square 64x16 GL_GENERATE_MIPMAP (levels=%d mask=%#x)", t ? t->levels : 0, t ? t->mip_mask : 0);
		host_ta_log_count = 0;
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
				w1 = host_ta_log[i + 3];
				w2 = host_ta_log[i + 4];
				break;
			}
		CHECK((w1 & 0x1e00u) == (6u << 9) && (w2 & 0xfe000000u) == (0xa0000000u | 9u << 25),
		      "non-square 64x16 mip HW words (w1=%08x w2=%08x)", w1, w2);

		/* glGenerateMipmapOES on a texture created with GL_LINEAR lazily grows and completes */
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_FALSE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, px64);
		glGenerateMipmapOES(GL_TEXTURE_2D);
		t = gl_tex_lookup(gl_cur, ut);
		CHECK(glGetError() == GL_NO_ERROR && t && t->levels == 5 && t->mip_mask == 0x1fu,
		      "glGenerateMipmapOES lazily grows chain (levels=%d mask=%#x)", t ? t->levels : 0, t ? t->mip_mask : 0);

		/* glTexSubImage2D with GL_GENERATE_MIPMAP after NULL level-0 draw updates state dirty bits */
		{
			GLuint ut2 = 0;

			glGenTextures(1, &ut2);
			glBindTexture(GL_TEXTURE_2D, ut2);
			glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			w1 = w2 = 0;
			host_ta_log_count = 0;
			glDrawArrays(GL_TRIANGLES, 0, 3);
			glFinish();
			for (i = 0; i + 6 < host_ta_log_count; i++)
				if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
					w1 = host_ta_log[i + 3];
					w2 = host_ta_log[i + 4];
					break;
				}
			CHECK((w1 & 0x1e00u) == 0 && (w2 & 0x60000000u) == 0,
			      "NULL level-0 GL_GENERATE_MIPMAP draw keeps HW mip off (w1=%08x w2=%08x)", w1, w2);

			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, px64);
			t = gl_tex_lookup(gl_cur, ut2);
			w1 = w2 = 0;
			host_ta_log_count = 0;
			glDrawArrays(GL_TRIANGLES, 0, 3);
			glFinish();
			for (i = 0; i + 6 < host_ta_log_count; i++)
				if ((host_ta_log[i] & ~0x180u) == 0x10000067u) {
					w1 = host_ta_log[i + 3];
					w2 = host_ta_log[i + 4];
					break;
				}
			CHECK(t && t->mip_mask == 0x1fu && (w1 & 0x1e00u) == (4u << 9) &&
			      (w2 & 0xfe000000u) == (0xa0000000u | 9u << 25),
			      "glTexSubImage2D GL_GENERATE_MIPMAP invalidates state (mask=%#x w1=%08x w2=%08x)",
			      t ? t->mip_mask : 0, w1, w2);
			glDeleteTextures(1, &ut2);
			glBindTexture(GL_TEXTURE_2D, ut);
		}

		/* glCopyTexImage2D from an FBO with GL_GENERATE_MIPMAP avoids linear RT fast path */
		{
			GLuint cfb = 0, crb = 0, ct = 0;

			glGenFramebuffersOES(1, &cfb);
			glGenRenderbuffersOES(1, &crb);
			glBindRenderbufferOES(GL_RENDERBUFFER_OES, crb);
			glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, 16, 16);
			glBindFramebufferOES(GL_FRAMEBUFFER_OES, cfb);
			glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, crb);
			glGenTextures(1, &ct);
			glBindTexture(GL_TEXTURE_2D, ct);
			glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
			glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 16, 16, 0);
			t = gl_tex_lookup(gl_cur, ct);
			CHECK(glGetError() == GL_NO_ERROR && t && !t->rt && t->levels == 5 && t->mip_mask == 0x1fu,
			      "glCopyTexImage2D GL_GENERATE_MIPMAP generates mips (rt=%d levels=%d mask=%#x)",
			      t ? t->rt : -1, t ? t->levels : 0, t ? t->mip_mask : 0);
			glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
			glDeleteTextures(1, &ct);
			glDeleteRenderbuffersOES(1, &crb);
			glDeleteFramebuffersOES(1, &cfb);
			glBindTexture(GL_TEXTURE_2D, ut);
		}
		glDeleteTextures(1, &ut);
	}

	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisable(GL_TEXTURE_2D);
	glDeleteTextures(1, &tex);
	teardown();
	unsetenv("N72_HOST_MBX");
}

/*
 * Lean affine sprite_quad batcher: compare TA stream triangles & be_sw pixels
 * against n72_host_no_sprites = 1, and verify consecutive same-state quads
 * pack into one HDR_STRIP block with `2` separators.
 */
static uint32_t sp_sw_hash(void (*scene)(void))
{
	uint32_t h = 2166136261u;
	int y, x;

	setup(1);
	glClearColor(0.1f, 0.2f, 0.3f, 1.f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	scene();
	glFinish();
	for (y = 0; y < H; y++) {
		for (x = 0; x < W; x++) {
			uint32_t p = pixel(x, y);

			h ^= p;
			h *= 16777619u;
		}
	}
	teardown();
	return h;
}

static void sp_scene_modes(void)
{
	static const GLshort p_idx0[8] = { -12, -12, 12, -12, -12, 12, 12, 12 };
	static const GLshort p_gof_s[8] = { -12, -12, -12, 12, 12, 12, 12, -12 };
	static const GLshort uv_s[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
	static const GLushort idx_020[6] = { 0, 1, 2, 0, 2, 3 };
	static const GLushort idx_213[6] = { 0, 1, 2, 2, 1, 3 };
	static const GLushort idx_gof[6] = { 0, 2, 1, 0, 3, 2 };
	static const GLfixed p_fix[8] = { -0x80000, -0x80000, 0x80000, -0x80000, -0x80000, 0x80000, 0x80000, 0x80000 };
	static const GLubyte col4[16] = { 255, 40, 40, 255, 40, 255, 40, 220, 40, 40, 255, 180, 240, 240, 40, 255 };
	static const GLfloat p_nonidx[12] = { -6.f, -6.f, 6.f, -6.f, -6.f, 6.f, -6.f, 6.f, 6.f, -6.f, 6.f, 6.f };
	static const GLfloat uv_nonidx[12] = { 0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 1 };
	static const GLfloat p_strip[8] = { -5.f, -5.f, 5.f, -5.f, -5.f, 5.f, 5.f, 5.f };
	static const GLfloat p_fan[8] = { -5.f, -5.f, 5.f, -5.f, 5.f, 5.f, -5.f, 5.f };
	static const GLubyte tex[16] = {
		255, 255, 255, 255,  255, 128,  64, 255,
		 64, 192, 255, 255,  180, 255, 120, 255,
	};
	GLuint tid;

	glMatrixMode(GL_PROJECTION);
	glOrthof(-32, 32, -32, 32, -10, 10);
	glMatrixMode(GL_MODELVIEW);
	glGenTextures(1, &tid);
	glBindTexture(GL_TEXTURE_2D, tid);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glEnable(GL_TEXTURE_2D);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);

	/* indexed GL_TRIANGLES {0,1,2,0,2,3} with shorts */
	glLoadIdentity();
	glTranslatef(-16.f, 16.f, 0.f);
	glColor4f(1.f, 0.8f, 0.6f, 0.9f);
	glVertexPointer(2, GL_SHORT, 0, p_idx0);
	glTexCoordPointer(2, GL_SHORT, 0, uv_s);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx_020);

	/* indexed GL_TRIANGLES {0,1,2,2,1,3} with fixed + ubyte color array + affine tex matrix */
	glLoadIdentity();
	glTranslatef(16.f, 16.f, 0.f);
	glMatrixMode(GL_TEXTURE);
	glScalef(0.5f, 0.5f, 1.f);
	glTranslatef(0.25f, 0.25f, 0.f);
	glMatrixMode(GL_MODELVIEW);
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, col4);
	glVertexPointer(2, GL_FIXED, 0, p_fix);
	glTexCoordPointer(2, GL_SHORT, 0, uv_s);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx_213);
	glDisableClientState(GL_COLOR_ARRAY);
	glMatrixMode(GL_TEXTURE);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);

	/* non-indexed 6-vert GL_TRIANGLES */
	glLoadIdentity();
	glTranslatef(-16.f, -14.f, 0.f);
	glColor4f(0.4f, 0.9f, 1.f, 0.8f);
	glVertexPointer(2, GL_FLOAT, 0, p_nonidx);
	glTexCoordPointer(2, GL_FLOAT, 0, uv_nonidx);
	glDrawArrays(GL_TRIANGLES, 0, 6);

	/* GL_TRIANGLE_STRIP (4 verts) */
	glLoadIdentity();
	glTranslatef(0.f, -14.f, 0.f);
	glVertexPointer(2, GL_FLOAT, 0, p_strip);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

	/* GL_TRIANGLE_FAN (4 verts) */
	glLoadIdentity();
	glTranslatef(18.f, -14.f, 0.f);
	glVertexPointer(2, GL_FLOAT, 0, p_fan);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

	/* indexed GL_TRIANGLES {0,2,1,0,3,2} (GoF layout) with backface culling */
	glLoadIdentity();
	glTranslatef(0.f, 16.f, 0.f);
	glColor4f(0.9f, 0.7f, 1.f, 0.9f);
	glVertexPointer(2, GL_SHORT, 0, p_gof_s);
	glTexCoordPointer(2, GL_SHORT, 0, uv_s);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx_gof);
	glDisable(GL_CULL_FACE);

	/* GL_CULL_FACE back-face culled quad */
	glVertexPointer(2, GL_FLOAT, 0, p_strip);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_FRONT);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glDisable(GL_CULL_FACE);

	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisable(GL_BLEND);
	glDisable(GL_TEXTURE_2D);
	glDeleteTextures(1, &tid);
}

static void sp_scene_batch(void)
{
	static const GLfloat pos[8] = { -4.f, -4.f, 4.f, -4.f, -4.f, 4.f, 4.f, 4.f };
	static const GLfloat uv[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
	static const GLushort idx[6] = { 0, 1, 2, 0, 2, 3 };
	int i;

	glMatrixMode(GL_PROJECTION);
	glOrthof(-32, 32, -32, 32, -10, 10);
	glMatrixMode(GL_MODELVIEW);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, pos);
	glTexCoordPointer(2, GL_FLOAT, 0, uv);
	glColor4f(1.f, 0.5f, 0.25f, 1.f);
	for (i = 0; i < 6; i++) {
		glLoadIdentity();
		glTranslatef(-20.f + (float)i * 8.f, 0.f, 0.f);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
	}
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

static void sp_scene_declined(void)
{
	static const GLfloat q[12] = { -0.5f, -0.5f, 0.f, 0.5f, -0.5f, 0.f, -0.5f, 0.5f, 0.f, 0.5f, 0.5f, 0.f };
	static const GLfloat past_gb[12] = { -10.f, -10.f, 0.f, 10.f, -10.f, 0.f, -10.f, 10.f, 0.f, 10.f, 10.f, 0.f };
	static const GLfloat zclip[12] = { -0.2f, -0.2f, -1.5f, 0.2f, -0.2f, 0.f, -0.2f, 0.2f, 0.f, 0.2f, 0.2f, 0.f };
	static const GLushort idx[6] = { 0, 1, 2, 2, 1, 3 };

	/* perspective (non-affine MVP) */
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustumf(-0.5f, 0.5f, -0.5f, 0.5f, 1.f, 50.f);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glTranslatef(0.f, 0.f, -3.f);
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, q);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);

	/* ortho, past guard band and z-clipped */
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(-1, 1, -1, 1, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glVertexPointer(3, GL_FLOAT, 0, past_gb);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
	glVertexPointer(3, GL_FLOAT, 0, zclip);
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
	glDisableClientState(GL_VERTEX_ARRAY);
}

static void test_sprites(void)
{
	struct ta_scene sw_s, sp_s;
	uint32_t h_on, h_off, sp0, sp_words = 0, vgp_words = 0;
	int i, strip_seps = 0;

	printf("sprites (sprite_quad)\n");
	/* 1. Pixel identity on be_sw across all quad modes & vertex/tex matrix paths */
	n72_host_no_sprites = 1;
	h_off = sp_sw_hash(sp_scene_modes);
	n72_host_no_sprites = 0;
	sp0 = gl_sprite_draws;
	h_on = sp_sw_hash(sp_scene_modes);
	CHECK(h_on == h_off, "sprite_quad pixel hash matches reference (%08x vs %08x)", h_on, h_off);
	CHECK(gl_sprite_draws - sp0 == 7, "all 7 sprite quads hit sprite_quad (%u)", gl_sprite_draws - sp0);

	/* 2. TA stream equivalence & strip-block packing */
	setenv("N72_HOST_MBX", "1", 1);
	setenv("N72_GLES_VGP", "1", 1);

	n72_host_no_sprites = 1;
	setup(1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	sp_scene_batch();
	glFinish();
	ta_walk(&sw_s);
	vgp_words = host_ta_log_count;
	teardown();

	n72_host_no_sprites = 0;
	sp0 = gl_sprite_draws;
	setup(1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	sp_scene_batch();
	glFinish();
	ta_walk(&sp_s);
	sp_words = host_ta_log_count;
	for (i = 0; i < (int)host_ta_log_count; i++)
		if (host_ta_log[i] == 2)
			strip_seps++;
	teardown();

	CHECK(!sw_s.parse_error && !sp_s.parse_error, "batch TA streams parse cleanly (%d, %d)",
	      sw_s.parse_error, sp_s.parse_error);
	CHECK(gl_sprite_draws - sp0 == 6 && sp_s.vgp_prims == 0 && sp_s.pass_prims == 3,
	      "6 same-state sprites pack into 1 HDR_STRIP block (%d pass prims, %d vgp prims)",
	      sp_s.pass_prims, sp_s.vgp_prims);
	CHECK(strip_seps == 5, "5 internal `2` strip separators between 6 sprites (%d)", strip_seps);
	CHECK(sp_words < vgp_words, "sprite_quad uses fewer TA words than VGP (%u vs %u)", sp_words, vgp_words);
	CHECK(sp_s.nv == sw_s.nv && sp_s.nv == 36, "triangle vertex count matches (%d vs %d)", sp_s.nv, sw_s.nv);

	/* 3. Declined cases stay on VGP / CPU clipper */
	sp0 = gl_sprite_draws;
	setup(1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	sp_scene_declined();
	glFinish();
	ta_walk(&sp_s);
	teardown();
	CHECK(gl_sprite_draws == sp0 && !sp_s.parse_error && sp_s.vgp_prims >= 1,
	      "declined draws stay off sprite_quad (sprites=%u, vgp=%d)", gl_sprite_draws - sp0, sp_s.vgp_prims);

	/* 4. Bit-exact sprite culling: off-screen, zero-alpha, zero-area */
	{
		static const GLfloat qpos[8] = { -4.f, -4.f, 4.f, -4.f, -4.f, 4.f, 4.f, 4.f };
		static const GLfloat zarea[8] = { 0.f, 0.f, 4.f, 0.f, 0.f, 0.f, 4.f, 0.f };
		static const GLubyte zeroa[16] = { 255, 0, 0, 0,  0, 255, 0, 0,  0, 0, 255, 0,  255, 255, 255, 0 };
		static const GLushort qidx[6] = { 0, 1, 2, 0, 2, 3 };
		struct ta_scene culled_s, active_s;
		uint32_t culled_words, h_before, h_after;

		n72_host_no_sprites = 1;
		h_before = sp_sw_hash(sp_scene_batch);
		n72_host_no_sprites = 0;

		setup(1);
		glClearColor(0.2f, 0.3f, 0.4f, 1.f);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glMatrixMode(GL_PROJECTION);
		glOrthof(-32, 32, -32, 32, -10, 10);
		glMatrixMode(GL_MODELVIEW);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glDepthMask(GL_FALSE);

		host_ta_log_count = 0;
		/* off-screen (outside [-32, 32], inside guard band 1.25) */
		glLoadIdentity();
		glTranslatef(36.f, 0.f, 0.f);
		glColor4f(1.f, 0.f, 0.f, 1.f);
		glVertexPointer(2, GL_FLOAT, 0, qpos);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		/* zero constant alpha */
		glLoadIdentity();
		glColor4f(1.f, 0.f, 0.f, 0.f);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		/* zero vertex alpha array */
		glEnableClientState(GL_COLOR_ARRAY);
		glColorPointer(4, GL_UNSIGNED_BYTE, 0, zeroa);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		glDisableClientState(GL_COLOR_ARRAY);
		/* zero area */
		glColor4f(1.f, 0.f, 0.f, 1.f);
		glVertexPointer(2, GL_FLOAT, 0, zarea);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		glFinish();
		ta_walk(&culled_s);
		culled_words = host_ta_log_count;
		CHECK(culled_s.pass_prims == 2 && culled_s.vgp_prims == 0 && culled_s.nv == 0,
		      "culled sprites emit 0 quads (pass_prims=%d, vgp=%d, nv=%d, words=%u)",
		      culled_s.pass_prims, culled_s.vgp_prims, culled_s.nv, culled_words);

		/* GL_ONE, GL_ZERO with alpha == 0 MUST still draw (overwrites dest with black) */
		glLoadIdentity();
		glBlendFunc(GL_ONE, GL_ZERO);
		host_ta_log_count = 0;
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glVertexPointer(2, GL_FLOAT, 0, qpos);
		glColor4f(0.f, 0.f, 0.f, 0.f);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		/* GL_DEPTH_WRITEMASK + GL_DEPTH_TEST on with alpha == 0 MUST still draw */
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glEnable(GL_DEPTH_TEST);
		glDepthFunc(GL_ALWAYS);
		glDepthMask(GL_TRUE);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		glDisable(GL_DEPTH_TEST);
		glFinish();
		ta_walk(&active_s);
		CHECK(active_s.pass_prims == 4 && active_s.nv == 12,
		      "GL_ONE/GL_ZERO and depth-write alpha=0 sprites still draw (pass=%d, nv=%d)",
		      active_s.pass_prims, active_s.nv);

		glDisable(GL_BLEND);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();

		h_after = sp_sw_hash(sp_scene_batch);
		CHECK(h_after == h_before, "sp_scene_batch hash unchanged (%08x vs %08x)", h_after, h_before);
	}

	/* 5. Exact 1:1 pixel-aligned sprites clear bilinear filter bit (w2 bit 31) */
	{
		static const GLfloat q0[8] = { 0.f, 0.f, 16.f, 0.f, 0.f, 16.f, 16.f, 16.f };
		static const GLfloat q2x[8] = { 0.f, 0.f, 32.f, 0.f, 0.f, 32.f, 32.f, 32.f };
		static const GLfloat qsub[8] = { 0.25f, 0.f, 16.25f, 0.f, 0.25f, 16.f, 16.25f, 16.f };
		static const GLfloat quv[8] = { 0.f, 0.f, 1.f, 0.f, 0.f, 1.f, 1.f, 1.f };
		static const GLushort qidx[6] = { 0, 1, 2, 2, 1, 3 };
		uint32_t img[16 * 16];
		GLuint tex;
		int at;

		memset(img, 0xff, sizeof(img));
		setup(1);
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glEnable(GL_TEXTURE_2D);
		glMatrixMode(GL_PROJECTION);
		glOrthof(0.f, 64.f, 0.f, 64.f, -1.f, 1.f);
		glMatrixMode(GL_MODELVIEW);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, quv);

		/* 0 deg 1:1 integer-aligned */
		glLoadIdentity();
		glClear(GL_COLOR_BUFFER_BIT);
		glVertexPointer(2, GL_FLOAT, 0, q0);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		glFinish();
		at = find_word(0x10000067, 0);
		CHECK(at >= 0 && (host_ta_words[at + 4] & 0x80000000u) == 0,
		      "0 deg 1:1 aligned sprite uses GL_NEAREST (w2=%08x)", at >= 0 ? host_ta_words[at + 4] : 0);

		/* 90 deg 1:1 integer-aligned */
		glLoadIdentity();
		glTranslatef(32.f, 16.f, 0.f);
		glRotatef(90.f, 0.f, 0.f, 1.f);
		glClear(GL_COLOR_BUFFER_BIT);
		glVertexPointer(2, GL_FLOAT, 0, q0);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		glFinish();
		at = find_word(0x10000067, 0);
		CHECK(at >= 0 && (host_ta_words[at + 4] & 0x80000000u) == 0,
		      "90 deg 1:1 aligned sprite uses GL_NEAREST (w2=%08x)", at >= 0 ? host_ta_words[at + 4] : 0);

		/* 2x scaled keeps GL_LINEAR */
		glLoadIdentity();
		glClear(GL_COLOR_BUFFER_BIT);
		glVertexPointer(2, GL_FLOAT, 0, q2x);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		glFinish();
		at = find_word(0x10000067, 0);
		CHECK(at >= 0 && (host_ta_words[at + 4] & 0x80000000u) != 0,
		      "2x scaled sprite keeps GL_LINEAR (w2=%08x)", at >= 0 ? host_ta_words[at + 4] : 0);

		/* subpixel-shifted 1:1 keeps GL_LINEAR */
		glLoadIdentity();
		glClear(GL_COLOR_BUFFER_BIT);
		glVertexPointer(2, GL_FLOAT, 0, qsub);
		glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, qidx);
		glFinish();
		at = find_word(0x10000067, 0);
		CHECK(at >= 0 && (host_ta_words[at + 4] & 0x80000000u) != 0,
		      "subpixel-shifted sprite keeps GL_LINEAR (w2=%08x)", at >= 0 ? host_ta_words[at + 4] : 0);

		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
		glDeleteTextures(1, &tex);
		teardown();
	}

	unsetenv("N72_GLES_VGP");
	unsetenv("N72_HOST_MBX");
}

static void test_stencil(void)
{
	GLuint fb, crb, srb;
	GLint v = -1;
	uint8_t px[4];

	printf("stencil buffer (API & software)\n");
	setup(1);
	glGetIntegerv(GL_STENCIL_BITS, &v);
	CHECK(v == 0, "default window has 0 stencil bits (got %d)", v);
	glGenFramebuffersOES(1, &fb);
	glGenRenderbuffersOES(1, &crb);
	glGenRenderbuffersOES(1, &srb);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, crb);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, 32, 32);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, srb);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_STENCIL_INDEX8_OES, 32, 32);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, crb);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_STENCIL_ATTACHMENT_OES, GL_RENDERBUFFER_OES, srb);
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES, "FBO with stencil complete");
	glGetIntegerv(GL_STENCIL_BITS, &v);
	CHECK(v == 8, "stencil FBO has 8 stencil bits (got %d)", v);

	glViewport(0, 0, 32, 32);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 32, 0, 32, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	glClearColor(0, 0, 0, 1);
	glClearStencil(0);
	glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

	glEnable(GL_STENCIL_TEST);
	glStencilFunc(GL_ALWAYS, 5, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
	glGetIntegerv(GL_STENCIL_FUNC, &v);
	CHECK(v == GL_ALWAYS, "GL_STENCIL_FUNC query");
	glGetIntegerv(GL_STENCIL_REF, &v);
	CHECK(v == 5, "GL_STENCIL_REF query");
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	draw_quad(8, 8, 24, 24, 0);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

	glStencilFunc(GL_EQUAL, 5, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glColor4f(0, 1, 0, 1);
	draw_quad(0, 0, 32, 32, 0);
	glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[1] == 255 && px[0] == 0, "inside stencil mask is green (%02x %02x)", px[0], px[1]);
	glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[1] == 0 && px[0] == 0, "outside stencil mask stays black (%02x %02x)", px[0], px[1]);

	/* GL_OES_stencil_wrap: DECR_WRAP from 0 wraps to 255 */
	glClearStencil(0);
	glClear(GL_STENCIL_BUFFER_BIT);
	glStencilFunc(GL_ALWAYS, 0, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_DECR_WRAP_OES);
	glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
	draw_quad(0, 0, 8, 8, 0);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glStencilFunc(GL_EQUAL, 255, 0xff);
	glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
	glColor4f(1, 0, 1, 1);
	draw_quad(0, 0, 8, 8, 0);
	glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[0] == 255 && px[2] == 255, "DECR_WRAP_OES wrapped 0->255");

	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glDeleteFramebuffersOES(1, &fb);
	glDeleteRenderbuffersOES(1, &crb);
	glDeleteRenderbuffersOES(1, &srb);
	teardown();
}

static void test_dst_alpha(void)
{
	EGLint attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
	EGLint pbat[] = { EGL_WIDTH, 32, EGL_HEIGHT, 32, EGL_NONE };
	EGLConfig cfg;
	EGLContext c;
	EGLSurface s;
	EGLint nc = 0, a = -1;
	GLint abits = -1;
	uint8_t px[4];

	printf("destination alpha (EGL_ALPHA_SIZE)\n");
	setup(0);
	CHECK(eglChooseConfig(dpy, attr, &cfg, 1, &nc) && nc == 1, "AR24 config chosen");
	eglGetConfigAttrib(dpy, cfg, EGL_ALPHA_SIZE, &a);
	CHECK(a == 8, "AR24 config EGL_ALPHA_SIZE == 8 (got %d)", a);
	s = eglCreatePbufferSurface(dpy, cfg, pbat);
	c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	eglMakeCurrent(dpy, s, s, c);
	glGetIntegerv(GL_ALPHA_BITS, &abits);
	CHECK(abits == 8, "AR24 surface GL_ALPHA_BITS == 8 (got %d)", abits);

	glViewport(0, 0, 32, 32);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 32, 0, 32, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClearColor(0.f, 0.f, 0.f, 0.5f);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_BLEND);
	glBlendFunc(GL_DST_ALPHA, GL_ZERO);
	glColor4f(1.f, 0.f, 0.f, 1.f);
	draw_quad(0, 0, 32, 32, 0);
	glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(abs((int)px[0] - 128) <= 3, "GL_DST_ALPHA blended red with 0.5 dst alpha (r=%d)", px[0]);

	eglMakeCurrent(dpy, surf, surf, ctx);
	eglDestroySurface(dpy, s);
	eglDestroyContext(dpy, c);
	teardown();
}

static void test_paletted(void)
{
	GLuint tex;
	/* 2x2 PALETTE4_R5_G6_B5 + level -1 (1x1): 16 palette entries (32 bytes) + 2 bytes L0 + 1 byte L1 */
	uint8_t p4[32 + 2 + 1];
	/* 4x4 PALETTE8_RGBA8: 256*4=1024 palette + 16 pixels */
	static uint8_t p8[1024 + 16];
	uint16_t *pal16 = (uint16_t *)p4;
	uint8_t px[4];

	printf("paletted textures\n");
	setup(0);
	ortho_pixels();
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

	memset(p4, 0, sizeof(p4));
	pal16[0] = (uint16_t)(31u << 11);		/* red */
	pal16[1] = (uint16_t)(63u << 5);		/* green */
	pal16[2] = (uint16_t)31u;			/* blue */
	pal16[3] = 0xffffu;				/* white */
	p4[32] = 0x01;	/* px(0,0)=0 red, px(1,0)=1 green */
	p4[33] = 0x23;	/* px(0,1)=2 blue, px(1,1)=3 white */
	p4[34] = 0x30;	/* mip L1: px=3 white */
	glCompressedTexImage2D(GL_TEXTURE_2D, -1, GL_PALETTE4_R5_G6_B5_OES, 2, 2, 0, sizeof(p4), p4);
	CHECK(glGetError() == GL_NO_ERROR, "PALETTE4_R5_G6_B5 negative level uploaded");
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	{
		GLfloat v[] = { 0, 0, 16, 0, 16, 16, 0, 16 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, v);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}
	glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[0] > 240 && px[1] == 0 && px[2] == 0, "PALETTE4 top-left red");
	glReadPixels(12, 12, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[0] > 240 && px[1] > 240 && px[2] > 240, "PALETTE4 bottom-right white");

	/* CompressedTexSubImage2D rejects paletted formats */
	glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2, 2, GL_PALETTE4_R5_G6_B5_OES, 2, p4);
	CHECK(glGetError() == GL_INVALID_OPERATION, "glCompressedTexSubImage2D rejects paletted format");

	memset(p8, 0, sizeof(p8));
	p8[7 * 4 + 0] = 40; p8[7 * 4 + 1] = 180; p8[7 * 4 + 2] = 220; p8[7 * 4 + 3] = 255;
	memset(p8 + 1024, 7, 16);
	glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_PALETTE8_RGBA8_OES, 4, 4, 0, sizeof(p8), p8);
	{
		GLfloat v[] = { 20, 20, 36, 20, 36, 36, 20, 36 };
		GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, v);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
	}
	glReadPixels(28, 28, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[0] == 40 && px[1] == 180 && px[2] == 220, "PALETTE8_RGBA8 color matches (%d %d %d)", px[0], px[1], px[2]);
	glDeleteTextures(1, &tex);
	teardown();
}

static void test_draw_tex(void)
{
	GLuint tex;
	uint8_t img[4 * 4 * 4];
	GLint crop[4] = { 1, 1, 2, 2 };
	GLint qcrop[4] = { 0 };
	GLint coords[5] = { 10, 10, 0, 20, 20 };

	printf("glDrawTexOES\n");
	setup(0);
	CHECK(eglGetProcAddress("glDrawTexfOES") != NULL, "eglGetProcAddress finds glDrawTexfOES");
	memset(img, 0, sizeof(img));
	for (int y = 1; y < 3; y++)
		for (int x = 1; x < 3; x++) {
			uint8_t *p = &img[(y * 4 + x) * 4];
			p[0] = 200; p[1] = 100; p[2] = 50; p[3] = 255;
		}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_CROP_RECT_OES, crop);
	glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_CROP_RECT_OES, qcrop);
	CHECK(memcmp(crop, qcrop, sizeof(crop)) == 0, "crop rect query matches");

	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glDrawTexivOES(coords);
	CHECK(near_rgb(pixel(20, 20), 200, 100, 50, 2), "glDrawTexivOES center matches crop texel (%08x)", pixel(20, 20));
	CHECK(near_rgb(pixel(2, 2), 0, 0, 0, 2), "outside DrawTex remains black");
	glDeleteTextures(1, &tex);
	teardown();
}

static void test_two_sided_lighting(void)
{
	static const GLfloat pos_pos[] = { 0, 0, 1, 0 }, pos_neg[] = { 0, 0, -1, 0 };
	static const GLfloat dif[] = { 1, 1, 1, 1 }, zamb[] = { 0, 0, 0, 1 };
	static const GLfloat mat[] = { 1, 0, 0, 1 };
	static const GLfloat tri_ccw[] = { 10, 10, 0,  30, 10, 0,  20, 30, 0 };
	static const GLfloat tri_cw[]  = { 35, 10, 0,  45, 30, 0,  55, 10, 0 };
	static const GLfloat nrm[] = { 0, 0, 1,  0, 0, 1,  0, 0, 1 };

	printf("two-sided lighting\n");
	setup(0);
	ortho_pixels();
	glEnable(GL_LIGHTING);
	glEnable(GL_LIGHT0);
	glLightModelfv(GL_LIGHT_MODEL_AMBIENT, zamb);
	glLightfv(GL_LIGHT0, GL_AMBIENT, zamb);
	glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
	glLightModelf(GL_LIGHT_MODEL_TWO_SIDE, 1.f);
	glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, zamb);
	glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, mat);

	glLightfv(GL_LIGHT0, GL_POSITION, pos_pos);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_NORMAL_ARRAY);
	glNormalPointer(GL_FLOAT, 0, nrm);
	glVertexPointer(3, GL_FLOAT, 0, tri_ccw);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glVertexPointer(3, GL_FLOAT, 0, tri_cw);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	CHECK(near_rgb(pixel(20, 18), 255, 0, 0, 5), "front CCW lit by +Z light (%08x)", pixel(20, 18));
	CHECK(near_rgb(pixel(45, 18), 0, 0, 0, 5), "back CW unlit by +Z light with TWO_SIDE (%08x)", pixel(45, 18));

	glLightfv(GL_LIGHT0, GL_POSITION, pos_neg);
	glVertexPointer(3, GL_FLOAT, 0, tri_ccw);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glVertexPointer(3, GL_FLOAT, 0, tri_cw);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	CHECK(near_rgb(pixel(20, 18), 0, 0, 0, 5), "front CCW unlit by -Z light (%08x)", pixel(20, 18));
	CHECK(near_rgb(pixel(45, 18), 255, 0, 0, 5), "back CW lit by -Z light with TWO_SIDE (%08x)", pixel(45, 18));
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	teardown();
}

static void test_multitex_combine(void)
{
	GLuint tex[2];
	uint8_t img0[4 * 4 * 4], img1[4 * 4 * 4];
	static const GLfloat qv[] = { 0, 0, 32, 0, 32, 32, 0, 32 };
	static const GLfloat qtc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

	printf("multitexturing & GL_COMBINE + DOT3\n");
	setup(0);
	ortho_pixels();
	for (int i = 0; i < 16; i++) {
		img0[i * 4 + 0] = 200; img0[i * 4 + 1] = 100; img0[i * 4 + 2] = 50;  img0[i * 4 + 3] = 255;
		img1[i * 4 + 0] = 20;  img1[i * 4 + 1] = 50;  img1[i * 4 + 2] = 100; img1[i * 4 + 3] = 255;
	}
	glGenTextures(2, tex);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex[0]);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, img0);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, tex[1]);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, img1);

	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, qv);
	glClientActiveTexture(GL_TEXTURE0);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, qtc);
	glClientActiveTexture(GL_TEXTURE1);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, 0, qtc);

	/* ADD combine on stage 1: (200+20, 100+50, 50+100) = (220, 150, 150) */
	glActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glActiveTexture(GL_TEXTURE1);
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD);
	glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_PREVIOUS);
	glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_TEXTURE);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	CHECK(near_rgb(pixel(16, 16), 220, 150, 150, 2), "2-unit ADD combine matches (%08x)", pixel(16, 16));

	/* Unit 1 enabled alone (unit 0 disabled) */
	glActiveTexture(GL_TEXTURE0);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE1);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	CHECK(near_rgb(pixel(16, 16), 20, 50, 100, 2), "unit 1 alone remapped (%08x)", pixel(16, 16));

	/* DOT3_RGBA bump test on unit 0: (0.5, 0.5, 1.0) . (0.5, 0.5, 1.0) -> 4*(0+0+0.25) = 1.0 */
	for (int i = 0; i < 16; i++) {
		img0[i * 4 + 0] = 128; img0[i * 4 + 1] = 128; img0[i * 4 + 2] = 255; img0[i * 4 + 3] = 255;
	}
	glActiveTexture(GL_TEXTURE1);
	glDisable(GL_TEXTURE_2D);
	glActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, img0);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_DOT3_RGBA);
	glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_TEXTURE);
	glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_PRIMARY_COLOR);
	glColor4f(0.5f, 0.5f, 1.f, 1.f);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	CHECK(near_rgb(pixel(16, 16), 255, 255, 255, 4), "DOT3_RGBA straight normal dot -> white (%08x)", pixel(16, 16));
	glDisable(GL_TEXTURE_2D);

	glClientActiveTexture(GL_TEXTURE1);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glClientActiveTexture(GL_TEXTURE0);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	glDeleteTextures(2, tex);
	teardown();

	/* Verify MBX TA words for dual texture (0x1000006f) and DOT3_RGBA combine */
	setenv("N72_HOST_MBX", "1", 1);
	setenv("N72_GLES_VGP", "1", 1);
	setup(0);
	glGenTextures(2, tex);
	for (int u = 0; u < 2; u++) {
		glActiveTexture(GL_TEXTURE0 + u);
		glBindTexture(GL_TEXTURE_2D, tex[u]);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, img0);
		glEnable(GL_TEXTURE_2D);
	}
	glActiveTexture(GL_TEXTURE0);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
	glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_DOT3_RGBA);
	glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_TEXTURE);
	glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_PRIMARY_COLOR);
	host_ta_log_count = 0;
	{
		static const GLfloat tri[] = { -0.5f, -0.5f, 0.5f, -0.5f, 0.f, 0.5f };
		glEnableClientState(GL_VERTEX_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, tri);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glDisableClientState(GL_VERTEX_ARRAY);
	}
	glFinish();
	{
		int hdr2 = find_word(0x100001efu, 0);
		if (hdr2 < 0)
			hdr2 = find_word(0x1000006fu, 0);
		CHECK(hdr2 >= 0, "MBX emits dual-texture state header (%d)", hdr2);
		if (hdr2 >= 0) {
			CHECK((host_ta_words[hdr2 + 1] & 0x10000u) != 0, "dual-texture ISP bit 16 set (%08x)", host_ta_words[hdr2 + 1]);
			CHECK((host_ta_words[hdr2 + 3] & 0x2000u) != 0, "DOT3 sets tex0 w1 bit 13 (%08x)", host_ta_words[hdr2 + 3]);
			CHECK((host_ta_words[hdr2 + 5] & 0x0610u) == 0x0610u, "DOT3_RGBA sets combine low15 0x0610 (%08x)", host_ta_words[hdr2 + 5]);
		}
	}
	glDeleteTextures(2, tex);
	teardown();
	unsetenv("N72_GLES_VGP");
	unsetenv("N72_HOST_MBX");
}

static void test_msaa(void)
{
	GLuint fb_ms, crb_ms, fb_res, crb_res;
	GLint s = -1, ms = -1;
	EGLint attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_SAMPLES, 4, EGL_NONE };
	EGLint pbat[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
	EGLConfig cfg;
	EGLContext c;
	EGLSurface surf_ms;
	EGLint nc = 0;
	uint8_t px[4];

	printf("hardware MSAA (APPLE_framebuffer_multisample & EGL_SAMPLES)\n");
	setup(0);
	glGetIntegerv(GL_MAX_SAMPLES_APPLE, &ms);
	CHECK(ms == 4, "GL_MAX_SAMPLES_APPLE == 4 (got %d)", ms);
	glGenFramebuffersOES(1, &fb_ms);
	glGenFramebuffersOES(1, &fb_res);
	glGenRenderbuffersOES(1, &crb_ms);
	glGenRenderbuffersOES(1, &crb_res);

	glBindRenderbufferOES(GL_RENDERBUFFER_OES, crb_ms);
	glRenderbufferStorageMultisampleAPPLE(GL_RENDERBUFFER_OES, 4, GL_RGBA8_OES, 16, 16);
	glGetRenderbufferParameterivOES(GL_RENDERBUFFER_OES, GL_RENDERBUFFER_SAMPLES_APPLE, &s);
	CHECK(s == 4, "renderbuffer samples == 4 (got %d)", s);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_ms);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, crb_ms);
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES, "4x MSAA FBO complete");

	glViewport(0, 0, 16, 16);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 16, 0, 16, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 0, 0, 1);
	/* 0.5-px tall bar covering bottom half of row y=8: 2 of 4 subpixels covered -> ~128 red */
	draw_quad(0.f, 8.f, 16.f, 8.5f, 0);

	glBindRenderbufferOES(GL_RENDERBUFFER_OES, crb_res);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, 16, 16);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_res);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, crb_res);
	glBindFramebufferOES(GL_READ_FRAMEBUFFER_APPLE, fb_ms);
	glBindFramebufferOES(GL_DRAW_FRAMEBUFFER_APPLE, fb_res);
	glResolveMultisampleFramebufferAPPLE();
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb_res);
	glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	CHECK(px[0] > 90 && px[0] < 170, "resolved subpixel edge is anti-aliased (~128, got %d)", px[0]);

	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glDeleteFramebuffersOES(1, &fb_ms);
	glDeleteFramebuffersOES(1, &fb_res);
	glDeleteRenderbuffersOES(1, &crb_ms);
	glDeleteRenderbuffersOES(1, &crb_res);

	CHECK(eglChooseConfig(dpy, attr, &cfg, 1, &nc) && nc >= 1, "EGL_SAMPLES=4 config found");
	surf_ms = eglCreatePbufferSurface(dpy, cfg, pbat);
	c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	eglMakeCurrent(dpy, surf_ms, surf_ms, c);
	glGetIntegerv(GL_SAMPLES, &s);
	CHECK(s == 4, "MSAA surface reports GL_SAMPLES == 4 (got %d)", s);
	glClearColor(0, 1, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	eglSwapBuffers(dpy, surf_ms);
	eglMakeCurrent(dpy, surf, surf, ctx);
	eglDestroySurface(dpy, surf_ms);
	eglDestroyContext(dpy, c);
	teardown();
}

static void test_egl_preserved(void)
{
	EGLint attr[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_NONE }, n = 0;
	struct n72_native_window nw = { .width = (uint32_t)W, .height = (uint32_t)H };
	EGLConfig cfg;
	EGLSurface win;
	EGLContext c;
	EGLint st = 0, sb = 0;

	printf("EGL_BUFFER_PRESERVED\n");
	setup(0);
	eglChooseConfig(dpy, attr, &cfg, 1, &n);
	eglGetConfigAttrib(dpy, cfg, EGL_SURFACE_TYPE, &st);
	CHECK((st & EGL_SWAP_BEHAVIOR_PRESERVED_BIT) != 0, "EGL_SURFACE_TYPE includes EGL_SWAP_BEHAVIOR_PRESERVED_BIT");
	win = eglCreateWindowSurface(dpy, cfg, &nw, NULL);
	c = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	eglMakeCurrent(dpy, win, win, c);
	eglQuerySurface(dpy, win, EGL_SWAP_BEHAVIOR, &sb);
	CHECK(sb == EGL_BUFFER_DESTROYED, "default EGL_SWAP_BEHAVIOR is EGL_BUFFER_DESTROYED");
	CHECK(eglSurfaceAttrib(dpy, win, EGL_SWAP_BEHAVIOR, EGL_BUFFER_PRESERVED), "eglSurfaceAttrib EGL_BUFFER_PRESERVED ok");
	eglQuerySurface(dpy, win, EGL_SWAP_BEHAVIOR, &sb);
	CHECK(sb == EGL_BUFFER_PRESERVED, "EGL_SWAP_BEHAVIOR now EGL_BUFFER_PRESERVED");

	ortho_pixels();
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 0, 0, 1);
	draw_quad(0, 0, W / 2.f, (float)H, 0);
	eglSwapBuffers(dpy, win);

	glColor4f(0, 1, 0, 1);
	draw_quad(W / 2.f, 0, (float)W, (float)H, 0);
	CHECK(near_rgb(pixel(8, 8), 255, 0, 0, 1), "left half preserved across swap (%08x)", pixel(8, 8));
	CHECK(near_rgb(pixel(W - 8, 8), 0, 255, 0, 1), "right half drawn on new backbuffer (%08x)", pixel(W - 8, 8));

	eglMakeCurrent(dpy, surf, surf, ctx);
	eglDestroySurface(dpy, win);
	eglDestroyContext(dpy, c);
	teardown();
}

struct mt_arg {
	EGLConfig cfg;
	EGLContext shared;
	GLuint tex;
	int idx;
	int ok;
};

static void *mt_worker(void *arg)
{
	struct mt_arg *m = arg;
	EGLint pattr[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
	EGLSurface s = eglCreatePbufferSurface(dpy, m->cfg, pattr);
	EGLContext c = eglCreateContext(dpy, m->cfg, m->shared, NULL);
	uint8_t px[4];
	int iter;

	m->ok = 0;
	if (!s || !c)
		return NULL;
	if (eglMakeCurrent(dpy, s, s, m->shared) || eglGetError() != EGL_BAD_ACCESS)
		return NULL;
	if (!eglMakeCurrent(dpy, s, s, c))
		return NULL;
	glViewport(0, 0, 16, 16);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 16, 0, 16, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glBindTexture(GL_TEXTURE_2D, m->tex);
	glEnable(GL_TEXTURE_2D);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	for (iter = 0; iter < 15; iter++) {
		static const GLfloat q[] = { 0, 0, 16, 0, 16, 16, 0, 16 };
		static const GLfloat tc[] = { 0, 0, 1, 0, 1, 1, 0, 1 };

		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glVertexPointer(2, GL_FLOAT, 0, q);
		glTexCoordPointer(2, GL_FLOAT, 0, tc);
		glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glDisableClientState(GL_VERTEX_ARRAY);
		glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		if (px[0] != 25 || px[1] != 210 || px[2] != 90)
			goto out;
	}
	m->ok = 1;
out:
	eglReleaseThread();
	eglDestroySurface(dpy, s);
	eglDestroyContext(dpy, c);
	return NULL;
}

static void test_multithread(void)
{
	EGLint attr[] = { EGL_RED_SIZE, 8, EGL_NONE }, n = 0;
	EGLConfig cfg;
	GLuint tex;
	uint8_t img[8 * 8 * 4];
	struct mt_arg a[2];
	pthread_t th[2];

	printf("multi-threaded contexts\n");
	setup(0);
	eglChooseConfig(dpy, attr, &cfg, 1, &n);
	for (int i = 0; i < 64; i++) {
		img[i * 4 + 0] = 25; img[i * 4 + 1] = 210; img[i * 4 + 2] = 90; img[i * 4 + 3] = 255;
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	glFinish();

	for (int k = 0; k < 2; k++) {
		a[k].cfg = cfg; a[k].shared = ctx; a[k].tex = tex; a[k].idx = k; a[k].ok = 0;
		pthread_create(&th[k], NULL, mt_worker, &a[k]);
	}
	pthread_join(th[0], NULL);
	pthread_join(th[1], NULL);
	CHECK(a[0].ok && a[1].ok, "two threads rendered concurrently with shared texture (%d %d)", a[0].ok, a[1].ok);
	glDeleteTextures(1, &tex);
	teardown();
}

static void test_rotated_window_backed(void)
{
	const int pw = 48, ph = 64;	/* physical portrait surface; app uses logical 64x48 */
	const int lw = 64, lh = 48;
	const EGLint pattr[] = { EGL_WIDTH, pw, EGL_HEIGHT, ph, EGL_NONE };
	const EGLint cattr[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_NONE };
	EGLConfig cfg;
	EGLint nc = 0;
	GLuint fb, rb, drb, tex;
	GLint rw, rh;
	static const uint32_t tex_px[4] = {
		0xff0000ffu, 0xff00ff00u,	/* row 0 (y=0): red, green */
		0xffff0000u, 0xffffffffu,	/* row 1 (y=1): blue, white */
	};
	GLboolean b1 = 0x55, guard[4] = { 0x55, 0x55, 0x55, 0x55 };

	printf("rotated window-backed + clip plane query\n");
	setup(0);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglChooseConfig(dpy, cattr, &cfg, 1, &nc);
	eglDestroySurface(dpy, surf);
	surf = eglCreatePbufferSurface(dpy, cfg, pattr);
	eglMakeCurrent(dpy, surf, surf, ctx);

	/* GL_CLIP_PLANE0 query returns 1 boolean, never overflowing caller buffer */
	glEnable(GL_CLIP_PLANE0);
	glGetBooleanv(GL_CLIP_PLANE0, &b1);
	CHECK(b1 == GL_TRUE, "GL_CLIP_PLANE0 enabled query returns GL_TRUE");
	glDisable(GL_CLIP_PLANE0);
	glGetBooleanv(GL_CLIP_PLANE0, guard);
	CHECK(guard[0] == GL_FALSE && guard[1] == 0x55 && guard[2] == 0x55 && guard[3] == 0x55,
	      "glGetBooleanv(GL_CLIP_PLANE0) writes only 1 byte (%02x %02x)", guard[0], guard[1]);

	glGenFramebuffersOES(1, &fb);
	glGenRenderbuffersOES(1, &rb);
	glGenRenderbuffersOES(1, &drb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_RGBA8_OES, lw, lh);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_RENDERBUFFER_OES, rb);
	glBindRenderbufferOES(GL_RENDERBUFFER_OES, drb);
	glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_DEPTH_COMPONENT16_OES, lw, lh);
	glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, drb);

	glRenderbufferWindowBackedRotatedN72(rb, 0);
	CHECK(glGetError() == GL_INVALID_OPERATION, "rot 0 rejected when win size != rb size");
	CHECK(glGetRenderbufferWindowBackedRotatedN72(rb) == -1 && glGetError() == GL_NO_ERROR,
	      "get window-backed rotation returns -1 before enable without setting GL error");
	glRenderbufferWindowBackedRotatedN72(rb, 1);	/* 90 CW: win 48x64 matches rb 64x48 */
	CHECK(glGetError() == GL_NO_ERROR, "rotated 90 CW enabled");
	CHECK(glGetRenderbufferWindowBackedRotatedN72(rb) == 1 && glGetError() == GL_NO_ERROR,
	      "get window-backed rotation returns 1 when enabled");
	CHECK(glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES, "rotated FBO complete");

	/* Logical viewport 64x48: draw logical top-left quadrant red via ortho */
	glViewport(0, 0, lw, lh);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0.f, (float)lw, 0.f, (float)lh, -1.f, 1.f);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(1, 0, 0, 1);
	draw_quad(0, lh - 8, 8, lh, 0);	/* logical GL top-left */
	CHECK(near_rgb(pixel(4, lh - 4), 255, 0, 0, 1), "logical top-left red via rotated ReadPixels %08x", pixel(4, lh - 4));

	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	/* On physical 48x64 (y up in read_target): logical top-left (lx=4, ly=lh-4) -> px=lh-4=44, py_down=4 -> py_up=ph-1-4=59 */
	CHECK(near_rgb(pixel(lh - 4, ph - 5), 255, 0, 0, 1), "surface rotated 90 CW at expected physical pixel %08x", pixel(lh - 4, ph - 5));

	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex_px);
	{
		static const GLint crop[4] = { 0, 0, 2, 2 };
		glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_CROP_RECT_OES, crop);
	}
	glEnable(GL_TEXTURE_2D);
	glColor4f(1, 1, 1, 1);
	glDrawTexfOES(0.f, 0.f, 0.f, 8.f, 8.f);	/* logical bottom-left: (0,0) -> (u=0, v=0) red texel */
	CHECK(near_rgb(pixel(1, 1), 255, 0, 0, 1), "DrawTex rotated 90 CW texel %08x", pixel(1, 1));
	glDisable(GL_TEXTURE_2D);

	glGetRenderbufferParameterivOES(GL_RENDERBUFFER_OES, GL_RENDERBUFFER_WIDTH_OES, &rw);
	glGetRenderbufferParameterivOES(GL_RENDERBUFFER_OES, GL_RENDERBUFFER_HEIGHT_OES, &rh);
	CHECK(rw == lw && rh == lh, "renderbuffer reports logical dims (%d %d)", rw, rh);

	glRenderbufferWindowBackedRotatedN72(rb, -1);
	CHECK(glGetRenderbufferWindowBackedRotatedN72(rb) == -1 &&
	      glGetRenderbufferWindowBackedRotatedN72(9999) == -1 && glGetError() == GL_NO_ERROR,
	      "get window-backed rotation returns -1 after disable and for unknown rb");
	glDeleteTextures(1, &tex);
	glDeleteFramebuffersOES(1, &fb);
	glDeleteRenderbuffersOES(1, &rb);
	glDeleteRenderbuffersOES(1, &drb);
	teardown();
}

static void test_stitched_strips(void)
{
	struct ta_scene s;
	/* Interleaved structs for contiguous (pos+tex) and non-contiguous (pos+nrm+tex+col) */
	struct { GLfloat p[3], t[2]; } v_pt[8] = {
		{ { -0.8f, -0.4f, 0 }, { 0, 0 } }, { { -0.4f, -0.4f, 0 }, { 1, 0 } },
		{ { -0.8f,  0.4f, 0 }, { 0, 1 } }, { { -0.4f,  0.4f, 0 }, { 1, 1 } },
		{ {  0.4f, -0.4f, 0 }, { 0, 0 } }, { {  0.8f, -0.4f, 0 }, { 1, 0 } },
		{ {  0.4f,  0.4f, 0 }, { 0, 1 } }, { {  0.8f,  0.4f, 0 }, { 1, 1 } },
	};
	struct { GLfloat p[3], n[3], t[2]; GLubyte c[4]; } v_pntc[6] = {
		{ { -0.5f, -0.5f, 0 }, { 0, 0, 1 }, { 0, 0 }, { 255, 0, 0, 255 } },
		{ {  0.0f, -0.5f, 0 }, { 0, 0, 1 }, { 1, 0 }, { 0, 255, 0, 255 } },
		{ { -0.5f,  0.5f, 0 }, { 0, 0, 1 }, { 0, 1 }, { 0, 0, 255, 255 } },
		{ {  0.5f, -0.5f, 0 }, { 0, 0, 1 }, { 0, 0 }, { 255, 255, 0, 255 } },
		{ {  0.5f,  0.5f, 0 }, { 0, 0, 1 }, { 1, 1 }, { 0, 255, 255, 255 } },
		{ {  0.0f,  0.5f, 0 }, { 0, 0, 1 }, { 1, 0 }, { 255, 0, 255, 255 } },
	};
	/* 1: even-length sub-strip + stitch (10 -> 8 verts) */
	static const GLushort idx_even[] = { 0, 1, 2, 3,  3, 4,  4, 5, 6, 7 };
	/* 2: odd-length sub-strip + stitch, next starts at k=5 (8 -> 7 verts) */
	static const GLushort idx_odd[] = { 0, 1, 2,  2, 3,  3, 4, 5 };
	/* 3: leading odd + trailing degenerates (8 -> 5 verts, preserves odd winding) */
	static const GLushort idx_pad[] = { 0, 0, 1, 2, 3, 3, 4, 4 };
	/* 4: all degenerate (6 -> 0 prims) */
	static const GLushort idx_degen[] = { 0, 0, 1, 1, 2, 2 };
	/* 5: short strips (n < 6 passes unsplit) and consecutive restarts */
	static const GLushort idx_short[] = { 0, 1, 2, 3 };
	static const GLushort idx_multi[] = { 0, 1, 2, 3,  3, 3, 4, 4,  4, 5, 6, 7 };
	GLfloat light_col[4] = { 1, 1, 1, 1 };

	printf("stitched GL_TRIANGLE_STRIP and interleaved vertex paths\n");
	setenv("N72_HOST_MBX", "1", 1);
	setenv("N72_GLES_VGP", "1", 1);
	setup(1);
	vgp_camera();
	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(v_pt[0]), v_pt[0].p);
	glTexCoordPointer(2, GL_FLOAT, sizeof(v_pt[0]), v_pt[0].t);

	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	glDrawElements(GL_TRIANGLE_STRIP, 10, GL_UNSIGNED_SHORT, idx_even);
	glFinish();
	ta_walk(&s);
	CHECK(!s.parse_error && s.vgp_prims == 1 && s.vgp_verts == 8 && s.nv == 12 && s.bad == 0 &&
	      s.v[0].x < s.v[1].x && s.v[6].x > s.v[1].x,
	      "even stitch strip split + vertex order (err %d prims %d verts %d nv %d)",
	      s.parse_error, s.vgp_prims, s.vgp_verts, s.nv);

	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	glDrawElements(GL_TRIANGLE_STRIP, 8, GL_UNSIGNED_SHORT, idx_odd);
	glFinish();
	ta_walk(&s);
	/* First tri (0,1,2) in v[0..2]; restart emits (3,3,4,5) -> dummy (3,3,4) in v[3..5] + odd-parity (4,3,5) in v[6..8] */
	CHECK(!s.parse_error && s.vgp_prims == 1 && s.vgp_verts == 7 && s.nv == 9 && s.bad == 0 &&
	      s.v[0].x < s.v[1].x && s.v[6].x > s.v[7].x && fabsf(s.v[6].x - s.v[7].x) > 10.f,
	      "odd stitch strip split preserves winding (err %d prims %d verts %d nv %d)",
	      s.parse_error, s.vgp_prims, s.vgp_verts, s.nv);

	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	glDrawElements(GL_TRIANGLE_STRIP, 8, GL_UNSIGNED_SHORT, idx_pad);
	glFinish();
	ta_walk(&s);
	/* Trimmed to (0,0,1,2,3): dummy (0,0,1) in v[0..2], then odd-parity (1,0,2) in v[3..5] + even (1,2,3) in v[6..8] */
	CHECK(!s.parse_error && s.vgp_prims == 1 && s.vgp_verts == 5 && s.nv == 9 && s.bad == 0 &&
	      s.v[3].x > s.v[4].x && s.v[6].x > s.v[7].x,
	      "leading/trailing degenerate trimmed + winding (err %d prims %d verts %d nv %d)",
	      s.parse_error, s.vgp_prims, s.vgp_verts, s.nv);

	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	glDrawElements(GL_TRIANGLE_STRIP, 6, GL_UNSIGNED_SHORT, idx_degen);
	glFinish();
	ta_walk(&s);
	CHECK(!s.parse_error && s.vgp_prims == 0 && s.nv == 0 && s.bad == 0,
	      "all-degenerate strip omitted cleanly (err %d prims %d nv %d)", s.parse_error, s.vgp_prims, s.nv);

	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_SHORT, idx_short);
	glDrawElements(GL_TRIANGLE_STRIP, 12, GL_UNSIGNED_SHORT, idx_multi);
	glFinish();
	ta_walk(&s);
	CHECK(!s.parse_error && s.vgp_prims == 2 && s.vgp_verts == 12 && s.nv == 18 && s.bad == 0,
	      "short unsplit + consecutive restarts (err %d prims %d verts %d nv %d)",
	      s.parse_error, s.vgp_prims, s.vgp_verts, s.nv);

	/* non-contiguous interleaved V3F+N3F+T2F+C4UB */
	glEnable(GL_LIGHTING);
	glEnable(GL_LIGHT0);
	glLightfv(GL_LIGHT0, GL_DIFFUSE, light_col);
	glEnable(GL_COLOR_MATERIAL);
	glEnableClientState(GL_NORMAL_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(v_pntc[0]), v_pntc[0].p);
	glNormalPointer(GL_FLOAT, sizeof(v_pntc[0]), v_pntc[0].n);
	glTexCoordPointer(2, GL_FLOAT, sizeof(v_pntc[0]), v_pntc[0].t);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(v_pntc[0]), v_pntc[0].c);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	host_ta_log_count = 0;
	glDrawElements(GL_TRIANGLE_STRIP, 6, GL_UNSIGNED_SHORT, idx_even);
	glFinish();
	ta_walk(&s);
	CHECK(!s.parse_error && s.vgp_prims == 1 && s.vgp_verts == 4 && s.bad == 0,
	      "non-contiguous V3F+N3F+T2F+C4UB strip valid (err %d prims %d verts %d)",
	      s.parse_error, s.vgp_prims, s.vgp_verts);

	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	teardown();
	unsetenv("N72_GLES_VGP");
	unsetenv("N72_HOST_MBX");
}

static void test_color_mask_and_logic_op(void)
{
	uint32_t p;

	printf("partial glColorMask & glLogicOp (SW + MBX stream)\n");
	setup(1);
	glViewport(0, 0, W, H);
	ortho_pixels();

	/* Software partial glColorMask: untextured draw + masked clear + textured draw */
	glClearColor(10.f / 255.f, 20.f / 255.f, 30.f / 255.f, 40.f / 255.f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
	glColor4f(200.f / 255.f, 210.f / 255.f, 220.f / 255.f, 230.f / 255.f);
	draw_quad(0, 0, W, H, 0);
	p = pixel(8, 8);
	CHECK((p & 0xffu) == 200 && (p >> 8 & 0xffu) == 20 && (p >> 16 & 0xffu) == 220 && (p >> 24 & 0xffu) == 40,
	      "SW partial glColorMask untextured preserves G/A (%08x)", p);

	glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
	glClearColor(110.f / 255.f, 120.f / 255.f, 130.f / 255.f, 140.f / 255.f);
	glClear(GL_COLOR_BUFFER_BIT);
	p = pixel(8, 8);
	CHECK((p & 0xffu) == 200 && (p >> 8 & 0xffu) == 120 && (p >> 16 & 0xffu) == 220 && (p >> 24 & 0xffu) == 140,
	      "SW masked glClear preserves R/B (%08x)", p);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

	/* Software glLogicOp overrides GL_BLEND */
	glClearColor(0xaa / 255.f, 0x55 / 255.f, 0xf0 / 255.f, 1.f);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_BLEND);
	glBlendFunc(GL_ZERO, GL_ZERO);
	glEnable(GL_COLOR_LOGIC_OP);
	glLogicOp(GL_XOR);
	glColor4f(0xcc / 255.f, 0x33 / 255.f, 0x0f / 255.f, 0.f);
	draw_quad(0, 0, W, H, 0);
	p = pixel(8, 8);
	CHECK((p & 0xffu) == (0xaa ^ 0xcc) && (p >> 8 & 0xffu) == (0x55 ^ 0x33) && (p >> 16 & 0xffu) == (0xf0 ^ 0x0f),
	      "SW GL_XOR overrides GL_BLEND (%08x)", p);
	glLogicOp(GL_INVERT);
	draw_quad(0, 0, W, H, 0);
	p = pixel(8, 8);
	CHECK((p & 0xffu) == ((~(0xaa ^ 0xcc)) & 0xff) && (p >> 8 & 0xffu) == ((~(0x55 ^ 0x33)) & 0xff) &&
	      (p >> 16 & 0xffu) == ((~(0xf0 ^ 0x0f)) & 0xff),
	      "SW GL_INVERT (%08x)", p);
	glDisable(GL_COLOR_LOGIC_OP);
	glDisable(GL_BLEND);
	glLogicOp(GL_COPY);
	teardown();

	/* MBX TA stream encodings */
	{
		GLuint t0, t1;
		unsigned char px[8 * 8 * 4];
		uint32_t i, isp_clr = 0, w0_clr = 0, w2_clr = 0;
		uint32_t isp_u = 0, w0_u = 0, w2_u = 0;
		uint32_t isp_at = 0, w0_at = 0;
		uint32_t w0_t0 = 0, w0_t1 = 0, isp_xor = 0, isp_noop = 0, isp_copy = 0;

		memset(px, 0xff, sizeof(px));
		setenv("N72_HOST_MBX", "1", 1);
		setup(1);
		glViewport(0, 0, W, H);
		ortho_pixels();

		/* masked glClear */
		host_ta_log_count = 0;
		glColorMask(GL_TRUE, GL_FALSE, GL_FALSE, GL_FALSE);
		glClearColor(0.2f, 0.4f, 0.6f, 0.8f);
		glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++) {
			if (host_ta_log[i] == 0x10000067u) {
				isp_clr = host_ta_log[i + 1];
				w0_clr = host_ta_log[i + 3];
				w2_clr = host_ta_log[i + 5];
				break;
			}
		}
		CHECK(isp_clr == 0x22224e80u && w0_clr == (0xa0015600u | 0x160u) && w2_clr == 0x86086610u,
		      "MBX masked glClear punch-through dummy tex (isp=%08x w0=%08x w2=%08x)", isp_clr, w0_clr, w2_clr);

		/* untextured partial glColorMask (R+B on, G+A off -> mask bits 0x140) */
		glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
		host_ta_log_count = 0;
		glColor4f(1, 0, 1, 1);
		draw_quad(0, 0, W, H, 0);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++) {
			if (host_ta_log[i] == 0x10000067u) {
				isp_u = host_ta_log[i + 1];
				w0_u = host_ta_log[i + 3];
				w2_u = host_ta_log[i + 5];
				break;
			}
		}
		CHECK((isp_u & 0x6000u) == 0x2000u && w0_u == (0xa0015600u | 0x140u) && w2_u == 0x86086610u,
		      "MBX untextured partial glColorMask translucent dummy tex (isp=%08x w0=%08x)", isp_u, w0_u);

		/* untextured partial glColorMask + alpha test stays punch-through 0x4000 */
		glEnable(GL_ALPHA_TEST);
		glAlphaFunc(GL_GREATER, 0.5f);
		host_ta_log_count = 0;
		draw_quad(0, 0, W, H, 0);
		glFinish();
		for (i = 0; i + 6 < host_ta_log_count; i++) {
			if (host_ta_log[i] == 0x10000067u) {
				isp_at = host_ta_log[i + 1];
				w0_at = host_ta_log[i + 3];
				break;
			}
		}
		CHECK((isp_at & 0x6000u) == 0x4000u && w0_at == (0xa0015600u | 0x140u),
		      "MBX alpha-tested partial glColorMask stays punch-through (isp=%08x w0=%08x)", isp_at, w0_at);
		glDisable(GL_ALPHA_TEST);

		/* 2-unit textured partial glColorMask puts bits [8:5] on both units */
		glGenTextures(1, &t0);
		glGenTextures(1, &t1);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, t0);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		glEnable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, t1);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		glEnable(GL_TEXTURE_2D);
		host_ta_log_count = 0;
		draw_quad(0, 0, W, H, 0);
		glFinish();
		for (i = 0; i + 9 < host_ta_log_count; i++) {
			if ((host_ta_log[i] & ~0x180u) == 0x1000006fu) {
				w0_t0 = host_ta_log[i + 3];
				w0_t1 = host_ta_log[i + 6];
				break;
			}
		}
		CHECK((w0_t0 & 0x1e0u) == 0x140u && (w0_t1 & 0x1e0u) == 0x140u,
		      "MBX 2-unit textured partial glColorMask sets [8:5] on both units (%08x %08x)", w0_t0, w0_t1);
		glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);
		glDisable(GL_TEXTURE_2D);
		glDeleteTextures(1, &t0);
		glDeleteTextures(1, &t1);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

		/* glLogicOp encodings: XOR, NOOP, COPY */
		glEnable(GL_COLOR_LOGIC_OP);
		glLogicOp(GL_XOR);
		host_ta_log_count = 0;
		draw_quad(0, 0, W, H, 0);
		glFinish();
		for (i = 0; i + 4 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000063u) { isp_xor = host_ta_log[i + 1]; break; }
		glLogicOp(GL_NOOP);
		host_ta_log_count = 0;
		draw_quad(0, 0, W, H, 0);
		glFinish();
		for (i = 0; i + 4 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000063u) { isp_noop = host_ta_log[i + 1]; break; }
		glLogicOp(GL_COPY);
		host_ta_log_count = 0;
		draw_quad(0, 0, W, H, 0);
		glFinish();
		for (i = 0; i + 4 < host_ta_log_count; i++)
			if ((host_ta_log[i] & ~0x180u) == 0x10000063u) { isp_copy = host_ta_log[i + 1]; break; }
		CHECK((isp_xor & 0xfe006000u) == (0x40000000u | (6u << 26) | 0x2000u) &&
		      (isp_noop & 0xfe006100u) == (0x40000000u | (5u << 26) | 0x100u) &&
		      (isp_copy & 0xfe006000u) == (0x40000000u | (3u << 26)),
		      "MBX glLogicOp ISP words valid (xor=%08x noop=%08x copy=%08x)", isp_xor, isp_noop, isp_copy);
		glDisable(GL_COLOR_LOGIC_OP);
		teardown();
		unsetenv("N72_HOST_MBX");
	}
}

int main(void)
{
	test_pixmap();
	test_matrix();
	test_clear_and_triangle();
	test_depth();
	test_clipping();
	test_scissor_and_viewport();
	test_cull();
	test_lighting();
	test_names();
	test_texture();
	test_blend_alpha_fog();
	test_lines_points();
	test_vbo_elements();
	test_errors_and_gets();
	test_fbo();
	test_bgra();
	test_npot();
	test_two_contexts();
	test_streamed_texture();
	test_share_group();
	test_window_backed();
	test_gbm_surface();
	test_uploads_mbx();
	test_ta_stream();
	test_vgp();
	test_sprites();
	test_state_resend();
	test_pvrtc();
	/* VGP user clip plane, linear/exp2 fog, and native points */
	{
		static struct ta_scene vps;
		static const GLfloat tri[9] = { -0.5f, -0.5f, 0.f,  0.5f, -0.5f, 0.f,  0.f, 0.5f, 0.f };
		static const GLfloat pl[4] = { 1.f, 0.f, 0.f, 0.f };
		static const GLfloat fc[4] = { 0.25f, 0.5f, 0.75f, 1.f };

		setenv("N72_HOST_MBX", "1", 1);
		setenv("N72_GLES_VGP", "1", 1);
		setup(1);
		vgp_camera();
		glVertexPointer(3, GL_FLOAT, 0, tri);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		host_ta_log_count = 0;
		glEnable(GL_CLIP_PLANE0);
		glClipPlanef(GL_CLIP_PLANE0, pl);
		glEnable(GL_FOG);
		glFogf(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 1.f);
		glFogf(GL_FOG_END, 5.f);
		glFogfv(GL_FOG_COLOR, fc);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glDisable(GL_CLIP_PLANE0);
		glDisable(GL_FOG);
		glPointSize(5.f);
		glDrawArrays(GL_POINTS, 0, 3);
		glFinish();
		ta_walk(&vps);
		glDisableClientState(GL_VERTEX_ARRAY);
		teardown();
		unsetenv("N72_GLES_VGP");
		unsetenv("N72_HOST_MBX");
		CHECK(!vps.parse_error && vps.vgp_prims == 2 && vps.bad == 0 && vps.two_consts == 0,
		      "VGP clip plane + linear fog + points valid (err %d prims %d bad %d)",
		      vps.parse_error, vps.vgp_prims, vps.bad);
		CHECK(vps.last_hdr == 0xe8020000u && find_word(0xe8020000u, 0) >= 0,
		      "VGP native points header 0xe8020000 emitted (%#x)", vps.last_hdr);
	}

	test_stitched_strips();
	test_stencil();
	test_dst_alpha();
	test_paletted();
	test_draw_tex();
	test_two_sided_lighting();
	test_multitex_combine();
	test_msaa();
	test_egl_preserved();
	test_rotated_window_backed();
	test_multithread();
	test_color_mask_and_logic_op();
	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}
