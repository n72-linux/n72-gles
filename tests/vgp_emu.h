/* SPDX-License-Identifier: MIT */
/*
 * n72-gles tests: a model of the MBX Lite vertex processor (VGPLite), enough to
 * run the programs be_mbx_tnl.c loads and check their results on the host.
 * Hardware semantics: temporaries and the address register start at zero for
 * every vertex; RCP, RSQ and EXP take the w component of their (swizzled)
 * source; one constant register per instruction.
 */
#ifndef VGP_EMU_H
#define VGP_EMU_H

#include <math.h>
#include <stdint.h>
#include <string.h>

struct vgp_emu {
	float c[128][4];	/* constants */
	uint32_t code[256][2];	/* instruction memory */
	uint32_t def[16];	/* section definitions */
	int bad;		/* something the model does not know was executed */
	int two_consts;		/* an instruction read two different constant registers */
	int nexec;		/* instructions executed for the last vertex */
};

/* Consume one program / constant load at w (0x8, 0x9, 0xa words); returns the words used, 0 if w is something else. */
static inline int vgp_emu_load(struct vgp_emu *e, const uint32_t *w)
{
	uint32_t h = w[0];
	int first, last, i;

	switch (h >> 28) {
	case 0x8:
		for (i = 0; i < 16; i++)
			if (h >> i & 1)
				e->def[i] = w[1];
		return 2;
	case 0x9:
		first = h >> 16 & 0xff; last = h & 0xffff;
		for (i = first; i <= last && i < 256; i++) {
			e->code[i][0] = w[1 + 2 * (i - first)];
			e->code[i][1] = w[2 + 2 * (i - first)];
		}
		return 1 + 2 * (last - first + 1);
	case 0xa:
		first = h >> 16 & 0x7f; last = h & 0xffff;
		for (i = first; i <= last && i < 128; i++)
			memcpy(e->c[i], &w[1 + 4 * (i - first)], 16);
		return 1 + 4 * (last - first + 1);
	}
	return 0;
}

/*
 * Run the enabled sections for one vertex. in: the eight input registers;
 * out: outputs 0 position, 1 colour (BGRA), 2 offset colour / fog, 3 and 4
 * texture coordinates, 5 clip distances.
 */
