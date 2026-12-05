/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 (docs/3D-KERNEL-INTERFACE.md 3.1-3.3, 6.1-6.2, 7, 8): the 3D device node
 * /dev/gpu/radeon_dcn_<bus><dev><fn>, separate from the graphics node. Published (a rescan of this
 * driver's devices) only after the gfx_bringup stages S0-S9 passed (psp.c). Every open file is a
 * client object (not a shared cookie); the free hook, the last reference, tears it down.
 *
 * Step 2: GET_INFO, CLIENT_INIT. Step 4: the FENCE_* ioctls over gpu3d_fence.c, waits on one
 * semaphore per FENCE_WAIT (the lock dropped while blocked), tokens for FENCE_EXPORT/IMPORT, and the
 * fences of kernel jobs completed from the IH bottom half (gfx.c gfx_kjob, gpu3d_kjob_done).
 * Step 5: BOs. Device BOs come from the 3D heap (gpu3d_heap.c over [256 MiB, VRAM - 128 MiB), D7),
 * system BOs are B_FULL_LOCK kernel areas, IMPORT_AREA BOs a locked kernel clone of the caller's area.
 * A BO's kernel area is the source of every CPU mapping (vm_clone_area into the calling team only,
 * B_CLONEABLE_AREA only for SHAREABLE); when the last handle and the last kernel job let go, every
 * clone becomes a null area (a stale mapping faults, spec 6.2/7.3) before the pages are freed.
 * Step 6: a per-client GPU VM (gpu3d_vm.c: 4-level tables from a page-table pool at the start of the
 * 3D heap, mapped uncached; Linux's geometry, D3), GPU3D_AMDGPU_VA_OP, VMIDs 1-15 bound per client
 * (D12), the VM fault handler's client marking, and kernel-built jobs in a client VM (the dev command
 * gpu3d-vm). Mappings hold a BO reference each (spec 6.2: a mapped BO is never released). No SUBMIT
 * yet (step 7).
 *
 * Other gpu3d opcodes are B_NO_INIT before CLIENT_INIT and B_UNSUPPORTED after it, anything else is
 * B_DEV_INVALID_IOCTL. ioctl rule (spec 3.1): length == sizeof the struct, one copy in, validation of
 * every field (reserved and unknown flag bits 0), one copy out; every embedded pointer is checked
 * to be a user range before user_memcpy. Locks: sLock (a semaphore) guards every object and table;
 * a client's bo_lock serialises its BO ioctls, which call the VM without sLock held.
 */
#include "host.h"

#include <Drivers.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu3d_amdgpu.h"
#include "gpu3d_fence.h"
#include "gpu3d_heap.h"
#include "gpu3d_ring.h"
#include "gpu3d_vm.h"

/* private kernel API (fs/devfs.h, vm/vm.h, util/Random.h, team.h are C++ or private; prototypes as at
 * hrev60072, exported by the kernel) */
status_t devfs_rescan_driver(const char* driverName);
area_id vm_clone_area(team_id team, const char* name, void** address, uint32 addressSpec,
	uint32 protection, uint32 mapping, area_id sourceArea, bool kernel);
status_t vm_change_clones_to_null_areas(area_id area);
status_t vm_delete_area(team_id team, area_id area, bool kernel);
unsigned int secure_random_value(void);
team_id team_get_current_team_id(void);
#define REGION_NO_PRIVATE_MAP	0	/* vm_defs.h */
#define KERNEL_AREA_FLAG	(1 << 14)	/* vm_defs.h B_KERNEL_AREA */
/* x86_64 arch_kernel.h USER_BASE / USER_TOP */
#define USER_LO		0x100000ull
#define USER_HI		(0x100000ull + (0x800000000000ull - (0x200000ull + 0x100000ull)) - 1)

#define GPU3D_MAX_CLIENTS	64	/* open files */
#define MAX_HANDLES		4096	/* per client: BO handles, and fence handles */
#define MAX_POINTS		256	/* handles per FENCE_* call (gpu3d_info.max_sync_points) */
#define BO_FLAGS	(GPU3D_BO_NO_CPU_ACCESS | GPU3D_BO_CPU_WC | GPU3D_BO_CPU_MAP | GPU3D_BO_SHAREABLE \
	| GPU3D_AMDGPU_BO_VM_ALWAYS_VALID | GPU3D_AMDGPU_BO_EXPLICIT_SYNC | GPU3D_AMDGPU_BO_COHERENT \
	| GPU3D_AMDGPU_BO_DISCARDABLE)
#define FEATURES	(GPU3D_FEAT_BO_SHARE | GPU3D_FEAT_BO_IMPORT_AREA | GPU3D_FEAT_FENCE_SHARE \
	| GPU3D_FEAT_CPU_COHERENT | GPU3D_FEAT_CLIENT_VM)
#define PT_POOL_PAGES	2048	/* 8 MiB of page tables at the start of the 3D heap */
#define PT_CLIENT_MAX	512	/* tables per client (a hostile client cannot take the pool alone) */
#define MAX_MAPS	4096	/* mapping pieces per client */
#define VA_FLAGS	(GPU3D_AMDGPU_VM_PAGE_READABLE | GPU3D_AMDGPU_VM_PAGE_WRITEABLE \
	| GPU3D_AMDGPU_VM_PAGE_EXECUTABLE | GPU3D_AMDGPU_VM_PAGE_PRT | GPU3D_AMDGPU_VM_MTYPE_MASK \
	| GPU3D_AMDGPU_VM_PAGE_NOALLOC)

struct bo {
	int32 ref;		/* handles + kernel jobs (sLock) */
	uint64 size;
	uint32 domain, flags;
	int64 first;		/* device: first heap page; else -1 */
	area_id karea;		/* the source of every mapping (device: physical map, WC; system: B_FULL_LOCK
				 * area; import: kernel clone of the user's area) */
	uint8* kaddr;		/* the BO's first byte in the kernel */
	uint64 koff;		/* import: the BO's offset in karea (and in a mapping of it) */
	bool import;		/* IMPORT_AREA: the pages stay the user area's (locked while the BO lives) */
	uint64 share_id;
};

struct bo_h {			/* a BO handle and its CPU mapping (area -1: none) */
	struct bo* bo;
	team_id team;
	area_id area;
	uint64 addr;
	uint32 access;		/* BO_CPU_ACCESS nesting */
};

struct client {
	struct client* next;	/* sClientList */
	int32 init;		/* 1 once CLIENT_INIT succeeded (atomic test-and-set: exactly once) */
	uint32 id;
	uint64 features;
	sem_id bo_lock;
	void** bos;		/* struct bo_h*, index = handle - 1 */
	uint32 nbos;
	void** fences;		/* struct g3_fence* (one reference each) */
	uint32 nfences;
	uint64 dev_bytes, sys_bytes;	/* through its handles, for the caps */
	int32 busy;		/* dev commands using it (the free hook waits for 0) */
	struct gpu3d_vm vm;	/* bo_lock */
	int32 faults;		/* VM faults of its VMID; the last one below (sLock) */
	uint64 fault_addr;
	uint32 fault_status, fault_vmid;
	bool fault_write;
};

struct share {
	uint64 id;
	bool fence;
	void* obj;
};

struct kjob {			/* a kernel job's completion: an sp to complete, a BO to release */
	struct g3_sp* sp;
	struct bo* bo;
};

static char sName[B_OS_NAME_LENGTH];	/* empty: not published */
static int32 sClients, sNextId;
static sem_id sLock = -1;
static struct client* sClientList;
static struct share* sShare;
static uint32 sShareN, sShareCap;
static struct gpu3d_heap sHeap;
static uint64 sHeapBytes, sRamBytes, sGttCap, sGttUsed;
static int32 sBos;
static uint32 sRetIrq, sRetPoll;
/* step 6: the page-table pool (heap pages [0, PT_POOL_PAGES), mapped uncached: every table write
 * reaches memory before the ring kick that flushes) and the VMIDs (sLock) */
static struct gpu3d_heap sPtHeap;
static area_id sPtArea = -1;
static uint8* sPt;
static uint64 sPtPa;
static struct gpu3d_vmids sVmids;
static int32 sVmFaults;

static void
lock(void)
{
	acquire_sem(sLock);
}

static void
unlock(void)
{
	release_sem(sLock);
}

/* ---- copy in / out: the arg itself (the VFS already refused kernel addresses) and embedded
 * pointers, each checked to be a user range */
static status_t
cin(void* k, uint64 u, size_t n)
{
	if (n == 0)
		return B_OK;
	if (u < USER_LO || u + n < u || u + n - 1 > USER_HI)
		return B_BAD_ADDRESS;
	return user_memcpy(k, (void*)(addr_t)u, n) == B_OK ? B_OK : B_BAD_ADDRESS;
}

