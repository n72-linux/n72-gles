/* SPDX-License-Identifier: MIT */
/* n72-gles: /dev/mbx buffer helpers (GPU-visible memory). */
#ifndef MBXMEM_H
#define MBXMEM_H

#include <stdint.h>
#include <stddef.h>

struct mbx_buf {
	void *cpu;
	uint32_t gpu, handle, size;
	int cached;
};

int mbx_open(void);					/* /dev/mbx fd or -1 */
int mbx_alloc(int fd, uint32_t size, uint32_t flags, struct mbx_buf *b);
void mbx_free(int fd, struct mbx_buf *b);
void mbx_clean(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size);	/* CPU wrote, GPU reads */
void mbx_flush(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size);	/* GPU wrote, CPU reads */

/* TA frame submission (real ioctl on the device; recorded by the host stub). */
struct mbx_ta_frame;
int mbx_ta_submit(int fd, struct mbx_ta_frame *f);

#endif
