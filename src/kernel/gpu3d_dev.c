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
 * gpu3d-vm). Mappings hold a BO reference each (spec 6.2: a mapped BO is never released).
 * Step 7: GPU3D_SUBMIT on engine GFX ring 0 (spec 3.3 "Submit", 6.4, 7.4): the validator in
 * gpu3d_submit.c, a job per SUBMIT on the client's in-order queue, one scheduler thread for the ring
 * (round robin over the clients whose queue head has every wait point signalled), the job frame of
 * gpu3d_gfx_vmjob in the client's VM, completion on the EOP IV (gpu3d_kjob_done): user fence, signal
 * points, queue timeline. A job holds a reference on each listed BO and on the user-fence BO, and
 * keeps its client (VM, page tables, VMID) alive: a client freed with emitted jobs becomes a zombie,
 * torn down when they retired; a BO that leaves the VM (VA_OP, teardown) while the client has jobs in
 * flight is released only after those jobs (deferred puts). A job unfinished 2 s after it became the
 * oldest hangs: recovered from step 9 on (below). A VM fault marks the VMID's client
 * LOST|GUILTY|PAGE_FAULT.
 * Step 8: contexts (spec 3.2-3.3): up to MAX_CONTEXTS per client, handle 0 the default one made by
 * CLIENT_INIT; each has its own in-order queue (two contexts of a client may wait on each other), its
 * queue timeline (CONTEXT_GET_FENCE) and its GPU3D_CTX_* state (CONTEXT_QUERY_STATE); a destroyed
 * context's queued jobs still run, its slot is reused once they finished. The priority is recorded,
 * not used by the scheduler. BO_WAIT_IDLE waits until no unfinished job lists the BO (bos or user
 * fence; a VM_ALWAYS_VALID BO: until the caller has no unfinished job). The scheduler counts the
 * emissions the ring refused for space or for its 64 pending kernel jobs (dev command gpu3d).
 * Step 9 (spec 6.4 "Hang and recovery", D8): the timeout no longer quarantines for good. The hung job's
 * context is LOST|GUILTY, every other context with an emitted job LOST|INNOCENT, each RESET with
 * reset_count + 1; the queued jobs of lost contexts are cancelled, the others stay queued; then L1
 * (gfx.c gfx_reset: CP/GFX soft reset, gfx ring 0 brought up again as S7 did): every emitted job ends
 * without its user fence (its points signal), stuck VMIDs and every binding are released, zombies are torn
 * down, the queued jobs run. If L1 fails, L3: 3D is DEAD (SUBMIT B_NOT_ALLOWED until reboot, GET_INFO still
 * works, the display is not touched) and the quarantine stays. GPU3D_AMDGPU_INFO answers GPUVM_FAULT from
 * the client's latched fault.
 * Step 11: GPU3D_AMDGPU_INFO answers the queries of spec 4.3 (gpu3d_info.c).
 * Step 10: engine DMA ring 0 (SDMA0 queue 0) in the same model: per ring (struct eng) an emitted list,
 * timer, hang state and L1 (gfx.c sdma_reset: SDMA0 soft reset and S8 again; it fails into a DMA-only DEAD);
 * per (context, engine) a queue and a queue timeline. Engines are ordered only by wait points. One VMID per
 * client serves both rings (vm_prep: no ring re-binds a VMID the other ring is using, each ring writes the PT
 * base itself after a bind and flushes for itself). The scheduler sleeps until a wake when no ring can take a
 * job (sched_wake coalesces wakes).
 * Step 13 C2-C4 (docs/3D-STEP13-PLAN.md; D17-D22): engine COMPUTE ring 0 (gfx.c's compute ring, MEC ME1 pipe 0
 * queue 0) as a third ring in the same model, only with the setting gpu3d_user_compute (default false until the C5
 * hostile suite, D19): engine_mask, SUBMIT, CONTEXT_GET_FENCE and AMDGPU_INFO offer it then. vm_prep keeps every
 * other ring's VMIDs. Its hang is recovered by the whole-CP L1 (gfx_reset, D20): a hang on gfx ring 0 or on the
 * compute ring loses the emitted jobs of both (contexts GUILTY / INNOCENT as for one ring), and the reset loads the
 * compute HQD again; if only the compute ring fails to come back, engine COMPUTE is dead, gfx goes on.
 * 0.3.0-23: a compute HQD stopped by a faulting write (CP_HQD_ERROR, its job retired) is found before the next compute
 * emission and recovered by the same L1 at once, the context of the job it stopped in or after GUILTY (cmp_stopped,
 * hang_check); the gfx ring does not stop on such a fault (haiku780: cmp-hostile-gfx 9, 10). A CP reset while SDMA0
 * has a job in flight resets SDMA0 first and loses its emitted jobs too (sDmaInCp).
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
#include "gpu3d_submit.h"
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
#define MAX_POINTS		256	/* handles per FENCE_* call (gpu3d_info.max_sync_points) */
#define BO_FLAGS	(GPU3D_BO_NO_CPU_ACCESS | GPU3D_BO_CPU_WC | GPU3D_BO_CPU_MAP | GPU3D_BO_SHAREABLE \
	| GPU3D_AMDGPU_BO_VM_ALWAYS_VALID | GPU3D_AMDGPU_BO_EXPLICIT_SYNC | GPU3D_AMDGPU_BO_COHERENT \
	| GPU3D_AMDGPU_BO_DISCARDABLE)
#define FEATURES	(GPU3D_FEAT_BO_SHARE | GPU3D_FEAT_BO_IMPORT_AREA | GPU3D_FEAT_FENCE_SHARE \
	| GPU3D_FEAT_CPU_COHERENT | GPU3D_FEAT_CLIENT_VM | GPU3D_FEAT_USER_FENCE | GPU3D_FEAT_MULTI_CONTEXT)
#define MAX_CONTEXTS	16	/* per client, the default one included (spec 7.3 caps) */
#define PT_POOL_PAGES	2048	/* 8 MiB of page tables at the start of the 3D heap */
/* tables per team, over all its opens (a hostile process cannot take the pool alone; a forked child's use of an
 * inherited file counts for the opener). shortcut: several teams together still can; a cap per user or a reserve per
 * client when untrusted users share a machine */
#define PT_TEAM_MAX	512
#define MAX_MAPS	4096	/* mapping pieces per client */
#define MAX_JOBS	64	/* unfinished jobs per client (gpu3d_info.max_jobs_in_flight) */
#define MAX_QUEUED	256	/* jobs queued, not yet emitted, per ring (all clients) */
#define JOB_TIMEOUT	2000000	/* us after a job became the oldest unfinished one (Linux's default, L7) */
/* step 13 D19: a client's compute IB shadow (g3s_scan's copies, run by the MEC): kernel pages its VM maps read/exec
 * in the reserved top, after the restore page's 64 KiB (AMDGPU_VA_RESERVED_TOP's seq64/CSA part, unused here) */
#define SH_PAGES	256
#define SH_VA		(GPU3D_RESTORE_VA + 0x10000)
_Static_assert(G3_CLIENT_POINTS >= MAX_JOBS * (G3S_MAX_POINTS + 1) + 2 * G3_SLOTS, "gpu3d_fence.h's bound");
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
	int32 jobs;		/* unfinished jobs listing it (bos or user fence; sLock): BO_WAIT_IDLE */
	struct g3_charge* charges;	/* the clients holding it, for their caps (sLock) */
};

struct bo_h {			/* a BO handle and its CPU mapping (area -1: none) */
	struct bo* bo;
	team_id team;
	area_id area;
	uint64 addr;
	uint32 access;		/* BO_CPU_ACCESS nesting */
};

struct job;
struct dput {			/* a BO reference the VM dropped while jobs of the client were unfinished */
	struct dput* next;
	struct bo* bo;
	uint64 tag;		/* released when every job numbered <= tag finished */
};

enum { E_GFX, E_DMA, E_CMP, E_N };	/* the rings: GPU3D_ENGINE_GFX, _DMA, _COMPUTE (step 13) ring 0 */

struct g3ctx {			/* a context (sLock) */
	bool live;		/* created and not destroyed */
	uint32 prio;
	uint32 flags;		/* GPU3D_CTX_*; QUERY_STATE clears all but LOST */
	uint32 reset_count;	/* engine resets seen (none before step 9's recovery) */
	uint64 fault_addr;
	struct job *qhead[E_N], *qtail[E_N];	/* per engine: queued, not yet emitted, in order */
	uint32 njobs;		/* unfinished jobs of it: a destroyed slot is reused only at 0 */
	struct g3_fence* qf[E_N];	/* per engine: the queue timeline (one reference; made on first use) */
	int32 qh[E_N];		/* the client's handle on it */
};

struct client {
	struct client* next;	/* sClientList, or sZombies / sReap once freed with emitted jobs */
	int32 init;		/* 1 once CLIENT_INIT succeeded (atomic test-and-set: exactly once) */
	uint32 id;
	uint64 features;
	team_id team;		/* that opened it: its page tables' owner */
	struct g3_acct* acct;	/* its sync points (sLock) */
	sem_id bo_lock;
	void** bos;		/* struct bo_h*, index = handle - 1 */
	uint32 nbos;
	void** fences;		/* struct g3_fence* (one reference each) */
	uint32 nfences;
	struct g3_slots bos_s, fences_s;	/* their used slots, G3_SLOTS (4096) handles each */
	uint64 dev_bytes, sys_bytes;	/* the BOs it keeps alive (handles, mappings, jobs), for the caps */
	int32 busy;		/* dev commands using it (the free hook waits for 0) */
	struct gpu3d_vm vm;	/* bo_lock */
	int32 faults;		/* VM faults of its VMID; the last one below (sLock) */
	uint64 fault_addr;
	uint32 fault_status, fault_vmid;
	bool fault_write;
	/* step 7 (sLock) */
	struct g3ctx cx[MAX_CONTEXTS];	/* step 8; [0] the default context */
	uint32 njobs;		/* unfinished: queued + emitted (MAX_JOBS) */
	uint64 jnum;		/* the last job number given */
	struct dput* dputs;
	bool dying, zombie;
	bool restore;		/* the VMID-restore page is mapped in its VM (bo_lock) */
	struct bo* shadow;	/* step 13 D19: its compute IB shadow at SH_VA (bo_lock), NULL: none yet */
	uint64 sh_used[SH_PAGES / 64];	/* its pages held by jobs (sLock) */
	uint32 refusals;	/* compute SUBMITs refused by g3s_scan (the first 16 are logged) */
	uint64 flushed[E_N];	/* step 10: per engine, the vm.tlb_seq that ring last flushed at (sEmitLock) */
};

struct share {
	uint64 id;
	bool fence;
	void* obj;
};

struct kjob {			/* a kernel job's completion: an sp to complete, a BO to release, or a SUBMIT job */
	struct g3_sp* sp;
	struct bo* bo;
	struct job* job;
};

