/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/apple-mbx.h>
#include <drm/apple_mbx_drm.h>
#include "mbxmem.h"

/* per-fd: render node or /dev/mbx, and the async mode (per job on the render node) */
static struct fd_info { int fd, drm, async; } fds[8];

static struct fd_info *info(int fd)
{
	unsigned int i, free_slot = 8;

	for (i = 0; i < 8; i++) {
		if (fds[i].fd == fd + 1)
			return &fds[i];
		if (!fds[i].fd && free_slot == 8)
			free_slot = i;
	}
	if (free_slot == 8)
		free_slot = (unsigned int)fd & 7;	/* reuse: fds are few */
	{
		struct fd_info *f = &fds[free_slot];
		char name[16] = "";
		struct drm_version v;

		memset(&v, 0, sizeof(v));
		v.name = name;
		v.name_len = sizeof(name) - 1;
		f->fd = fd + 1;
		f->async = 0;
		f->drm = !ioctl(fd, DRM_IOCTL_VERSION, &v) && !strcmp(name, "apple-mbx");
		return f;
	}
}

int mbx_is_drm(int fd)
{
	return fd >= 0 && info(fd)->drm;
}

int mbx_open(void)
{
	const char *e = getenv("N72_MBX_LEGACY");
	int i, fd;

	if (!e || strcmp(e, "1")) {
		for (i = 128; i < 136; i++) {
			char path[32];

			snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
			fd = open(path, O_RDWR | O_CLOEXEC);
			if (fd < 0)
				continue;
			if (mbx_is_drm(fd))
				return fd;
			close(fd);
		}
	}
	fd = open("/dev/mbx", O_RDWR | O_CLOEXEC);
	if (fd >= 0)
		info(fd);
	return fd;
}

int mbx_alloc(int fd, uint32_t size, uint32_t flags, struct mbx_buf *b)
{
	void *p;

	memset(b, 0, sizeof(*b));
	if (mbx_is_drm(fd)) {
		struct drm_apple_mbx_gem_create c = { .size = size, .flags = flags };
		struct drm_apple_mbx_gem_info in = { 0 };
		struct drm_gem_close cl = { 0 };

		if (ioctl(fd, DRM_IOCTL_APPLE_MBX_GEM_CREATE, &c))
			return -1;
		in.handle = c.handle;
		cl.handle = c.handle;
		if (ioctl(fd, DRM_IOCTL_APPLE_MBX_GEM_INFO, &in)) {
			ioctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
			return -1;
		}
		p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)in.mmap_offset);
		if (p == MAP_FAILED) {
			ioctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
			return -1;
		}
		b->gpu = c.gpu_addr;
		b->handle = c.handle;
	} else {
		struct mbx_alloc a = { .size = size, .flags = flags };

		if (ioctl(fd, MBX_IOC_ALLOC, &a))
			return -1;
		p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)a.mmap_offset);
		if (p == MAP_FAILED) {
			struct mbx_free f = { .handle = a.handle };

			ioctl(fd, MBX_IOC_FREE, &f);
			return -1;
		}
		b->gpu = a.gpu_addr;
		b->handle = a.handle;
	}
	b->cpu = p;
	b->size = size;
	b->cached = (flags & MBX_ALLOC_CACHED) != 0;
	return 0;
}

void mbx_free(int fd, struct mbx_buf *b)
{
	if (!b->cpu)
		return;
	munmap(b->cpu, b->size);
	if (mbx_is_drm(fd)) {
		struct drm_gem_close cl = { .handle = b->handle };

		ioctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
	} else {
		struct mbx_free f = { .handle = b->handle };

		ioctl(fd, MBX_IOC_FREE, &f);
	}
	memset(b, 0, sizeof(*b));
}

static void sync_op(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size, uint32_t op)
{
	struct mbx_sync s = { .handle = b->handle, .op = op, .offset = off, .size = size };

	if (!b->cached)
		return;
	if (mbx_is_drm(fd)) {
		struct drm_apple_mbx_gem_sync g = { .handle = b->handle, .op = op, .offset = off, .size = size };

		ioctl(fd, DRM_IOCTL_APPLE_MBX_GEM_SYNC, &g);
	} else {
		ioctl(fd, MBX_IOC_SYNC, &s);
	}
}

