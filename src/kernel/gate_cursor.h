/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * GATE_CURSOR (docs/AMDGPU-P2C-PLAN.md 2.3, decision 3): the writes one cursor
 * call on head 0 may make. Its own class, never nested in GATE_COMMIT or
 * GATE_MODESET (their tables are not edited). Portable C on the backend types,
 * so the kernel gate (trace.c) and the host replay (tests/host_selftest.c) run
 * the same rules. Every DMUB command and every SMU or DMCUB register is
 * refused.
 */
#ifndef RDCN_GATE_CURSOR_H
#define RDCN_GATE_CURSOR_H

#include "dcn_backend.h"

#define GC_WRITE_BUDGET	16	/* per call; an attribute call is 10 writes, a position 5-7 (V P2c.1) */
/* MPC CUR_VUPDATE_LOCK_SET0 (OPP0): seg3 0x9000 + 0x513 dwords (dcn_3_1_4_offset.h) */
#define GC_CURSOR_LOCK	0x2544c
#define GC_CURSOR_CONTROL	0x0ece0	/* HUBP0 CURSOR0_0_CURSOR_CONTROL */
#define GC_CNVC_CONTROL		0x106c4	/* CNVC_CUR0_CURSOR0_CONTROL */
#define GC_SURFACE		0x0ece4	/* CURSOR0_0_CURSOR_SURFACE_ADDRESS (low dword) */
#define GC_SURFACE_HI		0x0ece8	/* CURSOR0_0_CURSOR_SURFACE_ADDRESS_HIGH */
#define GC_SIZE			0x0ecec	/* CURSOR0_0_CURSOR_SIZE: width 24:16, height 8:0 */
#define GC_POSITION		0x0ecf0	/* CURSOR0_0_CURSOR_POSITION: x 29:16, y 13:0 */
#define GC_HOT_SPOT		0x0ecf4	/* CURSOR0_0_CURSOR_HOT_SPOT: x 23:16, y 7:0 */
#define GC_MEM_PWR_STATUS	0x0ed04	/* CURSOR0_0_CURSOR_MEM_PWR_STATUS: read only (plan R8) */

enum { GC_OK, GC_REFUSED };

/* one cursor call: begin resets the per-call part; addr persists (the programmed surface) */
struct gc_call {
	uint64 mc_base;		/* fb_mc_base: the buffers' MC addresses */
	uint32 max;		/* the SIZE limit per axis */
	uint32 addr;		/* the SURFACE_ADDRESS low dword last accepted; 0: none */
	uint32 writes;		/* in this call */
	bool locked;		/* the MPC cursor lock is set (a 1 without its 0 yet) */
};

void gc_begin(struct gc_call* c);
/* a write (BAR5 dword offset, as gm_reg_class): GC_OK or GC_REFUSED (the call then aborts) */
int gc_reg_class(struct gc_call* c, uint32 dword, uint32 v);
/* a register of the class by its byte offset (the dry plans' names); NULL: not one */
const char* gc_reg_name(uint32 b);

#endif	/* RDCN_GATE_CURSOR_H */
