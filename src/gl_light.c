/* SPDX-License-Identifier: MIT */
/* n72-gles: lighting, materials, fog parameters, current colour/normal. */
#include <math.h>
#include <string.h>
#include "gl_context.h"

void gl_light_init(struct gl_context *c)
{
	int i;

	for (i = 0; i < GLES_MAX_LIGHTS; i++) {
		struct gl_light *l = &c->light[i];

		memset(l, 0, sizeof(*l));
		l->ambient[3] = 1.f;
		if (i == 0) {
			l->diffuse[0] = l->diffuse[1] = l->diffuse[2] = l->diffuse[3] = 1.f;
			l->specular[0] = l->specular[1] = l->specular[2] = l->specular[3] = 1.f;
		} else {
			l->diffuse[3] = l->specular[3] = 1.f;
		}
		l->position[2] = 1.f;		/* (0, 0, 1, 0): directional along +z */
		l->spot_dir[2] = -1.f;
		l->spot_cutoff = 180.f;
		l->spot_cos = -1.f;
		l->att[0] = 1.f;
	}
	c->mat.ambient[0] = c->mat.ambient[1] = c->mat.ambient[2] = 0.2f; c->mat.ambient[3] = 1.f;
	c->mat.diffuse[0] = c->mat.diffuse[1] = c->mat.diffuse[2] = 0.8f; c->mat.diffuse[3] = 1.f;
	c->mat.specular[3] = 1.f;
	c->mat.emission[3] = 1.f;
	c->mat.shininess = 0.f;
}

/*
 * Lit colour of one vertex (GL ES 1.1 section 2.12.1). eye_pos/eye_nrm are
 * in eye space, eye_nrm normalised (or not: GL_NORMALIZE handled by the
 * caller). base_color is the current/array colour (for GL_COLOR_MATERIAL).
 */
void gl_light_vertex(struct gl_context *c, const float *P, const float *N,
		     const float *base_color, float *out)
{
	const float *ma = c->mat.ambient, *md = c->mat.diffuse;
	float r, g, b, a;
	int i;

	if (c->en_color_material) {	/* GL_AMBIENT_AND_DIFFUSE is the only mode in ES */
		ma = base_color;
		md = base_color;
	}
	r = c->mat.emission[0] + ma[0] * c->light_model_ambient[0];
	g = c->mat.emission[1] + ma[1] * c->light_model_ambient[1];
	b = c->mat.emission[2] + ma[2] * c->light_model_ambient[2];
	a = md[3];

	for (i = 0; i < GLES_MAX_LIGHTS; i++) {
		const struct gl_light *l = &c->light[i];
		float L[3], len, att = 1.f, spot = 1.f, ndotl, f;

		if (!c->light_on[i])
			continue;
		if (l->position[3] == 0.f) {
			/* directional: already normalised when set */
			L[0] = l->position[0]; L[1] = l->position[1]; L[2] = l->position[2];
		} else {
			float d2;

			L[0] = l->position[0] - P[0];
			L[1] = l->position[1] - P[1];
			L[2] = l->position[2] - P[2];
			d2 = L[0] * L[0] + L[1] * L[1] + L[2] * L[2];
			len = sqrtf(d2);
			if (len > 0.f) {
				float il = 1.f / len;

				L[0] *= il; L[1] *= il; L[2] *= il;
			}
			att = 1.f / (l->att[0] + l->att[1] * len + l->att[2] * d2);
			if (l->spot_cutoff != 180.f) {
				float sd = -(L[0] * l->spot_dir[0] + L[1] * l->spot_dir[1] + L[2] * l->spot_dir[2]);

				if (sd < l->spot_cos)
					continue;
				spot = powf(sd, l->spot_exp);
			}
		}
		f = att * spot;
		r += f * ma[0] * l->ambient[0];
		g += f * ma[1] * l->ambient[1];
		b += f * ma[2] * l->ambient[2];
		ndotl = N[0] * L[0] + N[1] * L[1] + N[2] * L[2];
		if (ndotl > 0.f) {
			float H[3], ndoth, spec;

			r += f * ndotl * md[0] * l->diffuse[0];
			g += f * ndotl * md[1] * l->diffuse[1];
			b += f * ndotl * md[2] * l->diffuse[2];
			/* half vector with the viewer at infinity along +z (ES: non-local viewer) */
			H[0] = L[0]; H[1] = L[1]; H[2] = L[2] + 1.f;
			ndoth = N[0] * H[0] + N[1] * H[1] + N[2] * H[2];
			if (ndoth > 0.f) {
				float hl = sqrtf(H[0] * H[0] + H[1] * H[1] + H[2] * H[2]);

				ndoth /= hl;
				spec = c->mat.shininess > 0.f ? powf(ndoth, c->mat.shininess) : 1.f;
				spec *= f;
				r += spec * c->mat.specular[0] * l->specular[0];
				g += spec * c->mat.specular[1] * l->specular[1];
				b += spec * c->mat.specular[2] * l->specular[2];
			}
		}
	}
	out[0] = clampf(r, 0.f, 1.f);
	out[1] = clampf(g, 0.f, 1.f);
	out[2] = clampf(b, 0.f, 1.f);
	out[3] = clampf(a, 0.f, 1.f);
}

