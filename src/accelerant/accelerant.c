/*
 * Copyright 2005-2008, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Copyright 2016, Jessica Hamilton, jessica.l.hamilton@gmail.com.
 * Copyright 2026 Druware.
 * Distributed under the terms of the MIT License.
 *
 * radeon_dcn.accelerant (P2a.5, docs/AMDGPU-P2A-PLAN.md 3.1-3.2): Haiku's
 * framebuffer accelerant (accelerant.cpp, mode.cpp, hooks.cpp) in one C file,
 * for the radeon_dcn graphics node. Differences: a real device info; the
 * retrace semaphore of the driver's poller (RDCN_GET_RETRACE_SEM). The first
 * VESA_GET_PRIVATE_DATA runs the driver's bring-up (once per boot); any
 * failure here makes app_server fall back to the next node (framebuffer).
 * P2b.9: the mode list is the driver's (RDCN_GET_MODES: the sink's modes the
 * machine runs now, native first; the live mode alone if that fails), a SET
 * of another timing is RDCN_SET_MODE (the frame buffer stays the GOP surface
 * at its pitch; P2b.9a: listed modes only, run as listed), the pixel-clock
 * limits span the size's listed refresh rates at the caller's totals.
 * P2c (docs/AMDGPU-P2C-PLAN.md 2.5): the cursor hooks B_SET_CURSOR_BITMAP,
 * B_MOVE_CURSOR, B_SHOW_CURSOR, offered only when the driver's
 * RDCN_CURSOR_RESET at INIT_ACCELERANT succeeds (setting hw_cursor on, the
 * bring-up UP); otherwise NULL and app_server draws the cursor in software.
 * P3.1a (docs/AMDGPU-P3-PLAN.md 2.1): B_DPMS_CAPABILITIES, B_DPMS_MODE (the
 * shared tail) and B_SET_DPMS_MODE (VESA_SET_DPMS_MODE), and B_DPMS in the mode
 * flags, only when the driver reports capabilities (setting dpms, bring-up UP).
 * P3.2a (docs/AMDGPU-P3-PLAN.md 2.2, decision 7): B_ACCELERANT_MODE_COUNT refetches the list when
 * the tail's hotplug generation moved; the private hook RDCN_HOOK_HOTPLUG_SEM returns the
 * driver's hotplug semaphore (RDCN_GET_HOTPLUG_SEM; NULL with the setting hotplug false).
 * The wide desktop (setting wide_desktop): a listed mode with virtual_width twice its h_display is
 * scanned by both heads, from a second frame buffer mapped when it is first needed.
 */
#include <Accelerant.h>
#include <OS.h>
#include <edid.h>
/* vesa_info.h uses its enum tag as a type name (C++); C needs the typedef first */
typedef enum bios_type_enum bios_type_enum;
#include <vesa_info.h>

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "rdcn_ioctl.h"
#include "rdcn_cursor.h"
#include "rdcn_dmode.h"

#include <errno.h>

static struct {
	int device;
	bool is_clone;
	area_id shared_area, fb_area[2];	/* [1]: the wide modes' surface */
	const struct vesa_shared_info* shared;
	void* fb[2];
	sem_id retrace, hotplug;
	uint32 generation;	/* the tail's when the list was fetched */
	struct rdcn_modes modes;	/* count 0: the live mode alone */
	display_mode mode;	/* what SET_DISPLAY_MODE accepted (app_server compares it) */
	bool cursor;		/* the driver offers the hardware cursor (primary only) */
	struct rdcn_cursor_move pos;	/* the last position, kept across failed moves */
} sInfo = { -1, false, -1, { -1, -1 }, NULL, { NULL, NULL }, -1, -1, ~0u };	/* ~0u: no list fetched yet */

_Static_assert((int)B_RGB32 == RDCN_SPACE_RGB32 && (int)B_RGBA32 == RDCN_SPACE_RGBA32, "color spaces");

/* the driver's list, and the generation it belongs to (read first: a later change refetches). A
 * failed fetch (B_BUSY: the poller holds the command lock) keeps the generation stale, so the next
 * MODE_COUNT retries (P3.3b R8) */
static void
get_modes(void)
{
	uint32 g = RDCN_TAIL(sInfo.shared)->generation;
	if (ioctl(sInfo.device, RDCN_GET_MODES, &sInfo.modes, sizeof(sInfo.modes)) != 0
		|| sInfo.modes.version != RDCN_MODES_VERSION)
		sInfo.modes.count = 0;
	else
		sInfo.generation = g;
}

