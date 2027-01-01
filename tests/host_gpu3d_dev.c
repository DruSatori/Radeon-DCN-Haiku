/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-checks for the ioctls of gpu3d_dev.c, included whole, on stand-ins for the kernel (tests/haiku and
 * below): a reply that cannot be copied out while another thread of the client uses the guessed handle, and wait
 * times near INT64_MAX. No GPU: what would reach one aborts. One thread: the "other thread" runs inside the failing
 * user_memcpy, where the driver holds no lock.
 * Built and run by tools/check_build.sh (-fwrapv as the driver):
 *   cc -fwrapv -Iinclude -Isrc/kernel -Itests/haiku tests/host_gpu3d_dev.c src/kernel/gpu3d_fence.c
 *     src/kernel/gpu3d_heap.c src/kernel/gpu3d_vm.c src/kernel/gpu3d_submit.c src/kernel/gpu3d_ring.c src/kernel/gpu3d_info.c
 *     src/kernel/gfx_ring.c src/kernel/gfx_fw.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "host.h"

static int
unreached(const char* what)
{
	printf("FAIL reached %s\n", what);
	exit(1);
}

#define cmp_hqd_error(...)	unreached("cmp_hqd_error")
#define cmp_kjob(...)		unreached("cmp_kjob")
#define cmp_live(...)		false
#define cmp_ring_hang(...)	unreached("cmp_ring_hang")
#define cmp_ring_stopped(...)	unreached("cmp_ring_stopped")
#define cmp_scratch(...)	unreached("cmp_scratch")
#define cmp_seq_done(...)	unreached("cmp_seq_done")
#define cmp_vmjob(...)		unreached("cmp_vmjob")
#define gfx_kjob(...)		unreached("gfx_kjob")
#define gfx_reset(...)		unreached("gfx_reset")
#define gfx_ring_hang(...)	unreached("gfx_ring_hang")
#define gfx_seq_done(...)	unreached("gfx_seq_done")
#define gfx_vm_fault_poll(...)	unreached("gfx_vm_fault_poll")
#define gfx_vm_fault_status(...)	unreached("gfx_vm_fault_status")
#define gfx_vmjob(...)		unreached("gfx_vmjob")
#define sdma_reset(...)		unreached("sdma_reset")
#define sdma_ring_hang(...)	unreached("sdma_ring_hang")
#define sdma_seq_done(...)	unreached("sdma_seq_done")
#define sdma_vmjob(...)		unreached("sdma_vmjob")
#define host_rd32(...)		unreached("host_rd32")
#define host_run_banked_rd32(...)	unreached("host_run_banked_rd32")
#define create_area(...)	unreached("create_area")
#define delete_area(...)	unreached("delete_area")
#define get_area_info(...)	unreached("get_area_info")
#define get_memory_map(...)	unreached("get_memory_map")
#define get_system_info(...)	((void)unreached("get_system_info"), si.max_pages = 0)
#define lock_memory_etc(...)	unreached("lock_memory_etc")
#define unlock_memory_etc(...)	unreached("unlock_memory_etc")
#define map_physical_memory(...)	unreached("map_physical_memory")
#define spawn_kernel_thread(fn, ...)	((void)(fn), unreached("spawn_kernel_thread"))
#define resume_thread(...)	unreached("resume_thread")
#define wait_for_thread(...)	unreached("wait_for_thread")
#define __asm__			/* sfence: the build host may not be an x86 */
#define __volatile__(...)
#include "../src/kernel/gpu3d_dev.c"
#undef __asm__
#undef __volatile__

struct host gHost;

/* ---- the kernel ---- */

static int32 sSemCount[256], sSems;
static bigtime_t sTimeout;	/* of the last acquire_sem_etc */
static uint8* sUser;		/* a page in the driver's user address range (an arm64 Linux host's stack is not) */
static bool sBadOut;		/* the next user_memcpy to it fails, after sOther() ran */
static void (*sOther)(void);

sem_id
create_sem(int32 count, const char* name)
{
	sSemCount[sSems] = count;
	return sSems++;
}

status_t delete_sem(sem_id sem) { return B_OK; }

status_t
acquire_sem(sem_id sem)
{
	if (--sSemCount[sem] < 0)
		unreached("a deadlock");
	return B_OK;
}

/* a wait that would block ends at once: timed out if its time is past, else interrupted */
status_t
acquire_sem_etc(sem_id sem, int32 count, uint32 flags, bigtime_t timeout)
{
	sTimeout = timeout;
	return (flags & B_ABSOLUTE_TIMEOUT) != 0 && timeout <= system_time() ? B_TIMED_OUT : B_INTERRUPTED;
}

status_t
release_sem(sem_id sem)
{
	sSemCount[sem]++;
	return B_OK;
}

status_t release_sem_etc(sem_id sem, int32 count, uint32 flags) { return B_OK; }

int32
atomic_add(int32* value, int32 add)
{
	*value += add;
	return *value - add;
}

int32 atomic_get(int32* value) { return *value; }
void atomic_set(int32* value, int32 to) { *value = to; }

