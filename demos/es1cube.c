/* SPDX-License-Identifier: MIT */
/*
 * es1cube: a textured, lit, spinning cube. Prints the frame rate every
 * two seconds.
 *
 *   es1cube [-n frames] [-s] [-t] [-l] [-b] [-f] [-a] [-m] [-N] [-F fmt] [-e env] [-g WxH] [-w]
 *     -n N    stop after N frames (default: run until killed)
 *     -s      swap interval 0
 *     -t      no texture      -l  no lighting     -b  blend (translucent cube)
 *     -f      fog             -a  alpha test (holes in the dark squares)
 *     -m      mipmapped texture (GL_GENERATE_MIPMAP, LINEAR_MIPMAP_LINEAR)
 *     -N      GL_NEAREST filtering
 *     -F fmt  texture format: rgba (default) rgb 565 4444 5551 a8 l8 la88
 *     -e env  texture environment: modulate (default) replace decal blend add
 *     -g WxH  window smaller than the screen (rendered top-left)
 *     -w      draw the cube's edges as lines (GL_LINES, width 3) instead of faces
 *     -p      draw the corners as points (size 8)
 *     -D      config without a depth buffer (depth test off)
 *     -A      glDepthFunc(GL_ALWAYS)      -Z  keep depth writes on with -b
 */
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES/gl.h>
#include <n72egl.h>

static volatile int stop;

static void on_sig(int s) { (void)s; stop = 1; }

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

