/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: libgbm on MBX buffers (see include/gbm.h).
 *
 * gbm_create_device(fd) takes the client's DRM device (normally
 * /dev/dri/card0, the n72-clcd KMS driver) and opens the GPU's render node
 * for the memory. Each bo is one MBX_ALLOC_CONTIG buffer (uncached, mapped
 * for the CPU): exported from the render node as a dma-buf and imported into
 * the client's fd, whose GEM handle gbm_bo_get_handle() returns.
 *
 * A gbm_surface holds up to three bos that an EGL window surface renders
 * into. Buffer states follow Mesa's: FREE -> RENDER (EGL drawing into it)
 * -> QUEUED (eglSwapBuffers) -> LOCKED (gbm_surface_lock_front_buffer, the
 * client scans it out) -> FREE (gbm_surface_release_buffer). The client does
 * the page flips and their vsync; EGL never touches the display here.
 *
 * As in Mesa, EGL takes its render buffer when a frame begins, not at
 * eglSwapBuffers (present_ops.late_acquire): a client that flips with three
 * buffers has two of them locked when it swaps (the one on screen and the
 * one whose flip is pending) and releases the first only afterwards, so a
 * buffer taken at the swap would have to be a fourth one. Only a locked
 * buffer is the client's: gbm_surface_has_free_buffers() is true while any
 * buffer is not locked, and EGL never renders into a locked one.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/apple_mbx_drm.h>
#include "gbm_int.h"
#include <n72mbxmem.h>

#define NSURF_BO 4

struct gbm_device {
	uint32_t magic;
	int fd;			/* the client's DRM fd */
	int gpu;		/* MBX render node */
	int same;		/* fd is the GPU fd itself: handles are the MBX handles */
};

struct gbm_bo {
	struct gbm_device *dev;
	struct mbx_buf buf;
	uint32_t width, height, stride, format, flags;
	uint32_t handle;	/* in dev->fd */
	void *user_data;
	void (*destroy_user_data)(struct gbm_bo *, void *);
};

enum { BO_FREE, BO_RENDER, BO_QUEUED, BO_LOCKED };

struct gbm_surface {
	uint32_t magic;
	struct gbm_device *dev;
	uint32_t width, height, format, flags;
	pthread_mutex_t mx;
	struct gbm_bo *bo[NSURF_BO];
	int state[NSURF_BO];
	unsigned int queue_seq[NSURF_BO], seq;
};

static int format_ok(uint32_t format)
{
	return format == GBM_FORMAT_XRGB8888 || format == GBM_FORMAT_ARGB8888 ||
	       format == GBM_BO_FORMAT_XRGB8888 || format == GBM_BO_FORMAT_ARGB8888;
}

static uint32_t format_fourcc(uint32_t format)
{
	if (format == GBM_BO_FORMAT_XRGB8888)
		return GBM_FORMAT_XRGB8888;
	if (format == GBM_BO_FORMAT_ARGB8888)
		return GBM_FORMAT_ARGB8888;
	return format;
}

/* ------------------------------------------------------------- device */

int n72_gbm_is_device(const void *p)
{
	return p && ((const struct gbm_device *)p)->magic == N72_GBM_MAGIC_DEV;
}

int n72_gbm_gpu_fd(struct gbm_device *gbm)
{
	return gbm->gpu;
}

struct gbm_device *gbm_create_device(int fd)
{
	struct gbm_device *d;

	if (fd < 0) {
		errno = EINVAL;
		return NULL;
	}
	d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->magic = N72_GBM_MAGIC_DEV;
	d->fd = fd;
	if (mbx_is_drm(fd)) {
		d->gpu = fd;	/* the client gave us the render node itself */
		d->same = 1;
	} else {
		d->gpu = mbx_open();
		if (d->gpu < 0) {
			free(d);
			return NULL;
		}
	}
	return d;
}