struct job {			/* one SUBMIT (sLock) */
	struct kjob k;		/* the retire path's argument (k.job == this) */
	struct job* next;	/* the context's queue, then its engine's emitted list */
	struct client* c;
	int e;			/* step 10: E_GFX or E_DMA; step 13: E_CMP */
	struct g3ctx* x;	/* its context, in c */
	uint64 num;		/* the client's job number */
	uint64 seq;		/* the ring's, once emitted */
	uint64 point;		/* on the client's queue timeline */
	uint32 vmid;		/* emitted with (0: no IB) */
	bool emitted;
	bool emitting, early;	/* the scheduler is between kick and bookkeeping; it retired meanwhile */
	bool lost;		/* step 9: on the ring at a reset: ends without its user fence */
	int32 pending;		/* wait points not yet signalled */
	uint32 nib;
	uint64 ib_va[G3S_MAX_IBS];
	uint32 ib_dw[G3S_MAX_IBS];
	struct g3s_blob* blob;	/* step 13 D19: compute: the checked, flattened copy of its IBs, run from c->shadow */
	int32 sh_first;		/* its first shadow page, -1: none (sLock) */
	struct bo* uf_bo;	/* a reference */
	uint64 uf_off;
	struct g3_sp* qsp;	/* the queue timeline's point */
	uint32 nbo, nsig, nwait;
	struct bo** bo;		/* references */
	struct g3_sp** sig;
	struct g3_node* wn;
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
static int32 sPtTeam[PT_POOL_PAGES];	/* each used table's team (g3_pool_get) */
static area_id sPtArea = -1;
static uint8* sPt;
static uint64 sPtPa;
static struct gpu3d_vmids sVmids;
static int32 sVmFaults;
/* step 7: the scheduler of gfx ring 0; step 10: and of SDMA0 queue 0 (sLock) */
static thread_id sSched = -1;
static sem_id sSchedSem = -1, sSpaceSem = -1, sEmitLock = -1;
static int32 sStop;
static int32 sWake;			/* sSchedSem released, the scheduler not yet past its next scan */
static const char* const kEngName[E_N] = { "gfx ring 0", "SDMA0 queue 0", "compute ring" };
struct eng {
	struct job *emit, *tail;	/* emitted, unretired SUBMIT jobs in ring order */
	bigtime_t oldest;		/* when emit's head became the oldest */
	uint32 queued, emitted;
	bool hung;			/* a job timed out: no emission until the reset (or for good: dead) */
	bool dead;			/* L3: the reset failed; SUBMIT is B_NOT_ALLOWED until reboot (gfx: every engine) */
	uint64 hung_seq;
	uint32 rr;			/* the client served last (round robin) */
	uint32 timeouts, resets, reset_fails;
	uint32 ring_full, kjob_busy;	/* step 8: emissions refused for ring space, for the kernel-job slots */
	uint32 stuck;			/* the VMIDs of its jobs that were on the ring at the hang */
	uint32 gen[16];			/* sVmGen[v] when this ring last wrote VMID v's PT base (vm_prep) */
	uint32 ret_irq, ret_poll;	/* step 13 C3: its SUBMIT jobs retired on the IV / by the 1 ms poll */
};
static struct eng sEng[E_N];
/* 0.3.0-23: a user compute IB's faulting write (RELEASE_MEM to an unmapped VA or an FB MC address) retires its job
 * but leaves the HQD stopped (CP_HQD_ERROR 0x80000, TC_UTCL1_ERROR): the next compute job would hang and take the
 * blame. CP_HQD_ERROR is read again once compute SUBMIT jobs retired (sCmpRet; the last one's client and context) or
 * a VM fault came since the last read, before the next compute emission; an error is an L1 that blames the unfinished
 * head job when it holds the last faulting VMID (sFaultVmid, sLock; a COPY_DATA / DMA_DATA fault stops the HQD inside
 * its job), else the last retired one (hang_check). sCmpSeen, sCmpErr: the scheduler's, under sEmitLock */
static int32 sCmpRet, sCmpSeen;
static uint32 sCmpLastId, sCmpLastCx, sCmpErr, sFaultVmid;
static uint32 sVmGen[16];		/* bumped at every bind of VMID v */
static struct client *sZombies, *sReap;
static uint32 sJobsDone, sJobsCancelled;
static sem_id sIdleSem = -1;		/* BO_WAIT_IDLE sleepers, woken by every job_end */
static int32 sIdleWaiters;
static struct dput* sPuts;		/* released BO references waiting for bo_put outside sLock */
static struct bo* sRestore;		/* the kernel page holding gpu3d_vmid_restore_ib (never freed) */
static status_t bo_alloc(uint64 size, uint64 align, uint32 domain, uint32 flags, struct bo** out);
static int32 sched_thread(void* unused);

/* the scheduler runs again (once, however many wakes come before its next scan: step 10, the CPU it burned
 * when every SUBMIT, wait point and retire added a count it then took one loop each) */
static void
sched_wake(void)
{
	if (atomic_test_and_set(&sWake, 1, 0) == 0)
		release_sem_etc(sSchedSem, 1, B_DO_NOT_RESCHEDULE);
}

/* the ring of a SUBMIT engine (GFX, DMA or COMPUTE, as g3s_copy accepts) */
static int
eng_of(uint32 engine)
{
	return engine == GPU3D_ENGINE_DMA ? E_DMA : engine == GPU3D_ENGINE_COMPUTE ? E_CMP : E_GFX;
}

/* sLock: SUBMIT on ring e is refused for good (B_NOT_ALLOWED): its reset failed, or the gfx one (3D dead) */
static bool
eng_dead(int e)
{
	return sEng[E_GFX].dead || sEng[e].dead;
}

/* engine e is not offered (B_UNSUPPORTED): DMA with gpu3d_user_dma false; COMPUTE with gpu3d_user_compute false
 * or its ring never came up (a ring that died at an L1 is dead instead: eng_dead) */
static bool
eng_off(int e)
{
	return (e == E_DMA && !gHost.user_dma)
		|| (e == E_CMP && (!gHost.user_compute || (!cmp_live() && !sEng[E_CMP].dead)));
}

/* ring e has passed seq */
static bool
eng_seq_done(int e, uint64 seq)
{
	return e == E_DMA ? sdma_seq_done(seq) : e == E_CMP ? cmp_seq_done(seq) : gfx_seq_done(seq);
}

/* sLock: the VMIDs stuck behind a hung job of any ring */
static uint32
stuck_all(void)
{
	uint32 v = 0;
	for (int e = 0; e < E_N; e++)
		v |= sEng[e].stuck;
	return v;
}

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

/* ---- handle tables: the lowest free slot (s), growing by doubling up to G3_SLOTS (sLock) */
static int32
h_add(void*** t, uint32* n, struct g3_slots* s, void* v)
{
	int32 i = g3_slot_get(s);
	if (i < 0)
		return 0;
	if ((uint32)i == *n) {	/* every slot below n is used */
		uint32 m = *n == 0 ? 16 : *n * 2;
		void** g = realloc(*t, m * sizeof(void*));
		if (g == NULL) {
			g3_slot_put(s, (uint32)i);
			return 0;
		}
		memset(g + *n, 0, (m - *n) * sizeof(void*));
		*t = g;
		*n = m;
	}
	(*t)[i] = v;
	return i + 1;
}

/* a live handle h of the table goes */
static void
h_del(void** t, struct g3_slots* s, int32 h)
{
	t[h - 1] = NULL;
	g3_slot_put(s, (uint32)h - 1);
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
	struct bo* rb = NULL;	/* step 7: the VMID-restore IB page */
	if (bo_alloc(B_PAGE_SIZE, 0, GPU3D_DOMAIN_DEVICE, GPU3D_BO_NO_CPU_ACCESS, &rb) == B_OK) {
		uint32 ib[GPU3D_RESTORE_DW];
		gpu3d_vmid_restore_ib(ib);
		memcpy(rb->kaddr, ib, sizeof(ib));
		__asm__ __volatile__("sfence" ::: "memory");
		sRestore = rb;
	}
	sSchedSem = create_sem(0, "gpu3d scheduler");
	sSpaceSem = create_sem(0, "gpu3d job slots");
	sEmitLock = create_sem(1, "gpu3d emit");
	sIdleSem = create_sem(0, "gpu3d bo idle");
	sSched = sRestore != NULL && sSchedSem >= 0 && sSpaceSem >= 0 && sEmitLock >= 0 && sIdleSem >= 0
		? spawn_kernel_thread(sched_thread, "gpu3d gfx scheduler", B_NORMAL_PRIORITY, NULL) : -1;
	if (sSched < 0 || resume_thread(sSched) != B_OK) {
		report("gpu3d: no scheduler thread; node not published\n");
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
	if (sSched >= 0) {	/* unfinished jobs and zombies are left as they are (a leak at unload) */
		status_t r;
		atomic_set(&sStop, 1);
		release_sem(sSchedSem);
		wait_for_thread(sSched, &r);
		sSched = -1;
	}
	if (sSchedSem >= 0)
		delete_sem(sSchedSem);
	if (sSpaceSem >= 0)
		delete_sem(sSpaceSem);
	if (sEmitLock >= 0)
		delete_sem(sEmitLock);
	if (sIdleSem >= 0)
		delete_sem(sIdleSem);
	sSchedSem = sSpaceSem = sEmitLock = sIdleSem = -1;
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

/* an absolute ns time of a request in us, rounded up (ns + 999 would overflow near INT64_MAX) */
static bigtime_t
abs_us(int64 ns)
{
	return ns == INT64_MAX ? B_INFINITE_TIMEOUT : ns <= 0 ? 0 : ns / 1000 + (ns % 1000 != 0);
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
	bigtime_t abs = abs_us(abs_ns);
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

/* the reply with f's new handle h could not be copied out: h goes, unless another thread of the client guessed it and
 * destroyed the fence meanwhile (h may be another one's by now) */
static void
fence_undo(struct client* c, int32 h, struct g3_fence* f)
{
	lock();
	if (h_get(c->fences, c->nfences, h) == f) {
		h_del(c->fences, &c->fences_s, h);
		g3_fence_put(f);
	}
	unlock();
}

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
	a.handle = f != NULL ? h_add(&c->fences, &c->nfences, &c->fences_s, f) : 0;
	if (a.handle == 0 && f != NULL)
		g3_fence_put(f);
	unlock();
	if (a.handle == 0)
		return B_NO_MEMORY;
	status_t st = COUT(a);
	if (st != B_OK)
		fence_undo(c, a.handle, f);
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
		h_del(c->fences, &c->fences_s, a.handle);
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
	if (st == B_OK)	/* all or nothing; without points every one is 0: refused for a timeline */
		st = g3_signal_all(c->acct, t->f, t->p, a.count);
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
	status_t st = d == NULL || s == NULL ? B_BAD_VALUE : g3_transfer(c->acct, d, a.dst_point, s,
		a.src_point);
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
	a.handle = f != NULL ? h_add(&c->fences, &c->nfences, &c->fences_s, f) : 0;
	if (a.handle != 0)
		g3_fence_get(f);
	unlock();
	if (f == NULL)
		return B_NAME_NOT_FOUND;
	if (a.handle == 0)
		return B_NO_MEMORY;
	status_t st = COUT(a);
	if (st != B_OK)
		fence_undo(c, a.handle, f);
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
		bool ok = g3_fits(sGttUsed, size, sGttCap);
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

/* sLock: c keeps one more reference on b (a handle, a VM mapping, an unfinished job, a deferred release):
 * the per-client caps of spec 6.1 (50% of the heap, 25% of RAM) count every BO a client keeps alive, not
 * only its handles (K2: a mapping or a job outlives BO_CLOSE). cap: a first reference over the cap is
 * refused. shortcut: a non-cap reference that finds no memory for its note goes uncounted (and its put
 * is then early); every such reference comes with a handle that already holds a note */
static bool
charge_get(struct client* c, struct bo* b, bool cap)
{
	bool dev = b->domain == GPU3D_DOMAIN_DEVICE;
	return b == sRestore || g3_charge_get(&b->charges, c, b->size, dev ? &c->dev_bytes : &c->sys_bytes,
		!cap ? UINT64_MAX : dev ? sHeapBytes / 2 : sRamBytes / 4);
}

static void
charge_put(struct client* c, struct bo* b)
{
	g3_charge_put(&b->charges, c, b->size, b->domain == GPU3D_DOMAIN_DEVICE ? &c->dev_bytes : &c->sys_bytes);
}

/* a new handle on b for c (sLock held), within c's caps; 0: a cap or no memory */
static int32
handle_add(struct client* c, struct bo* b)
{
	if (!charge_get(c, b, true))
		return 0;
	struct bo_h* bh = calloc(1, sizeof(*bh));
	int32 h = bh != NULL ? h_add(&c->bos, &c->nbos, &c->bos_s, bh) : 0;
	if (h == 0) {
		free(bh);
		charge_put(c, b);
		return 0;
	}
	bh->bo = b;
	bh->area = -1;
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
		h_del(c->bos, &c->bos_s, h);
		charge_put(c, bh->bo);	/* a mapping or a job of c may keep the charge */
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
	if ((a.domains & GPU3D_DOMAIN_DEVICE) != 0 && g3_fits(c->dev_bytes, size, sHeapBytes / 2))
		st = bo_alloc(size, a.alignment, GPU3D_DOMAIN_DEVICE, a.flags, &b);
	if (b == NULL && (a.domains & GPU3D_DOMAIN_SYSTEM) != 0 && g3_fits(c->sys_bytes, size, sRamBytes / 4))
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
	status_t st = b == NULL || !g3_fits(c->sys_bytes, size, sRamBytes / 4) ? B_NO_MEMORY : B_OK;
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
	lock();
	int64 i = g3_pool_get(&sPtHeap, sPtTeam, c->team, PT_TEAM_MAX);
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
	g3_pool_put(&sPtHeap, sPtTeam, (uint32)((pa - sPtPa) / B_PAGE_SIZE));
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

/* the number of the client's oldest unfinished job, UINT64_MAX: none (sLock). A context's queue is in number order; a
 * ring's emitted list is not: a job of another context, waiting on a fence, is overtaken by later ones */
static uint64
oldest(struct client* c)
{
	uint64 o = UINT64_MAX;
	for (int e = 0; e < E_N; e++) {
		for (struct job* j = sEng[e].emit; j != NULL; j = j->next)
			if (j->c == c && j->num < o)
				o = j->num;
		for (uint32 i = 0; i < MAX_CONTEXTS; i++)
			if (c->cx[i].qhead[e] != NULL && c->cx[i].qhead[e]->num < o)
				o = c->cx[i].qhead[e]->num;
	}
	return o;
}

/* a mapping's BO reference; one the VM drops while the client has unfinished jobs is kept until they
 * finished (spec 6.2 "release is deferred": a job may still reach the BO through its old mapping or a
 * stale TLB entry); without memory for the note the reference is kept for good (never freed early) */
static void
pt_bo_ref(void* ctx, void* bo, int d)
{
	struct client* c = ctx;
	struct bo* b = bo;
	lock();
	if (d > 0) {
		b->ref++;
		charge_get(c, b, false);
		unlock();
		return;
	}
	bool defer = oldest(c) != UINT64_MAX;
	struct dput* p = defer ? malloc(sizeof(*p)) : NULL;
	if (p != NULL) {
		*p = (struct dput){ c->dputs, b, c->jnum };
		c->dputs = p;
	}
	if (!defer)	/* deferred: c stays charged until the release (for good without the note) */
		charge_put(c, b);
	unlock();
	if (!defer)
		bo_put(b);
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
		sFaultVmid = vmid;
		if (c != NULL) {
			for (uint32 i = 0; i < MAX_CONTEXTS; i++) {	/* spec 6.3: one VM, every context of it */
				c->cx[i].flags |= GPU3D_CTX_LOST | GPU3D_CTX_GUILTY | GPU3D_CTX_PAGE_FAULT;
				c->cx[i].fault_addr = addr;
			}
			if (status != 0) {	/* as amdgpu_vm_update_fault_cache: a repeat IV of a cleared status keeps it */
				c->fault_addr = addr;
				c->fault_status = status;
				c->fault_vmid = vmid;
				c->fault_write = write;
			}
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
			id, id != 0 ? " marked FAULTED (context LOST); the engine keeps running" : "");
}

/* ---- step 7: SUBMIT, the job queue and the scheduler of gfx ring 0 ---- */

/* the BO references released by finished jobs, bo_put outside sLock */
static void
drain(void)
{
	lock();
	struct dput* d = sPuts;
	sPuts = NULL;
	unlock();
	while (d != NULL) {
		struct dput* n = d->next;
		bo_put(d->bo);
		free(d);
		d = n;
	}
}

/* sLock: the deferred references every job up to their tag has finished */
static void
release_dputs(struct client* c)
{
	uint64 o = oldest(c);
	for (struct dput** p = &c->dputs; *p != NULL; ) {
		struct dput* d = *p;
		if (d->tag < o) {
			charge_put(c, d->bo);
			*p = d->next;
			d->next = sPuts;
			sPuts = d;
		} else
			p = &d->next;
	}
}

/* sLock: the pages of c's IB shadow for job j's blob (first fit), false: none free now (jobs on the ring hold them) */
static bool
sh_get(struct client* c, struct job* j)
{
	uint32 n = (j->blob->ndw * 4 + B_PAGE_SIZE - 1) / B_PAGE_SIZE;
	for (uint32 a = 0, run = 0; a < SH_PAGES; a++) {
		run = (c->sh_used[a / 64] >> (a % 64) & 1) != 0 ? 0 : run + 1;
		if (run == n) {
			for (uint32 i = a + 1 - n; i <= a; i++)
				c->sh_used[i / 64] |= 1ull << (i % 64);
			j->sh_first = (int32)(a + 1 - n);
			return true;
		}
	}
	return false;
}

/* sLock */
static void
sh_put(struct client* c, struct job* j)
{
	uint32 n = j->blob != NULL ? (j->blob->ndw * 4 + B_PAGE_SIZE - 1) / B_PAGE_SIZE : 0;
	for (uint32 i = 0; j->sh_first >= 0 && i < n; i++)
		c->sh_used[(j->sh_first + i) / 64] &= ~(1ull << ((j->sh_first + i) % 64));
	j->sh_first = -1;
}

/*
 * sLock: the job leaves its list and finishes. ran: retired by the GPU (the user fence is written
 * first, spec 4.1 / D6), else cancelled (it never ran). Either way its points signal (spec 3.3: a
 * cancelled job still signals, with the context marked lost by the caller). The references it holds
 * are dropped by job_free, outside sLock.
 */
static void
job_end(struct job* j, bool ran)
{
	struct client* c = j->c;
	struct eng* g = &sEng[j->e];
	if (ran && j->uf_bo != NULL) {
		*(volatile uint64*)(j->uf_bo->kaddr + j->uf_off) = j->point;
		__asm__ __volatile__("sfence" ::: "memory");	/* a device BO's kernel view is WC */
	}
	for (uint32 i = 0; i < j->nwait; i++)
		if (j->wn[i].f != NULL)
			g3_node_del(&j->wn[i]);
	for (uint32 i = 0; i < j->nsig; i++) {
		g3_sp_complete(j->sig[i]);
		g3_sp_put(j->sig[i]);
	}
	g3_sp_complete(j->qsp);
	g3_sp_put(j->qsp);
	if (j->emitted) {
		struct job *prev = NULL, **p = &g->emit;
		while (*p != j) {
			prev = *p;
			p = &(*p)->next;
		}
		*p = j->next;
		if (g->tail == j)
			g->tail = prev;
		if (prev == NULL)
			g->oldest = system_time();	/* the next job is the oldest from now on */
		g->emitted--;
		sJobsDone++;
	} else {
		g->queued--;
		sJobsCancelled++;
	}
	c->njobs--;
	j->x->njobs--;
	sh_put(c, j);
	for (uint32 i = 0; i < j->nbo; i++) {
		j->bo[i]->jobs--;
		charge_put(c, j->bo[i]);
	}
	if (j->uf_bo != NULL) {
		j->uf_bo->jobs--;
		charge_put(c, j->uf_bo);
	}
	if (sIdleWaiters > 0) {	/* each BO_WAIT_IDLE sleeper checks its BO again */
		release_sem_etc(sIdleSem, sIdleWaiters, B_DO_NOT_RESCHEDULE);
		sIdleWaiters = 0;
	}
	release_dputs(c);
	if (c->zombie && oldest(c) == UINT64_MAX) {	/* its last job: the scheduler tears it down */
		struct client** z = &sZombies;
		while (*z != c)
			z = &(*z)->next;
		*z = c->next;
		c->zombie = false;
		c->next = sReap;
		sReap = c;
	}
	if (g->emit == NULL && g->hung) {	/* the engine is idle again: proven, the quarantine ends */
		g->hung = false;
		g->stuck = 0;
		sVmids.stuck = stuck_all();
		report("gpu3d: %s: every emitted job retired; VMIDs released, the ring takes SUBMIT jobs again\n",
			kEngName[j->e]);
	}
	release_sem_etc(sSpaceSem, 1, B_DO_NOT_RESCHEDULE);
	sched_wake();
}

/* no lock: the job's BO references, the job */
static void
job_free(struct job* j)
{
	for (uint32 i = 0; i < j->nbo; i++)
		bo_put(j->bo[i]);
	if (j->uf_bo != NULL)
		bo_put(j->uf_bo);
	free(j->blob);
	free(j);
}

static void
free_jobs(struct job* j)
{
	while (j != NULL) {
		struct job* n = j->next;
		job_free(j);
		j = n;
	}
}

/* sLock: every queued job of context x on engine e (E_N: on every engine) ends unrun, onto *out (job_free after
 * unlock) */
static void
cancel_queue(struct g3ctx* x, int e, struct job** out)
{
	for (int k = 0; k < E_N; k++)
		while ((e == E_N || e == k) && x->qhead[k] != NULL) {
			struct job* j = x->qhead[k];
			x->qhead[k] = j->next;
			if (x->qhead[k] == NULL)
				x->qtail[k] = NULL;
			job_end(j, false);
			j->next = *out;
			*out = j;
		}
}

/* fence signal context (sLock): one wait point of the job is signalled */
static void
job_wait_fn(struct g3_node* n)
{
	struct job* j = n->arg;
	if (--j->pending == 0)
		sched_wake();
}

/* sLock: c's oldest ready context queue head on engine e, NULL: none */
static struct job*
ready(struct client* c, int e)
{
	struct job* r = NULL;
	for (uint32 i = 0; i < MAX_CONTEXTS; i++) {
		struct job* h = c->cx[i].qhead[e];
		if (h != NULL && h->pending == 0 && (r == NULL || h->num < r->num))
			r = h;
	}
	return r;
}

/* sLock: the next ready queue head on engine e, round robin over the clients from the one served last */
static struct job*
pick(int e)
{
	struct client* start = sClientList;
	struct job* j;
	for (struct client* c = sClientList; c != NULL; c = c->next)
		if (c->id == sEng[e].rr) {
			start = c->next;
			break;
		}
	for (struct client* c = start; c != NULL; c = c->next)
		if ((j = ready(c, e)) != NULL)
			return j;
	for (struct client* c = sClientList; c != start; c = c->next)
		if ((j = ready(c, e)) != NULL)
			return j;
	return NULL;
}

/*
 * sLock, sEmitLock: c's VMID for a job on engine e (0: none now), and whether the job writes the PT base
 * (*pt) and flushes (*flush, at the tables' *tlb). Step 10, two rings on one GCVM (step 13: three): a VMID with a
 * job on another ring is never bound (stolen or taken) here, and a ring writes a VMID's PT base itself once after
 * every bind (sVmGen / gen[]), never while another ring runs another client's job on that VMID: no job
 * ever runs with another client's tables. The same ring needs no such rule (the frame's pipeline sync).
 * Flushes are per ring (flushed[e]): each ring's flush is ordered only against its own jobs.
 */
static uint32
vm_prep(struct client* c, int e, bool* bind, bool* pt, bool* flush, uint64* tlb)
{
	uint32 busy = 0, stuck = sVmids.stuck;
	for (int k = 0; k < E_N; k++)
		for (struct job* o = k != e ? sEng[k].emit : NULL; o != NULL; o = o->next)
			busy |= o->vmid != 0 ? 1u << o->vmid : 0;
	sVmids.stuck |= busy;
	uint32 v = gpu3d_vmid_get(&sVmids, c, c->vm.vmid, bind);
	sVmids.stuck = stuck;
	if (v == 0)
		return 0;	/* every other VMID is stuck behind a hung job or busy on the other ring */
	if (*bind)
		sVmGen[v]++;
	*pt = *bind || sEng[e].gen[v] != sVmGen[v];
	for (int k = 0; k < E_N; k++)
		for (struct job* o = k != e && *pt && !*bind ? sEng[k].emit : NULL; o != NULL; o = o->next)
			if (o->vmid == v && o->c != c)
				return 0;	/* another ring still runs the previous owner's job on v: later */
	c->vm.vmid = v;
	*tlb = c->vm.tlb_seq;
	*flush = *pt || c->flushed[e] != *tlb;
	return v;
}

static struct client* find_client(uint32 id);

/* sLock: SUBMIT job j retired; on the compute ring it is the one a stopped HQD blames (not a job the reset ended) */
static void
cmp_retired(const struct job* j)
{
	if (j->e != E_CMP || j->lost)
		return;
	sCmpLastId = j->c->id;
	sCmpLastCx = (uint32)(j->x - j->c->cx);
	atomic_add(&sCmpRet, 1);
}

/* sEmitLock: the compute HQD stopped on an error (CP_HQD_ERROR, read again only after a compute retire or a VM fault);
 * it stays stopped until a CP reset */
static bool
cmp_stopped(void)
{
	int32 now = atomic_get(&sCmpRet) + atomic_get(&sVmFaults);
	if (sCmpErr == 0 && now != sCmpSeen) {
		sCmpSeen = now;
		sCmpErr = cmp_hqd_error();
	}
	return sCmpErr != 0;
}

/*
 * The scheduler: one ready job of engine e onto its ring (false: none, no VMID, or no room yet). The job
 * moves to the engine's emitted list before the kick (its fence IV may be handled before this thread runs
 * again) and back to the queue head if the ring refused it. Its VM is bound and flushed when vm_prep says
 * so; the client's busy count keeps the free hook out meanwhile. sEmitLock orders this against gpu3d-vm (the
 * dev command), the other user of the client's VMID and flush state.
 */
static bool
emit_one(int e)
{
	struct eng* g = &sEng[e];
	acquire_sem(sEmitLock);
	bool was = sCmpErr != 0, stopped = e == E_CMP && cmp_stopped();	/* never into a stopped HQD */
	lock();
	struct job* j = g->hung || g->dead || sEng[E_GFX].dead || stopped ? NULL : pick(e);
	if (j != NULL && j->blob != NULL && j->sh_first < 0 && !sh_get(j->c, j))
		j = NULL;	/* its shadow pages come back as the client's jobs retire */
	struct client* c = j != NULL ? j->c : NULL;
	struct gpu3d_vmjob vj;
	bool bind = false, pt = false, flush = false;
	uint64 tlb = 0;
	uint32 vmid = 0;
	if (j != NULL && j->nib > 0) {
		vmid = vm_prep(c, e, &bind, &pt, &flush, &tlb);
		if (vmid == 0)
			j = NULL;
		else {
			memset(&vj, 0, sizeof(vj));
			vj.vmid = vmid;
			vj.pt_base = flush ? gpu3d_pde(c->vm.root) : 0;
			/* every SUBMIT client has it (submit); on the compute ring too (step 13 C5: the SH_MEM_* bank is per
			 * VMID, not per ring, and a compute-only client must not inherit a gfx client's values) */
			vj.restore_va = e != E_DMA ? GPU3D_RESTORE_VA : 0;
			vj.nib = j->nib;
			memcpy(vj.ib_va, j->ib_va, sizeof(vj.ib_va));
			memcpy(vj.ib_dw, j->ib_dw, sizeof(vj.ib_dw));
			for (uint32 i = 0; j->blob != NULL && i < j->nib; i++) {	/* step 13 D19: the checked, flattened copy */
				vj.ib_va[i] = SH_VA + (uint64)j->sh_first * B_PAGE_SIZE + j->blob->top[i] * 4;
				vj.ib_dw[i] = j->blob->len[i];
			}
		}
	}
	if (j == NULL) {
		unlock();
		release_sem(sEmitLock);
		if (stopped && !was)
			sched_wake();	/* hang_check resets it now */
		return false;
	}
	j->x->qhead[e] = j->next;
	if (j->x->qhead[e] == NULL)
		j->x->qtail[e] = NULL;
	for (uint32 i = 0; i < j->nwait; i++)	/* all ready: the nodes go now */
		if (j->wn[i].f != NULL)
			g3_node_del(&j->wn[i]);
	j->next = NULL;
	j->emitted = true;
	j->vmid = vmid;
	if (g->tail != NULL)
		g->tail->next = j;
	else {
		g->emit = j;
		g->oldest = system_time();
	}
	g->tail = j;
	g->queued--;
	g->emitted++;
	g->rr = c->id;
	j->emitting = true;
	atomic_add(&c->busy, 1);
	unlock();
	if (j->blob != NULL)	/* its pages are its own until it ends; c->busy keeps the shadow */
		memcpy(c->shadow->kaddr + (uint64)j->sh_first * B_PAGE_SIZE, j->blob->dw, j->blob->ndw * sizeof(uint32));
	uint64 seq = 0;
	status_t st = e == E_DMA ? sdma_vmjob(j->nib > 0 ? &vj : NULL, &j->k, &seq)
		: e == E_CMP ? cmp_vmjob(j->nib > 0 ? &vj : NULL, &j->k, &seq)
		: j->nib > 0 ? gfx_vmjob(&vj, false, &j->k, &seq) : gfx_kjob(0, 0, true, false, &j->k, &seq);
	lock();
	j->emitting = false;
	struct job* done = NULL;
	if (st == B_OK) {
		j->seq = seq;
		if (pt)
			g->gen[vmid] = sVmGen[vmid];
		if (flush)
			c->flushed[e] = tlb;
		if (j->early) {	/* its retire came first and left it to this thread */
			cmp_retired(j);
			job_end(j, true);
			done = j;
		}
	} else {	/* not on the ring: back to the head of its queue */
		g->ring_full += st == B_WOULD_BLOCK;
		g->kjob_busy += st == B_BUSY;
		struct job *prev = NULL, **p = &g->emit;
		while (*p != j) {
			prev = *p;
			p = &(*p)->next;
		}
		*p = NULL;	/* it is the tail: sEmitLock kept every other emission out */
		g->tail = prev;
		j->emitted = false;
		g->emitted--;
		g->queued++;
		j->next = j->x->qhead[e];
		j->x->qhead[e] = j;
		if (j->x->qtail[e] == NULL)
			j->x->qtail[e] = j;
		if (bind)	/* never programmed: the next job binds again */
			gpu3d_vmid_put(&sVmids, c, c->vm.vmid);
	}
	unlock();
	atomic_add(&c->busy, -1);
	release_sem(sEmitLock);
	if (done != NULL) {
		job_free(done);
		drain();
	}
	return st == B_OK;
}

/* 0.3.0-23: this CP reset takes SDMA0 too, reset first: it had a job in flight (sLock; hang_check only) */
static bool sDmaInCp;

/* step 13 (D20): ring k goes down with ring e's reset: gfx_reset resets the whole CP, gfx ring 0 and the compute
 * ring together (and SDMA0 when sDmaInCp); sdma_reset only SDMA0 */
static bool
same_reset(int e, int k)
{
	return e == k || (e != E_DMA && (k != E_DMA || sDmaInCp));
}

/* sLock: job x (on ring k) is not its context's first emitted job on the rings reset with e (counted once) */
static bool
ctx_seen(int e, int k, const struct job* x)
{
	for (int i = 0; i <= k; i++)
		for (const struct job* p = same_reset(e, i) ? sEng[i].emit : NULL; p != NULL && p != x; p = p->next)
			if (p->x == x->x)
				return true;
	return false;
}

/*
 * The 2 s timer and the recovery ladder of engine e (spec 6.4 "Hang and recovery", D8): the oldest emitted
 * job of the ring unfinished 2 s after it became the oldest (and its fence not reached) hung. Its context is
 * LOST|GUILTY, every other context with an emitted job on a ring the reset takes LOST|INNOCENT, each of them RESET
 * with reset_count + 1 (once per context); every emitted job of those rings is lost (it ends without its user
 * fence; v1 does not re-emit), the queued jobs (every engine) of lost contexts are cancelled, those of the other
 * contexts stay queued. The rings take no job meanwhile (hung, gfx_ring_hang / sdma_ring_hang / cmp_ring_hang) and
 * the emitted jobs' VMIDs are stuck. L1: gfx_reset (gfx ring 0 and, step 13 D20, the compute ring: the whole CP)
 * or (step 10) sdma_reset under sEmitLock; on success every emitted job of those rings has ended through
 * gpu3d_kjob_done (points signalled, zombies queued for teardown), each ring writes every VMID's PT base and
 * flushes again before its next job there, and the queued jobs run. An SDMA reset does not touch the CP rings; a CP
 * reset takes SDMA0 too when it has a job in flight (0.3.0-23, sDmaInCp: SDMA0 reset first).
 * A compute ring that does not come back from a passed CP reset is dead alone (engine COMPUTE B_NOT_ALLOWED, its
 * queued jobs cancelled). L3 (the reset failed): the engine is dead, its queued jobs cancelled (the CP: 3D is
 * dead, every engine's), the emitted jobs, their VMIDs and clients stay as the quarantine left them (a leak until
 * reboot); L2 is not attempted.
 */
static void
hang_check(int e)
{
	struct eng* g = &sEng[e];
	struct job* cancelled = NULL;
	if (e == E_CMP && cmp_live()) {	/* 0.3.0-23: a stopped HQD is recovered now, not by the next job's timeout */
		acquire_sem(sEmitLock);
		cmp_stopped();
		release_sem(sEmitLock);
	}
	lock();
	struct job* h = g->emit;
	bool stop = e == E_CMP && sCmpErr != 0 && !g->hung && !g->dead;
	bool hung = stop || (h != NULL && !g->hung && !g->dead && h->seq != 0 && system_time() - g->oldest > JOB_TIMEOUT
		&& !eng_seq_done(e, h->seq));
	uint32 id = 0, vmid = 0, emitted = 0, ctxs = 0, ncan = sJobsCancelled, err = sCmpErr;
	uint64 num = 0;
	bool blamed = false, inHead = false;
	if (hung) {
		struct g3ctx* gx = NULL;	/* the guilty context: the hung job's, or (stop) the one the HQD stopped in or after */
		if (stop) {
			inHead = h != NULL && !eng_seq_done(e, h->seq) && (h->vmid == sFaultVmid || sCmpLastId == 0);
			struct client* lc = inHead ? h->c : sCmpLastId != 0 ? find_client(sCmpLastId) : NULL;
			gx = inHead ? h->x : lc != NULL ? &lc->cx[sCmpLastCx] : NULL;
			id = inHead ? h->c->id : sCmpLastId;
			sFaultVmid = 0;
		} else {
			g->hung_seq = h->seq;
			g->timeouts++;
			id = h->c->id;
			vmid = h->vmid;
			num = h->num;
			gx = h->x;
		}
		/* 0.3.0-23: a CP|GFX soft reset under an SDMA0 job in flight (a read outstanding) left SDMA0 wedged: its own
		 * soft reset after that did not take (haiku780 hang-kill-gd: no TH0_RESET, IDLE 0, its ring fetch never came
		 * back; SDMA0_FREEZE is not writable here). So that job's ring goes down with the CP reset, reset first. */
		sDmaInCp = false;
		for (struct job* x = e != E_DMA && !sEng[E_DMA].dead ? sEng[E_DMA].emit : NULL; x != NULL; x = x->next)
			sDmaInCp |= !eng_seq_done(E_DMA, x->seq);
		if ((blamed = gx != NULL)) {
			gx->flags |= GPU3D_CTX_LOST | GPU3D_CTX_GUILTY | GPU3D_CTX_RESET;
			gx->reset_count++;
			ctxs++;
		}
		for (int k = 0; k < E_N; k++) {
			if (!same_reset(e, k))
				continue;
			sEng[k].hung = true;	/* the other CP ring too: no emission until the reset */
			for (struct job* x = sEng[k].emit; x != NULL; x = x->next) {
				if (x->x != gx) {
					x->x->flags |= GPU3D_CTX_LOST | GPU3D_CTX_INNOCENT;
					if (!ctx_seen(e, k, x)) {	/* the context's first emitted job: counted once */
						x->x->flags |= GPU3D_CTX_RESET;
						x->x->reset_count++;
						ctxs++;
					}
				}
				x->lost = true;
				if (x->vmid != 0)
					sEng[k].stuck |= 1u << x->vmid;
				emitted++;
			}
		}
		sVmids.stuck = stuck_all();
		for (struct client* c = sClientList; c != NULL; c = c->next)
			for (uint32 i = 0; i < MAX_CONTEXTS; i++)
				if ((c->cx[i].flags & GPU3D_CTX_LOST) != 0)
					cancel_queue(&c->cx[i], E_N, &cancelled);
		ncan = sJobsCancelled - ncan;
	}
	uint64 seq = g->hung_seq;
	uint32 stuck = sVmids.stuck;
	unlock();
	if (hung) {
		if (stop)
			cmp_ring_stopped(err);
		else if (e == E_DMA)
			sdma_ring_hang(seq);
		else if (e == E_CMP)
			cmp_ring_hang(seq);
		else
			gfx_ring_hang(seq);
		if (stop)
			report("gpu3d: %s: the HQD stopped (CP_HQD_ERROR 0x%08x) %s client %u's job: its context LOST|GUILTY%s;"
				" %u emitted job(s) lost, %u context(s) RESET (VMIDs 0x%04x stuck until the reset), %u queued job(s) of"
				" lost contexts cancelled; L1 CP soft reset\n", kEngName[e], err, inHead ? "in (its VMID faulted)"
				: "after the retire of", id, blamed ? "" : " (no live context to blame)", emitted, ctxs, stuck, ncan);
		else
			report("gpu3d: %s: client %u job %llu (seq %llu, VMID %u) TIMED OUT (2 s): context LOST|GUILTY; %u emitted"
				" job(s) lost, %u context(s) RESET (VMIDs 0x%04x stuck until the reset), %u queued job(s) of lost"
				" contexts cancelled; L1 %s soft reset\n", kEngName[e], id, (unsigned long long)num,
				(unsigned long long)seq, vmid, emitted, ctxs, stuck, ncan, e == E_DMA ? "SDMA0" : "CP");
		acquire_sem(sEmitLock);
		bool cmp = cmp_live(), withDma = sDmaInCp;
		if (withDma)
			report("gpu3d: %s: SDMA0 queue 0 has a job in flight: its emitted jobs go with the CP reset, SDMA0 reset"
				" first\n", kEngName[e]);
		bool dmaOk = withDma && sdma_reset();	/* idle before the CP reset */
		bool ok = e == E_DMA ? sdma_reset() : gfx_reset();
		if (e != E_DMA)
			sCmpErr = 0;	/* the CP reset loaded the HQD again (or the CP is dead) */
		lock();
		uint32 left = 0, queued = 0, zombies = 0;
		for (int k = 0; k < E_N; k++)
			if (same_reset(e, k)) {
				left += sEng[k].emitted;
				queued += sEng[k].queued;
			}
		bool dead3d = !ok && e != E_DMA, cmpDead = ok && e != E_DMA && cmp && !cmp_live(), dmaDead = withDma && !dmaOk;
		if (ok)
			g->resets++;
		else {
			g->dead = true;
			g->reset_fails++;
		}
		if (withDma) {
			sEng[E_DMA].resets += dmaOk;
			sEng[E_DMA].reset_fails += dmaDead;
			sEng[E_DMA].dead |= dmaDead;
		}
		for (int k = 0; k < E_N; k++)
			if (same_reset(e, k) && (k == E_DMA && withDma ? dmaOk : ok)) {
				memset(sEng[k].gen, 0, sizeof(sEng[k].gen));	/* every VMID's PT base again on this ring */
				sEng[k].stuck = 0;
				sEng[k].hung = false;
			}
		sVmids.stuck = stuck_all();
		if (cmpDead)
			sEng[E_CMP].dead = true;
		if (dead3d)
			sEng[E_GFX].dead = true;	/* the CP reset failed: 3D is dead, whichever CP ring hung */
		int dq = !ok ? e : cmpDead ? E_CMP : -1;	/* the dead engine whose queues go */
		for (struct client* c = sClientList; (dq >= 0 || dmaDead) && c != NULL; c = c->next)
			for (uint32 i = 0; i < MAX_CONTEXTS; i++) {
				bool any = false;
				for (int k = 0; k < E_N; k++)
					any |= c->cx[i].qhead[k] != NULL && (k == dq || dead3d || (k == E_DMA && dmaDead));
				if (any) {
					c->cx[i].flags |= GPU3D_CTX_LOST | GPU3D_CTX_INNOCENT;
					cancel_queue(&c->cx[i], E_N, &cancelled);	/* a lost context runs nothing more */
				}
			}
		for (struct client* z = sZombies; z != NULL; z = z->next)
			zombies++;
		sDmaInCp = false;
		unlock();
		release_sem(sEmitLock);
		if (dmaDead)
			report("gpu3d: SDMA0 queue 0: its reset before the CP reset FAILED: engine DMA is DEAD (SUBMIT on DMA"
				" B_NOT_ALLOWED until reboot), every queued DMA job cancelled\n");
		if (ok)
			report("gpu3d: %s: L1 reset %u done: emitted jobs left %u, queued %u (they run now), zombies %u%s%s\n",
				kEngName[e], g->resets, left, queued, zombies, cmpDead ? "; the compute ring did not come back:"
				" engine COMPUTE is DEAD (SUBMIT on COMPUTE B_NOT_ALLOWED until reboot), its queued jobs cancelled" : "",
				dmaOk ? "; SDMA0 queue 0 reset with it" : "");
		else if (e == E_DMA)
			report("gpu3d: SDMA0 queue 0: L1 reset FAILED: engine DMA is DEAD (SUBMIT on DMA B_NOT_ALLOWED until"
				" reboot; gfx and the display are not touched); %u emitted job(s) stay quarantined, every queued DMA"
				" job cancelled\n", left);
		else
			report("gpu3d: L1 reset FAILED: 3D is DEAD (SUBMIT B_NOT_ALLOWED until reboot; the display is not"
				" touched); %u emitted job(s) stay quarantined, every queued job cancelled\n", left);
		sched_wake();
	}
	free_jobs(cancelled);
	drain();
}

static void teardown(struct client* c);

static int32
sched_thread(void* unused)
{
	while (atomic_get(&sStop) == 0) {
		atomic_set(&sWake, 0);	/* every wake from here on releases sSchedSem once more */
		lock();
		struct client* r = sReap;
		sReap = NULL;
		unlock();
		while (r != NULL) {	/* zombies whose last job finished */
			struct client* n = r->next;
			teardown(r);
			r = n;
		}
		for (int e = 0; e < E_N; e++)
			hang_check(e);
		/* each ring until it has nothing to emit or refuses (full, hung, no VMID): a refused ring is not tried
		 * again before the next wake (a retire, a SUBMIT, a wait point, the reset), so a full or hung ring
		 * costs one attempt per wake, not a spin */
		bool blocked[E_N] = { false };
		for (int left = E_N; left > 0; )
			for (int e = 0; e < E_N; e++)
				if (!blocked[e] && !emit_one(e)) {
					blocked[e] = true;
					left--;
				}
		lock();
		bool busy = false;
		for (int e = 0; e < E_N; e++)
			busy |= sEng[e].emit != NULL || sEng[e].queued != 0;
		unlock();
		/* woken by SUBMIT, a wait point, a retire; else every 50 ms for the timer and a ring that was
		 * full or busy with a dev command */
		acquire_sem_etc(sSchedSem, 1, B_RELATIVE_TIMEOUT, busy ? 50000 : 500000);
	}
	return 0;
}

/* g3s_ops for the client (SUBMIT: bo_lock and sLock held for bo/fence) */
static status_t
s_copy(void* ctx, void* dst, uint64 u, size_t n)
{
	return cin(dst, u, n);
}

static void*
s_bo(void* ctx, int32 h, uint64* size)
{
	struct client* c = ctx;
	struct bo_h* bh = h_get(c->bos, c->nbos, h);
	if (bh == NULL)
		return NULL;
	*size = bh->bo->size;
	return bh->bo;
}

static struct g3_fence*
s_fence(void* ctx, int32 h)
{
	struct client* c = ctx;
	return h_get(c->fences, c->nfences, h);
}

/* sLock: context x's queue timeline of engine e and c's handle on it, made on first use (the handle again
 * when the client destroyed it); 0: no memory */
static int32
ctx_fence(struct client* c, struct g3ctx* x, int e)
{
	if (x->qf[e] == NULL && (x->qf[e] = g3_fence_new(true, false, 0)) == NULL)
		return 0;
	if (h_get(c->fences, c->nfences, x->qh[e]) != x->qf[e]) {
		x->qh[e] = h_add(&c->fences, &c->nfences, &c->fences_s, x->qf[e]);
		if (x->qh[e] == 0)
			return 0;
		g3_fence_get(x->qf[e]);
	}
	return x->qh[e];
}

/* sLock: c's live context h, NULL: none */
static struct g3ctx*
ctx_get(struct client* c, int32 h)
{
	return h >= 0 && h < MAX_CONTEXTS && c->cx[h].live ? &c->cx[h] : NULL;
}

/* sLock: the validated request r becomes a job on context x's queue of engine e: its wait nodes (before its signal
 * points, so a job never waits for a point it signals itself), its signal points, the queue timeline
 * point, the BO references. B_NO_MEMORY: nothing was queued (points already queued then signal, and the
 * context is lost: spec 3.3, a failed job still signals) */
static status_t
job_queue(struct client* c, struct g3ctx* x, int e, const struct g3s_req* r, struct g3s_blob** blob, uint64* point,
	int32* qh)
{
	const struct gpu3d_submit* s = &r->s;
	if (!g3_room(c->acct, s->signal_count + 1))	/* every point below, before any is queued */
		return B_NO_MEMORY;
	struct job* j = calloc(1, sizeof(*j) + r->nbos * sizeof(struct bo*) + s->signal_count * sizeof(struct g3_sp*)
		+ s->wait_count * sizeof(struct g3_node));
	if (j == NULL)
		return B_NO_MEMORY;
	if (ctx_fence(c, x, e) == 0) {
		free(j);
		return B_NO_MEMORY;
	}
	j->k.job = j;
	j->c = c;
	j->x = x;
	j->e = e;
	j->bo = (struct bo**)(j + 1);
	j->sig = (struct g3_sp**)(j->bo + r->nbos);
	j->wn = (struct g3_node*)(j->sig + s->signal_count);
	j->nib = r->nib;
	for (uint32 i = 0; i < r->nib; i++) {
		j->ib_va[i] = r->ib_va[i];
		j->ib_dw[i] = r->ib[i].size_bytes / 4;
	}
	j->sh_first = -1;
	j->point = x->qf[e]->last_queued + 1;
	status_t st = g3_sp_queue(x->qf[e], j->point, &j->qsp);
	if (st != B_OK) {
		free(j);
		return st;
	}
	g3_sp_charge(j->qsp, c->acct);	/* a client can stall this timeline too: it has a handle on it */
	for (uint32 i = 0; i < s->wait_count; i++) {	/* cannot fail after g3s_resolve */
		g3_node_add(&j->wn[i], r->wf[i], r->wait[i].point, (r->wait[i].flags & GPU3D_SYNC_WAIT_FOR_SUBMIT) != 0,
			job_wait_fn, j);
		j->pending += j->wn[i].f != NULL && !j->wn[i].ready;
	}
	j->nwait = s->wait_count;
	for (uint32 i = 0; i < s->signal_count && st == B_OK; i++)
		if ((st = g3_sp_queue(r->sf[i], r->sig[i].point, &j->sig[i])) == B_OK) {
			g3_sp_charge(j->sig[i], c->acct);
			j->nsig = i + 1;
		}
	if (st != B_OK) {	/* no memory for a point: not queued; what was queued signals, the context is lost */
		x->flags |= GPU3D_CTX_LOST;
		for (uint32 i = 0; i < j->nwait; i++)
			if (j->wn[i].f != NULL)
				g3_node_del(&j->wn[i]);
		for (uint32 i = 0; i < j->nsig; i++) {
			g3_sp_complete(j->sig[i]);
			g3_sp_put(j->sig[i]);
		}
		g3_sp_complete(j->qsp);
		g3_sp_put(j->qsp);
		free(j);
		return st;
	}
	for (uint32 i = 0; i < r->nbos; i++) {
		j->bo[i] = r->bos[i];
		j->bo[i]->ref++;
		j->bo[i]->jobs++;
		charge_get(c, j->bo[i], false);
	}
	j->nbo = r->nbos;
	if (r->uf_bo != NULL) {
		j->uf_bo = r->uf_bo;
		j->uf_bo->ref++;
		j->uf_bo->jobs++;
		charge_get(c, j->uf_bo, false);
		j->uf_off = r->uf.offset;
	}
	j->blob = *blob;	/* the job's from here on */
	*blob = NULL;
	j->num = ++c->jnum;
	x->njobs++;
	if (x->qtail[e] != NULL)
		x->qtail[e]->next = j;
	else
		x->qhead[e] = j;
	x->qtail[e] = j;
	*point = j->point;
	*qh = x->qh[e];
	sched_wake();
	return B_OK;
}

/* bo_lock: g3s_scan's view of c's memory: n dwords at va48 inside one executable BO mapping, by the BO's kernel
 * view (a device BO's is WC: uncached reads, slower; RADV's IBs on this APU are GTT, i.e. system BOs) */
static const uint32*
s_fetch(void* ctx, uint64 va48, uint32 n)
{
	struct client* c = ctx;
	const struct gpu3d_map* m = gpu3d_vm_find(&c->vm, va48);
	if (m == NULL || m->bo == NULL || (m->flags & GPU3D_AMDGPU_VM_PAGE_EXECUTABLE) == 0
		|| va48 + (uint64)n * 4 > m->va + m->size)
		return NULL;
	return (const uint32*)(((struct bo*)m->bo)->kaddr + m->off + (va48 - m->va));
}

/* bo_lock: step 13 D19, a compute SUBMIT's IBs copied and checked (g3s_scan); the client's shadow made on its first
 * compute SUBMIT: SH_PAGES kernel pages (system: cached kernel writes, snooped GPU reads), read/exec in its VM, at a
 * reserved VA no VA_OP reaches: neither the client's CPU nor its GPU jobs can change a copy once checked */
static status_t
cmp_scan(struct client* c, struct g3s_req* r, struct g3s_blob** blob)
{
	if (r->nib == 0)	/* a dependency job: no IB */
		return B_OK;
	if (c->shadow == NULL) {
		struct bo* b;
		status_t st = bo_alloc(SH_PAGES * B_PAGE_SIZE, 0, GPU3D_DOMAIN_SYSTEM, 0, &b);
		if (st != B_OK)
			return st;
		struct gpu3d_vm_ops vo = vm_ops(c);
		st = gpu3d_vm_map(&vo, &c->vm, b, SH_PAGES * B_PAGE_SIZE, SH_VA, 0, SH_PAGES * B_PAGE_SIZE,
			GPU3D_AMDGPU_VM_PAGE_READABLE | GPU3D_AMDGPU_VM_PAGE_EXECUTABLE, false);
		if (st != B_OK) {
			bo_put(b);
			return st;
		}
		c->shadow = b;	/* the VM's reference and this one; teardown drops both */
	}
	struct g3s_refusal w;
	status_t st = g3s_scan(s_fetch, c, r, blob, &w);
	if (st == B_NOT_ALLOWED && atomic_add((int32*)&c->refusals, 1) < 16)
		report("gpu3d: client %u: compute SUBMIT refused (B_NOT_ALLOWED): IB at VA 0x%llx, dword %u, header 0x%08x:"
			" %s\n", c->id, (unsigned long long)w.va, w.off, w.hdr, w.why);
	return st;
}

/*
 * GPU3D_SUBMIT (spec 3.3 "Submit", 7.4). Copy-in and the static checks without a lock; then a job slot
 * (row 10: MAX_JOBS unfinished per client, MAX_QUEUED queued on the engine's ring; NONBLOCK: B_WOULD_BLOCK,
 * else a wait, interruptible); then under the client's bo_lock and sLock the checks against its objects and
 * the job on its context's queue of the engine (step 10: GFX or DMA, step 13: COMPUTE, each its own queue and
 * timeline; jobs of two engines are ordered only by wait points). The ioctl does not wait for the job.
 */
static status_t
submit(struct client* c, void* arg, size_t len)
{
	if (len != sizeof(struct gpu3d_submit))
		return B_BAD_VALUE;
	struct g3s_req* r = malloc(sizeof(*r));
	if (r == NULL)
		return B_NO_MEMORY;
	struct g3s_ops o = { s_copy, s_bo, s_fence, c };
	status_t st = cin(&r->s, (addr_t)arg, sizeof(r->s));
	if (st == B_OK)
		st = g3s_copy(&o, r);
	bool slot = false;
	int e = st == B_OK ? eng_of(r->s.engine) : E_GFX;
	while (st == B_OK) {
		lock();
		struct g3ctx* x = ctx_get(c, r->s.context);
		bool stop = eng_dead(e) || eng_off(e) || x == NULL || (x->flags & GPU3D_CTX_LOST) != 0;
			/* g3s_resolve reports it */
		if (!stop && c->njobs < MAX_JOBS && sEng[e].queued < MAX_QUEUED) {
			c->njobs++;
			sEng[e].queued++;
			slot = true;
		}
		unlock();
		if (slot || stop)
			break;
		if ((r->s.flags & GPU3D_SUBMIT_NONBLOCK) != 0)
			st = B_WOULD_BLOCK;
		else if (acquire_sem_etc(sSpaceSem, 1, B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT, 10000) == B_INTERRUPTED)
			st = B_INTERRUPTED;
	}
	uint64 point = 0;
	int32 qh = 0;
	struct g3s_blob* blob = NULL;
	if (st == B_OK) {
		acquire_sem(c->bo_lock);
		if (!c->restore) {	/* the VMID-restore IB (gpu3d_ring.h), read/exec, in the reserved top */
			struct gpu3d_vm_ops vo = vm_ops(c);
			st = gpu3d_vm_map(&vo, &c->vm, sRestore, B_PAGE_SIZE, GPU3D_RESTORE_VA, 0, B_PAGE_SIZE,
				GPU3D_AMDGPU_VM_PAGE_READABLE | GPU3D_AMDGPU_VM_PAGE_EXECUTABLE, false);
			c->restore = st == B_OK;
		}
		if (st == B_OK && slot && e == E_CMP)	/* step 13 D19: the copy the MEC runs, checked */
			st = cmp_scan(c, r, &blob);
		lock();
		struct g3ctx* x = ctx_get(c, r->s.context);	/* again: CONTEXT_DESTROY may have run meanwhile */
		struct g3s_env en = { eng_dead(e), sSched >= 0, x != NULL && (x->flags & GPU3D_CTX_LOST) != 0, &c->vm,
			x == NULL, eng_off(E_DMA), eng_off(E_CMP) };
		if (st == B_OK)
			st = g3s_resolve(&o, &en, r);
		if (st == B_OK)
			st = job_queue(c, x, e, r, &blob, &point, &qh);
		if (st != B_OK && slot) {	/* nothing was queued: the slot goes back */
			c->njobs--;
			sEng[e].queued--;
			release_sem_etc(sSpaceSem, 1, B_DO_NOT_RESCHEDULE);
		}
		unlock();
		release_sem(c->bo_lock);
	}
	free(blob);
	free(r);
	if (st != B_OK)
		return st;
	struct gpu3d_submit out;
	if (cin(&out, (addr_t)arg, sizeof(out)) != B_OK)
		return B_BAD_ADDRESS;
	out.point = point;
	out.queue_fence = qh;
	return COUT(out);
}

/* ---- step 8: contexts (spec 3.2-3.3) and BO_WAIT_IDLE ---- */
static status_t
context_create(struct client* c, void* arg, size_t len)
{
	struct gpu3d_context_create a;
	CIN(a);
	if (a.flags != 0 || a.reserved != 0 || a.priority > GPU3D_PRIORITY_REALTIME)
		return B_BAD_VALUE;
	if (a.priority > GPU3D_PRIORITY_NORMAL)
		return B_NOT_ALLOWED;	/* HIGH and REALTIME: privileged, refused in v1 */
	lock();
	int32 h = 1;	/* a free slot: never created, or destroyed and its jobs finished */
	while (h < MAX_CONTEXTS && (c->cx[h].live || c->cx[h].njobs != 0))
		h++;
	if (h < MAX_CONTEXTS)	/* taken (njobs), but no other thread can use it before the caller has the handle */
		c->cx[h] = (struct g3ctx){ .njobs = 1, .prio = a.priority };
	unlock();
	if (h == MAX_CONTEXTS)
		return B_NO_MEMORY;
	a.handle = h;
	status_t st = COUT(a);
	lock();
	c->cx[h].live = st == B_OK;
	c->cx[h].njobs = 0;
	unlock();
	return st;
}

/* the default context stays; a destroyed context's queued and emitted jobs still run and signal */
static status_t
context_destroy(struct client* c, void* arg, size_t len)
{
	struct gpu3d_context_destroy a;
	CIN(a);
	if (a.reserved != 0)
		return B_BAD_VALUE;
	lock();
	struct g3ctx* x = a.handle != GPU3D_CONTEXT_DEFAULT ? ctx_get(c, a.handle) : NULL;
	if (x != NULL)
		x->live = false;
	for (int e = 0; x != NULL && e < E_N; e++) {
		if (x->qf[e] != NULL)	/* pending points hold their own references; the client's handle stays */
			g3_fence_put(x->qf[e]);
		x->qf[e] = NULL;
	}
	unlock();
	return x != NULL ? B_OK : B_BAD_VALUE;
}

static status_t
context_query_state(struct client* c, void* arg, size_t len)
{
	struct gpu3d_context_query_state a;
	CIN(a);
	if (a.reserved != 0 || a.reserved2 != 0)
		return B_BAD_VALUE;
	lock();
	struct g3ctx* x = ctx_get(c, a.context);
	if (x != NULL) {
		a.flags = x->flags;
		a.reset_count = x->reset_count;
		a.fault_address = x->fault_addr;
		x->flags &= GPU3D_CTX_LOST;	/* the rest is "since the last query" */
	}
	unlock();
	return x != NULL ? COUT(a) : B_BAD_VALUE;
}

static status_t
context_get_fence(struct client* c, void* arg, size_t len)
{
	struct gpu3d_context_get_fence a;
	CIN(a);
	if (a.reserved != 0 || a.ring != 0 || (a.engine != GPU3D_ENGINE_GFX && a.engine != GPU3D_ENGINE_COMPUTE
			&& a.engine != GPU3D_ENGINE_DMA))
		return B_BAD_VALUE;
	/* step 10: DMA unless gpu3d_user_dma false (a user SDMA IB can run VM_INVALIDATION, accepted: D15); step 13:
	 * COMPUTE only with gpu3d_user_compute and its ring up (D19) */
	int e = eng_of(a.engine);	/* step 10: each (context, engine) its own timeline, made on first use */
	if (eng_off(e))
		return B_UNSUPPORTED;	/* as SUBMIT */
	lock();
	struct g3ctx* x = ctx_get(c, a.context);
	int32 h = x != NULL ? ctx_fence(c, x, e) : 0;
	if (h != 0) {
		a.fence = h;
		a.last_point = x->qf[e]->last_queued;
	}
	unlock();
	if (x == NULL)
		return B_BAD_VALUE;
	return h != 0 ? COUT(a) : B_NO_MEMORY;
}

/* sLock: an unfinished job lists b (a VM_ALWAYS_VALID BO: c has an unfinished job, as Linux's VM
 * reservation) */
static bool
bo_busy(const struct bo* b, const struct client* c)
{
	return b->jobs != 0 || ((b->flags & GPU3D_AMDGPU_BO_VM_ALWAYS_VALID) != 0 && c->njobs != 0);
}

/* waits for every job, READ or WRITE alike (a reader also waits for readers: conservative) */
static status_t
bo_wait_idle(struct client* c, void* arg, size_t len)
{
	struct gpu3d_bo_wait_idle a;
	CIN(a);
	if (a.reserved != 0 || (a.flags & ~(GPU3D_CPU_ACCESS_READ | GPU3D_CPU_ACCESS_WRITE)) != 0)
		return B_BAD_VALUE;
	acquire_sem(c->bo_lock);
	struct bo_h* bh = h_get(c->bos, c->nbos, a.handle);
	struct bo* b = bh != NULL ? bh->bo : NULL;
	if (b != NULL) {	/* a close by another thread meanwhile does not free it */
		lock();
		b->ref++;
		unlock();
	}
	release_sem(c->bo_lock);
	if (b == NULL)
		return B_BAD_VALUE;
	bigtime_t abs = abs_us(a.abs_timeout_ns);
	status_t st = B_OK;
	lock();
	while (st == B_OK && bo_busy(b, c)) {
		sIdleWaiters++;	/* a timed-out sleeper's count only causes one spurious wake later */
		unlock();
		st = abs == B_INFINITE_TIMEOUT ? acquire_sem_etc(sIdleSem, 1, B_CAN_INTERRUPT, 0)
			: acquire_sem_etc(sIdleSem, 1, B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT, abs);
		if (st == B_WOULD_BLOCK)
			st = B_TIMED_OUT;
		lock();
	}
	a.busy = bo_busy(b, c);
	unlock();
	bo_put(b);
	if (!a.busy)
		st = B_OK;	/* idle at the timeout or the signal */
	if (st == B_INTERRUPTED)
		return st;
	status_t o = COUT(a);	/* busy is reported with B_TIMED_OUT too */
	return o != B_OK ? o : st;
}

/* ---- kernel jobs (gfx.c) and the dev commands of the box test ---- */
void
gpu3d_kjob_done(void* arg, bool irq)
{
	struct kjob* j = arg;
	if (j->job != NULL) {	/* a SUBMIT job */
		lock();
		if (j->job->emitting) {	/* the scheduler still books it: it finishes the job */
			j->job->early = true;
			unlock();
			return;
		}
		if (!eng_seq_done(j->job->e, j->job->seq)) {
			unlock();
			return;	/* the unload's retire-all: it may still run, so it keeps everything (a leak) */
		}
		cmp_retired(j->job);
		job_end(j->job, !j->job->lost);	/* lost: reached by the reset's fence, never ran to its end */
		if (irq)
			sRetIrq++;
		else
			sRetPoll++;
		if (irq)
			sEng[j->job->e].ret_irq++;
		else
			sEng[j->job->e].ret_poll++;
		unlock();
		job_free(j->job);
		drain();
		return;
	}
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
	bool bind = false, pt = false, flush = false;
	uint32 vmid = 0;
	int32 f0 = atomic_get(&c->faults);
	struct gpu3d_vmjob vj = { .nib = 1, .ib_va = { va48 }, .ib_dw = { (uint32)dw } };
	if (st == B_OK) {
		/* the scheduler's emissions use the same VMID and flush state. shortcut: this job is not on the gfx
		 * ring's emitted list, so an SDMA emission meanwhile does not see its VMID as busy (vm_prep); a box
		 * test command, run without DMA jobs of other clients */
		acquire_sem(sEmitLock);
		lock();
		uint64 tlb = 0;
		vmid = vm_prep(c, E_GFX, &bind, &pt, &flush, &tlb);
		unlock();
		vj.vmid = vmid;
		vj.pt_base = flush ? gpu3d_pde(c->vm.root) : 0;
		st = vmid == 0 ? B_NOT_ALLOWED : gfx_vmjob(&vj, true, j, &seq);
		lock();
		if (st == B_OK) {
			if (pt)
				sEng[E_GFX].gen[vmid] = sVmGen[vmid];
			if (flush)
				c->flushed[E_GFX] = tlb;
		} else if (bind)	/* never programmed: the next job binds again */
			gpu3d_vmid_put(&sVmids, c, vmid);
		unlock();
		release_sem(sEmitLock);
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

/* step 13 C0/C1 (gfx.c cmp-*): an HQD bank batch never lands between a reset's pipe selects */
bool
gpu3d_emit_lock(bool on)
{
	if (sEmitLock < 0)
		return false;
	if (on)
		acquire_sem(sEmitLock);
	else
		release_sem(sEmitLock);
	return true;
}

status_t
gpu3d_cmp_reset(void)
{
	if (sEmitLock < 0)
		return B_NO_INIT;
	if (atomic_get(&sClients) != 0)
		return B_BUSY;	/* gfx_reset completes every job on the ring; no client's job may be there unmarked */
	acquire_sem(sEmitLock);
	bool ok = gfx_reset();
	release_sem(sEmitLock);
	return ok ? B_OK : B_ERROR;
}

/*
 * gpu3d-cmp <n> (step 13 C2/C3): n kernel jobs on the compute ring (WRITE_DATA k to its scratch dword +
 * RELEASE_MEM64, INT_SEL 2) back to back, up to 64 pending, each emission under sEmitLock (the wptr kick's bank
 * select); then every one retired, the scratch holding n, and the retire path (EOP IV or the 1 ms poll) counted
 */
static status_t
cmp_loop(const char* p)
{
	char* end;
	unsigned long n = strtoul(p, &end, 0);
	if (end == p || *end != '\0' || n < 1 || n > 1000000)
		return B_BAD_VALUE;
	if (sLock < 0 || !cmp_live())
		return B_NO_INIT;
	lock();
	uint32 irq0 = sRetIrq, poll0 = sRetPoll;
	unlock();
	uint64 seq = 0;
	uint32 sent = 0, busy = 0, full = 0;
	status_t st = B_OK;
	bigtime_t t0 = system_time();
	while (sent < n && st == B_OK) {
		struct kjob* j = calloc(1, sizeof(*j));
		if (j == NULL) {
			st = B_NO_MEMORY;
			break;
		}
		for (bigtime_t w0 = system_time();;) {
			acquire_sem(sEmitLock);
			st = cmp_kjob(sent + 1, j, &seq);
			release_sem(sEmitLock);
			if ((st != B_BUSY && st != B_WOULD_BLOCK) || system_time() - w0 > JOB_TIMEOUT)
				break;
			busy += st == B_BUSY;
			full += st == B_WOULD_BLOCK;
			snooze(5);
		}
		if (st != B_OK)
			free(j);
		else
			sent++;
	}
	bigtime_t te = system_time() - t0;
	uint32 done = 0, irq = 0, poll = 0;
	for (bigtime_t w0 = system_time(); system_time() - w0 < JOB_TIMEOUT; snooze(100)) {
		lock();
		irq = sRetIrq - irq0;
		poll = sRetPoll - poll0;
		unlock();
		if ((done = irq + poll) >= sent)
			break;
	}
	bigtime_t dt = system_time() - t0;
	bool ok = st == B_OK && sent == n && done >= n && cmp_scratch() == n;
	report("gpu3d-cmp: %u of %lu kernel jobs on the compute ring emitted in %lld us, all retired after %lld us (%lld"
		" us/job), last seq %llu (%s); retired on the ME1 EOP IV %u, by the 1 ms poll %u (other retirements may"
		" count); scratch %u (want %lu); emissions retried: kernel-job slots %u, ring full %u: %s\n", sent, n,
		(long long)te, (long long)dt, (long long)(dt / (n != 0 ? n : 1)), (unsigned long long)seq, strerror(st), irq,
		poll, cmp_scratch(), n, busy, full, ok ? "PASS" : "FAIL");
	return ok ? B_OK : B_ERROR;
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
 * gpu3d-client <client>                    step 7: one client (or zombie): context state, jobs, VMID, page
 *     tables, and each VM mapping's BO with its heap pages (the quarantine evidence)
 * gpu3d-banks                              step 7 (U1): for VMID 0-15 the per-VMID registers Linux programs
 *     (gfx_v11_0_init_compute_vmid / init_gds_vmid): SH_MEM_CONFIG, SH_MEM_BASES, SPI_GDBG_PER_VMID_CNTL in
 *     the VMID's bank (GRBM_GFX_CNTL through host_run_banked_rd32, back to 0 after), GDS_VMIDn_BASE/SIZE,
 *     GDS_GWS_VMIDn, GDS_OA_VMIDn
 */
static status_t
banks_report(void)
{
	static const uint32 kBanked[3] = { SH_MEM_CONFIG / 4, SH_MEM_BASES / 4, SPI_GDBG_PER_VMID_CNTL / 4 };
	for (uint32 v = 0; v < 16; v++) {
		uint32 b[3];
		acquire_sem(sEmitLock);	/* never between a reset's pipe selects (GRBM_GFX_CNTL) */
		bool ok = host_run_banked_rd32(v, kBanked, 3, b);
		release_sem(sEmitLock);
		if (!ok)
			return B_NOT_ALLOWED;
		report("gpu3d-banks: VMID %2u SH_MEM_CONFIG 0x%08x SH_MEM_BASES 0x%08x SPI_GDBG_PER_VMID_CNTL 0x%08x"
			" GDS_VMID_BASE 0x%08x SIZE 0x%08x GWS 0x%08x OA 0x%08x\n", v, b[0], b[1], b[2],
			host_rd32(&gHost, GDS_VMID0_BASE / 4 + 2 * v), host_rd32(&gHost, GDS_VMID0_SIZE / 4 + 2 * v),
			host_rd32(&gHost, GDS_GWS_VMID0 / 4 + v), host_rd32(&gHost, GDS_OA_VMID0 / 4 + v));
	}
	return B_OK;
}

static void
client_report(uint32 id)
{
	lock();
	struct client* c = find_client(id);
	bool zombie = false;
	for (struct client* z = sZombies; c == NULL && z != NULL; z = z->next)
		if (z->id == id) {
			c = z;
			zombie = true;
		}
	if (c == NULL) {
		unlock();
		report("gpu3d-client: %u: no such client or zombie\n", id);
		return;
	}
	uint32 v = c->vm.vmid, live = 0;
	bool owns = v >= 1 && v <= 15 && sVmids.owner[v] == c, queued = false;
	for (uint32 i = 0; i < MAX_CONTEXTS; i++) {
		live += c->cx[i].live;
		for (int e = 0; e < E_N; e++)
			queued |= c->cx[i].qhead[e] != NULL;
	}
	report("gpu3d-client: %u %s: context 0x%x (contexts live %u), jobs unfinished %u (queued %s), VMID %u%s%s, page"
		" tables %u (root PA 0x%llx), mappings %u, deferred BO releases %s\n", id,
		zombie ? "zombie (freed, jobs unfinished)" : "open", c->cx[0].flags, live, c->njobs, queued ? "yes" : "no",
		owns ? v : 0, owns ? "" : " (none held)",
		owns && (sVmids.stuck & 1u << v) != 0 ? " STUCK" : "", c->vm.tables, (unsigned long long)c->vm.root, c->vm.n,
		c->dputs != NULL ? "yes" : "no");
	for (uint32 i = 0; i < c->vm.n && i < 16; i++) {
		const struct gpu3d_map* m = &c->vm.map[i];
		const struct bo* b = m->bo;
		char what[80] = "PRT";
		if (b != NULL && b->first >= 0)
			snprintf(what, sizeof(what), "device BO heap pages 0x%llx-0x%llx (refs %d)", (unsigned long long)b->first,
				(unsigned long long)(b->first + b->size / B_PAGE_SIZE - 1), b->ref);
		else if (b != NULL)
			snprintf(what, sizeof(what), "system BO of 0x%llx bytes (refs %d)", (unsigned long long)b->size, b->ref);
		report("gpu3d-client: %u map VA 0x%llx size 0x%llx: %s\n", id, (unsigned long long)m->va,
			(unsigned long long)m->size, what);
	}
	unlock();
}

status_t
gpu3d_command(const char* cmd)
{
	if (strcmp(cmd, "gpu3d") == 0) {
		if (sLock < 0)
			return B_NO_INIT;
		lock();
		/* step 10: the counters are of every ring (ring: gfx ring 0's state), then engine DMA's and (step 13)
		 * COMPUTE's own */
		const struct eng *g = &sEng[E_GFX], *d = &sEng[E_DMA], *k = &sEng[E_CMP];
		uint32 bound = 0, zombies = 0;
		for (int i = 1; i < 16; i++)
			bound += sVmids.owner[i] != NULL;
		for (struct client* z = sZombies; z != NULL; z = z->next)
			zombies++;
		report("gpu3d: clients %d, fence objects alive %d, BOs %d (heap %u of %u pages used, GTT %llu of"
			" %llu bytes), share tokens %u, kernel jobs retired on the EOP IV %u, by the 1 ms poll %u; page"
			" tables %u of %u, VMIDs bound %u, VM faults %d; jobs queued %u, emitted %u, retired %u, cancelled"
			" %u, timeouts %u, ring %s, VMIDs stuck 0x%04x, zombies %u; emissions refused: ring full %u, kernel-job"
			" slots %u; L1 resets %u, failed %u\n",
			atomic_get(&sClients), g3_live, sBos, sHeap.used, sHeap.pages,
			(unsigned long long)sGttUsed, (unsigned long long)sGttCap, sShareN, sRetIrq, sRetPoll,
			sPtHeap.used, sPtHeap.pages, bound, atomic_get(&sVmFaults), g->queued + d->queued + k->queued,
			g->emitted + d->emitted + k->emitted, sJobsDone, sJobsCancelled, g->timeouts + d->timeouts + k->timeouts,
			g->dead ? "DEAD" : g->hung ? "HUNG" : "ok", sVmids.stuck, zombies, g->ring_full + d->ring_full
			+ k->ring_full, g->kjob_busy + d->kjob_busy + k->kjob_busy, g->resets + d->resets + k->resets,
			g->reset_fails + d->reset_fails + k->reset_fails);
		/* a line of its own: report() keeps 512 bytes of a line */
		report("gpu3d: engine DMA: queued %u, emitted %u, timeouts %u, SDMA %s, resets %u (failed %u), ring full %u,"
			" kernel-job slots %u\n", d->queued, d->emitted, d->timeouts, d->dead ? "DEAD" : d->hung ? "HUNG" : "ok",
			d->resets, d->reset_fails, d->ring_full, d->kjob_busy);
		report("gpu3d: engine COMPUTE: %s, queued %u, emitted %u, timeouts %u, ring %s, resets %u (failed %u), ring full"
			" %u, kernel-job slots %u; retired on the EOP IV %u, by the 1 ms poll %u\n", eng_off(E_CMP) ? "off"
			: "offered", k->queued, k->emitted, k->timeouts, k->dead || g->dead ? "DEAD" : k->hung ? "HUNG" : "ok",
			k->resets, k->reset_fails, k->ring_full, k->kjob_busy, k->ret_irq, k->ret_poll);
		unlock();
		return B_OK;
	}
	if (strncmp(cmd, "gpu3d-cmp ", 10) == 0)
		return cmp_loop(cmd + 10);
	if (strcmp(cmd, "gpu3d-banks") == 0)
		return sLock < 0 ? B_NO_INIT : banks_report();
	if (strncmp(cmd, "gpu3d-client ", 13) == 0) {
		if (sLock < 0)
			return B_NO_INIT;
		client_report((uint32)strtoul(cmd + 13, NULL, 0));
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
		st = gfx_kjob(mc, (uint32)v, isBo || *rest == '\0', true, j, &seq);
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
	/* closed clients whose sync points another client keeps alive count as well: reopening gains no memory */
	if (atomic_add(&sClients, 1) >= GPU3D_MAX_CLIENTS || atomic_get(&g3_orphans) >= GPU3D_MAX_CLIENTS) {
		atomic_add(&sClients, -1);
		return B_NO_MEMORY;
	}
	struct client* c = calloc(1, sizeof(*c));
	if (c != NULL && ((c->acct = calloc(1, sizeof(*c->acct))) == NULL
			|| (c->bo_lock = create_sem(1, "gpu3d client")) < 0)) {
		free(c->acct);
		free(c);
		c = NULL;
	}
	if (c == NULL) {
		atomic_add(&sClients, -1);
		return B_NO_MEMORY;
	}
	c->vm.max = MAX_MAPS;
	/* not in CLIENT_INIT: one that failed to copy out runs again, and another thread may have used it meanwhile */
	c->cx[0] = (struct g3ctx){ .live = true, .prio = GPU3D_PRIORITY_NORMAL };
	c->team = team_get_current_team_id();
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

/* the client's VMID, VM (mapping references, tables), deferred BO references, the object: only once no
 * job of it is unfinished */
static void
teardown(struct client* c)
{
	lock();
	/* after the last job bound it; a later IV names no one. Unconditionally, not gpu3d_vmid_put: a reset retires
	 * the lost jobs (their clients may close at once) before it clears the stuck mask, and a put of a stuck VMID
	 * would leave the owner pointing at this freed client (step 10); the stuck bit alone keeps the VMID from being
	 * handed out until the reset finished */
	if (c->vm.vmid >= 1 && c->vm.vmid <= 15 && sVmids.owner[c->vm.vmid] == c)
		sVmids.owner[c->vm.vmid] = NULL;
	g3_acct_close(c->acct);	/* no job of it is left; its last point frees it */
	unlock();
	struct gpu3d_vm_ops o = vm_ops(c);
	gpu3d_vm_fini(&o, &c->vm);	/* the mappings' BO references, the tables */
	if (c->shadow != NULL)
		bo_put(c->shadow);
	for (struct dput* d = c->dputs; d != NULL; ) {
		struct dput* n = d->next;
		lock();
		charge_put(c, d->bo);
		unlock();
		bo_put(d->bo);
		free(d);
		d = n;
	}
	free(c->fences);
	free(c->bos);
	delete_sem(c->bo_lock);
	free(c);
}

/* the last reference: no ioctl of this file runs any more. Queued jobs are cancelled (their points
 * signal); the handles go (their CPU mappings with them); with an emitted job still unfinished the
 * client stays as a zombie (VMID, VM, tables, the BOs the jobs and mappings hold) until the scheduler
 * tears it down after its last job ended: retired, or for a hung job ended by the 2 s timer's L1 reset
 * (spec 6.4 "client exit with jobs in flight"); only after a failed reset (DEAD) does it stay */
static status_t
g3_free(void* cookie)
{
	struct client* c = cookie;
	lock();
	struct client** p = &sClientList;
	while (*p != c)
		p = &(*p)->next;
	*p = c->next;
	c->dying = true;
	for (uint32 i = 0; i < c->nfences; i++)
		if (c->fences[i] != NULL)
			g3_fence_put(c->fences[i]);
	memset(c->fences, 0, c->nfences * sizeof(void*));
	for (uint32 i = 0; i < MAX_CONTEXTS; i++)
		for (int e = 0; e < E_N; e++) {
			if (c->cx[i].qf[e] != NULL)
				g3_fence_put(c->cx[i].qf[e]);
			c->cx[i].qf[e] = NULL;
		}
	unlock();
	while (atomic_get(&c->busy) != 0)	/* a dev command or the scheduler found it before it left the list */
		snooze(1000);
	struct job* cancelled = NULL;
	lock();
	for (uint32 i = 0; i < MAX_CONTEXTS; i++)
		cancel_queue(&c->cx[i], E_N, &cancelled);
	unlock();
	free_jobs(cancelled);
	drain();
	for (uint32 i = 0; i < c->nbos; i++)
		if (c->bos[i] != NULL)
			handle_close(c, (int32)i + 1);
	lock();
	bool zombie = oldest(c) != UINT64_MAX;
	if (zombie) {
		c->zombie = true;
		c->next = sZombies;
		sZombies = c;
	}
	unlock();
	if (!zombie)
		teardown(c);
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
	/* step 7: engine GFX ring 0 and the SUBMIT limits; the VA range (step 6) is the canonical
	 * [AMDGPU_VA_RESERVED_BOTTOM, 2^48 - AMDGPU_VA_RESERVED_TOP), hole included */
	lock();
	i.engine_mask = 1u << GPU3D_ENGINE_GFX | (eng_dead(E_DMA) || eng_off(E_DMA) ? 0 : 1u << GPU3D_ENGINE_DMA)
		| (eng_dead(E_CMP) || eng_off(E_CMP) ? 0 : 1u << GPU3D_ENGINE_COMPUTE);	/* step 13, D18 */
	unlock();
	i.max_chunks = G3S_MAX_CHUNKS;
	i.max_bos = G3S_MAX_BOS;
	i.max_jobs_in_flight = MAX_JOBS;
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

static uint32
mmio_rd(uint32 dword)
{
	return host_rd32(&gHost, dword);
}

/*
 * GPU3D_AMDGPU_INFO (spec 4.1, 4.3; step 11): every query of the 4.3 table through g3i_answer (gpu3d_info.c),
 * from what bring-up read (gHost.g3) and the state below; reserved fields 0, return_size and return_pointer
 * non-zero (amdgpu_kms.c:677), the answer copied out up to return_size bytes. GPUVM_FAULT (step 9) is the
 * client's latched fault (gpu3d_vm_fault; zeros before one). VRAM is the 3D heap; its page-table pool is
 * the kernel's share (Linux's pinned VRAM).
 */
static status_t
amdgpu_info(struct client* c, void* arg, size_t len)
{
	struct gpu3d_amdgpu_info a;
	CIN(a);
	if (a.reserved[0] != 0 || a.reserved[1] != 0 || a.reserved[2] != 0 || a.reserved[3] != 0
		|| a.return_size == 0 || a.return_pointer == 0)
		return B_BAD_VALUE;
	struct g3i_src s = { .hw = &gHost.g3, .rd = mmio_rd };
	lock();
	s.heap = sHeapBytes;
	s.heap_used = (uint64)sHeap.used * B_PAGE_SIZE;
	s.heap_kernel = (uint64)PT_POOL_PAGES * B_PAGE_SIZE;
	s.gtt = sGttCap;
	s.gtt_used = sGttUsed;
	s.dma = !eng_dead(E_DMA) && !eng_off(E_DMA);
	s.cmp = !eng_dead(E_CMP) && !eng_off(E_CMP);
	s.fault_addr = c->fault_addr;
	s.fault_status = c->fault_status;
	unlock();
	uint64 out[G3I_OUT_MAX / 8];
	uint32 n = 0;
	status_t st = g3i_answer(&s, a.query, a.param, out, &n);
	if (st != B_OK)
		return st;
	return cout(a.return_pointer, out, a.return_size < n ? a.return_size : n);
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
		case GPU3D_SUBMIT:		return submit(c, arg, len);
		case GPU3D_CONTEXT_CREATE:	return context_create(c, arg, len);
		case GPU3D_CONTEXT_DESTROY:	return context_destroy(c, arg, len);
		case GPU3D_CONTEXT_QUERY_STATE:	return context_query_state(c, arg, len);
		case GPU3D_CONTEXT_GET_FENCE:	return context_get_fence(c, arg, len);
		case GPU3D_BO_WAIT_IDLE:	return bo_wait_idle(c, arg, len);
		case GPU3D_AMDGPU_INFO:		return amdgpu_info(c, arg, len);
	}
	return B_UNSUPPORTED;	/* AMDGPU_BO_METADATA: step 11 */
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
