/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: libgbm (generic buffer management), the Mesa-compatible subset
 * that KMS clients (SDL2's kmsdrm video driver, kmscube-style programs)
 * use to get scan-out buffers that EGL renders into.
 *
 * Buffers are physically contiguous MBX GPU buffers (the display controller
 * has no IOMMU). They are allocated through the GPU (the DRM render node,
 * opened by gbm_create_device) and imported into the caller's DRM device fd
 * as PRIME handles, so gbm_bo_get_handle() can go straight to
 * drmModeAddFB(2). Formats: XRGB8888 and ARGB8888, linear, one plane.
 *
 * The function and type names, the fourcc codes and the GBM_BO_USE_* values
 * follow Mesa's gbm.h so programs built against Mesa's header link and run
 * against this library unchanged.
 */
#ifndef _GBM_H_
#define _GBM_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gbm_device;
struct gbm_bo;
struct gbm_surface;

union gbm_bo_handle {
	void *ptr;
	int32_t s32;
	uint32_t u32;
	int64_t s64;
	uint64_t u64;
};

#define __gbm_fourcc_code(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | \
				       ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define GBM_FORMAT_XRGB8888	__gbm_fourcc_code('X', 'R', '2', '4')
#define GBM_FORMAT_ARGB8888	__gbm_fourcc_code('A', 'R', '2', '4')
#define GBM_FORMAT_XBGR8888	__gbm_fourcc_code('X', 'B', '2', '4')	/* not supported */
#define GBM_FORMAT_ABGR8888	__gbm_fourcc_code('A', 'B', '2', '4')	/* not supported */
#define GBM_FORMAT_RGB565	__gbm_fourcc_code('R', 'G', '1', '6')	/* not supported */

/* the old gbm_bo_format names */
enum gbm_bo_format {
	GBM_BO_FORMAT_XRGB8888,
	GBM_BO_FORMAT_ARGB8888,
};

#define GBM_BO_USE_SCANOUT	(1 << 0)
#define GBM_BO_USE_CURSOR	(1 << 1)
#define GBM_BO_USE_CURSOR_64X64	GBM_BO_USE_CURSOR
#define GBM_BO_USE_RENDERING	(1 << 2)
#define GBM_BO_USE_WRITE	(1 << 3)
#define GBM_BO_USE_LINEAR	(1 << 4)
#define GBM_BO_USE_PROTECTED	(1 << 5)

#define DRM_FORMAT_MOD_LINEAR_GBM	0ull	/* DRM_FORMAT_MOD_LINEAR */

int gbm_device_get_fd(struct gbm_device *gbm);
const char *gbm_device_get_backend_name(struct gbm_device *gbm);
int gbm_device_is_format_supported(struct gbm_device *gbm, uint32_t format, uint32_t usage);
int gbm_device_get_format_modifier_plane_count(struct gbm_device *gbm, uint32_t format, uint64_t modifier);
void gbm_device_destroy(struct gbm_device *gbm);
struct gbm_device *gbm_create_device(int fd);

struct gbm_bo *gbm_bo_create(struct gbm_device *gbm, uint32_t width, uint32_t height,
			     uint32_t format, uint32_t flags);
struct gbm_bo *gbm_bo_create_with_modifiers(struct gbm_device *gbm, uint32_t width, uint32_t height,
					    uint32_t format, const uint64_t *modifiers, unsigned int count);
struct gbm_bo *gbm_bo_create_with_modifiers2(struct gbm_device *gbm, uint32_t width, uint32_t height,
					     uint32_t format, const uint64_t *modifiers, unsigned int count,
					     uint32_t flags);
uint32_t gbm_bo_get_width(struct gbm_bo *bo);
uint32_t gbm_bo_get_height(struct gbm_bo *bo);
uint32_t gbm_bo_get_stride(struct gbm_bo *bo);
uint32_t gbm_bo_get_stride_for_plane(struct gbm_bo *bo, int plane);
uint32_t gbm_bo_get_format(struct gbm_bo *bo);
uint32_t gbm_bo_get_bpp(struct gbm_bo *bo);
uint32_t gbm_bo_get_offset(struct gbm_bo *bo, int plane);
struct gbm_device *gbm_bo_get_device(struct gbm_bo *bo);
union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo);
union gbm_bo_handle gbm_bo_get_handle_for_plane(struct gbm_bo *bo, int plane);
int gbm_bo_get_fd(struct gbm_bo *bo);
int gbm_bo_get_fd_for_plane(struct gbm_bo *bo, int plane);
uint64_t gbm_bo_get_modifier(struct gbm_bo *bo);
int gbm_bo_get_plane_count(struct gbm_bo *bo);
int gbm_bo_write(struct gbm_bo *bo, const void *buf, size_t count);
void gbm_bo_set_user_data(struct gbm_bo *bo, void *data,
			  void (*destroy_user_data)(struct gbm_bo *, void *));
void *gbm_bo_get_user_data(struct gbm_bo *bo);
void gbm_bo_destroy(struct gbm_bo *bo);

struct gbm_surface *gbm_surface_create(struct gbm_device *gbm, uint32_t width, uint32_t height,
				       uint32_t format, uint32_t flags);
struct gbm_surface *gbm_surface_create_with_modifiers(struct gbm_device *gbm, uint32_t width,
						      uint32_t height, uint32_t format,
						      const uint64_t *modifiers, unsigned int count);
struct gbm_surface *gbm_surface_create_with_modifiers2(struct gbm_device *gbm, uint32_t width,
						       uint32_t height, uint32_t format,
						       const uint64_t *modifiers, unsigned int count,
						       uint32_t flags);
struct gbm_bo *gbm_surface_lock_front_buffer(struct gbm_surface *surface);
void gbm_surface_release_buffer(struct gbm_surface *surface, struct gbm_bo *bo);
int gbm_surface_has_free_buffers(struct gbm_surface *surface);
void gbm_surface_destroy(struct gbm_surface *surface);

struct gbm_format_name_desc {
	char name[5];
};

char *gbm_format_get_name(uint32_t gbm_format, struct gbm_format_name_desc *desc);

#ifdef __cplusplus
}
#endif

#endif
