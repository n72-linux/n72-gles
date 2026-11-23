/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: fallback presentation when KMS is not used: one buffer, copied by
 * the 2D engine into the boot framebuffer at every present.
 */
#include <stdlib.h>
#include <string.h>
#include <drm/apple_mbx_drm.h>
#include "present.h"
#include <n72mbxmem.h>

struct copy_priv {
	struct mbx_buf buf;
	struct mbx_fb_info fb;
};

static int copy_init(struct present *p)
{
	struct copy_priv *c = calloc(1, sizeof(*c));

	if (!c)
		return -1;
	p->priv = c;
	if (mbx_fb_info(p->fd, &c->fb)) {
		free(c);
		p->priv = NULL;
		return -1;
	}
	p->stride = c->fb.stride;
	p->width = c->fb.width;
	p->height = c->fb.height;
	if (mbx_alloc(p->fd, p->stride * p->height, 0, &c->buf)) {
		free(c);
		p->priv = NULL;
		return -1;
	}
	memset(c->buf.cpu, 0, p->stride * p->height);
	p->nbuf = 1;
	p->buf[0].cpu = c->buf.cpu;
	p->buf[0].gpu = c->buf.gpu;
	p->buf[0].handle = c->buf.handle;
	p->buf[0].width = p->width;
	p->buf[0].height = p->height;
	p->buf[0].stride = p->stride;
	return 0;
}

static int copy_acquire(struct present *p) { (void)p; return 0; }

static int copy_present(struct present *p, int idx, int interval)
{
	struct copy_priv *c = p->priv;
	uint32_t w[16] = {
		0xa0000000 | MBX_FMT_ARGB8888 | c->fb.stride, c->fb.gpu_addr,
		0x94000000 | MBX_FMT_ARGB8888 | p->stride, p->buf[idx].gpu,
		0x30000000, 0x60800200, 0x8000cccc, 0xffffffff,
		0, p->width << 16 | p->height,
		0x70000000, 0x70000000, 0x70000000, 0x70000000, 0x70000000, 0x70000000,
	};

	(void)interval;
	return mbx_submit_2d(p->fd, w, 16, 0) < 0 ? -1 : 0;
}

static void copy_finish(struct present *p) { (void)p; }

static void copy_destroy(struct present *p)
{
	struct copy_priv *c = p->priv;

	if (!c)
		return;
	mbx_free(p->fd, &c->buf);
	free(c);
	p->priv = NULL;
}

const struct present_ops present_copy_ops = {
	.name = "mbx-copy",
	.init = copy_init,
	.acquire = copy_acquire,
	.present = copy_present,
	.finish = copy_finish,
	.destroy = copy_destroy,
};
