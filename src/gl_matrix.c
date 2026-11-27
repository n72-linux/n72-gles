/* SPDX-License-Identifier: MIT */
/* n72-gles: matrix stacks (column-major, as GL). */
#include <math.h>
#include <string.h>
#include "gl_context.h"

void mat4_identity(mat4 m)
{
	memset(m, 0, sizeof(mat4));
	m[0] = m[5] = m[10] = m[15] = 1.f;
}

int mat4_is_identity(const mat4 m)
{
	static const mat4 id = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

	return !memcmp(m, id, sizeof(mat4));
}

/*
 * out = a * b (column major: out[col][row]), writing straight to out when
 * it does not alias a or b (avoids a 64-byte stack buffer, memcpy and canary).
 * A column's four results are made side by side: the ARM1176's VFP takes a
 * multiply-add a cycle but has its result eight later, and one element after
 * the other (each a chain of four) left it waiting. The same products and
 * sums, in the same order.
 */
static void mat4_mul_noalias(float *restrict out, const float *restrict a, const float *restrict b)
{
	int i;

	for (i = 0; i < 16; i += 4) {	/* column of b */
		float b0 = b[i], b1 = b[i + 1], b2 = b[i + 2], b3 = b[i + 3];
		float o0 = a[0] * b0, o1 = a[1] * b0, o2 = a[2] * b0, o3 = a[3] * b0;

		o0 += a[4] * b1; o1 += a[5] * b1; o2 += a[6] * b1; o3 += a[7] * b1;
		o0 += a[8] * b2; o1 += a[9] * b2; o2 += a[10] * b2; o3 += a[11] * b2;
		o0 += a[12] * b3; o1 += a[13] * b3; o2 += a[14] * b3; o3 += a[15] * b3;
		out[i] = o0; out[i + 1] = o1; out[i + 2] = o2; out[i + 3] = o3;
	}
}

void mat4_mul(mat4 out, const mat4 a, const mat4 b)
{
	mat4 t;

	mat4_mul_noalias(t, a, b);
	memcpy(out, t, sizeof(t));
}

void mat4_xform4(const mat4 m, const float *v, float *out)
{
	out[0] = m[0] * v[0] + m[4] * v[1] + m[8] * v[2] + m[12] * v[3];
	out[1] = m[1] * v[0] + m[5] * v[1] + m[9] * v[2] + m[13] * v[3];
	out[2] = m[2] * v[0] + m[6] * v[1] + m[10] * v[2] + m[14] * v[3];
	out[3] = m[3] * v[0] + m[7] * v[1] + m[11] * v[2] + m[15] * v[3];
}

static float *cur_matrix(struct gl_context *c)
{
	switch (c->matrix_mode) {
	case GL_PROJECTION:
		c->proj_dirty = 1;
		return c->proj[c->proj_sp];
	case GL_TEXTURE: {
		int u = c->active_texture - GL_TEXTURE0;

		c->tex_identity[u] = -1;
		return c->tex[u][c->tex_sp[u]];
	}
	default:
		c->mv_dirty = 1;
		return c->mv[c->mv_sp];
	}
}

/* Inverse-transpose of the upper 3x3 of m (for normals) and the scale it applies. */
static void mv_normal_matrix(struct gl_context *c)
{
	const float *m = c->mv[c->mv_sp];
	float a = m[0], b = m[4], cc = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
	float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
	float det = a * A + b * B + cc * C;
	float inv = det != 0.f ? 1.f / det : 0.f;
	float *n = c->mv_inv3;

	/* inverse (cofactor^T / det), then transpose -> cofactor / det, stored row major */
	n[0] = A * inv;			n[1] = B * inv;			n[2] = C * inv;
	n[3] = -(b * i - cc * h) * inv;	n[4] = (a * i - cc * g) * inv;	n[5] = -(a * h - b * g) * inv;
	n[6] = (b * f - cc * e) * inv;	n[7] = -(a * f - cc * d) * inv;	n[8] = (a * e - b * d) * inv;
	/* GL_RESCALE_NORMAL: 1 / length of a transformed unit normal (row 2 of the inverse transpose) */
	{
		float l = sqrtf(n[6] * n[6] + n[7] * n[7] + n[8] * n[8]);

		c->mv_scale = l > 0.f ? 1.f / l : 1.f;
	}
}

void gl_update_mv_derived(struct gl_context *c)
{
	mv_normal_matrix(c);
	c->mv_identity = mat4_is_identity(c->mv[c->mv_sp]);
	c->mv_derived_dirty = 0;
}

/*
 * A 2D game changes the modelview for nearly every draw (a hundred times a
 * frame) under a projection from glOrthof: a scale and a translation, for
 * which the product takes 24 multiplications instead of 64 (the terms left
 * out are products with the matrix's zeros). What only lighting, fog and
 * clip planes need of the modelview is left for them to ask for
 * (gl_mv_derived).
 */
