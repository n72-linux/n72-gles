/* SPDX-License-Identifier: MIT */
/*
 * n72-gles, ARM only (run under qemu-arm): n72_blocks16_copy against the C
 * loop it replaces, for block rows of 1 to 130 blocks, several row pitches,
 * scattered block positions (as a twiddled store's column table gives
 * them), with the store's other words left alone. The source rows end at an
 * unmapped page, so a load past them faults.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void n72_blocks16_copy(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, size_t row);

static uint32_t ld32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void ref_blocks16(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, size_t row)
{
	const uint8_t *s1 = s0 + row, *s2 = s1 + row, *s3 = s2 + row;
	int bx;

	for (bx = 0; bx < nb; bx++, s0 += 8, s1 += 8, s2 += 8, s3 += 8) {
		uint32_t *d = drow + col[bx], a, b;

		a = ld32(s0); b = ld32(s1);
		d[0] = (a & 0xffff) | b << 16;
		d[1] = a >> 16 | (b & 0xffff0000u);
		a = ld32(s2); b = ld32(s3);
		d[2] = (a & 0xffff) | b << 16;
		d[3] = a >> 16 | (b & 0xffff0000u);
		a = ld32(s0 + 4); b = ld32(s1 + 4);
		d[4] = (a & 0xffff) | b << 16;
		d[5] = a >> 16 | (b & 0xffff0000u);
		a = ld32(s2 + 4); b = ld32(s3 + 4);
		d[6] = (a & 0xffff) | b << 16;
		d[7] = a >> 16 | (b & 0xffff0000u);
	}
}

void n72_blocks32_copy(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, size_t row);

static void ref_blocks32(uint32_t *drow, const uint32_t *col, int nb, const uint8_t *s0, size_t row)
{
	const uint8_t *s1 = s0 + row, *s2 = s1 + row, *s3 = s2 + row;
	int bx;

	for (bx = 0; bx < nb; bx++, s0 += 16, s1 += 16, s2 += 16, s3 += 16) {
		uint32_t *d = drow + col[bx];

		d[0] = ld32(s0);       d[1] = ld32(s1);
		d[2] = ld32(s0 + 4);   d[3] = ld32(s1 + 4);
		d[4] = ld32(s2);       d[5] = ld32(s3);
		d[6] = ld32(s2 + 4);   d[7] = ld32(s3 + 4);
		d[8] = ld32(s0 + 8);   d[9] = ld32(s1 + 8);
		d[10] = ld32(s0 + 12); d[11] = ld32(s1 + 12);
		d[12] = ld32(s2 + 8);  d[13] = ld32(s3 + 8);
		d[14] = ld32(s2 + 12); d[15] = ld32(s3 + 12);
	}
}

int main(void)
{
	static const size_t rows[] = { 8, 16, 512, 1040, 2048 };
	enum { MAXB = 130, STORE = 8 * 4 * MAXB + 64 };
	static uint32_t got[STORE], want[STORE], col[MAXB];
	size_t page = (size_t)sysconf(_SC_PAGESIZE), srcsize = 4 * 2048 + 16 * MAXB, maplen = (srcsize + page - 1) / page * page, r;
	uint8_t *map = mmap(NULL, maplen + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint32_t seed = 7;
	long checks = 0, fails = 0;
	int nb, i;

	if (map == MAP_FAILED || mprotect(map + maplen, page, PROT_NONE)) {
		perror("mmap");
		return 2;
	}
	for (i = 0; i < (int)maplen; i++) {
		seed = seed * 1664525u + 1013904223u;
		map[i] = (uint8_t)(seed >> 24);
	}
	for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++)
		for (nb = 0; nb <= MAXB; nb++) {
			size_t row = rows[r] < (size_t)nb * 8 ? ((size_t)nb * 8 + 3) & ~3u : rows[r];
			/* the last image row ends exactly at the unmapped page */
			const uint8_t *s0 = map + maplen - 3 * row - (size_t)nb * 8;
			int order = nb % 3;

			/* block positions: in order, reversed, or every other one first (8 words each, some gaps) */
			for (i = 0; i < nb; i++) {
				int k = order == 0 ? i : order == 1 ? nb - 1 - i : (i * 2 < nb ? i * 2 : (i - (nb + 1) / 2) * 2 + 1);

				col[i] = (uint32_t)k * 8 + (uint32_t)(k / 7) * 0;
			}
			memset(got, 0x5a, sizeof(got));
			memset(want, 0x5a, sizeof(want));
			n72_blocks16_copy(got + 16, col, nb, s0, row);
			ref_blocks16(want + 16, col, nb, s0, row);
			checks++;
			if (memcmp(got, want, sizeof(got))) {
				if (fails++ < 10)
					printf("FAIL: %d blocks, row pitch %zu\n", nb, row);
			}
		}
	printf("n72_blocks16_copy: %ld checks, %ld failures\n", checks, fails);
	{
		/* 32-bit texels: 16 words a block, 0 to 65 blocks */
		static uint32_t got32[16 * 66 + 64], want32[16 * 66 + 64], col32[66];
		long c0 = checks, f0 = fails;

		for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++)
			for (nb = 0; nb <= 65; nb++) {
				size_t row = rows[r] < (size_t)nb * 16 ? (size_t)nb * 16 : rows[r];
				const uint8_t *s0 = map + maplen - 3 * row - (size_t)nb * 16;
				int order = nb % 3;

				for (i = 0; i < nb; i++) {
					int k = order == 0 ? i : order == 1 ? nb - 1 - i : (i * 2 < nb ? i * 2 : (i - (nb + 1) / 2) * 2 + 1);

					col32[i] = (uint32_t)k * 16;
				}
				memset(got32, 0x5a, sizeof(got32));
				memset(want32, 0x5a, sizeof(want32));
				n72_blocks32_copy(got32 + 32, col32, nb, s0, row);
				ref_blocks32(want32 + 32, col32, nb, s0, row);
				checks++;
				if (memcmp(got32, want32, sizeof(got32)) && fails++ < 10)
					printf("FAIL: %d blocks of 32-bit texels, row pitch %zu\n", nb, row);
			}
		printf("n72_blocks32_copy: %ld checks, %ld failures\n", checks - c0, fails - f0);
	}
	return fails != 0;
}