/* ------------------------------------------------------------- GL API */

GL_API void GL_APIENTRY glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
	gl_cur->color[0] = r; gl_cur->color[1] = g; gl_cur->color[2] = b; gl_cur->color[3] = a;
}

GL_API void GL_APIENTRY glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a)
{
	glColor4f(r / 255.f, g / 255.f, b / 255.f, a / 255.f);
}

GL_API void GL_APIENTRY glColor4x(GLfixed r, GLfixed g, GLfixed b, GLfixed a)
{
	glColor4f(X_TO_F(r), X_TO_F(g), X_TO_F(b), X_TO_F(a));
}

GL_API void GL_APIENTRY glNormal3f(GLfloat x, GLfloat y, GLfloat z)
{
	gl_cur->normal[0] = x; gl_cur->normal[1] = y; gl_cur->normal[2] = z;
}

GL_API void GL_APIENTRY glNormal3x(GLfixed x, GLfixed y, GLfixed z)
{
	glNormal3f(X_TO_F(x), X_TO_F(y), X_TO_F(z));
}

GL_API void GL_APIENTRY glMultiTexCoord4f(GLenum t, GLfloat s, GLfloat tt, GLfloat r, GLfloat q)
{
	int u = t - GL_TEXTURE0;

	if (u < 0 || u >= GLES_MAX_TEX_UNITS)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur->texcoord[u][0] = s; gl_cur->texcoord[u][1] = tt;
	gl_cur->texcoord[u][2] = r; gl_cur->texcoord[u][3] = q;
}

GL_API void GL_APIENTRY glMultiTexCoord4x(GLenum t, GLfixed s, GLfixed tt, GLfixed r, GLfixed q)
{
	glMultiTexCoord4f(t, X_TO_F(s), X_TO_F(tt), X_TO_F(r), X_TO_F(q));
}

