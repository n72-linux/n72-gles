/* SPDX-License-Identifier: MIT */
/*
 * es1cube: a textured, lit, spinning cube. Prints the frame rate every
 * two seconds.
 *
 *   es1cube [-n frames] [-s] [-t] [-l] [-b] [-f]
 *     -n N  stop after N frames (default: run until killed)
 *     -s    swap interval 0
 *     -t    no texture      -l  no lighting     -b  blend (translucent cube)
 *     -f    fog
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

static GLuint make_texture(void)
{
	static GLubyte img[64 * 64 * 4];
	GLuint t;
	int x, y;

	for (y = 0; y < 64; y++)
		for (x = 0; x < 64; x++) {
			GLubyte *p = img + (y * 64 + x) * 4;
			int c = ((x >> 3) ^ (y >> 3)) & 1;
			int border = x < 2 || y < 2 || x > 61 || y > 61;

			p[0] = border ? 255 : c ? 230 : 40;
			p[1] = border ? 40 : c ? 230 : 40;
			p[2] = border ? 40 : c ? 230 : 120;
			p[3] = 255;
		}
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
	return t;
}

int main(int argc, char **argv)
{
	int frames = -1, interval = 1, texture = 1, lighting = 1, blend = 0, fog = 0, i, W, H;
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
		else { fprintf(stderr, "usage: es1cube [-n frames] [-s] [-t] [-l] [-b] [-f]\n"); return 2; }
	}
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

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
	printf("es1cube: %s, %dx%d\n", glGetString(GL_RENDERER), W, H);

	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	{
		float aspect = (float)W / H, nr = 1.f;

		glFrustumf(-nr * aspect, nr * aspect, -nr, nr, 2.f, 20.f);
	}
	glMatrixMode(GL_MODELVIEW);
	glClearColor(0.1f, 0.1f, 0.15f, 1.f);
	glEnable(GL_DEPTH_TEST);
	glEnable(GL_CULL_FACE);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_NORMAL_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glVertexPointer(3, GL_FLOAT, 0, cube_verts);
	glNormalPointer(GL_FLOAT, 0, cube_norms);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, cube_cols);
	if (texture) {
		make_texture();
		glEnable(GL_TEXTURE_2D);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, 0, cube_uv);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	}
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