void gbm_device_destroy(struct gbm_device *gbm)
{
	if (!gbm)
		return;
	if (!gbm->same && gbm->gpu >= 0)
		close(gbm->gpu);
	gbm->magic = 0;
	free(gbm);
}

int gbm_device_get_fd(struct gbm_device *gbm)
{
	return gbm->fd;
}

const char *gbm_device_get_backend_name(struct gbm_device *gbm)
{
	(void)gbm;
	return "n72-mbx";
}

int gbm_device_is_format_supported(struct gbm_device *gbm, uint32_t format, uint32_t usage)
{
	(void)gbm;
	if (usage & GBM_BO_USE_PROTECTED)
		return 0;
	return format_ok(format);
}

int gbm_device_get_format_modifier_plane_count(struct gbm_device *gbm, uint32_t format, uint64_t modifier)
{
	(void)gbm;
	return format_ok(format) && modifier == 0 ? 1 : -1;
}

/* ----------------------------------------------------------------- bo */

struct gbm_bo *gbm_bo_create(struct gbm_device *gbm, uint32_t width, uint32_t height,
			     uint32_t format, uint32_t flags)
{
	struct gbm_bo *bo;
	uint32_t size;

	if (!gbm || !width || !height || width > 2048 || height > 2048 || !format_ok(format) ||
	    (flags & GBM_BO_USE_PROTECTED)) {
		errno = EINVAL;
		return NULL;
	}
	bo = calloc(1, sizeof(*bo));
	if (!bo)
		return NULL;
	bo->dev = gbm;
	bo->width = width;
	bo->height = height;
	bo->format = format_fourcc(format);
	bo->flags = flags;
	/* the TA writes whole 16x16 tiles and wants a 64-byte stride */
	bo->stride = (width * 4 + 63) & ~63u;
	size = bo->stride * ((height + 15) & ~15u);
	if (mbx_alloc(gbm->gpu, size, MBX_ALLOC_CONTIG, &bo->buf))
		goto fail;
	memset(bo->buf.cpu, 0, size);
	if (gbm->same) {
		bo->handle = bo->buf.handle;
	} else {
		struct drm_prime_handle ph = { 0 };
		int dfd = mbx_export(gbm->gpu, bo->buf.handle, 1);

		if (dfd < 0)
			goto fail_free;
		ph.fd = dfd;
		if (ioctl(gbm->fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph)) {
			close(dfd);
			goto fail_free;
		}
		close(dfd);
		bo->handle = ph.handle;
	}
	return bo;
fail_free:
	mbx_free(gbm->gpu, &bo->buf);
fail:
	free(bo);
	return NULL;
}

static int linear_only(const uint64_t *modifiers, unsigned int count)
{
	unsigned int i;

	if (!count)
		return 1;
	for (i = 0; i < count; i++)
		if (modifiers[i] == 0)	/* DRM_FORMAT_MOD_LINEAR */
			return 1;
	return 0;
}

struct gbm_bo *gbm_bo_create_with_modifiers2(struct gbm_device *gbm, uint32_t width, uint32_t height,
					     uint32_t format, const uint64_t *modifiers, unsigned int count,
					     uint32_t flags)
{
	if (!linear_only(modifiers, count)) {
		errno = EINVAL;
		return NULL;
	}
	return gbm_bo_create(gbm, width, height, format, flags);
}

