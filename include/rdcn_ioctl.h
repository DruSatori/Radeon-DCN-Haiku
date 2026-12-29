/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * The radeon_dcn graphics node and radeon_dcn.accelerant (P2a.5,
 * docs/AMDGPU-P2A-PLAN.md 3.2, 3.5): what they share beyond the VESA ioctls
 * and vesa_shared_info of vesa_info.h. Haiku world (kernel and user space).
 */
#ifndef RDCN_IOCTL_H
#define RDCN_IOCTL_H

#include <Drivers.h>

#include "rdcn_edid.h"

#define RDCN_ACCELERANT_NAME	"radeon_dcn.accelerant"

enum {
	/* out: sem_id (count 0) released once per frame by the driver's retrace poller */
	RDCN_GET_RETRACE_SEM = B_DEVICE_OP_CODES_END + 0x100,
	/* out: struct rdcn_modes, head 0's list (P2b.9), with the setting wide_desktop and a second
	 * monitor the wide modes after it; B_BUSY while a head command runs */
	RDCN_GET_MODES,
	/* in: dcn_mode; head 0 (a DCN_MODE_WIDE entry: both heads, rdcn_ms_set) to the listed mode it
	 * matches (P2b.9a): B_BAD_VALUE unlisted, outside
	 * the sink's range or refused by DC (nothing changed), B_NOT_ALLOWED when the machine
	 * refuses (head 0 stuck, the geometry lock), B_BUSY, or a failed step's error after the
	 * revert to the previous mode */
	RDCN_SET_MODE,
	/* P2c (docs/AMDGPU-P2C-PLAN.md 2.5): head 0's hardware cursor. B_UNSUPPORTED: no hardware
	 * cursor (setting hw_cursor off or wide_desktop on, or this build); B_NOT_ALLOWED: head 0 DEAD, the bring-up
	 * DEGRADED, or the cursor lost; B_BUSY: a head command runs (the call is dropped) */
	/* in: struct rdcn_cursor_shape; B_BAD_VALUE: not a shape rdcn_cursor_ok takes */
	RDCN_CURSOR_SET,
	/* in: struct rdcn_cursor_move; the position is clamped to the published mode */
	RDCN_CURSOR_MOVE,
	/* no argument: the cursor off, its shape forgotten; B_OK = the accelerant may offer the
	 * cursor hooks (its INIT_ACCELERANT) */
	RDCN_CURSOR_RESET,
	/* P3.2a (docs/AMDGPU-P3-PLAN.md 2.2, decision 7): out: sem_id (count 0) for the caller's team,
	 * released once per hotplug generation; B_UNSUPPORTED with the setting hotplug false */
	RDCN_GET_HOTPLUG_SEM,
	/* out: area_info; VESA_CLONE_FRAME_BUFFER for the wide modes' surface; B_NO_INIT without the
	 * setting wide_desktop */
	RDCN_CLONE_WIDE_BUFFER,
};
/* radeon_dcn.accelerant's private hook (B_ACCELERANT_PRIVATE_START + 1): sem_id (*)(void), the
 * hotplug semaphore; NULL without one. On a release the list (B_ACCELERANT_MODE_COUNT refetches
 * it) and B_GET_EDID_INFO are the new sink's */
#define RDCN_HOOK_HOTPLUG_SEM	(0x80000000u + 1)

/* pitch * height premultiplied ARGB8888 pixels, rows padded with 0 (rdcn_cursor_convert) */
struct rdcn_cursor_shape {
	uint16 width, height, hot_x, hot_y, pitch, reserved;
	const uint32* bits;
};
enum { RDCN_CURSOR_SHOW = 1 << 0 };
struct rdcn_cursor_move {
	uint16 x, y;	/* the hotspot, as app_server's move_cursor */
	uint32 flags;	/* RDCN_CURSOR_* */
};

/*
 * P3.1a (docs/AMDGPU-P3-PLAN.md 2.1): the driver's tail after vesa_shared_info in the shared area,
 * so B_DPMS_MODE is a memory read. VESA_GET_DPMS_MODE / VESA_SET_DPMS_MODE (vesa_info.h, a uint32
 * B_DPMS_* word) act on head 0, in a wide mode on both heads; B_UNSUPPORTED with the setting dpms false.
 * vesa_shared_info.dpms_capabilities is non-zero only when the accelerant may offer the hooks
 */
#define RDCN_TAIL_VERSION	3
struct rdcn_tail {
	uint32 version;
	uint32 dpms[2];		/* per head: the B_DPMS_* word of the last request */
	/* P3.2a: bumped once per hotplug change (a sink gone, back or another); per head: a sink is
	 * present; the head's mode is not in its sink's list (app_server should pick another) */
	uint32 generation;
	uint32 sink[2], lost[2];
};
#define RDCN_TAIL_OFFSET(info)	((sizeof(*(info)) + 7) & ~(size_t)7)
#define RDCN_TAIL(info)		((struct rdcn_tail*)((uint8*)(info) + RDCN_TAIL_OFFSET(info)))

#define RDCN_MODES_VERSION	1
struct rdcn_modes {
	uint32 version, count;
	struct rdcn_sink sink;	/* the range RDCN_SET_MODE enforces too */
	dcn_mode modes[RDCN_LIST_MAX];	/* native first */
};

#endif	/* RDCN_IOCTL_H */
