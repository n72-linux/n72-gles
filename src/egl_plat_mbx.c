/* SPDX-License-Identifier: MIT */
/* n72-gles: EGL platform layer for the MBX render node. */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <drm/apple_mbx_drm.h>
#include "egl_plat.h"
#include <n72mbxmem.h>
#include "n72egl.h"

int egl_plat_open(struct egl_display_plat *p)
{
	struct mbx_fb_info fb;

	p->fd_external = egl_plat_user_fd >= 0;
	p->fd = p->fd_external ? egl_plat_user_fd : mbx_open();
	if (p->fd < 0)
		return -1;
	if (mbx_fb_info(p->fd, &fb)) {
		fb.width = 320; fb.height = 480; fb.stride = 1280;
	}
	p->screen_w = fb.width;
	p->screen_h = fb.height;
	p->screen_stride = fb.stride;
	return 0;
}

void egl_plat_close(struct egl_display_plat *p)
{
	if (p->fd >= 0 && !p->fd_external)
		close(p->fd);
	p->fd = -1;
}

struct backend *egl_plat_backend(struct egl_display_plat *p)
{
	return be_mbx_create(p->fd);
}

int egl_plat_target_alloc(struct egl_display_plat *p, struct be_target *t, uint32_t w, uint32_t h)
{
	struct mbx_buf b;

	memset(t, 0, sizeof(*t));
	t->width = w;
	t->height = h;
	t->stride = (w * 4 + 63) & ~63u;
	if (mbx_alloc(p->fd, t->stride * h, 0, &b))
		return -1;
	memset(b.cpu, 0, t->stride * h);
	t->cpu = b.cpu;
	t->gpu = b.gpu;
	t->handle = b.handle;
	return 0;
}

int egl_plat_rt_alloc(struct egl_display_plat *p, struct be_target *t, uint32_t w, uint32_t h)
{
	struct mbx_buf b;

	memset(t, 0, sizeof(*t));
	t->width = w;
	t->height = h;
	t->stride = (w * 4 + 63) & ~63u;
	if (mbx_alloc(p->fd, t->stride * h, MBX_ALLOC_CACHED, &b))
		return egl_plat_target_alloc(p, t, w, h);	/* uncached then */
	memset(b.cpu, 0, t->stride * h);
	mbx_clean(p->fd, &b, 0, t->stride * h);
	t->cpu = b.cpu;
	t->gpu = b.gpu;
	t->handle = b.handle;
	t->cached = 1;
	return 0;
}

void egl_plat_target_free(struct egl_display_plat *p, struct be_target *t)
{
	struct mbx_buf b = { .cpu = t->cpu, .gpu = t->gpu, .handle = t->handle, .size = t->stride * t->height,
			     .cached = t->cached };

	mbx_free(p->fd, &b);
	t->cpu = NULL;
}

int egl_plat_depth_alloc(struct egl_display_plat *p, struct be_target *t)
{
	struct mbx_buf b;
	uint32_t size = depth_buffer_size(t->width, t->height);

	if (mbx_alloc(p->fd, size, 0, &b))
		return -1;
	memset(b.cpu, 0, size);
	t->depth_cpu = b.cpu;
	t->depth_gpu = b.gpu;
	t->depth_handle = b.handle;
	t->depth_size = size;
	return 0;
}

void egl_plat_depth_free(struct egl_display_plat *p, struct be_target *t)
{
	struct mbx_buf b = { .cpu = t->depth_cpu, .gpu = t->depth_gpu, .handle = t->depth_handle, .size = t->depth_size };

	mbx_free(p->fd, &b);
	t->depth_cpu = NULL;
	t->depth_gpu = 0;
}

int egl_plat_stencil_alloc(struct egl_display_plat *p, struct be_target *t)
{
	(void)p;
	t->stencil_cpu = NULL;	/* MBX Lite has no hardware stencil unit */
	return 0;
}

void egl_plat_stencil_free(struct egl_display_plat *p, struct be_target *t)
{
	(void)p;
	t->stencil_cpu = NULL;
}

const struct present_ops *egl_plat_present(struct egl_display_plat *p, uint32_t flags)
{
	(void)p;
	if ((flags & N72_WINDOW_NO_FLIP) || getenv("N72_NOFLIP"))
		return &present_copy_ops;
	if (!(flags & N72_WINDOW_NO_KMS) && !getenv("N72_NOKMS") &&
	    access("/dev/dri/card0", F_OK) == 0)
		return &present_kms_ops;
	return &present_copy_ops;	/* no KMS: copy into the boot framebuffer */
}