static status_t
cout(uint64 u, const void* k, size_t n)
{
	if (u < USER_LO || u + n < u || u + n - 1 > USER_HI)
		return B_BAD_ADDRESS;
	return user_memcpy((void*)(addr_t)u, k, n) == B_OK ? B_OK : B_BAD_ADDRESS;
}
#define CIN(s)	do { if (len != sizeof(s)) return B_BAD_VALUE; \
	status_t e_ = cin(&(s), (addr_t)arg, sizeof(s)); if (e_ != B_OK) return e_; } while (0)
#define COUT(s)	cout((addr_t)arg, &(s), sizeof(s))

/* ---- handle tables: the lowest free slot, growing by doubling up to MAX_HANDLES (sLock) */
static int32
h_add(void*** t, uint32* n, void* v)
{
	uint32 i = 0;
	while (i < *n && (*t)[i] != NULL)
		i++;
	if (i == *n) {
		uint32 m = *n == 0 ? 16 : *n * 2;
		if (*n == MAX_HANDLES)
			return 0;
		void** g = realloc(*t, m * sizeof(void*));
		if (g == NULL)
			return 0;
		memset(g + *n, 0, (m - *n) * sizeof(void*));
		*t = g;
		*n = m;
	}
	(*t)[i] = v;
	return (int32)i + 1;
}

static void*
h_get(void** t, uint32 n, int32 h)
{
	return h > 0 && (uint32)h <= n ? t[h - 1] : NULL;
}

/* ---- share tokens: device global, random 64-bit, nonzero (sLock) */
static uint64
share_add(bool fence, void* obj)
{
	if (sShareN == sShareCap) {
		uint32 m = sShareCap == 0 ? 16 : sShareCap * 2;
		struct share* g = realloc(sShare, m * sizeof(*g));
		if (g == NULL)
			return 0;
		sShare = g;
		sShareCap = m;
	}
	uint64 id;
	bool dup;
	do {
		id = (uint64)secure_random_value() << 32 | secure_random_value();
		dup = id == 0;
		for (uint32 i = 0; i < sShareN && !dup; i++)
			dup = sShare[i].id == id;
	} while (dup);
	sShare[sShareN++] = (struct share){ id, fence, obj };
	return id;
}

static void*
share_find(uint64 id, bool fence)
{
	for (uint32 i = 0; i < sShareN; i++)
		if (sShare[i].id == id && sShare[i].fence == fence)
			return sShare[i].obj;
	return NULL;
}

static void
share_del(uint64 id)
{
	for (uint32 i = 0; i < sShareN; i++)
		if (sShare[i].id == id) {
			sShare[i] = sShare[--sShareN];
			return;
		}
}

static void
fence_freed(struct g3_fence* f)
{
	share_del(f->share_id);
}

/* ---- node publication ---- */
void
gpu3d_publish(void)
{
	snprintf(sName, sizeof(sName), "gpu/" DRIVER_NAME "_%02x%02x%02x", gHost.pci.bus,
		gHost.pci.device, gHost.pci.function);
	system_info si;
	get_system_info(&si);
	sRamBytes = (uint64)si.max_pages * B_PAGE_SIZE;
	sGttCap = sRamBytes / 2;
	uint64 heap = gHost.vram_size - GPU3D_HEAP_TOP_RESERVED - GPU3D_HEAP_OFFSET;	/* psp.c checked it */
	sLock = create_sem(1, "gpu3d");
	g3_fence_freed = fence_freed;
	if (sLock < 0 || !gpu3d_heap_init(&sHeap, (uint32)(heap / B_PAGE_SIZE))) {
		report("gpu3d: no memory for the lock or the heap bitmap; node not published\n");
		sName[0] = '\0';
		gpu3d_free();
		return;
	}
	sHeapBytes = (uint64)sHeap.pages * B_PAGE_SIZE;
	/* spec 6.1/6.3: page tables from the heap's start, zeroed per table at allocation; uncached
	 * rather than WC + sfence (U5): page-table writes are few and must never sit in a WC buffer */
	int64 first = gpu3d_heap_alloc(&sHeap, PT_POOL_PAGES, 1);
	sPtPa = gHost.carve_phys - gHost.carve_vram_off + GPU3D_HEAP_OFFSET + (uint64)first * B_PAGE_SIZE;
	if (first >= 0)
		sPtArea = map_physical_memory("gpu3d page tables", sPtPa, PT_POOL_PAGES * B_PAGE_SIZE,
			B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&sPt);
	if (sPtArea < 0 || !gpu3d_heap_init(&sPtHeap, PT_POOL_PAGES)) {
		report("gpu3d: no page-table pool (%s); node not published\n", strerror(first < 0 ? B_NO_MEMORY
			: sPtArea));
		sName[0] = '\0';
		gpu3d_free();
		return;
	}
	status_t st = devfs_rescan_driver(DRIVER_NAME);
	report("gpu3d: node /dev/%s %s (api %u, amdgpu extension %u); 3D heap VRAM 0x%llx-0x%llx (%u"
		" pages, MC 0x%llx), GTT cap %llu MiB of %llu MiB RAM\n", sName,
		st == B_OK ? "published" : strerror(st), GPU3D_API_VERSION, GPU3D_AMDGPU_API_VERSION,
		(unsigned long long)GPU3D_HEAP_OFFSET, (unsigned long long)(GPU3D_HEAP_OFFSET + sHeapBytes),
		sHeap.pages, (unsigned long long)(gHost.fb_mc_base + GPU3D_HEAP_OFFSET),
		(unsigned long long)(sGttCap >> 20), (unsigned long long)(sRamBytes >> 20));
	report("gpu3d: page-table pool %u tables at PA 0x%llx (uncached); client VA 0x%llx-0x%llx (48-bit, 4"
		" levels), VMIDs 1-15\n", PT_POOL_PAGES, (unsigned long long)sPtPa, GPU3D_VM_BOTTOM,
		0xffff000000000000ull | (GPU3D_VM_TOP - 1));
}

const char*
gpu3d_node(void)
{
	return sName[0] != '\0' ? sName : NULL;
}

void
gpu3d_free(void)
{
	if (sPtArea >= 0)
		delete_area(sPtArea);
	sPtArea = -1;
	gpu3d_heap_fini(&sPtHeap);
	gpu3d_heap_fini(&sHeap);
	free(sShare);
	sShare = NULL;
	sShareN = sShareCap = 0;
	if (sLock >= 0)
		delete_sem(sLock);
	sLock = -1;
}

/* ---- fences ---- */
static void
wake(struct g3_node* n)
{
	release_sem_etc((sem_id)(addr_t)n->arg, 1, B_DO_NOT_RESCHEDULE);
}

/* waits until any (or, GPU3D_WAIT_ALL, every) node is ready; abs_ns as gpu3d_fence_wait (spec 3.1
 * "Time"); the caller holds a reference on each fence, not sLock */
static status_t
fence_wait(struct g3_fence** f, const uint64* pt, uint32 n, uint32 flags, int64 abs_ns, uint32* first)
{
	struct g3_node* nd = calloc(n, sizeof(*nd));
	sem_id sem = create_sem(0, "gpu3d fence wait");
	if (nd == NULL || sem < 0) {
		free(nd);
		if (sem >= 0)
			delete_sem(sem);
		return B_NO_MEMORY;
	}
	bigtime_t abs = abs_ns == INT64_MAX ? B_INFINITE_TIMEOUT : abs_ns <= 0 ? 0 : (abs_ns + 999) / 1000;
	status_t st = B_OK, ended = B_OK;
	uint32 added = 0;
	lock();
	while (added < n && st == B_OK) {
		st = g3_node_add(&nd[added], f[added], pt[added], (flags & GPU3D_WAIT_FOR_SUBMIT) != 0, wake,
			(void*)(addr_t)sem);
		added += st == B_OK;
	}
	while (st == B_OK) {
		uint32 ready = 0, idx = n;
		for (uint32 i = 0; i < n; i++)
			if (nd[i].ready) {
				ready++;
				idx = idx == n ? i : idx;
			}
		if ((flags & GPU3D_WAIT_ALL) ? ready == n : ready > 0) {
			*first = idx;
			break;
		}
		if (ended != B_OK) {	/* the state after the timeout or signal was checked once more */
			st = ended;
			break;
		}
		unlock();
		ended = abs == B_INFINITE_TIMEOUT ? acquire_sem_etc(sem, 1, B_CAN_INTERRUPT, 0)
			: acquire_sem_etc(sem, 1, B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT, abs);
		if (ended == B_WOULD_BLOCK)
			ended = B_TIMED_OUT;
		lock();
	}
	for (uint32 i = 0; i < added; i++)
		g3_node_del(&nd[i]);
	unlock();
	delete_sem(sem);
	free(nd);
	return st;
}

