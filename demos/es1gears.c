/* SPDX-License-Identifier: MIT */
/*
 * es1gears: the classic three gears, GLES 1.1 style (vertex arrays, lit,
 * flat-shaded teeth, smooth inner cylinder). Prints the frame rate every
 * two seconds, like glxgears.
 *
 *   es1gears [-n frames] [-s] [-w]
 *     -n N  stop after N frames    -s  swap interval 0    -w  wireframe-ish (lines)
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

#define PI 3.14159265358979f

static volatile int stop;
static void on_sig(int s) { (void)s; stop = 1; }

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

/* A gear is a list of triangles with per-vertex normals. */
struct gear {
	GLfloat *v, *n;
	int count;
};

struct builder {
	GLfloat *v, *n;
	int cap, count;
	float nx, ny, nz;
};

static void bpush(struct builder *b, float x, float y, float z)
{
	if (b->count >= b->cap) {
		b->cap = b->cap ? b->cap * 2 : 1024;
		b->v = realloc(b->v, (size_t)b->cap * 3 * sizeof(float));
		b->n = realloc(b->n, (size_t)b->cap * 3 * sizeof(float));
	}
	b->v[b->count * 3] = x; b->v[b->count * 3 + 1] = y; b->v[b->count * 3 + 2] = z;
	b->n[b->count * 3] = b->nx; b->n[b->count * 3 + 1] = b->ny; b->n[b->count * 3 + 2] = b->nz;
	b->count++;
}

static void bnormal(struct builder *b, float x, float y, float z)
{
	float l = sqrtf(x * x + y * y + z * z);

	b->nx = x / l; b->ny = y / l; b->nz = z / l;
}

/* quad (as two triangles), counter-clockwise */
static void bquad(struct builder *b, const float *a, const float *bb, const float *c, const float *d)
{
	bpush(b, a[0], a[1], a[2]); bpush(b, bb[0], bb[1], bb[2]); bpush(b, c[0], c[1], c[2]);
	bpush(b, a[0], a[1], a[2]); bpush(b, c[0], c[1], c[2]); bpush(b, d[0], d[1], d[2]);
}

/* after Brian Paul's gear(): inner_radius, outer_radius, width, teeth, tooth_depth */
static struct gear make_gear(float inner, float outer, float width, int teeth, float depth)
{
	struct builder b = { 0 };
	struct gear g;
	float r0 = inner, r1 = outer - depth / 2.f, r2 = outer + depth / 2.f;
	float da = 2.f * PI / teeth / 4.f, hw = width * 0.5f;
	int i;

	for (i = 0; i < teeth; i++) {
		float a = i * 2.f * PI / teeth;
		float c0 = cosf(a), s0 = sinf(a), c1 = cosf(a + da), s1 = sinf(a + da);
		float c2 = cosf(a + 2 * da), s2 = sinf(a + 2 * da), c3 = cosf(a + 3 * da), s3 = sinf(a + 3 * da);
		float c4 = cosf(a + 4 * da), s4 = sinf(a + 4 * da);
		float p[16][3];

		/* front face (z = +hw): ring segment and tooth */
		bnormal(&b, 0, 0, 1);
		{
			float A[3] = { r0 * c0, r0 * s0, hw }, B[3] = { r1 * c0, r1 * s0, hw };
			float C[3] = { r1 * c3, r1 * s3, hw }, D[3] = { r0 * c4, r0 * s4, hw };
			float E[3] = { r1 * c4, r1 * s4, hw };
			float T1[3] = { r2 * c1, r2 * s1, hw }, T2[3] = { r2 * c2, r2 * s2, hw };

			bquad(&b, A, B, C, D);
			bpush(&b, D[0], D[1], D[2]); bpush(&b, C[0], C[1], C[2]); bpush(&b, E[0], E[1], E[2]);
			bquad(&b, B, T1, T2, C);
		}
		/* back face (z = -hw), reversed winding */
		bnormal(&b, 0, 0, -1);
		{
			float A[3] = { r0 * c0, r0 * s0, -hw }, B[3] = { r1 * c0, r1 * s0, -hw };
			float C[3] = { r1 * c3, r1 * s3, -hw }, D[3] = { r0 * c4, r0 * s4, -hw };
			float E[3] = { r1 * c4, r1 * s4, -hw };
			float T1[3] = { r2 * c1, r2 * s1, -hw }, T2[3] = { r2 * c2, r2 * s2, -hw };

			bquad(&b, D, C, B, A);
			bpush(&b, E[0], E[1], E[2]); bpush(&b, C[0], C[1], C[2]); bpush(&b, D[0], D[1], D[2]);
			bquad(&b, C, T2, T1, B);
		}
		/* outward faces of the tooth: 4 quads between front and back */
		{
			float q[5][2] = { { r1 * c0, r1 * s0 }, { r2 * c1, r2 * s1 }, { r2 * c2, r2 * s2 },
					  { r1 * c3, r1 * s3 }, { r1 * c4, r1 * s4 } };
			int k;

			for (k = 0; k < 4; k++) {
				float ux = q[k + 1][0] - q[k][0], uy = q[k + 1][1] - q[k][1];
				float F0[3] = { q[k][0], q[k][1], hw }, B0[3] = { q[k][0], q[k][1], -hw };
				float F1[3] = { q[k + 1][0], q[k + 1][1], hw }, B1[3] = { q[k + 1][0], q[k + 1][1], -hw };

				bnormal(&b, uy, -ux, 0);
				bquad(&b, F0, B0, B1, F1);
			}
		}
		(void)p;
	}
	/* inside cylinder, smooth normals pointing inwards */
	for (i = 0; i < teeth; i++) {
		float a0 = i * 2.f * PI / teeth, a1 = (i + 1) * 2.f * PI / teeth;
		float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);

