/* SPDX-License-Identifier: MIT */
/*
 * n72-gles on the device: scenes in a corner of a texture, rendered as frames
 * of that corner (N72_GLES_SMALL_FRAMES, be_mbx.c mbx_be_flush) against the
 * same scenes rendered as frames of the whole texture. Offscreen (EGL
 * pbuffer). Every step's texture is read back whole; the two runs must agree
 * pixel for pixel, since the hardware does the same work on the pixels a
 * small frame has and none on the others.
 *
 *   small_device [-n rounds] [-t] [-o]
 *     -t  time the Spore case (a clear and thirty sprites in 32 x 48 pixels
 *         of a 512 x 512 texture) both ways
 *     -o  instead: the kernel's ta_overlap (apple-mbx: the next frame's TA
 *         phase during the render of the one before). Frames queued back to
 *         back into several textures, with the parameter off and then on
 *         (/sys/module/apple_mbx/parameters/ta_overlap, set here and put
 *         back to off); the textures must agree pixel for pixel. -n rounds.
 * Exit status: steps whose pictures differ.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GLES/gl.h>
#include <GLES/glext.h>

#define TW 256
#define TH 256
#define MAXSTEPS 96

static EGLDisplay dpy;
static EGLConfig cfg;
static int rounds = 3;

/*
 * The backend reads N72_GLES_SMALL_FRAMES when the display is initialised,
 * not per context: every run gets a display of its own.
 */
static void display_open(int small)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };

	setenv("N72_GLES_SMALL_FRAMES", small ? "1" : "0", 1);
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, attribs, &cfg, 1, &n) || n < 1) {
		printf("FAIL  EGL init/config\n");
		exit(1);
	}
}

static void display_close(void)
{
	eglTerminate(dpy);
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static uint32_t rnd_state;

static uint32_t rnd(void)
{
	rnd_state = rnd_state * 1664525u + 1013904223u;
	return rnd_state >> 8;
}

/* a few triangles and quads over (and past) the unit square of the viewport, some blended */
static void sprites(int n, int blend)
{
	int i;

	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0, 1, 0, 1, -1, 1);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glEnableClientState(GL_VERTEX_ARRAY);
	for (i = 0; i < n; i++) {
		float x = (float)(rnd() % 1400) / 1000.f - 0.2f, y = (float)(rnd() % 1400) / 1000.f - 0.2f;
		float w = 0.05f + (float)(rnd() % 400) / 1000.f, h = 0.05f + (float)(rnd() % 400) / 1000.f;
		GLfloat v[] = { x, y, x + w, y, x + w, y + h, x, y, x + w, y + h, x, y + h };

		if (blend && (i & 1)) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		} else {
			glDisable(GL_BLEND);
		}
		glColor4f((float)(rnd() & 255) / 255.f, (float)(rnd() & 255) / 255.f, (float)(rnd() & 255) / 255.f, 0.5f);
		glVertexPointer(2, GL_FLOAT, 0, v);
		glDrawArrays(GL_TRIANGLES, 0, 6);
	}
	glDisable(GL_BLEND);
}

static void upload_pattern(GLuint tex, int w, int h, int seed)
{
	uint32_t *img = malloc((size_t)w * h * 4);
	int x, y;

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			img[y * w + x] = 0xff000000u | (uint32_t)((x * 3 + seed) & 255) << 16 | (uint32_t)((y * 5) & 255) << 8 |
					 (uint32_t)((x ^ y) & 255);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glBindTexture(GL_TEXTURE_2D, 0);
	free(img);
}

/*
 * The steps: each leaves the texture in a state the next builds on, so a
 * pixel a small frame wrongly left alone (or wrongly touched) shows from
 * that step on. Returns the number of steps; pictures in out[step].
 */
static int run(int small, int depth, uint32_t **out)
{
	static const struct { int w, h; } vps[] = { { 32, 48 }, { 32, 48 }, { 100, 20 }, { 60, 60 }, { 17, 33 }, { 200, 130 }, { 8, 8 } };
	EGLint pb[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
	EGLContext ctx;
	EGLSurface s;
	GLuint fb, tex, rb = 0;
	int step = 0, r, i;

	display_open(small);
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	s = eglCreatePbufferSurface(dpy, cfg, pb);
	if (!ctx || !s || !eglMakeCurrent(dpy, s, s, ctx)) {
		printf("FAIL  EGL context/pbuffer\n");
		exit(1);
	}
	rnd_state = 12345;
	glGenTextures(1, &tex);
	upload_pattern(tex, TW, TH, 0);
	glGenFramebuffersOES(1, &fb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
	if (depth) {
		glGenRenderbuffersOES(1, &rb);
		glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb);
		glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_DEPTH_COMPONENT16_OES, TW, TH);
		glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, rb);
	}
	if (glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) != GL_FRAMEBUFFER_COMPLETE_OES) {
		printf("FAIL  framebuffer incomplete\n");
		exit(1);
	}
