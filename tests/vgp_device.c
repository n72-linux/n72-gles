/* SPDX-License-Identifier: MIT */
/*
 * n72-gles on the device: hardware transform & lighting (default on)
 * against the CPU path, offscreen (EGL pbuffer, nothing shown).
 *
 * Every scene is rendered by two contexts, one with the CPU transforming,
 * lighting and clipping (screen-space vertices for the passthrough
 * program), one with the MBX's vertex processor doing it; the two pictures
 * are read back and compared, and both paths are timed: CPU time inside the
 * draw calls, tile accelerator time (which includes the vertex processor)
 * and render time, from the driver.
 *
 *   vgp_device [-n frames] [-R rings] [-S segments] [-x copies] [-s scene] [-o prefix] [-W w] [-H h]
 *     -x  draw the mesh that many times per frame (separate objects, own matrices)
 *     -o  write prefix_<scene>_cpu.raw / _vgp.raw (BGRA rows, top first)
 *
 * Exit status: scenes whose pictures differ by more than the tolerance.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <GLES/gl.h>
#include "gl_context.h"

static int W = 320, H = 480, rings = 16, segs = 24, copies = 1, frames = 8;

struct vert { GLfloat p[3]; GLfloat n[3]; GLubyte c[4]; GLfloat t[2]; };
static struct vert *verts;
static GLushort *idx, *strip;
static int nverts, nidx, nstrip;

static double now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void make_sphere(void)
{
	int r, s, k = 0;

	nverts = (rings + 1) * (segs + 1);
	verts = malloc((size_t)nverts * sizeof(*verts));
	nidx = rings * segs * 6;
	idx = malloc((size_t)nidx * 2);
	for (r = 0; r <= rings; r++)
		for (s = 0; s <= segs; s++) {
			float th = (float)M_PI * r / rings, ph = 2 * (float)M_PI * s / segs;
			struct vert *v = &verts[r * (segs + 1) + s];

			v->n[0] = sinf(th) * cosf(ph); v->n[1] = cosf(th); v->n[2] = sinf(th) * sinf(ph);
			memcpy(v->p, v->n, sizeof(v->p));
			v->c[0] = (GLubyte)(64 + 191 * r / rings); v->c[1] = (GLubyte)(255 - 200 * s / segs);
			v->c[2] = (GLubyte)(128 + 64 * ((r ^ s) & 1)); v->c[3] = 255;
			v->t[0] = 2.f * s / segs; v->t[1] = (float)r / rings;
		}
	for (r = 0; r < rings; r++)
		for (s = 0; s < segs; s++) {
			int a = r * (segs + 1) + s, b = a + segs + 1;

			/* counter-clockwise seen from outside */
			idx[k++] = (GLushort)a; idx[k++] = (GLushort)(a + 1); idx[k++] = (GLushort)b;
			idx[k++] = (GLushort)(a + 1); idx[k++] = (GLushort)(b + 1); idx[k++] = (GLushort)b;
		}
	/* every ring as a strip (front faces outside, like the list) */
	nstrip = 2 * (segs + 1);
	strip = malloc((size_t)nstrip * 2 * rings);
	for (r = 0; r < rings; r++)
		for (s = 0; s <= segs; s++) {
			strip[r * nstrip + 2 * s] = (GLushort)((r + 1) * (segs + 1) + s);
			strip[r * nstrip + 2 * s + 1] = (GLushort)(r * (segs + 1) + s);
		}
}

static GLuint make_texture(void)
{
	static uint8_t img[64 * 64 * 4];
	GLuint tex;
	int x, y;

	for (y = 0; y < 64; y++)
		for (x = 0; x < 64; x++) {
			uint8_t *p = &img[(y * 64 + x) * 4];
			int chk = ((x >> 3) ^ (y >> 3)) & 1;

			p[0] = chk ? 255 : 90; p[1] = (uint8_t)(120 + 2 * x); p[2] = (uint8_t)(255 - 3 * y); p[3] = 255;
		}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	return tex;
}

/* ------------------------------------------------------------- scenes */

static void camera(float dist)
{
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustumf(-0.5f, 0.5f, -0.75f, 0.75f, 1.f, 10.f);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glTranslatef(0, 0, -dist);
	glRotatef(35, 1, 0.3f, 0.2f);
	glEnable(GL_DEPTH_TEST);
	glEnable(GL_CULL_FACE);
	glEnableClientState(GL_VERTEX_ARRAY);
	glVertexPointer(3, GL_FLOAT, sizeof(struct vert), verts[0].p);
}

