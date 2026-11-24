/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * GATE_CURSOR (docs/AMDGPU-P2C-PLAN.md 2.3). Allowed, head 0 only (byte
 * offsets, dcn_3_1_4_offset.h, seg2 0x34c0, seg3 0x9000), each with its value
 * rule; everything else is refused:
 *   HUBP0 CURSOR0_0_ CONTROL 0x0ece0      mode 2 (premultiplied ARGB), pitch
 *                                         64/128/256, no 2x magnify, no
 *                                         rotation/mirror bypass, enable only
 *                                         with a programmed address
 *     SURFACE_ADDRESS 0x0ece4             one of the two buffers (low dword)
 *     SURFACE_ADDRESS_HIGH 0x0ece8        the MC base's high dword
 *     SIZE 0x0ecec                        1..max per axis
 *     POSITION 0x0ecf0, HOT_SPOT 0x0ecf4, DST_OFFSET 0x0ecfc   inside their fields
 *   HUBPREQ0_CURSOR_SETTINGS 0x0ec70      any (DC writes a constant)
 *   CNVC_CUR0 CURSOR0_CONTROL 0x106c4     mode 2, enable only with an address
 *     COLOR0/COLOR1 0x106c8/0x106cc, FP_SCALE_BIAS 0x106d0   any
 *   MPC CUR_VUPDATE_LOCK_SET0 0x2544c     0 or 1
 * and at most GC_WRITE_BUDGET writes per call.
 */
#include "gate_cursor.h"
#include "rdcn_cursor.h"

#define CUR_SURFACE	GC_SURFACE
#define CUR_SURFACE_HI	GC_SURFACE_HI
#define CUR_SIZE	GC_SIZE
#define CUR_POSITION	GC_POSITION
#define CUR_HOT_SPOT	0x0ecf4
#define CUR_DST_OFFSET	0x0ecfc
#define CUR_SETTINGS	0x0ec70	/* HUBPREQ0_CURSOR_SETTINGS */
#define CNVC_COLOR0	0x106c8
#define CNVC_FP_SCALE	0x106d0
/* CURSOR0_0_CURSOR_CONTROL fields (dcn_3_1_4_sh_mask.h) */
#define CTL_ENABLE	0x00000001u
#define CTL_2X_MAGNIFY	0x00000010u
#define CTL_BYPASS	0x00100000u	/* CURSOR_XY_POSITION_ROTATION_AND_MIRRORING_BYPASS */
#define CTL_MODE(v)	((v) >> 8 & 7)
#define CTL_PITCH(v)	((v) >> 16 & 3)	/* 0: 64, 1: 128, 2: 256 (hubp1_get_cursor_pitch) */
#define CNVC_MODE(v)	((v) >> 4 & 7)
#define MODE_PREMUL	2	/* CURSOR_MODE_COLOR_PRE_MULTIPLIED_ALPHA */

void
gc_begin(struct gc_call* c)
{
	c->writes = 0;
	c->locked = false;
}

/* the low dword of buffer A or B, when neither crosses a 4 GiB line of the MC space */
static bool
surface_ok(const struct gc_call* c, uint32 v)
{
	uint64 a = c->mc_base + RDCN_CURSOR_BUF(0), b = c->mc_base + RDCN_CURSOR_BUF(1);
	return (b + RDCN_CURSOR_BUF_BYTES - 1) >> 32 == c->mc_base >> 32
		&& (v == (uint32)a || v == (uint32)b);
}

static bool
reg_ok(struct gc_call* c, uint32 b, uint32 v)
{
	switch (b) {
		case GC_CURSOR_CONTROL:
			return CTL_MODE(v) == MODE_PREMUL && CTL_PITCH(v) <= 2
				&& (v & (CTL_2X_MAGNIFY | CTL_BYPASS)) == 0 && (!(v & CTL_ENABLE) || c->addr != 0);
		case CUR_SURFACE:
			if (!surface_ok(c, v))
				return false;
			c->addr = v;
			return true;
		case CUR_SURFACE_HI:
			return v == (uint32)(c->mc_base >> 32);
		case CUR_SIZE:	/* width bits 24:16, height 8:0 */
			return (v & ~0x01ff01ffu) == 0 && (v >> 16) >= 1 && (v >> 16) <= c->max
				&& (v & 0x1ff) >= 1 && (v & 0x1ff) <= c->max;
		case CUR_POSITION:
			return (v & ~0x3fff3fffu) == 0;
		case CUR_HOT_SPOT:
			return (v & ~0x00ff00ffu) == 0;
		case CUR_DST_OFFSET:
			return (v & ~0x1fffu) == 0;
		case CUR_SETTINGS:
			return true;
		case GC_CNVC_CONTROL:
			return CNVC_MODE(v) == MODE_PREMUL && (!(v & 1) || c->addr != 0);
		case CNVC_COLOR0:
		case CNVC_COLOR0 + 4:
		case CNVC_FP_SCALE:
			return true;
		case GC_CURSOR_LOCK:
			if (v > 1)
				return false;
			c->locked = v == 1;
			return true;
	}
	return false;
}

const char*
gc_reg_name(uint32 b)
{
	switch (b) {
		case GC_CURSOR_CONTROL: return "CURSOR0_0_CURSOR_CONTROL";
		case CUR_SURFACE: return "CURSOR0_0_CURSOR_SURFACE_ADDRESS";
		case CUR_SURFACE_HI: return "CURSOR0_0_CURSOR_SURFACE_ADDRESS_HIGH";
		case CUR_SIZE: return "CURSOR0_0_CURSOR_SIZE";
		case CUR_POSITION: return "CURSOR0_0_CURSOR_POSITION";
		case CUR_HOT_SPOT: return "CURSOR0_0_CURSOR_HOT_SPOT";
		case CUR_DST_OFFSET: return "CURSOR0_0_CURSOR_DST_OFFSET";
		case CUR_SETTINGS: return "HUBPREQ0_CURSOR_SETTINGS";
		case GC_CNVC_CONTROL: return "CNVC_CUR0_CURSOR0_CONTROL";
		case CNVC_COLOR0: return "CNVC_CUR0_CURSOR0_COLOR0";
		case CNVC_COLOR0 + 4: return "CNVC_CUR0_CURSOR0_COLOR1";
		case CNVC_FP_SCALE: return "CNVC_CUR0_CURSOR0_FP_SCALE_BIAS";
		case GC_CURSOR_LOCK: return "MPC CUR_VUPDATE_LOCK_SET0";
	}
	return NULL;
}

int
gc_reg_class(struct gc_call* c, uint32 dword, uint32 v)
{
	return ++c->writes <= GC_WRITE_BUDGET && reg_ok(c, dword * 4, v) ? GC_OK : GC_REFUSED;
}
