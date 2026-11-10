/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: page-flip presentation on /dev/mbx (MBX_IOC_FLIP), and the
 * 2D-copy fallback.
 *
 * Flip: three physically contiguous scan-out buffers. eglSwapBuffers hands
 * the rendered buffer to a real-time flip thread, which writes its address
 * (taken by the display controller at its next frame start) and then waits
 * for that vertical blank; only then is the previously shown buffer free
 * again. With three buffers the GL thread can render the next frame while
 * one is waiting to be latched and one is on screen.
 */
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/apple-mbx.h>
#include "present.h"
#include "mbxmem.h"

struct flip_priv {
	struct mbx_buf buf[PRESENT_MAX_BUFS];
	pthread_t thread;
	pthread_mutex_t mx;
	pthread_cond_t cv;
	int front, latching, ready, drawing;
	int ready_interval;
	int stop;
	struct mbx_fb_info fb;
};

static void *flip_main(void *arg)
{
	struct present *p = arg;
	struct flip_priv *f = p->priv;
	struct sched_param sp = { .sched_priority = 20 };

	pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
	pthread_mutex_lock(&f->mx);
	for (;;) {
		struct mbx_flip fl = { 0 }, w = { .handle = MBX_FLIP_NONE, .flags = MBX_FLIP_VSYNC };
		int r, interval;

		while (f->ready < 0 && !f->stop)
			pthread_cond_wait(&f->cv, &f->mx);
		if (f->stop)
			break;
		r = f->ready;
		interval = f->ready_interval;
		f->ready = -1;
		f->latching = r;
		pthread_mutex_unlock(&f->mx);
		fl.handle = f->buf[r].handle;
		ioctl(p->fd, MBX_IOC_FLIP, &fl);	/* address taken at the next frame start ... */
		if (interval > 0)
			ioctl(p->fd, MBX_IOC_FLIP, &w);	/* ... which has now passed */
		pthread_mutex_lock(&f->mx);
		f->front = r;
		f->latching = -1;
		pthread_cond_broadcast(&f->cv);
	}
	pthread_mutex_unlock(&f->mx);
	return NULL;
}

static int flip_init(struct present *p)
{
	struct flip_priv *f = calloc(1, sizeof(*f));
	struct mbx_flip probe = { .handle = MBX_FLIP_NONE };
	uint32_t size;
	int i;

	if (!f)
		return -1;
	p->priv = f;
	if (ioctl(p->fd, MBX_IOC_FB_INFO, &f->fb) || ioctl(p->fd, MBX_IOC_FLIP, &probe))
		goto fail;
	p->stride = f->fb.stride;
	p->width = f->fb.width;
	p->height = f->fb.height;
	size = p->stride * p->height;
	p->nbuf = PRESENT_MAX_BUFS;
	for (i = 0; i < p->nbuf; i++) {
		if (mbx_alloc(p->fd, size, MBX_ALLOC_CONTIG, &f->buf[i]))
			goto fail;
		memset(f->buf[i].cpu, 0, size);
		p->buf[i].cpu = f->buf[i].cpu;
		p->buf[i].gpu = f->buf[i].gpu;
		p->buf[i].handle = f->buf[i].handle;
		p->buf[i].width = p->width;
		p->buf[i].height = p->height;
		p->buf[i].stride = p->stride;
	}
	pthread_mutex_init(&f->mx, NULL);
	pthread_cond_init(&f->cv, NULL);
	f->front = f->latching = f->ready = f->drawing = -1;
	if (pthread_create(&f->thread, NULL, flip_main, p))
		goto fail;
	return 0;
fail:
	for (i = 0; i < PRESENT_MAX_BUFS; i++)
		mbx_free(p->fd, &f->buf[i]);
	free(f);
	p->priv = NULL;
	return -1;
}

static int flip_acquire(struct present *p)
{
	struct flip_priv *f = p->priv;
	int i;

	pthread_mutex_lock(&f->mx);
	for (;;) {
		for (i = 0; i < p->nbuf; i++)
			if (i != f->front && i != f->latching && i != f->ready)
				break;
		if (i < p->nbuf)
			break;
		pthread_cond_wait(&f->cv, &f->mx);	/* all three busy: wait for a vblank */
	}
	f->drawing = i;
	pthread_mutex_unlock(&f->mx);
	return i;
}

static int flip_present(struct present *p, int idx, int interval)
{
	struct flip_priv *f = p->priv;

	pthread_mutex_lock(&f->mx);
	/* a frame still waiting for its blank is replaced (we rendered faster than 60 Hz) */
	f->ready = idx;
	f->ready_interval = interval;
	f->drawing = -1;
	pthread_cond_signal(&f->cv);
	pthread_mutex_unlock(&f->mx);
	return 0;
}

static void flip_finish(struct present *p)
{
	struct flip_priv *f = p->priv;

	pthread_mutex_lock(&f->mx);
	while (f->ready >= 0 || f->latching >= 0)
		pthread_cond_wait(&f->cv, &f->mx);
	pthread_mutex_unlock(&f->mx);
}

/* 2D-engine copy of one whole buffer into the boot framebuffer (GPU.md "2D copy"). */
static void copy_to_fb(struct present *p, const struct mbx_fb_info *fb, uint32_t src_gpu)
{
	uint32_t w[16] = {
		0xa0000000 | MBX_FMT_ARGB8888 | fb->stride, fb->gpu_addr,
		0x94000000 | MBX_FMT_ARGB8888 | p->stride, src_gpu,
		0x30000000, 0x60800200, 0x8000cccc, 0xffffffff,
		0, fb->width << 16 | fb->height,
		0x70000000, 0x70000000, 0x70000000, 0x70000000, 0x70000000, 0x70000000,
	};
	struct mbx_submit s = { .words = (uintptr_t)w, .count = 16 };

	ioctl(p->fd, MBX_IOC_SUBMIT, &s);
}

static void flip_destroy(struct present *p)
{
	struct flip_priv *f = p->priv;
	struct mbx_flip back = { .handle = MBX_FLIP_BOOT_FB, .flags = MBX_FLIP_VSYNC };
	int i;

	if (!f)
		return;
	flip_finish(p);
	pthread_mutex_lock(&f->mx);
	f->stop = 1;
	pthread_cond_broadcast(&f->cv);
	pthread_mutex_unlock(&f->mx);
	pthread_join(f->thread, NULL);
	/* keep the last frame visible: copy it into the boot framebuffer, then show that */
	if (f->front >= 0)
		copy_to_fb(p, &f->fb, f->buf[f->front].gpu);
	ioctl(p->fd, MBX_IOC_FLIP, &back);
	for (i = 0; i < PRESENT_MAX_BUFS; i++)
		mbx_free(p->fd, &f->buf[i]);
	free(f);
	p->priv = NULL;
}

const struct present_ops present_flip_ops = {
	.name = "mbx-flip",
	.init = flip_init,
	.acquire = flip_acquire,
	.present = flip_present,
	.finish = flip_finish,
	.destroy = flip_destroy,
};

/* ------------------------------------------------- copy to the framebuffer */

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
	if (ioctl(p->fd, MBX_IOC_FB_INFO, &c->fb)) {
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
	struct mbx_submit s = { .words = (uintptr_t)w, .count = 16 };

	(void)interval;
	return ioctl(p->fd, MBX_IOC_SUBMIT, &s);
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