static void light0(void)
{
	static const GLfloat dir[] = { 0.48f, 0.64f, 0.6f, 0 }, amb[] = { 0.10f, 0.10f, 0.15f, 1 }, dif[] = { 1.0f, 0.9f, 0.8f, 1 };
	static const GLfloat mamb[] = { 0.5f, 0.5f, 0.5f, 1 }, mdif[] = { 0.8f, 0.7f, 0.6f, 1 }, memi[] = { 0.05f, 0, 0, 1 };

	glEnable(GL_LIGHTING);
	glEnable(GL_LIGHT0);
	glPushMatrix();
	glLoadIdentity();
	glLightfv(GL_LIGHT0, GL_POSITION, dir);
	glPopMatrix();
	glLightfv(GL_LIGHT0, GL_AMBIENT, amb);
	glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
	glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, mamb);
	glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, mdif);
	glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, memi);
	glEnableClientState(GL_NORMAL_ARRAY);
	glNormalPointer(GL_FLOAT, sizeof(struct vert), verts[0].n);
}

static void colors(void)
{
	glEnableClientState(GL_COLOR_ARRAY);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(struct vert), verts[0].c);
}

static void texture(void)
{
	make_texture();
	glEnable(GL_TEXTURE_2D);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, sizeof(struct vert), verts[0].t);
}

static void su_unlit(void) { camera(3.2f); colors(); }
static void su_lit(void) { camera(3.2f); light0(); }
static void su_lit_tex(void) { camera(3.2f); light0(); texture(); }
static void su_tex(void) { camera(3.2f); texture(); glColor4f(1, 1, 1, 1); }
static void su_full(void)
{
	static const GLfloat dir[] = { -0.6f, 0.2f, 0.5f, 0 }, dif[] = { 0.2f, 0.3f, 0.5f, 1 }, spec[] = { 0.9f, 0.9f, 0.6f, 1 };
	static const GLfloat mspec[] = { 0.8f, 0.7f, 0.9f, 1 };

	camera(3.2f);
	glScalef(1.2f, 0.9f, 1.1f);
	light0();
	glEnable(GL_LIGHT1);
	glPushMatrix();
	glLoadIdentity();
	glLightfv(GL_LIGHT1, GL_POSITION, dir);
	glPopMatrix();
	glLightfv(GL_LIGHT1, GL_DIFFUSE, dif);
	glLightfv(GL_LIGHT1, GL_SPECULAR, spec);
	glLightfv(GL_LIGHT0, GL_SPECULAR, spec);
	glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, mspec);
	glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 20.f);
	glEnable(GL_NORMALIZE);
	glEnable(GL_COLOR_MATERIAL);
	colors();
	texture();
}
/* the camera inside the mesh's reach: triangles through the near plane and off every edge of the target */
static void su_clip(void) { camera(1.25f); glDisable(GL_CULL_FACE); colors(); }
static void su_clip_lit(void) { camera(1.6f); glScalef(1.4f, 1.4f, 1.f); glDisable(GL_CULL_FACE); light0(); glEnable(GL_NORMALIZE); }
static void su_front_cull(void) { camera(3.2f); glCullFace(GL_FRONT); colors(); }
static void su_strip_fan(void) { camera(3.2f); glDisable(GL_CULL_FACE); colors(); }

static void draw_mesh(void)
{
	int k;

	for (k = 0; k < copies; k++) {
		if (k) {
			glPushMatrix();
			glTranslatef(0.03f * k, 0.02f * k, -0.02f * k);
		}
		glDrawElements(GL_TRIANGLES, nidx, GL_UNSIGNED_SHORT, idx);
		if (k)
			glPopMatrix();
	}
}

/* the sphere as one strip per ring, culled by the hardware: odd strip triangles must count as turned */
static void draw_rings(void)
{
	int r;

	for (r = 0; r < rings; r++)
		glDrawElements(GL_TRIANGLE_STRIP, nstrip, GL_UNSIGNED_SHORT, strip + r * nstrip);
}

