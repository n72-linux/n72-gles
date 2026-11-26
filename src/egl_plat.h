/* SPDX-License-Identifier: MIT */
/* n72-gles: what EGL needs from the platform (device: the MBX render node; host: memory). */
#ifndef EGL_PLAT_H
#define EGL_PLAT_H

#include <stdint.h>
#include "gl_context.h"
#include "present.h"

struct egl_display_plat {
	int fd;
	int fd_external;	/* given by n72_egl_set_mbx_fd(): not closed by eglTerminate */
	uint32_t screen_w, screen_h, screen_stride;
};

#pragma GCC visibility push(hidden)
extern int egl_plat_user_fd;	/* n72_egl_set_mbx_fd(), -1 by default */

int egl_plat_open(struct egl_display_plat *p);
void egl_plat_close(struct egl_display_plat *p);
struct backend *egl_plat_backend(struct egl_display_plat *p);
/* an offscreen colour target (pbuffer) */
int egl_plat_target_alloc(struct egl_display_plat *p, struct be_target *t, uint32_t w, uint32_t h);
void egl_plat_target_free(struct egl_display_plat *p, struct be_target *t);
/* a framebuffer object's colour buffer: like a pbuffer, but CPU-cached where
 * the platform can (t->cached; the GL flushes before reading it back) */
int egl_plat_rt_alloc(struct egl_display_plat *p, struct be_target *t, uint32_t w, uint32_t h);
/* a depth buffer for t (tiles * 512 bytes) */
int egl_plat_depth_alloc(struct egl_display_plat *p, struct be_target *t);
void egl_plat_depth_free(struct egl_display_plat *p, struct be_target *t);
/* a stencil buffer for t (software backend only; MBX Lite omits HW stencil) */
int egl_plat_stencil_alloc(struct egl_display_plat *p, struct be_target *t);
void egl_plat_stencil_free(struct egl_display_plat *p, struct be_target *t);
/* presentation for a window with these n72_native_window flags */
const struct present_ops *egl_plat_present(struct egl_display_plat *p, uint32_t flags);
#pragma GCC visibility pop

static inline uint32_t depth_buffer_size(uint32_t w, uint32_t h)
{
	return ((w + 15) / 16 * 2) * ((h + 15) / 16) * 512;
}

#endif