struct gbm_bo *gbm_bo_create_with_modifiers(struct gbm_device *gbm, uint32_t width, uint32_t height,
					    uint32_t format, const uint64_t *modifiers, unsigned int count)
{
	return gbm_bo_create_with_modifiers2(gbm, width, height, format, modifiers, count,
					     GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
}

void gbm_bo_destroy(struct gbm_bo *bo)
{
	if (!bo)
		return;
	if (bo->destroy_user_data)
		bo->destroy_user_data(bo, bo->user_data);
	if (!bo->dev->same) {
		struct drm_gem_close cl = { .handle = bo->handle };

		ioctl(bo->dev->fd, DRM_IOCTL_GEM_CLOSE, &cl);
	}
	mbx_free(bo->dev->gpu, &bo->buf);
	free(bo);
}

uint32_t gbm_bo_get_width(struct gbm_bo *bo) { return bo->width; }
uint32_t gbm_bo_get_height(struct gbm_bo *bo) { return bo->height; }
uint32_t gbm_bo_get_stride(struct gbm_bo *bo) { return bo->stride; }
uint32_t gbm_bo_get_stride_for_plane(struct gbm_bo *bo, int plane) { return plane ? 0 : bo->stride; }
uint32_t gbm_bo_get_format(struct gbm_bo *bo) { return bo->format; }
uint32_t gbm_bo_get_bpp(struct gbm_bo *bo) { (void)bo; return 32; }
uint32_t gbm_bo_get_offset(struct gbm_bo *bo, int plane) { (void)bo; (void)plane; return 0; }
struct gbm_device *gbm_bo_get_device(struct gbm_bo *bo) { return bo->dev; }
uint64_t gbm_bo_get_modifier(struct gbm_bo *bo) { (void)bo; return 0; }
int gbm_bo_get_plane_count(struct gbm_bo *bo) { (void)bo; return 1; }

union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo)
{
	union gbm_bo_handle h;

	h.u64 = 0;
	h.u32 = bo->handle;
	return h;
}

union gbm_bo_handle gbm_bo_get_handle_for_plane(struct gbm_bo *bo, int plane)
{
	union gbm_bo_handle h;

	if (plane) {
		h.s64 = -1;
		return h;
	}
	return gbm_bo_get_handle(bo);
}

int gbm_bo_get_fd(struct gbm_bo *bo)
{
	return mbx_export(bo->dev->gpu, bo->buf.handle, 1);
}

int gbm_bo_get_fd_for_plane(struct gbm_bo *bo, int plane)
{
	if (plane) {
		errno = EINVAL;
		return -1;
	}
	return gbm_bo_get_fd(bo);
}

int gbm_bo_write(struct gbm_bo *bo, const void *buf, size_t count)
{
	if (count > bo->buf.size) {
		errno = EINVAL;
		return -1;
	}
	memcpy(bo->buf.cpu, buf, count);	/* uncached: visible to the display at once */
	return 0;
}

void gbm_bo_set_user_data(struct gbm_bo *bo, void *data, void (*destroy_user_data)(struct gbm_bo *, void *))
{
	bo->user_data = data;
	bo->destroy_user_data = destroy_user_data;
}

void *gbm_bo_get_user_data(struct gbm_bo *bo)
{
	return bo->user_data;
}

char *gbm_format_get_name(uint32_t gbm_format, struct gbm_format_name_desc *desc)
{
	gbm_format = format_fourcc(gbm_format);
	desc->name[0] = (char)gbm_format;
	desc->name[1] = (char)(gbm_format >> 8);
	desc->name[2] = (char)(gbm_format >> 16);
	desc->name[3] = (char)(gbm_format >> 24);
	desc->name[4] = 0;
	return desc->name;
}

/* ------------------------------------------------------------ surface */

int n72_gbm_is_surface(const void *p)
{
	return p && ((const struct gbm_surface *)p)->magic == N72_GBM_MAGIC_SURF;
}

void n72_gbm_surface_size(struct gbm_surface *s, uint32_t *w, uint32_t *h, uint32_t *format)
{
	*w = s->width;
	*h = s->height;
	*format = s->format;
}

struct gbm_device *n72_gbm_surface_device(struct gbm_surface *s)
{
	return s->dev;
}

void *n72_gbm_bo_cpu(struct gbm_bo *bo)
{
	return bo->buf.cpu;
}

