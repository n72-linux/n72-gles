/* SPDX-License-Identifier: MIT */
/* n72-gles: client vertex arrays and buffer objects. */
#include <stdlib.h>
#include <string.h>
#include "gl_context.h"

static int type_size(GLenum type)
{
	switch (type) {
	case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
	case GL_SHORT: case GL_UNSIGNED_SHORT: return 2;
	case GL_FIXED: case GL_FLOAT: return 4;
	default: return 0;
	}
}

static void set_array(struct gl_array *a, GLint size, GLenum type, GLsizei stride, const void *ptr)
{
	int ts = type_size(type);

	a->size = size;
	a->type = type;
	a->stride = stride;
	a->real_stride = stride ? stride : size * ts;
	a->ptr = ptr;
	a->buffer = gl_cur_int->array_buffer;
}

GL_API void GL_APIENTRY glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
	if (size < 2 || size > 4)
		GL_ERR(GL_INVALID_VALUE);
	if (type != GL_BYTE && type != GL_SHORT && type != GL_FIXED && type != GL_FLOAT)
		GL_ERR(GL_INVALID_ENUM);
	if (stride < 0)
		GL_ERR(GL_INVALID_VALUE);
	set_array(&gl_cur_int->va_vertex, size, type, stride, ptr);
}

GL_API void GL_APIENTRY glNormalPointer(GLenum type, GLsizei stride, const void *ptr)
{
	if (type != GL_BYTE && type != GL_SHORT && type != GL_FIXED && type != GL_FLOAT)
		GL_ERR(GL_INVALID_ENUM);
	if (stride < 0)
		GL_ERR(GL_INVALID_VALUE);
	set_array(&gl_cur_int->va_normal, 3, type, stride, ptr);
}

GL_API void GL_APIENTRY glColorPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
	if (size != 4)
		GL_ERR(GL_INVALID_VALUE);
	if (type != GL_UNSIGNED_BYTE && type != GL_FIXED && type != GL_FLOAT)
		GL_ERR(GL_INVALID_ENUM);
	if (stride < 0)
		GL_ERR(GL_INVALID_VALUE);
	set_array(&gl_cur_int->va_color, size, type, stride, ptr);
}

GL_API void GL_APIENTRY glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
	if (size < 2 || size > 4)
		GL_ERR(GL_INVALID_VALUE);
	if (type != GL_BYTE && type != GL_SHORT && type != GL_FIXED && type != GL_FLOAT)
		GL_ERR(GL_INVALID_ENUM);
	if (stride < 0)
		GL_ERR(GL_INVALID_VALUE);
	set_array(&gl_cur_int->va_tex[gl_cur_int->client_active_texture - GL_TEXTURE0], size, type, stride, ptr);
}

GL_API void GL_APIENTRY glPointSizePointerOES(GLenum type, GLsizei stride, const void *ptr)
{
	if (type != GL_FIXED && type != GL_FLOAT)
		GL_ERR(GL_INVALID_ENUM);
	if (stride < 0)
		GL_ERR(GL_INVALID_VALUE);
	set_array(&gl_cur_int->va_pointsize, 1, type, stride, ptr);
}

static struct gl_array *client_array(GLenum cap)
{
	struct gl_context *c = gl_cur_int;

	switch (cap) {
	case GL_VERTEX_ARRAY: return &c->va_vertex;
	case GL_NORMAL_ARRAY: return &c->va_normal;
	case GL_COLOR_ARRAY: return &c->va_color;
	case GL_TEXTURE_COORD_ARRAY: return &c->va_tex[c->client_active_texture - GL_TEXTURE0];
	case GL_POINT_SIZE_ARRAY_OES: return &c->va_pointsize;
	default: return NULL;
	}
}

GL_API void GL_APIENTRY glEnableClientState(GLenum cap)
{
	struct gl_array *a = client_array(cap);

	if (!a)
		GL_ERR(GL_INVALID_ENUM);
	a->enabled = GL_TRUE;
}

