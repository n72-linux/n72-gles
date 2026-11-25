/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: presentation through KMS (/dev/dri/card0, the n72-clcd
 * driver). The three contiguous MBX buffers are exported as dma-bufs
 * (mbx_export: PRIME from the render node), imported as DRM framebuffers, and flipped with
 * DRM_IOCTL_MODE_PAGE_FLIP; the flip thread waits for the flip's event,
 * which comes at the vertical blank that shows the buffer. When the
 * surface goes away and the DRM fd is closed, DRM gives the screen back to
 * the console.
 *
 * Flip: three physically contiguous scan-out buffers. eglSwapBuffers hands
 * the rendered buffer to a real-time flip thread, which writes its address
 * (taken by the display controller at its next frame start) and then waits
 * for that vertical blank; only then is the previously shown buffer free
 * again. With three buffers the GL thread can render the next frame while
 * one is waiting to be latched and one is on screen.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <drm/apple_mbx_drm.h>
#include "present.h"
#include <n72mbxmem.h>

struct kmsp_priv {
	struct mbx_buf buf[PRESENT_MAX_BUFS];
	pthread_t thread;
	pthread_mutex_t mx;
	pthread_cond_t cv;
	int front, latching, ready, drawing;
	int ready_interval;
	int stop;
	struct mbx_fb_info fb;
	int kms;			/* /dev/dri/card0 */
	uint32_t fb_id[PRESENT_MAX_BUFS], crtc;
};

static void kms_flip(struct kmsp_priv *f, int r)
{
	struct drm_mode_crtc_page_flip pf = {
		.crtc_id = f->crtc, .fb_id = f->fb_id[r], .flags = DRM_MODE_PAGE_FLIP_EVENT,
	};
	struct pollfd pfd = { .fd = f->kms, .events = POLLIN };
	char buf[256];
	int tries;

	for (tries = 0; tries < 50; tries++) {
		if (!ioctl(f->kms, DRM_IOCTL_MODE_PAGE_FLIP, &pf))
			break;
		if (errno != EBUSY)
			return;
		usleep(2000);
	}
	if (poll(&pfd, 1, 200) > 0 && read(f->kms, buf, sizeof(buf)) < 0)
		return;			/* (nothing to do either way) */
}

static void *kmsp_main(void *arg)
{
	struct present *p = arg;
	struct kmsp_priv *f = p->priv;
	struct sched_param sp = { .sched_priority = 20 };

	pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
	pthread_mutex_lock(&f->mx);
	for (;;) {
		int r;

		while (f->ready < 0 && !f->stop)
			pthread_cond_wait(&f->cv, &f->mx);
		if (f->stop)
			break;
		r = f->ready;
		f->ready = -1;
		f->latching = r;
		pthread_mutex_unlock(&f->mx);
		kms_flip(f, r);			/* on screen when the event comes */
		pthread_mutex_lock(&f->mx);
		f->front = r;
		f->latching = -1;
		pthread_cond_broadcast(&f->cv);
	}
	pthread_mutex_unlock(&f->mx);
	return NULL;
}

