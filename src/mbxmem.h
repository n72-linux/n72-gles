/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: the MBX GPU device, the DRM render node of the kernel's
 * apple-mbx driver (/dev/dri/renderD*). The helpers take its fd. (The
 * driver's older /dev/mbx node is not used.)
 */
#ifndef MBXMEM_H
#define MBXMEM_H

#include <stdint.h>
#include <stddef.h>

struct mbx_buf {
	void *cpu;
	uint32_t gpu, handle, size;
	int cached;
};

#pragma GCC visibility push(hidden)
int mbx_open(void);					/* render node fd, or -1 (message on stderr, errno set) */
int mbx_is_drm(int fd);					/* 1: fd is the MBX render node */
int mbx_alloc(int fd, uint32_t size, uint32_t flags, struct mbx_buf *b);	/* MBX_ALLOC_* flags */
void mbx_free(int fd, struct mbx_buf *b);
void mbx_clean(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size);	/* CPU wrote, GPU reads */
void mbx_flush(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size);	/* GPU wrote, CPU reads */

/* TA frame submission (real ioctl on the device; recorded by the host stub). */
struct mbx_ta_frame;
int mbx_ta_submit(int fd, struct mbx_ta_frame *f);

/* Device only (not in the host stub). Returns like the ioctls: < 0 with errno set on failure. */
struct mbx_blit3d;
struct mbx_wait;
struct mbx_fb_info;
int mbx_set_async(int fd, int on);			/* later 2D/3D jobs return their sequence number */
int mbx_submit_2d(int fd, const uint32_t *words, uint32_t count, uint32_t timeout_ms);	/* >= 0: seq if async */
int mbx_blit_3d(int fd, struct mbx_blit3d *b);		/* >= 0: seq if async */
int mbx_wait_jobs(int fd, struct mbx_wait *w);
int mbx_fb_info(int fd, struct mbx_fb_info *fb);	/* the boot framebuffer */
int mbx_export(int fd, uint32_t handle, int cloexec);	/* dma-buf fd (contiguous buffers for the display) */
/*
 * Not a function of the render node: always -1/ENOTTY. Kept so that n72-ui
 * trees from before their own render-node-only change (their mbx_gpu.c
 * still names it on the /dev/mbx path they no longer reach) go on linking
 * against this library. To go once those are merged.
 */
struct mbx_flip;
int mbx_flip(int fd, struct mbx_flip *f);
#pragma GCC visibility pop

#endif