GL_API void GL_APIENTRY glDisableClientState(GLenum cap)
{
	struct gl_array *a = client_array(cap);

	if (!a)
		GL_ERR(GL_INVALID_ENUM);
	a->enabled = GL_FALSE;
}

GL_API void GL_APIENTRY glClientActiveTexture(GLenum t)
{
	if (t < GL_TEXTURE0 || t >= GL_TEXTURE0 + GLES_MAX_TEX_UNITS)
		GL_ERR(GL_INVALID_ENUM);
	gl_cur->client_active_texture = t;
}

/* ------------------------------------------------------------- buffers */

static struct gl_buffer *buffer_lookup_locked(struct gl_context *c, GLuint name)
{
	struct gl_buffer *b;

	for (b = c->sh->buffers[name & 63]; b; b = b->next)
		if (b->name == name)
			return b;
	return NULL;
}

struct gl_buffer *gl_buffer_lookup(struct gl_context *c, GLuint name)
{
	struct gl_buffer *b;

	if (!__atomic_load_n(&c->sh->shared, __ATOMIC_ACQUIRE))
		return buffer_lookup_locked(c, name);
	pthread_mutex_lock(&c->sh->lock);
	b = buffer_lookup_locked(c, name);
	pthread_mutex_unlock(&c->sh->lock);
	return b;
}

/* Resolve an array's pointer when backed by a VBO (a->buffer != 0). */
const void *gl_array_ptr_vbo(struct gl_context *c, const struct gl_array *a)
{
	struct gl_buffer *b = gl_buffer_lookup(c, a->buffer);

	if (!b || !b->data)
		return NULL;
	return (const uint8_t *)b->data + (uintptr_t)a->ptr;
}

void gl_buffers_destroy_all(struct gl_context *c)
{
	int i;

	for (i = 0; i < 64; i++) {
		struct gl_buffer *b = c->sh->buffers[i], *n;

		for (; b; b = n) {
			n = b->next;
			free(b->data);
			free(b);
		}
		c->sh->buffers[i] = NULL;
	}
}

static struct gl_buffer *buffer_create(struct gl_context *c, GLuint name)
{
	struct gl_buffer *b = calloc(1, sizeof(*b));

	if (!b)
		return NULL;
	b->name = name;
	b->usage = GL_STATIC_DRAW;
	b->next = c->sh->buffers[name & 63];
	c->sh->buffers[name & 63] = b;
	return b;
}

GL_API void GL_APIENTRY glGenBuffers(GLsizei n, GLuint *names)
{
	struct gl_context *c = gl_cur;
	int i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	pthread_mutex_lock(&c->sh->lock);
	for (i = 0; i < n; i++) {
		GLuint name = c->sh->next_buffer_name;
		struct gl_buffer *b;

		while (buffer_lookup_locked(c, name))
			name++;
		b = buffer_create(c, name);
		if (!b) {
			pthread_mutex_unlock(&c->sh->lock);
			GL_ERR(GL_OUT_OF_MEMORY);
		}
		b->gen_only = 1;
		c->sh->next_buffer_name = name + 1;
		names[i] = name;
	}
	pthread_mutex_unlock(&c->sh->lock);
}

GL_API GLboolean GL_APIENTRY glIsBuffer(GLuint name)
{
	struct gl_buffer *b = name ? gl_buffer_lookup(gl_cur, name) : NULL;

	return b && !b->gen_only;
}

GL_API void GL_APIENTRY glBindBuffer(GLenum target, GLuint name)
{
	struct gl_context *c = gl_cur;

	if (target != GL_ARRAY_BUFFER && target != GL_ELEMENT_ARRAY_BUFFER)
		GL_ERR(GL_INVALID_ENUM);
	if (name) {
		struct gl_buffer *b = NULL;

		if (!__atomic_load_n(&c->sh->shared, __ATOMIC_ACQUIRE))
			b = buffer_lookup_locked(c, name);
		if (b) {
			b->gen_only = 0;
		} else {
			pthread_mutex_lock(&c->sh->lock);
			b = buffer_lookup_locked(c, name);
			if (!b)
				b = buffer_create(c, name);
			if (b)
				b->gen_only = 0;
			pthread_mutex_unlock(&c->sh->lock);
			if (!b)
				GL_ERR(GL_OUT_OF_MEMORY);
		}
	}
	if (target == GL_ARRAY_BUFFER)
		c->array_buffer = name;
	else
		c->element_buffer = name;
}