#define SNAP() do { \
		glViewport(0, 0, TW, TH); \
		out[step] = malloc(TW * TH * 4); \
		glReadPixels(0, 0, TW, TH, GL_RGBA, GL_UNSIGNED_BYTE, out[step]); \
		step++; \
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0); \
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);	/* (a frame per step, as a game switching targets) */ \
	} while (0)

	/* draws without a clear over the uploaded image: the rest of it must stay */
	glViewport(0, 0, 40, 24);
	sprites(6, 1);
	SNAP();
	for (r = 0; r < rounds; r++) {
		/* the same clear every frame, viewports of several sizes */
		for (i = 0; i < (int)(sizeof(vps) / sizeof(vps[0])); i++) {
			glViewport(0, 0, vps[i].w, vps[i].h);
			glClearColor(0.1f, 0.2f, 0.3f, 1);
			glClear(GL_COLOR_BUFFER_BIT | (depth ? GL_DEPTH_BUFFER_BIT : 0));
			if (depth) {
				glEnable(GL_DEPTH_TEST);
				glDepthFunc(GL_LEQUAL);
			}
			sprites(10, 1);
			glDisable(GL_DEPTH_TEST);
			SNAP();
		}
		/* no clear: on top of the last frame */
		glViewport(0, 0, 90, 70);
		sprites(5, 1);
		SNAP();
		/* a viewport that does not start at the origin */
		glViewport(50, 40, 64, 64);
		glClear(GL_COLOR_BUFFER_BIT);
		sprites(8, 0);
		SNAP();
		/* a clear to another colour, twice */
		for (i = 0; i < 2; i++) {
			glViewport(0, 0, 24, 24);
			glClearColor(0.6f, 0.1f, 0.1f, 1);
			glClear(GL_COLOR_BUFFER_BIT);
			sprites(4, 1);
			SNAP();
		}
		/* a clear in a scissor box, then draws in another viewport */
		glEnable(GL_SCISSOR_TEST);
		glScissor(70, 90, 30, 20);
		glClearColor(0, 1, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glDisable(GL_SCISSOR_TEST);
		glViewport(0, 0, 16, 16);
		sprites(3, 1);
		SNAP();
		/* two viewports in one scene, a clear between them */
		glViewport(0, 0, 20, 20);
		glClearColor(0.6f, 0.1f, 0.1f, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		sprites(3, 0);
		glViewport(0, 0, 120, 40);
		sprites(3, 1);
		SNAP();
		/* an upload into the texture between frames */
		{
			uint32_t patch[16 * 16];

			for (i = 0; i < 16 * 16; i++)
				patch[i] = 0xff00ffffu;
			glBindTexture(GL_TEXTURE_2D, tex);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 180, 200, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, patch);
			glBindTexture(GL_TEXTURE_2D, 0);
		}
		glViewport(0, 0, 24, 24);
		glClearColor(0.6f, 0.1f, 0.1f, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		sprites(4, 1);
		SNAP();
		/* glFlush in the middle: two scenes in a frame */
		glViewport(0, 0, 48, 16);
		glClear(GL_COLOR_BUFFER_BIT | (depth ? GL_DEPTH_BUFFER_BIT : 0));
		sprites(3, 0);
		glFlush();
		glViewport(0, 0, 16, 80);
		sprites(3, 1);
		SNAP();
	}
#undef SNAP
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glDeleteFramebuffersOES(1, &fb);
	glDeleteTextures(1, &tex);
	if (rb)
		glDeleteRenderbuffersOES(1, &rb);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, s);
	eglDestroyContext(dpy, ctx);
	display_close();
	return step;
}

/* ------------------------------------------------- the kernel's ta_overlap */

#define OV_TARGETS 6
static const int ov_size[OV_TARGETS] = { 256, 64, 512, 256, 128, 320 };

static int set_overlap(int on)
{
	FILE *f = fopen("/sys/module/apple_mbx/parameters/ta_overlap", "w");

	if (!f)
		return -1;
	fputs(on ? "1" : "0", f);
	return fclose(f);
}

static void print_stats(const char *when)
{
	FILE *f = fopen("/sys/kernel/debug/apple-mbx/stats", "r");
	char line[256];

	if (!f)
		return;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, "TA overlap") || strstr(line, "TA frames") || strstr(line, "3D renders"))
			printf("      %s: %s", when, line);
	fclose(f);
}

