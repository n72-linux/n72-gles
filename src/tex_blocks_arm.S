/* SPDX-License-Identifier: MIT */
/*
 * n72-gles: 4x4 blocks of 16-bit texels into a twiddled store, for the
 * ARM1176 (gl_texture.c store_blocks, the copy without conversion).
 *
 *	void n72_blocks16_copy(uint32_t *drow, const uint32_t *col, int nb,
 *			       const uint8_t *s0, size_t row);
 *
 * nb blocks of one block row: block bx goes to drow + col[bx] (words), its
 * four image rows are at s0 + 8 bx, + row, + 2 row, + 3 row (word aligned).
 * A block is 16 consecutive texels of the store, one 32-byte line: texel
 * (x, y) of the block at index 2x' + y' interleaved, so a store word holds
 * (x, y) and (x, y + 1).
 *
 * The C loop (blocks16) writes the eight words of a block one by one. This
 * CPU does not bring a line into the cache on a write, and a texture's store
 * is far larger than the cache, so each of those stores went to the bus
 * alone. Here the block is put together in eight registers and stored with
 * one STM, a burst (memset by STM against word stores, to memory that is not
 * in the cache, on the device: 2.4 times as fast).
 */
	.syntax	unified
	.arch	armv6
	.arm
	.text
	.global	n72_blocks16_copy
	.hidden	n72_blocks16_copy
	.type	n72_blocks16_copy, %function
	.p2align 5
n72_blocks16_copy:
	cmp	r2, #1
	bxlt	lr
	push	{r4, r5, r6, r7, r8, r9, r10, r11, lr}
	ldr	r12, [sp, #36]			@ row, in bytes
	add	r2, r1, r2, lsl #2		@ the end of col[]
	push	{r2}
	add	lr, r12, r12, lsl #1		@ 3 * row
1:
	add	r2, r3, #64			@ the rows' next lines
	pld	[r2]
	pld	[r2, r12]
	pld	[r2, r12, lsl #1]
	pld	[r2, lr]
	ldr	r4, [r3]			@ row 0: texels 0, 1
	ldr	r5, [r3, r12]			@ row 1
	ldr	r6, [r3, r12, lsl #1]		@ row 2
	ldr	r7, [r3, lr]			@ row 3
	ldr	r8, [r3, #4]!			@ row 0: texels 2, 3
	ldr	r9, [r3, r12]
	ldr	r10, [r3, r12, lsl #1]
	ldr	r11, [r3, lr]
	add	r3, r3, #4
	@ (a, b) = two texels of a row and of the row below -> (a0 | b0 << 16), (a1 | b1 << 16)
	pkhbt	r2, r4, r5, lsl #16
	pkhtb	r5, r5, r4, asr #16
	mov	r4, r2
	pkhbt	r2, r6, r7, lsl #16
	pkhtb	r7, r7, r6, asr #16
	mov	r6, r2
	pkhbt	r2, r8, r9, lsl #16
	pkhtb	r9, r9, r8, asr #16
	mov	r8, r2
	pkhbt	r2, r10, r11, lsl #16
	pkhtb	r11, r11, r10, asr #16
	mov	r10, r2
	ldr	r2, [r1], #4			@ where this block goes
	add	r2, r0, r2, lsl #2
	stmia	r2, {r4, r5, r6, r7, r8, r9, r10, r11}
	ldr	r2, [sp]
	cmp	r1, r2
	bne	1b
	add	sp, sp, #4
	pop	{r4, r5, r6, r7, r8, r9, r10, r11, pc}
	.size	n72_blocks16_copy, . - n72_blocks16_copy

/*
 *	void n72_blocks32_copy(uint32_t *drow, const uint32_t *col, int nb,
 *			       const uint8_t *s0, size_t row);
 *
 * The same for 32-bit texels (BGRA into an ARGB8888 store: an emulator's
 * XRGB8888 frame): a block is 16 words, two lines; its image rows are at
 * s0 + 16 bx. Store word 2k of a half is texel k of a row, word 2k + 1 the
 * texel below it. Two bursts a block.
 */
	.global	n72_blocks32_copy
	.hidden	n72_blocks32_copy
	.type	n72_blocks32_copy, %function
	.p2align 5
n72_blocks32_copy:
	cmp	r2, #1
	bxlt	lr
	push	{r4, r5, r6, r7, r8, r9, r10, r11, lr}
	ldr	r12, [sp, #36]			@ row, in bytes
	add	r2, r1, r2, lsl #2		@ the end of col[]
	push	{r2}
	add	lr, r12, r12, lsl #1		@ 3 * row
1:
	add	r2, r3, #64
	pld	[r2]
	pld	[r2, r12]
	pld	[r2, r12, lsl #1]
	pld	[r2, lr]
	add	r2, r3, #4
	ldr	r4, [r3]			@ row 0, texel 0
	ldr	r5, [r3, r12]			@ row 1, texel 0
	ldr	r6, [r2]			@ row 0, texel 1
	ldr	r7, [r2, r12]			@ row 1, texel 1
	ldr	r8, [r3, r12, lsl #1]		@ row 2, texel 0
	ldr	r9, [r3, lr]			@ row 3, texel 0
	ldr	r10, [r2, r12, lsl #1]		@ row 2, texel 1
	ldr	r11, [r2, lr]			@ row 3, texel 1
	ldr	r2, [r1]			@ where this block goes
	add	r2, r0, r2, lsl #2
	stmia	r2, {r4, r5, r6, r7, r8, r9, r10, r11}
	add	r3, r3, #8
	add	r2, r3, #4
	ldr	r4, [r3]			@ texels 2 and 3 the same way
	ldr	r5, [r3, r12]
	ldr	r6, [r2]
	ldr	r7, [r2, r12]
	ldr	r8, [r3, r12, lsl #1]
	ldr	r9, [r3, lr]
	ldr	r10, [r2, r12, lsl #1]
	ldr	r11, [r2, lr]
	ldr	r2, [r1], #4
	add	r3, r3, #8
	add	r2, r0, r2, lsl #2
	add	r2, r2, #32
	stmia	r2, {r4, r5, r6, r7, r8, r9, r10, r11}
	ldr	r2, [sp]
	cmp	r1, r2
	bne	1b
	add	sp, sp, #4
	pop	{r4, r5, r6, r7, r8, r9, r10, r11, pc}
	.size	n72_blocks32_copy, . - n72_blocks32_copy
	.section	.note.GNU-stack, "", %progbits
