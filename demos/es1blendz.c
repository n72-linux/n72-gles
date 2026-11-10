/* SPDX-License-Identifier: MIT */
/*
 * es1blendz: blending with a depth buffer. Clears colour to black and depth
 * to 1.0, draws an opaque red quad at depth 0.5 over the left half, then a
 * 50% green quad over the whole screen at depth Z with depth function F
 * (and depth writes on or off). Prints the left (over red) and right (over
 * black) pixels and what GL expects there.
 *
 *   es1blendz [-z 0.2] [-f less|lequal|always|greater|gequal|never|equal|notequal] [-m 0|1] [-o 0|1]
 *     -m  depth writes for the blended quad (default 0)
 *     -o  draw the opaque quad (default 1)
 *     -t  1: the blended quad is textured (white RGBA texture, modulated), 2: an A8 texture as text uses
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <n72egl.h>

static const struct { const char *name; GLenum f; } funcs[] = {
	{ "never", GL_NEVER }, { "less", GL_LESS }, { "equal", GL_EQUAL }, { "lequal", GL_LEQUAL },
	{ "greater", GL_GREATER }, { "notequal", GL_NOTEQUAL }, { "gequal", GL_GEQUAL }, { "always", GL_ALWAYS },
};

static int pass(GLenum f, float z, float stored)
{
	switch (f) {
	case GL_NEVER: return 0;
	case GL_LESS: return z < stored;
	case GL_EQUAL: return z == stored;
	case GL_LEQUAL: return z <= stored;
	case GL_GREATER: return z > stored;
	case GL_NOTEQUAL: return z != stored;
	case GL_GEQUAL: return z >= stored;
	default: return 1;
	}
}

static void quad(float x0, float y0, float x1, float y1, float zw)
{
	float z = zw * 2.f - 1.f;	/* window depth -> NDC (identity matrices) */
	const GLfloat v[] = { x0, y0, z, x1, y0, z, x1, y1, z, x0, y0, z, x1, y1, z, x0, y1, z };

	glVertexPointer(3, GL_FLOAT, 0, v);
	glDrawArrays(GL_TRIANGLES, 0, 6);
}

int main(int argc, char **argv)
{
	float zb = 0.2f;
	int mask = 0, opaque = 1, tex = 0, i, n, W, H, fi = 1;
	EGLint attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE };
	struct n72_native_window win = { 0, 0, 0 };
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface surf;
	unsigned char px[2][4];
	int exp[2][3];

	for (i = 1; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "-z")) zb = atof(argv[i + 1]);
		else if (!strcmp(argv[i], "-m")) mask = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-o")) opaque = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-t")) tex = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "-f")) {
			for (fi = 0; fi < 8 && strcmp(funcs[fi].name, argv[i + 1]); fi++)
				;
			if (fi == 8) {
				fprintf(stderr, "unknown function %s\n", argv[i + 1]);
				return 2;
			}
		}
	}
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, attribs, &cfg, 1, &n) || n < 1)
		return 1;
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)&win, NULL);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx))
		return 1;
	eglQuerySurface(dpy, surf, EGL_WIDTH, &W);
	eglQuerySurface(dpy, surf, EGL_HEIGHT, &H);

	glViewport(0, 0, W, H);
	glClearColor(0, 0, 0, 1);
	glClearDepthf(1.f);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LESS);
	glDepthMask(GL_TRUE);
	if (opaque) {
		glColor4f(1, 0, 0, 1);
		quad(-1, -1, 0, 1, 0.5f);
	}
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glDepthFunc(funcs[fi].f);
	glDepthMask(mask ? GL_TRUE : GL_FALSE);
	glColor4f(0, 1, 0, 0.5f);
	if (tex) {
		static const GLubyte rgba[8 * 8 * 4] = { [0 ... 255] = 0xff };
		static const GLubyte a8[8 * 8] = { [0 ... 63] = 0xff };
		static const GLfloat uv[] = { 0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1 };
		GLuint t;

		glGenTextures(1, &t);
		glBindTexture(GL_TEXTURE_2D, t);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		if (tex == 2)
			glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, 8, 8, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a8);
		else
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glEnable(GL_TEXTURE_2D);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, uv);
	}
	quad(-1, -1, 1, 1, zb);
	glFinish();
	glReadPixels(W / 4, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[0]);
	glReadPixels(3 * W / 4, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px[1]);

	for (i = 0; i < 2; i++) {
		int under_red = i == 0 && opaque;
		float stored = under_red ? 0.5f : 1.f;
		int r = under_red ? 255 : 0;

		if (pass(funcs[fi].f, zb, stored)) {
			exp[i][0] = r / 2;
			exp[i][1] = 127;
		} else {
			exp[i][0] = r;
			exp[i][1] = 0;
		}
		exp[i][2] = 0;
	}
	printf("func %s z %.2f mask %d opaque %d tex %d: left %3d %3d %3d (GL %3d %3d %3d)  right %3d %3d %3d (GL %3d %3d %3d)\n",
	       funcs[fi].name, zb, mask, opaque, tex,
	       px[0][0], px[0][1], px[0][2], exp[0][0], exp[0][1], exp[0][2],
	       px[1][0], px[1][1], px[1][2], exp[1][0], exp[1][1], exp[1][2]);
	eglTerminate(dpy);
	return 0;
}