int32
atomic_test_and_set(int32* value, int32 to, int32 from)
{
	int32 old = *value;
	if (old == from)
		*value = to;
	return old;
}

bigtime_t system_time(void) { return 1000000; }
status_t snooze(bigtime_t us) { return B_OK; }
team_id team_get_current_team_id(void) { return 2; }
unsigned int secure_random_value(void) { static unsigned int v; return ++v; }
void report(const char* fmt, ...) {}
status_t devfs_rescan_driver(const char* name) { return unreached("devfs_rescan_driver"); }
status_t vm_change_clones_to_null_areas(area_id area) { return unreached("vm_change_clones_to_null_areas"); }
status_t vm_delete_area(team_id team, area_id area, bool kernel) { return unreached("vm_delete_area"); }

area_id
vm_clone_area(team_id team, const char* name, void** address, uint32 spec, uint32 protection, uint32 mapping,
	area_id source, bool kernel)
{
	return unreached("vm_clone_area");
}

status_t
user_memcpy(void* to, const void* from, size_t size)
{
	if (to != sUser || !sBadOut) {
		memcpy(to, from, size);
		return B_OK;
	}
	sBadOut = false;
	sOther();
	return B_BAD_ADDRESS;
}

/* ---- helpers ---- */

static int sBad;
static struct client* sC;
static int32 sH;		/* what the other thread saw or made */
static status_t sSt;
static struct g3_fence* sF;

static void
check(int ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	sBad += !ok;
}

/* the ioctl; fail: its reply cannot be copied out */
static status_t
io(uint32 op, void* arg, size_t len, bool fail)
{
	uint8 saved[256];	/* the other thread's calls use the page too */
	memcpy(saved, sUser, sizeof(saved));
	memcpy(sUser, arg, len);
	sBadOut = fail;
	status_t st = g3_control(sC, op, sUser, len);
	sBadOut = false;
	memcpy(arg, sUser, len);
	memcpy(sUser, saved, sizeof(saved));
	return st;
}

static status_t
init(bool fail)
{
	struct gpu3d_client_init ci = { .api_version = GPU3D_API_VERSION, .features_requested = GPU3D_FEAT_FENCE_SHARE };
	return io(GPU3D_CLIENT_INIT, &ci, sizeof(ci), fail);
}

static void
start(void)
{
	void* cookie = NULL;
	g3_open("", 0, &cookie);
	sC = cookie;
}

/* FENCE_CREATE (token 0) or FENCE_IMPORT; the handle, or 0 with sSt */
static int32
fence(uint64 token, bool fail)
{
	struct gpu3d_fence_create a = { .flags = GPU3D_FENCE_TIMELINE };
	struct gpu3d_fence_import i = { .share_id = token };
	status_t st = token != 0 ? io(GPU3D_FENCE_IMPORT, &i, sizeof(i), fail)
		: io(GPU3D_FENCE_CREATE, &a, sizeof(a), fail);
	if (fail)
		sSt = st;
	return st != B_OK ? 0 : token != 0 ? i.handle : a.handle;
}

static status_t
destroy(int32 h)
{
	struct gpu3d_fence_destroy d = { h, 0 };
	return io(GPU3D_FENCE_DESTROY, &d, sizeof(d), false);
}

static int32
context(bool fail)
{
	struct gpu3d_context_create a = { .priority = GPU3D_PRIORITY_NORMAL };
	status_t st = io(GPU3D_CONTEXT_CREATE, &a, sizeof(a), fail);
	if (fail)
		sSt = st;
	return st == B_OK ? a.handle : 0;
}

static status_t
context_fence(int32 x)
{
	struct gpu3d_context_get_fence g = { .context = x, .engine = GPU3D_ENGINE_GFX };
	return io(GPU3D_CONTEXT_GET_FENCE, &g, sizeof(g), false);
}

/* ---- the other thread: it guesses the handle that is being copied out ---- */

/* two references of the test's own, so that a put too many shows and frees nothing */
static void
other_destroys(void)
{
	sF = h_get(sC->fences, sC->nfences, sH);
	g3_fence_get(sF);
	g3_fence_get(sF);
	sBad += destroy(sH) != B_OK;
}

static void
other_destroys_and_creates(void)
{
	other_destroys();
	sH = fence(0, false);
}

static void
other_uses_context(void)
{
	context_fence(1);
}

static void
other_replaces_context(void)
{
	struct gpu3d_context_destroy d = { 1, 0 };
	io(GPU3D_CONTEXT_DESTROY, &d, sizeof(d), false);
	sH = context(false);
}

static void
other_uses_default_context(void)
{
	context_fence(0);
}

static void other_sleeps(void) {}

/* ---- cases ---- */

