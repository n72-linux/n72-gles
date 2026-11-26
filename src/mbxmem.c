/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/apple_mbx_drm.h>
#include <n72mbxmem.h>

/*
 * The async mode per fd (a flag on each job). Slots are matched by fd
 * number: mbx_open() resets the slot of the fd it returns, which may be
 * that of a closed one.
 */
static pthread_mutex_t fd_info_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fd_info { int fd, async; } fds[8];

static struct fd_info *info(int fd)
{
	unsigned int i, free_slot = 8;

	pthread_mutex_lock(&fd_info_lock);
	for (i = 0; i < 8; i++) {
		if (fds[i].fd == fd + 1) {
			pthread_mutex_unlock(&fd_info_lock);
			return &fds[i];
		}
		if (!fds[i].fd && free_slot == 8)
			free_slot = i;
	}
	if (free_slot == 8)
		free_slot = (unsigned int)fd & 7;	/* reuse: fds are few */
	fds[free_slot].fd = fd + 1;
	fds[free_slot].async = 0;
	pthread_mutex_unlock(&fd_info_lock);
	return &fds[free_slot];
}

/*
 * Asked of the fd itself every time (not remembered per fd number: a
 * number is reused once its fd is closed, e.g. after another device's).
 */
int mbx_is_drm(int fd)
{
	char name[16] = "";
	struct drm_version v;

	if (fd < 0)
		return 0;
	memset(&v, 0, sizeof(v));
	v.name = name;
	v.name_len = sizeof(name) - 1;
	return !ioctl(fd, DRM_IOCTL_VERSION, &v) && !strcmp(name, "apple-mbx");
}

int mbx_open(void)
{
	int i, fd, err = ENOENT;

	for (i = 128; i < 136; i++) {
		char path[32];

		snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			if (errno != ENOENT)
				err = errno;
			continue;
		}
		if (mbx_is_drm(fd)) {
			info(fd)->async = 0;
			return fd;
		}
		close(fd);
		err = ENODEV;
	}
	fprintf(stderr, "n72-gles: no MBX render node (/dev/dri/renderD128-135, driver apple-mbx): %s\n",
		strerror(err));
	errno = err;
	return -1;
}

int mbx_alloc(int fd, uint32_t size, uint32_t flags, struct mbx_buf *b)
{
	struct drm_apple_mbx_gem_create c = { .size = size, .flags = flags };
	struct drm_apple_mbx_gem_info in = { 0 };
	struct drm_gem_close cl = { 0 };
	void *p;

	memset(b, 0, sizeof(*b));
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
	b->cpu = p;
	b->size = size;
	b->cached = (flags & MBX_ALLOC_CACHED) != 0;
	return 0;
}

void mbx_free(int fd, struct mbx_buf *b)
{
	struct drm_gem_close cl = { .handle = b->handle };

	if (!b->cpu)
		return;
	munmap(b->cpu, b->size);
	ioctl(fd, DRM_IOCTL_GEM_CLOSE, &cl);
	memset(b, 0, sizeof(*b));
}

static void sync_op(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size, uint32_t op)
{
	struct drm_apple_mbx_gem_sync g = { .handle = b->handle, .op = op, .offset = off, .size = size };

	if (!b->cached)
		return;
	ioctl(fd, DRM_IOCTL_APPLE_MBX_GEM_SYNC, &g);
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
	return ioctl(fd, DRM_IOCTL_APPLE_MBX_TA_FRAME, f);
}

int mbx_set_async(int fd, int on)
{
	info(fd)->async = !!on;
	return 0;
}

int mbx_submit_2d(int fd, const uint32_t *words, uint32_t count, uint32_t timeout_ms)
{
	struct drm_apple_mbx_submit s = {
		.words = (uintptr_t)words, .count = count, .timeout_ms = timeout_ms,
		.flags = info(fd)->async ? APPLE_MBX_JOB_ASYNC : 0,
	};

	if (ioctl(fd, DRM_IOCTL_APPLE_MBX_SUBMIT, &s))
		return -1;
	return (int)s.seq;
}

int mbx_blit_3d(int fd, struct mbx_blit3d *b)
{
	struct drm_apple_mbx_blit3d d;

	memset(&d, 0, sizeof(d));
	d.b = *b;
	d.flags = info(fd)->async ? APPLE_MBX_JOB_ASYNC : 0;
	if (ioctl(fd, DRM_IOCTL_APPLE_MBX_BLIT3D, &d))
		return -1;
	return (int)d.seq;
}

int mbx_wait_jobs(int fd, struct mbx_wait *w)
{
	return ioctl(fd, DRM_IOCTL_APPLE_MBX_WAIT, w);
}

int mbx_fb_info(int fd, struct mbx_fb_info *fb)
{
	static const uint32_t params[5] = {
		APPLE_MBX_PARAM_FB_GPU_ADDR, APPLE_MBX_PARAM_FB_WIDTH, APPLE_MBX_PARAM_FB_HEIGHT,
		APPLE_MBX_PARAM_FB_STRIDE, APPLE_MBX_PARAM_FB_FORMAT,
	};
	uint32_t v[5];
	int i;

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
	struct drm_prime_handle ph = { .handle = handle, .flags = DRM_RDWR | (cloexec ? DRM_CLOEXEC : 0) };

	if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph))
		return -1;
	return ph.fd;
}