struct gbm_surface *gbm_surface_create(struct gbm_device *gbm, uint32_t width, uint32_t height,
				       uint32_t format, uint32_t flags)
{
	struct gbm_surface *s;

	if (!gbm || !width || !height || width > 1024 || height > 1024 || !format_ok(format)) {
		errno = EINVAL;
		return NULL;
	}
	s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->magic = N72_GBM_MAGIC_SURF;
	s->dev = gbm;
	s->width = width;
	s->height = height;
	s->format = format_fourcc(format);
	s->flags = flags;
	pthread_mutex_init(&s->mx, NULL);
	return s;		/* the bos come with the EGL surface (present_gbm init) */
}

struct gbm_surface *gbm_surface_create_with_modifiers2(struct gbm_device *gbm, uint32_t width,
						       uint32_t height, uint32_t format,
						       const uint64_t *modifiers, unsigned int count,
						       uint32_t flags)
{
	if (!linear_only(modifiers, count)) {
		errno = EINVAL;
		return NULL;
	}
	return gbm_surface_create(gbm, width, height, format, flags);
}

struct gbm_surface *gbm_surface_create_with_modifiers(struct gbm_device *gbm, uint32_t width,
						      uint32_t height, uint32_t format,
						      const uint64_t *modifiers, unsigned int count)
{
	return gbm_surface_create_with_modifiers2(gbm, width, height, format, modifiers, count,
						  GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
}

static void surface_free_bos(struct gbm_surface *s)
{
	int i;

	for (i = 0; i < NSURF_BO; i++) {
		gbm_bo_destroy(s->bo[i]);
		s->bo[i] = NULL;
		s->state[i] = BO_FREE;
	}
}

void gbm_surface_destroy(struct gbm_surface *s)
{
	if (!s)
		return;
	surface_free_bos(s);
	pthread_mutex_destroy(&s->mx);
	s->magic = 0;
	free(s);
}

struct gbm_bo *gbm_surface_lock_front_buffer(struct gbm_surface *s)
{
	int i, best = -1;
	struct gbm_bo *bo = NULL;

	pthread_mutex_lock(&s->mx);
	/* the most recently swapped buffer; older unlocked ones are dropped */
	for (i = 0; i < NSURF_BO; i++)
		if (s->state[i] == BO_QUEUED && (best < 0 || s->queue_seq[i] > s->queue_seq[best]))
			best = i;
	if (best >= 0) {
		for (i = 0; i < NSURF_BO; i++)
			if (i != best && s->state[i] == BO_QUEUED)
				s->state[i] = BO_FREE;
		s->state[best] = BO_LOCKED;
		bo = s->bo[best];
	}
	pthread_mutex_unlock(&s->mx);
	return bo;
}

void gbm_surface_release_buffer(struct gbm_surface *s, struct gbm_bo *bo)
{
	int i;

	if (!s || !bo)
		return;
	pthread_mutex_lock(&s->mx);
	for (i = 0; i < NSURF_BO; i++)
		if (s->bo[i] == bo && s->state[i] == BO_LOCKED)
			s->state[i] = BO_FREE;
	pthread_mutex_unlock(&s->mx);
}

/*
 * gbm.h: "whether or not a surface has free (non-locked) buffers", asked
 * before the client starts a new frame. Mesa (gbm_dri / platform_drm
 * has_free_buffers) returns 1 when any colour buffer is not locked by the
 * client, whether EGL holds it as its back buffer, as the swapped front
 * buffer nobody locked yet, or not at all: each of those is where the next
 * frame goes (gbmp_acquire below takes them in that order). Counting only
 * BO_FREE said "no" to a client with all three buffers in use (one on
 * screen, one flipping, one being rendered), which then waited for a
 * vblank on every frame.
 */
int gbm_surface_has_free_buffers(struct gbm_surface *s)
{
	int i, free_any = 0;

	pthread_mutex_lock(&s->mx);
	if (!s->bo[0]) {
		pthread_mutex_unlock(&s->mx);
		return 1;	/* no EGL surface yet: all will be free */
	}
	for (i = 0; i < NSURF_BO; i++)
		if (s->state[i] != BO_LOCKED) {
			free_any = 1;
			break;
		}
	pthread_mutex_unlock(&s->mx);
	return free_any;
}

/* --------------------------------------------- EGL window presentation */

static void bo_target(struct present *p, int i, struct gbm_bo *bo)
{
	p->buf[i].cpu = bo->buf.cpu;
	p->buf[i].gpu = bo->buf.gpu;
	p->buf[i].handle = bo->buf.handle;
	p->buf[i].width = bo->width;
	p->buf[i].height = bo->height;
	p->buf[i].stride = bo->stride;
}

static int gbmp_init(struct present *p)
{
	struct gbm_surface *s = p->priv;
	int i;

	if (!n72_gbm_is_surface(s) || s->bo[0])
		return -1;	/* one EGL surface per gbm_surface */
	for (i = 0; i < NSURF_BO; i++) {
		s->bo[i] = gbm_bo_create(s->dev, s->width, s->height, s->format,
					 s->flags | GBM_BO_USE_RENDERING);
		if (!s->bo[i]) {
			surface_free_bos(s);
			return -1;
		}
		s->state[i] = BO_FREE;
		bo_target(p, i, s->bo[i]);
	}
	p->nbuf = NSURF_BO;
	p->width = s->width;
	p->height = s->height;
	p->stride = s->bo[0]->stride;
	return 0;
}

static int gbmp_acquire(struct present *p)
{
	struct gbm_surface *s = p->priv;
	int i, oldest = -1;

	pthread_mutex_lock(&s->mx);
	for (i = 0; i < NSURF_BO; i++)
		if (s->state[i] == BO_RENDER) {
			pthread_mutex_unlock(&s->mx);
			return i;	/* already ours (a second acquire) */
		}
	for (i = 0; i < NSURF_BO; i++)
		if (s->state[i] == BO_FREE) {
			s->state[i] = BO_RENDER;
			pthread_mutex_unlock(&s->mx);
			return i;
		}
	/* none free: a swapped frame the client did not lock (it dropped the frame, or never locks) is redrawn */
	for (i = 0; i < NSURF_BO; i++)
		if (s->state[i] == BO_QUEUED && (oldest < 0 || s->queue_seq[i] < s->queue_seq[oldest]))
			oldest = i;
	if (oldest >= 0) {
		s->state[oldest] = BO_RENDER;
		pthread_mutex_unlock(&s->mx);
		return oldest;
	}
	pthread_mutex_unlock(&s->mx);
	/*
	 * Every buffer is locked: the client began a frame without a free
	 * buffer (gbm_surface_has_free_buffers() was 0). Those buffers are on
	 * screen or about to be, so there is nothing to render into: the frame
	 * is not drawn (Mesa fails to get a back buffer here, too).
	 */
	{
		static int warned;

		if (!warned++)
			fprintf(stderr, "n72-gles: gbm surface: every buffer is locked by the client; "
				"frames are dropped until it releases one\n");
	}
	return -1;
}

static int gbmp_present(struct present *p, int idx, int interval)
{
	struct gbm_surface *s = p->priv;

	(void)interval;		/* the client flips (and waits for vblank) */
	pthread_mutex_lock(&s->mx);
	s->state[idx] = BO_QUEUED;
	s->queue_seq[idx] = ++s->seq;
	pthread_mutex_unlock(&s->mx);
	return 0;
}

static void gbmp_finish(struct present *p)
{
	(void)p;		/* rendering is complete when the TA frame returns */
}

static void gbmp_destroy(struct present *p)
{
	struct gbm_surface *s = p->priv;

	if (n72_gbm_is_surface(s))
		surface_free_bos(s);
	p->priv = NULL;
}

const struct present_ops present_gbm_ops = {
	.name = "gbm",
	.late_acquire = 1,
	.init = gbmp_init,
	.acquire = gbmp_acquire,
	.present = gbmp_present,
	.finish = gbmp_finish,
	.destroy = gbmp_destroy,
};
