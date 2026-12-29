/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * gpu3d.h -- common 3D client interface of the radeon_dcn (780M) and virtio_gpu kernel drivers
 * (docs/3D-KERNEL-INTERFACE.md 3.2; semantics in 3.3). Header only, no kernel-only types.
 */
#ifndef GPU3D_H
#define GPU3D_H
#include <Drivers.h>
#include <OS.h>

#define GPU3D_API_VERSION	1

#define GPU3D_OP_BASE		(B_DEVICE_OP_CODES_END + 0x6000)	/* 34575 */
#define GPU3D_OP_AMDGPU		(GPU3D_OP_BASE + 0x100)
#define GPU3D_OP_VIRTGPU	(GPU3D_OP_BASE + 0x200)

enum {
	GPU3D_GET_INFO = GPU3D_OP_BASE,		/* any open file, no CLIENT_INIT needed */
	GPU3D_CLIENT_INIT,			/* once per open file; creates the VM / host context */
	GPU3D_CONTEXT_CREATE,
	GPU3D_CONTEXT_DESTROY,
	GPU3D_CONTEXT_QUERY_STATE,
	GPU3D_CONTEXT_GET_FENCE,		/* the queue timeline of (context, engine, ring) */
	GPU3D_BO_CREATE,
	GPU3D_BO_CLOSE,
	GPU3D_BO_MAP,
	GPU3D_BO_UNMAP,
	GPU3D_BO_IMPORT_AREA,
	GPU3D_BO_EXPORT,
	GPU3D_BO_IMPORT,
	GPU3D_BO_QUERY,
	GPU3D_BO_CPU_ACCESS,
	GPU3D_BO_WAIT_IDLE,
	GPU3D_FENCE_CREATE,
	GPU3D_FENCE_DESTROY,
	GPU3D_FENCE_SIGNAL,
	GPU3D_FENCE_WAIT,
	GPU3D_FENCE_QUERY,
	GPU3D_FENCE_RESET,
	GPU3D_FENCE_TRANSFER,
	GPU3D_FENCE_EXPORT,
	GPU3D_FENCE_IMPORT,
	GPU3D_SUBMIT,
};

enum { GPU3D_DRIVER_AMDGPU = 1, GPU3D_DRIVER_VIRTGPU = 2 };

/* gpu3d_info.features / client_init features */
#define GPU3D_FEAT_MULTI_CONTEXT	(1ull << 0)	/* CONTEXT_CREATE beyond the default context */
#define GPU3D_FEAT_BO_SHARE		(1ull << 1)	/* BO_EXPORT / BO_IMPORT */
#define GPU3D_FEAT_BO_IMPORT_AREA	(1ull << 2)
#define GPU3D_FEAT_FENCE_SHARE		(1ull << 3)	/* FENCE_EXPORT / FENCE_IMPORT */
#define GPU3D_FEAT_CLIENT_VM		(1ull << 4)	/* the client maps BOs at addresses it chooses (amdgpu) */
#define GPU3D_FEAT_HOST_CONTEXT		(1ull << 5)	/* virtgpu: one host context per client */
#define GPU3D_FEAT_CPU_COHERENT		(1ull << 6)	/* CPU mappings need no BO_CPU_ACCESS cache ops */
#define GPU3D_FEAT_USER_FENCE		(1ull << 7)	/* amdgpu USER_FENCE chunk */

#define GPU3D_ENGINE_GFX	0		/* = AMDGPU_HW_IP_GFX */
#define GPU3D_ENGINE_COMPUTE	1		/* = AMDGPU_HW_IP_COMPUTE */
#define GPU3D_ENGINE_DMA	2		/* = AMDGPU_HW_IP_DMA */
#define GPU3D_ENGINE_VIRT	16		/* virtgpu 3D command rings; ring = ring_idx */

#define GPU3D_DOMAIN_SYSTEM	0x1		/* wired system pages (amdgpu GTT) */
#define GPU3D_DOMAIN_DEVICE	0x2		/* amdgpu VRAM carve-out; virtgpu host blob memory */
#define GPU3D_DOMAIN_COUNT	2		/* index into gpu3d_info.domain_size[] = bit number */