/* draws the vertex processor cannot take between ones it can: the state has to switch back and forth */
static void draw_mixed(void)
{
	static const GLfloat fc[] = { 0.5f, 0.5f, 0.5f, 1 };

	glDrawElements(GL_TRIANGLES, nidx, GL_UNSIGNED_SHORT, idx);		/* VGP, unlit */
	glPushMatrix();
	glTranslatef(0.9f, 0.9f, -0.5f);
	glScalef(0.5f, 0.5f, 0.5f);
	glDrawArrays(GL_LINE_STRIP, 0, nverts);					/* CPU: lines */
	glTranslatef(-3.6f, 0, 0);
	glEnable(GL_FOG);
	glFogfv(GL_FOG_COLOR, fc);
	glFogf(GL_FOG_MODE, GL_LINEAR);
	glFogf(GL_FOG_START, 2.f);
	glFogf(GL_FOG_END, 5.f);
	glDrawElements(GL_TRIANGLES, nidx, GL_UNSIGNED_SHORT, idx);		/* CPU: fog */
	glDisable(GL_FOG);
	glTranslatef(0, -3.6f, 0);
	glDisableClientState(GL_COLOR_ARRAY);
	light0();
	glDrawElements(GL_TRIANGLES, nidx, GL_UNSIGNED_SHORT, idx);		/* VGP, lit: another program */
	glDisable(GL_LIGHTING);
	glTranslatef(3.6f, 0, 0);
	colors();
	glDrawArrays(GL_TRIANGLE_STRIP, 0, nverts);				/* VGP, unlit again */
	glPopMatrix();
}

static void draw_strip_fan(void)
{
	glDrawElements(GL_TRIANGLE_STRIP, nstrip, GL_UNSIGNED_SHORT, strip + (rings / 2) * nstrip);
	/* the cap around the pole as a fan: pole vertex, then the first ring */
	glDrawArrays(GL_TRIANGLE_FAN, segs, segs + 2);
	/* and a non-indexed strip zig-zagging nowhere useful but deterministic */
	glDrawArrays(GL_TRIANGLE_STRIP, (rings / 3) * (segs + 1), segs + 1);
}

/*
 * Six kinds of draw, the first two alternating: each kind's program sits in
 * a section of its own (four of them), the fifth starts the sections over.
 */
static void draw_kinds(void)
{
	static const struct { float x, y; } at[] = {
		{ -0.9f, 1.3f }, { 0.9f, 1.3f }, { -0.9f, 0.45f }, { 0.9f, 0.45f },
		{ -0.9f, -0.4f }, { 0.9f, -0.4f }, { -0.9f, -1.25f }, { 0.9f, -1.25f },
	};
	int i;

	for (i = 0; i < 8; i++) {
		glPushMatrix();
		glTranslatef(at[i].x, at[i].y, 0);
		glScalef(0.4f, 0.4f, 0.4f);
		glDisable(GL_LIGHTING);
		glDisable(GL_NORMALIZE);
		glDisable(GL_TEXTURE_2D);
		glDisableClientState(GL_COLOR_ARRAY);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		glColor4f(0.3f, 0.8f, 0.5f, 1);
		switch (i) {
		case 0: case 2: colors(); break;		/* colour array */
		case 1: case 3: case 7: break;			/* constant colour (7: loaded again after the wrap) */
		case 4: light0(); break;			/* one light */
		case 5: light0(); glEnable(GL_NORMALIZE); break;
		case 6: texture(); glColor4f(1, 1, 1, 1); break;	/* no section left: they start over */
		}
		glDrawElements(GL_TRIANGLES, nidx, GL_UNSIGNED_SHORT, idx);
		glPopMatrix();
	}
}

/* a viewport inside the target, the sphere larger than it: clipped by the scissor mask on the VGP path */
/*
 * The sphere as games send a model: a plain triangle list without indices,
 * the triangles in no particular order (every vertex repeated in each
 * triangle that uses it). The VGP path sends it as long strips from an
 * order it keeps per mesh (be_mbx.c tl_mesh_get); the picture must be the
 * CPU path's. Drawn twice: the second draw uses the kept order.
 */
static struct vert *mverts;