		bnormal(&b, -c0, -s0, 0);
		bpush(&b, r0 * c0, r0 * s0, -hw);
		bpush(&b, r0 * c0, r0 * s0, hw);
		bnormal(&b, -c1, -s1, 0);
		bpush(&b, r0 * c1, r0 * s1, hw);
		bnormal(&b, -c0, -s0, 0);
		bpush(&b, r0 * c0, r0 * s0, -hw);
		bnormal(&b, -c1, -s1, 0);
		bpush(&b, r0 * c1, r0 * s1, hw);
		bpush(&b, r0 * c1, r0 * s1, -hw);
	}
	g.v = b.v;
	g.n = b.n;
	g.count = b.count;
	return g;
}

static void draw_gear(const struct gear *g, const GLfloat *color, int lines)
{
	glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, color);
	glVertexPointer(3, GL_FLOAT, 0, g->v);
	glNormalPointer(GL_FLOAT, 0, g->n);
	glDrawArrays(lines ? GL_LINES : GL_TRIANGLES, 0, g->count);
}

int main(int argc, char **argv)
{
	static const GLfloat pos[] = { 5.f, 5.f, 10.f, 0.f };
	static const GLfloat red[] = { 0.8f, 0.1f, 0.f, 1.f }, green[] = { 0.f, 0.8f, 0.2f, 1.f }, blue[] = { 0.2f, 0.2f, 1.f, 1.f };
	int frames = -1, interval = 1, lines = 0, i, W, H;
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLSurface surf;
	EGLint n, attribs[] = { EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 16, EGL_NONE };
	struct n72_native_window win = { 0, 0, 0 };
	struct gear g1, g2, g3;
	double t0, tlast;
	long nframes = 0, flast = 0;
	float angle = 0.f, view_rotx = 20.f, view_roty = 30.f;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc) frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-s")) interval = 0;
		else if (!strcmp(argv[i], "-w")) lines = 1;
		else { fprintf(stderr, "usage: es1gears [-n frames] [-s] [-w]\n"); return 2; }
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
	printf("es1gears: %s, %dx%d\n", glGetString(GL_RENDERER), W, H);

	g1 = make_gear(1.f, 4.f, 1.f, 20, 0.7f);
	g2 = make_gear(0.5f, 2.f, 2.f, 10, 0.7f);
	g3 = make_gear(1.3f, 2.f, 0.5f, 10, 0.7f);
	printf("gears: %d + %d + %d vertices\n", g1.count, g2.count, g3.count);

	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	{
		float aspect = (float)H / W;	/* portrait: keep the gears' width */

		glFrustumf(-1.f, 1.f, -aspect, aspect, 5.f, 60.f);
	}
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glTranslatef(0.f, 0.f, -40.f);
	glLightfv(GL_LIGHT0, GL_POSITION, pos);
	glEnable(GL_CULL_FACE);
	glEnable(GL_LIGHTING);
	glEnable(GL_LIGHT0);
	glEnable(GL_DEPTH_TEST);
	glEnable(GL_NORMALIZE);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_NORMAL_ARRAY);
	glClearColor(0.f, 0.f, 0.f, 1.f);

	t0 = tlast = now();
	while (!stop && (frames < 0 || nframes < frames)) {
		double t = now();

		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glPushMatrix();
		glRotatef(view_rotx, 1.f, 0.f, 0.f);
		glRotatef(view_roty, 0.f, 1.f, 0.f);

		glPushMatrix();
		glTranslatef(-3.f, -2.f, 0.f);
		glRotatef(angle, 0.f, 0.f, 1.f);
		draw_gear(&g1, red, lines);
		glPopMatrix();

		glPushMatrix();
		glTranslatef(3.1f, -2.f, 0.f);
		glRotatef(-2.f * angle - 9.f, 0.f, 0.f, 1.f);
		draw_gear(&g2, green, lines);
		glPopMatrix();

		glPushMatrix();
		glTranslatef(-3.1f, 4.2f, 0.f);
		glRotatef(-2.f * angle - 25.f, 0.f, 0.f, 1.f);
		draw_gear(&g3, blue, lines);
		glPopMatrix();

		glPopMatrix();
		eglSwapBuffers(dpy, surf);
		nframes++;
		angle += 2.f;
		if (t - tlast >= 2.0) {
			printf("%ld frames in %.1f seconds = %.3f FPS\n", nframes - flast, t - tlast,
			       (nframes - flast) / (t - tlast));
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