/* count handles from u (and points from p, 0: none) into kernel arrays; count 1..MAX_POINTS */
static status_t
copy_points(uint64 u, uint64 p, uint32 count, int32* h, uint64* pt)
{
	if (count == 0 || count > MAX_POINTS)
		return B_BAD_VALUE;
	status_t st = cin(h, u, count * sizeof(int32));
	if (st == B_OK && p != 0)
		st = cin(pt, p, count * sizeof(uint64));
	else if (st == B_OK)
		memset(pt, 0, count * sizeof(uint64));
	return st;
}

/* the client's fences for count handles (sLock); B_BAD_VALUE for any unknown one */
static status_t
resolve(struct client* c, const int32* h, uint32 count, struct g3_fence** f)
{
	for (uint32 i = 0; i < count; i++)
		if ((f[i] = h_get(c->fences, c->nfences, h[i])) == NULL)
			return B_BAD_VALUE;
	return B_OK;
}

struct pts {
	int32 h[MAX_POINTS];
	uint64 p[MAX_POINTS];
	struct g3_fence* f[MAX_POINTS];
};

static status_t
fence_create(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_create a;
	CIN(a);
	bool tl = (a.flags & GPU3D_FENCE_TIMELINE) != 0;
	if ((a.flags & ~(GPU3D_FENCE_TIMELINE | GPU3D_FENCE_SIGNALED)) != 0
		|| (tl && (a.flags & GPU3D_FENCE_SIGNALED) != 0) || (!tl && a.initial_point != 0))
		return B_BAD_VALUE;
	lock();
	struct g3_fence* f = g3_fence_new(tl, (a.flags & GPU3D_FENCE_SIGNALED) != 0, a.initial_point);
	a.handle = f != NULL ? h_add(&c->fences, &c->nfences, f) : 0;
	if (a.handle == 0 && f != NULL)
		g3_fence_put(f);
	unlock();
	if (a.handle == 0)
		return B_NO_MEMORY;
	status_t st = COUT(a);
	if (st != B_OK) {	/* the caller never learned the handle */
		lock();
		c->fences[a.handle - 1] = NULL;
		g3_fence_put(f);
		unlock();
	}
	return st;
}

static status_t
fence_destroy(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_destroy a;
	CIN(a);
	if (a.reserved != 0)
		return B_BAD_VALUE;
	lock();
	struct g3_fence* f = h_get(c->fences, c->nfences, a.handle);
	if (f != NULL) {	/* waiters hold their own references and run to their timeout */
		c->fences[a.handle - 1] = NULL;
		g3_fence_put(f);
	}
	unlock();
	return f != NULL ? B_OK : B_BAD_VALUE;
}

static status_t
fence_signal(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_signal a;
	CIN(a);
	if (a.reserved != 0)
		return B_BAD_VALUE;
	struct pts* t = malloc(sizeof(*t));
	if (t == NULL)
		return B_NO_MEMORY;
	status_t st = copy_points(a.handles, a.points, a.count, t->h, t->p);
	lock();
	if (st == B_OK)
		st = resolve(c, t->h, a.count, t->f);
	/* all or nothing: every timeline point above what is queued, no fence twice */
	for (uint32 i = 0; i < a.count && st == B_OK; i++) {
		if (t->f[i]->timeline && (a.points == 0 || t->p[i] <= t->f[i]->last_queued))
			st = B_BAD_VALUE;
		for (uint32 j = 0; j < i; j++)
			if (t->f[j] == t->f[i])
				st = B_BAD_VALUE;
	}
	for (uint32 i = 0; i < a.count && st == B_OK; i++)
		st = g3_signal(t->f[i], t->p[i]);	/* B_NO_MEMORY only */
	unlock();
	free(t);
	return st;
}

static status_t
fence_wait_ioctl(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_wait a;
	CIN(a);
	if (a.reserved != 0 || (a.flags & ~(GPU3D_WAIT_ALL | GPU3D_WAIT_FOR_SUBMIT)) != 0)
		return B_BAD_VALUE;
	struct pts* t = malloc(sizeof(*t));
	if (t == NULL)
		return B_NO_MEMORY;
	status_t st = copy_points(a.handles, a.points, a.count, t->h, t->p);
	lock();
	if (st == B_OK && (st = resolve(c, t->h, a.count, t->f)) == B_OK)
		for (uint32 i = 0; i < a.count; i++)
			g3_fence_get(t->f[i]);	/* a destroyed handle does not free what is waited on */
	unlock();
	if (st == B_OK) {
		st = fence_wait(t->f, t->p, a.count, a.flags, a.abs_timeout_ns, &a.first_signaled);
		lock();
		for (uint32 i = 0; i < a.count; i++)
			g3_fence_put(t->f[i]);
		unlock();
	}
	free(t);
	return st == B_OK ? COUT(a) : st;
}

static status_t
fence_query(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_query a;
	CIN(a);
	if ((a.flags & ~GPU3D_QUERY_LAST_QUEUED) != 0 || a.points == 0)
		return B_BAD_VALUE;
	struct pts* t = malloc(sizeof(*t));
	if (t == NULL)
		return B_NO_MEMORY;
	status_t st = copy_points(a.handles, 0, a.count, t->h, t->p);
	lock();
	if (st == B_OK && (st = resolve(c, t->h, a.count, t->f)) == B_OK)
		for (uint32 i = 0; i < a.count; i++)
			t->p[i] = g3_query(t->f[i], (a.flags & GPU3D_QUERY_LAST_QUEUED) != 0);
	unlock();
	if (st == B_OK)
		st = cout(a.points, t->p, a.count * sizeof(uint64));
	free(t);
	return st;
}

static status_t
fence_reset(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_reset a;
	CIN(a);
	if (a.reserved != 0)
		return B_BAD_VALUE;
	struct pts* t = malloc(sizeof(*t));
	if (t == NULL)
		return B_NO_MEMORY;
	status_t st = copy_points(a.handles, 0, a.count, t->h, t->p);
	lock();
	if (st == B_OK)
		st = resolve(c, t->h, a.count, t->f);
	for (uint32 i = 0; i < a.count && st == B_OK; i++)
		st = t->f[i]->timeline ? B_BAD_VALUE : B_OK;	/* binary only, checked before any reset */
	for (uint32 i = 0; i < a.count && st == B_OK; i++)
		g3_reset(t->f[i]);
	unlock();
	free(t);
	return st;
}

static status_t
fence_transfer(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_transfer a;
	CIN(a);
	if (a.flags != 0 || a.reserved != 0)
		return B_BAD_VALUE;
	lock();
	struct g3_fence* d = h_get(c->fences, c->nfences, a.dst);
	struct g3_fence* s = h_get(c->fences, c->nfences, a.src);
	status_t st = d == NULL || s == NULL ? B_BAD_VALUE : g3_transfer(d, a.dst_point, s, a.src_point);
	unlock();
	return st;
}

static status_t
fence_export(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_export a;
	CIN(a);
	if ((c->features & GPU3D_FEAT_FENCE_SHARE) == 0)
		return B_UNSUPPORTED;
	if (a.flags != 0)
		return B_BAD_VALUE;
	lock();
	struct g3_fence* f = h_get(c->fences, c->nfences, a.handle);
	if (f != NULL && f->share_id == 0)
		f->share_id = share_add(true, f);
	a.share_id = f != NULL ? f->share_id : 0;
	unlock();
	if (f == NULL)
		return B_BAD_VALUE;
	return a.share_id != 0 ? COUT(a) : B_NO_MEMORY;	/* a token, once made, lives with the fence */
}

static status_t
fence_import(struct client* c, void* arg, size_t len)
{
	struct gpu3d_fence_import a;
	CIN(a);
	if ((c->features & GPU3D_FEAT_FENCE_SHARE) == 0)
		return B_UNSUPPORTED;
	if (a.flags != 0)
		return B_BAD_VALUE;
	lock();
	struct g3_fence* f = a.share_id != 0 ? share_find(a.share_id, true) : NULL;
	a.handle = f != NULL ? h_add(&c->fences, &c->nfences, f) : 0;
	if (a.handle != 0)
		g3_fence_get(f);
	unlock();
	if (f == NULL)
		return B_NAME_NOT_FOUND;
	if (a.handle == 0)
		return B_NO_MEMORY;
	status_t st = COUT(a);
	if (st != B_OK) {
		lock();
		c->fences[a.handle - 1] = NULL;
		g3_fence_put(f);
		unlock();
	}
	return st;
}