static void draw_model(void)
{
	int k;

	if (!mverts) {
		int ntri = nidx / 3, i, *order = malloc((size_t)ntri * sizeof(int));
		unsigned seed = 99;

		mverts = malloc((size_t)nidx * sizeof(*mverts));
		for (i = 0; i < ntri; i++)
			order[i] = i;
		for (i = ntri - 1; i > 0; i--) {
			int j, t;

			seed = seed * 1664525u + 1013904223u;
			j = (int)((seed >> 8) % (unsigned)(i + 1));
			t = order[i]; order[i] = order[j]; order[j] = t;
		}
		for (i = 0; i < ntri; i++)
			for (k = 0; k < 3; k++)
				mverts[i * 3 + k] = verts[idx[order[i] * 3 + k]];
		free(order);
	}
	glVertexPointer(3, GL_FLOAT, sizeof(struct vert), mverts[0].p);
	glNormalPointer(GL_FLOAT, sizeof(struct vert), mverts[0].n);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(struct vert), mverts[0].c);
	glTexCoordPointer(2, GL_FLOAT, sizeof(struct vert), mverts[0].t);
	for (k = 0; k < 2; k++) {
		if (k) {
			glPushMatrix();
			glTranslatef(0.4f, 0.3f, -0.5f);
		}
		glDrawArrays(GL_TRIANGLES, 0, nidx);
		if (k)
			glPopMatrix();
	}
	glVertexPointer(3, GL_FLOAT, sizeof(struct vert), verts[0].p);
	glNormalPointer(GL_FLOAT, sizeof(struct vert), verts[0].n);
	glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(struct vert), verts[0].c);
	glTexCoordPointer(2, GL_FLOAT, sizeof(struct vert), verts[0].t);
}

static void su_viewport(void)
{
	camera(3.2f);
	colors();
	glViewport(W / 4, H / 5, W / 2, H / 2);
	glScalef(1.7f, 1.7f, 1.7f);
}

static const struct scene {
	const char *name;
	void (*setup)(void);
	void (*draw)(void);
	int tol_big;		/* pixels allowed to differ by more than 8/255 (edges: the two paths round differently) */
} scenes[] = {
	{ "unlit", su_unlit, draw_mesh, 600 },
	{ "lit", su_lit, draw_mesh, 600 },
	{ "tex", su_tex, draw_mesh, 4000 },
	{ "lit_tex", su_lit_tex, draw_mesh, 4000 },
	{ "full", su_full, draw_mesh, 4000 },
	{ "clip", su_clip, draw_mesh, 3000 },
	{ "clip_lit", su_clip_lit, draw_mesh, 3000 },
	{ "front_cull", su_front_cull, draw_mesh, 600 },
	{ "strip_fan", su_strip_fan, draw_strip_fan, 600 },
	{ "ring_cull", su_unlit, draw_rings, 600 },
	{ "ring_front", su_front_cull, draw_rings, 600 },
	{ "mixed", su_unlit, draw_mixed, 1500 },
	{ "kinds", su_unlit, draw_kinds, 3000 },
	{ "viewport", su_viewport, draw_mesh, 1500 },
	{ "model", su_lit_tex, draw_model, 4000 },
	{ "model_unlit", su_unlit, draw_model, 600 },
};

struct result {
	double cpu_us;			/* inside the draw calls, best frame */
	uint32_t ta_us, render_us, words;
	uint32_t *px;
};

static int run(const struct scene *sc, int vgp, struct result *r)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE };
	EGLint pb[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface surf;
	struct backend *be;
	int f;

	setenv("N72_GLES_VGP", vgp ? "1" : "0", 1);
	setenv("N72_GLES_VP_SCISSOR", vgp ? "1" : "0", 1);	/* (only the "viewport" scene has one smaller than the target) */
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, attribs, &cfg, 1, &n) || n < 1)
		return -1;
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	surf = eglCreatePbufferSurface(dpy, cfg, pb);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx))
		return -1;
	be = gl_cur->be;
	glViewport(0, 0, W, H);
	sc->setup();
	r->cpu_us = 1e12; r->ta_us = r->render_us = ~0u;
	for (f = 0; f < frames; f++) {
		uint32_t ta0, re0, w0;
		double t0;

		glClearColor(0.03f, 0.06f, 0.12f, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		ta0 = be->stat_ta_us; re0 = be->stat_render_us; w0 = be->stat_words;
		t0 = now_us();
		sc->draw();
		t0 = now_us() - t0;
		glFinish();
		if (t0 < r->cpu_us) r->cpu_us = t0;
		if (be->stat_ta_us - ta0 < r->ta_us) r->ta_us = be->stat_ta_us - ta0;
		if (be->stat_render_us - re0 < r->render_us) r->render_us = be->stat_render_us - re0;
		r->words = be->stat_words - w0;
	}
	r->px = malloc((size_t)W * H * 4);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, r->px);
	if (glGetError() != GL_NO_ERROR)
		printf("  GL error\n");
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	return 0;
}