static int kmsp_init(struct present *p)
{
	struct kmsp_priv *f = calloc(1, sizeof(*f));
	struct drm_mode_card_res res = { 0 };
	uint32_t crtcs[2], conns[2], encs[2], size;
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_modeinfo modes[4];
	struct drm_mode_crtc set = { 0 };
	int i, sync_init = 0;

	if (!f)
		return -1;
	p->priv = f;
	f->kms = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (f->kms < 0 || mbx_fb_info(p->fd, &f->fb))
		goto fail;
	ioctl(f->kms, DRM_IOCTL_SET_MASTER, 0);
	res.crtc_id_ptr = (uintptr_t)crtcs;
	res.connector_id_ptr = (uintptr_t)conns;
	res.encoder_id_ptr = (uintptr_t)encs;
	res.count_crtcs = res.count_connectors = res.count_encoders = 2;
	if (ioctl(f->kms, DRM_IOCTL_MODE_GETRESOURCES, &res) || !res.count_crtcs ||
	    !res.count_connectors)
		goto fail;
	conn.connector_id = conns[0];
	conn.modes_ptr = (uintptr_t)modes;
	conn.count_modes = 4;
	if (ioctl(f->kms, DRM_IOCTL_MODE_GETCONNECTOR, &conn) || !conn.count_modes)
		goto fail;
	f->crtc = crtcs[0];
	p->stride = f->fb.stride;
	p->width = f->fb.width;
	p->height = f->fb.height;
	size = p->stride * p->height;
	p->nbuf = 3;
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
		{
			struct drm_prime_handle ph = { 0 };
			int dfd;
			struct drm_mode_fb_cmd2 fc = { 0 };

			dfd = mbx_export(p->fd, f->buf[i].handle, 1);
			if (dfd < 0)
				goto fail;
			ph.fd = dfd;
			if (ioctl(f->kms, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph)) {
				close(dfd);
				goto fail;
			}
			close(dfd);
			struct drm_gem_close cl = { .handle = ph.handle };
			int ret;

			fc.width = p->width;
			fc.height = p->height;
			fc.pixel_format = 0x34325258;	/* XR24 */
			fc.handles[0] = ph.handle;
			fc.pitches[0] = p->stride;
			ret = ioctl(f->kms, DRM_IOCTL_MODE_ADDFB2, &fc);
			ioctl(f->kms, DRM_IOCTL_GEM_CLOSE, &cl);
			if (ret)
				goto fail;
			f->fb_id[i] = fc.fb_id;
		}
	}
	set.crtc_id = f->crtc;
	set.fb_id = f->fb_id[0];
	set.mode = modes[0];
	set.mode_valid = 1;
	set.set_connectors_ptr = (uintptr_t)conns;
	set.count_connectors = 1;
	if (ioctl(f->kms, DRM_IOCTL_MODE_SETCRTC, &set))
		goto fail;
	pthread_mutex_init(&f->mx, NULL);
	pthread_cond_init(&f->cv, NULL);
	sync_init = 1;
	f->front = f->latching = f->ready = f->drawing = -1;
	if (pthread_create(&f->thread, NULL, kmsp_main, p))
		goto fail;
	return 0;
fail:
	if (sync_init) {
		pthread_mutex_destroy(&f->mx);
		pthread_cond_destroy(&f->cv);
	}
	if (f->kms >= 0) {
		for (i = 0; i < PRESENT_MAX_BUFS; i++)
			if (f->fb_id[i])
				ioctl(f->kms, DRM_IOCTL_MODE_RMFB, &f->fb_id[i]);
		close(f->kms);
	}
	for (i = 0; i < PRESENT_MAX_BUFS; i++)
		mbx_free(p->fd, &f->buf[i]);
	free(f);
	p->priv = NULL;
	return -1;
}

static int kmsp_acquire(struct present *p)
{
	struct kmsp_priv *f = p->priv;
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

static int kmsp_present(struct present *p, int idx, int interval)
{
	struct kmsp_priv *f = p->priv;

	pthread_mutex_lock(&f->mx);
	/* a frame still waiting for its blank is replaced (we rendered faster than 60 Hz) */
	f->ready = idx;
	f->ready_interval = interval;
	f->drawing = -1;
	pthread_cond_signal(&f->cv);
	pthread_mutex_unlock(&f->mx);
	return 0;
}

static void kmsp_finish(struct present *p)
{
	struct kmsp_priv *f = p->priv;

	pthread_mutex_lock(&f->mx);
	while (f->ready >= 0 || f->latching >= 0)
		pthread_cond_wait(&f->cv, &f->mx);
	pthread_mutex_unlock(&f->mx);
}

static void kmsp_destroy(struct present *p)
{
	struct kmsp_priv *f = p->priv;
	int i;

	if (!f)
		return;
	kmsp_finish(p);
	pthread_mutex_lock(&f->mx);
	f->stop = 1;
	pthread_cond_broadcast(&f->cv);
	pthread_mutex_unlock(&f->mx);
	pthread_join(f->thread, NULL);
	for (i = 0; i < PRESENT_MAX_BUFS; i++)
		if (f->fb_id[i])
			ioctl(f->kms, DRM_IOCTL_MODE_RMFB, &f->fb_id[i]);
	close(f->kms);			/* DRM restores the console */
	pthread_mutex_destroy(&f->mx);
	pthread_cond_destroy(&f->cv);
	for (i = 0; i < PRESENT_MAX_BUFS; i++)
		mbx_free(p->fd, &f->buf[i]);
	free(f);
	p->priv = NULL;
}

const struct present_ops present_kms_ops = {
	.name = "kms",
	.init = kmsp_init,
	.acquire = kmsp_acquire,
	.present = kmsp_present,
	.finish = kmsp_finish,
	.destroy = kmsp_destroy,
};