/* the frame buffer of the normal (0) or the wide (1) modes, mapped once */
static status_t
map_fb(bool wide)
{
	area_info info;
	if (sInfo.fb_area[wide] >= 0)
		return B_OK;
	if (ioctl(sInfo.device, wide ? RDCN_CLONE_WIDE_BUFFER : VESA_CLONE_FRAME_BUFFER, &info,
			sizeof(info)) != 0)
		return B_ERROR;
	sInfo.fb_area[wide] = info.area;
	sInfo.fb[wide] = info.address;
	return B_OK;
}

/* the primary and every clone */
static status_t
init_common(int device, bool isClone)
{
	area_id shared;
	sInfo.device = device;
	sInfo.is_clone = isClone;
	sInfo.fb_area[0] = sInfo.fb_area[1] = -1;
	if (ioctl(device, VESA_GET_PRIVATE_DATA, &shared, sizeof(shared)) != 0)
		return B_ERROR;
	sInfo.shared_area = clone_area("radeon_dcn shared info", (void**)&sInfo.shared, B_ANY_ADDRESS,
		B_READ_AREA, shared);
	if (sInfo.shared_area < 0)
		return sInfo.shared_area;
	/* the driver gives a new semaphore to the caller's team only when it has none alive */
	if (ioctl(device, RDCN_GET_RETRACE_SEM, &sInfo.retrace, sizeof(sem_id)) != 0)
		sInfo.retrace = -1;	/* app_server paces by a timer */
	if (ioctl(device, RDCN_GET_HOTPLUG_SEM, &sInfo.hotplug, sizeof(sem_id)) != 0)
		sInfo.hotplug = -1;
	get_modes();
	sInfo.mode = sInfo.shared->current_mode;	/* also after an app_server restart */
	return B_OK;
}

static void
uninit_common(void)
{
	for (int i = 0; i < 2; i++) {
		if (sInfo.fb_area[i] >= 0)
			delete_area(sInfo.fb_area[i]);
		sInfo.fb_area[i] = -1;
	}
	delete_area(sInfo.shared_area);
	sInfo.shared_area = -1;
	sInfo.shared = NULL;
	if (sInfo.is_clone)	/* the primary's fd belongs to app_server */
		close(sInfo.device);
}

static status_t
rdcn_init_accelerant(int device)
{
	status_t st = init_common(device, false);
	if (st != B_OK)
		return st;
	if (map_fb(false) != B_OK) {
		uninit_common();
		return B_ERROR;
	}
	/* a crashed app_server's cursor is replaced, not inherited (2.1); B_OK only when offered */
	sInfo.cursor = ioctl(device, RDCN_CURSOR_RESET, NULL, 0) == 0;
	return B_OK;
}

static ssize_t
rdcn_clone_info_size(void)
{
	return B_PATH_NAME_LENGTH;	/* the device name */
}

static void
rdcn_get_clone_info(void* info)
{
	ioctl(sInfo.device, VESA_GET_DEVICE_NAME, info, B_PATH_NAME_LENGTH);
}

static status_t
rdcn_clone_accelerant(void* info)
{
	char path[B_PATH_NAME_LENGTH + 5];
	strlcpy(path, "/dev/", sizeof(path));
	strlcat(path, info, sizeof(path));
	int fd = open(path, B_READ_WRITE);
	if (fd < 0)
		return B_ERROR;
	status_t st = init_common(fd, true);
	if (st != B_OK) {
		if (sInfo.shared_area >= 0)
			delete_area(sInfo.shared_area);
		close(fd);
	}
	return st;
}

static void
rdcn_uninit_accelerant(void)
{
	uninit_common();
}

static status_t
rdcn_get_device_info(accelerant_device_info* info)
{
	info->version = B_ACCELERANT_VERSION;
	strlcpy(info->name, sInfo.shared->name, sizeof(info->name));
	strlcpy(info->chipset, "Phoenix", sizeof(info->chipset));
	strlcpy(info->serial_no, "None", sizeof(info->serial_no));
	info->memory = sInfo.shared->vram_size;
	info->dac_speed = 0;
	return B_OK;
}

static sem_id
rdcn_retrace_semaphore(void)
{
	return sInfo.retrace;
}

static sem_id
rdcn_hotplug_semaphore(void)
{
	return sInfo.hotplug;
}

/* app_server sizes GET_MODE_LIST's buffer from this count, so only here is the list refetched */
static uint32
rdcn_mode_count(void)
{
	if (RDCN_TAIL(sInfo.shared)->generation != sInfo.generation)
		get_modes();
	return sInfo.modes.count != 0 ? sInfo.modes.count : 1;
}