static void dump(const char *prefix, const char *scene, const char *path, const uint32_t *px)
{
	char name[256];
	FILE *f;
	int y, x;

	snprintf(name, sizeof(name), "%s_%s_%s.raw", prefix, scene, path);
	f = fopen(name, "wb");
	if (!f)
		return;
	for (y = H - 1; y >= 0; y--)	/* GL rows are bottom first */
		for (x = 0; x < W; x++) {
			uint32_t p = px[y * W + x], o = (p & 0xff00ff00) | (p >> 16 & 0xff) | (p & 0xff) << 16;

			fwrite(&o, 4, 1, f);
		}
	fclose(f);
}

int main(int argc, char **argv)
{
	const char *only = NULL, *out = NULL;
	int opt, fails = 0;
	unsigned i;

	while ((opt = getopt(argc, argv, "n:R:S:x:s:o:W:H:")) != -1)
		switch (opt) {
		case 'n': frames = atoi(optarg); break;
		case 'R': rings = atoi(optarg); break;
		case 'S': segs = atoi(optarg); break;
		case 'x': copies = atoi(optarg); break;
		case 's': only = optarg; break;
		case 'o': out = optarg; break;
		case 'W': W = atoi(optarg); break;
		case 'H': H = atoi(optarg); break;
		default: return 2;
		}
	setenv("N72_GLES_ASYNC", "0", 1);	/* synchronous frames: the driver reports TA and render times */
	make_sphere();
	printf("sphere %d x %d: %d vertices, %d triangles, x%d per frame; target %dx%d\n", rings, segs, nverts, nidx / 3,
	       copies, W, H);
	for (i = 0; i < sizeof(scenes) / sizeof(scenes[0]); i++) {
		const struct scene *sc = &scenes[i];
		struct result r[2];
		int p, diff = 0, big = 0, maxd = 0, cov[2] = { 0, 0 }, nv;
		uint32_t bg;
		double sum = 0;

		if (only && strcmp(only, sc->name))
			continue;
		if (run(sc, 0, &r[0]) || run(sc, 1, &r[1])) {
			printf("%s: EGL setup failed\n", sc->name);
			return 1;
		}
		bg = r[0].px[0];
		for (p = 0; p < W * H; p++) {
			uint32_t a = r[0].px[p], b = r[1].px[p];
			int d = 0, s;

			if (a != bg) cov[0]++;
			if (b != bg) cov[1]++;
			for (s = 0; s < 24; s += 8) {
				int e = abs((int)(a >> s & 255) - (int)(b >> s & 255));

				if (e > d) d = e;
			}
			sum += d;
			if (d) diff++;
			if (d > 8) big++;
			if (d > maxd) maxd = d;
		}
		nv = sc->draw == draw_mesh ? nidx * copies : sc->draw == draw_rings ? nstrip * rings :
		     sc->draw == draw_mixed ? 3 * nidx + 2 * nverts : nstrip + 2 * segs + 3;
		printf("%-10s  CPU path: %6u words, draw calls %7.0f us (%.2f us/vertex), TA %6u us, render %5u us, %6d px\n",
		       sc->name, r[0].words, r[0].cpu_us, r[0].cpu_us / nv, r[0].ta_us, r[0].render_us, cov[0]);
		printf("%-10s  VGP path: %6u words, draw calls %7.0f us (%.2f us/vertex), TA %6u us, render %5u us, %6d px\n",
		       "", r[1].words, r[1].cpu_us, r[1].cpu_us / nv, r[1].ta_us, r[1].render_us, cov[1]);
		printf("%-10s  %s: %d pixels differ, %d by more than 8/255, largest %d, mean %.3f\n", "",
		       big <= sc->tol_big && abs(cov[0] - cov[1]) <= sc->tol_big ? "PASS" : "FAIL", diff, big, maxd,
		       sum / (W * H));
		if (big > sc->tol_big || abs(cov[0] - cov[1]) > sc->tol_big)
			fails++;
		if (out) {
			dump(out, sc->name, "cpu", r[0].px);
			dump(out, sc->name, "vgp", r[1].px);
		}
		free(r[0].px);
		free(r[1].px);
	}
	return fails;
}
