/* SPDX-License-Identifier: MIT */
/*
 * EGL platform types for n72-gles (iPod touch 2G, /dev/mbx). The native
 * window is a small struct describing the target (see <n72egl.h>); there
 * are no native pixmaps.
 */
#ifndef __eglplatform_h_
#define __eglplatform_h_

#include <KHR/khrplatform.h>

#ifndef EGLAPI
#define EGLAPI KHRONOS_APICALL
#endif
#ifndef EGLAPIENTRY
#define EGLAPIENTRY KHRONOS_APIENTRY
#endif
#define EGLAPIENTRYP EGLAPIENTRY *

struct n72_native_window;
struct n72_native_pixmap;
typedef struct n72_native_window *EGLNativeWindowType;
typedef struct n72_native_pixmap *EGLNativePixmapType;	/* see <n72egl.h> */
typedef void *EGLNativeDisplayType;

/* EGL 1.2 names */
typedef EGLNativeDisplayType NativeDisplayType;
typedef EGLNativePixmapType NativePixmapType;
typedef EGLNativeWindowType NativeWindowType;

typedef khronos_int32_t EGLint;

/* C++ / C cast for the EGL_NO_* and EGL_DEFAULT_DISPLAY macros */
#if defined(__cplusplus)
#define EGL_CAST(type, value) (static_cast<type>(value))
#else
#define EGL_CAST(type, value) ((type)(value))
#endif

/* EGL_KHR_image / EGL_KHR_fence_sync types (unused here) */
typedef intptr_t EGLNativeFileDescriptorKHR;
typedef khronos_utime_nanoseconds_t EGLnsecsANDROID;

#endif /* __eglplatform_h_ */
