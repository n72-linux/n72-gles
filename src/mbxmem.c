/* SPDX-License-Identifier: MIT */
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/apple-mbx.h>
#include "mbxmem.h"

int mbx_open(void)
{
	return open("/dev/mbx", O_RDWR | O_CLOEXEC);
}

int mbx_alloc(int fd, uint32_t size, uint32_t flags, struct mbx_buf *b)
{
	struct mbx_alloc a = { .size = size, .flags = flags };
	void *p;

	memset(b, 0, sizeof(*b));
	if (ioctl(fd, MBX_IOC_ALLOC, &a))
		return -1;
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, a.mmap_offset);
	if (p == MAP_FAILED) {
		struct mbx_free f = { .handle = a.handle };

		ioctl(fd, MBX_IOC_FREE, &f);
		return -1;
	}
	b->cpu = p;
	b->gpu = a.gpu_addr;
	b->handle = a.handle;
	b->size = size;
	b->cached = (flags & MBX_ALLOC_CACHED) != 0;
	return 0;
}

void mbx_free(int fd, struct mbx_buf *b)
{
	struct mbx_free f = { .handle = b->handle };

	if (!b->cpu)
		return;
	munmap(b->cpu, b->size);
	ioctl(fd, MBX_IOC_FREE, &f);
	memset(b, 0, sizeof(*b));
}

static void sync_op(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size, uint32_t op)
{
	struct mbx_sync s = { .handle = b->handle, .op = op, .offset = off, .size = size };

	if (b->cached)
		ioctl(fd, MBX_IOC_SYNC, &s);
}

void mbx_clean(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size)
{
	sync_op(fd, b, off, size, MBX_SYNC_CLEAN);
}

void mbx_flush(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size)
{
	sync_op(fd, b, off, size, MBX_SYNC_FLUSH);
}

int mbx_ta_submit(int fd, struct mbx_ta_frame *f)
{
	return ioctl(fd, MBX_IOC_TA_FRAME, f);
}
