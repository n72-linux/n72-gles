/* SPDX-License-Identifier: MIT */
/*
 * Tiny assembler for the PowerVR MBX Lite vertex processor ("VGPLite"),
 * verified directly on hardware.
 *
 * An instruction is two words:
 *   A: 4:0 opcode, 5/6/7 negate source 1/2/3, 15:8 / 23:16 / 31:24 swizzle of
 *      source 1/2/3 (2 bits per destination component, x in the low bits)
 *   B: 31:26 destination (0x10 | n = temporary rn, else output n), 25:22
 *      write mask (x = bit 22), 17:16 / 19:18 / 21:20 type of source 1/2/3
 *      (0 vertex input, 1 constant, 2 temporary), 15 constant indexed by the
 *      address register, 14:12 constant number bits 6:4, 3:0 / 7:4 / 11:8
 *      register number of source 1/2/3. Constant numbers are relative to the
 *      section's base (section definition bits 23:20, in units of 16).
 * Only one constant register can be read per instruction (several sources
 * may use it with different swizzles).
 */
#ifndef VGP_ASM_H
#define VGP_ASM_H

#include <stdint.h>

enum {
	VGP_MOV = 1, VGP_ADD = 2, VGP_MAD = 3, VGP_MUL = 4, VGP_RCP = 5, VGP_RSQ = 6, VGP_DP3 = 7, VGP_DP4 = 8,
	VGP_MIN = 9, VGP_MAX = 10, VGP_SLT = 11, VGP_SGE = 12, VGP_EXPP = 13, VGP_LOGP = 14, VGP_LIT = 15,
	VGP_DST = 16, VGP_ARL = 18, VGP_EXP = 19,
};

/* outputs */
enum { VGP_OPOS = 0, VGP_OD0 = 1, VGP_OD1 = 2, VGP_OT0 = 3, VGP_OT1 = 4, VGP_OCLIP = 5 };
#define VGP_TMP(n)	(0x10 | (n))

/* swizzles */
#define VGP_SW(x, y, z, w)	((x) | (y) << 2 | (z) << 4 | (w) << 6)
#define VGP_XYZW	0xe4
#define VGP_ZYXW	0xc6	/* RGBA <-> the hardware's BGRA */
#define VGP_XXXX	0x00
#define VGP_YYYY	0x55
#define VGP_ZZZZ	0xaa
#define VGP_WWWW	0xff

/* write masks */
#define VGP_MX	1
#define VGP_MY	2
#define VGP_MZ	4
#define VGP_MW	8
#define VGP_MALL 15

/* source operand: 6:0 register, 7 indexed, 9:8 type, 10 negate, 23:16 swizzle, 31 valid */
typedef uint32_t vgp_src;
#define VGP_SRC_(type, reg, sw)	(0x80000000u | (uint32_t)(sw) << 16 | (type) << 8 | (reg))
#define VGP_V(n)	VGP_SRC_(0, n, VGP_XYZW)		/* vertex input register */
#define VGP_C(n)	VGP_SRC_(1, n, VGP_XYZW)		/* constant (absolute number) */
#define VGP_CA(n)	(VGP_SRC_(1, n, VGP_XYZW) | 0x80)	/* constant n + address register */
#define VGP_R(n)	VGP_SRC_(2, n, VGP_XYZW)		/* temporary */
#define VGP_SWZ(s, sw)	(((s) & ~0x00ff0000u) | (uint32_t)(sw) << 16)
#define VGP_NEG(s)	((s) ^ 0x400)
#define VGP_NONE	0

/*
 * Encode one instruction into w[0..1]. base = the section's constant base
 * (a multiple of 16). Returns 0, or -1 if the operands cannot be encoded
 * (constant out of the window, or two different constants).
 */
static inline int vgp_ins(uint32_t *w, int base, int op, int dst, int mask, vgp_src s1, vgp_src s2, vgp_src s3)
{
	vgp_src s[3] = { s1, s2, s3 };
	uint32_t a = (uint32_t)op, b = (uint32_t)dst << 26 | (uint32_t)mask << 22;
	int i, ext = -1;

	for (i = 0; i < 3; i++) {
		uint32_t type, reg;

		if (!s[i]) {
			a |= (uint32_t)VGP_XYZW << (8 + 8 * i);
			continue;
		}
		type = s[i] >> 8 & 3;
		reg = s[i] & 0x7f;
		a |= (s[i] >> 16 & 0xff) << (8 + 8 * i);
		if (s[i] & 0x400)
			a |= 1u << (5 + i);
		if (type == 1) {
			int rel = (int)reg - base, e;

			if (rel < 0 || rel > 0x7f)
				return -1;
			e = rel >> 4 | (s[i] & 0x80 ? 8 : 0);
			if (ext >= 0 && e != ext)
				return -1;
			ext = e;
			reg = (uint32_t)rel & 0xf;
		}
		b |= type << (16 + 2 * i) | reg << (4 * i);
	}
	if (ext >= 0)
		b |= (uint32_t)ext << 12;
	w[0] = a;
	w[1] = b;
	return 0;
}

/* TA stream words around programs */
#define VGP_SECTION_WORD(slot)			(0x80000000u | 1u << (slot))
/* hint: hardware section hint in bits 27:24 (1 or 2 for plain sections; no observed hardware effect) */
#define VGP_SECTION_DEF(start, end, base, loops, hint) \
	((uint32_t)(hint) << 24 | (uint32_t)((base) >> 4) << 20 | (uint32_t)((loops) - 1) << 16 | (uint32_t)(end) << 8 | (start))
#define VGP_CODE_WORD(start, end)		(0x90000000u | (uint32_t)(start) << 16 | (end))
#define VGP_CONST_WORD(first, last)		(0xa0000000u | (uint32_t)(first) << 16 | (last))
/* second word of a primitive header for transformed-by-the-VGP vertices */
static inline uint32_t vgp_enables(uint32_t sections, uint32_t user_clip_planes)
{
	uint32_t first = 0;

	while (first < 15 && !(sections >> first & 1))
		first++;
	return 0xf0000000u | user_clip_planes << 20 | first << 16 | sections;
}

#endif