void gl_update_matrices(struct gl_context *c)
{
	uint8_t rot = c->target ? c->target->rot : 0;

	if (c->mv_dirty || c->proj_dirty || c->mvp_rot != rot) {
		const float *p = c->proj[c->proj_sp], *m = c->mv[c->mv_sp];

		if (c->proj_dirty)
			c->proj_scale_only = p[1] == 0.f && p[2] == 0.f && p[3] == 0.f && p[4] == 0.f &&
					     p[6] == 0.f && p[7] == 0.f && p[8] == 0.f && p[9] == 0.f &&
					     p[11] == 0.f && p[15] == 1.f;
		if (c->proj_scale_only) {
			float *o = c->mvp;
			int i;

			for (i = 0; i < 16; i += 4) {
				float w = m[i + 3];

				o[i] = p[0] * m[i] + p[12] * w;
				o[i + 1] = p[5] * m[i + 1] + p[13] * w;
				o[i + 2] = p[10] * m[i + 2] + p[14] * w;
				o[i + 3] = w;
			}
		} else {
			mat4_mul_noalias(c->mvp, p, m);
		}
		if (rot) {
			float *o = c->mvp;
			int i;

			for (i = 0; i < 16; i += 4) {
				float x = o[i], y = o[i + 1];

				if (rot == 1) {
					o[i] = y;
					o[i + 1] = -x;
				} else if (rot == 2) {
					o[i] = -x;
					o[i + 1] = -y;
				} else {
					o[i] = -y;
					o[i + 1] = x;
				}
			}
		}
		if (c->mv_dirty)
			c->mv_derived_dirty = 1;
		c->mv_dirty = c->proj_dirty = 0;
		c->mvp_rot = rot;
	}
	if (c->tex_identity[0] < 0)
		c->tex_identity[0] = mat4_is_identity(c->tex[0][c->tex_sp[0]]);
	if (c->tex_identity[1] < 0)
		c->tex_identity[1] = mat4_is_identity(c->tex[1][c->tex_sp[1]]);
}

/* ------------------------------------------------------------ GL API */

GL_API void GL_APIENTRY glMatrixMode(GLenum mode)
{
	if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur_int->matrix_mode = mode;
}

GL_API void GL_APIENTRY glLoadIdentity(void)
{
	mat4_identity(cur_matrix(gl_cur_int));
}

GL_API void GL_APIENTRY glLoadMatrixf(const GLfloat *m)
{
	memcpy(cur_matrix(gl_cur_int), m, sizeof(mat4));
}

GL_API void GL_APIENTRY glMultMatrixf(const GLfloat *m)
{
	float *cm = cur_matrix(gl_cur_int);

	mat4_mul(cm, cm, m);
}

GL_API void GL_APIENTRY glPushMatrix(void)
{
	struct gl_context *c = gl_cur_int;

	switch (c->matrix_mode) {
	case GL_PROJECTION:
		if (c->proj_sp + 1 >= GLES_PROJ_STACK)
			GL_ERR(GL_STACK_OVERFLOW);
		memcpy(c->proj[c->proj_sp + 1], c->proj[c->proj_sp], sizeof(mat4));
		c->proj_sp++;
		break;
	case GL_TEXTURE: {
		int u = c->active_texture - GL_TEXTURE0;

		if (c->tex_sp[u] + 1 >= GLES_TEX_STACK)
			GL_ERR(GL_STACK_OVERFLOW);
		memcpy(c->tex[u][c->tex_sp[u] + 1], c->tex[u][c->tex_sp[u]], sizeof(mat4));
		c->tex_sp[u]++;
		break;
	}
	default:
		if (c->mv_sp + 1 >= GLES_MV_STACK)
			GL_ERR(GL_STACK_OVERFLOW);
		memcpy(c->mv[c->mv_sp + 1], c->mv[c->mv_sp], sizeof(mat4));
		c->mv_sp++;
		break;
	}
}

GL_API void GL_APIENTRY glPopMatrix(void)
{
	struct gl_context *c = gl_cur_int;

	switch (c->matrix_mode) {
	case GL_PROJECTION:
		if (c->proj_sp == 0)
			GL_ERR(GL_STACK_UNDERFLOW);
		c->proj_sp--;
		c->proj_dirty = 1;
		break;
	case GL_TEXTURE: {
		int u = c->active_texture - GL_TEXTURE0;

		if (c->tex_sp[u] == 0)
			GL_ERR(GL_STACK_UNDERFLOW);
		c->tex_sp[u]--;
		c->tex_identity[u] = -1;
		break;
	}
	default:
		if (c->mv_sp == 0)
			GL_ERR(GL_STACK_UNDERFLOW);
		c->mv_sp--;
		c->mv_dirty = 1;
		break;
	}
}

GL_API void GL_APIENTRY glTranslatef(GLfloat x, GLfloat y, GLfloat z)
{
	float *m = cur_matrix(gl_cur_int);

	m[12] += m[0] * x + m[4] * y + m[8] * z;
	m[13] += m[1] * x + m[5] * y + m[9] * z;
	m[14] += m[2] * x + m[6] * y + m[10] * z;
	m[15] += m[3] * x + m[7] * y + m[11] * z;
}