static void
fence_cases(bool import)
{
	const char* what = import ? "FENCE_IMPORT" : "FENCE_CREATE";
	char line[200];
	int32 live = g3_live;
	start();
	init(false);
	uint64 token = 0;
	int32 own = 0;
	if (import) {
		own = fence(0, false);
		struct gpu3d_fence_export e = { .handle = own };
		io(GPU3D_FENCE_EXPORT, &e, sizeof(e), false);
		token = e.share_id;
	}
	int32 refs = 2 + import, next = own + 1;

	sOther = other_sleeps;
	fence(token, true);
	snprintf(line, sizeof(line), "%s: a reply that cannot be copied out leaves no handle", what);
	check(sSt == B_BAD_ADDRESS && h_get(sC->fences, sC->nfences, next) == NULL, line);

	sH = next;
	sOther = other_destroys;
	fence(token, true);
	snprintf(line, sizeof(line), "%s: destroyed by another thread meanwhile: its reference is dropped once", what);
	check(sSt == B_BAD_ADDRESS && sF->ref == refs, line);
	sF->ref = 1 + import;	/* whatever happened, the test's are gone and the last is put */
	g3_fence_put(sF);

	sH = next;
	sOther = other_destroys_and_creates;
	fence(token, true);
	snprintf(line, sizeof(line), "%s: and the handle is another fence's by then: that one stays", what);
	check(sSt == B_BAD_ADDRESS && sF->ref == refs && sH == next && destroy(sH) == B_OK, line);
	sF->ref = 1 + import;
	g3_fence_put(sF);
	g3_free(sC);
	snprintf(line, sizeof(line), "%s: no fence left after the close", what);
	check(g3_live == live, line);
}

static void
context_cases(void)
{
	int32 live = g3_live;
	start();
	init(false);
	sOther = other_uses_context;
	context(true);
	check(sSt == B_BAD_ADDRESS && context(false) == 1 && context_fence(1) == B_OK,
		"CONTEXT_CREATE: a reply that cannot be copied out leaves the slot free");
	g3_free(sC);
	check(g3_live == live, "CONTEXT_CREATE: used by another thread meanwhile: no timeline lost");

	start();
	init(false);
	sH = 0;
	sOther = other_replaces_context;
	context(true);
	check(sSt == B_BAD_ADDRESS && sH != 0 && context_fence(sH) == B_OK,
		"CONTEXT_CREATE: a context another thread made meanwhile stays");
	g3_free(sC);
}

static void
init_case(void)
{
	int32 live = g3_live;
	start();
	sOther = other_uses_default_context;
	check(init(true) == B_BAD_ADDRESS && context_fence(0) == B_NO_INIT && init(false) == B_OK
		&& context_fence(0) == B_OK, "CLIENT_INIT: again after a reply that could not be copied out");
	g3_free(sC);
	check(g3_live == live, "CLIENT_INIT: the default context used by another thread meanwhile: no timeline lost");
}

static void
time_cases(void)
{
	static const struct {
		int64 ns;
		bigtime_t us;
	} t[] = { { INT64_MAX - 1, INT64_MAX / 1000 + 1 }, { INT64_MAX - 998, INT64_MAX / 1000 },
		{ INT64_MAX - 999, INT64_MAX / 1000 }, { 2000000001, 2000001 }, { 2000000000, 2000000 } };
	start();
	init(false);
	int32 h = fence(0, false);
	struct bo b = { .ref = 1, .jobs = 1 };	/* busy for good */
	lock();
	int32 bh = handle_add(sC, &b);
	unlock();
	bool wait = bh != 0, idle = bh != 0;
	for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		int32* handle = (int32*)(sUser + 2048);
		uint64* point = (uint64*)(sUser + 3072);
		*handle = h;
		*point = 1;
		struct gpu3d_fence_wait w = { (addr_t)handle, (addr_t)point, 1, GPU3D_WAIT_FOR_SUBMIT, t[i].ns, 0, 0 };
		sTimeout = -1;
		wait &= io(GPU3D_FENCE_WAIT, &w, sizeof(w), false) == B_INTERRUPTED && sTimeout == t[i].us;
		struct gpu3d_bo_wait_idle a = { .handle = bh, .flags = GPU3D_CPU_ACCESS_READ, .abs_timeout_ns = t[i].ns };
		sTimeout = -1;
		idle &= io(GPU3D_BO_WAIT_IDLE, &a, sizeof(a), false) == B_INTERRUPTED && sTimeout == t[i].us;
	}
	check(wait, "FENCE_WAIT: times up to INT64_MAX - 1 ns are in the future, rounded up to us");
	check(idle, "BO_WAIT_IDLE: the same");
	b.ref = 2;	/* on the stack: the close must not free it */
	b.jobs = 0;
	g3_free(sC);
}

int
main(void)
{
	sUser = mmap((void*)0x200000000, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (sUser == MAP_FAILED || (addr_t)sUser > USER_HI)
		unreached("a host without a low page");
	gHost.user_dma = true;
	sLock = create_sem(1, "gpu3d");
	sSchedSem = create_sem(0, "");
	sSpaceSem = create_sem(0, "");
	sIdleSem = create_sem(0, "");
	sHeapBytes = sRamBytes = 1 << 30;
	fence_cases(false);
	fence_cases(true);
	context_cases();
	init_case();
	time_cases();
	printf("host gpu3d dev: %s (%d failed)\n", sBad == 0 ? "PASS" : "FAIL", sBad);
	return sBad != 0;
}
