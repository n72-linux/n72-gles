/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: the EGL native window type.
 *
 * A window surface draws into scan-out buffers and eglSwapBuffers page-flips
 * them at vblank (MBX_IOC_FLIP). width/height 0 mean the whole display
 * (320x480). A smaller window renders that size into the top-left corner
 * of the display.
 */
#ifndef N72EGL_H
#define N72EGL_H

#include <stdint.h>

struct n72_native_window {
	uint32_t width;		/* 0: display width */
	uint32_t height;	/* 0: display height */
	uint32_t flags;		/* N72_WINDOW_* */
};

#define N72_WINDOW_NO_FLIP	(1u << 0)	/* copy to the framebuffer with the 2D engine instead of flipping */
#define N72_WINDOW_NO_KMS	(1u << 1)	/* flip with MBX_IOC_FLIP, not through KMS */

/*
 * External render targets ("pixmaps"): memory the caller owns, already
 * allocated through /dev/mbx (MBX_IOC_ALLOC) - e.g. n72-ui's scan-out and
 * layer buffers. eglCreatePixmapSurface(dpy, config, &pixmap, NULL) makes a
 * surface that renders straight into it:
 *   - the existing pixels are the background (nothing is cleared unless
 *     the app calls glClear);
 *   - no depth buffer, whatever the config says (blending works: blended
 *     objects only vanish from scenes that carry a depth buffer);
 *   - glFinish() renders what was drawn so far and waits (the TA frame
 *     ioctl is synchronous), then the CPU may touch the pixels again;
 *     eglSwapBuffers() does the same for a pixmap surface;
 *   - glScissor / glViewport work as usual (the scissor is clipped on the
 *     CPU; a hardware draw-mask variant is behind N72_GLES_HW_SCISSOR);
 *   - the caller keeps the CPU cache coherent: FLUSH (clean + invalidate)
 *     the rectangle it drew with the CPU before rendering into it, nothing
 *     afterwards (the GPU writes straight to memory).
 * Requirements (checked, else EGL_BAD_NATIVE_PIXMAP): base 128-byte aligned,
 * stride a multiple of 64 bytes (the kernel's TA target check and the
 * hardware's 16-pixel stride unit), width/height <= 1024, width * 4 <=
 * stride. A sub-rectangle is a pixmap whose gpu_addr/cpu point at its
 * top-left pixel (x offset a multiple of 32 pixels) with the parent's stride.
 * Switching targets: one EGLSurface per target and eglMakeCurrent, or
 * n72_egl_pixmap_retarget() to point an existing pixmap surface at another
 * target (cheap: finishes the pending frame, no allocation).
 * n72_egl_set_mbx_fd() makes EGL use the caller's /dev/mbx descriptor (call
 * before eglInitialize; buffers mapped by another descriptor are not
 * necessarily visible to this one).
 */
struct n72_native_pixmap {
	uint32_t gpu_addr;	/* MBX GPU address of the top-left pixel */
	uint32_t handle;	/* MBX buffer handle (informational) */
	void *cpu;		/* CPU mapping of the same pixel (for glReadPixels / tests; may be NULL) */
	uint32_t width, height;	/* pixels */
	uint32_t stride;	/* bytes */
	uint32_t format;	/* N72_PIXMAP_XRGB8888 or N72_PIXMAP_ARGB8888 */
};

#define N72_PIXMAP_XRGB8888	0
#define N72_PIXMAP_ARGB8888	1

void n72_egl_set_mbx_fd(int fd);				/* -1: open /dev/mbx itself (default) */
int n72_egl_pixmap_retarget(void *egl_surface, const struct n72_native_pixmap *p);	/* 0 or -1 (EGL error set) */

/*
 * The current draw surface's colour buffer (XRGB8888, y down): for tests
 * and frame dumps. Call after glFinish(); NULL without a current surface.
 */
struct be_target;
const struct be_target *n72_egl_current_target(void);
int present_write_ppm(const char *path, const struct be_target *t);

#endif