/* ---- buffer objects ---- */

/* drops a reference; the last one releases the BO (spec 6.2: no handle, no kernel job, and then no
 * token finds it). Every clone of the source area in every team becomes a null area first, so a
 * stale mapping faults instead of reading pages that are about to belong to someone else; the
 * handles' own mappings were deleted at close. An import's pages are the user area's: they are only
 * unlocked (never reused while any area of that cache lives). */
static void
bo_put(struct bo* b)
{
	lock();
	bool last = --b->ref == 0;
	if (last && b->share_id != 0)
		share_del(b->share_id);
	unlock();
	if (!last)
		return;
	status_t st = B_OK;
	if (b->import)
		unlock_memory_etc(B_SYSTEM_TEAM, b->kaddr, b->size, 0);
	else
		st = vm_change_clones_to_null_areas(b->karea);
	if (st != B_OK)	/* a clone may still map the pages: never hand them out again */
		report("gpu3d: a %s BO of %llu bytes: nulling its clones failed (%s); its memory stays"
			" allocated\n", b->domain == GPU3D_DOMAIN_DEVICE ? "device" : "system",
			(unsigned long long)b->size, strerror(st));
	else
		delete_area(b->karea);
	lock();
	if (st == B_OK && b->first >= 0)
		gpu3d_heap_free(&sHeap, (uint32)b->first, (uint32)(b->size / B_PAGE_SIZE));
	if (st == B_OK && b->domain == GPU3D_DOMAIN_SYSTEM && !b->import)
		sGttUsed -= b->size;
	sBos--;
	unlock();
	free(b);
}

/* a zero-filled BO of size bytes (page multiple) in domain, one reference; B_NO_MEMORY when the heap
 * has no such run or the GTT cap is reached */
