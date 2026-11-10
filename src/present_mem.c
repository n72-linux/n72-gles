/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: host presentation: buffers in malloc memory; eglSwapBuffers
 * writes a binary PPM when N72_EGL_DUMP is set (a file name, or a prefix
 * with N72_EGL_DUMP_EVERY=N for one file per N frames: prefix-NNNN.ppm).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n72egl.h"
#include "present.h"

struct mem_priv {
	int frame;
	const char *dump;
	int every;
};

static int mem_init(struct present *p)
{
	struct mem_priv *m = calloc(1, sizeof(*m));
	const char *e;
	int i;

	if (!m)
		return -1;
	p->priv = m;
	p->stride = (p->width * 4 + 63) & ~63u;
	p->nbuf = 2;
	for (i = 0; i < p->nbuf; i++) {
		p->buf[i].cpu = calloc(1, (size_t)p->stride * p->height);
		if (!p->buf[i].cpu)
			return -1;
		p->buf[i].gpu = 0x400000 + i * 0x100000;
		p->buf[i].width = p->width;
		p->buf[i].height = p->height;
		p->buf[i].stride = p->stride;
	}
	m->dump = getenv("N72_EGL_DUMP");
	e = getenv("N72_EGL_DUMP_EVERY");
	m->every = e ? atoi(e) : 0;
	return 0;
}

static int mem_acquire(struct present *p)
{
	struct mem_priv *m = p->priv;

	return m->frame % p->nbuf;
}

static int mem_present(struct present *p, int idx, int interval)
{
	struct mem_priv *m = p->priv;

	(void)interval;
	if (m->dump) {
		if (m->every > 0) {
			if (m->frame % m->every == 0) {
				char path[512];

				snprintf(path, sizeof(path), "%s-%04d.ppm", m->dump, m->frame);
				present_write_ppm(path, &p->buf[idx]);
			}
		} else {
			present_write_ppm(m->dump, &p->buf[idx]);
		}
	}
	m->frame++;
	return 0;
}

static void mem_finish(struct present *p) { (void)p; }

static void mem_destroy(struct present *p)
{
	int i;

	for (i = 0; i < p->nbuf; i++)
		free(p->buf[i].cpu);
	free(p->priv);
	p->priv = NULL;
}

const struct present_ops present_mem_ops = {
	.name = "host-memory",
	.init = mem_init,
	.acquire = mem_acquire,
	.present = mem_present,
	.finish = mem_finish,
	.destroy = mem_destroy,
};
