/* SPDX-License-Identifier: MIT */
#ifndef MBXMEM_HOST_H
#define MBXMEM_HOST_H
#include <stdint.h>
#include <linux/apple-mbx.h>

extern uint32_t *host_ta_words;		/* the last submitted TA stream */
extern uint32_t host_ta_count;
extern struct mbx_ta_frame host_ta_last;
extern int host_ta_submits;

#endif