GL_API void GL_APIENTRY glLightfv(GLenum light, GLenum pname, const GLfloat *v)
{
	struct gl_context *c = gl_cur;
	struct gl_light *l;
	int i = light - GL_LIGHT0;

	if (i < 0 || i >= GLES_MAX_LIGHTS)
		GL_ERR(GL_INVALID_ENUM);
	l = &c->light[i];
	switch (pname) {
	case GL_AMBIENT: memcpy(l->ambient, v, 16); break;
	case GL_DIFFUSE: memcpy(l->diffuse, v, 16); break;
	case GL_SPECULAR: memcpy(l->specular, v, 16); break;
	case GL_POSITION: {
		/* transformed by the current modelview matrix into eye space */
		float p[4];

		mat4_xform4(c->mv[c->mv_sp], v, p);
		if (p[3] == 0.f) {
			float len = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);

			if (len > 0.f) {
				p[0] /= len; p[1] /= len; p[2] /= len;
			}
		}
		memcpy(l->position, p, 16);
		break;
	}
	case GL_SPOT_DIRECTION: {
		const float *m = c->mv[c->mv_sp];
		float d[3], len;

		d[0] = m[0] * v[0] + m[4] * v[1] + m[8] * v[2];
		d[1] = m[1] * v[0] + m[5] * v[1] + m[9] * v[2];
		d[2] = m[2] * v[0] + m[6] * v[1] + m[10] * v[2];
		len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
		if (len > 0.f) {
			d[0] /= len; d[1] /= len; d[2] /= len;
		}
		memcpy(l->spot_dir, d, 12);
		break;
	}
	case GL_SPOT_EXPONENT:
		if (v[0] < 0.f || v[0] > 128.f)
			GL_ERR(GL_INVALID_VALUE);
		l->spot_exp = v[0];
		break;
	case GL_SPOT_CUTOFF:
		if ((v[0] < 0.f || v[0] > 90.f) && v[0] != 180.f)
			GL_ERR(GL_INVALID_VALUE);
		l->spot_cutoff = v[0];
		l->spot_cos = v[0] == 180.f ? -1.f : cosf(v[0] * (3.14159265f / 180.f));
		break;
	case GL_CONSTANT_ATTENUATION:
		if (v[0] < 0.f) GL_ERR(GL_INVALID_VALUE);
		l->att[0] = v[0]; break;
	case GL_LINEAR_ATTENUATION:
		if (v[0] < 0.f) GL_ERR(GL_INVALID_VALUE);
		l->att[1] = v[0]; break;
	case GL_QUADRATIC_ATTENUATION:
		if (v[0] < 0.f) GL_ERR(GL_INVALID_VALUE);
		l->att[2] = v[0]; break;
	default:
		GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glLightf(GLenum light, GLenum pname, GLfloat v)
{
	if (pname == GL_AMBIENT || pname == GL_DIFFUSE || pname == GL_SPECULAR ||
	    pname == GL_POSITION || pname == GL_SPOT_DIRECTION)
		GL_ERR(GL_INVALID_ENUM);
	glLightfv(light, pname, &v);
}

static int light_count(GLenum pname)
{
	switch (pname) {
	case GL_AMBIENT: case GL_DIFFUSE: case GL_SPECULAR: case GL_POSITION: return 4;
	case GL_SPOT_DIRECTION: return 3;
	default: return 1;
	}
}

GL_API void GL_APIENTRY glLightxv(GLenum light, GLenum pname, const GLfixed *v)
{
	float f[4];
	int i, n = light_count(pname);

	for (i = 0; i < n; i++)
		f[i] = X_TO_F(v[i]);
	glLightfv(light, pname, f);
}

GL_API void GL_APIENTRY glLightx(GLenum light, GLenum pname, GLfixed v)
{
	glLightf(light, pname, X_TO_F(v));
}

GL_API void GL_APIENTRY glGetLightfv(GLenum light, GLenum pname, GLfloat *v)
{
	struct gl_light *l;
	int i = light - GL_LIGHT0;

	if (i < 0 || i >= GLES_MAX_LIGHTS)
		GL_ERR(GL_INVALID_ENUM);
	l = &gl_cur->light[i];
	switch (pname) {
	case GL_AMBIENT: memcpy(v, l->ambient, 16); break;
	case GL_DIFFUSE: memcpy(v, l->diffuse, 16); break;
	case GL_SPECULAR: memcpy(v, l->specular, 16); break;
	case GL_POSITION: memcpy(v, l->position, 16); break;
	case GL_SPOT_DIRECTION: memcpy(v, l->spot_dir, 12); break;
	case GL_SPOT_EXPONENT: v[0] = l->spot_exp; break;
	case GL_SPOT_CUTOFF: v[0] = l->spot_cutoff; break;
	case GL_CONSTANT_ATTENUATION: v[0] = l->att[0]; break;
	case GL_LINEAR_ATTENUATION: v[0] = l->att[1]; break;
	case GL_QUADRATIC_ATTENUATION: v[0] = l->att[2]; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glGetLightxv(GLenum light, GLenum pname, GLfixed *v)
{
	float f[4] = { 0 };
	GLenum err = gl_cur->error;
	int i, n = light_count(pname);

	glGetLightfv(light, pname, f);
	if (gl_cur->error != err)
		return;
	for (i = 0; i < n; i++)
		v[i] = gl_f2x(f[i]);
}

GL_API void GL_APIENTRY glLightModelfv(GLenum pname, const GLfloat *v)
{
	switch (pname) {
	case GL_LIGHT_MODEL_AMBIENT: memcpy(gl_cur->light_model_ambient, v, 16); break;
	case GL_LIGHT_MODEL_TWO_SIDE: gl_cur->light_two_side = v[0] != 0.f; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glLightModelf(GLenum pname, GLfloat v)
{
	if (pname != GL_LIGHT_MODEL_TWO_SIDE)
		GL_ERR(GL_INVALID_ENUM);
	glLightModelfv(pname, &v);
}

GL_API void GL_APIENTRY glLightModelxv(GLenum pname, const GLfixed *v)
{
	float f[4] = { X_TO_F(v[0]), 0, 0, 0 };

	if (pname == GL_LIGHT_MODEL_AMBIENT) {
		f[1] = X_TO_F(v[1]); f[2] = X_TO_F(v[2]); f[3] = X_TO_F(v[3]);
	}
	glLightModelfv(pname, f);
}

GL_API void GL_APIENTRY glLightModelx(GLenum pname, GLfixed v)
{
	glLightModelf(pname, X_TO_F(v));
}

GL_API void GL_APIENTRY glMaterialfv(GLenum face, GLenum pname, const GLfloat *v)
{
	struct gl_material *m = &gl_cur->mat;

	if (face != GL_FRONT_AND_BACK)
		GL_ERR(GL_INVALID_ENUM);
	switch (pname) {
	case GL_AMBIENT: memcpy(m->ambient, v, 16); break;
	case GL_DIFFUSE: memcpy(m->diffuse, v, 16); break;
	case GL_SPECULAR: memcpy(m->specular, v, 16); break;
	case GL_EMISSION: memcpy(m->emission, v, 16); break;
	case GL_SHININESS:
		if (v[0] < 0.f || v[0] > 128.f)
			GL_ERR(GL_INVALID_VALUE);
		m->shininess = v[0];
		break;
	case GL_AMBIENT_AND_DIFFUSE: memcpy(m->ambient, v, 16); memcpy(m->diffuse, v, 16); break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glMaterialf(GLenum face, GLenum pname, GLfloat v)
{
	if (pname != GL_SHININESS)
		GL_ERR(GL_INVALID_ENUM);
	glMaterialfv(face, pname, &v);
}

GL_API void GL_APIENTRY glMaterialxv(GLenum face, GLenum pname, const GLfixed *v)
{
	float f[4];
	int i, n = pname == GL_SHININESS ? 1 : 4;

	for (i = 0; i < n; i++)
		f[i] = X_TO_F(v[i]);
	glMaterialfv(face, pname, f);
}

GL_API void GL_APIENTRY glMaterialx(GLenum face, GLenum pname, GLfixed v)
{
	glMaterialf(face, pname, X_TO_F(v));
}

GL_API void GL_APIENTRY glGetMaterialfv(GLenum face, GLenum pname, GLfloat *v)
{
	struct gl_material *m = &gl_cur->mat;

	if (face != GL_FRONT && face != GL_BACK)
		GL_ERR(GL_INVALID_ENUM);
	switch (pname) {
	case GL_AMBIENT: memcpy(v, m->ambient, 16); break;
	case GL_DIFFUSE: memcpy(v, m->diffuse, 16); break;
	case GL_SPECULAR: memcpy(v, m->specular, 16); break;
	case GL_EMISSION: memcpy(v, m->emission, 16); break;
	case GL_SHININESS: v[0] = m->shininess; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glGetMaterialxv(GLenum face, GLenum pname, GLfixed *v)
{
	float f[4] = { 0 };
	GLenum err = gl_cur->error;
	int i, n = pname == GL_SHININESS ? 1 : 4;

	glGetMaterialfv(face, pname, f);
	if (gl_cur->error != err)
		return;
	for (i = 0; i < n; i++)
		v[i] = gl_f2x(f[i]);
}

/* --------------------------------------------------------------- fog */

GL_API void GL_APIENTRY glFogfv(GLenum pname, const GLfloat *v)
{
	struct gl_context *c = gl_cur;

	switch (pname) {
	case GL_FOG_MODE:
		if (v[0] != GL_LINEAR && v[0] != GL_EXP && v[0] != GL_EXP2)
			GL_ERR(GL_INVALID_ENUM);
		c->fog_mode = (GLenum)v[0];
		break;
	case GL_FOG_DENSITY:
		if (v[0] < 0.f)
			GL_ERR(GL_INVALID_VALUE);
		c->fog_density = v[0];
		break;
	case GL_FOG_START: c->fog_start = v[0]; break;
	case GL_FOG_END: c->fog_end = v[0]; break;
	case GL_FOG_COLOR:
		c->fog_color[0] = clampf(v[0], 0.f, 1.f); c->fog_color[1] = clampf(v[1], 0.f, 1.f);
		c->fog_color[2] = clampf(v[2], 0.f, 1.f); c->fog_color[3] = clampf(v[3], 0.f, 1.f);
		break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}

GL_API void GL_APIENTRY glFogf(GLenum pname, GLfloat v)
{
	if (pname == GL_FOG_COLOR)
		GL_ERR(GL_INVALID_ENUM);
	glFogfv(pname, &v);
}

GL_API void GL_APIENTRY glFogxv(GLenum pname, const GLfixed *v)
{
	float f[4];

	if (pname == GL_FOG_MODE) {
		f[0] = (float)v[0];
	} else {
		f[0] = X_TO_F(v[0]);
		if (pname == GL_FOG_COLOR) {
			f[1] = X_TO_F(v[1]); f[2] = X_TO_F(v[2]); f[3] = X_TO_F(v[3]);
		}
	}
	glFogfv(pname, f);
}

GL_API void GL_APIENTRY glFogx(GLenum pname, GLfixed v)
{
	float f = pname == GL_FOG_MODE ? (float)v : X_TO_F(v);

	glFogf(pname, f);
}
