/* SPDX-License-Identifier: MIT */
#ifndef MBXMEM_HOST_H
#define MBXMEM_HOST_H
#include <stdint.h>
#include <drm/apple_mbx_drm.h>

extern uint32_t *host_ta_words;		/* the last submitted TA stream */
extern uint32_t host_ta_count;
extern struct mbx_ta_frame host_ta_last;
extern int host_ta_submits;
extern uint32_t *host_ta_log;		/* every stream submitted since host_ta_log_count was last zeroed, one after the other */
extern uint32_t host_ta_log_count;
extern int host_ta_async, host_waits;	/* MBX_TA_ASYNC frames, mbx_wait_jobs calls */
extern uint32_t host_seq_sub, host_seq_waited;
extern int host_ta_gem_submits;
extern uint32_t host_ta_last_handle;
extern int host_nogpu_allocs;

#endif
