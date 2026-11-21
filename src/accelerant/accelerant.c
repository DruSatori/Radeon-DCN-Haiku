/*
 * Copyright 2005-2008, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Copyright 2016, Jessica Hamilton, jessica.l.hamilton@gmail.com.
 * Copyright 2026 Druware.
 * Distributed under the terms of the MIT License.
 *
 * radeon_dcn.accelerant (P2a.5, docs/AMDGPU-P2A-PLAN.md 3.1-3.2): Haiku's
 * framebuffer accelerant (accelerant.cpp, mode.cpp, hooks.cpp) in one C file,
 * for the radeon_dcn graphics node. Differences: the one mode is the live
 * timing the driver adopted (sink EDID DTD, filled into current_mode by the
 * driver), no mode-list area; a real device info; the retrace semaphore of
 * the driver's poller (RDCN_GET_RETRACE_SEM). The first VESA_GET_PRIVATE_DATA
 * runs the driver's bring-up (once per boot); any failure here makes
 * app_server fall back to the next node (framebuffer).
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

static struct {
	int device;
	bool is_clone;
	area_id shared_area, fb_area;
	const struct vesa_shared_info* shared;
	void* fb;
	sem_id retrace;
} sInfo = { -1, false, -1, -1, NULL, NULL, -1 };

/* the primary and every clone */
static status_t
init_common(int device, bool isClone)
{
	area_id shared;
	sInfo.device = device;
	sInfo.is_clone = isClone;
	sInfo.fb_area = -1;
	if (ioctl(device, VESA_GET_PRIVATE_DATA, &shared, sizeof(shared)) != 0)
		return B_ERROR;
	sInfo.shared_area = clone_area("radeon_dcn shared info", (void**)&sInfo.shared, B_ANY_ADDRESS,
		B_READ_AREA, shared);
	if (sInfo.shared_area < 0)
		return sInfo.shared_area;
	/* the driver gives a new semaphore to the caller's team only when it has none alive */
	if (ioctl(device, RDCN_GET_RETRACE_SEM, &sInfo.retrace, sizeof(sem_id)) != 0)
		sInfo.retrace = -1;	/* app_server paces by a timer */
	return B_OK;
}

static void
uninit_common(void)
{
	if (sInfo.fb_area >= 0)
		delete_area(sInfo.fb_area);
	delete_area(sInfo.shared_area);
	sInfo.fb_area = sInfo.shared_area = -1;
	sInfo.shared = NULL;
	sInfo.fb = NULL;
	if (sInfo.is_clone)	/* the primary's fd belongs to app_server */
		close(sInfo.device);
}

static status_t
rdcn_init_accelerant(int device)
{
	area_info info;
	status_t st = init_common(device, false);
	if (st != B_OK)
		return st;
	if (ioctl(device, VESA_CLONE_FRAME_BUFFER, &info, sizeof(info)) != 0) {
		uninit_common();
		return B_ERROR;
	}
	sInfo.fb_area = info.area;
	sInfo.fb = info.address;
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

static uint32
rdcn_mode_count(void)
{
	return 1;
}

static status_t
rdcn_get_mode_list(display_mode* modes)
{
	modes[0] = sInfo.shared->current_mode;
	return B_OK;
}

/* the live mode's geometry, space and display start (framebuffer's operator==) */
static bool
is_live(const display_mode* m)
{
	const display_mode* c = &sInfo.shared->current_mode;
	return m != NULL && m->space == c->space && m->virtual_width == c->virtual_width
		&& m->virtual_height == c->virtual_height && m->h_display_start == c->h_display_start
		&& m->v_display_start == c->v_display_start;
}

static status_t
rdcn_set_display_mode(display_mode* mode)
{
	return is_live(mode) ? B_OK : B_BAD_VALUE;	/* nothing to program: P2b */
}

static status_t
rdcn_get_display_mode(display_mode* mode)
{
	*mode = sInfo.shared->current_mode;
	return B_OK;
}

static status_t
rdcn_get_frame_buffer_config(frame_buffer_config* config)
{
	config->frame_buffer = sInfo.fb;
	config->frame_buffer_dma = NULL;
	config->bytes_per_row = sInfo.shared->bytes_per_row;
	return B_OK;
}

static status_t
rdcn_get_pixel_clock_limits(display_mode* mode, uint32* low, uint32* high)
{
	const display_timing* t = &sInfo.shared->current_mode.timing;
	if (mode == NULL || mode->timing.h_display != t->h_display
		|| mode->timing.v_display != t->v_display || mode->timing.h_total != t->h_total
		|| mode->timing.v_total != t->v_total)
		return B_BAD_VALUE;
	*low = *high = t->pixel_clock;
	return B_OK;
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
	}
	return NULL;
}
