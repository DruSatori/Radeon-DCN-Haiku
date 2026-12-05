/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 2 (docs/3D-KERNEL-INTERFACE.md 3.1, 3.3, 8): the 3D device node
 * /dev/gpu/radeon_dcn_<bus><dev><fn>, separate from the graphics node. Published (a rescan of
 * this driver's devices) only after the gfx_bringup stages S0-S9 passed (psp.c). Every open
 * file is a client object (not a shared cookie); the free hook, the last reference, tears it
 * down. This step has GET_INFO and CLIENT_INIT only: the other gpu3d opcodes are B_NO_INIT
 * before CLIENT_INIT and B_UNSUPPORTED after it, anything else is B_DEV_INVALID_IOCTL. No GPU
 * access. ioctl rule (spec 3.1): length == sizeof the struct, one user_memcpy in, one out.
 */
#include "host.h"

#include <Drivers.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu3d_amdgpu.h"

/* private kernel API (fs/devfs.h, exported by the kernel): re-runs publish_devices */
status_t devfs_rescan_driver(const char* driverName);

/* shortcut: one global cap on open files; the per-client caps (spec 7.3) come with the objects
 * they count (BOs, fences, jobs: steps 4-7) */
#define GPU3D_MAX_CLIENTS	64

struct client {
	int32 init;	/* 1 once CLIENT_INIT succeeded (atomic test-and-set: exactly once) */
	uint32 id;
	uint64 features;
};

static char sName[B_OS_NAME_LENGTH];	/* empty: not published */
static int32 sClients, sNextId;

void
gpu3d_publish(void)
{
	snprintf(sName, sizeof(sName), "gpu/" DRIVER_NAME "_%02x%02x%02x", gHost.pci.bus,
		gHost.pci.device, gHost.pci.function);
	status_t st = devfs_rescan_driver(DRIVER_NAME);
	report("gpu3d: node /dev/%s %s (api %u, amdgpu extension %u)\n", sName,
		st == B_OK ? "published" : strerror(st), GPU3D_API_VERSION, GPU3D_AMDGPU_API_VERSION);
}

const char*
gpu3d_node(void)
{
	return sName[0] != '\0' ? sName : NULL;
}

static status_t
g3_open(const char* name, uint32 flags, void** cookie)
{
	if (atomic_add(&sClients, 1) >= GPU3D_MAX_CLIENTS) {
		atomic_add(&sClients, -1);
		return B_NO_MEMORY;
	}
	struct client* c = calloc(1, sizeof(*c));
	if (c == NULL) {
		atomic_add(&sClients, -1);
		return B_NO_MEMORY;
	}
	*cookie = c;
	return B_OK;
}

static status_t
g3_close(void* cookie)
{
	return B_OK;	/* another thread of the team may still use the file (spec 3.3) */
}

static status_t
g3_free(void* cookie)
{
	free(cookie);
	atomic_add(&sClients, -1);
	return B_OK;
}

static status_t
get_info(void* arg, size_t len)
{
	struct gpu3d_info i;
	if (len != sizeof(i))
		return B_BAD_VALUE;
	memset(&i, 0, sizeof(i));
	i.api_version = GPU3D_API_VERSION;
	i.driver_id = GPU3D_DRIVER_AMDGPU;
	i.driver_version = GPU3D_AMDGPU_API_VERSION;
	i.page_size = B_PAGE_SIZE;
	/* step 2: no engine, domain, VA range or SUBMIT limit is offered to clients yet (all 0) */
	i.pci_vendor = gHost.pci.vendor_id;
	i.pci_device = gHost.pci.device_id;
	i.pci_revision = gHost.pci.revision;
	i.pci_location = (uint32)gHost.pci.bus << 16 | (uint32)gHost.pci.device << 8 | gHost.pci.function;
	return user_memcpy(arg, &i, sizeof(i)) == B_OK ? B_OK : B_BAD_ADDRESS;
}

static status_t
client_init(struct client* c, void* arg, size_t len)
{
	struct gpu3d_client_init ci;
	if (len != sizeof(ci))
		return B_BAD_VALUE;
	if (user_memcpy(&ci, arg, sizeof(ci)) != B_OK)
		return B_BAD_ADDRESS;
	/* a client newer than this kernel is refused, an older one accepted (version 0 does not exist) */
	if (ci.flags != 0 || ci.reserved[0] != 0 || ci.reserved[1] != 0 || ci.api_version == 0
		|| ci.api_version > GPU3D_API_VERSION)
		return B_BAD_VALUE;
	if (atomic_test_and_set(&c->init, 1, 0) != 0)
		return B_NOT_ALLOWED;
	c->id = (uint32)atomic_add(&sNextId, 1) + 1;	/* shortcut: wraps after 2^32 inits per boot */
	c->features = 0;	/* step 2 offers no feature: nothing requested is granted */
	ci.features_granted = c->features;
	ci.kernel_api_version = GPU3D_API_VERSION;
	ci.client_id = c->id;
	if (user_memcpy(arg, &ci, sizeof(ci)) != B_OK) {
		atomic_set(&c->init, 0);	/* the caller never learned its id: not initialised */
		return B_BAD_ADDRESS;
	}
	return B_OK;
}

static status_t
g3_control(void* cookie, uint32 op, void* arg, size_t len)
{
	struct client* c = cookie;
	switch (op) {
		case GPU3D_GET_INFO:
			return get_info(arg, len);
		case GPU3D_CLIENT_INIT:
			return client_init(c, arg, len);
	}
	if ((op > GPU3D_CLIENT_INIT && op <= GPU3D_SUBMIT)
		|| (op >= GPU3D_AMDGPU_INFO && op <= GPU3D_AMDGPU_BO_METADATA))
		return atomic_get(&c->init) != 0 ? B_UNSUPPORTED : B_NO_INIT;
	return B_DEV_INVALID_IOCTL;
}

static status_t
g3_read(void* cookie, off_t pos, void* buf, size_t* len)
{
	*len = 0;
	return B_NOT_ALLOWED;
}

static status_t
g3_write(void* cookie, off_t pos, const void* buf, size_t* len)
{
	*len = 0;
	return B_NOT_ALLOWED;
}

static device_hooks sHooks = {
	g3_open, g3_close, g3_free, g3_control, g3_read, g3_write, NULL, NULL, NULL, NULL
};

device_hooks*
gpu3d_find(const char* name)
{
	return sName[0] != '\0' && strcmp(name, sName) == 0 ? &sHooks : NULL;
}