GL_API void GL_APIENTRY glScalef(GLfloat x, GLfloat y, GLfloat z)
{
	float *m = cur_matrix(gl_cur_int);
	int i;

	for (i = 0; i < 4; i++) {
		m[i] *= x;
		m[4 + i] *= y;
		m[8 + i] *= z;
	}
}

GL_API void GL_APIENTRY glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
	float len = sqrtf(x * x + y * y + z * z);
	float a = angle * (3.14159265358979f / 180.f), s = sinf(a), cc = cosf(a), t;
	float r[11];

	if (len == 0.f)
		return;
	x /= len; y /= len; z /= len;
	t = 1.f - cc;
	r[0] = x * x * t + cc;	r[4] = x * y * t - z * s;	r[8] = x * z * t + y * s;
	r[1] = y * x * t + z * s;	r[5] = y * y * t + cc;	r[9] = y * z * t - x * s;
	r[2] = x * z * t - y * s;	r[6] = y * z * t + x * s;	r[10] = z * z * t + cc;
	/*
	 * current * r: r's fourth row and column are (0 0 0 1), so the first
	 * three columns are combinations of the current ones and the fourth
	 * stays (36 multiplications instead of the general product's 64).
	 */
	{
		float *m = cur_matrix(gl_cur_int);
		float c0[4], c1[4], c2[4];
		int j;

		for (j = 0; j < 4; j++) {
			c0[j] = m[j] * r[0] + m[4 + j] * r[1] + m[8 + j] * r[2];
			c1[j] = m[j] * r[4] + m[4 + j] * r[5] + m[8 + j] * r[6];
			c2[j] = m[j] * r[8] + m[4 + j] * r[9] + m[8 + j] * r[10];
		}
		memcpy(m, c0, sizeof(c0));
		memcpy(m + 4, c1, sizeof(c1));
		memcpy(m + 8, c2, sizeof(c2));
	}
}

GL_API void GL_APIENTRY glFrustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f)
{
	mat4 m;

	if (n <= 0.f || f <= 0.f || l == r || b == t || n == f)
		GL_ERR(GL_INVALID_VALUE);
	memset(m, 0, sizeof(m));
	m[0] = 2.f * n / (r - l);
	m[5] = 2.f * n / (t - b);
	m[8] = (r + l) / (r - l);
	m[9] = (t + b) / (t - b);
	m[10] = -(f + n) / (f - n);
	m[11] = -1.f;
	m[14] = -2.f * f * n / (f - n);
	glMultMatrixf(m);
}

GL_API void GL_APIENTRY glOrthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f)
{
	mat4 m;

	if (l == r || b == t || n == f)
		GL_ERR(GL_INVALID_VALUE);
	memset(m, 0, sizeof(m));
	m[0] = 2.f / (r - l);
	m[5] = 2.f / (t - b);
	m[10] = -2.f / (f - n);
	m[12] = -(r + l) / (r - l);
	m[13] = -(t + b) / (t - b);
	m[14] = -(f + n) / (f - n);
	m[15] = 1.f;
	glMultMatrixf(m);
}

/* fixed-point variants */
GL_API void GL_APIENTRY glLoadMatrixx(const GLfixed *m)
{
	float *f = cur_matrix(gl_cur_int);	/* (straight in: games load one a draw) */
	int i;

	for (i = 0; i < 16; i += 4) {	/* four at a time: the conversions overlap (see mat4_mul) */
		float f0 = (float)m[i], f1 = (float)m[i + 1], f2 = (float)m[i + 2], f3 = (float)m[i + 3];

		f[i] = f0 * (1.0f / 65536.0f);
		f[i + 1] = f1 * (1.0f / 65536.0f);
		f[i + 2] = f2 * (1.0f / 65536.0f);
		f[i + 3] = f3 * (1.0f / 65536.0f);
	}
}

GL_API void GL_APIENTRY glMultMatrixx(const GLfixed *m)
{
	mat4 f;
	int i;

	for (i = 0; i < 16; i++)
		f[i] = X_TO_F(m[i]);
	glMultMatrixf(f);
}

GL_API void GL_APIENTRY glTranslatex(GLfixed x, GLfixed y, GLfixed z)
{
	glTranslatef(X_TO_F(x), X_TO_F(y), X_TO_F(z));
}

GL_API void GL_APIENTRY glScalex(GLfixed x, GLfixed y, GLfixed z)
{
	glScalef(X_TO_F(x), X_TO_F(y), X_TO_F(z));
}

GL_API void GL_APIENTRY glRotatex(GLfixed a, GLfixed x, GLfixed y, GLfixed z)
{
	glRotatef(X_TO_F(a), X_TO_F(x), X_TO_F(y), X_TO_F(z));
}

GL_API void GL_APIENTRY glFrustumx(GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f)
{
	glFrustumf(X_TO_F(l), X_TO_F(r), X_TO_F(b), X_TO_F(t), X_TO_F(n), X_TO_F(f));
}

GL_API void GL_APIENTRY glOrthox(GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f)
{
	glOrthof(X_TO_F(l), X_TO_F(r), X_TO_F(b), X_TO_F(t), X_TO_F(n), X_TO_F(f));
}