static status_t
bo_alloc(uint64 size, uint64 align, uint32 domain, uint32 flags, struct bo** out)
{
	struct bo* b = calloc(1, sizeof(*b));
	if (b == NULL)
		return B_NO_MEMORY;
	*b = (struct bo){ .ref = 1, .size = size, .domain = domain, .flags = flags, .first = -1,
		.karea = -1 };
	if (domain == GPU3D_DOMAIN_DEVICE) {
		uint32 al = align > B_PAGE_SIZE ? (uint32)(align / B_PAGE_SIZE) : 1;
		lock();
		b->first = size / B_PAGE_SIZE <= sHeap.pages
			? gpu3d_heap_alloc(&sHeap, (uint32)(size / B_PAGE_SIZE), al) : -1;
		unlock();
		if (b->first < 0) {
			free(b);
			return B_NO_MEMORY;
		}
		/* the carve-out's physical alias (FB_OFFSET), write-combined: the zero fill, and every user
		 * clone inherits the type (U5) */
		phys_addr_t pa = gHost.carve_phys - gHost.carve_vram_off + GPU3D_HEAP_OFFSET
			+ (uint64)b->first * B_PAGE_SIZE;
		b->karea = map_physical_memory("gpu3d device bo", pa, size,
			B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
			(void**)&b->kaddr);
		if (b->karea >= 0) {
			memset(b->kaddr, 0, size);
			__asm__ __volatile__("sfence" ::: "memory");	/* the WC fill is visible before use */
		}
	} else {
		lock();
		bool ok = sGttUsed + size <= sGttCap;
		sGttUsed += ok ? size : 0;
		unlock();
		if (!ok) {
			free(b);
			return B_NO_MEMORY;
		}
		/* B_FULL_LOCK pages come zeroed (vm_create_anonymous_area: VM_PAGE_ALLOC_CLEAR) */
		b->karea = create_area("gpu3d system bo", (void**)&b->kaddr, B_ANY_KERNEL_ADDRESS, size,
			B_FULL_LOCK, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	}
	if (b->karea < 0) {
		status_t st = b->karea;
		lock();
		if (b->first >= 0)
			gpu3d_heap_free(&sHeap, (uint32)b->first, (uint32)(size / B_PAGE_SIZE));
		else
			sGttUsed -= size;
		unlock();
		free(b);
		return st;
	}
	lock();
	sBos++;
	unlock();
	*out = b;
	return B_OK;
}

/* a new handle on b for c (sLock held): the per-client caps of spec 6.1 (50% of the heap, 25% of RAM,
 * counted over its handles); 0: a cap or no memory */
static int32
handle_add(struct client* c, struct bo* b)
{
	uint64* used = b->domain == GPU3D_DOMAIN_DEVICE ? &c->dev_bytes : &c->sys_bytes;
	uint64 cap = b->domain == GPU3D_DOMAIN_DEVICE ? sHeapBytes / 2 : sRamBytes / 4;
	if (*used + b->size > cap)
		return 0;
	struct bo_h* bh = calloc(1, sizeof(*bh));
	int32 h = bh != NULL ? h_add(&c->bos, &c->nbos, bh) : 0;
	if (h == 0) {
		free(bh);
		return 0;
	}
	bh->bo = b;
	bh->area = -1;
	*used += b->size;
	b->ref++;
	return h;
}

/* bo_lock held (or the free hook) */
static status_t
handle_close(struct client* c, int32 h)
{
	lock();
	struct bo_h* bh = h_get(c->bos, c->nbos, h);
	if (bh != NULL) {
		c->bos[h - 1] = NULL;
		*(bh->bo->domain == GPU3D_DOMAIN_DEVICE ? &c->dev_bytes : &c->sys_bytes) -= bh->bo->size;
	}
	unlock();
	if (bh == NULL)
		return B_BAD_VALUE;
	if (bh->area >= 0)	/* fails harmlessly when the team deleted it or is gone */
		vm_delete_area(bh->team, bh->area, true);
	bo_put(bh->bo);
	free(bh);
	return B_OK;
}

/* the handle's CPU view in the calling team (bo_lock held): a clone of the source area, never in
 * another team by id (spec 7.3); a live mapping of this team is returned again */
static status_t
bo_map(struct bo_h* bh, uint32 flags, uint64 fixed, uint64* addr, area_id* area)
{
	struct bo* b = bh->bo;
	team_id team = team_get_current_team_id();
	if ((b->flags & GPU3D_BO_NO_CPU_ACCESS) != 0)
		return B_NOT_ALLOWED;
	if (bh->area >= 0) {
		area_info ai;
		if (get_area_info(bh->area, &ai) == B_OK && ai.team == bh->team) {
			if (bh->team != team)
				return B_BUSY;	/* a forked team shares the file; one mapping per handle */
			*addr = bh->addr;
			*area = bh->area;
			return B_OK;
		}
		bh->area = -1;	/* the team deleted it */
	}
	void* a = (void*)(addr_t)fixed;
	uint32 prot = B_READ_AREA | ((flags & GPU3D_MAP_READ_ONLY) != 0 ? 0 : B_WRITE_AREA)
		| ((b->flags & GPU3D_BO_SHAREABLE) != 0 ? B_CLONEABLE_AREA : 0);
	area_id id = vm_clone_area(team, "gpu3d bo", &a, (flags & GPU3D_MAP_FIXED) != 0 ? B_EXACT_ADDRESS
		: B_ANY_ADDRESS, prot, REGION_NO_PRIVATE_MAP, b->karea, true);
	if (id < 0)
		return (flags & GPU3D_MAP_FIXED) != 0 ? B_BAD_VALUE : id;
	bh->team = team;
	bh->area = id;
	bh->addr = (addr_t)a + b->koff;
	*addr = bh->addr;
	*area = id;
	return B_OK;
}

static status_t
bo_create(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_create a;
	CIN(a);
	uint64 size = (a.size + B_PAGE_SIZE - 1) & ~(uint64)(B_PAGE_SIZE - 1);
	if (a.size == 0 || size < a.size || a.domains == 0
		|| (a.domains & ~(GPU3D_DOMAIN_SYSTEM | GPU3D_DOMAIN_DEVICE)) != 0 || (a.flags & ~BO_FLAGS) != 0
		|| ((a.flags & GPU3D_BO_NO_CPU_ACCESS) != 0 && (a.flags & GPU3D_BO_CPU_MAP) != 0)
		|| (a.alignment != 0 && (a.alignment < B_PAGE_SIZE || (a.alignment & (a.alignment - 1)) != 0
			|| a.alignment > (1ull << 32))))
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	/* spec 6.1: DEVICE first, then SYSTEM (the header's "preferred first bit set lowest" would put
	 * SYSTEM first; 6.1 and amdgpu's VRAM|GTT agree on device first) */
	struct bo* b = NULL;
	status_t st = B_NO_MEMORY;
	if ((a.domains & GPU3D_DOMAIN_DEVICE) != 0 && c->dev_bytes + size <= sHeapBytes / 2)
		st = bo_alloc(size, a.alignment, GPU3D_DOMAIN_DEVICE, a.flags, &b);
	if (b == NULL && (a.domains & GPU3D_DOMAIN_SYSTEM) != 0 && c->sys_bytes + size <= sRamBytes / 4)
		st = bo_alloc(size, a.alignment, GPU3D_DOMAIN_SYSTEM, a.flags, &b);
	int32 h = 0;
	if (b != NULL) {
		lock();
		h = handle_add(c, b);
		unlock();
		st = h != 0 ? B_OK : B_NO_MEMORY;
	}
	if (h != 0) {
		a.size = size;
		a.domains = b->domain;
		a.handle = h;
		a.area = -1;
		a.address = 0;
		if ((a.flags & GPU3D_BO_CPU_MAP) != 0)
			st = bo_map(h_get(c->bos, c->nbos, h), 0, 0, &a.address, &a.area);
		if (st == B_OK)
			st = COUT(a);
		if (st != B_OK)
			handle_close(c, h);
	}
	if (b != NULL)
		bo_put(b);	/* the allocation's reference: the handle holds its own */
	release_sem(c->bo_lock);
	return st;
}

static status_t
bo_close(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_close a;
	CIN(a);
	if (a.reserved != 0)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	status_t st = handle_close(c, a.handle);
	release_sem(c->bo_lock);
	return st;
}

static status_t
bo_map_ioctl(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_map a;
	CIN(a);
	bool fixed = (a.flags & GPU3D_MAP_FIXED) != 0;
	if (a.reserved != 0 || (a.flags & ~(GPU3D_MAP_READ_ONLY | GPU3D_MAP_FIXED)) != 0
		|| a.offset % B_PAGE_SIZE != 0 || a.size % B_PAGE_SIZE != 0
		|| (fixed && (a.address % B_PAGE_SIZE != 0 || a.address < USER_LO || a.address > USER_HI)))
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	struct bo_h* bh = h_get(c->bos, c->nbos, a.handle);
	status_t st = B_BAD_VALUE;
	if (bh != NULL && a.offset < bh->bo->size && a.offset + a.size >= a.offset
		&& a.offset + a.size <= bh->bo->size) {
		/* shortcut: the whole BO only (vm_clone_area maps a whole source area); a sub-range is
		 * B_UNSUPPORTED until a client needs one */
		st = a.offset != 0 || (a.size != 0 && a.size != bh->bo->size) ? B_UNSUPPORTED
			: bo_map(bh, a.flags, fixed ? a.address : 0, &a.address, &a.area);
	}
	release_sem(c->bo_lock);
	return st == B_OK ? COUT(a) : st;
}

static status_t
bo_unmap(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_unmap a;
	CIN(a);
	if (a.reserved != 0)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	struct bo_h* bh = h_get(c->bos, c->nbos, a.handle);
	status_t st = bh == NULL || bh->area < 0 || bh->team != team_get_current_team_id() ? B_BAD_VALUE
		: B_OK;
	if (st == B_OK) {
		vm_delete_area(bh->team, bh->area, true);	/* already gone if the team deleted it */
		bh->area = -1;
	}
	release_sem(c->bo_lock);
	return st;
}

static status_t
bo_query(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_query a;
	CIN(a);
	if (a.reserved != 0 || a.reserved2 != 0)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	struct bo_h* bh = h_get(c->bos, c->nbos, a.handle);
	if (bh != NULL) {
		a.size = bh->bo->size;
		a.domain = bh->bo->domain;
		a.flags = bh->bo->flags;
		lock();
		a.share_id = bh->bo->share_id;
		unlock();
	}
	release_sem(c->bo_lock);
	return bh != NULL ? COUT(a) : B_BAD_VALUE;
}

static status_t
bo_cpu_access(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_cpu_access a;
	CIN(a);
	uint32 be = a.flags & (GPU3D_CPU_ACCESS_BEGIN | GPU3D_CPU_ACCESS_END);
	if ((a.flags & ~0xfu) != 0 || (be != GPU3D_CPU_ACCESS_BEGIN && be != GPU3D_CPU_ACCESS_END)
		|| (a.flags & (GPU3D_CPU_ACCESS_READ | GPU3D_CPU_ACCESS_WRITE)) == 0)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	struct bo_h* bh = h_get(c->bos, c->nbos, a.handle);
	status_t st = bh == NULL || a.offset >= bh->bo->size || a.offset + a.size < a.offset
		|| a.offset + a.size > bh->bo->size || (be == GPU3D_CPU_ACCESS_END && bh->access == 0)
		? B_BAD_VALUE : B_OK;
	if (st == B_OK)	/* FEAT_CPU_COHERENT: no cache operation, only the nesting is kept */
		bh->access += be == GPU3D_CPU_ACCESS_BEGIN ? 1 : -1;
	release_sem(c->bo_lock);
	return st;
}

static status_t
bo_export(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_export a;
	CIN(a);
	if ((c->features & GPU3D_FEAT_BO_SHARE) == 0)
		return B_UNSUPPORTED;
	if (a.flags != 0 || a.reserved != 0)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	struct bo_h* bh = h_get(c->bos, c->nbos, a.handle);
	status_t st = bh == NULL ? B_BAD_VALUE
		: (bh->bo->flags & GPU3D_BO_SHAREABLE) == 0 ? B_NOT_ALLOWED : B_OK;
	if (st == B_OK) {
		lock();
		if (bh->bo->share_id == 0)
			bh->bo->share_id = share_add(false, bh->bo);
		a.share_id = bh->bo->share_id;
		unlock();
		st = a.share_id != 0 ? B_OK : B_NO_MEMORY;
		a.area = bh->area >= 0 && bh->team == team_get_current_team_id() ? bh->area : -1;
		a.size = bh->bo->size;
	}
	release_sem(c->bo_lock);
	return st == B_OK ? COUT(a) : st;
}

static status_t
bo_import(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_import a;
	CIN(a);
	if ((c->features & GPU3D_FEAT_BO_SHARE) == 0)
		return B_UNSUPPORTED;
	if (a.flags != 0)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	lock();
	struct bo* b = a.share_id != 0 ? share_find(a.share_id, false) : NULL;
	int32 h = b != NULL ? handle_add(c, b) : 0;
	unlock();
	status_t st = b == NULL ? B_NAME_NOT_FOUND : h == 0 ? B_NO_MEMORY : B_OK;
	if (st == B_OK) {
		a.handle = h;
		a.size = b->size;
		a.domain = b->domain;
		a.bo_flags = b->flags;
		st = COUT(a);
		if (st != B_OK)
			handle_close(c, h);
	}
	release_sem(c->bo_lock);
	return st;
}

/* spec 3.3 (c), 7.3, H3: the caller's own B_FULL_LOCK, writable, non-kernel area; a kernel clone
 * keeps its pages (locked) alive after the team deletes the area */
static status_t
bo_import_area(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_import_area a;
	CIN(a);
	if ((c->features & GPU3D_FEAT_BO_IMPORT_AREA) == 0)
		return B_UNSUPPORTED;
	uint64 size = (a.size + B_PAGE_SIZE - 1) & ~(uint64)(B_PAGE_SIZE - 1);
	if (a.reserved != 0 || a.domains != GPU3D_DOMAIN_SYSTEM || (a.flags & ~BO_FLAGS) != 0
		|| a.offset % B_PAGE_SIZE != 0 || a.size == 0 || size < a.size || a.offset + size < a.offset)
		return B_BAD_VALUE;
	if ((a.flags & GPU3D_BO_SHAREABLE) != 0)
		return B_UNSUPPORTED;	/* shortcut: an imported area is not re-exported in v1 */
	team_id team = team_get_current_team_id();
	area_info ai, ki;
	if (get_area_info(a.area, &ai) != B_OK || ai.team != team || ai.lock != B_FULL_LOCK
		|| (ai.protection & B_WRITE_AREA) == 0 || (ai.protection & KERNEL_AREA_FLAG) != 0)
		return B_NOT_ALLOWED;
	if (a.offset + size > ai.size)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	struct bo* b = calloc(1, sizeof(*b));
	status_t st = b == NULL || c->sys_bytes + size > sRamBytes / 4 ? B_NO_MEMORY : B_OK;
	void* k = NULL;
	if (st == B_OK) {
		*b = (struct bo){ .ref = 1, .size = size, .domain = GPU3D_DOMAIN_SYSTEM,
			.flags = a.flags & ~(GPU3D_BO_CPU_MAP | GPU3D_BO_NO_CPU_ACCESS), .first = -1,
			.koff = a.offset, .import = true };
		b->karea = vm_clone_area(B_SYSTEM_TEAM, "gpu3d imported area", &k, B_ANY_KERNEL_ADDRESS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, REGION_NO_PRIVATE_MAP, a.area, true);
		st = b->karea < 0 ? B_NOT_ALLOWED : B_OK;
	}
	/* again after the clone (H2: the team may have resized or replaced it meanwhile) */
	if (st == B_OK && (get_area_info(a.area, &ai) != B_OK || ai.team != team || ai.lock != B_FULL_LOCK
		|| get_area_info(b->karea, &ki) != B_OK || a.offset + size > ki.size))
		st = B_NOT_ALLOWED;
	if (st == B_OK) {
		b->kaddr = (uint8*)k + a.offset;
		st = lock_memory_etc(B_SYSTEM_TEAM, b->kaddr, size, 0);
	}
	int32 h = 0;
	if (st == B_OK) {
		lock();
		sBos++;
		h = handle_add(c, b);
		unlock();
		a.handle = h;
		st = h == 0 ? B_NO_MEMORY : COUT(a);
		if (h != 0 && st != B_OK)
			handle_close(c, h);
		bo_put(b);	/* the handle holds its own reference */
	} else if (b != NULL) {
		if (b->karea >= 0)
			delete_area(b->karea);
		free(b);
	}
	release_sem(c->bo_lock);
	return st;
}

/* ---- the per-client VM (step 6) ---- */
static uint64*
pt_table(void* ctx, uint64 pa)
{
	return (uint64*)(sPt + (pa - sPtPa));
}

static uint64
pt_alloc(void* ctx)
{
	struct client* c = ctx;
	if (c->vm.tables >= PT_CLIENT_MAX)
		return 0;
	lock();
	int64 i = gpu3d_heap_alloc(&sPtHeap, 1, 1);
	unlock();
	if (i < 0)
		return 0;
	memset(sPt + i * B_PAGE_SIZE, 0, B_PAGE_SIZE);
	return sPtPa + (uint64)i * B_PAGE_SIZE;
}

static void
pt_free(void* ctx, uint64 pa)
{
	lock();
	gpu3d_heap_free(&sPtHeap, (uint32)((pa - sPtPa) / B_PAGE_SIZE), 1);
	unlock();
}

/* the PTE of bo's page at off: device pages by their physical alias (FB_OFFSET << 24 + VRAM offset,
 * as bo_alloc maps them), system pages (wired: B_FULL_LOCK or a locked import) by get_memory_map */
static uint64
pt_pte(void* ctx, void* bo, uint64 off, uint32 flags)
{
	struct bo* b = bo;
	bool coherent = (b->flags & GPU3D_AMDGPU_BO_COHERENT) != 0;
	if (b->domain == GPU3D_DOMAIN_DEVICE)
		return gpu3d_pte(gHost.carve_phys - gHost.carve_vram_off + GPU3D_HEAP_OFFSET
			+ (uint64)b->first * B_PAGE_SIZE + off, flags, false, coherent);
	physical_entry pe;
	if (get_memory_map(b->kaddr + off, B_PAGE_SIZE, &pe, 1) != B_OK)
		return 0;	/* never for wired pages; an invalid PTE faults instead of reaching anything */
	return gpu3d_pte(pe.address, flags, true, coherent);
}

static void
pt_bo_ref(void* ctx, void* bo, int d)
{
	struct bo* b = bo;
	if (d < 0) {
		bo_put(b);
		return;
	}
	lock();
	b->ref++;
	unlock();
}

static struct gpu3d_vm_ops
vm_ops(struct client* c)
{
	struct gpu3d_vm_ops o = { pt_table, pt_alloc, pt_free, pt_pte, pt_bo_ref, c };
	return o;
}

/*
 * GPU3D_AMDGPU_VA_OP (spec 4.1; amdgpu_gem_va_ioctl, amdgpu_gem.c:864-1040): synchronous. MAP and
 * REPLACE take a BO handle of this client (owned or imported) and the flags READABLE | WRITEABLE |
 * EXECUTABLE | MTYPE_* (DEFAULT..RW) | NOALLOC, or PRT alone with bo 0; UNMAP the handle and the
 * mapping's start (size ignored); CLEAR bo 0 and a range. va canonical, page aligned, outside the
 * reserved bottom and top (B_NOT_ALLOWED). The tables change under bo_lock (no kernel job of this
 * client is in flight then: gpu3d-vm holds it); the TLB is flushed by the client's next job.
 */
static status_t
va_op(struct client* c, void* arg, size_t len)
{
	struct gpu3d_amdgpu_va_op a;
	CIN(a);
	bool prt = (a.flags & GPU3D_AMDGPU_VM_PAGE_PRT) != 0, clr = a.op == GPU3D_AMDGPU_VA_CLEAR;
	uint64 va48;
	if (a.reserved != 0 || a.reserved2[0] != 0 || a.reserved2[1] != 0 || a.op < GPU3D_AMDGPU_VA_MAP
		|| a.op > GPU3D_AMDGPU_VA_REPLACE || (a.flags & ~VA_FLAGS) != 0
		|| (a.flags & GPU3D_AMDGPU_VM_MTYPE_MASK) > GPU3D_AMDGPU_VM_MTYPE_RW
		|| (prt && a.flags != GPU3D_AMDGPU_VM_PAGE_PRT) || (clr && a.flags != 0)
		|| ((clr || prt) ? a.bo != 0 : a.bo == 0))
		return B_BAD_VALUE;
	status_t st = gpu3d_va_check(a.va, a.op == GPU3D_AMDGPU_VA_UNMAP ? B_PAGE_SIZE : a.size, &va48);
	if (st != B_OK)
		return st;
	acquire_sem(c->bo_lock);
	struct bo_h* bh = a.bo != 0 ? h_get(c->bos, c->nbos, a.bo) : NULL;
	struct bo* b = bh != NULL ? bh->bo : NULL;
	struct gpu3d_vm_ops o = vm_ops(c);
	if (a.bo != 0 && b == NULL)
		st = B_BAD_VALUE;
	else if (a.op == GPU3D_AMDGPU_VA_UNMAP)
		st = gpu3d_vm_unmap(&o, &c->vm, b, va48);
	else if (clr)
		st = gpu3d_vm_clear(&o, &c->vm, va48, a.size);
	else
		st = gpu3d_vm_map(&o, &c->vm, b, b != NULL ? b->size : ~0ull, va48, a.bo_offset, a.size, a.flags,
			a.op == GPU3D_AMDGPU_VA_REPLACE);
	release_sem(c->bo_lock);
	return st;
}

/* the IH handler's (or the poll's) fault: the VMID's owner is marked FAULTED (spec 6.3: its contexts
 * PAGE_FAULT | GUILTY | LOST once contexts exist, step 7); nothing is stopped */
void
gpu3d_vm_fault(uint32 vmid, uint64 addr, uint32 status, bool write, bool iv)
{
	uint32 id = 0;
	if (sLock >= 0) {
		lock();
		struct client* c = vmid >= 1 && vmid <= 15 ? sVmids.owner[vmid] : NULL;
		if (c != NULL) {
			c->fault_addr = addr;
			c->fault_status = status;
			c->fault_vmid = vmid;
			c->fault_write = write;
			atomic_add(&c->faults, 1);
			id = c->id;
		}
		unlock();
	}
	if (atomic_add(&sVmFaults, 1) < 64)
		report("gpu3d: VM fault (%s) VMID %u address 0x%llx %s, GCVM_L2_PROTECTION_FAULT_STATUS 0x%08x"
			" (client %s CID %u, PERMISSION_FAULTS 0x%x MAPPING_ERROR %u WALKER_ERROR %u MORE_FAULTS %u):"
			" %s%u%s\n", iv ? "IV" : "polled status", vmid, (unsigned long long)addr, write ? "write" : "read",
			status, gfx_fault_client(status), (status >> 9) & 0xff, (status >> 4) & 0xf, (status >> 8) & 1,
			(status >> 1) & 7, status & 1, id != 0 ? "gpu3d client " : "no client holds the VMID",
			id, id != 0 ? " marked FAULTED; the engine keeps running" : "");
}

/* ---- kernel jobs (gfx.c) and the dev commands of the box test ---- */
void
gpu3d_kjob_done(void* arg, bool irq)
{
	struct kjob* j = arg;
	lock();
	if (j->sp != NULL) {
		g3_sp_complete(j->sp);
		g3_sp_put(j->sp);
	}
	if (irq)
		sRetIrq++;
	else
		sRetPoll++;
	unlock();
	if (j->bo != NULL)
		bo_put(j->bo);
	free(j);
}

static struct client*
find_client(uint32 id)	/* sLock held */
{
	struct client* c = sClientList;
	while (c != NULL && (atomic_get(&c->init) == 0 || c->id != id))
		c = c->next;
	return c;
}

/* "<client> <handle> <number>" and an optional word */
static bool
parse3(const char* p, uint32* id, int32* h, uint64* v, const char** rest)
{
	char* e;
	*id = (uint32)strtoul(p, &e, 0);
	if (e == p || *e != ' ')
		return false;
	p = e;
	*h = (int32)strtol(p, &e, 0);
	if (e == p || *e != ' ')
		return false;
	p = e;
	*v = strtoull(p, &e, 0);
	if (e == p)
		return false;
	while (*e == ' ')
		e++;
	*rest = e;
	return true;
}

/*
 * gpu3d-vm <client> <dwords> <ib va>: a kernel job running the client's IB (its bytes in a BO it
 * mapped executable) in the client's VM at its VMID, bound and flushed first when needed; waited for
 * (2 s), then a fault of the job is waited for (the IV, 100 ms; else the polled status). The client's
 * bo_lock is held throughout: no VA_OP changes the tables under the job.
 */
static status_t
vm_job(const char* p)
{
	uint32 id;
	int32 dw;
	uint64 va, va48 = 0, seq = 0;
	const char* rest;
	if (!parse3(p, &id, &dw, &va, &rest) || *rest != '\0' || dw <= 0 || dw > 16384 || va % 4 != 0
		|| (va >= GPU3D_VM_HOLE_START && va < GPU3D_VM_HOLE_END))
		return B_BAD_VALUE;
	if (sLock < 0)
		return B_NO_INIT;
	va48 = va & 0x0000ffffffffffffull;
	struct kjob* j = calloc(1, sizeof(*j));
	struct g3_fence* f = NULL;
	lock();
	struct client* c = find_client(id);
	status_t st = c == NULL ? B_BAD_VALUE : j == NULL ? B_NO_MEMORY : B_OK;
	if (st == B_OK) {
		atomic_add(&c->busy, 1);
		f = g3_fence_new(false, false, 0);
		st = f != NULL ? g3_sp_queue(f, 0, &j->sp) : B_NO_MEMORY;
	}
	unlock();
	if (c == NULL || st != B_OK) {
		if (f != NULL) {
			lock();
			g3_fence_put(f);
			unlock();
		}
		if (c != NULL)
			atomic_add(&c->busy, -1);
		free(j);
		return st;
	}
	acquire_sem(c->bo_lock);
	const struct gpu3d_map* m = gpu3d_vm_find(&c->vm, va48);
	/* spec 7.4 item 4: the IB inside one executable mapping (a clean error, not a GPU fault) */
	if (m == NULL || (m->flags & GPU3D_AMDGPU_VM_PAGE_EXECUTABLE) == 0 || m->bo == NULL
		|| va48 + (uint64)dw * 4 > m->va + m->size)
		st = B_BAD_VALUE;
	bool bind = false, flush = false;
	uint32 vmid = 0;
	int32 f0 = atomic_get(&c->faults);
	struct gpu3d_vmjob vj = { 0, 0, va48, (uint32)dw };
	if (st == B_OK) {
		lock();
		vmid = gpu3d_vmid_get(&sVmids, c, c->vm.vmid, &bind);
		c->vm.vmid = vmid;
		unlock();
		flush = bind || c->vm.flushed_seq != c->vm.tlb_seq;
		vj.vmid = vmid;
		vj.pt_base = flush ? gpu3d_pde(c->vm.root) : 0;
		st = gfx_vmjob(&vj, j, &seq);
		if (st == B_OK)
			c->vm.flushed_seq = c->vm.tlb_seq;
		else if (bind) {	/* never programmed: the next job binds again */
			lock();
			gpu3d_vmid_put(&sVmids, c, vmid);
			unlock();
		}
	}
	if (st != B_OK) {	/* no job: the point still signals */
		lock();
		g3_sp_complete(j->sp);
		g3_sp_put(j->sp);
		unlock();
		free(j);
	} else {		/* j is the retire path's now */
		uint64 zero = 0;
		uint32 first;
		st = fence_wait(&f, &zero, 1, 0, (system_time() + 2000000) * 1000, &first);
		for (int i = 0; st == B_OK && i < 100 && atomic_get(&c->faults) == f0; i++) {
			if (i >= 5 && gfx_vm_fault_status() == 0)
				break;	/* no fault pending */
			snooze(1000);
		}
		if (st == B_OK && atomic_get(&c->faults) == f0)
			gfx_vm_fault_poll();
	}
	release_sem(c->bo_lock);
	char fl[96] = "none";
	lock();
	int32 nf = c->faults;
	if (nf != f0)
		snprintf(fl, sizeof(fl), "VMID %u address 0x%llx %s status 0x%08x", c->fault_vmid,
			(unsigned long long)c->fault_addr, c->fault_write ? "write" : "read", c->fault_status);
	g3_fence_put(f);
	unlock();
	report("gpu3d-vm: client %u VMID %u%s PT base 0x%llx, IB 0x%llx %d dwords, seq %llu: %s; fault: %s;"
		" client faults %d, tables %u, mappings %u\n", id, vmid, bind ? " (bound, flushed)" : flush ? " (flushed)"
		: "", (unsigned long long)gpu3d_pde(c->vm.root), (unsigned long long)va48, dw, (unsigned long long)seq,
		st == B_OK ? "retired" : strerror(st), fl, nf, c->vm.tables, c->vm.n);
	atomic_add(&c->busy, -1);
	return st;
}

/*
 * gpu3d                                   the counters (objects alive, heap, retire paths)
 * gpu3d-fence <client> <fence> <point> [nointr]
 *     a kernel job (WRITE_DATA to a scratch dword + RELEASE_MEM64) whose completion signals the
 *     client's fence at point; nointr: INT_SEL 0, so only the 1 ms poll can retire it
 * gpu3d-bo <client> <handle> <value>
 *     a kernel job writing value to the first dword of the client's device BO through its VMID-0 MC
 *     address, waited for (2 s); the line names the MC and VRAM address of the BO
 * gpu3d-vm <client> <dwords> <ib va>       step 6, above
 */
status_t
gpu3d_command(const char* cmd)
{
	if (strcmp(cmd, "gpu3d") == 0) {
		if (sLock < 0)
			return B_NO_INIT;
		lock();
		uint32 bound = 0;
		for (int i = 1; i < 16; i++)
			bound += sVmids.owner[i] != NULL;
		report("gpu3d: clients %d, fence objects alive %d, BOs %d (heap %u of %u pages used, GTT %llu of"
			" %llu bytes), share tokens %u, kernel jobs retired on the EOP IV %u, by the 1 ms poll %u; page"
			" tables %u of %u, VMIDs bound %u, VM faults %d\n",
			atomic_get(&sClients), g3_live, sBos, sHeap.used, sHeap.pages,
			(unsigned long long)sGttUsed, (unsigned long long)sGttCap, sShareN, sRetIrq, sRetPoll,
			sPtHeap.used, sPtHeap.pages, bound, atomic_get(&sVmFaults));
		unlock();
		return B_OK;
	}
	if (strncmp(cmd, "gpu3d-vm ", 9) == 0)
		return vm_job(cmd + 9);
	bool isFence = strncmp(cmd, "gpu3d-fence ", 12) == 0, isBo = strncmp(cmd, "gpu3d-bo ", 9) == 0;
	if (!isFence && !isBo)
		return B_DEV_INVALID_IOCTL;
	uint32 id;
	int32 h;
	uint64 v, seq = 0;
	const char* rest;
	if (!parse3(cmd + (isFence ? 12 : 9), &id, &h, &v, &rest)
		|| (*rest != '\0' && !(isFence && strcmp(rest, "nointr") == 0)))
		return B_BAD_VALUE;
	if (sLock < 0)
		return B_NO_INIT;
	struct kjob* j = calloc(1, sizeof(*j));
	if (j == NULL)
		return B_NO_MEMORY;
	struct g3_fence* f = NULL;
	status_t st;
	lock();
	struct client* c = find_client(id);
	if (isFence) {
		f = c != NULL ? h_get(c->fences, c->nfences, h) : NULL;
		st = f != NULL ? g3_sp_queue(f, v, &j->sp) : B_BAD_VALUE;
		f = NULL;	/* the client's: not ours to drop */
	} else {
		struct bo_h* bh = c != NULL ? h_get(c->bos, c->nbos, h) : NULL;
		st = bh != NULL && bh->bo->domain == GPU3D_DOMAIN_DEVICE ? B_OK : B_BAD_VALUE;
		if (st == B_OK) {
			f = g3_fence_new(false, false, 0);
			st = f != NULL ? g3_sp_queue(f, 0, &j->sp) : B_NO_MEMORY;
		}
		if (st == B_OK) {
			j->bo = bh->bo;
			j->bo->ref++;	/* the job's: the BO outlives a close until the job retired */
		}
	}
	unlock();
	struct bo* b = j->bo;
	uint64 mc = b != NULL ? gHost.fb_mc_base + GPU3D_HEAP_OFFSET + (uint64)b->first * B_PAGE_SIZE : 0;
	uint64 size = b != NULL ? b->size : 0;
	if (st == B_OK)
		st = gfx_kjob(mc, (uint32)v, isBo || *rest == '\0', j, &seq);
	if (st != B_OK && j->sp != NULL) {	/* no job: the point still signals (a failed job does) */
		lock();
		g3_sp_complete(j->sp);
		g3_sp_put(j->sp);
		unlock();
		if (b != NULL)
			bo_put(b);
	}
	if (st != B_OK)
		free(j);
	if (isFence) {
		report("gpu3d-fence: client %u fence %d point %llu: kernel job seq %llu%s: %s\n", id, h,
			(unsigned long long)v, (unsigned long long)seq, *rest != '\0' ? " (INT_SEL 0)" : "",
			st == B_OK ? "emitted" : strerror(st));
		return st;
	}
	if (st == B_OK) {	/* j is the retire path's now */
		uint64 zero = 0;
		uint32 first;
		st = fence_wait(&f, &zero, 1, 0, (system_time() + 2000000) * 1000, &first);
	}
	report("gpu3d-bo: client %u handle %d: WRITE_DATA 0x%08x at MC 0x%llx (VRAM 0x%llx, %llu bytes),"
		" seq %llu: %s\n", id, h, (uint32)v, (unsigned long long)mc,
		(unsigned long long)(mc - gHost.fb_mc_base), (unsigned long long)size, (unsigned long long)seq,
		st == B_OK ? "retired" : strerror(st));
	if (f != NULL) {
		lock();
		g3_fence_put(f);
		unlock();
	}
	return st;
}

/* ---- the device hooks ---- */
static status_t
g3_open(const char* name, uint32 flags, void** cookie)
{
	if (atomic_add(&sClients, 1) >= GPU3D_MAX_CLIENTS) {
		atomic_add(&sClients, -1);
		return B_NO_MEMORY;
	}
	struct client* c = calloc(1, sizeof(*c));
	if (c != NULL && (c->bo_lock = create_sem(1, "gpu3d client")) < 0) {
		free(c);
		c = NULL;
	}
	if (c == NULL) {
		atomic_add(&sClients, -1);
		return B_NO_MEMORY;
	}
	c->vm.max = MAX_MAPS;
	lock();
	c->next = sClientList;
	sClientList = c;
	unlock();
	*cookie = c;
	return B_OK;
}

static status_t
g3_close(void* cookie)
{
	return B_OK;	/* another thread of the team may still use the file (spec 3.3) */
}

/* the last reference: no ioctl of this file runs any more */
static status_t
g3_free(void* cookie)
{
	struct client* c = cookie;
	lock();
	struct client** p = &sClientList;
	while (*p != c)
		p = &(*p)->next;
	*p = c->next;
	for (uint32 i = 0; i < c->nfences; i++)
		if (c->fences[i] != NULL)
			g3_fence_put(c->fences[i]);
	unlock();
	while (atomic_get(&c->busy) != 0)	/* a gpu3d-vm found it before it left the list */
		snooze(1000);
	lock();
	gpu3d_vmid_put(&sVmids, c, c->vm.vmid);	/* after the last job bound it; a later IV names no one */
	unlock();
	struct gpu3d_vm_ops o = vm_ops(c);
	gpu3d_vm_fini(&o, &c->vm);	/* the mappings' BO references, the tables */
	for (uint32 i = 0; i < c->nbos; i++)
		if (c->bos[i] != NULL)
			handle_close(c, (int32)i + 1);
	free(c->fences);
	free(c->bos);
	delete_sem(c->bo_lock);
	free(c);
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
	i.features = FEATURES;
	/* no engine, SUBMIT or job limit is offered to clients yet (step 7); the VA range (step 6) is the
	 * canonical [AMDGPU_VA_RESERVED_BOTTOM, 2^48 - AMDGPU_VA_RESERVED_TOP), hole included */
	i.va_start = GPU3D_VM_BOTTOM;
	i.va_end = 0xffff000000000000ull | (GPU3D_VM_TOP - 1);
	i.domain_mask = GPU3D_DOMAIN_SYSTEM | GPU3D_DOMAIN_DEVICE;
	i.domain_size[0] = sGttCap;
	i.domain_size[1] = sHeapBytes;
	i.max_sync_points = MAX_POINTS;
	i.pci_vendor = gHost.pci.vendor_id;
	i.pci_device = gHost.pci.device_id;
	i.pci_revision = gHost.pci.revision;
	i.pci_location = (uint32)gHost.pci.bus << 16 | (uint32)gHost.pci.device << 8 | gHost.pci.function;
	return COUT(i);
}

static status_t
client_init(struct client* c, void* arg, size_t len)
{
	struct gpu3d_client_init ci;
	CIN(ci);
	/* a client newer than this kernel is refused, an older one accepted (version 0 does not exist) */
	if (ci.flags != 0 || ci.reserved[0] != 0 || ci.reserved[1] != 0 || ci.api_version == 0
		|| ci.api_version > GPU3D_API_VERSION)
		return B_BAD_VALUE;
	if (atomic_test_and_set(&c->init, 1, 0) != 0)
		return B_NOT_ALLOWED;
	c->id = (uint32)atomic_add(&sNextId, 1) + 1;	/* shortcut: wraps after 2^32 inits per boot */
	c->features = ci.features_requested & FEATURES;
	ci.features_granted = c->features;
	ci.kernel_api_version = GPU3D_API_VERSION;
	ci.client_id = c->id;
	if (COUT(ci) != B_OK) {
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
	if ((op <= GPU3D_CLIENT_INIT || op > GPU3D_SUBMIT)
		&& (op < GPU3D_AMDGPU_INFO || op > GPU3D_AMDGPU_BO_METADATA))
		return B_DEV_INVALID_IOCTL;
	if (atomic_get(&c->init) == 0)
		return B_NO_INIT;
	switch (op) {
		case GPU3D_BO_CREATE:		return bo_create(c, arg, len);
		case GPU3D_BO_CLOSE:		return bo_close(c, arg, len);
		case GPU3D_BO_MAP:		return bo_map_ioctl(c, arg, len);
		case GPU3D_BO_UNMAP:		return bo_unmap(c, arg, len);
		case GPU3D_BO_IMPORT_AREA:	return bo_import_area(c, arg, len);
		case GPU3D_BO_EXPORT:		return bo_export(c, arg, len);
		case GPU3D_BO_IMPORT:		return bo_import(c, arg, len);
		case GPU3D_BO_QUERY:		return bo_query(c, arg, len);
		case GPU3D_BO_CPU_ACCESS:	return bo_cpu_access(c, arg, len);
		case GPU3D_FENCE_CREATE:	return fence_create(c, arg, len);
		case GPU3D_FENCE_DESTROY:	return fence_destroy(c, arg, len);
		case GPU3D_FENCE_SIGNAL:	return fence_signal(c, arg, len);
		case GPU3D_FENCE_WAIT:		return fence_wait_ioctl(c, arg, len);
		case GPU3D_FENCE_QUERY:		return fence_query(c, arg, len);
		case GPU3D_FENCE_RESET:		return fence_reset(c, arg, len);
		case GPU3D_FENCE_TRANSFER:	return fence_transfer(c, arg, len);
		case GPU3D_FENCE_EXPORT:	return fence_export(c, arg, len);
		case GPU3D_FENCE_IMPORT:	return fence_import(c, arg, len);
		case GPU3D_AMDGPU_VA_OP:	return va_op(c, arg, len);
	}
	return B_UNSUPPORTED;	/* contexts, BO_WAIT_IDLE, SUBMIT, the amdgpu ops: steps 6-8 */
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
