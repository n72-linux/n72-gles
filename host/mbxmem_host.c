#include <stdio.h>
/* SPDX-License-Identifier: MIT */
/*
 * n72-gles host stub for mbxmem: buffers in malloc memory, TA frames
 * recorded (the last stream is kept for the tests) and optionally rendered
 * nowhere. Lets be_mbx.c be unit-tested on the host.
 */
#include <stdlib.h>
#include <string.h>
#include <linux/apple-mbx.h>
#include "mbxmem.h"
#include "mbxmem_host.h"

uint32_t *host_ta_words;
uint32_t host_ta_count;
struct mbx_ta_frame host_ta_last;
int host_ta_submits;
uint32_t *host_ta_log;
uint32_t host_ta_log_count;
static uint32_t host_ta_log_cap;
int host_ta_async, host_waits;
uint32_t host_seq_sub, host_seq_waited;
int host_ta_gem_submits;
uint32_t host_ta_last_handle;
int host_nogpu_allocs;

#define HOST_MAX_BOS 256
static struct {
	uint32_t handle;
	void *cpu;
} host_bos[HOST_MAX_BOS];

static void host_bo_add(uint32_t handle, void *cpu)
{
	int i;

	for (i = 0; i < HOST_MAX_BOS; i++) {
		if (!host_bos[i].handle) {
			host_bos[i].handle = handle;
			host_bos[i].cpu = cpu;
			return;
		}
	}
}

static void host_bo_del(uint32_t handle)
{
	int i;

	for (i = 0; i < HOST_MAX_BOS; i++) {
		if (host_bos[i].handle == handle) {
			host_bos[i].handle = 0;
			host_bos[i].cpu = NULL;
			return;
		}
	}
}

static const uint32_t *host_bo_cpu(uint32_t handle)
{
	int i;

	for (i = 0; i < HOST_MAX_BOS; i++)
		if (host_bos[i].handle == handle)
			return (const uint32_t *)host_bos[i].cpu;
	return NULL;
}

int mbx_open(void) { return 1000; }

/* src/gbm.c: every fd is "the render node itself", so bo handles are the MBX handles (no PRIME import) */
int mbx_is_drm(int fd) { (void)fd; return 1; }
int mbx_export(int fd, uint32_t handle, int cloexec) { (void)fd; (void)handle; (void)cloexec; return -1; }

int mbx_alloc(int fd, uint32_t size, uint32_t flags, struct mbx_buf *b)
{
	static uint32_t next_gpu = 0x1000000;
	static uint32_t next_nogpu_handle = 0x8000;

	(void)fd;
	memset(b, 0, sizeof(*b));
	b->cpu = calloc(1, size);
	if (!b->cpu)
		return -1;
	if (flags & MBX_ALLOC_NO_GPU) {
		b->gpu = 0;
		b->handle = next_nogpu_handle++;
		host_nogpu_allocs++;
	} else {
		/* made-up addresses, kept below 32 MiB like the device's (texture word 2 holds address >> 7 in 18 bits) */
		if (next_gpu + size > 0x2000000)
			next_gpu = 0x1000000;
		b->gpu = next_gpu;
		next_gpu += (size + 4095) & ~4095u;
		b->handle = b->gpu >> 12;
	}
	b->size = size;
	b->cached = (flags & MBX_ALLOC_CACHED) != 0;
	host_bo_add(b->handle, b->cpu);
	return 0;
}

void mbx_free(int fd, struct mbx_buf *b)
{
	(void)fd;
	host_bo_del(b->handle);
	free(b->cpu);
	memset(b, 0, sizeof(*b));
}

void mbx_clean(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size) { (void)fd; (void)b; (void)off; (void)size; }
void mbx_flush(int fd, const struct mbx_buf *b, uint32_t off, uint32_t size) { (void)fd; (void)b; (void)off; (void)size; }

/*
 * N72_HOST_TA_HASH=1: at exit, a hash of every TA stream submitted, in order.
 * A change meant to send the same words (an optimisation of how they are
 * made) must leave it as it was: make test with it set, before and after.
 * N72_HOST_TA_DUMP=file (with it) also writes every word, one a line, to
 * find where two runs differ (about 1 GB for make test).
 */
static uint64_t ta_hash = 1469598103934665603ull, ta_hash_words;

static void ta_hash_print(void)
{
	fprintf(stderr, "TA streams: %llu words, hash %016llx\n", (unsigned long long)ta_hash_words,
		(unsigned long long)ta_hash);
}

int mbx_ta_submit(int fd, struct mbx_ta_frame *f)
{
	static int hash_on = -1, dump_on = -1;
	static FILE *dump;
	const uint32_t *w;

	(void)fd;
	if (f->flags & MBX_TA_GEM_WORDS) {
		w = host_bo_cpu((uint32_t)f->words);
		if (!w)
			return -1;
		host_ta_gem_submits++;
		host_ta_last_handle = (uint32_t)f->words;
	} else {
		w = (const uint32_t *)(uintptr_t)f->words;
	}
	if (hash_on < 0) {
		hash_on = getenv("N72_HOST_TA_HASH") != NULL;
		if (hash_on)
			atexit(ta_hash_print);
	}
	if (hash_on) {
		uint32_t i;

		for (i = 0; i < f->count; i++)
			ta_hash = (ta_hash ^ w[i]) * 1099511628211ull;
		ta_hash_words += f->count;
		if (dump_on < 0) {
			const char *e = getenv("N72_HOST_TA_DUMP");

			dump = e ? fopen(e, "w") : NULL;
			dump_on = dump != NULL;
		}
		for (i = 0; dump_on && i < f->count; i++)
			fprintf(dump, "%08x\n", w[i]);
	}
	free(host_ta_words);
	host_ta_words = malloc((size_t)f->count * 4);
	if (host_ta_words) {
		memcpy(host_ta_words, w, (size_t)f->count * 4);
		host_ta_count = f->count;
	}
	if (host_ta_log_count + f->count > host_ta_log_cap) {
		uint32_t cap = (host_ta_log_count + f->count) * 2;
		uint32_t *p = realloc(host_ta_log, (size_t)cap * 4);

		if (p) {
			host_ta_log = p;
			host_ta_log_cap = cap;
		}
	}
	if (host_ta_log_count + f->count <= host_ta_log_cap) {
		memcpy(host_ta_log + host_ta_log_count, w, (size_t)f->count * 4);
		host_ta_log_count += f->count;
	}
	host_ta_last = *f;
	host_ta_last.flags &= ~((3u << 8) | MBX_TA_GEM_WORDS);	/* MBX_TA_ASYNC, MBX_TA_FENCE, MBX_TA_GEM_WORDS: counted, not compared */
	host_ta_submits++;
	f->ta_us = 100;
	if (f->flags & (1u << 8)) {
		host_ta_async++;
		f->render_us = ++host_seq_sub;	/* seq */
	} else {
		f->render_us = 3000;
	}
	return 0;
}

int mbx_wait_jobs(int fd, struct mbx_wait *w)
{
	(void)fd;
	host_waits++;
	host_seq_waited = w->wait_seq;
	w->seq_submitted = w->seq_done = host_seq_sub;
	return 0;
}

/* No 2D engine on the host: callers fall back to their CPU paths. */
int mbx_submit_2d(int fd, const uint32_t *words, uint32_t count, uint32_t timeout_ms)
{
	(void)fd; (void)words; (void)count; (void)timeout_ms;
	return -1;
}
