/* SPDX-License-Identifier: MIT */
/* n72-gles: what EGL's GBM platform needs from gbm.c. */
#ifndef GBM_INT_H
#define GBM_INT_H

#include <gbm.h>
#include "present.h"

#define N72_GBM_MAGIC_DEV	0x4e374744
#define N72_GBM_MAGIC_SURF	0x4e374753

#pragma GCC visibility push(hidden)
int n72_gbm_is_device(const void *p);
int n72_gbm_is_surface(const void *p);
int n72_gbm_gpu_fd(struct gbm_device *gbm);		/* the MBX render-node fd EGL must use */
void n72_gbm_surface_size(struct gbm_surface *s, uint32_t *w, uint32_t *h, uint32_t *format);
struct gbm_device *n72_gbm_surface_device(struct gbm_surface *s);
void *n72_gbm_bo_cpu(struct gbm_bo *bo);		/* the bo's CPU mapping (the host tests look at pixels) */

/* present ops over a gbm_surface: set p->priv to the gbm_surface before init */
extern const struct present_ops present_gbm_ops;
#pragma GCC visibility pop

#endif
