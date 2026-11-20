/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * dm-lite: the Haiku stand-in for Linux's amdgpu_dm, the layer DC calls
 * back into (plan P1c 4.2, 4.3). DC-world header (shim + DC headers).
 */
#ifndef HDCN_DM_LITE_H
#define HDCN_DM_LITE_H

#include "dm_services.h"
#include "cgs_common.h"
#include "amdgpu.h"
#include "dcn_backend.h"

struct dc;

struct dm_lite {
	struct amdgpu_device adev;	/* first: DC casts dc_context.driver_context to it */
	struct cgs_device cgs;		/* dc_context.cgs_device */
	const dcn_host_ops *ops;
	void *host;
	struct dc *dc;
	uint32_t reg_reads, reg_writes, stub_hits;
};

static inline struct dm_lite *dm_lite_from_ctx(const struct dc_context *ctx)
{
	return (struct dm_lite *)ctx->driver_context;
}

/* sets up adev/atom/cgs; no hardware access */
int dm_lite_init(struct dm_lite *dm, const dcn_host_ops *ops, void *host);

#endif