struct gpu3d_info {
	uint32	api_version;		/* GPU3D_API_VERSION of the kernel */
	uint32	driver_id;		/* GPU3D_DRIVER_* */
	uint32	driver_version;		/* of the driver's extension header */
	uint32	page_size;
	uint64	features;		/* GPU3D_FEAT_* */
	uint32	engine_mask;		/* 1 << GPU3D_ENGINE_* */
	uint32	domain_mask;		/* GPU3D_DOMAIN_* */
	uint64	domain_size[GPU3D_DOMAIN_COUNT];	/* bytes the 3D heap offers per domain */
	uint64	va_start;		/* client VA range, inclusive; 0, 0 when the driver has none */
	uint64	va_end;
	uint32	pci_vendor, pci_device, pci_revision;
	uint32	pci_location;		/* bus << 16 | device << 8 | function (domain 0) */
	uint32	max_chunks, max_bos, max_sync_points, max_jobs_in_flight;	/* per SUBMIT / per client */
	uint64	reserved[4];
};
_Static_assert(sizeof(struct gpu3d_info) == 128, "gpu3d_info");

struct gpu3d_client_init {
	uint32	api_version;		/* in: GPU3D_API_VERSION the client was built against */
	uint32	flags;			/* in: must be 0 */
	uint64	features_requested;	/* in */
	uint64	features_granted;	/* out */
	uint32	kernel_api_version;	/* out */
	uint32	client_id;		/* out: nonzero, unique per boot (also the amdgpu PASID) */
	uint64	reserved[2];
};
_Static_assert(sizeof(struct gpu3d_client_init) == 48, "gpu3d_client_init");

/* ---- contexts. Handle 0 is the client's default context, created by CLIENT_INIT. ---- */
#define GPU3D_CONTEXT_DEFAULT	0
#define GPU3D_PRIORITY_LOW	0
#define GPU3D_PRIORITY_NORMAL	1
#define GPU3D_PRIORITY_HIGH	2	/* refused (B_NOT_ALLOWED) for non-privileged clients in v1 */
#define GPU3D_PRIORITY_REALTIME	3	/* likewise */

struct gpu3d_context_create {
	uint32	flags;			/* 0 */
	uint32	priority;		/* GPU3D_PRIORITY_* */
	int32	handle;			/* out */
	uint32	reserved;
};
struct gpu3d_context_destroy { int32 handle; uint32 reserved; };

#define GPU3D_CTX_LOST		0x01	/* sticky: no further submits are accepted (B_CANCELED) */
#define GPU3D_CTX_GUILTY	0x02	/* its job hung or faulted (since the last query) */
#define GPU3D_CTX_INNOCENT	0x04	/* a job of it was in flight when another context hung */
#define GPU3D_CTX_PAGE_FAULT	0x08
#define GPU3D_CTX_RESET		0x10	/* the engine was reset since the last query */
#define GPU3D_CTX_VRAM_LOST	0x20	/* device memory contents may be lost (never set in v1) */
struct gpu3d_context_query_state {
	int32	context;
	uint32	flags;			/* out: GPU3D_CTX_*; all but LOST cleared by the read */
	uint32	reset_count;		/* out: monotonic */
	uint32	reserved;
	uint64	fault_address;		/* out: of the last PAGE_FAULT */
	uint64	reserved2;
};
struct gpu3d_context_get_fence {
	int32	context;
	uint32	engine;
	uint32	ring;
	int32	fence;			/* out: the (context, engine, ring) timeline object, created on first use */
	uint64	last_point;		/* out: last point queued on it */
	uint64	reserved;
};
_Static_assert(sizeof(struct gpu3d_context_create) == 16 && sizeof(struct gpu3d_context_query_state) == 32
	&& sizeof(struct gpu3d_context_get_fence) == 32, "gpu3d_context");

/* ---- buffer objects. Handles are per client, > 0. Memory is always zero-filled when handed out. ---- */
#define GPU3D_BO_NO_CPU_ACCESS	0x0001	/* never mapped by the CPU (BO_MAP returns B_NOT_ALLOWED) */
#define GPU3D_BO_CPU_WC		0x0002	/* CPU view write-combined (device domain; advisory for system) */
#define GPU3D_BO_CPU_MAP	0x0004	/* create the CPU mapping now (area, address in the reply); spec 3.2 named it
					 * GPU3D_BO_MAP, which the preprocessor substituted for the BO_MAP opcode */
#define GPU3D_BO_SHAREABLE	0x0008	/* BO_EXPORT allowed; the CPU area is B_CLONEABLE_AREA */
#define GPU3D_BO_DRIVER_MASK	0xffff0000	/* driver-specific bits; unknown ones are B_BAD_VALUE */