/*
 * Frames one after another into OV_TARGETS textures of several sizes (two
 * with a depth buffer), nothing read back until all are queued: renders
 * long enough (large blended quads) for the next frame's TA to fall into
 * them, streams of very different lengths, some frames on top of the last
 * contents of their texture. Returns the pictures in out[0..OV_TARGETS).
 */
static double overlap_run(int on, uint32_t **out)
{
	EGLint pb[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
	EGLContext ctx;
	EGLSurface s;
	GLuint fb[OV_TARGETS], tex[OV_TARGETS], rb[OV_TARGETS] = { 0 };
	double t0;
	int i, r;

	if (set_overlap(on)) {
		printf("FAIL  cannot set ta_overlap (kernel without it?)\n");
		exit(1);
	}
	display_open(1);
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	s = eglCreatePbufferSurface(dpy, cfg, pb);
	if (!ctx || !s || !eglMakeCurrent(dpy, s, s, ctx)) {
		printf("FAIL  EGL context/pbuffer\n");
		exit(1);
	}
	rnd_state = 4242;
	glGenTextures(OV_TARGETS, tex);
	glGenFramebuffersOES(OV_TARGETS, fb);
	for (i = 0; i < OV_TARGETS; i++) {
		upload_pattern(tex[i], ov_size[i], ov_size[i], i * 17);
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb[i]);
		glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex[i], 0);
		if (i == 1 || i == 3) {
			glGenRenderbuffersOES(1, &rb[i]);
			glBindRenderbufferOES(GL_RENDERBUFFER_OES, rb[i]);
			glRenderbufferStorageOES(GL_RENDERBUFFER_OES, GL_DEPTH_COMPONENT16_OES, ov_size[i], ov_size[i]);
			glFramebufferRenderbufferOES(GL_FRAMEBUFFER_OES, GL_DEPTH_ATTACHMENT_OES, GL_RENDERBUFFER_OES, rb[i]);
		}
		if (glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) != GL_FRAMEBUFFER_COMPLETE_OES) {
			printf("FAIL  framebuffer %d incomplete\n", i);
			exit(1);
		}
	}
	glFinish();
	t0 = now_ms();
	for (r = 0; r < rounds; r++) {
		for (i = 0; i < OV_TARGETS; i++) {
			int n = (int)(rnd() % 5);

			glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb[i]);	/* (ends the frame before: queued) */
			glViewport(0, 0, ov_size[i], ov_size[i]);
			if ((r + i) % 3) {
				glClearColor((float)(rnd() & 255) / 255.f, 0.2f, 0.3f, 1);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
			}
			if (rb[i]) {
				glEnable(GL_DEPTH_TEST);
				glDepthFunc(GL_LEQUAL);
			}
			/* a short or a long stream ... */
			sprites(n == 0 ? 2 : n == 1 ? 700 : 40 * n, !rb[i]);
			glDisable(GL_DEPTH_TEST);
			/* ... and a render that takes a while: layers of blended quads over everything */
			if (!rb[i] && (rnd() & 1)) {
				int k;

				glMatrixMode(GL_PROJECTION);
				glLoadIdentity();
				glMatrixMode(GL_MODELVIEW);
				glLoadIdentity();
				glEnable(GL_BLEND);
				glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
				for (k = 0; k < 6; k++) {
					GLfloat v[] = { -1, -1, 1, -1, 1, 1, -1, -1, 1, 1, -1, 1 };

					glColor4f(k & 1, (k >> 1) & 1, 0.5f, 0.15f);
					glVertexPointer(2, GL_FLOAT, 0, v);
					glDrawArrays(GL_TRIANGLES, 0, 6);
				}
				glDisable(GL_BLEND);
			}
		}
	}
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glFinish();
	t0 = now_ms() - t0;
	for (i = 0; i < OV_TARGETS; i++) {
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb[i]);
		glViewport(0, 0, ov_size[i], ov_size[i]);
		out[i] = malloc((size_t)ov_size[i] * ov_size[i] * 4);
		glReadPixels(0, 0, ov_size[i], ov_size[i], GL_RGBA, GL_UNSIGNED_BYTE, out[i]);
	}
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glDeleteFramebuffersOES(OV_TARGETS, fb);
	glDeleteTextures(OV_TARGETS, tex);
	for (i = 0; i < OV_TARGETS; i++)
		if (rb[i])
			glDeleteRenderbuffersOES(1, &rb[i]);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, s);
	eglDestroyContext(dpy, ctx);
	display_close();
	set_overlap(0);
	return t0;
}

