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
 * The current draw surface's colour buffer (XRGB8888, y down): for tests
 * and frame dumps. Call after glFinish(); NULL without a current surface.
 */
struct be_target;
const struct be_target *n72_egl_current_target(void);
int present_write_ppm(const char *path, const struct be_target *t);

#endif
