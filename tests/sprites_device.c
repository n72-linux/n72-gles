/* SPDX-License-Identifier: MIT */
/*
 * n72-gles on the device: the CPU time a 2D sprite costs the driver, the way
 * games of the iPod touch's age draw their menus (Galaxy on Fire 1.1.5: about
 * 650 sprites a frame, each a glLoadMatrixx of its own and a glDrawElements of
 * six indices, texturing and blending switched around them). Offscreen
 * (EGL pbuffer), a 320 x 480 target, a turned frustum projection as a
 * landscape game sets it.
 *
 *   sprites_device [-n sprites] [-f frames] [-p fixed|short|float] [-s] [-I|-B] [-P file]
 *     -n  sprites a frame (650)     -f  frames (200, after 20 not counted)
 *     -p  vertex positions' type (short: three shorts, as many games send)
 *     -s  same matrix for every sprite (only the translation changes)
 *     -I  the same sprites with the modelview applied on the CPU: identity
 *         modelview, float positions, still one draw a sprite (what a driver
 *         that transforms sprites itself would send the GPU)
 *     -B  as -I, but all sprites in one draw
 *     -t  the texture's size (64: 64 x 64; a sprite is about 5 pixels, so a
 *         big texture is minified, without mipmaps)
 *     -m  the texture with a mip chain (GL_GENERATE_MIPMAP) and
 *         GL_LINEAR_MIPMAP_NEAREST: whether the GPU then fetches less
 *     -c  every sprite at the same place (the grid's first cell): what the
 *         GPU's time depends on, the triangles or where they are
 *     -P  sample the program counter every millisecond of CPU time over the
 *         counted frames and write "pc lr" lines (hex, offsets into
 *         libn72gles.so.1 where they fall in it, else absolute with a *)
 *         for addr2line on the Mac
 *
 * Prints the CPU time of the drawing thread a frame and a sprite, the frame's
 * wall time, and a checksum of the last frame's pixels (the same for two
 * builds that draw the same).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/time.h>
#ifdef __linux__
#include <ucontext.h>
#endif
#include <EGL/egl.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GLES/gl.h>
#include <GLES/glext.h>

#define PROF_MAX 200000
static uint32_t prof[PROF_MAX][2];
static volatile unsigned prof_n;

static void prof_tick(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
#ifdef __arm__
	{
		const mcontext_t *mc = &((const ucontext_t *)uc)->uc_mcontext;

		if (prof_n < PROF_MAX) {
			prof[prof_n][0] = mc->arm_pc;
			prof[prof_n][1] = mc->arm_lr;
			prof_n++;
		}
	}
#else
	(void)uc;
#endif
}

static void prof_write(const char *path)
{
	FILE *maps = fopen("/proc/self/maps", "r"), *o = fopen(path, "w");
	char line[512];
	unsigned long lo = 0, hi = 0, a, b;
	unsigned i;

	if (!o)
		return;
	while (maps && fgets(line, sizeof(line), maps))
		if (strstr(line, "libn72gles") && sscanf(line, "%lx-%lx", &a, &b) == 2) {
			if (!lo || a < lo) lo = a;
			if (b > hi) hi = b;
		}
	if (maps)
		fclose(maps);
	for (i = 0; i < prof_n; i++) {
		uint32_t pc = prof[i][0], lr = prof[i][1];

		fprintf(o, pc >= lo && pc < hi ? "%lx " : "*%lx ", (unsigned long)(pc >= lo && pc < hi ? pc - lo : pc));
		fprintf(o, lr >= lo && lr < hi ? "%lx\n" : "*%lx\n", (unsigned long)(lr >= lo && lr < hi ? lr - lo : lr));
	}
	fclose(o);
	fprintf(stderr, "%u samples in %s\n", prof_n, path);
}

static double now(clockid_t c)
{
	struct timespec ts;

	clock_gettime(c, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
	EGLint pb[] = { EGL_WIDTH, 320, EGL_HEIGHT, 480, EGL_NONE };
	static const GLushort idx[6] = { 0, 1, 2, 2, 1, 3 };
	static const GLfixed posx[12] = { 0, 0, 0, 0x100000, 0, 0, 0, 0x100000, 0, 0x100000, 0x100000, 0 };
	static const GLshort poss[12] = { 0, 0, 0, 16, 0, 0, 0, 16, 0, 16, 16, 0 };
	static const GLfloat posf[12] = { 0, 0, 0, 16, 0, 0, 0, 16, 0, 16, 16, 0 };
	static const GLshort tc[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
	static uint32_t tex_img[64 * 64];
	static uint8_t px[320 * 480 * 4];
	int sprites = 650, frames = 200, warm = 20, same = 0, pre = 0, one_place = 0, tsz = 64, mip = 0, i, f, k;
	static GLfloat prepos[4096 * 12];
	static GLshort pretc[4096 * 8];
	static GLushort preidx[4096 * 6];
	const char *ptype = "short", *prof_path = NULL;
	EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface s;
	GLuint tex;
	double cpu0 = 0, wall0 = 0;
	uint32_t h = 2166136261u;

	while ((i = getopt(argc, argv, "n:f:p:sIBcmt:P:")) != -1) {
		if (i == 'P') prof_path = optarg;
		else if (i == 'n') sprites = atoi(optarg);
		else if (i == 'f') frames = atoi(optarg);
		else if (i == 'p') ptype = optarg;
		else if (i == 's') same = 1;
		else if (i == 'I') pre = 1;
		else if (i == 'B') pre = 2;
		else if (i == 'c') one_place = 1;
		else if (i == 'm') mip = 1;
		else if (i == 't') tsz = atoi(optarg);
		else return 1;
	}
	if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, attribs, &cfg, 1, &n) || n < 1)
		return 2;
	ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, NULL);
	s = eglCreatePbufferSurface(d, cfg, pb);
	if (!ctx || !s || !eglMakeCurrent(d, s, s, ctx))
		return 2;
	for (i = 0; i < 64 * 64; i++)
		tex_img[i] = (i & 8) ^ (i >> 6 & 8) ? 0xc0ffffff : 0x40406080;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mip ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR);
	if (mip)
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	if (tsz < 1 || tsz > 64 || (tsz & (tsz - 1)))
		return 1;
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tsz, tsz, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex_img);
	glViewport(0, 0, 320, 480);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glRotatef(-90, 0, 0, 1);		/* landscape on a portrait target */
	glFrustumf(-0.5f, 0.5f, -0.75f, 0.75f, 1, 1000);
	glMatrixMode(GL_MODELVIEW);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	if (!strcmp(ptype, "fixed"))
		glVertexPointer(3, GL_FIXED, 0, posx);
	else if (!strcmp(ptype, "float"))
		glVertexPointer(3, GL_FLOAT, 0, posf);
	else
		glVertexPointer(3, GL_SHORT, 0, poss);
	glTexCoordPointer(2, GL_SHORT, 0, tc);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glColor4f(1, 1, 1, 1);
	for (f = 0; f < warm + frames; f++) {
		if (f == warm) {
			cpu0 = now(CLOCK_THREAD_CPUTIME_ID);
			wall0 = now(CLOCK_MONOTONIC);
			if (prof_path) {
				struct sigaction sa;
				struct itimerval it = { { 0, 1000 }, { 0, 1000 } };

				memset(&sa, 0, sizeof(sa));
				sa.sa_sigaction = prof_tick;
				sa.sa_flags = SA_SIGINFO | SA_RESTART;
				sigaction(SIGPROF, &sa, NULL);
				setitimer(ITIMER_PROF, &it, NULL);
			}
		}
		glClearColor(0.1f, 0.2f, 0.3f, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		if (pre) {
			glLoadIdentity();
			glEnable(GL_TEXTURE_2D);
			glBindTexture(GL_TEXTURE_2D, tex);
			glEnable(GL_BLEND);
		}
		for (k = 0; pre && k < sprites && k < 4096; k++) {
			/* the same sprite as below, its modelview applied here */
			float sc = same ? 1.f : 1.f + (float)((k & 7) * 0x200) / 65536.f;
			float tx = one_place ? -208.f : (float)((k % 26) * 16 - 208);
			float ty = one_place ? -200.f : (float)((k / 26 % 25) * 16 - 200);
			int v;

			for (v = 0; v < 4; v++) {
				prepos[k * 12 + v * 3] = poss[v * 3] * sc + tx;
				prepos[k * 12 + v * 3 + 1] = poss[v * 3 + 1] * sc + ty;
				prepos[k * 12 + v * 3 + 2] = -300.f;
				pretc[k * 8 + v * 2] = tc[v * 2];
				pretc[k * 8 + v * 2 + 1] = tc[v * 2 + 1];
			}
			for (v = 0; v < 6; v++)
				preidx[k * 6 + v] = (GLushort)(idx[v] + (pre == 2 ? k * 4 : 0));
			if (pre == 1) {
				glVertexPointer(3, GL_FLOAT, 0, &prepos[k * 12]);
				glTexCoordPointer(2, GL_SHORT, 0, &pretc[k * 8]);
				glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
			}
		}
		if (pre == 2) {
			glVertexPointer(3, GL_FLOAT, 0, prepos);
			glTexCoordPointer(2, GL_SHORT, 0, pretc);
			glDrawElements(GL_TRIANGLES, 6 * (sprites < 4096 ? sprites : 4096), GL_UNSIGNED_SHORT, preidx);
		}
		if (pre)
			glDisable(GL_BLEND);
		for (k = 0; !pre && k < sprites; k++) {
			/* a grid of 16-unit sprites at z = -300 (about 5 pixels each), as a full-screen pattern */
			GLfixed m[16] = { 0x10000, 0, 0, 0, 0, 0x10000, 0, 0, 0, 0, 0x10000, 0, 0, 0, -300 * 65536, 0x10000 };

			m[12] = ((one_place ? 0 : k % 26) * 16 - 208) * 65536;
			m[13] = ((one_place ? 0 : k / 26 % 25) * 16 - 200) * 65536;
			if (!same) {		/* a little scale, as sprites that pulse */
				m[0] = m[5] = 0x10000 + (k & 7) * 0x200;
			}
			glEnable(GL_TEXTURE_2D);
			glBindTexture(GL_TEXTURE_2D, tex);
			glEnable(GL_BLEND);
			glLoadMatrixx(m);
			glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, idx);
			glDisable(GL_BLEND);
		}
		eglSwapBuffers(d, s);
	}
	glFinish();
	if (prof_path) {
		struct itimerval off = { { 0, 0 }, { 0, 0 } };

		setitimer(ITIMER_PROF, &off, NULL);
		prof_write(prof_path);
	}
	{
		double cpu = now(CLOCK_THREAD_CPUTIME_ID) - cpu0, wall = now(CLOCK_MONOTONIC) - wall0;

		printf("sprites %d x %d frames, %s positions%s: CPU %.2f ms a frame, %.1f us a sprite; wall %.2f ms a frame\n",
		       sprites, frames, ptype, same ? ", same scale" : "", cpu / frames, cpu * 1000 / frames / sprites,
		       wall / frames);
	}
	glReadPixels(0, 0, 320, 480, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (i = 0; i < 320 * 480 * 4; i++)
		h = (h ^ px[i]) * 16777619u;
	printf("pixels %08x\n", h);
	return 0;
}
