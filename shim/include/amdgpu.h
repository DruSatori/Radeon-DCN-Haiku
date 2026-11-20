/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Stand-in for amdgpu/amdgpu.h. DC reads exactly one field of the device:
 * mode_info.atom_context (dc/bios/command_table2.c:49-70, the
 * amdgpu_atom_* macros), through dc_context->driver_context.
 */
#ifndef HDCN_AMDGPU_H
#define HDCN_AMDGPU_H

struct atom_context;

struct amdgpu_device {
	struct {
		struct atom_context *atom_context;
	} mode_info;
};

#endif