static int overlap_test(void)
{
	uint32_t *ref[OV_TARGETS], *got[OV_TARGETS];
	double t_off, t_on;
	int i, j, fails = 0;

	print_stats("before");
	t_off = overlap_run(0, ref);
	print_stats("after the run without");
	t_on = overlap_run(1, got);
	print_stats("after the run with");
	for (i = 0; i < OV_TARGETS; i++) {
		int n = ov_size[i] * ov_size[i], diff = 0, first = -1;

		for (j = 0; j < n; j++)
			if (ref[i][j] != got[i][j]) {
				if (!diff)
					first = j;
				diff++;
			}
		if (diff) {
			printf("FAIL  texture %d (%d x %d): %d pixels differ, first at (%d, %d): %08x, without overlap %08x\n",
			       i, ov_size[i], ov_size[i], diff, first % ov_size[i], first / ov_size[i], got[i][first], ref[i][first]);
			fails++;
		}
		free(ref[i]);
		free(got[i]);
	}
	printf("%s  ta_overlap: %d frames into %d textures, %d textures differ; %.1f ms without, %.1f ms with\n",
	       fails ? "FAIL" : "PASS", rounds * OV_TARGETS, OV_TARGETS, fails, t_off, t_on);
	return fails;
}

/* Spore's low-resolution pass: milliseconds per frame, the frame waited for */
static double spore_case(int small, int frames)
{
	EGLint pb[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
	EGLContext ctx;
	EGLSurface s;
	GLuint fb, tex;
	double t0;
	int i;

	display_open(small);
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
	s = eglCreatePbufferSurface(dpy, cfg, pb);
	eglMakeCurrent(dpy, s, s, ctx);
	rnd_state = 777;
	glGenTextures(1, &tex);
	upload_pattern(tex, 512, 512, 3);
	glGenFramebuffersOES(1, &fb);
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
	glClearColor(0, 0, 0, 1);
	for (i = 0, t0 = 0; i < frames + 4; i++) {
		if (i == 4)
			t0 = now_ms();
		glViewport(0, 0, 32, 48);
		glClear(GL_COLOR_BUFFER_BIT);
		sprites(30, 1);
		glFinish();
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
		glBindFramebufferOES(GL_FRAMEBUFFER_OES, fb);
	}
	t0 = (now_ms() - t0) / frames;
	glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
	glDeleteFramebuffersOES(1, &fb);
	glDeleteTextures(1, &tex);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, s);
	eglDestroyContext(dpy, ctx);
	display_close();
	return t0;
}

int main(int argc, char **argv)
{
	uint32_t *ref[MAXSTEPS], *got[MAXSTEPS];
	int opt, timing = 0, fails = 0, depth, overlap = 0;

	while ((opt = getopt(argc, argv, "n:to")) != -1) {
		if (opt == 'n')
			rounds = atoi(optarg);
		else if (opt == 't')
			timing = 1;
		else if (opt == 'o')
			overlap = 1;
	}
	if (rounds < 1 || (!overlap && rounds * 15 + 1 > MAXSTEPS))
		rounds = 3;
	if (overlap)
		return overlap_test();
	for (depth = 0; depth < 2; depth++) {
		int steps = run(0, depth, ref), steps2 = run(1, depth, got), i, j;

		if (steps != steps2) {
			printf("FAIL  step counts differ\n");
			return 1;
		}
		for (i = 0; i < steps; i++) {
			int diff = 0, fx = -1, fy = -1;

			for (j = 0; j < TW * TH; j++)
				if (ref[i][j] != got[i][j]) {
					if (!diff) {
						fx = j % TW;
						fy = j / TW;
					}
					diff++;
				}
			if (diff) {
				printf("FAIL  %s step %2d: %d pixels differ, first at (%d, %d): %08x, whole frames %08x\n",
				       depth ? "depth" : "colour", i, diff, fx, fy, got[i][fy * TW + fx], ref[i][fy * TW + fx]);
				fails++;
			}
			free(ref[i]);
			free(got[i]);
		}
		printf("%s  %s buffer%s: %d steps, %d differ\n", fails ? "FAIL" : "PASS", depth ? "colour and depth" : "colour",
		       depth ? "s" : "", steps, fails);
	}
	{
		/* also the control: were the two runs above really rendered in two ways? */
		double whole = spore_case(0, timing ? 100 : 20), corner = spore_case(1, timing ? 100 : 20);

		printf("      30 sprites in 32 x 48 of 512 x 512, per frame: whole texture %.2f ms, corner %.2f ms\n", whole, corner);
		if (getenv("N72_GLES_STATS") == NULL && corner > whole * 0.9)
			printf("WARN  the corner frames are not quicker: is N72_GLES_SMALL_FRAMES taking effect?\n");
	}
	return fails;
}