static bool
dpms_offered(void)
{
	return sInfo.shared != NULL && sInfo.shared->dpms_capabilities != 0;
}

static status_t
rdcn_get_mode_list(display_mode* modes)
{
	if (sInfo.modes.count == 0)
		modes[0] = sInfo.shared->current_mode;
	for (uint32 i = 0; i < sInfo.modes.count; i++) {
		modes[i] = rdcn_display_mode(&sInfo.modes.modes[i]);
		modes[i].flags |= sInfo.cursor ? B_HARDWARE_CURSOR : 0;	/* decision 9 (app_server ignores it) */
	}
	/* the count app_server sized the buffer from: no refetch here (a retry could grow the list) */
	for (uint32 i = 0; i < (sInfo.modes.count != 0 ? sInfo.modes.count : 1); i++)
		modes[i].flags |= dpms_offered() ? B_DPMS : 0;
	return B_OK;
}

/* F3: the head runs exactly m's timing (clock, totals, sync and polarity), not only its size, and
 * is wide or not as m */
static bool
is_live(const dcn_mode* m)
{
	dcn_mode c;
	rdcn_from_display(&sInfo.shared->current_mode, &c);
	return memcmp(m, &c, sizeof(c)) == 0;
}

static status_t
rdcn_set_display_mode(display_mode* mode)
{
	dcn_mode m;
	if (mode == NULL || !rdcn_from_display(mode, &m))
		return B_BAD_VALUE;
	if (sInfo.modes.count != 0) {	/* 9a/9b: only a listed timing (saved); fix A: nearest at the size */
		const dcn_mode* e = rdcn_list_pick(sInfo.modes.modes, sInfo.modes.count, &m);
		if (e == NULL)
			return B_BAD_VALUE;
		m = *e;
		mode->timing = rdcn_timing(e);
	}
	/* before the change: app_server cannot go back when its frame buffer is missing after it */
	if ((m.flags & DCN_MODE_WIDE) && map_fb(true) != B_OK)
		return B_ERROR;
	/* the live timing needs no call (also while head 0 is stuck: app_server's fallback) */
	if (!is_live(&m) && ioctl(sInfo.device, RDCN_SET_MODE, &m, sizeof(m)) != 0)
		return errno;	/* the driver's status (Haiku's errno is the status_t) */
	sInfo.mode = *mode;
	return B_OK;
}

static status_t
rdcn_get_display_mode(display_mode* mode)
{
	dcn_mode m;
	/* the accepted mode while the head runs it; after a dev command or a revert, the live one */
	rdcn_from_display(&sInfo.mode, &m);
	*mode = is_live(&m) ? sInfo.mode : sInfo.shared->current_mode;
	return B_OK;
}

static status_t
rdcn_get_frame_buffer_config(frame_buffer_config* config)
{
	const display_mode* c = &sInfo.shared->current_mode;
	bool wide = c->virtual_width == 2 * c->timing.h_display;
	if (map_fb(wide) != B_OK)
		return B_ERROR;
	config->frame_buffer = sInfo.fb[wide];
	config->frame_buffer_dma = NULL;
	config->bytes_per_row = sInfo.shared->bytes_per_row;
	return B_OK;
}

/* a listed size: its lowest to highest listed refresh at mode's totals (F5: Screen preferences
 * derives its refresh menu from them; SET enforces the list and TMDS); without a list, the live
 * timing only */
static status_t
rdcn_get_pixel_clock_limits(display_mode* mode, uint32* low, uint32* high)
{
	const display_timing* t = &sInfo.shared->current_mode.timing;
	if (mode == NULL)
		return B_BAD_VALUE;
	if (sInfo.modes.count == 0) {
		if (mode->timing.h_display != t->h_display || mode->timing.v_display != t->v_display
			|| mode->timing.h_total != t->h_total || mode->timing.v_total != t->v_total)
			return B_BAD_VALUE;
		*low = *high = t->pixel_clock;
		return B_OK;
	}
	return rdcn_list_limits(sInfo.modes.modes, sInfo.modes.count, mode->timing.h_display,
		mode->timing.v_display, mode->timing.h_total, mode->timing.v_total, low, high)
		? B_OK : B_BAD_VALUE;
}

