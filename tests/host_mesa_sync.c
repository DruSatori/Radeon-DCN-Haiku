/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host self-checks for FENCE_TRANSFER in the Mesa backend's sync provider
 * (mesa/files/src/amd/common/haiku/ac_haiku_sync.c) over the kernel's own fence code (gpu3d_fence.c):
 * gpu3d_ioctl() below stands in for the driver. Mesa's headers are the stand-ins of tests/mesa.
 * Built and run by tools/check_build.sh:
 *   cc -Itests/mesa -Itests/haiku -Iinclude -Isrc/kernel -Imesa/files/src/amd/common/haiku
 *     tests/host_mesa_sync.c mesa/files/src/amd/common/haiku/ac_haiku_sync.c src/kernel/gpu3d_fence.c
 */
#include <errno.h>
#include <stdio.h>

#include "gpu3d_client.h"
#include "gpu3d_fence.h"

static struct g3_fence* sFence[64];	/* handle - 1 */
static ac_drm_device sDev = { .lock = PTHREAD_MUTEX_INITIALIZER };
static struct util_sync_provider* sP;
static int sBad;

static void
check(int ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	sBad += !ok;
}

/* ---- the driver: gpu3d_dev.c's checks are not repeated, the fence code is the kernel's ---- */

static int
fence_ioctl(uint32_t op, void* arg)
{
	switch (op) {
		case GPU3D_FENCE_CREATE: {
			struct gpu3d_fence_create* a = arg;
			int32 i = 0;
			while (sFence[i] != NULL)
				i++;
			sFence[i] = g3_fence_new((a->flags & GPU3D_FENCE_TIMELINE) != 0,
				(a->flags & GPU3D_FENCE_SIGNALED) != 0, a->initial_point);
			a->handle = i + 1;
			return B_OK;
		}
		case GPU3D_FENCE_DESTROY: {
			struct gpu3d_fence_destroy* a = arg;
			g3_fence_put(sFence[a->handle - 1]);
			sFence[a->handle - 1] = NULL;
			return B_OK;
		}
		case GPU3D_FENCE_QUERY: {
			struct gpu3d_fence_query* a = arg;
			for (uint32 i = 0; i < a->count; i++)
				((uint64*)(uintptr_t)a->points)[i] = g3_query(sFence[((int32*)(uintptr_t)a->handles)[i] - 1],
					(a->flags & GPU3D_QUERY_LAST_QUEUED) != 0);
			return B_OK;
		}
		case GPU3D_FENCE_TRANSFER: {
			struct gpu3d_fence_transfer* a = arg;
			return g3_transfer(NULL, sFence[a->dst - 1], a->dst_point, sFence[a->src - 1], a->src_point);
		}
	}
	return B_UNSUPPORTED;
}

int
gpu3d_ioctl(int fd, uint32_t op, void* arg, size_t len)
{
	return gpu3d_set_errno(fence_ioctl(op, arg) == B_OK ? 0 : -EINVAL);
}

int
gpu3d_set_errno(int r)
{
	if (r)
		errno = -r;
	return r;
}

void ac_haiku_device_ref(ac_drm_device* dev) {}
void ac_haiku_device_unref(ac_drm_device* dev) {}
bigtime_t system_time(void) { return 0; }
status_t snooze(bigtime_t us) { return B_OK; }

/* ---- helpers ---- */

static uint32_t
new_sync(void)
{
	uint32_t h = 0;
	sP->create(sP, 0, &h);
	return h;
}

/* a job that signals syncobj h at point, as SUBMIT queues it; g3_sp_complete + g3_sp_put when it is done */
static struct g3_sp*
job(uint32_t h, uint64_t point)
{
	int32_t f = 0;
	struct g3_sp* sp = NULL;
	if (ac_haiku_sync_fence(&sDev, h, point, &f) != 0 || g3_sp_queue(sFence[f - 1], point, &sp) != B_OK)
		return NULL;
	return sp;
}

static void
done(struct g3_sp* sp)
{
	g3_sp_complete(sp);
	g3_sp_put(sp);
}

/* binary: 1 when signalled; timeline: the signalled point */
static uint64_t
value(uint32_t h)
{
	uint64_t v = ~0ull;
	sP->query(sP, &h, &v, 1, 0);
	return v;
}

/* ---- cases ---- */

/* the calls of Mesa's vk_drm_syncobj_transfer_payloads() for two waits: each into a temporary timeline at points 1
 * and 2, that timeline at point 0 into each signal, then the timeline destroyed */
static void
merge_case(int first)
{
	uint32_t wait[2] = { new_sync(), new_sync() }, tmp = new_sync(), bin = new_sync(), line = new_sync();
	struct g3_sp* sp[2] = { job(wait[0], 0), job(wait[1], 0) };
	bool ok = sP->transfer(sP, tmp, 1, wait[0], 0, 0) == 0 && sP->transfer(sP, tmp, 2, wait[1], 0, 0) == 0
		&& sP->transfer(sP, bin, 0, tmp, 0, 0) == 0 && sP->transfer(sP, line, 9, tmp, 0, 0) == 0
		&& sP->destroy(sP, tmp) == 0;
	check(ok && value(bin) == 0 && value(line) == 0, "two waits merged: nothing signalled while both jobs run");
	done(sp[first]);
	check(ok && value(bin) == 0 && value(line) == 0, first == 0 ? "two waits merged: nor when only the first is done"
		: "two waits merged: nor when only the second is done");
	done(sp[!first]);
	check(ok && value(bin) == 1 && value(line) == 9, "two waits merged: signalled when both are done");
	sP->destroy(sP, wait[0]);
	sP->destroy(sP, wait[1]);
	sP->destroy(sP, bin);
	sP->destroy(sP, line);
}

static void
point_cases(void)
{
	uint32_t src = new_sync(), at2 = new_sync(), all = new_sync(), late = new_sync();
	struct g3_sp* sp[3] = { job(src, 1), job(src, 2), job(src, 3) };
	bool ok = sP->transfer(sP, at2, 0, src, 2, 0) == 0 && sP->transfer(sP, all, 0, src, 0, 0) == 0;
	done(sp[0]);
	ok &= value(at2) == 0 && value(all) == 0;
	done(sp[1]);
	ok &= value(at2) == 1 && value(all) == 0;
	done(sp[2]);
	ok &= value(all) == 1 && sP->transfer(sP, late, 0, src, 0, 0) == 0 && value(late) == 1;
	check(ok, "timeline source with 3 points: point 2 waits for 2, point 0 for all three, at once when they are done");

	uint32_t none = new_sync(), dst = new_sync();
	int32_t f;
	ok = ac_haiku_sync_fence(&sDev, none, 1, &f) == 0;	/* a wait before any submit makes it a timeline */
	ok &= sP->transfer(sP, dst, 0, none, 0, 0) == -EINVAL && errno == EINVAL && value(dst) == 0;
	check(ok, "timeline source with nothing queued: point 0 is EINVAL, as in DRM");

	const uint32_t h[6] = { src, at2, all, late, none, dst };
	for (int i = 0; i < 6; i++)
		sP->destroy(sP, h[i]);
}

int
main(void)
{
	sP = ac_haiku_sync_provider_create(&sDev);
	merge_case(0);
	merge_case(1);
	point_cases();
	check(g3_live == 0, "every fence, point and transfer node freed");
	ac_haiku_sync_fini(&sDev);
	printf("host mesa sync: %s (%d failed)\n", sBad == 0 ? "PASS" : "FAIL", sBad);
	return sBad != 0;
}
