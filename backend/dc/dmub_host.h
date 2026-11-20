/* Copyright 2026 Druware. Distributed under the terms of the MIT License. */
#ifndef HDCN_DMUB_HOST_H
#define HDCN_DMUB_HOST_H

#include "dm_lite.h"
#include "dmub/dmub_srv.h"

struct dc;

struct dmub_host {
	struct dmub_srv srv;
	struct dmub_srv_fb_info fb_info;
	void *fb_cpu;
	uint64_t fb_mc;
	uint32_t fb_size, fw_version, fw_inst_size;
	bool sw_up, hw_up;
};

int dmub_host_sw_init(struct dm_lite *dm, struct dmub_host *d);
int dmub_host_hw_init(struct dm_lite *dm, struct dmub_host *d, struct dc *dc);
int dmub_host_smoke(struct dm_lite *dm, struct dmub_host *d);
void dmub_host_fini(struct dm_lite *dm, struct dmub_host *d);

#endif
