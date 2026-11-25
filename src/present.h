/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: the presentation interface behind EGL window surfaces.
 *
 * A present backend owns N colour buffers the GPU can render into (as TA
 * targets) and shows one of them. Implementations:
 *   present_kms   three contiguous buffers exported to KMS (n72-clcd)
 *                 as dma-bufs, DRM page flips with events (preferred)
 *   present_copy  one buffer, 2D-engine copy into the boot framebuffer
 *                 (no KMS, N72_NOKMS, or N72_WINDOW_NO_FLIP; present_flip.c)
 *   present_mem   host: malloc'd buffers, optional PPM dumps
 */
#ifndef PRESENT_H
#define PRESENT_H

#include <stdint.h>
#include "gl_context.h"

#define PRESENT_MAX_BUFS 4

struct present {
	const struct present_ops *ops;
	void *priv;
	int fd;				/* the MBX render node (device) */
	uint32_t width, height, stride;	/* of the buffers; the target may use a smaller width/height */
	int nbuf;
	struct be_target buf[PRESENT_MAX_BUFS];	/* colour planes only (depth is the surface's) */
};

struct present_ops {
	const char *name;
	/*
	 * The buffers are shared with a client that locks and releases them
	 * (gbm): EGL calls acquire() when the next frame begins, not at the
	 * swap, and acquire() returns -1 instead of waiting when there is no
	 * buffer to render into.
	 */
	int late_acquire;
	int (*init)(struct present *p);		/* fd/width/height set by the caller; allocates buf[] */
	int (*acquire)(struct present *p);		/* index of a buffer free for rendering (may wait) */
	int (*present)(struct present *p, int idx, int interval);	/* show it; interval 0 = no vsync wait */
	void (*finish)(struct present *p);		/* all presents done (before reading buffers back) */
	void (*destroy)(struct present *p);
};

#pragma GCC visibility push(hidden)
extern const struct present_ops present_kms_ops;
extern const struct present_ops present_copy_ops;
extern const struct present_ops present_mem_ops;
#pragma GCC visibility pop

#endif
