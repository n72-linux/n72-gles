/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: the MBX GPU device, opened through the apple-mbx DRM render
 * node (/dev/dri/renderD*). All helpers take that render-node fd.
 */
#ifndef N72MBXMEM_H
#define N72MBXMEM_H

#include <stddef.h>
#include <stdint.h>
#include <drm/apple_mbx_drm.h>

struct mbx_buf {
	void *cpu;
	uint32_t gpu, handle, size;
	int cached;
};

struct mbx_fb_info {
	uint32_t gpu_addr;	/* boot framebuffer, mapped in GPU space at probe */
	uint32_t width;
	uint32_t height;
	uint32_t stride;	/* bytes */
	uint32_t format;	/* MBX_FMT_* */
	uint32_t pad;
};

int mbx_open(void);					/* render node fd, or -1 (errno set) */
int mbx_is_drm(int fd);					/* 1: fd is the MBX render node */
int mbx_alloc(int fd, uint32_t size, uint32_t flags, struct mbx_buf *b);	/* APPLE_MBX_BO_* */
void mbx_free(int fd, struct mbx_buf *b);
void mbx_clean(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size);	/* CPU wrote, GPU reads */
void mbx_flush(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size);	/* GPU wrote, CPU reads */

/* TA frame submission (DRM_IOCTL_APPLE_MBX_TA_FRAME on device; recorded on host). */
int mbx_ta_submit(int fd, struct mbx_ta_frame *f);

/* Device-only helpers (< 0 with errno set on failure). */
int mbx_set_async(int fd, int on);			/* later 2D/3D jobs return a sequence number */
int mbx_submit_2d(int fd, const uint32_t *words, uint32_t count, uint32_t timeout_ms);	/* >= 0: seq if async */
int mbx_blit_3d(int fd, struct mbx_blit3d *b);		/* >= 0: seq if async */
int mbx_wait_jobs(int fd, struct mbx_wait *w);
int mbx_fb_info(int fd, struct mbx_fb_info *fb);	/* boot framebuffer */
int mbx_export(int fd, uint32_t handle, int cloexec);	/* dma-buf fd for contiguous display buffers */

#endif