struct gpu3d_bo_create {
	uint64	size;			/* in: bytes; out: rounded up to the page size */
	uint64	alignment;		/* in: power of two >= page size, or 0 */
	uint32	domains;		/* in: acceptable GPU3D_DOMAIN_* (amdgpu tries DEVICE first, then SYSTEM;
					 * the bit order is not a preference); out: the single domain it was placed in */
	uint32	flags;			/* in: GPU3D_BO_* | driver bits */
	int32	handle;			/* out */
	area_id	area;			/* out: CPU mapping in the caller's team, or -1 */
	uint64	address;		/* out: CPU address of the mapping, or 0 */
};
struct gpu3d_bo_close { int32 handle; uint32 reserved; };
#define GPU3D_MAP_READ_ONLY	0x1
#define GPU3D_MAP_FIXED		0x2	/* address in = where; B_EXACT_ADDRESS, else B_BAD_VALUE if taken */
struct gpu3d_bo_map {
	int32	handle;
	uint32	flags;			/* GPU3D_MAP_* */
	uint64	offset;			/* page aligned */
	uint64	size;			/* page granular, 0 = rest of the BO */
	uint64	address;		/* in with FIXED, out */
	area_id	area;			/* out */
	uint32	reserved;
};
struct gpu3d_bo_unmap { int32 handle; uint32 reserved; };	/* the caller's team's mapping */
struct gpu3d_bo_import_area {
	area_id	area;			/* in: of the caller's team: B_FULL_LOCK, writable, not kernel */
	uint32	domains;		/* in: GPU3D_DOMAIN_SYSTEM only */
	uint64	offset;			/* page aligned */
	uint64	size;			/* rounded up to pages */
	uint32	flags;			/* GPU3D_BO_* | driver bits (MAP/NO_CPU_ACCESS ignored) */
	int32	handle;			/* out */
	uint64	reserved;
};
struct gpu3d_bo_export {
	int32	handle;
	uint32	flags;			/* 0 */
	uint64	share_id;		/* out: 64-bit random token, nonzero; BO must be GPU3D_BO_SHAREABLE */
	area_id	area;			/* out: the CPU area (cloneable) or -1 */
	uint32	reserved;
	uint64	size;			/* out */
};
struct gpu3d_bo_import {
	uint64	share_id;		/* in */
	uint32	flags;			/* in: 0 */
	int32	handle;			/* out: a new handle on the same BO */
	uint64	size;			/* out */
	uint32	domain;			/* out */
	uint32	bo_flags;		/* out */
};
struct gpu3d_bo_query {
	int32	handle;
	uint32	reserved;
	uint64	size;			/* out */
	uint32	domain;			/* out */
	uint32	flags;			/* out: as created, incl. driver bits */
	uint64	share_id;		/* out: 0 if never exported */
	uint64	reserved2;
};
#define GPU3D_CPU_ACCESS_BEGIN	0x1
#define GPU3D_CPU_ACCESS_END	0x2
#define GPU3D_CPU_ACCESS_READ	0x4
#define GPU3D_CPU_ACCESS_WRITE	0x8
struct gpu3d_bo_cpu_access {
	int32	handle;
	uint32	flags;			/* BEGIN|END, READ|WRITE; nests per BO; no-op with FEAT_CPU_COHERENT */
	uint64	offset, size;
};
struct gpu3d_bo_wait_idle {
	int32	handle;
	uint32	flags;			/* GPU3D_CPU_ACCESS_READ/WRITE: what the caller wants to do next */
	int64	abs_timeout_ns;
	uint32	busy;			/* out: 1 if still referenced by an unfinished job (B_TIMED_OUT too) */
	uint32	reserved;
};
/* sizes stated in docs/3D-KERNEL-INTERFACE.md 3.2 (a size equal to the field sum: no implicit
 * padding, every 8-byte member at an 8-byte offset) */
_Static_assert(sizeof(struct gpu3d_context_destroy) == 8 && sizeof(struct gpu3d_bo_create) == 40
	&& sizeof(struct gpu3d_bo_close) == 8 && sizeof(struct gpu3d_bo_map) == 40
	&& sizeof(struct gpu3d_bo_unmap) == 8 && sizeof(struct gpu3d_bo_import_area) == 40
	&& sizeof(struct gpu3d_bo_export) == 32 && sizeof(struct gpu3d_bo_import) == 32
	&& sizeof(struct gpu3d_bo_query) == 40 && sizeof(struct gpu3d_bo_cpu_access) == 24
	&& sizeof(struct gpu3d_bo_wait_idle) == 24, "gpu3d_bo");

