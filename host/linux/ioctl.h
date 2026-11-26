/* SPDX-License-Identifier: MIT */
/* host shim so kernel UAPI headers compile on macOS for unit tests */
#ifndef HOST_LINUX_IOCTL_H
#define HOST_LINUX_IOCTL_H
#ifdef __linux__
#include_next <linux/ioctl.h>
#else
#define _IOC(dir, type, nr, size) (((dir) << 30) | ((size) << 16) | ((type) << 8) | (nr))
#define _IO(t, n) _IOC(0, (t), (n), 0)
#define _IOR(t, n, s) _IOC(2, (t), (n), sizeof(s))
#define _IOW(t, n, s) _IOC(1, (t), (n), sizeof(s))
#define _IOWR(t, n, s) _IOC(3, (t), (n), sizeof(s))
#endif
#endif