GL_API void GL_APIENTRY glDeleteBuffers(GLsizei n, const GLuint *names)
{
	struct gl_context *c = gl_cur;
	int i;

	if (n < 0)
		GL_ERR(GL_INVALID_VALUE);
	pthread_mutex_lock(&c->sh->lock);
	for (i = 0; i < n; i++) {
		struct gl_buffer **pp = &c->sh->buffers[names[i] & 63], *b;

		if (!names[i])
			continue;
		for (; (b = *pp); pp = &b->next)
			if (b->name == names[i])
				break;
		if (!b)
			continue;
		*pp = b->next;
		free(b->data);
		free(b);
		if (names[i] < c->sh->next_buffer_name)
			c->sh->next_buffer_name = names[i];
		for (int m = 0; m < c->sh->nmembers; m++) {
			struct gl_context *mc = c->sh->members[m];

			if (mc->array_buffer == names[i])
				mc->array_buffer = 0;
			if (mc->element_buffer == names[i])
				mc->element_buffer = 0;
			if (mc->va_vertex.buffer == names[i]) mc->va_vertex.buffer = 0;
			if (mc->va_normal.buffer == names[i]) mc->va_normal.buffer = 0;
			if (mc->va_color.buffer == names[i]) mc->va_color.buffer = 0;
			if (mc->va_tex[0].buffer == names[i]) mc->va_tex[0].buffer = 0;
			if (mc->va_tex[1].buffer == names[i]) mc->va_tex[1].buffer = 0;
			if (mc->va_pointsize.buffer == names[i]) mc->va_pointsize.buffer = 0;
		}
	}
	pthread_mutex_unlock(&c->sh->lock);
}

static struct gl_buffer *bound_buffer(GLenum target)
{
	struct gl_context *c = gl_cur;
	GLuint name;

	if (target == GL_ARRAY_BUFFER)
		name = c->array_buffer;
	else if (target == GL_ELEMENT_ARRAY_BUFFER)
		name = c->element_buffer;
	else
		GL_ERR_RET(GL_INVALID_ENUM, NULL);
	if (!name)
		GL_ERR_RET(GL_INVALID_OPERATION, NULL);
	return gl_buffer_lookup(c, name);
}

GL_API void GL_APIENTRY glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
	struct gl_buffer *b = bound_buffer(target);
	void *p;

	if (!b)
		return;
	if (size < 0)
		GL_ERR(GL_INVALID_VALUE);
	if (usage != GL_STATIC_DRAW && usage != GL_DYNAMIC_DRAW)
		GL_ERR(GL_INVALID_ENUM);
	p = realloc(b->data, size ? size : 1);
	if (!p)
		GL_ERR(GL_OUT_OF_MEMORY);
	b->data = p;
	b->size = size;
	b->usage = usage;
	if (data)
		memcpy(p, data, size);
	else
		memset(p, 0, size);
}

GL_API void GL_APIENTRY glBufferSubData(GLenum target, GLintptr off, GLsizeiptr size, const void *data)
{
	struct gl_buffer *b = bound_buffer(target);

	if (!b)
		return;
	if (off < 0 || size < 0 || off + size > b->size)
		GL_ERR(GL_INVALID_VALUE);
	memcpy((uint8_t *)b->data + off, data, size);
}

GL_API void GL_APIENTRY glGetBufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
	struct gl_buffer *b = bound_buffer(target);

	if (!b)
		return;
	switch (pname) {
	case GL_BUFFER_SIZE: *params = (GLint)b->size; break;
	case GL_BUFFER_USAGE: *params = b->usage; break;
	default: GL_ERR(GL_INVALID_ENUM);
	}
}
