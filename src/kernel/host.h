/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host side of radeon_dcn (plan P1c 1.1 rule 3): Haiku code that owns the
 * PCI device, BAR5, the carve-out and the firmware, and serves a display
 * backend through dcn_host_ops. Haiku world only (never includes the shim).
 */
#ifndef RDCN_HOST_H
#define RDCN_HOST_H

#include <KernelExport.h>
#include <PCI.h>
#include <SupportDefs.h>

#include "dcn_backend.h"

#define DRIVER_NAME	"radeon_dcn"
#define DEVICE_NAME	"misc/" DRIVER_NAME

/* write gate stages (plan 8.4) */
enum {
	GATE_CLOSED,	/* P1c.0 / 2a: every write dropped, logged, counted */
	GATE_SMU,	/* P1c.1b: only MP1_SMN_C2PMSG_67/83/91 */
	GATE_OPEN,	/* P1c.2b: all but the deny list */
};

struct host {
	pci_info pci;
	volatile uint32* mmio;		/* BAR5 */
	uint32 mmio_size;
	uint8* carve;			/* carve-out alias, uncached */
	uint64 carve_phys, carve_vram_off, carve_size;
	uint64 fb_mc_base;		/* MMHUB FB_LOCATION_BASE << 24 */
	uint8* vbios;
	uint32 vbios_size;
	struct dcn_fw_state fw;
	int gate;
	uint32 writes_dropped, writes_done, oob;
	dcn_host_ops ops;
};

extern struct host gHost;

void report(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
size_t report_read(off_t pos, void* buf, size_t len);

/* trace.c: the only register write path */
uint32 host_rd32(void* h, uint32 dword);
void host_wr32(void* h, uint32 dword, uint32 v, const char* who);

/* carve.c: sub-allocator over the DC part of the carve-out mapping */
void carve_init(uint8* base, uint64 mc, size_t size);
void* host_carve_alloc(void* h, size_t size, size_t align, uint64* mc);
void host_carve_free(void* h, void* p);

/* worker.c: the DC worker thread and its big stack */
status_t worker_start(void);
void worker_stop(void);
status_t host_run_big_stack(void* h, void (*fn)(void*), void* arg);
uint32 worker_stack_high_water(void);

#endif