static status_t
rdcn_get_edid_info(void* info, size_t size, uint32* version)
{
	if (!sInfo.shared->has_edid)
		return B_ERROR;
	if (size < sizeof(edid1_info))
		return B_BUFFER_OVERFLOW;
	memcpy(info, &sInfo.shared->edid_info, sizeof(edid1_info));
	*version = EDID_VERSION_1;
	return B_OK;
}

/* any error: app_server draws this cursor in software (P2c 1.1) */
static status_t
rdcn_set_cursor_bitmap(uint16 w, uint16 h, uint16 hx, uint16 hy, color_space space, uint16 bpr,
	const uint8* bits)
{
	static uint32 px[RDCN_CURSOR_MAX * RDCN_CURSOR_MAX];
	status_t st = rdcn_cursor_convert(space, bits, bpr, w, h, hx, hy, px, false);
	if (st != B_OK)
		return st;
	struct rdcn_cursor_shape c = { w, h, hx, hy, rdcn_cursor_pitch(w), 0, px };
	return ioctl(sInfo.device, RDCN_CURSOR_SET, &c, sizeof(c)) == 0 ? B_OK : errno;
}

/* void hooks: a failure is dropped, the position kept for the next event (2.6) */
static void
rdcn_move_cursor(uint16 x, uint16 y)
{
	sInfo.pos.x = x;
	sInfo.pos.y = y;
	ioctl(sInfo.device, RDCN_CURSOR_MOVE, &sInfo.pos, sizeof(sInfo.pos));
}

static void
rdcn_show_cursor(bool visible)
{
	sInfo.pos.flags = visible ? RDCN_CURSOR_SHOW : 0;
	ioctl(sInfo.device, RDCN_CURSOR_MOVE, &sInfo.pos, sizeof(sInfo.pos));
}

static uint32
rdcn_dpms_capabilities(void)
{
	return sInfo.shared->dpms_capabilities;
}

static uint32
rdcn_dpms_mode(void)
{
	return RDCN_TAIL(sInfo.shared)->dpms[0];
}

static status_t
rdcn_set_dpms_mode(uint32 mode)
{
	return ioctl(sInfo.device, VESA_SET_DPMS_MODE, &mode, sizeof(mode)) == 0 ? B_OK : errno;
}

void*
get_accelerant_hook(uint32 feature, void* data)
{
	switch (feature) {
		case B_INIT_ACCELERANT:
			return (void*)rdcn_init_accelerant;
		case B_UNINIT_ACCELERANT:
			return (void*)rdcn_uninit_accelerant;
		case B_CLONE_ACCELERANT:
			return (void*)rdcn_clone_accelerant;
		case B_ACCELERANT_CLONE_INFO_SIZE:
			return (void*)rdcn_clone_info_size;
		case B_GET_ACCELERANT_CLONE_INFO:
			return (void*)rdcn_get_clone_info;
		case B_GET_ACCELERANT_DEVICE_INFO:
			return (void*)rdcn_get_device_info;
		case B_ACCELERANT_RETRACE_SEMAPHORE:
			return (void*)rdcn_retrace_semaphore;
		case B_ACCELERANT_MODE_COUNT:
			return (void*)rdcn_mode_count;
		case B_GET_MODE_LIST:
			return (void*)rdcn_get_mode_list;
		case B_SET_DISPLAY_MODE:
			return (void*)rdcn_set_display_mode;
		case B_GET_DISPLAY_MODE:
			return (void*)rdcn_get_display_mode;
		case B_GET_EDID_INFO:
			return (void*)rdcn_get_edid_info;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)rdcn_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)rdcn_get_pixel_clock_limits;
		/* B_SET_CURSOR_SHAPE omitted (decision 4): every cursor reaches the bitmap hook */
		case B_SET_CURSOR_BITMAP:
			return sInfo.cursor ? (void*)rdcn_set_cursor_bitmap : NULL;
		case B_MOVE_CURSOR:
			return sInfo.cursor ? (void*)rdcn_move_cursor : NULL;
		case B_SHOW_CURSOR:
			return sInfo.cursor ? (void*)rdcn_show_cursor : NULL;
		case B_DPMS_CAPABILITIES:
			return dpms_offered() ? (void*)rdcn_dpms_capabilities : NULL;
		case B_DPMS_MODE:
			return dpms_offered() ? (void*)rdcn_dpms_mode : NULL;
		case B_SET_DPMS_MODE:
			return dpms_offered() ? (void*)rdcn_set_dpms_mode : NULL;
		case RDCN_HOOK_HOTPLUG_SEM:
			return sInfo.hotplug >= 0 ? (void*)rdcn_hotplug_semaphore : NULL;
	}
	return NULL;
}