void mbx_clean(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size)
{
	sync_op(fd, b, off, size, MBX_SYNC_CLEAN);
}

void mbx_flush(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size)
{
	sync_op(fd, b, off, size, MBX_SYNC_FLUSH);
}

int mbx_ta_submit(int fd, struct mbx_ta_frame *f)
{
	return ioctl(fd, mbx_is_drm(fd) ? DRM_IOCTL_APPLE_MBX_TA_FRAME : MBX_IOC_TA_FRAME, f);
}

int mbx_set_async(int fd, int on)
{
	struct fd_info *f = info(fd);
	uint32_t v = !!on;

	if (!f->drm && ioctl(fd, MBX_IOC_SET_ASYNC, &v))
		return -1;
	f->async = !!on;
	return 0;
}

int mbx_submit_2d(int fd, const uint32_t *words, uint32_t count, uint32_t timeout_ms)
{
	struct fd_info *f = info(fd);

	if (f->drm) {
		struct drm_apple_mbx_submit s = {
			.words = (uintptr_t)words, .count = count, .timeout_ms = timeout_ms,
			.flags = f->async ? APPLE_MBX_JOB_ASYNC : 0,
		};

		if (ioctl(fd, DRM_IOCTL_APPLE_MBX_SUBMIT, &s))
			return -1;
		return (int)s.seq;
	} else {
		struct mbx_submit s = { .words = (uintptr_t)words, .count = count, .timeout_ms = timeout_ms };

		return ioctl(fd, MBX_IOC_SUBMIT, &s);
	}
}

int mbx_blit_3d(int fd, struct mbx_blit3d *b)
{
	struct fd_info *f = info(fd);

	if (f->drm) {
		struct drm_apple_mbx_blit3d d;

		memset(&d, 0, sizeof(d));
		d.b = *b;
		d.flags = f->async ? APPLE_MBX_JOB_ASYNC : 0;
		if (ioctl(fd, DRM_IOCTL_APPLE_MBX_BLIT3D, &d))
			return -1;
		return (int)d.seq;
	}
	return ioctl(fd, MBX_IOC_BLIT3D, b);
}

int mbx_wait_jobs(int fd, struct mbx_wait *w)
{
	return ioctl(fd, mbx_is_drm(fd) ? DRM_IOCTL_APPLE_MBX_WAIT : MBX_IOC_WAIT, w);
}

int mbx_fb_info(int fd, struct mbx_fb_info *fb)
{
	static const uint32_t params[5] = {
		APPLE_MBX_PARAM_FB_GPU_ADDR, APPLE_MBX_PARAM_FB_WIDTH, APPLE_MBX_PARAM_FB_HEIGHT,
		APPLE_MBX_PARAM_FB_STRIDE, APPLE_MBX_PARAM_FB_FORMAT,
	};
	uint32_t v[5];
	int i;

	if (!mbx_is_drm(fd))
		return ioctl(fd, MBX_IOC_FB_INFO, fb);
	for (i = 0; i < 5; i++) {
		struct drm_apple_mbx_get_param gp = { .param = params[i] };

		if (ioctl(fd, DRM_IOCTL_APPLE_MBX_GET_PARAM, &gp))
			return -1;
		v[i] = (uint32_t)gp.value;
	}
	memset(fb, 0, sizeof(*fb));
	fb->gpu_addr = v[0];
	fb->width = v[1];
	fb->height = v[2];
	fb->stride = v[3];
	fb->format = v[4];
	return 0;
}

int mbx_export(int fd, uint32_t handle, int cloexec)
{
	if (mbx_is_drm(fd)) {
		struct drm_prime_handle ph = { .handle = handle, .flags = DRM_RDWR | (cloexec ? DRM_CLOEXEC : 0) };

		if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph))
			return -1;
		return ph.fd;
	} else {
		struct mbx_export ex = { .handle = handle, .flags = cloexec ? MBX_EXPORT_CLOEXEC : 0 };

		if (ioctl(fd, MBX_IOC_EXPORT, &ex))
			return -1;
		return ex.fd;
	}
}

int mbx_flip(int fd, struct mbx_flip *f)
{
	if (mbx_is_drm(fd)) {
		errno = ENOTTY;
		return -1;
	}
	return ioctl(fd, MBX_IOC_FLIP, f);
}