static inline void vgp_emu_vertex(struct vgp_emu *e, uint32_t enables, float in[8][4], float out[8][4])
{
	float r[16][4];
	int A = 0, slot;

	memset(r, 0, sizeof(r));
	memset(out, 0, 8 * 16);
	e->nexec = 0;
	for (slot = 0; slot < 16; slot++) {
		uint32_t def = e->def[slot];
		int start = def & 0xff, end = def >> 8 & 0xff, loops = (def >> 16 & 0xf) + 1, base = (def >> 20 & 0xf) << 4, l, pc;

		if (!(enables >> slot & 1))
			continue;
		for (l = 0; l < loops; l++) for (pc = start; pc <= end; pc++) {
			uint32_t a = e->code[pc][0], b = e->code[pc][1];
			int op = a & 0x1f, dst = b >> 26 & 0x3f, mask = b >> 22 & 0xf, ext = b >> 12 & 0xf, i, k, creg = -1;
			float s[3][4], res[4] = { 0, 0, 0, 0 }, *d;

			e->nexec++;
			for (i = 0; i < 3; i++) {
				int type = b >> (16 + 2 * i) & 3, reg = b >> (4 * i) & 0xf, sw = a >> (8 + 8 * i) & 0xff;
				const float *src;
				float t[4];

				if (type == 0) {
					src = in[reg & 7];
				} else if (type == 1) {
					int n = (base + ((ext & 7) << 4) + reg + (ext & 8 ? A : 0)) & 0x7f;

					if (creg >= 0 && creg != n)
						e->two_consts++;
					creg = n;
					src = e->c[n];
				} else if (type == 2) {
					src = r[reg];
				} else {
					e->bad++;
					src = r[0];
				}
				for (k = 0; k < 4; k++)
					t[k] = src[sw >> (2 * k) & 3];
				if (a >> (5 + i) & 1)
					for (k = 0; k < 4; k++)
						t[k] = -t[k];
				memcpy(s[i], t, 16);
			}
			switch (op) {
			case 1: memcpy(res, s[0], 16); break;
			case 2: for (k = 0; k < 4; k++) res[k] = s[0][k] + s[1][k]; break;
			case 3: for (k = 0; k < 4; k++) res[k] = s[0][k] * s[1][k] + s[2][k]; break;
			case 4: for (k = 0; k < 4; k++) res[k] = s[0][k] * s[1][k]; break;
			case 5: for (k = 0; k < 4; k++) res[k] = 1.f / s[0][3]; break;
			case 6: for (k = 0; k < 4; k++) res[k] = 1.f / sqrtf(fabsf(s[0][3])); break;
			case 7: for (k = 0; k < 4; k++) res[k] = s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2]; break;
			case 8: for (k = 0; k < 4; k++) res[k] = s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2] + s[0][3] * s[1][3]; break;
			case 9: for (k = 0; k < 4; k++) res[k] = s[0][k] < s[1][k] ? s[0][k] : s[1][k]; break;
			case 10: for (k = 0; k < 4; k++) res[k] = s[0][k] > s[1][k] ? s[0][k] : s[1][k]; break;
			case 11: for (k = 0; k < 4; k++) res[k] = s[0][k] < s[1][k] ? 1.f : 0.f; break;
			case 12: for (k = 0; k < 4; k++) res[k] = s[0][k] >= s[1][k] ? 1.f : 0.f; break;
			case 15:
				res[0] = 1.f; res[3] = 1.f;
				res[1] = s[0][0] > 0.f ? s[0][0] : 0.f;
				res[2] = s[0][0] > 0.f ? powf(s[0][1] > 0.f ? s[0][1] : 0.f, s[0][3]) : 0.f;
				break;
			case 16: res[0] = 1.f; res[1] = s[0][1] * s[1][1]; res[2] = s[0][2]; res[3] = s[1][3]; break;
			case 18: A = (int)floorf(s[0][0]); continue;
			case 19: for (k = 0; k < 4; k++) res[k] = powf(2.f, s[0][3]); break;
			default: e->bad++; break;
			}
			if (dst & 0x10)
				d = r[dst & 0xf];
			else
				d = out[dst & 7];
			if ((dst & 0x10) && (dst & 0xf) > 13)
				e->bad++;	/* r14 / r15 do not exist */
			for (k = 0; k < 4; k++)
				if (mask >> k & 1)
					d[k] = res[k];
		}
	}
}

/* Words a vertex takes for an input format word (after the leading 0), and its decode into the input registers. */
static inline int vgp_emu_fetch(uint32_t fmt, const uint32_t *w, float in[8][4])
{
	int reg, n = 0, k;

	for (reg = 0; reg < 8; reg++) {
		int t = fmt >> (4 * reg) & 0xf;
		float *o = in[reg];

		if (!t)
			continue;
		o[0] = o[1] = o[2] = 0.f; o[3] = 1.f;
		if (t <= 4) {
			memcpy(o, &w[n], 4 * t); n += t;
		} else if (t == 5 || t == 6) {
			for (k = 0; k < 4; k++)
				o[k] = (float)(w[n] >> (8 * k) & 0xff) * (t == 5 ? 1.f / 255.f : 1.f);
			n++;
		} else if (t == 7 || t == 8) {
			int words = t - 6;

			for (k = 0; k < 2 * words; k++)
				o[k] = (float)(int16_t)(w[n + k / 2] >> (16 * (k & 1)));
			n += words;
		} else if (t <= 12) {
			for (k = 0; k < t - 8; k++)
				o[k] = (float)(int32_t)w[n + k] * (1.f / 65536.f);
			n += t - 8;
		}
	}
	return n;
}

#endif
