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

#define RDCN_ACCELERANT_NAME	"radeon_dcn.accelerant"

enum {
	/* out: sem_id (count 0) released once per frame by the driver's retrace poller */
	RDCN_GET_RETRACE_SEM = B_DEVICE_OP_CODES_END + 0x100,
};

#endif	/* RDCN_IOCTL_H */