/* 6 faces x 4 vertices: position, normal, texcoord */
static const GLfloat cube_verts[24][3] = {
	{ -1, -1,  1 }, {  1, -1,  1 }, {  1,  1,  1 }, { -1,  1,  1 },	/* +z */
	{ -1, -1, -1 }, { -1,  1, -1 }, {  1,  1, -1 }, {  1, -1, -1 },	/* -z */
	{ -1,  1, -1 }, { -1,  1,  1 }, {  1,  1,  1 }, {  1,  1, -1 },	/* +y */
	{ -1, -1, -1 }, {  1, -1, -1 }, {  1, -1,  1 }, { -1, -1,  1 },	/* -y */
	{  1, -1, -1 }, {  1,  1, -1 }, {  1,  1,  1 }, {  1, -1,  1 },	/* +x */
	{ -1, -1, -1 }, { -1, -1,  1 }, { -1,  1,  1 }, { -1,  1, -1 },	/* -x */
};
static const GLfloat cube_norms[24][3] = {
	{ 0, 0, 1 }, { 0, 0, 1 }, { 0, 0, 1 }, { 0, 0, 1 },
	{ 0, 0, -1 }, { 0, 0, -1 }, { 0, 0, -1 }, { 0, 0, -1 },
	{ 0, 1, 0 }, { 0, 1, 0 }, { 0, 1, 0 }, { 0, 1, 0 },
	{ 0, -1, 0 }, { 0, -1, 0 }, { 0, -1, 0 }, { 0, -1, 0 },
	{ 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 },
	{ -1, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 },
};
static const GLfloat cube_uv[24][2] = {
	{ 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { 0, 0 }, { 0, 1 }, { 1, 1 }, { 1, 0 },
	{ 0, 0 }, { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 },
	{ 0, 0 }, { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 },
};
static const GLubyte cube_cols[24][4] = {
	{ 255, 80, 80, 255 }, { 255, 80, 80, 255 }, { 255, 80, 80, 255 }, { 255, 80, 80, 255 },
	{ 80, 255, 80, 255 }, { 80, 255, 80, 255 }, { 80, 255, 80, 255 }, { 80, 255, 80, 255 },
	{ 80, 80, 255, 255 }, { 80, 80, 255, 255 }, { 80, 80, 255, 255 }, { 80, 80, 255, 255 },
	{ 255, 255, 80, 255 }, { 255, 255, 80, 255 }, { 255, 255, 80, 255 }, { 255, 255, 80, 255 },
	{ 255, 80, 255, 255 }, { 255, 80, 255, 255 }, { 255, 80, 255, 255 }, { 255, 80, 255, 255 },
	{ 80, 255, 255, 255 }, { 80, 255, 255, 255 }, { 80, 255, 255, 255 }, { 80, 255, 255, 255 },
};
static const GLushort cube_idx[36] = {
	0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7, 8, 9, 10, 8, 10, 11,
	12, 13, 14, 12, 14, 15, 16, 17, 18, 16, 18, 19, 20, 21, 22, 20, 22, 23,
};

/* 64x64 checkerboard with a red border; dark squares have alpha 0 */
static GLuint make_texture(const char *fmt, int mipmap, int nearest)
{
	static GLubyte img[64 * 64 * 4];
	static GLushort img16[64 * 64];
	static GLubyte img8[64 * 64 * 2];
	GLenum format = GL_RGBA, type = GL_UNSIGNED_BYTE;
	const void *data = img;
	GLuint t;
	int x, y, i;

	for (y = 0; y < 64; y++)
		for (x = 0; x < 64; x++) {
			GLubyte *p = img + (y * 64 + x) * 4;
			int c = ((x >> 3) ^ (y >> 3)) & 1;
			int border = x < 2 || y < 2 || x > 61 || y > 61;

			p[0] = border ? 255 : c ? 230 : 40;
			p[1] = border ? 40 : c ? 230 : 40;
			p[2] = border ? 40 : c ? 230 : 120;
			p[3] = border || c ? 255 : 0;
		}
	if (!strcmp(fmt, "rgb")) {
		static GLubyte rgb[64 * 64 * 3];

		for (i = 0; i < 64 * 64; i++) {
			rgb[i * 3] = img[i * 4]; rgb[i * 3 + 1] = img[i * 4 + 1]; rgb[i * 3 + 2] = img[i * 4 + 2];
		}
		format = GL_RGB; data = rgb;
	} else if (!strcmp(fmt, "565")) {
		for (i = 0; i < 64 * 64; i++)
			img16[i] = (img[i * 4] >> 3) << 11 | (img[i * 4 + 1] >> 2) << 5 | img[i * 4 + 2] >> 3;
		format = GL_RGB; type = GL_UNSIGNED_SHORT_5_6_5; data = img16;
	} else if (!strcmp(fmt, "4444")) {
		for (i = 0; i < 64 * 64; i++)
			img16[i] = (img[i * 4] >> 4) << 12 | (img[i * 4 + 1] >> 4) << 8 | (img[i * 4 + 2] >> 4) << 4 | img[i * 4 + 3] >> 4;
		type = GL_UNSIGNED_SHORT_4_4_4_4; data = img16;
	} else if (!strcmp(fmt, "5551")) {
		for (i = 0; i < 64 * 64; i++)
			img16[i] = (img[i * 4] >> 3) << 11 | (img[i * 4 + 1] >> 3) << 6 | (img[i * 4 + 2] >> 3) << 1 | img[i * 4 + 3] >> 7;
		type = GL_UNSIGNED_SHORT_5_5_5_1; data = img16;
	} else if (!strcmp(fmt, "a8")) {
		for (i = 0; i < 64 * 64; i++)
			img8[i] = img[i * 4 + 3];
		format = GL_ALPHA; data = img8;
	} else if (!strcmp(fmt, "l8")) {
		for (i = 0; i < 64 * 64; i++)
			img8[i] = img[i * 4 + 1];
		format = GL_LUMINANCE; data = img8;
	} else if (!strcmp(fmt, "la88")) {
		for (i = 0; i < 64 * 64; i++) {
			img8[i * 2] = img[i * 4 + 1];
			img8[i * 2 + 1] = img[i * 4 + 3];
		}
		format = GL_LUMINANCE_ALPHA; data = img8;
	}
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	if (mipmap)
		glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
	glTexImage2D(GL_TEXTURE_2D, 0, format, 64, 64, 0, format, type, data);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
			mipmap ? (nearest ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR) : nearest ? GL_NEAREST : GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, nearest ? GL_NEAREST : GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
	return t;
}

static const GLushort edge_idx[24] = {
	0, 1, 1, 2, 2, 3, 3, 0, 4, 5, 5, 6, 6, 7, 7, 4, 0, 7, 1, 6, 2, 5, 3, 4,	/* +z and -z face loops, then the 4 joins */
};

int main(int argc, char **argv)
{
	int frames = -1, interval = 1, texture = 1, lighting = 1, blend = 0, fog = 0, alpha = 0, mipmap = 0, nearest = 0;
	int lines = 0, points = 0, nodepth = 0, zalways = 0, zwrite = 0, i, W, H;
	const char *fmt = "rgba", *env = "modulate";
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface surf;
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE };
	struct n72_native_window win = { 0, 0, 0 };
	double t0, tlast;
	long nframes = 0, flast = 0;
	float angle = 0.f;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc) frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-s")) interval = 0;
		else if (!strcmp(argv[i], "-t")) texture = 0;
		else if (!strcmp(argv[i], "-l")) lighting = 0;
		else if (!strcmp(argv[i], "-b")) blend = 1;
		else if (!strcmp(argv[i], "-f")) fog = 1;
		else if (!strcmp(argv[i], "-a")) alpha = 1;
		else if (!strcmp(argv[i], "-m")) mipmap = 1;
		else if (!strcmp(argv[i], "-N")) nearest = 1;
		else if (!strcmp(argv[i], "-w")) lines = 1;
		else if (!strcmp(argv[i], "-p")) points = 1;
		else if (!strcmp(argv[i], "-D")) nodepth = 1;
		else if (!strcmp(argv[i], "-A")) zalways = 1;
		else if (!strcmp(argv[i], "-Z")) zwrite = 1;
		else if (!strcmp(argv[i], "-F") && i + 1 < argc) fmt = argv[++i];
		else if (!strcmp(argv[i], "-e") && i + 1 < argc) env = argv[++i];
		else if (!strcmp(argv[i], "-g") && i + 1 < argc) sscanf(argv[++i], "%ux%u", &win.width, &win.height);
		else { fprintf(stderr, "usage: see es1cube.c\n"); return 2; }
	}
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	if (nodepth)
		attribs[3] = 0;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL) || !eglChooseConfig(dpy, attribs, &cfg, 1, &n) || n < 1) {
		fprintf(stderr, "EGL init failed: %#x\n", eglGetError());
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
	printf("es1cube: %s, %dx%d, texture %s/%s%s%s%s%s%s\n", glGetString(GL_RENDERER), W, H,
	       texture ? fmt : "off", env, mipmap ? " mipmap" : "", nearest ? " nearest" : "",
	       lighting ? " lit" : "", blend ? " blend" : "", alpha ? " alphatest" : "");

	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	{
		float aspect = (float)W / H, nr = 1.f;

		glFrustumf(-nr * aspect, nr * aspect, -nr, nr, 2.f, 20.f);
	}
	glMatrixMode(GL_MODELVIEW);
	glClearColor(0.1f, 0.1f, 0.15f, 1.f);
	if (!nodepth)
		glEnable(GL_DEPTH_TEST);
	if (zalways)
		glDepthFunc(GL_ALWAYS);
	glEnable(GL_CULL_FACE);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_NORMAL_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, cube_verts);
	glNormalPointer(GL_FLOAT, 0, cube_norms);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, cube_cols);
	if (texture) {
		static const GLfloat envc[] = { 0.2f, 0.9f, 0.2f, 1.f };
		GLenum e = !strcmp(env, "replace") ? GL_REPLACE : !strcmp(env, "decal") ? GL_DECAL :
			   !strcmp(env, "blend") ? GL_BLEND : !strcmp(env, "add") ? GL_ADD : GL_MODULATE;

		make_texture(fmt, mipmap, nearest);
		glEnable(GL_TEXTURE_2D);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, cube_uv);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, e);
		glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, envc);
	}
	if (alpha) {
		glEnable(GL_ALPHA_TEST);
		glAlphaFunc(GL_GREATER, 0.5f);
		glDisable(GL_CULL_FACE);	/* the inside shows through the holes */
	}
	if (lines)
		glLineWidth(3.f);
	if (points)
		glPointSize(8.f);
	if (lighting) {
		static const GLfloat pos[] = { 1.f, 2.f, 3.f, 0.f }, white[] = { 1, 1, 1, 1 }, dim[] = { 0.3f, 0.3f, 0.3f, 1 };

		glEnable(GL_LIGHTING);
		glEnable(GL_LIGHT0);
		glEnable(GL_COLOR_MATERIAL);
		glLightfv(GL_LIGHT0, GL_POSITION, pos);
		glLightfv(GL_LIGHT0, GL_DIFFUSE, white);
		glLightfv(GL_LIGHT0, GL_AMBIENT, dim);
		glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, white);
		glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 40.f);
	}
	if (blend) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glDisable(GL_CULL_FACE);
		if (!zwrite)
			glDepthMask(GL_FALSE);
	}
	if (fog) {
		static const GLfloat fogc[] = { 0.1f, 0.1f, 0.15f, 1.f };

		glEnable(GL_FOG);
		glFogf(GL_FOG_MODE, GL_LINEAR);
		glFogf(GL_FOG_START, 4.f);
		glFogf(GL_FOG_END, 9.f);
		glFogfv(GL_FOG_COLOR, fogc);
	}

	t0 = tlast = now();
	while (!stop && (frames < 0 || nframes < frames)) {
		double t = now();

		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glLoadIdentity();
		glTranslatef(0.f, 0.f, -6.f);
		glRotatef(angle, 1.f, 0.f, 0.f);
		glRotatef(angle * 0.7f, 0.f, 1.f, 0.f);
		glRotatef(angle * 0.3f, 0.f, 0.f, 1.f);
		glScalef(1.4f, 1.4f, 1.4f);
		if (blend)
			glColor4f(1, 1, 1, 0.5f);
		if (points)
			glDrawArrays(GL_POINTS, 0, 24);
		else if (lines)
			glDrawElements(GL_LINES, 24, GL_UNSIGNED_SHORT, edge_idx);
		else
			glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, cube_idx);
		eglSwapBuffers(dpy, surf);
		nframes++;
		angle += 1.5f;
		if (t - tlast >= 2.0) {
			printf("%ld frames in %.1f s: %.1f fps\n", nframes - flast, t - tlast, (nframes - flast) / (t - tlast));
			fflush(stdout);
			tlast = t;
			flast = nframes;
		}
	}
	{
		GLenum e = glGetError();
		double t = now();

		if (e)
			printf("GL error %#x\n", e);
		printf("total %ld frames, %.1f fps\n", nframes, nframes / (t - t0 > 0 ? t - t0 : 1));
	}
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surf);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	return 0;
}
