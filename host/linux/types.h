/* SPDX-License-Identifier: MIT */
#ifndef HOST_LINUX_TYPES_H
#define HOST_LINUX_TYPES_H
#ifdef __linux__
#include_next <linux/types.h>
#else
#include <stddef.h>
#include <stdint.h>
#ifndef __user
#define __user
#endif
typedef uint8_t __u8; typedef uint16_t __u16; typedef uint32_t __u32; typedef uint64_t __u64;
typedef int8_t __s8; typedef int16_t __s16; typedef int32_t __s32; typedef int64_t __s64;
typedef size_t __kernel_size_t;
#endif
#endif