/* ---- fences: one 64-bit timeline object, also usable as a binary (point 0) object ---- */
#define GPU3D_FENCE_TIMELINE	0x1	/* else binary: waits and signals use point 0 */
#define GPU3D_FENCE_SIGNALED	0x2	/* binary only: created in the signaled state */
struct gpu3d_fence_create { uint32 flags; int32 handle; uint64 initial_point; };	/* point: timeline only */
struct gpu3d_fence_destroy { int32 handle; uint32 reserved; };
struct gpu3d_fence_signal {		/* CPU signal; timeline points must exceed the current value */
	uint64	handles;		/* int32[count] */
	uint64	points;			/* uint64[count], ignored for binary */
	uint32	count;
	uint32	reserved;
};
#define GPU3D_WAIT_ALL		0x1	/* else any */
#define GPU3D_WAIT_FOR_SUBMIT	0x2	/* a point/payload not yet queued is waited for instead of B_BAD_VALUE */
struct gpu3d_fence_wait {
	uint64	handles;		/* int32[count] */
	uint64	points;			/* uint64[count] */
	uint32	count;
	uint32	flags;			/* GPU3D_WAIT_* */
	int64	abs_timeout_ns;
	uint32	first_signaled;		/* out: index (ANY) */
	uint32	reserved;
};
#define GPU3D_QUERY_LAST_QUEUED	0x1	/* report the last queued point, not the signaled one */
struct gpu3d_fence_query { uint64 handles; uint64 points; uint32 count; uint32 flags; };
struct gpu3d_fence_reset { uint64 handles; uint32 count; uint32 reserved; };	/* binary: unsignal */
struct gpu3d_fence_transfer {		/* dst@dst_point takes the payload src@src_point has now */
	int32	dst, src;
	uint64	dst_point, src_point;
	uint32	flags;
	uint32	reserved;
};
struct gpu3d_fence_export { int32 handle; uint32 flags; uint64 share_id; };	/* out: token */
struct gpu3d_fence_import { uint64 share_id; uint32 flags; int32 handle; };	/* out: handle */
_Static_assert(sizeof(struct gpu3d_fence_create) == 16 && sizeof(struct gpu3d_fence_destroy) == 8
	&& sizeof(struct gpu3d_fence_signal) == 24 && sizeof(struct gpu3d_fence_wait) == 40
	&& sizeof(struct gpu3d_fence_query) == 24 && sizeof(struct gpu3d_fence_reset) == 16
	&& sizeof(struct gpu3d_fence_transfer) == 32 && sizeof(struct gpu3d_fence_export) == 16
	&& sizeof(struct gpu3d_fence_import) == 16, "gpu3d_fence");

/* ---- submit ---- */
struct gpu3d_chunk {			/* payload chunks are driver defined; types 0..0xff are reserved */
	uint32	type;
	uint32	flags;
	uint64	data;			/* user pointer; meaning per type */
	uint64	size;			/* bytes */
};
#define GPU3D_BO_USE_READ	0x1
#define GPU3D_BO_USE_WRITE	0x2
struct gpu3d_bo_ref { int32 handle; uint32 flags; };
#define GPU3D_SYNC_WAIT_FOR_SUBMIT	0x1	/* wait points only: allowed to be unqueued at submit time */
struct gpu3d_sync_point { int32 fence; uint32 flags; uint64 point; };	/* point 0 for binary fences */
_Static_assert(sizeof(struct gpu3d_chunk) == 24 && sizeof(struct gpu3d_bo_ref) == 8
	&& sizeof(struct gpu3d_sync_point) == 16, "gpu3d_submit parts");

#define GPU3D_SUBMIT_NONBLOCK	0x1	/* B_WOULD_BLOCK instead of waiting for queue space */
struct gpu3d_submit {
	int32	context;		/* GPU3D_CONTEXT_DEFAULT or a CONTEXT_CREATE handle */
	uint32	engine;			/* GPU3D_ENGINE_* */
	uint32	ring;			/* amdgpu: ring within the engine; virtgpu: ring_idx */
	uint32	flags;			/* GPU3D_SUBMIT_* */
	uint32	chunk_count;		/* may be 0: a pure dependency job (waits, then signals) */
	uint32	bo_count;
	uint32	wait_count;
	uint32	signal_count;
	uint64	chunks;			/* gpu3d_chunk[chunk_count] */
	uint64	bos;			/* gpu3d_bo_ref[bo_count] */
	uint64	waits;			/* gpu3d_sync_point[wait_count] */
	uint64	signals;		/* gpu3d_sync_point[signal_count] */
	uint64	point;			/* out: the point this job signals on the queue timeline */
	int32	queue_fence;		/* out: handle of that timeline (== CONTEXT_GET_FENCE) */
	uint32	reserved;
};
_Static_assert(sizeof(struct gpu3d_submit) == 80, "gpu3d_submit");

#endif
