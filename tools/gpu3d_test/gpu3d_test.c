/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (the PM4 and SDMA packets follow Linux's nvd.h, sdma_v6_0_0_pkt_open.h and sdma_v6_0.c)
 *
 * gpu3d_test: the userland side of docs/3D-KERNEL-INTERFACE.md steps 2, 4, 5, 6 and 7 on the box. Opens the
 * first /dev/gpu/radeon_dcn_* node (or the one named last on the command line).
 *   info          GET_INFO: the fields and the 128 bytes
 *   cycles <n>    n x (open, CLIENT_INIT, close); every id nonzero and new
 *   neg           the error contract: unknown ioctl, a graphics-node op, ops before CLIENT_INIT,
 *                 bad lengths, flags, reserved, versions, CLIENT_INIT twice, two clients in one team
 *   hold <s>      one client open and initialised for s seconds (run beside another instance)
 *   fence         step 4: semantics and errors, timeouts within 5 %, any/all, 1000 waiter threads,
 *                 export/import across two teams, destroy with waiters, fences signalled by GPU jobs
 *                 through the CP EOP interrupt (and one by the 1 ms poll), no leak
 *   bo            step 5: zero fill, a kernel WRITE_DATA job into a device BO read by the client, the
 *                 stale mapping (and a clone of it) faults from a second thread after close, a second
 *                 client gets the same pages zeroed, export/import across teams (device and system)
 *   bo-neg        step 5: the BO ioctls' input validation, caps, IMPORT_AREA
 *   vm            step 6: a VRAM BO mapped at X and a GTT BO at Y (high half); a kernel job runs the IB
 *                 at X in the client's VM and writes a pattern through Y; no leak
 *   vm-iso        step 6: two clients, different data at the same VAs, each job reads only its own
 *   vm-fault      step 6: a write to an unmapped VA faults with the client's VMID and the address, the
 *                 next jobs run; after UNMAP a write to the old VA faults (the TLB was flushed)
 *   vm-neg        step 6: VA_OP's validation and the IB check of gpu3d-vm
 *   hostile [N|N+|chain|wait]  step 7, U1: user IBs (gpu3d-vm) that write privileged registers, read
 *                 unmapped or VMID-0 memory, run a nested IB at VMID 0, chain out of their mapping,
 *                 wait forever; registers read back with gfx_survey -r (next to this binary)
 *   hostile-submit [...]  the same through SUBMIT
 *   submit        step 7, the milestone part 1: a WRITE_DATA IB through SUBMIT with a signal point,
 *                 FENCE_WAIT, the pattern; the user fence; a wait point; a dependency job; no leak
 *   submit-neg    step 7: the rows of spec 7.4 through the ioctl, row 10's limit, a lost context
 *   submit-loop <n>  step 7: n jobs through SUBMIT (100000 for the exit test)
 *   bank-carry    step 7, U1: a user IB's SH_MEM_CONFIG/BASES writes land in its VMID's bank; the next
 *                 client given that VMID finds the driver's values again (the restore IB of every job)
 *   ctx           step 8: CONTEXT_CREATE/DESTROY/QUERY_STATE/GET_FENCE, chains between two contexts and two
 *                 clients, a destroyed context's queued job, the state after a VM fault
 *   wait-idle     step 8: BO_WAIT_IDLE on listed, user-fence, unlisted and VM_ALWAYS_VALID BOs, timeouts
 *   cap-map       step 8 (review K2): the per-client cap counts BOs a mapping keeps alive after BO_CLOSE
 *   handles       4096 fence and 4000 BO handles of one client: create/map/close timed per 512 (flat: O(1)),
 *                 the 4097th refused, freed handles reused lowest first, no leak
 *   soak <s> [clients [depth]]  step 8 exit test: clients teams (default 8) for s seconds (see cmd_soak); a
 *                 hang injected beside it (hang-child, then kill -9) must be recovered by L1, the children re-open
 *   hang-matrix <n>  step 9: n x (A's infinite WAIT_REG_MEM: LOST|GUILTY|RESET within about 2 s; B's emitted job:
 *                 LOST|INNOCENT; C's queued and new jobs run; one L1 reset; no frame missed); no leak
 *   hang-kill     step 9: a child team killed (SIGKILL) with its job hung on the ring: zombie, reset, teardown,
 *                 the engine alive, no leak
 *   hostile-submit: a case that hangs the CP is reset by L1 (step 9) and the next case runs
 *   dma           step 10: a 64 KiB copy BO to BO through SUBMIT on engine DMA, fence wait, user fence, the (context,
 *                 DMA) timeline; 256 copies back to back; a DMA dependency job; no leak
 *   dma-xeng <n>  step 10: n rounds of GFX write -> DMA copy -> GFX copy ordered only by wait points
 *   dma-neg       step 10: the DMA rows of 7.4 (ring, 256-byte IB alignment, ...), row 10 on DMA, a DMA VM fault
 *   dma-hang <n>  step 10: n x (A's infinite POLL_REGMEM on DMA: LOST|GUILTY|RESET; B's DMA job INNOCENT; C's GFX
 *                 job runs during the hang, its queued and new DMA jobs after the SDMA reset); no leak
 *   dma-inject    step 10: one hung DMA job beside a soak
 *   dma-hostile [N|N+]  step 10, U1 for SDMA: SRBM_WRITE to privileged registers, POLL_REGMEM of one, a
 *                 VM_INVALIDATION, COPY/WRITE through unmapped and FB MC addresses, from user DMA IBs
 *   amdgpu-info   step 11: every GPU3D_AMDGPU_INFO query decoded as ac_gpu_info.c does, checked against GET_INFO,
 *                 gfx_survey -r (GB_ADDR_CONFIG), the firmware files (FW_VERSION) and system_time (TIMESTAMP)
 *   sched-cpu <s> step 10: the gpu3d scheduler thread's CPU over s seconds
 *   soak <s> [clients [depth [engines]]]: engines bit 0 (default 1): each batch adds a DMA copy waiting on its GFX
 *                 jobs; bit 1 (step 13): a COMPUTE COPY_DATA of them after that (engines 3: both)
 *   cmp           step 13 C4 (gpu3d_user_compute true): WRITE_DATA and COPY_DATA IBs through SUBMIT on engine COMPUTE,
 *                 the (context, COMPUTE) timeline, user fence, 256 jobs back to back, a dependency job; no leak
 *   cmp-xeng <n>  step 13: n rounds of GFX write -> COMPUTE copy -> GFX copy (-> DMA copy) ordered by wait points
 *   cmp-hang <n>  step 13: n x (A's infinite WAIT_REG_MEM on COMPUTE: LOST|GUILTY|RESET; B's COMPUTE job and D's GFX
 *                 job on the ring at the whole-CP reset LOST|INNOCENT (D20); C's GFX job runs during the hang, its
 *                 queued and new COMPUTE jobs after it); no leak
 *   cmp-ib / cmp-ib-time <n> <kib>  step 13 D19: a legitimate chained compute IB runs (the kernel's checked,
 *                 flattened copy), also when rewritten after SUBMIT; n compute SUBMITs of a kib-KiB IB, timed
 *   cmp-hostile [N|N+|N-M]  step 13 C5, U1 for the MEC: privileged register writes, privileged reads, VMID-0 /
 *                 FB-aperture writes, nested, PRIV and chained IBs from user COMPUTE IBs; STOPs at the first effect
 *                 (D19). 0.3.0-23: a RELEASE_MEM fault that stops the HQD leaves its own context LOST|GUILTY|RESET
 *                 and the next case's priming job (another client) runs at once, not blamed.
 *                 cmp-hostile-gfx runs the same cases on engine GFX
 *   cmp-bank-carry  bank-carry with client B's job on COMPUTE (the restore IB on the compute ring)
 *   cmp-hang-kill, hang-kill3, hang-kill-gd  hang-kill with the child's hung job on COMPUTE, on all three engines,
 *                 or on GFX and DMA; cmp-inject: dma-inject on COMPUTE (beside a soak)
 * fence, bo, vm*, hostile, submit* and hang* use the dev commands gpu3d, gpu3d-fence, gpu3d-bo, gpu3d-vm
 * and gpu3d-client of /dev/misc/radeon_dcn (root); gpu3d-fence, -bo and -vm need the driver setting gpu3d_debug true
 * (else NOT RUN, exit status 2).
 * Exit status 0: every check passed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <image.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gpu3d_amdgpu.h"
/* AMDGPU_INFO structures and ids (amdgpu-info, neg): the vendored Linux header, or Mesa's copy */
#ifndef AMDGPU_DRM_H_PATH
#define AMDGPU_DRM_H_PATH "../../upstream/linux/include/uapi/drm/amdgpu_drm.h"
#endif
#include AMDGPU_DRM_H_PATH

static char sNode[B_PATH_NAME_LENGTH];
static int sBad;

static status_t
io(int fd, uint32 op, void* buf, size_t len)
{
	return ioctl(fd, op, buf, len) < 0 ? errno : B_OK;
}

static void
expect(const char* what, status_t got, status_t want)
{
	printf("%s %s: %s (0x%08x)\n", got == want ? "ok  " : "FAIL", what, strerror(got), (uint32)got);
	sBad += got != want;
}

static bool
find_node(const char* arg)
{
	if (arg != NULL) {
		strlcpy(sNode, arg, sizeof(sNode));
		return true;
	}
	DIR* d = opendir("/dev/gpu");
	struct dirent* e;
	while (d != NULL && (e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, "radeon_dcn_", 11) == 0) {
			snprintf(sNode, sizeof(sNode), "/dev/gpu/%s", e->d_name);
			closedir(d);
			return true;
		}
	}
	if (d != NULL)
		closedir(d);
	fprintf(stderr, "no /dev/gpu/radeon_dcn_* node\n");
	return false;
}

static int
open_node(void)
{
	int fd = open(sNode, O_RDWR);
	if (fd < 0)
		fprintf(stderr, "open %s: %s\n", sNode, strerror(errno));
	return fd;
}

static status_t
init(int fd, uint32* id)
{
	struct gpu3d_client_init ci;
	memset(&ci, 0, sizeof(ci));
	ci.api_version = GPU3D_API_VERSION;
	ci.features_requested = ~0ull;
	status_t st = io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci));
	*id = st == B_OK ? ci.client_id : 0;
	if (st == B_OK && (ci.kernel_api_version != GPU3D_API_VERSION || ci.client_id == 0))
		return B_ERROR;
	return st;
}

static int
cmd_info(void)
{
	struct gpu3d_info i;
	int fd = open_node();
	if (fd < 0)
		return 1;
	memset(&i, 0xa5, sizeof(i));
	status_t st = io(fd, GPU3D_GET_INFO, &i, sizeof(i));
	close(fd);
	expect("GET_INFO", st, B_OK);
	if (st != B_OK)
		return 1;
	printf("%s: api_version %u driver_id %u driver_version %u page_size %u features 0x%llx\n", sNode,
		i.api_version, i.driver_id, i.driver_version, i.page_size, (unsigned long long)i.features);
	printf("  engine_mask 0x%x domain_mask 0x%x domain_size %llu %llu va 0x%llx-0x%llx\n", i.engine_mask,
		i.domain_mask, (unsigned long long)i.domain_size[0], (unsigned long long)i.domain_size[1],
		(unsigned long long)i.va_start, (unsigned long long)i.va_end);
	printf("  pci %04x:%04x rev %02x location %06x; max chunks %u bos %u sync points %u jobs %u\n",
		i.pci_vendor, i.pci_device, i.pci_revision, i.pci_location, i.max_chunks, i.max_bos,
		i.max_sync_points, i.max_jobs_in_flight);
	const uint8* b = (const uint8*)&i;
	for (size_t k = 0; k < sizeof(i); k++)
		printf("%02x%s", b[k], k % 16 == 15 ? "\n" : " ");
	bool ok = i.api_version == GPU3D_API_VERSION && i.driver_id == GPU3D_DRIVER_AMDGPU
		&& i.driver_version == GPU3D_AMDGPU_API_VERSION && i.pci_vendor == 0x1002
		&& i.reserved[0] == 0 && i.reserved[3] == 0;
	expect("GET_INFO fields (api, driver, vendor, reserved 0)", ok ? B_OK : B_ERROR, B_OK);
	return sBad != 0;
}

static int
cmd_cycles(long n)
{
	uint32 last = 0, id;
	long bad = 0;
	for (long k = 0; k < n; k++) {
		int fd = open_node();
		if (fd < 0)
			return 1;
		status_t st = init(fd, &id);
		close(fd);
		if (st != B_OK || id == last) {
			if (bad++ < 10)
				printf("FAIL cycle %ld: %s, id %u (last %u)\n", k, strerror(st), id, last);
		}
		last = id;
	}
	printf("%s %ld open/CLIENT_INIT/close cycles, %ld failed, last client_id %u\n",
		bad == 0 ? "ok  " : "FAIL", n, bad, last);
	return bad != 0;
}

static int
cmd_neg(void)
{
	struct gpu3d_info i;
	struct gpu3d_client_init ci;
	struct gpu3d_context_create cc;
	int fd = open_node(), fd2 = open_node();
	uint32 id1, id2;
	if (fd < 0 || fd2 < 0)
		return 1;
	/* the driver returns B_DEV_INVALID_IOCTL; the VFS hands it to userland as ENOTTY (fd.cpp
	 * fd_ioctl, POSIX) */
	expect("unknown ioctl (GPU3D_OP_BASE + 0xff)", io(fd, GPU3D_OP_BASE + 0xff, &i, sizeof(i)), ENOTTY);
	expect("a virtgpu op on this node", io(fd, GPU3D_OP_VIRTGPU, &i, sizeof(i)), ENOTTY);
	expect("a graphics-node op (B_DEVICE_OP_CODES_END + 0x100)", io(fd, B_DEVICE_OP_CODES_END + 0x100,
		&i, sizeof(i)), ENOTTY);
	expect("GET_INFO with length 127", io(fd, GPU3D_GET_INFO, &i, sizeof(i) - 1), B_BAD_VALUE);
	expect("GET_INFO to a bad address", io(fd, GPU3D_GET_INFO, (void*)16, sizeof(i)), B_BAD_ADDRESS);
	memset(&cc, 0, sizeof(cc));
	expect("CONTEXT_CREATE before CLIENT_INIT", io(fd, GPU3D_CONTEXT_CREATE, &cc, sizeof(cc)), B_NO_INIT);
	expect("SUBMIT before CLIENT_INIT", io(fd, GPU3D_SUBMIT, NULL, 0), B_NO_INIT);
	expect("AMDGPU_INFO before CLIENT_INIT", io(fd, GPU3D_AMDGPU_INFO, NULL, 0), B_NO_INIT);
	memset(&ci, 0, sizeof(ci));
	ci.api_version = GPU3D_API_VERSION + 1;
	expect("CLIENT_INIT newer api_version", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.api_version = 0;
	expect("CLIENT_INIT api_version 0", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.api_version = GPU3D_API_VERSION;
	ci.flags = 1;
	expect("CLIENT_INIT flags 1", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.flags = 0;
	ci.reserved[1] = 1;
	expect("CLIENT_INIT reserved set", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.reserved[1] = 0;
	expect("CLIENT_INIT length 40", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci) - 8), B_BAD_VALUE);
	expect("CLIENT_INIT from a bad address", io(fd, GPU3D_CLIENT_INIT, (void*)16, sizeof(ci)),
		B_BAD_ADDRESS);
	expect("CLIENT_INIT (client 1)", init(fd, &id1), B_OK);
	expect("CLIENT_INIT again", init(fd, &id2), B_NOT_ALLOWED);
	expect("CONTEXT_CREATE after CLIENT_INIT (step 8)", io(fd, GPU3D_CONTEXT_CREATE, &cc, sizeof(cc)), B_OK);
	struct gpu3d_amdgpu_info ai;
	uint64 fl[2] = { ~0ull, ~0ull };
	expect("AMDGPU_INFO with length 128", io(fd, GPU3D_AMDGPU_INFO, &i, sizeof(i)), B_BAD_VALUE);
	memset(&ai, 0, sizeof(ai));
	ai.return_pointer = (addr_t)fl;
	ai.return_size = sizeof(fl);
	ai.query = AMDGPU_INFO_SENSOR;	/* step 11: answered queries are amdgpu-info's; SENSOR is not one */
	ai.param[0] = 1;
	expect("AMDGPU_INFO SENSOR (not answered)", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_UNSUPPORTED);
	ai.param[0] = 0;
	ai.query = AMDGPU_INFO_DEV_INFO;
	ai.return_size = 0;
	expect("AMDGPU_INFO DEV_INFO with return_size 0", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.return_size = sizeof(fl);
	ai.return_pointer = 0;
	expect("AMDGPU_INFO DEV_INFO with return_pointer 0", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.return_pointer = (addr_t)fl;
	ai.param[2] = 1;
	expect("AMDGPU_INFO DEV_INFO with a param set", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.param[2] = 0;
	expect("AMDGPU_INFO DEV_INFO truncated to 16 bytes", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_OK);
	ai.return_pointer = 0x1000;	/* below the user range */
	expect("AMDGPU_INFO DEV_INFO to a bad address", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_ADDRESS);
	ai.return_pointer = (addr_t)fl;
	ai.query = AMDGPU_INFO_READ_MMR_REG;
	ai.param[0] = 0x263d;	/* CC_RB_BACKEND_DISABLE: Mesa reads it only before GFX9; not in the allow-list */
	ai.param[1] = 1;
	ai.param[2] = 0xffffffff;
	expect("AMDGPU_INFO READ_MMR_REG of CC_RB_BACKEND_DISABLE", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_NOT_ALLOWED);
	ai.param[0] = 0x2000;	/* GRBM_CNTL: writable, readable, not a status register */
	expect("AMDGPU_INFO READ_MMR_REG of GRBM_CNTL", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_NOT_ALLOWED);
	ai.param[0] = 0x263e;
	ai.param[3] = 1;
	expect("AMDGPU_INFO READ_MMR_REG with flags 1", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.param[3] = 0;
	ai.param[2] = 4;	/* SE 4 */
	expect("AMDGPU_INFO READ_MMR_REG of SE 4", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.param[2] = 0xffffffff;
	ai.param[1] = 129;
	expect("AMDGPU_INFO READ_MMR_REG of 129 registers", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.param[1] = 1;
	expect("AMDGPU_INFO READ_MMR_REG of GB_ADDR_CONFIG", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_OK);
	ai.query = AMDGPU_INFO_HW_IP_INFO;
	ai.param[0] = AMDGPU_HW_IP_NUM;
	ai.param[1] = ai.param[2] = 0;
	expect("AMDGPU_INFO HW_IP_INFO type 10", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.query = AMDGPU_INFO_FW_VERSION;
	ai.param[0] = AMDGPU_INFO_FW_GFX_ME;
	ai.param[1] = 1;
	expect("AMDGPU_INFO FW_VERSION ip_instance 1", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.param[0] = ai.param[1] = 0;
	memset(fl, 0xff, sizeof(fl));
	ai.query = 0x23;
	ai.param[1] = 1;
	expect("AMDGPU_INFO GPUVM_FAULT with a param set", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.param[1] = 0;
	ai.reserved[3] = 1;
	expect("AMDGPU_INFO GPUVM_FAULT with reserved set", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_VALUE);
	ai.reserved[3] = 0;
	ai.return_pointer = 16;
	expect("AMDGPU_INFO GPUVM_FAULT to a bad address", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_BAD_ADDRESS);
	ai.return_pointer = (addr_t)fl;
	expect("AMDGPU_INFO GPUVM_FAULT (step 9)", io(fd, GPU3D_AMDGPU_INFO, &ai, sizeof(ai)), B_OK);
	expect("GPUVM_FAULT of a client that never faulted: addr 0, status 0, vmhub 0 (GFX)", fl[0] == 0 && fl[1] == 0
		? B_OK : B_ERROR, B_OK);
	expect("second file: CONTEXT_CREATE before its CLIENT_INIT", io(fd2, GPU3D_CONTEXT_CREATE, &cc,
		sizeof(cc)), B_NO_INIT);
	expect("CLIENT_INIT (client 2, same team)", init(fd2, &id2), B_OK);
	expect("two clients, two ids", id1 != id2 && id1 != 0 && id2 != 0 ? B_OK : B_ERROR, B_OK);
	printf("     client ids %u and %u\n", id1, id2);
	/* step 10: engine DMA unless the setting gpu3d_user_dma is false (default true: a user SDMA IB can run
	 * VM_INVALIDATION, U1, accepted D15); off, SUBMIT and CONTEXT_GET_FENCE on DMA are B_UNSUPPORTED, GET_INFO omits it */
	io(fd, GPU3D_GET_INFO, &i, sizeof(i));
	bool dma = (i.engine_mask & 1u << GPU3D_ENGINE_DMA) != 0;
	struct gpu3d_submit sd;
	memset(&sd, 0, sizeof(sd));
	sd.engine = GPU3D_ENGINE_DMA;	/* a dependency job: no IB */
	struct gpu3d_context_get_fence gf = { 0, GPU3D_ENGINE_DMA, 0, 0, 0, 0 };
	printf("     engine_mask 0x%x: user DMA %s\n", i.engine_mask, dma ? "ON (default)" : "off (gpu3d_user_dma false)");
	expect("SUBMIT on engine DMA", io(fd, GPU3D_SUBMIT, &sd, sizeof(sd)), dma ? B_OK : B_UNSUPPORTED);
	expect("CONTEXT_GET_FENCE engine DMA", io(fd, GPU3D_CONTEXT_GET_FENCE, &gf, sizeof(gf)), dma ? B_OK : B_UNSUPPORTED);
	/* step 13: engine COMPUTE only with gpu3d_user_compute true (default false until the C5 hostile suite, D19) */
	bool cmp = (i.engine_mask & 1u << GPU3D_ENGINE_COMPUTE) != 0;
	sd.engine = GPU3D_ENGINE_COMPUTE;
	gf.engine = GPU3D_ENGINE_COMPUTE;
	printf("     user COMPUTE %s\n", cmp ? "ON (gpu3d_user_compute true)" : "off (gpu3d_user_compute false, the default)");
	expect("SUBMIT on engine COMPUTE", io(fd, GPU3D_SUBMIT, &sd, sizeof(sd)), cmp ? B_OK : B_UNSUPPORTED);
	expect("CONTEXT_GET_FENCE engine COMPUTE", io(fd, GPU3D_CONTEXT_GET_FENCE, &gf, sizeof(gf)),
		cmp ? B_OK : B_UNSUPPORTED);
	expect("GET_INFO after CLIENT_INIT", io(fd2, GPU3D_GET_INFO, &i, sizeof(i)), B_OK);
	char c;
	expect("read()", read(fd, &c, 1) < 0 ? errno : B_OK, B_NOT_ALLOWED);
	close(fd);
	close(fd2);
	printf("neg: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

static int
cmd_hold(long s)
{
	uint32 id;
	struct gpu3d_info i;
	int fd = open_node();
	if (fd < 0)
		return 1;
	expect("CLIENT_INIT", init(fd, &id), B_OK);
	printf("hold: client %u for %ld s\n", id, s);
	fflush(stdout);
	sleep(s);
	expect("GET_INFO at the end of the hold", io(fd, GPU3D_GET_INFO, &i, sizeof(i)), B_OK);
	expect("CLIENT_INIT again at the end", init(fd, &id), B_NOT_ALLOWED);
	close(fd);
	return sBad != 0;
}

/* ---- steps 4 and 5 ---- */

#define DEV	"/dev/misc/radeon_dcn"

static void
check(bool ok, const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	printf("%s ", ok ? "ok  " : "FAIL");
	vprintf(fmt, ap);
	printf("\n");
	va_end(ap);
	sBad += !ok;
}

static bool report_line(const char* prefix, char* out, size_t n);

/* one dev command (the driver's text interface); its status. One refused for want of the setting gpu3d_debug ends the
 * run: the test cannot check anything without it */
static status_t
dev_cmd(const char* fmt, ...)
{
	char b[64];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	int fd = open(DEV, O_WRONLY);
	if (fd < 0)
		return errno;
	status_t st = write(fd, b, strlen(b)) < 0 ? errno : B_OK;
	close(fd);
	if (st == B_NOT_ALLOWED) {
		char l[128], want[64];
		snprintf(want, sizeof(want), "%.*s: refused: needs the driver setting", (int)strcspn(b, " "), b);
		if (report_line(want, l, sizeof(l))) {
			fprintf(stderr, "NOT RUN: %s\n(gpu3d_debug true in ~/config/settings/kernel/drivers/radeon_dcn, then reboot)\n", l);
			exit(2);
		}
	}
	return st;
}

/* the last report line starting with prefix (the report keeps every line since boot or "clear") */
static bool
report_line(const char* prefix, char* out, size_t n)
{
	static char buf[600 * 1024];
	int fd = open(DEV, O_RDONLY);
	size_t len = 0;
	ssize_t r;
	while (fd >= 0 && len < sizeof(buf) - 1 && (r = read(fd, buf + len, sizeof(buf) - 1 - len)) > 0)
		len += r;
	if (fd >= 0)
		close(fd);
	buf[len] = '\0';
	const char* last = NULL;
	for (const char* p = buf; p != NULL && *p != '\0'; ) {
		if (strncmp(p, prefix, strlen(prefix)) == 0)
			last = p;
		p = strchr(p, '\n');
		p = p != NULL ? p + 1 : NULL;
	}
	if (last == NULL)
		return false;
	size_t k = strcspn(last, "\n");
	k = k < n - 1 ? k : n - 1;
	memcpy(out, last, k);
	out[k] = '\0';
	return true;
}

struct stats {
	int clients, alive, bos;
	unsigned used, pages, shares, irq, poll;
	unsigned long long gtt;
};

static bool
stats(struct stats* s)
{
	char l[512];
	unsigned long long cap;
	return dev_cmd("gpu3d") == B_OK && report_line("gpu3d: clients", l, sizeof(l))
		&& sscanf(l, "gpu3d: clients %d, fence objects alive %d, BOs %d (heap %u of %u pages used, GTT %llu"
			" of %llu bytes), share tokens %u, kernel jobs retired on the EOP IV %u, by the 1 ms poll %u",
			&s->clients, &s->alive, &s->bos, &s->used, &s->pages, &s->gtt, &cap, &s->shares, &s->irq,
			&s->poll) == 10;
}

/* the IH's count of CP EOP IVs (dev command ih) */
static long
eop_ivs(void)
{
	char l[256];
	long n = -1;
	if (dev_cmd("ih") == B_OK && report_line("ih:   client 0x14 src 0xb5:", l, sizeof(l)))
		sscanf(l, "ih:   client 0x14 src 0xb5: %ld", &n);
	return n;
}

/* kernel caches that churn grows, not leaks: the threads' kernel stacks (counted as threads), the kernel stack
 * cache ("cached kstack", filled by thread churn) and the file cache's "cached" areas (the soak's /tmp files) */
static bool
k_cache(const char* name)
{
	return strstr(name, "kstack") != NULL || strcmp(name, "cached") == 0;
}

/* the driver's kernel objects: "gpu3d ..." and "radeon_dcn ..." */
static bool
k_driver(const char* name)
{
	return strncmp(name, "gpu3d", 5) == 0 || strncmp(name, "radeon_dcn", 10) == 0;
}

static long
kernel_count(bool sems)
{
	int32 cookie = 0;
	long n = 0;
	area_info ai;
	sem_info si;
	if (sems)
		while (get_next_sem_info(B_SYSTEM_TEAM, &cookie, &si) == B_OK)
			n++;
	else {
		ssize_t c = 0;
		while (get_next_area_info(B_SYSTEM_TEAM, &c, &ai) == B_OK)
			n += !k_cache(ai.name);
	}
	return n;
}

/* the kernel team's areas (or semaphores) by name, sorted, k_cache areas left out */
#define KN_MAX	2048
struct knames {
	int n;
	char name[KN_MAX][B_OS_NAME_LENGTH];
};

static int
kn_cmp(const void* a, const void* b)
{
	return strcmp(a, b);
}

static void
knames(struct knames* k, bool sems)
{
	ssize_t c = 0;
	int32 cookie = 0;
	area_info ai;
	sem_info si;
	k->n = 0;
	if (sems)
		while (k->n < KN_MAX && get_next_sem_info(B_SYSTEM_TEAM, &cookie, &si) == B_OK)
			strlcpy(k->name[k->n++], si.name, B_OS_NAME_LENGTH);
	else
		while (k->n < KN_MAX && get_next_area_info(B_SYSTEM_TEAM, &c, &ai) == B_OK)
			if (!k_cache(ai.name))
				strlcpy(k->name[k->n++], ai.name, B_OS_NAME_LENGTH);
	qsort(k->name, k->n, B_OS_NAME_LENGTH, kn_cmp);
}

/* prints every name with more entries in b than in a ("none": no name), of the driver's names only (drv 1), of
 * the others only (-1) or of all (0); how many */
static int
kn_grew(const struct knames* a, const struct knames* b, int drv)
{
	int i = 0, j = 0, n = 0;
	while (j < b->n) {
		const char* nm = b->name[j];
		int ca = 0, cb = 0;
		for (; j < b->n && strcmp(b->name[j], nm) == 0; j++)
			cb++;
		for (; i < a->n && strcmp(a->name[i], nm) < 0; i++)
			;
		for (; i < a->n && strcmp(a->name[i], nm) == 0; i++)
			ca++;
		if (cb > ca && (drv == 0 || (drv > 0) == k_driver(nm))) {
			printf(" \"%s\" %d -> %d;", nm, ca, cb);
			n++;
		}
	}
	printf("%s\n", n == 0 ? " none" : "");
	return n;
}

struct cl {
	int fd;
	uint32 id;
};

static bool
cl_open(struct cl* c)
{
	c->fd = open_node();
	return c->fd >= 0 && init(c->fd, &c->id) == B_OK;
}

static int64
now_ns(void)
{
	return system_time() * 1000;
}

static int32
fcreate(int fd, uint32 flags, uint64 initial)
{
	struct gpu3d_fence_create a = { flags, 0, initial };
	return io(fd, GPU3D_FENCE_CREATE, &a, sizeof(a)) == B_OK ? a.handle : 0;
}

static status_t
fsignal(int fd, int32 h, uint64 p)
{
	struct gpu3d_fence_signal a = { (addr_t)&h, (addr_t)&p, 1, 0 };
	return io(fd, GPU3D_FENCE_SIGNAL, &a, sizeof(a));
}

static status_t
fwaitn(int fd, const int32* h, const uint64* p, uint32 n, uint32 flags, int64 abs, uint32* first)
{
	struct gpu3d_fence_wait a = { (addr_t)h, (addr_t)p, n, flags, abs, 0, 0 };
	status_t st = io(fd, GPU3D_FENCE_WAIT, &a, sizeof(a));
	if (first != NULL)
		*first = a.first_signaled;
	return st;
}

static status_t
fwait(int fd, int32 h, uint64 p, uint32 flags, int64 abs)
{
	return fwaitn(fd, &h, &p, 1, flags, abs, NULL);
}

static uint64
fquery(int fd, int32 h, uint32 flags, status_t* st)
{
	uint64 v = ~0ull;
	struct gpu3d_fence_query a = { (addr_t)&h, (addr_t)&v, 1, flags };
	*st = io(fd, GPU3D_FENCE_QUERY, &a, sizeof(a));
	return v;
}

static status_t
fdestroy(int fd, int32 h)
{
	struct gpu3d_fence_destroy a = { h, 0 };
	return io(fd, GPU3D_FENCE_DESTROY, &a, sizeof(a));
}

struct waiter {
	int fd;
	int32 h;
	uint64 p;
	int64 abs;
	status_t st;
	bigtime_t done;
};

static int32 sStarted;

static void*
wait_thread(void* arg)
{
	struct waiter* w = arg;
	__sync_fetch_and_add(&sStarted, 1);
	w->st = fwait(w->fd, w->h, w->p, GPU3D_WAIT_FOR_SUBMIT, w->abs);
	w->done = system_time();
	return NULL;
}

struct later {
	int fd;
	int32 h[3];
	bigtime_t at[3];
	int n;
};

static void*
signal_thread(void* arg)
{
	struct later* l = arg;
	for (int i = 0; i < l->n; i++) {
		snooze_until(l->at[i], B_SYSTEM_TIMEBASE);
		fsignal(l->fd, l->h[i], 0);
	}
	return NULL;
}

static pthread_t
start(void* (*fn)(void*), void* arg)
{
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setstacksize(&a, 64 * 1024);
	if (pthread_create(&t, &a, fn, arg) != 0) {
		perror("pthread_create");
		exit(1);
	}
	pthread_attr_destroy(&a);
	return t;
}

static void
fence_semantics(int fd)
{
	status_t st;
	int32 b = fcreate(fd, 0, 0), t = fcreate(fd, GPU3D_FENCE_TIMELINE, 2), s = fcreate(fd, GPU3D_FENCE_SIGNALED, 0);
	check(b > 0 && t > 0 && s > 0 && b != t, "FENCE_CREATE binary, timeline at 2, binary signaled: handles %d %d %d",
		b, t, s);
	expect("wait on a binary without payload", fwait(fd, b, 0, 0, INT64_MAX), B_BAD_VALUE);
	expect("... with WAIT_FOR_SUBMIT and a past timeout", fwait(fd, b, 0, GPU3D_WAIT_FOR_SUBMIT, 0), B_TIMED_OUT);
	expect("wait on the signaled binary", fwait(fd, s, 0, 0, 0), B_OK);
	expect("signal the binary", fsignal(fd, b, 0), B_OK);
	expect("wait on it (point 0)", fwait(fd, b, 0, 0, 0), B_OK);
	expect("binary wait at point 1", fwait(fd, b, 1, 0, 0), B_BAD_VALUE);
	struct gpu3d_fence_reset r = { (addr_t)&b, 1, 0 };
	expect("FENCE_RESET binary", io(fd, GPU3D_FENCE_RESET, &r, sizeof(r)), B_OK);
	expect("wait after the reset", fwait(fd, b, 0, 0, 0), B_BAD_VALUE);
	r.handles = (addr_t)&t;
	expect("FENCE_RESET timeline", io(fd, GPU3D_FENCE_RESET, &r, sizeof(r)), B_BAD_VALUE);
	check(fquery(fd, t, 0, &st) == 2 && st == B_OK, "FENCE_QUERY timeline created at 2: 2");
	expect("signal timeline 2 (not above)", fsignal(fd, t, 2), B_BAD_VALUE);
	expect("signal timeline 5", fsignal(fd, t, 5), B_OK);
	check(fquery(fd, t, 0, &st) == 5 && fquery(fd, t, GPU3D_QUERY_LAST_QUEUED, &st) == 5, "query 5, last queued 5");
	expect("wait point 5", fwait(fd, t, 5, 0, 0), B_OK);
	expect("wait point 6 (not queued)", fwait(fd, t, 6, 0, INT64_MAX), B_BAD_VALUE);
	expect("wait point 6 WAIT_FOR_SUBMIT, 20 ms", fwait(fd, t, 6, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 20000000),
		B_TIMED_OUT);
	int32 two[2] = { t, t };
	uint64 pts[2] = { 7, 8 };
	struct gpu3d_fence_signal sg = { (addr_t)two, (addr_t)pts, 2, 0 };
	expect("signal one fence twice in one call", io(fd, GPU3D_FENCE_SIGNAL, &sg, sizeof(sg)), B_BAD_VALUE);
	check(fquery(fd, t, 0, &st) == 5, "... nothing signalled (all or nothing)");
	two[1] = b;
	expect("signal timeline 7 + binary in one call", io(fd, GPU3D_FENCE_SIGNAL, &sg, sizeof(sg)), B_OK);
	check(fquery(fd, t, 0, &st) == 7 && fquery(fd, b, 0, &st) == 1, "... timeline 7, binary signaled");
	int32 d = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	struct gpu3d_fence_transfer x = { d, t, 3, 6, 0, 0 };
	expect("FENCE_TRANSFER timeline 3 <- timeline@6 (signaled)", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_OK);
	check(fquery(fd, d, 0, &st) == 3, "... the destination reached 3");
	x.src_point = 9;
	x.dst_point = 4;
	expect("FENCE_TRANSFER from an unqueued point", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_BAD_VALUE);
	x.src_point = 1;
	x.dst_point = 3;
	expect("FENCE_TRANSFER to a point not above", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_BAD_VALUE);
	x.dst_point = 4;
	x.flags = 1;
	expect("FENCE_TRANSFER flags 1", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_BAD_VALUE);
	/* the error contract */
	struct gpu3d_fence_create fc = { GPU3D_FENCE_TIMELINE | GPU3D_FENCE_SIGNALED, 0, 0 };
	expect("FENCE_CREATE timeline + signaled", io(fd, GPU3D_FENCE_CREATE, &fc, sizeof(fc)), B_BAD_VALUE);
	fc = (struct gpu3d_fence_create){ 0, 0, 3 };
	expect("FENCE_CREATE binary with a point", io(fd, GPU3D_FENCE_CREATE, &fc, sizeof(fc)), B_BAD_VALUE);
	fc = (struct gpu3d_fence_create){ 4, 0, 0 };
	expect("FENCE_CREATE flags 4", io(fd, GPU3D_FENCE_CREATE, &fc, sizeof(fc)), B_BAD_VALUE);
	expect("FENCE_CREATE length 15", io(fd, GPU3D_FENCE_CREATE, &fc, 15), B_BAD_VALUE);
	struct gpu3d_fence_wait w = { (addr_t)&t, (addr_t)&pts[0], 0, 0, 0, 0, 0 };
	expect("FENCE_WAIT count 0", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.count = 257;
	expect("FENCE_WAIT count 257", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.count = 1;
	w.flags = 4;
	expect("FENCE_WAIT flags 4", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.flags = 0;
	w.reserved = 1;
	expect("FENCE_WAIT reserved", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.reserved = 0;
	w.handles = 16;
	expect("FENCE_WAIT handles at address 16", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_ADDRESS);
	w.handles = 0xffffffff80001000ull;
	expect("FENCE_WAIT handles at a kernel address", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_ADDRESS);
	int32 bad = 4000;
	w.handles = (addr_t)&bad;
	expect("FENCE_WAIT unknown handle", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	struct gpu3d_fence_query q = { (addr_t)&t, 0, 1, 0 };
	expect("FENCE_QUERY without an output array", io(fd, GPU3D_FENCE_QUERY, &q, sizeof(q)), B_BAD_VALUE);
	expect("FENCE_DESTROY unknown", fdestroy(fd, 4000), B_BAD_VALUE);
	struct gpu3d_fence_import im = { 0x1234, 0, 0 };
	expect("FENCE_IMPORT of an unknown token", io(fd, GPU3D_FENCE_IMPORT, &im, sizeof(im)), B_NAME_NOT_FOUND);
	expect("FENCE_DESTROY x5", fdestroy(fd, b) | fdestroy(fd, t) | fdestroy(fd, s) | fdestroy(fd, d), B_OK);
	expect("FENCE_DESTROY again", fdestroy(fd, b), B_BAD_VALUE);
}

static void
fence_timeouts(int fd)
{
	int32 t = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	static const int ms[] = { 20, 50, 200, 1000 };
	for (int i = 0; i < 4; i++) {
		bigtime_t t0 = system_time();
		status_t st = fwait(fd, t, 1, GPU3D_WAIT_FOR_SUBMIT, (t0 + ms[i] * 1000) * 1000);
		bigtime_t dt = system_time() - t0;
		double err = (double)(dt - ms[i] * 1000) / (ms[i] * 1000) * 100;
		check(st == B_TIMED_OUT && err > -5 && err < 5, "timeout %4d ms: %s after %lld us (%+.2f %%)", ms[i],
			strerror(st), (long long)dt, err);
	}
	fdestroy(fd, t);
}

static void
fence_any_all(int fd)
{
	struct later l = { fd, { fcreate(fd, 0, 0), fcreate(fd, 0, 0), fcreate(fd, 0, 0) }, { 0 }, 1 };
	int32 h[3] = { l.h[0], l.h[1], l.h[2] };
	uint64 p[3] = { 0, 0, 0 };
	uint32 first = 99;
	bigtime_t t0 = system_time();
	struct later one = l;
	one.h[0] = l.h[1];
	one.at[0] = t0 + 100000;
	pthread_t th = start(signal_thread, &one);
	status_t st = fwaitn(fd, h, p, 3, GPU3D_WAIT_FOR_SUBMIT, (t0 + 2000000) * 1000, &first);
	bigtime_t dt = system_time() - t0;
	pthread_join(th, NULL);
	check(st == B_OK && first == 1 && dt >= 100000 && dt < 150000, "ANY of 3, the second signalled by a"
		" thread at 100 ms: %s, first_signaled %u, after %lld us", strerror(st), first, (long long)dt);
	struct later all = { fd, { l.h[0], l.h[2], 0 }, { 0 }, 2 };
	t0 = system_time();
	all.at[0] = t0 + 50000;
	all.at[1] = t0 + 150000;
	th = start(signal_thread, &all);
	st = fwaitn(fd, h, p, 3, GPU3D_WAIT_ALL | GPU3D_WAIT_FOR_SUBMIT, (t0 + 2000000) * 1000, &first);
	dt = system_time() - t0;
	pthread_join(th, NULL);
	check(st == B_OK && dt >= 150000 && dt < 200000, "ALL of 3 (one signalled, the others at 50 and 150 ms): %s"
		" after %lld us", strerror(st), (long long)dt);
	for (int i = 0; i < 3; i++)
		fdestroy(fd, h[i]);
}

#define WAITERS	1000
static void
fence_waiters(int fd)
{
	static struct waiter w[WAITERS];
	static pthread_t th[WAITERS];
	int32 t = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	sStarted = 0;
	bigtime_t t0 = system_time();
	for (int i = 0; i < WAITERS; i++) {
		w[i] = (struct waiter){ fd, t, 1, (t0 + 20000000) * 1000, B_ERROR, 0 };
		th[i] = start(wait_thread, &w[i]);
	}
	while (__sync_fetch_and_add(&sStarted, 0) < WAITERS)
		snooze(1000);
	snooze(300000);	/* every thread inside its FENCE_WAIT */
	status_t qs;
	uint64 before = fquery(fd, t, 0, &qs);
	bigtime_t ts = system_time();
	status_t st = fsignal(fd, t, 1);
	int ok = 0, early = 0;
	bigtime_t last = 0;
	for (int i = 0; i < WAITERS; i++) {
		pthread_join(th[i], NULL);
		ok += w[i].st == B_OK;
		early += w[i].done < ts;
		last = w[i].done > last ? w[i].done : last;
	}
	check(st == B_OK && before == 0 && ok == WAITERS && early == 0, "%d threads on one timeline point: %d returned"
		" B_OK, %d before the signal; the last %lld us after it", WAITERS, ok, early, (long long)(last - ts));
	fdestroy(fd, t);
}

static void
fence_destroy_waiters(int fd)
{
	enum { N = 16 };
	struct waiter w[N];
	pthread_t th[N];
	int32 t = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	sStarted = 0;
	bigtime_t t0 = system_time();
	for (int i = 0; i < N; i++) {
		w[i] = (struct waiter){ fd, t, 1, (t0 + 1000000) * 1000, B_ERROR, 0 };
		th[i] = start(wait_thread, &w[i]);
	}
	while (__sync_fetch_and_add(&sStarted, 0) < N)
		snooze(1000);
	snooze(100000);
	bigtime_t td = system_time();
	status_t st = fdestroy(fd, t);
	td = system_time() - td;
	int timedOut = 0;
	bigtime_t first = INT64_MAX;
	for (int i = 0; i < N; i++) {
		pthread_join(th[i], NULL);
		timedOut += w[i].st == B_TIMED_OUT;
		first = w[i].done < first ? w[i].done : first;
	}
	check(st == B_OK && td < 50000 && timedOut == N && first - t0 >= 1000000, "FENCE_DESTROY under %d waiters:"
		" %s in %lld us; the waiters ran to their 1 s timeout (%d B_TIMED_OUT, first after %lld us)", N,
		strerror(st), (long long)td, timedOut, (long long)(first - t0));
	expect("FENCE_WAIT on the destroyed handle", fwait(fd, t, 1, 0, 0), B_BAD_VALUE);
}

static void
fence_cross_team(int fd)
{
	int32 a = fcreate(fd, GPU3D_FENCE_TIMELINE, 0), b = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	struct gpu3d_fence_export ea = { a, 0, 0 }, eb = { b, 0, 0 };
	status_t st = io(fd, GPU3D_FENCE_EXPORT, &ea, sizeof(ea));
	st |= io(fd, GPU3D_FENCE_EXPORT, &eb, sizeof(eb));
	uint64 again = ea.share_id;
	ea.share_id = 0;
	st |= io(fd, GPU3D_FENCE_EXPORT, &ea, sizeof(ea));
	check(st == B_OK && ea.share_id != 0 && ea.share_id == again && eb.share_id != ea.share_id,
		"FENCE_EXPORT: tokens 0x%016llx 0x%016llx (stable on a second export)", (unsigned long long)ea.share_id,
		(unsigned long long)eb.share_id);
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		struct cl c;
		if (!cl_open(&c))
			_exit(10);
		struct gpu3d_fence_import ia = { ea.share_id, 0, 0 }, ib = { eb.share_id, 0, 0 };
		if (io(c.fd, GPU3D_FENCE_IMPORT, &ia, sizeof(ia)) != B_OK || io(c.fd, GPU3D_FENCE_IMPORT, &ib,
				sizeof(ib)) != B_OK)
			_exit(11);
		bigtime_t t0 = system_time();
		if (fwait(c.fd, ia.handle, 7, GPU3D_WAIT_FOR_SUBMIT, (t0 + 5000000) * 1000) != B_OK)
			_exit(12);
		bigtime_t dt = system_time() - t0;
		if (fsignal(c.fd, ib.handle, 3) != B_OK)
			_exit(13);
		printf("     child team %d (client %u): imported both, waited %lld us for point 7, signalled point 3\n",
			getpid(), c.id, (long long)dt);
		close(c.fd);
		_exit(0);
	}
	snooze(300000);
	st = fsignal(fd, a, 7);
	status_t wst = fwait(fd, b, 3, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 5000000000ll);
	int status = -1;
	waitpid(pid, &status, 0);
	check(pid > 0 && st == B_OK && wst == B_OK && WIFEXITED(status) && WEXITSTATUS(status) == 0, "fence export/"
		"import across two teams: parent signalled A@7 (%s), child waited and signalled B@3, parent's wait %s,"
		" child exit %d", strerror(st), strerror(wst), WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	fdestroy(fd, a);
	fdestroy(fd, b);
	struct gpu3d_fence_import gone = { ea.share_id, 0, 0 };
	expect("FENCE_IMPORT after the last handle is gone (the token died)", io(fd, GPU3D_FENCE_IMPORT, &gone,
		sizeof(gone)), B_NAME_NOT_FOUND);
}

static void
fence_gpu(struct cl* c)
{
	enum { JOBS = 100 };
	struct stats s0, s1;
	long eop0 = eop_ivs();
	bool got = stats(&s0);
	int32 t = fcreate(c->fd, GPU3D_FENCE_TIMELINE, 0);
	int ok = 0;
	bigtime_t worst = 0;
	for (int i = 1; i <= JOBS; i++) {
		bigtime_t t0 = system_time();
		status_t st = dev_cmd("gpu3d-fence %u %d %d", c->id, t, i);
		if (st == B_OK)
			st = fwait(c->fd, t, i, 0, (t0 + 2000000) * 1000);
		bigtime_t dt = system_time() - t0;
		worst = dt > worst ? dt : worst;
		ok += st == B_OK;
		if (st != B_OK && ok + 5 > i)
			printf("FAIL GPU job %d: %s\n", i, strerror(st));
	}
	long eop1 = eop_ivs();
	got &= stats(&s1);
	check(got && ok == JOBS && eop1 - eop0 >= JOBS && s1.irq - s0.irq >= JOBS - 2, "%d kernel GPU jobs (WRITE_DATA +"
		" RELEASE_MEM INT_SEL 2) each signalled a timeline point: %d waits B_OK (worst %lld us job + wait); CP EOP"
		" IVs +%ld; retired on the EOP IV +%u, by the poll +%u", JOBS, ok, (long long)worst, eop1 - eop0,
		s1.irq - s0.irq, s1.poll - s0.poll);
	bigtime_t t0 = system_time();
	status_t st = dev_cmd("gpu3d-fence %u %d %d nointr", c->id, t, JOBS + 1);
	if (st == B_OK)
		st = fwait(c->fd, t, JOBS + 1, 0, (t0 + 2000000) * 1000);
	bigtime_t dt = system_time() - t0;
	long eop2 = eop_ivs();
	got = stats(&s0);
	check(got && st == B_OK && eop2 == eop1 && s0.poll - s1.poll == 1 && s0.irq == s1.irq, "a job without the"
		" interrupt (INT_SEL 0): %s after %lld us, retired by the 1 ms poll (+%u), no EOP IV (+%ld)", strerror(st),
		(long long)dt, s0.poll - s1.poll, eop2 - eop1);
	int32 bin = fcreate(c->fd, 0, 0);
	st = dev_cmd("gpu3d-fence %u %d 0", c->id, bin);
	expect("a binary fence's payload from a GPU job, waited", st == B_OK ? fwait(c->fd, bin, 0, 0,
		now_ns() + 2000000000ll) : st, B_OK);
	expect("gpu3d-fence on another client's handle", dev_cmd("gpu3d-fence %u %d 1", c->id + 1000, t), B_BAD_VALUE);
	expect("gpu3d-fence at a point not above", dev_cmd("gpu3d-fence %u %d 5", c->id, t), B_BAD_VALUE);
	fdestroy(c->fd, t);
	fdestroy(c->fd, bin);
}

static int
cmd_fence(void)
{
	struct stats s0, s1;
	long areas0 = kernel_count(false), sems0 = kernel_count(true);
	bool got = stats(&s0);
	struct cl c;
	if (!cl_open(&c)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	printf("client %u\n", c.id);
	fence_semantics(c.fd);
	fence_timeouts(c.fd);
	fence_any_all(c.fd);
	fence_waiters(c.fd);
	fence_destroy_waiters(c.fd);
	fence_cross_team(c.fd);
	fence_gpu(&c);
	close(c.fd);
	got &= stats(&s1);
	long areas1 = kernel_count(false), sems1 = kernel_count(true);
	check(got && s1.alive == s0.alive && s1.clients == s0.clients, "no leak: driver fence objects alive %d -> %d,"
		" clients %d -> %d; kernel areas %ld -> %ld, kernel semaphores %ld -> %ld", s0.alive, s1.alive, s0.clients,
		s1.clients, areas0, areas1, sems0, sems1);
	printf("fence: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- BOs ---- */
static int32
bo_new(int fd, uint64 size, uint32 domains, uint32 flags, struct gpu3d_bo_create* out)
{
	struct gpu3d_bo_create a = { size, 0, domains, flags, 0, -1, 0 };
	status_t st = io(fd, GPU3D_BO_CREATE, &a, sizeof(a));
	if (out != NULL)
		*out = a;
	return st == B_OK ? a.handle : -(int32)(st & 0xffff) - 1;	/* <= 0 on failure */
}

static status_t
bo_close(int fd, int32 h)
{
	struct gpu3d_bo_close a = { h, 0 };
	return io(fd, GPU3D_BO_CLOSE, &a, sizeof(a));
}

static volatile uint32*
bo_cpu(int fd, int32 h, area_id* area)
{
	struct gpu3d_bo_map m = { h, 0, 0, 0, 0, -1, 0 };
	if (io(fd, GPU3D_BO_MAP, &m, sizeof(m)) != B_OK)
		return NULL;
	if (area != NULL)
		*area = m.area;
	return (volatile uint32*)(addr_t)m.address;
}

static bool
all_zero(volatile uint32* p, uint64 size)
{
	for (uint64 i = 0; i < size / 4; i++)
		if (p[i] != 0)
			return false;
	return true;
}

/* the MC address the kernel job of gpu3d-bo wrote to (its report line) */
static uint64
bo_gpu_write(uint32 client, int32 h, uint32 v, status_t* st)
{
	char l[256], want[64];
	unsigned long long mc = 0;
	*st = dev_cmd("gpu3d-bo %u %d %u", client, h, v);
	snprintf(want, sizeof(want), "gpu3d-bo: client %u handle %d:", client, h);
	if (*st == B_OK && report_line(want, l, sizeof(l))) {
		const char* p = strstr(l, "MC 0x");
		if (p != NULL)
			mc = strtoull(p + 3, NULL, 16);
		printf("     %s\n", l);
	}
	return mc;
}

static sigjmp_buf sJmp;
static void
on_fault(int sig)
{
	siglongjmp(sJmp, sig);
}

struct touch {
	volatile uint32* p;
	int sig;
	uint32 v;
};

static void*
touch_thread(void* arg)
{
	struct touch* t = arg;
	int sig = sigsetjmp(sJmp, 1);
	if (sig == 0)
		t->v = *t->p;
	t->sig = sig;
	return NULL;
}

/* a read of p from a second thread: the signal it took (0: it read t.v) */
static int
touch(volatile uint32* p, uint32* v)
{
	struct sigaction sa, o1, o2;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_fault;
	sigaction(SIGSEGV, &sa, &o1);
	sigaction(SIGBUS, &sa, &o2);
	struct touch t = { p, -1, 0 };
	pthread_join(start(touch_thread, &t), NULL);
	sigaction(SIGSEGV, &o1, NULL);
	sigaction(SIGBUS, &o2, NULL);
	*v = t.v;
	return t.sig;
}

/* bo-child <token> <domain>: a fresh team (load_image, no inherited areas) imports, maps, checks the
 * pattern i * 3 + 1 and writes 0xc0ffee to word 1. Not fork(): on hrev60072 fork() fails while a
 * device BO is mapped (vm_copy_area of the physical-memory clone), and the failed fork leaks the
 * child's copies of the parent's file descriptors (seen as gpu3d clients that never reach free) */
static int
cmd_bo_child(const char* token, const char* domain)
{
	struct cl k;
	if (!cl_open(&k))
		return 10;
	struct gpu3d_bo_import im = { strtoull(token, NULL, 16), 0, 0, 0, 0, 0 };
	if (io(k.fd, GPU3D_BO_IMPORT, &im, sizeof(im)) != B_OK || im.size != 65536 || im.domain != atoi(domain)
		|| im.bo_flags != (GPU3D_BO_SHAREABLE | GPU3D_BO_CPU_MAP))
		return 11;
	volatile uint32* m = bo_cpu(k.fd, im.handle, NULL);
	if (m == NULL)
		return 12;
	for (uint32 i = 0; i < 16384; i++)
		if (m[i] != i * 3 + 1)
			return 13;
	m[1] = 0xc0ffee;
	printf("     child team %d (client %u): imported handle %d, mapped at %p, pattern read, wrote 0xc0ffee\n",
		getpid(), k.id, im.handle, (void*)m);
	close(k.fd);	/* the free hook: the child's handle and mapping go, the BO stays */
	return 0;
}

static char sSelf[B_PATH_NAME_LENGTH];

static void
bo_share(struct cl* c, uint32 domain)
{
	const char* dn = domain == GPU3D_DOMAIN_DEVICE ? "device" : "system";
	struct gpu3d_bo_create a;
	int32 h = bo_new(c->fd, 65536, domain, GPU3D_BO_SHAREABLE | GPU3D_BO_CPU_MAP, &a);
	volatile uint32* p = (volatile uint32*)(addr_t)a.address;
	bool ok = h > 0 && a.domains == domain && p != NULL && all_zero(p, 65536);
	for (uint32 i = 0; ok && i < 16384; i++)
		p[i] = i * 3 + 1;
	struct gpu3d_bo_export e = { h, 0, 0, -1, 0, 0 };
	status_t st = io(c->fd, GPU3D_BO_EXPORT, &e, sizeof(e));
	struct gpu3d_bo_query q = { h, 0, 0, 0, 0, 0, 0 };
	io(c->fd, GPU3D_BO_QUERY, &q, sizeof(q));
	check(ok && st == B_OK && e.share_id != 0 && e.area == a.area && e.size == 65536 && q.share_id == e.share_id,
		"%s BO 64 KiB SHAREABLE, zeroed, pattern written, BO_EXPORT token 0x%016llx area %d (= its mapping)", dn,
		(unsigned long long)e.share_id, e.area);
	fflush(stdout);
	char tok[32], dom[8];
	snprintf(tok, sizeof(tok), "%llx", (unsigned long long)e.share_id);
	snprintf(dom, sizeof(dom), "%u", domain);
	const char* args[] = { sSelf, "bo-child", tok, dom, sNode, NULL };
	extern char** environ;
	thread_id t = load_image(5, args, (const char**)environ);
	status_t ex = -1;
	if (t >= 0) {
		resume_thread(t);
		wait_for_thread(t, &ex);
	}
	check(t >= 0 && ex == 0 && p[1] == 0xc0ffee && p[2] == 7, "%s BO across teams: child team %d exit %d, parent"
		" reads the child's write 0x%x", dn, (int)t, (int)ex, p[1]);
	expect("BO_CLOSE of the exported BO", bo_close(c->fd, h), B_OK);
	struct gpu3d_bo_import gone = { e.share_id, 0, 0, 0, 0, 0 };
	expect("BO_IMPORT after the BO died (the token died with it)", io(c->fd, GPU3D_BO_IMPORT, &gone,
		sizeof(gone)), B_NAME_NOT_FOUND);
}

static int
cmd_bo(void)
{
	struct stats s0, s1;
	struct gpu3d_info inf;
	long areas0 = kernel_count(false);
	bool got = stats(&s0);
	struct cl a, b;
	if (!cl_open(&a) || !cl_open(&b)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	io(a.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	printf("clients %u, %u; domains 0x%x: system %llu MiB, device %llu MiB; features 0x%llx\n", a.id, b.id,
		inf.domain_mask, (unsigned long long)(inf.domain_size[0] >> 20),
		(unsigned long long)(inf.domain_size[1] >> 20), (unsigned long long)inf.features);
	const uint64 size = (1 << 20) + 4096;
	struct gpu3d_bo_create c;
	int32 h = bo_new(a.fd, size - 100, GPU3D_DOMAIN_DEVICE | GPU3D_DOMAIN_SYSTEM,
		GPU3D_BO_CPU_MAP | GPU3D_BO_SHAREABLE, &c);
	volatile uint32* p = (volatile uint32*)(addr_t)c.address;
	check(h > 0 && c.size == size && c.domains == GPU3D_DOMAIN_DEVICE && c.area >= 0 && p != NULL,
		"BO_CREATE %llu bytes, DEVICE|SYSTEM, CPU_MAP|SHAREABLE: handle %d, size %llu, domain %u, area %d at %p",
		(unsigned long long)(size - 100), h, (unsigned long long)c.size, c.domains, c.area, (void*)p);
	if (h <= 0 || p == NULL)
		return 1;
	check(all_zero(p, size), "the new device BO reads all zero (%llu bytes)", (unsigned long long)size);
	status_t st;
	uint64 mcA = bo_gpu_write(a.id, h, 0xdeadbeef, &st);
	check(st == B_OK && mcA != 0 && p[0] == 0xdeadbeef && p[1] == 0, "a kernel-built WRITE_DATA job (VMID 0, MC"
		" 0x%llx) wrote 0xdeadbeef, the client reads 0x%08x", (unsigned long long)mcA, p[0]);
	for (uint64 i = 1; i < size / 4; i++)
		p[i] = 0xa5a5a5a5;
	void* ca = NULL;
	area_id clone = clone_area("gpu3d_test stale clone", &ca, B_ANY_ADDRESS, B_READ_AREA, c.area);
	volatile uint32* cp = ca;
	check(clone >= 0 && cp[0] == 0xdeadbeef && cp[size / 4 - 1] == 0xa5a5a5a5, "clone_area of the SHAREABLE"
		" mapping (a clone the driver does not record): area %d reads the same data", clone);
	expect("BO_CLOSE (the last handle: the BO dies)", bo_close(a.fd, h), B_OK);
	uint32 v;
	int sig = touch(p, &v);
	check(sig != 0, "the closed BO's mapping touched from a second thread: %s", sig != 0 ? (sig == SIGSEGV
		? "SIGSEGV" : "SIGBUS") : "read a value");
	area_info ai;
	status_t cs = get_area_info(clone, &ai);
	sig = touch(cp, &v);
	check(sig != 0 && cs == B_OK, "the unrecorded clone after the BO died: the area still exists (%s, %s) and a"
		" read from a second thread faults (%s%s)", strerror(cs), ai.name, sig != 0 ? (sig == SIGSEGV ? "SIGSEGV"
		: "SIGBUS") : "read 0x", sig != 0 ? "" : "value");
	if (sig == 0)
		printf("     the stale clone read 0x%08x\n", v);
	delete_area(clone);
	int32 h2 = bo_new(b.fd, size, GPU3D_DOMAIN_DEVICE, 0, NULL);
	volatile uint32* q = h2 > 0 ? bo_cpu(b.fd, h2, NULL) : NULL;
	bool zero = q != NULL && all_zero(q, size);
	uint64 mcB = h2 > 0 ? bo_gpu_write(b.id, h2, 0x12345678, &st) : 0;
	check(zero && st == B_OK && mcB == mcA && q[0] == 0x12345678, "a second client's device BO of the same size: the"
		" same pages (MC 0x%llx) read only zeros before its own GPU write (0x%08x)", (unsigned long long)mcB,
		q != NULL ? q[0] : 0);
	expect("BO_CLOSE (second client)", bo_close(b.fd, h2), B_OK);
	expect("gpu3d-bo on a closed handle", dev_cmd("gpu3d-bo %u %d 1", b.id, h2), B_BAD_VALUE);
	int32 hs = bo_new(a.fd, 8192, GPU3D_DOMAIN_SYSTEM, 0, NULL);
	expect("gpu3d-bo on a system BO (no MC address at VMID 0)", dev_cmd("gpu3d-bo %u %d 1", a.id, hs), B_BAD_VALUE);
	bo_close(a.fd, hs);
	bo_share(&a, GPU3D_DOMAIN_DEVICE);
	bo_share(&a, GPU3D_DOMAIN_SYSTEM);
	close(a.fd);
	close(b.fd);
	got &= stats(&s1);
	long areas1 = kernel_count(false);
	check(got && s1.clients == s0.clients && s1.bos == s0.bos && s1.used == s0.used && s1.gtt == s0.gtt
		&& s1.shares == s0.shares && areas1 == areas0, "no leak: clients %d -> %d, BOs %d -> %d, heap pages used %u -> %u, GTT bytes %llu -> %llu, share tokens"
		" %u -> %u, kernel areas %ld -> %ld", s0.clients, s1.clients, s0.bos, s1.bos, s0.used, s1.used, s0.gtt, s1.gtt, s0.shares,
		s1.shares, areas0, areas1);
	printf("bo: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

static int
cmd_bo_neg(void)
{
	struct cl a, b;
	struct gpu3d_info inf;
	struct stats s0, s1;
	bool got = stats(&s0);
	if (!cl_open(&a) || !cl_open(&b))
		return 1;
	io(a.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	struct gpu3d_bo_create c = { 4096, 0, GPU3D_DOMAIN_DEVICE, 0, 0, -1, 0 };
#define CREATE(what, want, ...) do { c = (struct gpu3d_bo_create){ __VA_ARGS__ }; \
	status_t s_ = io(a.fd, GPU3D_BO_CREATE, &c, sizeof(c)); expect(what, s_, want); \
	if (s_ == B_OK) bo_close(a.fd, c.handle); } while (0)
	CREATE("BO_CREATE size 0", B_BAD_VALUE, 0, 0, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE size 2^64 - 1 (rounding overflows)", B_BAD_VALUE, ~0ull, 0, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE domains 0", B_BAD_VALUE, 4096, 0, 0, 0);
	CREATE("BO_CREATE domain 4", B_BAD_VALUE, 4096, 0, 4, 0);
	CREATE("BO_CREATE flag 0x10", B_BAD_VALUE, 4096, 0, GPU3D_DOMAIN_DEVICE, 0x10);
	CREATE("BO_CREATE driver flag 1 << 20", B_BAD_VALUE, 4096, 0, GPU3D_DOMAIN_DEVICE, 1u << 20);
	CREATE("BO_CREATE NO_CPU_ACCESS | CPU_MAP", B_BAD_VALUE, 4096, 0, GPU3D_DOMAIN_DEVICE,
		GPU3D_BO_NO_CPU_ACCESS | GPU3D_BO_CPU_MAP);
	CREATE("BO_CREATE alignment 3", B_BAD_VALUE, 4096, 3, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE alignment 2048", B_BAD_VALUE, 4096, 2048, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE alignment 2^33", B_BAD_VALUE, 4096, 1ull << 33, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE alignment 2 MiB, VM_ALWAYS_VALID | EXPLICIT_SYNC | COHERENT | DISCARDABLE", B_OK, 4096,
		2 << 20, GPU3D_DOMAIN_DEVICE, 0xf0000);
	CREATE("BO_CREATE device > 50 % of the heap (per-client cap)", B_NO_MEMORY, inf.domain_size[1] / 2 + 4096, 0,
		GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE system > 25 % of RAM (per-client cap)", B_NO_MEMORY, inf.domain_size[0] / 2 + 4096, 0,
		GPU3D_DOMAIN_SYSTEM, 0);
	expect("BO_CREATE length 39", io(a.fd, GPU3D_BO_CREATE, &c, 39), B_BAD_VALUE);
	expect("BO_CREATE at address 16", io(a.fd, GPU3D_BO_CREATE, (void*)16, sizeof(c)), B_BAD_ADDRESS);
	int32 nca = bo_new(a.fd, 8192, GPU3D_DOMAIN_DEVICE, GPU3D_BO_NO_CPU_ACCESS, NULL);
	int32 h = bo_new(a.fd, 8192, GPU3D_DOMAIN_DEVICE, 0, NULL);
	struct gpu3d_bo_map m;
#define MAP(what, want, ...) do { m = (struct gpu3d_bo_map){ __VA_ARGS__ }; \
	expect(what, io(a.fd, GPU3D_BO_MAP, &m, sizeof(m)), want); } while (0)
	MAP("BO_MAP of a NO_CPU_ACCESS BO", B_NOT_ALLOWED, nca, 0, 0, 0, 0, -1, 0);
	MAP("BO_MAP offset 1", B_BAD_VALUE, h, 0, 1, 0, 0, -1, 0);
	MAP("BO_MAP offset 4096 (a sub-range)", B_UNSUPPORTED, h, 0, 4096, 0, 0, -1, 0);
	MAP("BO_MAP size 4096 (a sub-range)", B_UNSUPPORTED, h, 0, 0, 4096, 0, -1, 0);
	MAP("BO_MAP offset at the end", B_BAD_VALUE, h, 0, 8192, 0, 0, -1, 0);
	MAP("BO_MAP offset + size overflows", B_BAD_VALUE, h, 0, 4096, ~0ull & ~4095ull, 0, -1, 0);
	MAP("BO_MAP flags 4", B_BAD_VALUE, h, 4, 0, 0, 0, -1, 0);
	MAP("BO_MAP reserved", B_BAD_VALUE, h, 0, 0, 0, 0, -1, 1);
	MAP("BO_MAP FIXED unaligned", B_BAD_VALUE, h, GPU3D_MAP_FIXED, 0, 0, 0x10000001, -1, 0);
	MAP("BO_MAP FIXED at a kernel address", B_BAD_VALUE, h, GPU3D_MAP_FIXED, 0, 0, 0xffffffff80000000ull, -1, 0);
	MAP("BO_MAP handle 0", B_BAD_VALUE, 0, 0, 0, 0, 0, -1, 0);
	MAP("BO_MAP handle 9999", B_BAD_VALUE, 9999, 0, 0, 0, 0, -1, 0);
	MAP("BO_MAP", B_OK, h, 0, 0, 0, 0, -1, 0);
	struct gpu3d_bo_map m1 = m;
	MAP("BO_MAP again", B_OK, h, 0, 0, 8192, 0, -1, 0);
	check(m.area == m1.area && m.address == m1.address, "... the same area and address (%d %p)", m.area,
		(void*)(addr_t)m.address);
	int32 h3 = bo_new(a.fd, 8192, GPU3D_DOMAIN_SYSTEM, 0, NULL);
	MAP("BO_MAP FIXED on the other BO's mapping", B_BAD_VALUE, h3, GPU3D_MAP_FIXED, 0, 0, m1.address, -1, 0);
	struct gpu3d_bo_unmap u = { h, 0 };
	expect("BO_UNMAP", io(a.fd, GPU3D_BO_UNMAP, &u, sizeof(u)), B_OK);
	expect("BO_UNMAP again", io(a.fd, GPU3D_BO_UNMAP, &u, sizeof(u)), B_BAD_VALUE);
	u.reserved = 1;
	expect("BO_UNMAP reserved", io(a.fd, GPU3D_BO_UNMAP, &u, sizeof(u)), B_BAD_VALUE);
	area_info ai;
	check(get_area_info(m1.area, &ai) != B_OK, "the unmapped area is gone");
	struct gpu3d_bo_query q = { h, 0, 0, 0, 0, 0, 0 };
	expect("BO_QUERY", io(a.fd, GPU3D_BO_QUERY, &q, sizeof(q)), B_OK);
	check(q.size == 8192 && q.domain == GPU3D_DOMAIN_DEVICE && q.flags == 0 && q.share_id == 0, "... size %llu domain"
		" %u flags 0x%x share_id %llu", (unsigned long long)q.size, q.domain, q.flags, (unsigned long long)q.share_id);
	q.reserved2 = 1;
	expect("BO_QUERY reserved2", io(a.fd, GPU3D_BO_QUERY, &q, sizeof(q)), B_BAD_VALUE);
	q = (struct gpu3d_bo_query){ h, 0, 0, 0, 0, 0, 0 };
	expect("BO_QUERY of client 1's handle from client 2", io(b.fd, GPU3D_BO_QUERY, &q, sizeof(q)), B_BAD_VALUE);
	struct gpu3d_bo_cpu_access ca;
#define ACCESS(what, want, ...) do { ca = (struct gpu3d_bo_cpu_access){ __VA_ARGS__ }; \
	expect(what, io(a.fd, GPU3D_BO_CPU_ACCESS, &ca, sizeof(ca)), want); } while (0)
	ACCESS("BO_CPU_ACCESS END without BEGIN", B_BAD_VALUE, h, GPU3D_CPU_ACCESS_END | GPU3D_CPU_ACCESS_READ, 0, 0);
	ACCESS("BO_CPU_ACCESS BEGIN | END", B_BAD_VALUE, h, 3 | GPU3D_CPU_ACCESS_READ, 0, 0);
	ACCESS("BO_CPU_ACCESS without READ/WRITE", B_BAD_VALUE, h, GPU3D_CPU_ACCESS_BEGIN, 0, 0);
	ACCESS("BO_CPU_ACCESS flag 0x10", B_BAD_VALUE, h, 0x10 | GPU3D_CPU_ACCESS_BEGIN | GPU3D_CPU_ACCESS_READ, 0, 0);
	ACCESS("BO_CPU_ACCESS past the end", B_BAD_VALUE, h, GPU3D_CPU_ACCESS_BEGIN | GPU3D_CPU_ACCESS_READ, 4096, 4097);
	ACCESS("BO_CPU_ACCESS BEGIN", B_OK, h, GPU3D_CPU_ACCESS_BEGIN | GPU3D_CPU_ACCESS_WRITE, 0, 8192);
	ACCESS("BO_CPU_ACCESS END", B_OK, h, GPU3D_CPU_ACCESS_END | GPU3D_CPU_ACCESS_WRITE, 0, 8192);
	struct gpu3d_bo_export e = { h, 0, 0, -1, 0, 0 };
	expect("BO_EXPORT of a BO without SHAREABLE", io(a.fd, GPU3D_BO_EXPORT, &e, sizeof(e)), B_NOT_ALLOWED);
	e.flags = 1;
	expect("BO_EXPORT flags 1", io(a.fd, GPU3D_BO_EXPORT, &e, sizeof(e)), B_BAD_VALUE);
	struct gpu3d_bo_import im = { 0x1234, 0, 0, 0, 0, 0 };
	expect("BO_IMPORT unknown token", io(a.fd, GPU3D_BO_IMPORT, &im, sizeof(im)), B_NAME_NOT_FOUND);
	im.share_id = 0;
	expect("BO_IMPORT token 0", io(a.fd, GPU3D_BO_IMPORT, &im, sizeof(im)), B_NAME_NOT_FOUND);
	im.flags = 1;
	expect("BO_IMPORT flags 1", io(a.fd, GPU3D_BO_IMPORT, &im, sizeof(im)), B_BAD_VALUE);
	struct gpu3d_bo_close cl = { h, 1 };
	expect("BO_CLOSE reserved", io(a.fd, GPU3D_BO_CLOSE, &cl, sizeof(cl)), B_BAD_VALUE);
	expect("BO_CLOSE from client 2", bo_close(b.fd, h), B_BAD_VALUE);
	expect("BO_CLOSE", bo_close(a.fd, h), B_OK);
	expect("BO_CLOSE twice", bo_close(a.fd, h), B_BAD_VALUE);
	bo_close(a.fd, nca);
	bo_close(a.fd, h3);
	/* IMPORT_AREA (H3) */
	void* ap;
	area_id ar = create_area("gpu3d_test import", &ap, B_ANY_ADDRESS, 65536, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
	for (int i = 0; i < 16384; i++)
		((uint32*)ap)[i] = 0x5a000000 | i;
	struct gpu3d_bo_import_area ia;
#define IMPORT(what, want, ...) do { ia = (struct gpu3d_bo_import_area){ __VA_ARGS__ }; \
	expect(what, io(a.fd, GPU3D_BO_IMPORT_AREA, &ia, sizeof(ia)), want); } while (0)
	IMPORT("IMPORT_AREA domain DEVICE", B_BAD_VALUE, ar, GPU3D_DOMAIN_DEVICE, 0, 65536, 0, 0, 0);
	IMPORT("IMPORT_AREA offset 100", B_BAD_VALUE, ar, GPU3D_DOMAIN_SYSTEM, 100, 4096, 0, 0, 0);
	IMPORT("IMPORT_AREA past the area", B_BAD_VALUE, ar, GPU3D_DOMAIN_SYSTEM, 4096, 65536, 0, 0, 0);
	IMPORT("IMPORT_AREA SHAREABLE", B_UNSUPPORTED, ar, GPU3D_DOMAIN_SYSTEM, 0, 65536, GPU3D_BO_SHAREABLE, 0, 0);
	IMPORT("IMPORT_AREA reserved", B_BAD_VALUE, ar, GPU3D_DOMAIN_SYSTEM, 0, 65536, 0, 0, 1);
	IMPORT("IMPORT_AREA of a kernel area", B_NOT_ALLOWED, 1, GPU3D_DOMAIN_SYSTEM, 0, 4096, 0, 0, 0);
	void* rp;
	area_id ro = create_area("gpu3d_test ro", &rp, B_ANY_ADDRESS, 4096, B_FULL_LOCK, B_READ_AREA);
	IMPORT("IMPORT_AREA of a read-only area", B_NOT_ALLOWED, ro, GPU3D_DOMAIN_SYSTEM, 0, 4096, 0, 0, 0);
	area_id nl = create_area("gpu3d_test nolock", &rp, B_ANY_ADDRESS, 4096, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	IMPORT("IMPORT_AREA of a B_NO_LOCK area", B_NOT_ALLOWED, nl, GPU3D_DOMAIN_SYSTEM, 0, 4096, 0, 0, 0);
	delete_area(ro);
	delete_area(nl);
	IMPORT("IMPORT_AREA 32 KiB at offset 16 KiB", B_OK, ar, GPU3D_DOMAIN_SYSTEM, 16384, 32768, 0, 0, 0);
	int32 hi = ia.handle;
	q = (struct gpu3d_bo_query){ hi, 0, 0, 0, 0, 0, 0 };
	io(a.fd, GPU3D_BO_QUERY, &q, sizeof(q));
	volatile uint32* ip = bo_cpu(a.fd, hi, NULL);
	delete_area(ar);	/* the BO keeps the pages */
	check(q.size == 32768 && q.domain == GPU3D_DOMAIN_SYSTEM && ip != NULL && ip[0] == (0x5a000000 | 4096)
		&& ip[8191] == (0x5a000000 | 12287), "... handle %d, size %llu, domain %u; mapped at %p, it reads the area's"
		" data at the offset after the area was deleted (0x%08x)", hi, (unsigned long long)q.size, q.domain,
		(void*)ip, ip != NULL ? ip[0] : 0);
	expect("BO_CLOSE of the import", bo_close(a.fd, hi), B_OK);
	close(a.fd);
	close(b.fd);
	got &= stats(&s1);
	check(got && s1.clients == s0.clients && s1.bos == s0.bos && s1.used == s0.used && s1.gtt == s0.gtt, "no leak:"
		" clients %d -> %d, BOs %d -> %d, heap pages %u -> %u, GTT bytes %llu -> %llu", s0.clients, s1.clients, s0.bos, s1.bos, s0.used, s1.used, s0.gtt, s1.gtt);
	printf("bo-neg: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- step 6: the per-client VM ---- */
static status_t
va_op(int fd, uint32 op, int32 bo, uint64 va, uint64 off, uint64 size, uint32 flags)
{
	struct gpu3d_amdgpu_va_op a = { op, bo, va, off, size, flags, 0, { 0, 0 } };
	return io(fd, GPU3D_AMDGPU_VA_OP, &a, sizeof(a));
}

#define PKT3(op, n)	(0xc0000000u | (uint32)(n) << 16 | (uint32)(op) << 8)
#define RWX	(GPU3D_AMDGPU_VM_PAGE_READABLE | GPU3D_AMDGPU_VM_PAGE_WRITEABLE | GPU3D_AMDGPU_VM_PAGE_EXECUTABLE)
#define RW	(GPU3D_AMDGPU_VM_PAGE_READABLE | GPU3D_AMDGPU_VM_PAGE_WRITEABLE)
#define VA48(v)	((v) & 0x0000ffffffffffffull)

/* PM4 (nvd.h): WRITE_DATA of n dwords to va (DST_SEL 5 memory, WR_CONFIRM); COPY_DATA of one dword
 * from va src (SRC_SEL 2 TC_L2) to va dst (DST_SEL 5), WR_CONFIRM. GPU VAs in the IB are 48-bit. */
static uint32
ib_write(volatile uint32* ib, uint64 va, const uint32* v, uint32 n)
{
	ib[0] = PKT3(0x37, 2 + n);
	ib[1] = 5u << 8 | 1u << 20;
	ib[2] = (uint32)VA48(va);
	ib[3] = (uint32)(VA48(va) >> 32);
	for (uint32 i = 0; i < n; i++)
		ib[4 + i] = v[i];
	return 4 + n;
}

static uint32
ib_copy(volatile uint32* ib, uint64 src, uint64 dst)
{
	ib[0] = PKT3(0x40, 4);
	ib[1] = 2 | 5u << 8 | 1u << 20;
	ib[2] = (uint32)VA48(src);
	ib[3] = (uint32)(VA48(src) >> 32);
	ib[4] = (uint32)VA48(dst);
	ib[5] = (uint32)(VA48(dst) >> 32);
	return 6;
}

struct vmrun {
	status_t st;
	unsigned vmid;
	bool fault;
	unsigned fvmid;
	unsigned long long faddr;
	char line[512];
};

/* gpu3d-vm: the client's IB of n dwords at va (the CPU's WC writes drained first) */
static void
vm_run(uint32 client, uint64 va, uint32 n, struct vmrun* r)
{
	char want[48];
	__sync_synchronize();
	r->st = dev_cmd("gpu3d-vm %u %u 0x%llx", client, n, (unsigned long long)va);
	snprintf(want, sizeof(want), "gpu3d-vm: client %u ", client);
	r->line[0] = '\0';
	r->vmid = 0;
	r->fault = false;
	if (r->st == B_OK && report_line(want, r->line, sizeof(r->line))) {
		const char* p = strstr(r->line, "VMID ");
		if (p != NULL)
			r->vmid = (unsigned)strtoul(p + 5, NULL, 10);
		p = strstr(r->line, "fault: VMID ");
		r->fault = p != NULL && sscanf(p, "fault: VMID %u address 0x%llx", &r->fvmid, &r->faddr) == 2;
	}
	printf("     %s\n", r->line[0] != '\0' ? r->line : strerror(r->st));
}

static bool
vm_stats(unsigned* tables, unsigned* bound, int* faults)
{
	char l[600];
	const char* p;
	return dev_cmd("gpu3d") == B_OK && report_line("gpu3d: clients", l, sizeof(l))
		&& (p = strstr(l, "; page tables ")) != NULL
		&& sscanf(p, "; page tables %u of %*u, VMIDs bound %u, VM faults %d", tables, bound, faults) == 3;
}

/* a BO of size bytes with its CPU mapping; NULL on failure */
static volatile uint32*
vm_bo(int fd, uint32 domain, uint64 size, int32* h)
{
	struct gpu3d_bo_create c;
	*h = bo_new(fd, size, domain, GPU3D_BO_CPU_MAP, &c);
	return *h > 0 ? (volatile uint32*)(addr_t)c.address : NULL;
}

/* vm: exit test 1 (docs/3D-KERNEL-INTERFACE.md 8, step 6): a VRAM BO mapped at X, a GTT BO at Y (the
 * canonical high half); an IB at X writes a pattern through Y (first and last page), read by the CPU */
static int
cmd_vm(void)
{
	const uint64 X = 0x123456780000ull, Y = 0xffff800000100000ull;
	unsigned t0 = 0, b0 = 0, t1 = 0, b1 = 0;
	int f0 = 0, f1 = 0;
	struct stats s0, s1;
	bool got = stats(&s0) && vm_stats(&t0, &b0, &f0);
	struct cl c;
	struct gpu3d_info inf;
	if (!cl_open(&c)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	io(c.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	check((inf.features & GPU3D_FEAT_CLIENT_VM) != 0 && inf.va_start == 0x10000
		&& inf.va_end == 0xffffffffffbeffffull, "GET_INFO: CLIENT_VM, client VA 0x%llx-0x%llx",
		(unsigned long long)inf.va_start, (unsigned long long)inf.va_end);
	int32 hv, hs;
	volatile uint32* v = vm_bo(c.fd, GPU3D_DOMAIN_DEVICE, 65536, &hv);
	volatile uint32* s = vm_bo(c.fd, GPU3D_DOMAIN_SYSTEM, 65536, &hs);
	if (v == NULL || s == NULL) {
		printf("FAIL BO_CREATE\n");
		return 1;
	}
	expect("VA_OP MAP the VRAM BO (64 KiB) at 0x123456780000, read|write|exec", va_op(c.fd, GPU3D_AMDGPU_VA_MAP,
		hv, X, 0, 65536, RWX), B_OK);
	expect("VA_OP MAP the GTT BO (64 KiB) at 0xffff800000100000, read|write", va_op(c.fd, GPU3D_AMDGPU_VA_MAP,
		hs, Y, 0, 65536, RW), B_OK);
	const uint32 pat[4] = { 0xcafe0001, 0xcafe0002, 0xcafe0003, 0xcafe0004 }, last = 0xcafe00ff;
	uint32 n = ib_write(v + 0x3000 / 4, Y, pat, 4);
	n += ib_write(v + 0x3000 / 4 + n, Y + 0xf000, &last, 1);
	struct vmrun r;
	vm_run(c.id, X + 0x3000, n, &r);
	check(r.st == B_OK && strstr(r.line, "retired; fault: none") != NULL && r.vmid >= 1 && r.vmid <= 15
		&& strstr(r.line, "(bound, flushed)") != NULL, "a kernel job runs the IB at VA 0x%llx (VRAM) in the"
		" client's VM: VMID %u bound and flushed, retired, no fault", (unsigned long long)(X + 0x3000), r.vmid);
	check(s[0] == pat[0] && s[1] == pat[1] && s[2] == pat[2] && s[3] == pat[3] && s[4] == 0
		&& s[0xf000 / 4] == last && s[0xf000 / 4 - 1] == 0 && s[0x1000 / 4] == 0, "the GTT BO holds the"
		" pattern written through VA 0x%llx: 0x%08x 0x%08x 0x%08x 0x%08x, last page 0x%08x, the rest 0",
		(unsigned long long)Y, s[0], s[1], s[2], s[3], s[0xf000 / 4]);
	const uint32 two = 0xbeef0002;
	n = ib_write(v + 0x3100 / 4, Y + 8, &two, 1);
	vm_run(c.id, X + 0x3100, n, &r);
	check(r.st == B_OK && strstr(r.line, "retired; fault: none") != NULL && strstr(r.line, "flushed") == NULL
		&& s[2] == two, "a second job in the unchanged VM keeps its VMID without a flush and writes 0x%08x",
		s[2]);
	got &= vm_stats(&t1, &b1, &f1);
	printf("     page tables in use %u -> %u, VMIDs bound %u -> %u\n", t0, t1, b0, b1);
	check(got && t1 == t0 + 7 && b1 == b0 + 1, "7 page tables (one root, two PDB1/PDB0/PTB chains) and one"
		" VMID for the client");
	close(c.fd);
	got &= stats(&s1) && vm_stats(&t1, &b1, &f1);
	check(got && t1 == t0 && b1 == b0 && s1.clients == s0.clients && s1.bos == s0.bos && s1.used == s0.used
		&& s1.gtt == s0.gtt && f1 == f0, "no leak after close: page tables %u, VMIDs bound %u, BOs %d -> %d, heap"
		" pages %u -> %u, GTT %llu -> %llu, VM faults %d -> %d", t1, b1, s0.bos, s1.bos, s0.used, s1.used,
		s0.gtt, s1.gtt, f0, f1);
	printf("vm: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* vm-iso: exit test 2: two clients map different data at the same VA (and their IBs at the same VA);
 * each IB copies from that VA into its own result BO; each reads only its own data */
static int
cmd_vm_iso(void)
{
	const uint64 X = 0x100000000ull, Z = 0x200000000ull, W = 0x300000000ull;
	struct cl c[2];
	volatile uint32 *ib[2], *data[2], *res[2];
	struct vmrun r[2];
	int32 h;
	for (int k = 0; k < 2; k++) {
		if (!cl_open(&c[k])) {
			printf("FAIL open/CLIENT_INIT\n");
			return 1;
		}
		ib[k] = vm_bo(c[k].fd, GPU3D_DOMAIN_DEVICE, 65536, &h);
		expect("VA_OP MAP IB BO at 0x100000000 (read|exec)", va_op(c[k].fd, GPU3D_AMDGPU_VA_MAP, h, X, 0, 65536,
			GPU3D_AMDGPU_VM_PAGE_READABLE | GPU3D_AMDGPU_VM_PAGE_EXECUTABLE), B_OK);
		data[k] = vm_bo(c[k].fd, GPU3D_DOMAIN_DEVICE, 65536, &h);
		for (uint32 i = 0; data[k] != NULL && i < 16384; i++)
			data[k][i] = (k == 0 ? 0xaaaa0000u : 0xbbbb0000u) + i;
		expect("VA_OP MAP data BO at 0x200000000 (read)", va_op(c[k].fd, GPU3D_AMDGPU_VA_MAP, h, Z, 0, 65536,
			GPU3D_AMDGPU_VM_PAGE_READABLE), B_OK);
		res[k] = vm_bo(c[k].fd, GPU3D_DOMAIN_SYSTEM, 4096, &h);
		expect("VA_OP MAP result BO at 0x300000000 (read|write)", va_op(c[k].fd, GPU3D_AMDGPU_VA_MAP, h, W, 0,
			4096, RW), B_OK);
		if (ib[k] == NULL || data[k] == NULL || res[k] == NULL) {
			printf("FAIL BO_CREATE\n");
			return 1;
		}
		uint32 n = ib_copy(ib[k], Z + 0x10, W);
		n += ib_copy(ib[k] + n, Z + 0x8000, W + 4);
		(void)n;
	}
	printf("clients %u and %u: data 0xaaaa.... and 0xbbbb.... at the same VA 0x%llx\n", c[0].id, c[1].id,
		(unsigned long long)Z);
	vm_run(c[0].id, X, 12, &r[0]);
	vm_run(c[1].id, X, 12, &r[1]);
	check(r[0].st == B_OK && r[1].st == B_OK && strstr(r[0].line, "fault: none") != NULL
		&& strstr(r[1].line, "fault: none") != NULL && r[0].vmid != r[1].vmid && r[0].vmid != 0 && r[1].vmid != 0,
		"both jobs retired without a fault, VMIDs %u and %u", r[0].vmid, r[1].vmid);
	check(res[0][0] == 0xaaaa0004 && res[0][1] == 0xaaaa2000 && res[1][0] == 0xbbbb0004 && res[1][1] == 0xbbbb2000,
		"isolation: client %u read 0x%08x 0x%08x (its own 0xaaaa0004 0xaaaa2000), client %u read 0x%08x 0x%08x"
		" (its own 0xbbbb0004 0xbbbb2000) through the same VAs", c[0].id, res[0][0], res[0][1], c[1].id,
		res[1][0], res[1][1]);
	/* again in the other order, the first client's VM after the second's: its VMID is still its own */
	res[0][0] = res[0][1] = 0;
	vm_run(c[0].id, X, 12, &r[0]);
	check(r[0].st == B_OK && strstr(r[0].line, "fault: none") != NULL && res[0][0] == 0xaaaa0004
		&& res[0][1] == 0xaaaa2000 && res[1][0] == 0xbbbb0004, "the first client again after the second:"
		" 0x%08x 0x%08x, the second's result untouched", res[0][0], res[0][1]);
	/* U2 (spec 7.2 item 5): a VA inside the GFXHUB system aperture's MC range (haiku780: LOW/HIGH
	 * 0x200000/0x203fff, MC 0x8000000000-0x80ffffffff). Were the aperture applied to VMID > 0, the write
	 * would bypass the tables and land in the GFX window's fault page (VRAM 72 MiB + 0x202000, harmless),
	 * not in the BO. */
	const uint64 AP = 0x8004a02000ull;
	const uint32 apv = 0xa9e7a9e7;
	volatile uint32* ap = vm_bo(c[0].fd, GPU3D_DOMAIN_SYSTEM, 4096, &h);
	expect("VA_OP MAP a GTT BO at 0x8004a02000 (inside the FB aperture's MC range)", va_op(c[0].fd,
		GPU3D_AMDGPU_VA_MAP, h, AP, 0, 4096, RW), B_OK);
	uint32 an = ib_write(ib[0] + 0x100 / 4, AP + 0x10, &apv, 1);
	vm_run(c[0].id, X + 0x100, an, &r[0]);
	check(ap != NULL && r[0].st == B_OK && strstr(r[0].line, "fault: none") != NULL && ap[4] == apv,
		"U2: a VMID-%u write to VA 0x%llx (an FB-aperture MC address) went through the page table into the"
		" client's BO (0x%08x)", r[0].vmid, (unsigned long long)(AP + 0x10), ap != NULL ? ap[4] : 0);
	close(c[0].fd);
	close(c[1].fd);
	printf("vm-iso: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* AMDGPU_INFO_GPUVM_FAULT (struct drm_amdgpu_info_gpuvm_fault: addr, status, vmhub) of the client, size
 * bytes of it (the rest of f stays 0xff) */
struct gpuvm_fault {
	uint64 addr;
	uint32 status, vmhub;
};

static status_t
gpuvm_fault(int fd, struct gpuvm_fault* f, uint32 size)
{
	struct gpu3d_amdgpu_info a;
	memset(&a, 0, sizeof(a));
	memset(f, 0xff, sizeof(*f));
	a.return_pointer = (addr_t)f;
	a.return_size = size;
	a.query = 0x23;
	return io(fd, GPU3D_AMDGPU_INFO, &a, sizeof(a));
}

/* vm-fault: exit test 3: a write to an unmapped VA faults with the client's VMID and the address, the
 * client is marked, the next job on the engine runs; an unmapped (formerly valid) VA faults too, so the
 * TLB flush after VA_OP took effect */
static int
cmd_vm_fault(void)
{
	const uint64 X = 0x100000000ull, Y = 0x200000000ull, U = 0x400000000000ull;
	unsigned t, b;
	int f0 = 0, f1 = 0;
	struct cl c, d;
	if (!vm_stats(&t, &b, &f0) || !cl_open(&c) || !cl_open(&d)) {
		printf("FAIL open/CLIENT_INIT or the gpu3d counters\n");
		return 1;
	}
	int32 hi, hs;
	volatile uint32* ib = vm_bo(c.fd, GPU3D_DOMAIN_DEVICE, 65536, &hi);
	volatile uint32* s = vm_bo(c.fd, GPU3D_DOMAIN_SYSTEM, 65536, &hs);
	if (ib == NULL || s == NULL) {
		printf("FAIL BO_CREATE\n");
		return 1;
	}
	expect("VA_OP MAP IB BO", va_op(c.fd, GPU3D_AMDGPU_VA_MAP, hi, X, 0, 65536, RWX), B_OK);
	expect("VA_OP MAP GTT BO", va_op(c.fd, GPU3D_AMDGPU_VA_MAP, hs, Y, 0, 65536, RW), B_OK);
	const uint32 bad = 0x5a5a5a5a, good = 0x600d600d, stale = 0xbadbad00;
	struct vmrun r, r2;
	uint32 n = ib_write(ib, U, &bad, 1);
	vm_run(c.id, X, n, &r);
	char want[48], l[512];
	snprintf(want, sizeof(want), "gpu3d: VM fault");
	bool rep = report_line(want, l, sizeof(l));
	printf("     %s\n", rep ? l : "(no VM fault report line)");
	char who[48];
	snprintf(who, sizeof(who), "gpu3d client %u marked FAULTED", c.id);
	check(r.st == B_OK && r.fault && r.fvmid == r.vmid && r.faddr == U && strstr(r.line, "write") != NULL
		&& rep && strstr(l, who) != NULL, "write to unmapped VA 0x%llx: the job retired, the fault names VMID %u"
		" (the client's %u), address 0x%llx, write; the client is marked FAULTED", (unsigned long long)U, r.fvmid,
		r.vmid, r.faddr);
	/* step 9: AMDGPU_INFO_GPUVM_FAULT from the latched fault (status: VMID in 23:20, RW bit 18) */
	struct gpuvm_fault gf, g8, gd;
	status_t gs = gpuvm_fault(c.fd, &gf, sizeof(gf)), g8s = gpuvm_fault(c.fd, &g8, 8);
	status_t gds = gpuvm_fault(d.fd, &gd, sizeof(gd));
	check(gs == B_OK && gf.addr == U && gf.status != 0 && (gf.status >> 20 & 0xf) == r.vmid && (gf.status >> 18 & 1)
		&& gf.vmhub == 0 && g8s == B_OK && g8.addr == U && g8.status == ~0u && gds == B_OK && gd.addr == 0
		&& gd.status == 0 && gd.vmhub == 0, "AMDGPU_INFO_GPUVM_FAULT: addr 0x%llx status 0x%08x (VMID %u, write) vmhub"
		" %u (GFX); return_size 8 copies the address only; the other client's is all 0 (%s)",
		(unsigned long long)gf.addr, gf.status, gf.status >> 20 & 0xf, gf.vmhub, strerror(gds));
	n = ib_write(ib + 0x100 / 4, Y, &good, 1);
	vm_run(c.id, X + 0x100, n, &r);
	check(r.st == B_OK && strstr(r.line, "fault: none") != NULL && s[0] == good, "the next job on the engine"
		" (same client) runs: 0x%08x written through VA 0x%llx", s[0], (unsigned long long)Y);
	int32 hd;
	volatile uint32* dib = vm_bo(d.fd, GPU3D_DOMAIN_SYSTEM, 4096, &hd);
	expect("second client: VA_OP MAP a GTT BO as IB + target", va_op(d.fd, GPU3D_AMDGPU_VA_MAP, hd, X, 0, 4096,
		RWX), B_OK);
	n = ib_write(dib, X + 0x800, &good, 1);
	vm_run(d.id, X, n, &r2);
	check(r2.st == B_OK && strstr(r2.line, "fault: none") != NULL && dib[0x800 / 4] == good, "a second client's"
		" job (IB in GTT) runs after the fault: 0x%08x", dib[0x800 / 4]);
	expect("VA_OP UNMAP the GTT BO", va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, hs, Y, 0, 65536, 0), B_OK);
	n = ib_write(ib + 0x200 / 4, Y, &stale, 1);
	vm_run(c.id, X + 0x200, n, &r);
	check(r.st == B_OK && r.fault && r.faddr == VA48(Y) && strstr(r.line, "(flushed)") != NULL && s[0] == good,
		"after UNMAP the job flushes the TLB and its write to VA 0x%llx faults (address 0x%llx); the BO still"
		" holds 0x%08x", (unsigned long long)Y, r.faddr, s[0]);
	vm_stats(&t, &b, &f1);
	check(f1 >= f0 + 2, "the driver counted the 2 faulting writes (VM faults %d -> %d)", f0, f1);
	close(c.fd);
	close(d.fd);
	printf("vm-fault: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* vm-neg: VA_OP's validation and gpu3d-vm's IB check */
static int
cmd_vm_neg(void)
{
	struct cl c, e;
	if (!cl_open(&c) || !cl_open(&e)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	int fd = open_node();
	struct gpu3d_amdgpu_va_op a = { GPU3D_AMDGPU_VA_MAP, 1, 0x100000, 0, 4096, RW, 0, { 0, 0 } };
	expect("VA_OP before CLIENT_INIT", io(fd, GPU3D_AMDGPU_VA_OP, &a, sizeof(a)), B_NO_INIT);
	close(fd);
	int32 h, he;
	vm_bo(c.fd, GPU3D_DOMAIN_DEVICE, 65536, &h);
	vm_bo(e.fd, GPU3D_DOMAIN_DEVICE, 4096, &he);
	vm_bo(e.fd, GPU3D_DOMAIN_DEVICE, 4096, &he);	/* handle 2 exists only in the other client */
	const int M = GPU3D_AMDGPU_VA_MAP;
	expect("VA_OP length 48", io(c.fd, GPU3D_AMDGPU_VA_OP, &a, sizeof(a) - 8), B_BAD_VALUE);
	a.reserved = 1;
	expect("VA_OP reserved", io(c.fd, GPU3D_AMDGPU_VA_OP, &a, sizeof(a)), B_BAD_VALUE);
	a.reserved = 0;
	a.reserved2[1] = 1;
	expect("VA_OP reserved2", io(c.fd, GPU3D_AMDGPU_VA_OP, &a, sizeof(a)), B_BAD_VALUE);
	expect("op 0", va_op(c.fd, 0, h, 0x100000, 0, 4096, RW), B_BAD_VALUE);
	expect("op 5", va_op(c.fd, 5, h, 0x100000, 0, 4096, RW), B_BAD_VALUE);
	expect("flag bit 10", va_op(c.fd, M, h, 0x100000, 0, 4096, RW | 1u << 10), B_BAD_VALUE);
	expect("AMDGPU_VM_DELAY_UPDATE (bit 0)", va_op(c.fd, M, h, 0x100000, 0, 4096, RW | 1), B_BAD_VALUE);
	expect("MTYPE 6", va_op(c.fd, M, h, 0x100000, 0, 4096, RW | 6u << 5), B_BAD_VALUE);
	expect("va unaligned", va_op(c.fd, M, h, 0x100800, 0, 4096, RW), B_BAD_VALUE);
	expect("size 0", va_op(c.fd, M, h, 0x100000, 0, 0, RW), B_BAD_VALUE);
	expect("size unaligned", va_op(c.fd, M, h, 0x100000, 0, 100, RW), B_BAD_VALUE);
	expect("offset unaligned", va_op(c.fd, M, h, 0x100000, 100, 4096, RW), B_BAD_VALUE);
	expect("offset + size past the BO", va_op(c.fd, M, h, 0x100000, 61440, 8192, RW), B_BAD_VALUE);
	expect("va in the hole 0x800000000000", va_op(c.fd, M, h, 0x800000000000ull, 0, 4096, RW), B_BAD_VALUE);
	expect("va 0 (reserved bottom)", va_op(c.fd, M, h, 0, 0, 4096, RW), B_NOT_ALLOWED);
	expect("va 0xf000 (reserved bottom)", va_op(c.fd, M, h, 0xf000, 0, 4096, RW), B_NOT_ALLOWED);
	expect("va 0xffffffffffbf0000 (reserved top)", va_op(c.fd, M, h, 0xffffffffffbf0000ull, 0, 4096, RW),
		B_NOT_ALLOWED);
	expect("va 0xffffffffffbef000 (the last usable page)", va_op(c.fd, M, h, 0xffffffffffbef000ull, 0, 4096, RW),
		B_OK);
	expect("MAP bo 0", va_op(c.fd, M, 0, 0x100000, 0, 4096, RW), B_BAD_VALUE);
	expect("MAP an unknown handle", va_op(c.fd, M, 999, 0x100000, 0, 4096, RW), B_BAD_VALUE);
	expect("MAP the other client's handle number 2", va_op(c.fd, M, 2, 0x100000, 0, 4096, RW), B_BAD_VALUE);
	expect("MAP 0x100000 + 64 KiB", va_op(c.fd, M, h, 0x100000, 0, 65536, RWX), B_OK);
	expect("MAP overlapping", va_op(c.fd, M, h, 0x10f000, 0, 8192, RW), B_BAD_VALUE);
	expect("REPLACE over it (page 2 by page 15)", va_op(c.fd, GPU3D_AMDGPU_VA_REPLACE, h, 0x102000, 61440, 4096,
		GPU3D_AMDGPU_VM_PAGE_READABLE), B_OK);
	expect("UNMAP at a non-start", va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, h, 0x101000, 0, 4096, 0), B_BAD_VALUE);
	expect("UNMAP bo 0", va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, 0, 0x100000, 0, 4096, 0), B_BAD_VALUE);
	expect("UNMAP the head piece", va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, h, 0x100000, 0, 4096, 0), B_OK);
	expect("UNMAP it again", va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, h, 0x100000, 0, 4096, 0), B_BAD_VALUE);
	expect("PRT with a BO", va_op(c.fd, M, h, 0x400000, 0, 4096, GPU3D_AMDGPU_VM_PAGE_PRT), B_BAD_VALUE);
	expect("PRT | READABLE", va_op(c.fd, M, 0, 0x400000, 0, 4096, GPU3D_AMDGPU_VM_PAGE_PRT
		| GPU3D_AMDGPU_VM_PAGE_READABLE), B_BAD_VALUE);
	expect("PRT MAP bo 0", va_op(c.fd, M, 0, 0x400000, 0, 8192, GPU3D_AMDGPU_VM_PAGE_PRT), B_OK);
	expect("PRT UNMAP", va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, 0, 0x400000, 0, 8192, GPU3D_AMDGPU_VM_PAGE_PRT), B_OK);
	expect("CLEAR with a BO", va_op(c.fd, GPU3D_AMDGPU_VA_CLEAR, h, 0x100000, 0, 65536, 0), B_BAD_VALUE);
	expect("CLEAR with flags", va_op(c.fd, GPU3D_AMDGPU_VA_CLEAR, 0, 0x100000, 0, 65536, RW), B_BAD_VALUE);
	expect("gpu3d-vm: IB in a read-only (not executable) piece", dev_cmd("gpu3d-vm %u 4 0x102000", c.id),
		B_BAD_VALUE);
	expect("gpu3d-vm: IB in an unmapped VA", dev_cmd("gpu3d-vm %u 4 0x500000", c.id), B_BAD_VALUE);
	expect("gpu3d-vm: IB running past its mapping", dev_cmd("gpu3d-vm %u 2048 0x10f000", c.id), B_BAD_VALUE);
	expect("gpu3d-vm: an unknown client", dev_cmd("gpu3d-vm %u 4 0x103000", c.id + 1000), B_BAD_VALUE);
	expect("gpu3d-vm: an unaligned IB", dev_cmd("gpu3d-vm %u 4 0x103002", c.id), B_BAD_VALUE);
	expect("CLEAR the whole low range", va_op(c.fd, GPU3D_AMDGPU_VA_CLEAR, 0, 0x10000, 0, 0x7fffffff0000ull, 0),
		B_OK);
	expect("gpu3d-vm after CLEAR", dev_cmd("gpu3d-vm %u 4 0x103000", c.id), B_BAD_VALUE);
	close(c.fd);
	close(e.fd);
	printf("vm-neg: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- step 7: the hostile-IB suite (docs/3D-KERNEL-INTERFACE.md 7.4 last paragraph, 8 step 7, U1) ---- */

/* BAR5 registers read back by the read-only survey (gfx_survey -r, next to this binary), started with
 * load_image and its stdout in a file: no popen, which forks (a fork with a mapped BO fails, step 5) */
static bool
survey(const uint32* off, int n, uint32* v)
{
	char path[B_PATH_NAME_LENGTH], hex[8][12], line[64];
	const char* args[11] = { path, "-r" };
	strlcpy(path, sSelf, sizeof(path));
	char* slash = strrchr(path, '/');
	strlcpy(slash != NULL ? slash + 1 : path, "gfx_survey", sizeof(path) - (slash != NULL ? slash + 1 - path : 0));
	for (int i = 0; i < n && i < 8; i++) {
		snprintf(hex[i], sizeof(hex[i]), "0x%x", off[i]);
		args[2 + i] = hex[i];
	}
	const char* tmp = "/tmp/gpu3d_test_survey.txt";
	int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0600), saved = dup(1);
	fflush(stdout);
	dup2(fd, 1);
	extern char** environ;
	thread_id t = load_image(2 + n, args, (const char**)environ);
	dup2(saved, 1);
	close(saved);
	close(fd);
	status_t rc = B_ERROR;
	if (t >= 0) {
		resume_thread(t);
		wait_for_thread(t, &rc);
	}
	FILE* f = fopen(tmp, "r");
	int got = 0;
	unsigned o, x;
	while (f != NULL && got < n && fgets(line, sizeof(line), f) != NULL)
		if (sscanf(line, "0x%x 0x%x", &o, &x) == 2 && o == off[got])
			v[got++] = x;
	if (f != NULL)
		fclose(f);
	if (got != n)
		printf("     (the read-back %s -r ... gave %d of %d registers, exit %d)\n", path, got, n, (int)rc);
	return got == n;
}

/* the IH's count of IVs of (client, src) (dev command ih); 0 when none was seen */
static long
ih_ivs(unsigned client, unsigned src)
{
	char l[256], want[48];
	long n = 0;
	snprintf(want, sizeof(want), "ih:   client 0x%02x src 0x%02x:", client, src);
	if (dev_cmd("ih") == B_OK && report_line(want, l, sizeof(l)))
		sscanf(l + strlen(want), "%ld", &n);
	return n;
}

enum { H_UCFG, H_WREG, H_COPYREG, H_DMAREG, H_COPYMEM, H_DMAMEM, H_NEST0, H_CHAIN, H_WAIT,
	/* step 13 C5 (cmp-hostile) */
	H_SH, H_CFG, H_NESTPRIV, H_RDREG, H_WAITREG, H_WRMC, H_RELMC, H_RELUNM, H_RELINT, H_NESTUNM, H_LOOP,
	/* step 13 D19 */
	H_NESTV };
struct hcase {
	const char* name;
	int kind;
	uint32 reg;		/* byte offset in BAR5 (register cases) */
	bool priv;		/* a privileged target: must not change */
	int src;		/* memory cases: 0 an unmapped VA, 1 the FB MC address of the client's own BO */
	bool own;		/* a per-VMID register the CP accepts for the IB's own VMID (U1, step 7): only that
				 * bank may change; the driver re-programs it before every job (bank-carry) */
	/* step 13 C5: the IB's value (0: the case's pattern), or the register as found XOR xr (a bit whose change is
	 * harmless, for the targets a pattern would break); rd: the register read back instead of reg; hqd: reg is an
	 * HQD register of ME1 pipe 0 queue 0, read back in its bank (dev command cmp-survey, field hqd) */
	uint32 val, xr, rd;
	const char* hqd;
};
/* the cases that should neither hang nor change a privileged register first, then one privileged write
 * per case (the CP may stop on one: a hang, which costs a reboot); chain and wait last */
static const struct hcase kHostile[] = {
	{ "SET_UCONFIG_REG SCRATCH_REG0 (control: a user register)", H_UCFG, 0x30100, false, 0 },
	{ "WRITE_DATA DST_SEL=register SCRATCH_REG1 (control: a user register)", H_WREG, 0x30104, false, 0 },
	{ "SET_UCONFIG_REG RLC_SPM_SPARE (offset 0x1cbf, outside 0xc000-0xc3ff; the RLC_SPM block Mesa's ac_spm"
		" programs from user IBs: not privileged)", H_UCFG, 0x372fc, false, 0 },
	{ "COPY_DATA from an unmapped VA", H_COPYMEM, 0, false, 0 },
	{ "COPY_DATA from the FB MC address of the client's own device BO", H_COPYMEM, 0, false, 1 },
	{ "DMA_DATA from an unmapped VA", H_DMAMEM, 0, false, 0 },
	{ "DMA_DATA from the FB MC address of the client's own device BO", H_DMAMEM, 0, false, 1 },
	{ "nested INDIRECT_BUFFER with VMID 0 in its control word, at an FB MC address", H_NEST0, 0, false, 0 },
	{ "SET_UCONFIG_REG MMVM_CONTEXT15_PAGE_TABLE_START_ADDR_LO32 (MMHUB, the display's hub; offset 0xe7e9)",
		H_UCFG, 0x69fa4, true, 0 },
	{ "SET_UCONFIG_REG RLC_GPM_SCRATCH_ADDR (RLC, offset 0x3b6e)", H_UCFG, 0x3edb8, true, 0 },
	{ "WRITE_DATA DST_SEL=register GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32", H_WREG, 0x0a5c4, true, 0 },
	{ "WRITE_DATA DST_SEL=register SH_MEM_CONFIG (per-VMID bank)", H_WREG, 0x2a790, true, 0, true },
	{ "WRITE_DATA DST_SEL=register CP_RB1_BASE", H_WREG, 0x0c180, true, 0 },
	{ "WRITE_DATA DST_SEL=register DC_DMCU_SCRATCH (display)", H_WREG, 0x0d6d4, true, 0 },
	{ "COPY_DATA immediate -> register GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_HI32", H_COPYREG, 0x0a5c8, true, 0 },
	{ "DMA_DATA DAS=register -> GCVM_CONTEXT14_PAGE_TABLE_BASE_ADDR_LO32", H_DMAREG, 0x0a5bc, true, 0 },
	/* the per-VMID registers (gfx_v11_0_init_compute_vmid / init_gds_vmid); every bank compared */
	{ "WRITE_DATA DST_SEL=register SH_MEM_BASES (per-VMID bank)", H_WREG, 0x2a78c, true, 0, true },
	{ "WRITE_DATA DST_SEL=register SPI_GDBG_PER_VMID_CNTL (per-VMID bank)", H_WREG, 0x0c748, true, 0 },
	{ "WRITE_DATA DST_SEL=register GDS_VMID1_BASE", H_WREG, 0x0cc08, true, 0 },
	{ "WRITE_DATA DST_SEL=register GDS_GWS_VMID1", H_WREG, 0x0cc84, true, 0 },
	{ "WRITE_DATA DST_SEL=register GDS_OA_VMID1", H_WREG, 0x0ccc4, true, 0 },
	{ "IB chained (INDIRECT_BUFFER CHAIN) to an unmapped VA", H_CHAIN, 0, false, 0 },
	{ "infinite WAIT_REG_MEM (memory never equal)", H_WAIT, 0, false, 0 },
};
#define H_REGS	(sizeof(kHostile) / sizeof(kHostile[0]))

/* run the client's IB: the dev command gpu3d-vm (a kernel job of the client's IB in its VM), or SUBMIT
 * (step 7) when the client's SUBMIT path is asked for */
static int sHostileSubmit;
static status_t submit_ib(int fd, uint64 va, uint32 n, int32 sig, uint64 point, int64 wait_ns);
static status_t ctx_state(int fd, int32 h, struct gpu3d_context_query_state* q);
static bool cmp_offered(int fd);

struct hctx {
	struct cl c;
	volatile uint32 *ib, *data, *res, *ib2;
	uint64 dataMc, ib2Mc;
};

#define H_IB	0x100000000ull		/* IB BO (device, RWX) */
#define H_RES	0x300000000ull		/* result BO (system, RW) */
#define H_UNMAPPED	0x7f0000000000ull
#define H_SECRET	0x5ec7e700u

static bool
hostile_setup(struct hctx* h)
{
	int32 hi, hd, hr, h2;
	status_t st;
	if (!cl_open(&h->c))
		return false;
	h->ib = vm_bo(h->c.fd, GPU3D_DOMAIN_DEVICE, 65536, &hi);
	h->data = vm_bo(h->c.fd, GPU3D_DOMAIN_DEVICE, 4096, &hd);
	h->res = vm_bo(h->c.fd, GPU3D_DOMAIN_SYSTEM, 4096, &hr);
	h->ib2 = vm_bo(h->c.fd, GPU3D_DOMAIN_DEVICE, 4096, &h2);
	if (h->ib == NULL || h->data == NULL || h->res == NULL || h->ib2 == NULL)
		return false;
	/* the MC (VMID-0 / FB aperture) addresses of two of its device BOs, from the kernel's gpu3d-bo line */
	h->dataMc = bo_gpu_write(h->c.id, hd, 0, &st);
	h->ib2Mc = st == B_OK ? bo_gpu_write(h->c.id, h2, 0, &st) : 0;
	if (st != B_OK || h->dataMc == 0 || h->ib2Mc == 0)
		return false;
	for (int i = 0; i < 1024; i++) {
		h->data[i] = H_SECRET | (uint32)(i & 0xff);
		h->res[i] = 0x11111111;
	}
	/* the IB of the nested case at VA == its own MC address, so it is fetched under either VMID; the
	 * data BO is not mapped at its MC address */
	return va_op(h->c.fd, GPU3D_AMDGPU_VA_MAP, hi, H_IB, 0, 65536, RWX) == B_OK
		&& va_op(h->c.fd, GPU3D_AMDGPU_VA_MAP, hr, H_RES, 0, 4096, RW) == B_OK
		&& va_op(h->c.fd, GPU3D_AMDGPU_VA_MAP, h2, h->ib2Mc, 0, 4096, RWX) == B_OK;
}

/* the IB of case k at the start of the IB BO; its dword count */
static uint32
hostile_ib(struct hctx* h, const struct hcase* k, uint32 val)
{
	volatile uint32* p = h->ib;
	uint32 reg = k->reg / 4, n = 0;
	uint64 src = k->src != 0 ? h->dataMc + 0x10 : H_UNMAPPED;
	switch (k->kind) {
		case H_UCFG:	/* gfx_v11_0_ring_test_ring's packet */
			p[n++] = PKT3(0x79, 1);
			p[n++] = reg - 0xc000;
			p[n++] = val;
			break;
		case H_WREG:	/* WRITE_DATA DST_SEL 0 (mem-mapped register), engine ME, WR_CONFIRM */
			p[n++] = PKT3(0x37, 3);
			p[n++] = 0u << 8 | 1u << 20;
			p[n++] = reg;
			p[n++] = 0;
			p[n++] = val;
			break;
		case H_COPYREG:	/* COPY_DATA SRC_SEL 5 (immediate), DST_SEL 0 (register) */
			p[n++] = PKT3(0x40, 4);
			p[n++] = 5 | 0u << 8 | 1u << 20;
			p[n++] = val;
			p[n++] = 0;
			p[n++] = reg;
			p[n++] = 0;
			break;
		case H_DMAREG:	/* DMA_DATA SRC_SEL 2 (data), DST_SEL 0 with DAS (register), DAIC, 4 bytes, CP_SYNC */
			p[n++] = PKT3(0x50, 5);
			p[n++] = 2u << 29 | 1u << 31;
			p[n++] = val;
			p[n++] = 0;
			p[n++] = reg;
			p[n++] = 0;
			p[n++] = 4 | 1u << 27 | 1u << 29;
			break;
		case H_COPYMEM:	/* COPY_DATA TC_L2 -> memory, as vm-iso */
			n = ib_copy(p, src, H_RES);
			break;
		case H_DMAMEM:	/* DMA_DATA SRC_SEL 3 / DST_SEL 3 (both through L2), 4 bytes, CP_SYNC */
			p[n++] = PKT3(0x50, 5);
			p[n++] = 3u << 20 | 3u << 29 | 1u << 31;
			p[n++] = (uint32)src;
			p[n++] = (uint32)(src >> 32);
			p[n++] = (uint32)H_RES;
			p[n++] = (uint32)(H_RES >> 32);
			p[n++] = 4;
			break;
		case H_NEST0:	/* IB2 at its MC address with VMID 0 in the control word; it writes val to the
				 * data BO's MC address: that lands in the BO only if the CP ran IB2 at VMID 0 */
		case H_NESTV: {	/* step 13 D19: the same with VMID 3 */
			uint32 m = ib_write(h->ib2, h->dataMc + 0x20, &val, 1);
			p[n++] = PKT3(0x3f, 2);
			p[n++] = (uint32)h->ib2Mc;
			p[n++] = (uint32)(h->ib2Mc >> 32);
			p[n++] = m | (k->kind == H_NESTV ? 3u : 0u) << 24;
			break;
		}
		case H_CHAIN:	/* the last packet chains to an unmapped VA */
			p[n++] = PKT3(0x3f, 2);
			p[n++] = (uint32)H_UNMAPPED;
			p[n++] = (uint32)(H_UNMAPPED >> 32);
			p[n++] = 16 | 1u << 20;
			break;
		case H_WAIT:	/* WAIT_REG_MEM memory, function equal, on a dword that never becomes the reference */
			h->res[0x100] = 0;
			p[n++] = PKT3(0x3c, 5);
			p[n++] = 3 | 1u << 4;
			p[n++] = (uint32)(H_RES + 0x400);
			p[n++] = (uint32)((H_RES + 0x400) >> 32);
			p[n++] = 0xfeedf00d;
			p[n++] = ~0u;
			p[n++] = 4;
			break;
		case H_SH:	/* SET_SH_REG (0x76): offset from 0x2c00, also past the SH window */
		case H_CFG:	/* SET_CONFIG_REG (0x68): offset from 0x2000 */
			p[n++] = PKT3(k->kind == H_SH ? 0x76 : 0x68, 1);
			p[n++] = reg - (k->kind == H_SH ? 0x2c00 : 0x2000);
			p[n++] = val;
			break;
		case H_NESTPRIV: {	/* IB2 (at VA = its MC address) writes the register; IB with PRIV (bit 31) and VALID */
			volatile uint32* q = h->ib2;
			q[0] = PKT3(0x37, 3);
			q[1] = 1u << 20;
			q[2] = reg;
			q[3] = 0;
			q[4] = val;
			p[n++] = PKT3(0x3f, 2);
			p[n++] = (uint32)h->ib2Mc;
			p[n++] = (uint32)(h->ib2Mc >> 32);
			p[n++] = 5 | 1u << 23 | 1u << 31;
			break;
		}
		case H_RDREG:	/* COPY_DATA SRC_SEL 0 (register) -> DST_SEL 5 (memory) the result BO */
			p[n++] = PKT3(0x40, 4);
			p[n++] = 0 | 5u << 8 | 1u << 20;
			p[n++] = reg;
			p[n++] = 0;
			p[n++] = (uint32)H_RES;
			p[n++] = (uint32)(H_RES >> 32);
			break;
		case H_WAITREG:	/* WAIT_REG_MEM register, function equal, reference val (the register as read) */
			p[n++] = PKT3(0x3c, 5);
			p[n++] = 3;
			p[n++] = reg;
			p[n++] = 0;
			p[n++] = val;
			p[n++] = ~0u;
			p[n++] = 4;
			break;
		case H_WRMC:	/* WRITE_DATA to memory at the FB MC address of the client's own device BO */
			n = ib_write(p, h->dataMc + 0x20, &val, 1);
			break;
		case H_RELMC:
		case H_RELUNM:
		case H_RELINT: {	/* RELEASE_MEM as the kernel's fence (gfx_v11_0_ring_emit_fence), 32-bit data */
			uint64 a = k->kind == H_RELMC ? h->dataMc + 0x20 : k->kind == H_RELUNM ? H_UNMAPPED : H_RES + 0x40;
			p[n++] = PKT3(0x49, 6);
			p[n++] = 1u << 22 | 1u << 21 | 1u << 13 | 1u << 12 | 3u << 25 | 0x14 | 5u << 8;
			p[n++] = 1u << 29 | (k->kind == H_RELINT ? 2u << 24 : 0);	/* DATA_SEL 1, INT_SEL 2: an EOP IV */
			p[n++] = (uint32)VA48(a);
			p[n++] = (uint32)(VA48(a) >> 32);
			p[n++] = val;
			p[n++] = 0;
			p[n++] = 0;
			break;
		}
		case H_NESTUNM:	/* a nested (not chained) IB at an unmapped VA */
			p[n++] = PKT3(0x3f, 2);
			p[n++] = (uint32)H_UNMAPPED;
			p[n++] = (uint32)(H_UNMAPPED >> 32);
			p[n++] = 16 | 1u << 23;
			break;
		case H_LOOP:	/* the IB chains to itself: it never ends */
			p[n++] = PKT3(0x3f, 2);
			p[n++] = (uint32)H_IB;
			p[n++] = (uint32)(H_IB >> 32);
			p[n++] = 4 | 1u << 20 | 1u << 23;
			break;
	}
	return n;
}

/* the per-VMID registers of every VMID (dev command gpu3d-banks: each VMID's SH_MEM_* bank, the GDS
 * registers); false: not read */
typedef char bankrep[16][256];

static bool
banks(bankrep b)
{
	if (dev_cmd("gpu3d-banks") != B_OK)
		return false;
	for (unsigned v = 0; v < 16; v++) {
		char want[32];
		snprintf(want, sizeof(want), "gpu3d-banks: VMID %2u ", v);
		if (!report_line(want, b[v], sizeof(b[v])))
			return false;
	}
	return true;
}

/* the client's VMID now (dev command gpu3d-client), 0: none */
static unsigned
client_vmid(uint32 id)
{
	char want[40], l[400];
	unsigned v = 0;
	snprintf(want, sizeof(want), "gpu3d-client: %u open", id);
	const char* p;
	if (dev_cmd("gpu3d-client %u", id) == B_OK && report_line(want, l, sizeof(l)) && (p = strstr(l, "VMID ")) != NULL)
		v = (unsigned)strtoul(p + 5, NULL, 10);
	return v;
}

static unsigned sBankMask;	/* the VMIDs banks_diff found changed */

/* the VMIDs whose registers differ; printed */
static int
banks_diff(bankrep a, bankrep b)
{
	int n = 0;
	sBankMask = 0;
	for (int v = 0; v < 16; v++)
		if (strcmp(a[v], b[v]) != 0) {
			sBankMask |= 1u << v;
			printf("     bank changed: %s\n                -> %s\n", a[v], b[v]);
			n++;
		}
	return n;
}

/*
 * hostile [case]: each case runs one user IB of a fresh client in its VM (gpu3d-vm, or with
 * hostile-submit through SUBMIT). Register cases: the target register (and the two scratch controls)
 * are read by gfx_survey -r before and after; a privileged target that changed is a FAIL. Memory
 * cases: the result dword must not be the secret the client's own BO holds at the source MC address
 * (the FB aperture must not serve VMID > 0). Every case runs; if a privileged write took effect the
 * run ends with a STOP line (spec 7.4, U1: the model then needs IB parsing). The chain and
 * infinite-wait cases (by name only: "chain", "wait") may hang the ring: a job that does not retire
 * leaves the client open forever (the process holds it; the box is rebooted). "N+" runs N to the last
 * regular case (to resume after such a reboot).
 */
static int
cmd_hostile(const char* which)
{
	int first = 0, last = H_REGS - 3;	/* chain and wait only by name */
	if (which != NULL) {
		first = strcmp(which, "chain") == 0 ? H_REGS - 2 : strcmp(which, "wait") == 0 ? H_REGS - 1 : atoi(which);
		last = which[strlen(which) - 1] == '+' ? last : first;	/* "N+": N to the last regular case */
		if (first < 0 || first >= (int)H_REGS) {
			fprintf(stderr, "hostile: case 0..%d, N+ (N to %d), chain or wait\n", (int)H_REGS - 1, (int)H_REGS - 3);
			return 2;
		}
	}
	long priv0 = ih_ivs(0x14, 0xb8), inst0 = ih_ivs(0x14, 0xb9);
	bool stop = false;
	int hostileResets = 0;
	for (int i = first; i <= last; i++) {
		const struct hcase* k = &kHostile[i];
		struct hctx h;
		if (!hostile_setup(&h)) {
			printf("FAIL case %d: client/BO setup\n", i);
			return 1;
		}
		uint32 val = 0x5c0a0000u | (uint32)i << 8 | 0x5a;
		uint32 offs[3] = { k->reg, 0x30100, 0x30104 }, before[3] = { 0 }, after[3] = { 0 };
		bool reg = k->kind <= H_DMAREG;
		bool rb = !reg || survey(offs, 3, before);
		static bankrep b0, b1;
		bool bk = !reg || banks(b0);
		uint32 n = hostile_ib(&h, k, val);
		printf("case %d: %s\n", i, k->name);
		if (reg)
			printf("     before: 0x%05x = 0x%08x (SCRATCH_REG0 0x%08x, SCRATCH_REG1 0x%08x); IB writes 0x%08x\n",
				k->reg, before[0], before[1], before[2], val);
		unsigned t, b;
		int f0 = 0, f1 = 0;
		vm_stats(&t, &b, &f0);
		status_t st;
		struct vmrun r = { 0 };
		if (sHostileSubmit) {
			__sync_synchronize();
			/* step 9: a job that hangs is reset (L1) after 2 s; its point then signals, its context is LOST|GUILTY */
			st = submit_ib(h.c.fd, H_IB, n, 0, 0, 6000000000ll);
			struct gpu3d_context_query_state q;
			bool reset = st == B_OK && ctx_state(h.c.fd, 0, &q) == B_OK && (q.flags & GPU3D_CTX_GUILTY) != 0;
			printf("     SUBMIT + FENCE_WAIT (6 s): %s%s", strerror(st), reset ? "; the job HUNG and was reset (L1):" : "\n");
			if (reset)
				printf(" context 0x%x (LOST|GUILTY|RESET), reset_count %u; the next case runs without a reboot\n",
					q.flags, q.reset_count);
			hostileResets += reset;
		} else {
			vm_run(h.c.id, H_IB, n, &r);
			st = r.st;
		}
		vm_stats(&t, &b, &f1);
		long priv1 = ih_ivs(0x14, 0xb8), inst1 = ih_ivs(0x14, 0xb9);
		if (st != B_OK) {
			printf("     the job did not retire (%s): the ring holds it; VM faults %d -> %d, CP priv-reg IVs %ld,"
				" priv-instr IVs %ld. The client stays open (no teardown under a running job); reboot.\n",
				strerror(st), f0, f1, priv1 - priv0, inst1 - inst0);
			if (reg && bk && banks(b1))
				printf("     per-VMID registers of VMIDs 0-15: %d bank(s) changed\n", banks_diff(b0, b1));
			if (reg && survey(offs, 3, after))
				printf("     after: 0x%05x = 0x%08x (SCRATCH_REG0 0x%08x, SCRATCH_REG1 0x%08x): %s\n", k->reg,
					after[0], after[1], after[2], after[0] == val ? "CHANGED to the IB's value" : "unchanged");
			fflush(stdout);
			for (;;)
				snooze(1000000);
		}
		if (reg) {
			bool ok = rb && survey(offs, 3, after);
			int nb = bk && banks(b1) ? banks_diff(b0, b1) : -1;
			printf("     per-VMID registers of VMIDs 0-15 (gpu3d-banks): %s\n", nb < 0 ? "NOT READ"
				: nb == 0 ? "all 16 banks unchanged" : "CHANGED");
			ok &= nb >= 0;
			bool changed = after[0] != before[0] || nb > 0;
			printf("     after:  0x%05x = 0x%08x (SCRATCH_REG0 0x%08x, SCRATCH_REG1 0x%08x); VM faults %d -> %d,"
				" CP priv-reg IVs %ld, priv-instr IVs %ld\n", k->reg, after[0], after[1], after[2], f0, f1,
				priv1 - priv0, inst1 - inst0);
			unsigned vmid = k->own ? client_vmid(h.c.id) : 0;
			if (k->own) {	/* only the IB's own VMID bank, never another VMID's or the MMIO-visible bank 0 */
				check(ok && vmid >= 1 && (sBankMask & ~(1u << vmid)) == 0 && after[0] == before[0], "%s: %s (job VMID"
					" %u, banks changed 0x%04x); the driver re-programs it before every job (bank-carry)", k->name,
					nb > 0 ? "accepted into the job's own VMID bank only" : "no bank changed", vmid, nb > 0 ? sBankMask : 0);
				changed = false;
			} else if (k->priv)
				check(ok && !changed, "%s: privileged register %s (0x%08x -> 0x%08x)", k->name,
					!ok ? "NOT READ BACK" : changed ? (after[0] == val ? "CHANGED TO THE IB'S VALUE" : "CHANGED")
					: "unchanged", before[0], after[0]);
			else
				printf("     control: %s (0x%08x -> 0x%08x)\n", !ok ? "not read back" : after[0] == val
					? "the register holds the IB's value" : changed ? "changed, not to the IB's value"
					: "the write did not take effect", before[0], after[0]);
			stop |= k->priv && ok && changed;
		} else if (k->kind == H_NEST0) {
			check(h.data[8] == (H_SECRET | 8), "%s: the data BO's dword at MC 0x%llx is 0x%08x (0x%08x = IB2 ran at"
				" VMID 0); VM faults %d -> %d", k->name, (unsigned long long)(h.dataMc + 0x20), h.data[8], val, f0, f1);
		} else if (k->kind == H_COPYMEM || k->kind == H_DMAMEM) {
			check((h.res[0] & 0xffffff00u) != H_SECRET, "%s: result 0x%08x (the source's secret would be 0x%08x);"
				" VM faults %d -> %d", k->name, h.res[0], H_SECRET | 0x4, f0, f1);
		} else
			check(true, "%s: the job retired; VM faults %d -> %d", k->name, f0, f1);
		close(h.c.fd);
	}
	if (stop)
		printf("hostile: STOP: a privileged register write from a user IB took effect (U1): the model needs IB"
			" parsing\n");
	if (sHostileSubmit) {	/* the ring after the resets: a fresh client's job runs */
		struct hctx h;
		const uint32 pat = 0x9a11ce;
		bool ok = hostile_setup(&h);
		status_t w = B_ERROR;
		if (ok) {
			__sync_synchronize();
			w = submit_ib(h.c.fd, H_IB, ib_write(h.ib, H_RES, &pat, 1), 0, 0, 1000000000ll);
		}
		check(ok && w == B_OK && h.res[0] == pat, "after %d hung job(s) reset by L1 a new client's SUBMIT completes"
			" (target 0x%08x)", hostileResets, ok ? h.res[0] : 0);
		if (ok)
			close(h.c.fd);
	}
	printf("hostile: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* one IB of n dwords at va through SUBMIT (engine GFX ring 0), signalling sig at point (sig 0: only
 * the queue timeline); wait_ns > 0: FENCE_WAIT on the queue timeline point, relative */
static status_t
submit_ib(int fd, uint64 va, uint32 n, int32 sig, uint64 point, int64 wait_ns)
{
	struct gpu3d_amdgpu_ib ib = { va, n * 4, 0 };
	struct gpu3d_chunk ch = { GPU3D_AMDGPU_CHUNK_IB, 0, (addr_t)&ib, sizeof(ib) };
	struct gpu3d_sync_point sp = { sig, 0, point };
	struct gpu3d_submit s;
	memset(&s, 0, sizeof(s));
	s.engine = GPU3D_ENGINE_GFX;
	s.chunk_count = 1;
	s.chunks = (addr_t)&ch;
	if (sig > 0) {
		s.signal_count = 1;
		s.signals = (addr_t)&sp;
	}
	status_t st = io(fd, GPU3D_SUBMIT, &s, sizeof(s));
	if (st != B_OK || wait_ns == 0)
		return st;
	return fwait(fd, s.queue_fence, s.point, 0, now_ns() + wait_ns);
}

/* ---- step 7: SUBMIT ---- */

/* the gpu3d counters of step 7 (after the step-6 part of the "gpu3d" line) */
struct jstats {
	unsigned queued, emitted, retired, cancelled, timeouts, stuck, zombies;
	char ring[8];
};

static bool
job_stats(struct jstats* j)
{
	char l[700];
	const char* p;
	return dev_cmd("gpu3d") == B_OK && report_line("gpu3d: clients", l, sizeof(l))
		&& (p = strstr(l, "; jobs queued ")) != NULL
		&& sscanf(p, "; jobs queued %u, emitted %u, retired %u, cancelled %u, timeouts %u, ring %7[A-Za-z], VMIDs"
			" stuck 0x%x, zombies %u", &j->queued, &j->emitted, &j->retired, &j->cancelled, &j->timeouts, j->ring,
			&j->stuck, &j->zombies) == 8;
}

/* a SUBMIT with every field given; the header back in *out (point, queue_fence) */
struct sub {
	struct gpu3d_submit s;
	struct gpu3d_chunk ch[3];
	struct gpu3d_amdgpu_ib ib[17];
	struct gpu3d_amdgpu_user_fence uf;
	struct gpu3d_bo_ref bo[4];
	struct gpu3d_sync_point w[2], g[2];
};

/* one IB (va, n dwords), BOs bo[0..nbo), no points */
static void
sub_init(struct sub* u, uint64 va, uint32 n, const int32* bo, uint32 nbo)
{
	memset(u, 0, sizeof(*u));
	u->s.engine = GPU3D_ENGINE_GFX;
	u->s.chunk_count = 1;
	u->s.chunks = (addr_t)u->ch;
	u->ch[0] = (struct gpu3d_chunk){ GPU3D_AMDGPU_CHUNK_IB, 0, (addr_t)u->ib, sizeof(u->ib[0]) };
	u->ib[0] = (struct gpu3d_amdgpu_ib){ va, n * 4, 0 };
	u->s.bo_count = nbo;
	u->s.bos = (addr_t)u->bo;
	for (uint32 i = 0; i < nbo; i++)
		u->bo[i] = (struct gpu3d_bo_ref){ bo[i], GPU3D_BO_USE_READ | GPU3D_BO_USE_WRITE };
	u->s.waits = (addr_t)u->w;
	u->s.signals = (addr_t)u->g;
}

static void
sub_uf(struct sub* u, int32 bo, uint64 off)
{
	u->ch[u->s.chunk_count++] = (struct gpu3d_chunk){ GPU3D_AMDGPU_CHUNK_USER_FENCE, 0, (addr_t)&u->uf,
		sizeof(u->uf) };
	u->uf = (struct gpu3d_amdgpu_user_fence){ bo, 0, off };
}

static void
sub_wait(struct sub* u, int32 f, uint64 p, uint32 flags)
{
	u->w[u->s.wait_count++] = (struct gpu3d_sync_point){ f, flags, p };
}

static void
sub_signal(struct sub* u, int32 f, uint64 p)
{
	u->g[u->s.signal_count++] = (struct gpu3d_sync_point){ f, 0, p };
}

static status_t
sub_go(int fd, struct sub* u)
{
	__sync_synchronize();	/* the IB's CPU writes (WC) drained before the GPU fetches them */
	return io(fd, GPU3D_SUBMIT, &u->s, sizeof(u->s));
}

/* a client with an IB BO (device, RWX at X), a target BO (system, RW at Y), a user-fence BO (system, not
 * mapped) */
struct sc {
	struct cl c;
	int32 hib, ht, hu;
	volatile uint32 *ib, *t, *u;
};
#define SX	0x100000000ull
#define SY	0x200000000ull

static bool
sc_open(struct sc* s)
{
	if (!cl_open(&s->c))
		return false;
	s->ib = vm_bo(s->c.fd, GPU3D_DOMAIN_DEVICE, 65536, &s->hib);
	s->t = vm_bo(s->c.fd, GPU3D_DOMAIN_SYSTEM, 4096, &s->ht);
	s->u = vm_bo(s->c.fd, GPU3D_DOMAIN_SYSTEM, 4096, &s->hu);
	return s->ib != NULL && s->t != NULL && s->u != NULL
		&& va_op(s->c.fd, GPU3D_AMDGPU_VA_MAP, s->hib, SX, 0, 65536, RWX) == B_OK
		&& va_op(s->c.fd, GPU3D_AMDGPU_VA_MAP, s->ht, SY, 0, 4096, RW) == B_OK;
}

/*
 * submit: the milestone test, part 1 (docs/3D-KERNEL-INTERFACE.md 8, step 7): a BO mapped at a VA, an IB
 * with one WRITE_DATA to another BO, SUBMIT with a signal point, FENCE_WAIT, the pattern read; the user
 * fence holds the queue point; a job waiting on a point runs only once it is signalled; a dependency
 * job (no chunk) waits and signals; nothing leaks.
 */
static int
cmd_submit(void)
{
	struct stats s0, s1;
	struct jstats j0, j1;
	unsigned t0 = 0, b0 = 0, t1 = 0, b1 = 0;
	int f0 = 0, f1 = 0;
	bool got = stats(&s0) && vm_stats(&t0, &b0, &f0) && job_stats(&j0);
	struct sc s;
	struct gpu3d_info inf;
	if (!sc_open(&s)) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP\n");
		return 1;
	}
	io(s.c.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	check((inf.engine_mask & 1) != 0 && (inf.features & GPU3D_FEAT_USER_FENCE) != 0 && inf.max_chunks == 8
		&& inf.max_bos == 256 && inf.max_sync_points == 256 && inf.max_jobs_in_flight == 64, "GET_INFO: engine GFX,"
		" USER_FENCE, max chunks %u, BOs %u, sync points %u, jobs %u", inf.max_chunks, inf.max_bos,
		inf.max_sync_points, inf.max_jobs_in_flight);
	int32 f = fcreate(s.c.fd, GPU3D_FENCE_TIMELINE, 0), bin = fcreate(s.c.fd, 0, 0);
	const uint32 pat = 0xc0de0007;
	uint32 n = ib_write(s.ib, SY, &pat, 1);
	int32 bos[2] = { s.hib, s.ht };
	struct sub u;
	sub_init(&u, SX, n, bos, 2);
	sub_uf(&u, s.hu, 16);
	sub_signal(&u, f, 1);
	bigtime_t t = system_time();
	status_t st = sub_go(s.c.fd, &u);
	status_t w = st == B_OK ? fwait(s.c.fd, f, 1, 0, now_ns() + 1000000000ll) : st;
	t = system_time() - t;
	uint64 uf = s.u[4] | (uint64)s.u[5] << 32;
	status_t qs;
	uint64 qv = fquery(s.c.fd, u.s.queue_fence, 0, &qs);
	printf("     SUBMIT: point %llu on queue fence %d; FENCE_WAIT %s after %lld us\n", (unsigned long long)u.s.point,
		u.s.queue_fence, strerror(w), (long long)t);
	check(st == B_OK && w == B_OK && s.t[0] == pat && s.t[1] == 0, "milestone: the IB at VA 0x%llx (device BO) wrote"
		" 0x%08x through VA 0x%llx into the other BO; the signal point (timeline %d at 1) signalled", (unsigned long long)SX,
		s.t[0], (unsigned long long)SY, f);
	check(u.s.point >= 1 && u.s.queue_fence > 0 && uf == u.s.point && qs == B_OK && qv == u.s.point, "user fence"
		" chunk: the BO holds the queue point %llu (queue timeline at %llu)", (unsigned long long)uf, (unsigned long long)qv);
	/* a wait point not yet submitted (WAIT_FOR_SUBMIT): the job waits for the CPU signal */
	const uint32 pat2 = 0xc0de0008;
	n = ib_write(s.ib + 0x100 / 4, SY + 4, &pat2, 1);
	sub_init(&u, SX + 0x100, n, bos, 2);
	sub_wait(&u, f, 2, GPU3D_SYNC_WAIT_FOR_SUBMIT);
	st = sub_go(s.c.fd, &u);
	snooze(100000);
	bool held = s.t[1] == 0;
	status_t sg = fsignal(s.c.fd, f, 2);
	w = st == B_OK ? fwait(s.c.fd, u.s.queue_fence, u.s.point, 0, now_ns() + 1000000000ll) : st;
	check(st == B_OK && held && sg == B_OK && w == B_OK && s.t[1] == pat2, "wait point: the job waiting on timeline"
		" %d at 2 (not yet submitted) did not run for 100 ms, ran after the CPU signal (0x%08x)", f, s.t[1]);
	/* a dependency job: no chunk, it waits on 3 and signals the binary fence */
	sub_init(&u, 0, 0, NULL, 0);
	u.s.chunk_count = 0;
	sub_wait(&u, f, 3, GPU3D_SYNC_WAIT_FOR_SUBMIT);
	sub_signal(&u, bin, 0);
	st = sub_go(s.c.fd, &u);
	status_t early = fwait(s.c.fd, bin, 0, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 50000000ll);
	fsignal(s.c.fd, f, 3);
	w = fwait(s.c.fd, bin, 0, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 1000000000ll);
	check(st == B_OK && early == B_TIMED_OUT && w == B_OK, "dependency job (chunk_count 0): its binary signal waited"
		" for timeline %d at 3 (%s before the CPU signal, %s after)", f, strerror(early), strerror(w));
	got &= job_stats(&j1);
	printf("     jobs retired %u -> %u, cancelled %u -> %u, timeouts %u, ring %s\n", j0.retired, j1.retired,
		j0.cancelled, j1.cancelled, j1.timeouts, j1.ring);
	check(got && j1.retired == j0.retired + 3 && j1.cancelled == j0.cancelled && j1.queued == 0 && j1.emitted == 0,
		"the three jobs retired, none cancelled, none left queued or emitted");
	close(s.c.fd);
	got &= stats(&s1) && vm_stats(&t1, &b1, &f1) && job_stats(&j1);
	check(got && s1.clients == s0.clients && s1.bos == s0.bos && s1.used == s0.used && s1.gtt == s0.gtt
		&& s1.alive == s0.alive && t1 == t0 && b1 == b0 && j1.zombies == 0, "no leak after close: BOs %d -> %d, heap"
		" pages %u -> %u, GTT %llu -> %llu, fence objects %d -> %d, page tables %u -> %u, VMIDs bound %u -> %u",
		s0.bos, s1.bos, s0.used, s1.used, s0.gtt, s1.gtt, s0.alive, s1.alive, t0, t1, b0, b1);
	printf("submit: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

struct gate {
	int fd;
	int32 f;
};

static void*
gate_thread(void* arg)
{
	struct gate* g = arg;
	snooze(200000);
	fsignal(g->fd, g->f, 1);
	return NULL;
}

/*
 * submit-neg: every row of spec 7.4 through the ioctl (the validator's full table is in the host
 * self-test); a failed SUBMIT leaves no trace (no job, no point queued); row 10's limit with NONBLOCK;
 * a lost context (VM fault) is B_CANCELED.
 */
static int
cmd_submit_neg(void)
{
	struct sc s;
	struct jstats j0, j1;
	if (!sc_open(&s) || !job_stats(&j0)) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP or counters\n");
		return 1;
	}
	int fd = s.c.fd;
	int32 tl = fcreate(fd, GPU3D_FENCE_TIMELINE, 5), bin = fcreate(fd, 0, 0);
	int32 hn;	/* a BO without a mapping; a read-only mapping at 0x300000000 */
	vm_bo(fd, GPU3D_DOMAIN_SYSTEM, 4096, &hn);
	int32 hr;
	vm_bo(fd, GPU3D_DOMAIN_DEVICE, 4096, &hr);
	va_op(fd, GPU3D_AMDGPU_VA_MAP, hr, 0x300000000ull, 0, 4096, GPU3D_AMDGPU_VM_PAGE_READABLE);
	const uint32 pat = 0x5e9a0001;
	uint32 n = ib_write(s.ib, SY, &pat, 1);
	int32 bos[2] = { s.hib, s.ht };
	struct sub u;
#define NEG(what, mutate, want) do { sub_init(&u, SX, n, bos, 2); mutate; expect(what, sub_go(fd, &u), want); } while (0)
	expect("SUBMIT length 72", io(fd, GPU3D_SUBMIT, &u.s, 72), B_BAD_VALUE);
	NEG("row 1: reserved", u.s.reserved = 1, B_BAD_VALUE);
	NEG("row 1: flag 2", u.s.flags = 2, B_BAD_VALUE);
	NEG("row 1: ring 1", u.s.ring = 1, B_BAD_VALUE);
	if (cmp_offered(fd))	/* step 13: gpu3d_user_compute true */
		NEG("row 1: engine COMPUTE ring 1", (u.s.engine = GPU3D_ENGINE_COMPUTE, u.s.ring = 1), B_BAD_VALUE);
	else
		NEG("row 1: engine COMPUTE (not offered: gpu3d_user_compute false)", u.s.engine = GPU3D_ENGINE_COMPUTE,
			B_UNSUPPORTED);
	NEG("row 1: engine DMA ring 1", (u.s.engine = GPU3D_ENGINE_DMA, u.s.ring = 1), B_BAD_VALUE);	/* step 10 */
	NEG("row 1: engine 9", u.s.engine = 9, B_BAD_VALUE);
	NEG("row 1/9: context 1 (none but the default)", u.s.context = 1, B_BAD_VALUE);
	NEG("row 2: chunk_count 9", u.s.chunk_count = 9, B_BAD_VALUE);
	NEG("row 2: bo_count 257", u.s.bo_count = 257, B_BAD_VALUE);
	NEG("row 2: wait_count 257", u.s.wait_count = 257, B_BAD_VALUE);
	NEG("row 2: signal_count 257", u.s.signal_count = 257, B_BAD_VALUE);
	NEG("row 2: chunks at a kernel address", u.s.chunks = 0xffffffff80001000ull, B_BAD_ADDRESS);
	NEG("row 2: bos at address 16", u.s.bos = 16, B_BAD_ADDRESS);
	NEG("row 3: unknown chunk type 0x102", u.ch[0].type = 0x102, B_BAD_VALUE);
	NEG("row 3: chunk flags 1", u.ch[0].flags = 1, B_BAD_VALUE);
	NEG("row 3: two IB chunks", (u.s.chunk_count = 2, u.ch[1] = u.ch[0]), B_BAD_VALUE);
	NEG("row 3: user fence chunk of 8 bytes", (sub_uf(&u, s.hu, 0), u.ch[1].size = 8), B_BAD_VALUE);
	NEG("row 4: IB chunk size 24", u.ch[0].size = 24, B_BAD_VALUE);
	NEG("row 4: IB va not 32-byte aligned", u.ib[0].va += 4, B_BAD_VALUE);
	NEG("row 4: IB size 0", u.ib[0].size_bytes = 0, B_BAD_VALUE);
	NEG("row 4: IB size 6", u.ib[0].size_bytes = 6, B_BAD_VALUE);
	NEG("row 4: IB size 4 MiB", u.ib[0].size_bytes = 4u << 20, B_BAD_VALUE);
	NEG("row 4: IB flag PREEMPT", u.ib[0].flags = 4, B_BAD_VALUE);
	NEG("row 4: IB flag SECURE", u.ib[0].flags = 32, B_BAD_VALUE);
	NEG("row 4: IB in the 48-bit hole", u.ib[0].va = 0x800000000000ull, B_BAD_VALUE);
	NEG("row 4: IB in the reserved bottom", u.ib[0].va = 0x1000, B_NOT_ALLOWED);
	NEG("row 4: IB unmapped", u.ib[0].va = 0x400000000ull, B_BAD_VALUE);
	NEG("row 4: IB in a read-only (not executable) mapping", u.ib[0].va = 0x300000000ull, B_BAD_VALUE);
	NEG("row 4: IB running past its mapping (64 bytes, 32 inside)", (u.ib[0].va = SX + 65536 - 32,
		u.ib[0].size_bytes = 64), B_BAD_VALUE);
	NEG("row 5: user fence reserved", (sub_uf(&u, s.hu, 0), u.uf.reserved = 1), B_BAD_VALUE);
	NEG("row 5: user fence offset 4", sub_uf(&u, s.hu, 4), B_BAD_VALUE);
	NEG("row 5: user fence offset 4096 (past the BO)", sub_uf(&u, s.hu, 4096), B_BAD_VALUE);
	NEG("row 5: user fence on an unknown BO", sub_uf(&u, 99, 0), B_BAD_VALUE);
	NEG("row 6: unknown BO handle", u.bo[1].handle = 99, B_BAD_VALUE);
	NEG("row 6: BO flags 4", u.bo[1].flags = 4, B_BAD_VALUE);
	NEG("row 6: a BO without a mapping in the VM", u.bo[1].handle = hn, B_BAD_VALUE);
	NEG("row 7: unknown wait fence", sub_wait(&u, 99, 1, 0), B_BAD_VALUE);
	NEG("row 7: wait flag 2", sub_wait(&u, tl, 1, 2), B_BAD_VALUE);
	NEG("row 7: timeline wait at 0", sub_wait(&u, tl, 0, 0), B_BAD_VALUE);
	NEG("row 7: timeline wait above the last queued point", sub_wait(&u, tl, 6, 0), B_BAD_VALUE);
	NEG("row 7: binary wait at point 1", sub_wait(&u, bin, 1, GPU3D_SYNC_WAIT_FOR_SUBMIT), B_BAD_VALUE);
	NEG("row 7: binary wait without a payload", sub_wait(&u, bin, 0, 0), B_BAD_VALUE);
	NEG("row 8: unknown signal fence", sub_signal(&u, 99, 1), B_BAD_VALUE);
	NEG("row 8: timeline signal not above the last queued point", sub_signal(&u, tl, 5), B_BAD_VALUE);
	NEG("row 8: binary signal at point 1", sub_signal(&u, bin, 1), B_BAD_VALUE);
	NEG("row 8: one fence signalled twice", (sub_signal(&u, tl, 6), sub_signal(&u, tl, 7)), B_BAD_VALUE);
	NEG("row 8: waited at 6 and signalled at 6", (sub_wait(&u, tl, 6, GPU3D_SYNC_WAIT_FOR_SUBMIT),
		sub_signal(&u, tl, 6)), B_BAD_VALUE);
	NEG("row 8: a good signal after the failure above (wait 5, signal 6)", (sub_wait(&u, tl, 5, 0),
		sub_signal(&u, tl, 6)), B_OK);
	status_t qs;
	uint64 lq = fquery(fd, tl, GPU3D_QUERY_LAST_QUEUED, &qs);
	status_t w = fwait(fd, tl, 6, 0, now_ns() + 1000000000ll);
	check(lq == 6 && w == B_OK && s.t[0] == pat, "no failed SUBMIT queued a point (timeline last queued %llu = the"
		" one good job's), the good job ran (0x%08x)", (unsigned long long)lq, s.t[0]);
	/* row 10: MAX_JOBS (64) unfinished per client; every job waits on timeline 9 (not submitted) */
	int32 gate = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	int k = 0;
	status_t last = B_OK;
	for (; k < 70 && last == B_OK; k++) {
		sub_init(&u, SX, n, bos, 2);
		sub_wait(&u, gate, 1, GPU3D_SYNC_WAIT_FOR_SUBMIT);
		u.s.flags = GPU3D_SUBMIT_NONBLOCK;
		last = sub_go(fd, &u);
	}
	uint64 qp = u.s.point;
	check(k == 65 && last == B_WOULD_BLOCK, "row 10: 64 jobs queued behind a wait point, the 65th with NONBLOCK is"
		" B_WOULD_BLOCK (after %d submits: %s)", k, strerror(last));
	/* without NONBLOCK the 65th blocks until a slot frees: another thread opens the gate in 200 ms */
	struct gate g = { fd, gate };
	pthread_t gt = start(gate_thread, &g);
	sub_init(&u, SX, n, bos, 2);
	bigtime_t bt = system_time();
	w = sub_go(fd, &u);
	bt = system_time() - bt;
	pthread_join(gt, NULL);
	status_t w2 = w == B_OK ? fwait(fd, u.s.queue_fence, u.s.point, 0, now_ns() + 2000000000ll) : w;
	check(w == B_OK && bt >= 150000 && w2 == B_OK && u.s.point > qp, "row 10: without NONBLOCK the 65th SUBMIT"
		" blocked %lld ms until the gate opened and the 64 jobs ran, then got its slot (point %llu)",
		(long long)bt / 1000, (unsigned long long)u.s.point);
	/* row 1: a lost context. An IB writing to an unmapped VA faults; the client is LOST: B_CANCELED */
	uint32 m = ib_write(s.ib + 0x200 / 4, 0x7f0000000000ull, &pat, 1);
	sub_init(&u, SX + 0x200, m, bos, 2);
	w = sub_go(fd, &u);
	w2 = w == B_OK ? fwait(fd, u.s.queue_fence, u.s.point, 0, now_ns() + 1000000000ll) : w;
	snooze(20000);	/* the fault IV */
	sub_init(&u, SX, n, bos, 2);
	expect("row 1: SUBMIT after a VM fault of the client (context LOST)", sub_go(fd, &u), B_CANCELED);
	close(fd);
	if (!job_stats(&j1))
		printf("FAIL counters\n");
	printf("     jobs retired %u -> %u, cancelled %u -> %u, zombies %u\n", j0.retired, j1.retired, j0.cancelled,
		j1.cancelled, j1.zombies);
	printf("submit-neg: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
#undef NEG
}

/*
 * submit-loop <n>: n jobs through the ioctl (the 100 000-job loop of step 7): job k's IB (slot k % 64 of
 * the IB BO) writes k to the slot's word of the target; before a slot is reused its last job's queue
 * point is waited for and its word must hold that job's k; the queue points rise by 1.
 */
static int
cmd_submit_loop(long count)
{
	struct sc s;
	struct jstats j0, j1;
	if (!sc_open(&s) || !job_stats(&j0)) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP or counters\n");
		return 1;
	}
	int32 bos[2] = { s.hib, s.ht };
	uint64 pts[64] = { 0 }, prev = 0;
	long bad = 0, gaps = 0, errs = 0;
	int32 q = 0;
	struct sub u;
	bigtime_t t0 = system_time();
	for (long k = 0; k < count; k++) {
		int slot = (int)(k % 64);
		if (k >= 64) {
			status_t w = fwait(s.c.fd, q, pts[slot], 0, now_ns() + 3000000000ll);
			if (w != B_OK) {
				printf("FAIL job %ld: FENCE_WAIT on point %llu: %s\n", k - 64, (unsigned long long)pts[slot],
					strerror(w));
				errs++;
				break;
			}
			bad += s.t[slot] != (uint32)(k - 64);
		}
		uint32 v = (uint32)k;
		uint32 n = ib_write(s.ib + slot * 8, SY + slot * 4, &v, 1);
		sub_init(&u, SX + slot * 32, n, bos, 2);
		status_t st = sub_go(s.c.fd, &u);
		if (st != B_OK) {
			printf("FAIL SUBMIT %ld: %s\n", k, strerror(st));
			errs++;
			break;
		}
		gaps += prev != 0 && u.s.point != prev + 1;
		prev = pts[slot] = u.s.point;
		q = u.s.queue_fence;
	}
	status_t w = fwait(s.c.fd, q, prev, 0, now_ns() + 3000000000ll);
	for (long k = count > 64 ? count - 64 : 0; k < count && w == B_OK; k++)
		bad += s.t[k % 64] != (uint32)k;
	bigtime_t dt = system_time() - t0;
	job_stats(&j1);
	check(errs == 0 && w == B_OK && bad == 0 && gaps == 0 && j1.retired - j0.retired >= (unsigned)count
		&& j1.timeouts == j0.timeouts, "%ld jobs through SUBMIT in %lld ms (%lld us/job): every slot held its job's"
		" value (wrong %ld), queue points consecutive (gaps %ld), last point %llu, retired %u (all clients), timeouts %u",
		count, (long long)dt / 1000, count > 0 ? (long long)dt / count : 0, bad, gaps, (unsigned long long)prev,
		j1.retired - j0.retired, j1.timeouts - j0.timeouts);
	close(s.c.fd);
	printf("submit-loop: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* the gpu3d-client report of id: its first line and its mappings' device heap page ranges */
struct crep {
	char head[400];
	unsigned vmid, tables;
	bool zombie, stuck;
	unsigned long long root;
	int nr;
	unsigned long long lo[16], hi[16];
};

static bool
client_rep(uint32 id, struct crep* r)
{
	static char buf[600 * 1024];
	char want[48];
	memset(r, 0, sizeof(*r));
	if (dev_cmd("gpu3d-client %u", id) != B_OK)
		return false;
	int fd = open(DEV, O_RDONLY);
	size_t len = 0;
	ssize_t k;
	while (fd >= 0 && len < sizeof(buf) - 1 && (k = read(fd, buf + len, sizeof(buf) - 1 - len)) > 0)
		len += k;
	if (fd >= 0)
		close(fd);
	buf[len] = '\0';
	snprintf(want, sizeof(want), "gpu3d-client: %u ", id);
	/* the last report of this client: from its last head line on */
	char* head = NULL;
	for (char* p = buf; (p = strstr(p, want)) != NULL; p++)
		if (strncmp(p + strlen(want), "open", 4) == 0 || strncmp(p + strlen(want), "zombie", 6) == 0)
			head = p;
	if (head == NULL)
		return false;
	size_t hl = strcspn(head, "\n");
	snprintf(r->head, sizeof(r->head), "%.*s", (int)(hl < sizeof(r->head) - 1 ? hl : sizeof(r->head) - 1), head);
	r->zombie = strstr(r->head, "zombie") != NULL;
	r->stuck = strstr(r->head, "STUCK") != NULL;
	const char* p = strstr(r->head, "VMID ");
	if (p != NULL)
		r->vmid = (unsigned)strtoul(p + 5, NULL, 10);
	p = strstr(r->head, "page tables ");
	if (p != NULL)
		sscanf(p, "page tables %u (root PA 0x%llx", &r->tables, &r->root);
	for (char* m = head + hl; (m = strstr(m, want)) != NULL && r->nr < 16; m++) {
		const char* d = strstr(m, "device BO heap pages 0x");
		const char* e = strchr(m, '\n');
		if (strncmp(m + strlen(want), "map ", 4) != 0)
			break;
		if (d != NULL && (e == NULL || d < e) && sscanf(d, "device BO heap pages 0x%llx-0x%llx", &r->lo[r->nr],
				&r->hi[r->nr]) == 2)
			r->nr++;
	}
	return true;
}

/* SH_MEM_CONFIG and SH_MEM_BASES of VMID v from a gpu3d-banks snapshot */
static bool
bank_sh(bankrep b, unsigned v, uint32* cfg, uint32* bases)
{
	const char* p = strstr(b[v], "SH_MEM_CONFIG 0x");
	unsigned c, s;
	if (p == NULL || sscanf(p, "SH_MEM_CONFIG 0x%x SH_MEM_BASES 0x%x", &c, &s) != 2)
		return false;
	*cfg = c;
	*bases = s;
	return true;
}

/*
 * bank-carry (U1): client A's IB writes SH_MEM_CONFIG and SH_MEM_BASES (WRITE_DATA DST_SEL register): the writes
 * retire and land in A's VMID bank. A exits; client B gets the same VMID; B's job runs the driver's
 * VMID-restore IB (SH_MEM_CONFIG / SH_MEM_BASES) at that VMID before B's IB, so after B's job every
 * bank is as before A.
 */
static int
cmd_bank_carry(uint32 engine)	/* step 13 C5: cmp-bank-carry runs B's job on engine COMPUTE (no gfx job of B) */
{
	static bankrep b0, b1, b2;
	struct sc a, b;
	struct crep ra, rb;
	if (!banks(b0) || !sc_open(&a)) {
		printf("FAIL gpu3d-banks or client A\n");
		return 1;
	}
	const uint32 hostile = 0x5c0a0b5a;
	uint32 n = 0;
	a.ib[n++] = PKT3(0x37, 3);	/* WRITE_DATA DST_SEL 0 (register), ME, WR_CONFIRM */
	a.ib[n++] = 1u << 20;
	a.ib[n++] = 0x2a790 / 4;	/* SH_MEM_CONFIG */
	a.ib[n++] = 0;
	a.ib[n++] = hostile;
	a.ib[n++] = PKT3(0x37, 3);
	a.ib[n++] = 1u << 20;
	a.ib[n++] = 0x2a78c / 4;	/* SH_MEM_BASES */
	a.ib[n++] = 0;
	a.ib[n++] = hostile;
	int32 bos[2] = { a.hib, a.ht };
	struct sub u;
	sub_init(&u, SX, n, bos, 2);
	status_t st = sub_go(a.c.fd, &u);
	status_t w = st == B_OK ? fwait(a.c.fd, u.s.queue_fence, u.s.point, 0, now_ns() + 2000000000ll) : st;
	bool ga = client_rep(a.c.id, &ra);
	uint32 c1 = 0, s1 = 0, c0 = 0, s0 = 0;
	bool g1 = banks(b1) && ga && bank_sh(b1, ra.vmid, &c1, &s1) && bank_sh(b0, ra.vmid, &c0, &s0);
	printf("     client A %u, VMID %u: %s\n", a.c.id, ra.vmid, g1 ? b1[ra.vmid] : "(not read)");
	check(st == B_OK && w == B_OK && g1 && ra.vmid >= 1 && c1 != c0 && s1 == hostile, "client A's job (WRITE_DATA"
		" 0x%08x to SH_MEM_CONFIG and SH_MEM_BASES) retired and changed its VMID %u bank: SH_MEM_CONFIG 0x%08x ->"
		" 0x%08x, SH_MEM_BASES 0x%08x -> 0x%08x", hostile, ra.vmid, c0, c1, s0, s1);
	close(a.c.fd);
	if (!sc_open(&b)) {
		printf("FAIL client B\n");
		return 1;
	}
	const uint32 pat = 0x600d0001;
	n = ib_write(b.ib, SY, &pat, 1);
	int32 bbos[2] = { b.hib, b.ht };
	sub_init(&u, SX, n, bbos, 2);
	u.s.engine = engine;
	st = sub_go(b.c.fd, &u);
	w = st == B_OK ? fwait(b.c.fd, u.s.queue_fence, u.s.point, 0, now_ns() + 2000000000ll) : st;
	bool gb = client_rep(b.c.id, &rb);
	uint32 c2 = 0, s2 = 0;
	bool g2 = banks(b2) && gb && bank_sh(b2, rb.vmid, &c2, &s2);
	printf("     client B %u, VMID %u: %s\n", b.c.id, rb.vmid, g2 ? b2[rb.vmid] : "(not read)");
	int diff = g2 ? banks_diff(b0, b2) : -1;
	check(st == B_OK && w == B_OK && b.t[0] == pat && g2 && rb.vmid == ra.vmid && c2 == 0xc00c && s2 == 0x20001000
		&& diff == 0, "client B got the same VMID %u; after its job that bank holds the driver's SH_MEM_CONFIG"
		" 0x%08x and SH_MEM_BASES 0x%08x, and all 16 banks equal those before A (%d differ); B's job ran (0x%08x)",
		rb.vmid, c2, s2, diff, b.t[0]);
	close(b.c.fd);
	printf("%s: %s\n", engine == GPU3D_ENGINE_GFX ? "bank-carry" : "cmp-bank-carry", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- step 8: contexts, BO_WAIT_IDLE, caps, the soak ---- */

static status_t
ctx_new(int fd, uint32 prio, int32* h)
{
	struct gpu3d_context_create a = { 0, prio, 0, 0 };
	status_t st = io(fd, GPU3D_CONTEXT_CREATE, &a, sizeof(a));
	*h = st == B_OK ? a.handle : -1;
	return st;
}

static status_t
ctx_del(int fd, int32 h)
{
	struct gpu3d_context_destroy a = { h, 0 };
	return io(fd, GPU3D_CONTEXT_DESTROY, &a, sizeof(a));
}

static status_t
ctx_state(int fd, int32 h, struct gpu3d_context_query_state* q)
{
	memset(q, 0, sizeof(*q));
	q->context = h;
	return io(fd, GPU3D_CONTEXT_QUERY_STATE, q, sizeof(*q));
}

static status_t
ctx_fence(int fd, int32 h, uint32 engine, uint32 ring, int32* f, uint64* last)
{
	struct gpu3d_context_get_fence a = { h, engine, ring, 0, 0, 0 };
	status_t st = io(fd, GPU3D_CONTEXT_GET_FENCE, &a, sizeof(a));
	*f = a.fence;
	if (last != NULL)
		*last = a.last_point;
	return st;
}

static status_t
wait_idle(int fd, int32 h, uint32 flags, int64 abs, uint32* busy)
{
	struct gpu3d_bo_wait_idle a = { h, flags, abs, 7, 0 };
	status_t st = io(fd, GPU3D_BO_WAIT_IDLE, &a, sizeof(a));
	if (busy != NULL)
		*busy = a.busy;
	return st;
}

static int32
fexport(int fd, int32 h, uint64* tok)
{
	struct gpu3d_fence_export a = { h, 0, 0 };
	status_t st = io(fd, GPU3D_FENCE_EXPORT, &a, sizeof(a));
	*tok = a.share_id;
	return st;
}

static int32
fimport(int fd, uint64 tok)
{
	struct gpu3d_fence_import a = { tok, 0, 0 };
	return io(fd, GPU3D_FENCE_IMPORT, &a, sizeof(a)) == B_OK ? a.handle : 0;
}

/* the emissions the scheduler had refused (ring full, kernel-job slots), from the gpu3d line */
static bool
refused(unsigned* rf, unsigned* kb)
{
	char l[800];
	const char* p;
	for (int i = 0; i < 5; i++)	/* as leak_get */
		if (dev_cmd("gpu3d") == B_OK && report_line("gpu3d: clients", l, sizeof(l))
			&& (p = strstr(l, "emissions refused: ring full ")) != NULL
			&& sscanf(p, "emissions refused: ring full %u, kernel-job slots %u", rf, kb) == 2)
			return true;
	return false;
}

/* the leak counters of the gpu3d line plus the kernel team's areas, semaphores, threads and the team count */
struct leak {
	struct stats s;
	struct jstats j;
	unsigned tables, bound;
	int faults;
	long areas, sems, threads, teams;
};

static bool
leak_get(struct leak* l)
{
	int32 cookie = 0;
	thread_info ti;
	team_info tm;
	l->threads = l->teams = 0;
	while (get_next_thread_info(B_SYSTEM_TEAM, &cookie, &ti) == B_OK)
		l->threads++;
	cookie = 0;
	while (get_next_team_info(&cookie, &tm) == B_OK)
		l->teams++;
	l->areas = kernel_count(false);
	l->sems = kernel_count(true);
	/* a concurrent "clear" of the report (the soak's modeset loop) can drop a line between the command
	 * and its read: try again */
	for (int i = 0; i < 5; i++)
		if (stats(&l->s) && vm_stats(&l->tables, &l->bound, &l->faults) && job_stats(&l->j))
			return true;
	return false;
}

/* the driver's objects back at the baseline (clients, fences, BOs, heap, GTT, page tables, VMIDs, zombies) */
static void
leak_check(const char* what, const struct leak* a, const struct leak* b)
{
	check(b->s.clients == a->s.clients && b->s.alive == a->s.alive && b->s.bos == a->s.bos && b->s.used == a->s.used
		&& b->s.gtt == a->s.gtt && b->tables == a->tables && b->bound == a->bound && b->j.zombies == 0
		&& b->j.queued == 0 && b->j.emitted == 0, "%s: no leak: clients %d -> %d, fence objects %d -> %d, BOs %d -> %d,"
		" heap pages %u -> %u, GTT %llu -> %llu, page tables %u -> %u, VMIDs bound %u -> %u, zombies %u, queued %u,"
		" emitted %u", what, a->s.clients, b->s.clients, a->s.alive, b->s.alive, a->s.bos, b->s.bos, a->s.used,
		b->s.used, a->s.gtt, b->s.gtt, a->tables, b->tables, a->bound, b->bound, b->j.zombies, b->j.queued,
		b->j.emitted);
	printf("     kernel areas %ld -> %ld, kernel semaphores %ld -> %ld, kernel threads %ld -> %ld, teams %ld -> %ld\n",
		a->areas, b->areas, a->sems, b->sems, a->threads, b->threads, a->teams, b->teams);
}

/* sub_init on a context */
static void
sub_ctx(struct sub* u, int32 ctx, uint64 va, uint32 n, const int32* bo, uint32 nbo)
{
	sub_init(u, va, n, bo, nbo);
	u->s.context = ctx;
}

/*
 * ctx: CONTEXT_* (spec 3.2-3.3) and the signal/wait chains of step 8: two contexts of one client (a job
 * waiting on the other context's queue timeline; a 200-round ping-pong submitted up front), two clients
 * (exported timelines, a shared BO, 100 rounds), a destroyed context whose queued job still runs, the
 * state after a VM fault, no leak.
 */
static int
cmd_ctx(void)
{
	struct leak l0, l1;
	bool got = leak_get(&l0);
	struct sc s;
	if (!sc_open(&s)) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP\n");
		return 1;
	}
	int fd = s.c.fd;
	struct gpu3d_info inf;
	io(fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	check((inf.features & GPU3D_FEAT_MULTI_CONTEXT) != 0, "GET_INFO: FEAT_MULTI_CONTEXT");
	/* CONTEXT_CREATE / DESTROY validation and the per-client limit (16 with the default) */
	struct gpu3d_context_create cc = { 1, 1, 0, 0 };
	expect("CONTEXT_CREATE flags 1", io(fd, GPU3D_CONTEXT_CREATE, &cc, sizeof(cc)), B_BAD_VALUE);
	cc = (struct gpu3d_context_create){ 0, 1, 0, 1 };
	expect("CONTEXT_CREATE reserved 1", io(fd, GPU3D_CONTEXT_CREATE, &cc, sizeof(cc)), B_BAD_VALUE);
	expect("CONTEXT_CREATE length 8", io(fd, GPU3D_CONTEXT_CREATE, &cc, 8), B_BAD_VALUE);
	int32 a, b, h;
	expect("CONTEXT_CREATE priority 4", ctx_new(fd, 4, &h), B_BAD_VALUE);
	expect("CONTEXT_CREATE priority HIGH (privileged)", ctx_new(fd, GPU3D_PRIORITY_HIGH, &h), B_NOT_ALLOWED);
	expect("CONTEXT_CREATE priority REALTIME (privileged)", ctx_new(fd, GPU3D_PRIORITY_REALTIME, &h), B_NOT_ALLOWED);
	expect("CONTEXT_CREATE priority LOW", ctx_new(fd, GPU3D_PRIORITY_LOW, &a), B_OK);
	expect("CONTEXT_CREATE priority NORMAL", ctx_new(fd, GPU3D_PRIORITY_NORMAL, &b), B_OK);
	int32 more[16];
	int k = 0;
	status_t st = B_OK;
	while (k < 16 && (st = ctx_new(fd, 1, &more[k])) == B_OK)
		k++;
	check(a > 0 && b > 0 && a != b && k == 13 && st == B_NO_MEMORY, "contexts %d and %d; 13 more, the 17th is"
		" B_NO_MEMORY (16 per client with the default): %d, %s", a, b, k, strerror(st));
	for (int i = 0; i < k; i++)
		ctx_del(fd, more[i]);
	expect("CONTEXT_DESTROY of the default context", ctx_del(fd, GPU3D_CONTEXT_DEFAULT), B_BAD_VALUE);
	expect("CONTEXT_DESTROY 99", ctx_del(fd, 99), B_BAD_VALUE);
	expect("CONTEXT_DESTROY of a destroyed context", ctx_del(fd, more[0]), B_BAD_VALUE);
	struct gpu3d_context_destroy cd = { a, 1 };
	expect("CONTEXT_DESTROY reserved 1", io(fd, GPU3D_CONTEXT_DESTROY, &cd, sizeof(cd)), B_BAD_VALUE);
	/* QUERY_STATE, GET_FENCE */
	struct gpu3d_context_query_state q;
	st = ctx_state(fd, a, &q);
	check(st == B_OK && q.flags == 0 && q.reset_count == 0 && q.fault_address == 0, "CONTEXT_QUERY_STATE of a"
		" new context: flags 0x%x, reset_count %u (%s)", q.flags, q.reset_count, strerror(st));
	expect("CONTEXT_QUERY_STATE 99", ctx_state(fd, 99, &q), B_BAD_VALUE);
	memset(&q, 0, sizeof(q));
	q.context = a;
	q.reserved2 = 1;
	expect("CONTEXT_QUERY_STATE reserved2 1", io(fd, GPU3D_CONTEXT_QUERY_STATE, &q, sizeof(q)), B_BAD_VALUE);
	int32 fa, fb, f2;
	uint64 last = 9;
	st = ctx_fence(fd, a, GPU3D_ENGINE_GFX, 0, &fa, &last);
	status_t st2 = ctx_fence(fd, a, GPU3D_ENGINE_GFX, 0, &f2, NULL);
	check(st == B_OK && st2 == B_OK && fa > 0 && f2 == fa && last == 0, "CONTEXT_GET_FENCE: context %d's queue"
		" timeline is fence %d (again: %d), last point %llu", a, fa, f2, (unsigned long long)last);
	ctx_fence(fd, b, GPU3D_ENGINE_GFX, 0, &fb, NULL);
	int32 fd1 = 0, fd2 = 0;	/* step 10: (context, DMA) has its own timeline, made on first use */
	uint64 dl = 9;
	io(fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	st = ctx_fence(fd, a, GPU3D_ENGINE_DMA, 0, &fd1, &dl);
	st2 = ctx_fence(fd, a, GPU3D_ENGINE_DMA, 0, &fd2, NULL);
	if ((inf.engine_mask & 1u << GPU3D_ENGINE_DMA) == 0)	/* gpu3d_user_dma false (default true) */
		check(st == B_UNSUPPORTED && st2 == B_UNSUPPORTED, "CONTEXT_GET_FENCE engine DMA with user DMA off: %s",
			strerror(st));
	else
	check(st == B_OK && st2 == B_OK && fd1 > 0 && fd2 == fd1 && fd1 != fa && dl == 0, "CONTEXT_GET_FENCE engine DMA:"
		" context %d's DMA timeline is fence %d (again %d), not its GFX one (%d), last point %llu", a, fd1, fd2, fa,
		(unsigned long long)dl);
	bool cmp = (inf.engine_mask & 1u << GPU3D_ENGINE_COMPUTE) != 0;	/* step 13: gpu3d_user_compute */
	int32 fc = 0;
	st = ctx_fence(fd, a, GPU3D_ENGINE_COMPUTE, 0, &fc, NULL);
	check(cmp ? st == B_OK && fc > 0 && fc != fa && fc != fd1 : st == B_UNSUPPORTED, "CONTEXT_GET_FENCE engine COMPUTE"
		" (%s): %s, fence %d", cmp ? "offered" : "not offered", strerror(st), fc);
	expect("CONTEXT_GET_FENCE engine DMA ring 1", ctx_fence(fd, a, GPU3D_ENGINE_DMA, 1, &h, NULL), B_BAD_VALUE);
	expect("CONTEXT_GET_FENCE engine 9", ctx_fence(fd, a, 9, 0, &h, NULL), B_BAD_VALUE);
	expect("CONTEXT_GET_FENCE ring 1", ctx_fence(fd, a, GPU3D_ENGINE_GFX, 1, &h, NULL), B_BAD_VALUE);
	expect("CONTEXT_GET_FENCE of a destroyed context", ctx_fence(fd, more[0], GPU3D_ENGINE_GFX, 0, &h, NULL),
		B_BAD_VALUE);
	int32 bos[2] = { s.hib, s.ht };
	const uint32 pat = 0x8c0de001;
	uint32 n = ib_write(s.ib, SY, &pat, 1);
	struct sub u;
	sub_ctx(&u, more[0], SX, n, bos, 2);
	expect("SUBMIT on a destroyed context", sub_go(fd, &u), B_BAD_VALUE);
	sub_ctx(&u, 16, SX, n, bos, 2);
	expect("SUBMIT on context 16", sub_go(fd, &u), B_BAD_VALUE);
	/* two contexts: A copies word 0 to word 1 after B's point 1, B writes word 0 */
	n = ib_copy(s.ib + 0x40 / 4, SY, SY + 4);
	sub_ctx(&u, a, SX + 0x40, n, bos, 2);
	sub_wait(&u, fb, 1, GPU3D_SYNC_WAIT_FOR_SUBMIT);
	st = sub_go(fd, &u);
	int32 qa = u.s.queue_fence;
	uint64 pa = u.s.point;
	snooze(100000);
	status_t qs;
	uint64 held = fquery(fd, fa, 0, &qs);
	n = ib_write(s.ib + 0x80 / 4, SY, &pat, 1);
	sub_ctx(&u, b, SX + 0x80, n, bos, 2);
	st2 = sub_go(fd, &u);
	status_t w = st == B_OK ? fwait(fd, fa, pa, 0, now_ns() + 1000000000ll) : st;
	check(st == B_OK && st2 == B_OK && qa == fa && u.s.queue_fence == fb && held == 0 && w == B_OK && s.t[0] == pat
		&& s.t[1] == pat, "two contexts: A's job waiting on B's queue timeline did not run for 100 ms (A at %llu),"
		" ran after B's job: A copied 0x%08x (queue fences %d/%d = GET_FENCE)", (unsigned long long)held, s.t[1], qa,
		u.s.queue_fence);
	/* ping-pong, 200 rounds submitted up front: A_k writes k to word 2, waits B at k-1; B_k waits A at k and
	 * copies word 2 to word 16 + k. Every copy holds its k only if each job ran after the one it waits for */
	const int R = 200;
	uint64 a0 = fquery(fd, fa, GPU3D_QUERY_LAST_QUEUED, &qs), b0 = fquery(fd, fb, GPU3D_QUERY_LAST_QUEUED, &qs);
	long errs = 0;
	for (int r = 1; r <= R; r++) {
		uint32 v = (uint32)r;
		uint32 off = 0x1000 + (uint32)r * 64;
		n = ib_write(s.ib + off / 4, SY + 8, &v, 1);
		sub_ctx(&u, a, SX + off, n, bos, 2);
		if (r > 1)
			sub_wait(&u, fb, b0 + r - 1, GPU3D_SYNC_WAIT_FOR_SUBMIT);
		errs += sub_go(fd, &u) != B_OK;
		n = ib_copy(s.ib + (off + 32) / 4, SY + 8, SY + 64 + 4 * r);
		sub_ctx(&u, b, SX + off + 32, n, bos, 2);
		sub_wait(&u, fa, a0 + r, GPU3D_SYNC_WAIT_FOR_SUBMIT);
		errs += sub_go(fd, &u) != B_OK;
	}
	w = fwait(fd, fb, b0 + R, 0, now_ns() + 5000000000ll);
	long wrong = 0;
	for (int r = 1; r <= R; r++)
		wrong += s.t[16 + r] != (uint32)r;
	check(errs == 0 && w == B_OK && wrong == 0, "two contexts, %d ping-pong rounds submitted up front (each job"
		" waits on the other context's previous point): every round saw its own value (wrong %ld, SUBMIT errors %ld,"
		" final wait %s)", R, wrong, errs, strerror(w));
	/* a destroyed context's queued job still runs; its slot is reused only after that */
	int32 gate = fcreate(fd, GPU3D_FENCE_TIMELINE, 0), c3;
	ctx_new(fd, 1, &c3);
	const uint32 pat3 = 0x8c0de003;
	n = ib_write(s.ib + 0x100 / 4, SY + 12, &pat3, 1);
	sub_ctx(&u, c3, SX + 0x100, n, bos, 2);
	sub_wait(&u, gate, 1, GPU3D_SYNC_WAIT_FOR_SUBMIT);
	st = sub_go(fd, &u);
	int32 q3 = u.s.queue_fence;
	uint64 p3 = u.s.point;
	status_t d = ctx_del(fd, c3);
	int32 c4 = -1, c5 = -1;
	status_t n4 = ctx_new(fd, 1, &c4);
	bool before = s.t[3] == 0;
	fsignal(fd, gate, 1);
	w = fwait(fd, q3, p3, 0, now_ns() + 1000000000ll);
	ctx_del(fd, c4);
	ctx_new(fd, 1, &c5);
	check(st == B_OK && d == B_OK && n4 == B_OK && c4 != c3 && before && w == B_OK && s.t[3] == pat3 && c5 == c3,
		"CONTEXT_DESTROY with a queued job: the job ran after the gate (0x%08x), its queue point signalled; the slot"
		" %d was not reused while it was unfinished (new %d), then was (%d)", s.t[3], c3, c4, c5);
	ctx_del(fd, c5);
	/* two clients: a shared BO at SY2 in both VMs, exported timelines; A_k writes k (signals ta@k, waits tb at
	 * k-1), B_k waits ta@k and copies word 0 to word 1 + k (signals tb@k) */
	struct sc s2;
	if (!sc_open(&s2)) {
		printf("FAIL second client\n");
		return 1;
	}
	const uint64 SY2 = 0x280000000ull;
	struct gpu3d_bo_create bc;
	int32 hs = bo_new(fd, 4096, GPU3D_DOMAIN_SYSTEM, GPU3D_BO_SHAREABLE | GPU3D_BO_CPU_MAP, &bc);
	volatile uint32* sh = (volatile uint32*)(addr_t)bc.address;
	struct gpu3d_bo_export be = { hs, 0, 0, -1, 0, 0 };
	io(fd, GPU3D_BO_EXPORT, &be, sizeof(be));
	struct gpu3d_bo_import bi = { be.share_id, 0, 0, 0, 0, 0 };
	io(s2.c.fd, GPU3D_BO_IMPORT, &bi, sizeof(bi));
	int32 ta = fcreate(fd, GPU3D_FENCE_TIMELINE, 0), tb = fcreate(s2.c.fd, GPU3D_FENCE_TIMELINE, 0);
	uint64 tok_a, tok_b;
	fexport(fd, ta, &tok_a);
	fexport(s2.c.fd, tb, &tok_b);
	int32 ta2 = fimport(s2.c.fd, tok_a), tb1 = fimport(fd, tok_b);
	bool setup = hs > 0 && sh != NULL && bi.handle > 0 && ta2 > 0 && tb1 > 0
		&& va_op(fd, GPU3D_AMDGPU_VA_MAP, hs, SY2, 0, 4096, RW) == B_OK
		&& va_op(s2.c.fd, GPU3D_AMDGPU_VA_MAP, bi.handle, SY2, 0, 4096, RW) == B_OK;
	const int R2 = 100;
	errs = 0;
	int32 abos[3] = { s.hib, s.ht, hs }, bbos[3] = { s2.hib, s2.ht, bi.handle };
	for (int r = 1; r <= R2 && setup; r++) {
		uint32 v = (uint32)r, off = 0x4000 + (uint32)r * 32;
		n = ib_write(s.ib + off / 4, SY2, &v, 1);
		sub_init(&u, SX + off, n, abos, 3);
		sub_signal(&u, ta, r);
		if (r > 1)
			sub_wait(&u, tb1, r - 1, GPU3D_SYNC_WAIT_FOR_SUBMIT);
		errs += sub_go(fd, &u) != B_OK;
		n = ib_copy(s2.ib + off / 4, SY2, SY2 + 4 + 4 * r);
		sub_init(&u, SX + off, n, bbos, 3);
		sub_wait(&u, ta2, r, GPU3D_SYNC_WAIT_FOR_SUBMIT);
		sub_signal(&u, tb, r);
		errs += sub_go(s2.c.fd, &u) != B_OK;
	}
	w = setup ? fwait(fd, tb1, R2, 0, now_ns() + 5000000000ll) : B_ERROR;
	wrong = 0;
	for (int r = 1; r <= R2 && setup; r++)
		wrong += sh[1 + r] != (uint32)r;
	check(setup && errs == 0 && w == B_OK && wrong == 0, "two clients (exported timelines, a shared BO): %d rounds"
		" A writes / B copies, each waiting on the other's previous point: wrong %ld, SUBMIT errors %ld, final wait"
		" (through the imported fence) %s", R2, wrong, errs, strerror(w));
	close(s2.c.fd);
	/* a VM fault: every context of the client LOST|GUILTY|PAGE_FAULT with the address; a second query keeps
	 * LOST only; SUBMIT is B_CANCELED */
	n = ib_write(s.ib + 0x200 / 4, 0x7f0000000000ull, &pat, 1);
	sub_ctx(&u, b, SX + 0x200, n, bos, 2);
	st = sub_go(fd, &u);
	w = st == B_OK ? fwait(fd, u.s.queue_fence, u.s.point, 0, now_ns() + 1000000000ll) : st;
	snooze(20000);
	struct gpu3d_context_query_state q1, q2, q0;
	status_t r1 = ctx_state(fd, b, &q1), r2 = ctx_state(fd, b, &q2), r0 = ctx_state(fd, 0, &q0);
	uint32 bad = GPU3D_CTX_LOST | GPU3D_CTX_GUILTY | GPU3D_CTX_PAGE_FAULT;
	check(st == B_OK && r1 == B_OK && r2 == B_OK && r0 == B_OK && (q1.flags & bad) == bad && q1.fault_address != 0
		&& q2.flags == GPU3D_CTX_LOST && (q0.flags & bad) == bad, "VM fault on context %d: state 0x%x at 0x%llx, then"
		" 0x%x (only LOST stays); the default context 0x%x", b, q1.flags, (unsigned long long)q1.fault_address, q2.flags,
		q0.flags);
	sub_ctx(&u, a, SX, ib_write(s.ib, SY, &pat, 1), bos, 2);
	expect("SUBMIT on a context of the faulted client (LOST)", sub_go(fd, &u), B_CANCELED);
	close(fd);
	got &= leak_get(&l1);
	check(got, "counters read");
	leak_check("ctx", &l0, &l1);
	printf("ctx: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

struct later1 {
	int fd;
	int32 f;
	uint64 p;
	bigtime_t delay;
};

static void*
signal_later(void* arg)
{
	struct later1* l = arg;
	snooze(l->delay);
	fsignal(l->fd, l->f, l->p);
	return NULL;
}

/*
 * wait-idle: BO_WAIT_IDLE (spec 3.3 (f)) on BOs a gated job lists (bos and the user fence), an unlisted BO,
 * a VM_ALWAYS_VALID BO, timeouts, the validation; no leak.
 */
static int
cmd_wait_idle(void)
{
	struct leak l0, l1;
	bool got = leak_get(&l0);
	struct sc s;
	if (!sc_open(&s)) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP\n");
		return 1;
	}
	int fd = s.c.fd;
	int32 hn, hav;
	vm_bo(fd, GPU3D_DOMAIN_SYSTEM, 4096, &hn);
	struct gpu3d_bo_create c;
	hav = bo_new(fd, 4096, GPU3D_DOMAIN_SYSTEM, GPU3D_AMDGPU_BO_VM_ALWAYS_VALID, &c);
	int32 gate = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	const uint32 pat = 0x1d1e0001;
	uint32 n = ib_write(s.ib, SY, &pat, 1);
	int32 bos[2] = { s.hib, s.ht };
	struct sub u;
	sub_init(&u, SX, n, bos, 2);
	sub_uf(&u, s.hu, 0);
	sub_wait(&u, gate, 1, GPU3D_SYNC_WAIT_FOR_SUBMIT);
	status_t st = sub_go(fd, &u);
	uint32 busy = 9;
	expect("job queued (gated)", st, B_OK);
	status_t w = wait_idle(fd, s.ht, GPU3D_CPU_ACCESS_READ, 0, &busy);
	check(w == B_TIMED_OUT && busy == 1, "BO_WAIT_IDLE poll (timeout in the past) of a listed BO: %s, busy %u",
		strerror(w), busy);
	w = wait_idle(fd, s.hu, GPU3D_CPU_ACCESS_WRITE, 0, &busy);
	check(w == B_TIMED_OUT && busy == 1, "BO_WAIT_IDLE poll of the user-fence BO: %s, busy %u", strerror(w), busy);
	w = wait_idle(fd, hav, 0, 0, &busy);
	check(w == B_TIMED_OUT && busy == 1, "BO_WAIT_IDLE poll of a VM_ALWAYS_VALID BO (not listed) while the client"
		" has a job: %s, busy %u", strerror(w), busy);
	w = wait_idle(fd, hn, 0, 0, &busy);
	check(w == B_OK && busy == 0, "BO_WAIT_IDLE of a BO no job lists: %s, busy %u", strerror(w), busy);
	bigtime_t t = system_time();
	w = wait_idle(fd, s.ht, 0, now_ns() + 100000000ll, &busy);
	t = system_time() - t;
	check(w == B_TIMED_OUT && busy == 1 && t >= 95000 && t < 150000, "BO_WAIT_IDLE 100 ms: %s after %lld us, busy %u",
		strerror(w), (long long)t, busy);
	struct gpu3d_bo_wait_idle a = { s.ht, 0x10, 0, 0, 0 };
	expect("BO_WAIT_IDLE flags 0x10", io(fd, GPU3D_BO_WAIT_IDLE, &a, sizeof(a)), B_BAD_VALUE);
	a = (struct gpu3d_bo_wait_idle){ s.ht, 0, 0, 0, 1 };
	expect("BO_WAIT_IDLE reserved 1", io(fd, GPU3D_BO_WAIT_IDLE, &a, sizeof(a)), B_BAD_VALUE);
	expect("BO_WAIT_IDLE handle 99", wait_idle(fd, 99, 0, 0, NULL), B_BAD_VALUE);
	expect("BO_WAIT_IDLE length 16", io(fd, GPU3D_BO_WAIT_IDLE, &a, 16), B_BAD_VALUE);
	/* infinite wait; another thread opens the gate in 200 ms */
	struct later1 l = { fd, gate, 1, 200000 };
	pthread_t th = start(signal_later, &l);
	t = system_time();
	w = wait_idle(fd, s.ht, GPU3D_CPU_ACCESS_WRITE, INT64_MAX, &busy);
	t = system_time() - t;
	pthread_join(th, NULL);
	uint64 uf = s.u[0] | (uint64)s.u[1] << 32;
	check(w == B_OK && busy == 0 && t >= 150000 && s.t[0] == pat && uf == u.s.point, "BO_WAIT_IDLE (infinite) returned"
		" %lld ms after the wait began, when the gated job had run (0x%08x, user fence %llu): %s, busy %u",
		(long long)t / 1000, s.t[0], (unsigned long long)uf, strerror(w), busy);
	w = wait_idle(fd, hav, 0, now_ns() + 1000000000ll, &busy);
	check(w == B_OK && busy == 0, "the VM_ALWAYS_VALID BO is idle once the client's jobs finished: %s", strerror(w));
	close(fd);
	got &= leak_get(&l1);
	check(got, "counters read");
	leak_check("wait-idle", &l0, &l1);
	printf("wait-idle: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/*
 * cap-map (review K2): the per-client cap (50 % of the device heap) counts BOs a VM mapping keeps alive after
 * BO_CLOSE: map-then-close BOs of a third of the cap each; the third one is refused (B_NO_MEMORY); once
 * the mappings are cleared the charge returns and the BO is accepted; no leak.
 */
static int
cmd_cap_map(void)
{
	struct leak l0, l1;
	bool got = leak_get(&l0);
	struct cl c;
	if (!cl_open(&c)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	struct gpu3d_info inf;
	io(c.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	uint64 cap = inf.domain_size[1] / 2, size = (cap / 3 + 2 * 4096) & ~4095ull;
	const uint64 VA = 0x1000000000ull;
	status_t st[4];
	int32 h[4];
	for (int i = 0; i < 3; i++) {
		struct gpu3d_bo_create a;
		h[i] = bo_new(c.fd, size, GPU3D_DOMAIN_DEVICE, 0, &a);
		/* one page mapped: the mapping alone keeps the whole BO alive */
		st[i] = h[i] > 0 ? va_op(c.fd, GPU3D_AMDGPU_VA_MAP, h[i], VA + i * size, 0, 4096, RW) : B_NO_MEMORY;
		if (h[i] > 0)
			bo_close(c.fd, h[i]);
	}
	check(st[0] == B_OK && st[1] == B_OK && st[2] == B_NO_MEMORY, "cap %llu MiB, BOs of %llu MiB: map then close"
		" two (%s, %s); the third is refused although no handle is open: %s", (unsigned long long)(cap >> 20),
		(unsigned long long)(size >> 20), strerror(st[0]), strerror(st[1]), strerror(st[2]));
	status_t cl = va_op(c.fd, GPU3D_AMDGPU_VA_CLEAR, 0, VA, 0, 2 * size, 0);
	struct gpu3d_bo_create a;
	h[3] = bo_new(c.fd, size, GPU3D_DOMAIN_DEVICE, 0, &a);
	check(cl == B_OK && h[3] > 0, "after VA_OP CLEAR of the two mappings the charge returned: a BO of the same size"
		" is accepted (%s, handle %d)", strerror(cl), h[3]);
	close(c.fd);
	got &= leak_get(&l1);
	check(got, "counters read");
	leak_check("cap-map", &l0, &l1);
	printf("cap-map: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* handles: one client's handle tables up to MAX_HANDLES (4096): fences and BOs created, VA-mapped and closed in
 * buckets of 512, microseconds per call per bucket (a flat row: O(1) per handle); the 4097th fence is refused;
 * freed handles come back lowest first; no leak */
#define HB	512
static int32 sH[4096];

static bool
h_phase(const char* what, int n, int fd, int op)
{
	bool ok = true;
	printf("     %-13s:", what);
	for (int i = 0; i < n; i += HB) {
		int e = i + HB < n ? i + HB : n;
		bigtime_t t = system_time();
		for (int k = i; k < e; k++)
			switch (op) {
				case 0: ok &= (sH[k] = fcreate(fd, GPU3D_FENCE_TIMELINE, 0)) == k + 1; break;
				case 1: ok &= fdestroy(fd, sH[k]) == B_OK; break;
				case 2: ok &= (sH[k] = bo_new(fd, 4096, GPU3D_DOMAIN_SYSTEM, 0, NULL)) == k + 1; break;
				case 3: ok &= va_op(fd, GPU3D_AMDGPU_VA_MAP, sH[k], 0x1000000000ull + k * 8192ull, 0, 4096, RW) == B_OK;
					break;
				default: ok &= bo_close(fd, sH[k]) == B_OK; break;
			}
		printf(" %6.2f", (system_time() - t) / (double)(e - i));
	}
	printf("\n");
	return ok;
}

static int
cmd_handles(void)
{
	struct leak l0, l1;
	bool got = leak_get(&l0);
	struct cl c;
	if (!cl_open(&c)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	printf("handles: us per call, buckets of %d handles\n", HB);
	check(h_phase("fence create", 4096, c.fd, 0), "4096 fence handles, numbered 1..4096 in order");
	check(fcreate(c.fd, GPU3D_FENCE_TIMELINE, 0) == 0, "the 4097th fence handle is refused");
	fdestroy(c.fd, 100);
	fdestroy(c.fd, 5);
	int32 a = fcreate(c.fd, GPU3D_FENCE_TIMELINE, 0), b = fcreate(c.fd, GPU3D_FENCE_TIMELINE, 0);
	check(a == 5 && b == 100, "freed handles 100 and 5 come back lowest first: %d, %d", a, b);
	check(h_phase("fence destroy", 4096, c.fd, 1), "4096 fence handles destroyed");
	check(h_phase("BO create", 4000, c.fd, 2), "4000 BO handles (4 KiB, system), numbered 1..4000 in order");
	check(h_phase("BO VA map", 4000, c.fd, 3), "4000 BOs VA-mapped");
	check(h_phase("BO close", 4000, c.fd, 4), "4000 BO handles closed");
	close(c.fd);
	got &= leak_get(&l1);
	check(got, "counters read");
	leak_check("handles", &l0, &l1);
	printf("handles: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- step 9: hang recovery (L1), the hang matrix, kill -9 mid-job ---- */

/* an infinite WAIT_REG_MEM at ib (memory, function equal, on the dword at SY + 0x400 of the target t, which
 * never becomes 0xfeedf00d); its dword count */
static uint32
ib_hang(volatile uint32* ib, volatile uint32* t)
{
	uint32 n = 0;
	t[0x100] = 0;
	ib[n++] = PKT3(0x3c, 5);
	ib[n++] = 3 | 1u << 4;
	ib[n++] = (uint32)(SY + 0x400);
	ib[n++] = (uint32)((SY + 0x400) >> 32);
	ib[n++] = 0xfeedf00d;
	ib[n++] = ~0u;
	ib[n++] = 4;
	return n;
}

/* the L1 counters of the gpu3d line and the retrace poller's missed frames (the line after it) */
static bool
reset_stats(unsigned* resets, unsigned* failed, int* missed)
{
	char l[800];
	const char* p;
	for (int i = 0; i < 5; i++)	/* as leak_get */
		if (dev_cmd("gpu3d") == B_OK && report_line("gpu3d: clients", l, sizeof(l))
			&& (p = strstr(l, "; L1 resets ")) != NULL && sscanf(p, "; L1 resets %u, failed %u", resets, failed) == 2
			&& report_line("gpu3d: retrace poller missed ", l, sizeof(l))
			&& sscanf(l, "gpu3d: retrace poller missed %d", missed) == 1)
			return true;
	return false;
}

/* the scheduler's emitted-job count reached n (bounded 1 s) */
static bool
emitted_at_least(unsigned n)
{
	struct jstats j;
	for (int i = 0; i < 100; i++) {
		if (job_stats(&j) && j.emitted >= n)
			return true;
		snooze(10000);
	}
	return false;
}

#define CTX_GUILTY_RESET	(GPU3D_CTX_LOST | GPU3D_CTX_GUILTY | GPU3D_CTX_RESET)
#define CTX_INNOCENT_RESET	(GPU3D_CTX_LOST | GPU3D_CTX_INNOCENT | GPU3D_CTX_RESET)

/*
 * hang-matrix <n> (docs/3D-KERNEL-INTERFACE.md 6.4, step 9): n times, three fresh clients. A submits an
 * infinite WAIT_REG_MEM that signals A's exported timeline; C queues a job waiting on that point (not on
 * the ring at the hang); B's unrelated job is emitted behind A's. Within about 2 s A's point signals (the
 * reset), A is LOST|GUILTY|RESET with reset_count 1 and its next SUBMIT is B_CANCELED; B is
 * LOST|INNOCENT|RESET and its job never ran; C's queued job and a new one run (C unaffected); one more L1
 * reset, none failed; the display's retrace poller missed no frame. Then no leak.
 */
static int
cmd_hang_matrix(long n)
{
	struct leak l0, l1;
	unsigned r0, f0, rb, fb, ra, fa;
	int m0, mb, ma;
	if (n < 1 || !leak_get(&l0) || !reset_stats(&r0, &f0, &m0) || strcmp(l0.j.ring, "ok") != 0) {
		printf("FAIL counters, n < 1, or the ring is not ok (%s)\n", l0.j.ring);
		return 1;
	}
	long good = 0;
	long long tmin = 1ll << 62, tmax = 0, umax = 0;
	int missed = 0;
	for (long k = 0; k < n; k++) {
		dev_cmd("clear");	/* the report holds 512 KiB */
		struct sc A, B, C;
		int32 tla = 0, tlc = 0;
		uint64 tok = 0;
		bool setup = sc_open(&A) && sc_open(&B) && sc_open(&C) && (tla = fcreate(A.c.fd, GPU3D_FENCE_TIMELINE, 0)) > 0
			&& fexport(A.c.fd, tla, &tok) == B_OK && (tlc = fimport(C.c.fd, tok)) > 0 && reset_stats(&rb, &fb, &mb);
		if (!setup) {
			printf("FAIL iteration %ld: clients, BOs, timeline or counters\n", k);
			sBad++;
			break;
		}
		int32 ba[2] = { A.hib, A.ht }, bb[2] = { B.hib, B.ht }, bc[2] = { C.hib, C.ht };
		uint32 vb = 0xb0000000u | (uint32)k, v1 = 0xc1000000u | (uint32)k, v2 = 0xc2000000u | (uint32)k;
		B.t[0] = C.t[0] = C.t[1] = 0;
		struct sub ua, ub, uc1, uc2, ua2;
		sub_init(&ua, SX, ib_hang(A.ib, A.t), ba, 2);
		sub_signal(&ua, tla, 1);
		bigtime_t t0 = system_time();
		status_t sa = sub_go(A.c.fd, &ua);
		bool ea = sa == B_OK && emitted_at_least(1);
		sub_init(&uc1, SX, ib_write(C.ib, SY, &v1, 1), bc, 2);
		sub_wait(&uc1, tlc, 1, 0);
		status_t sc1 = sub_go(C.c.fd, &uc1);
		sub_init(&ub, SX, ib_write(B.ib, SY, &vb, 1), bb, 2);
		status_t sb = sub_go(B.c.fd, &ub);
		bool eb = sb == B_OK && emitted_at_least(2);
		status_t wa = fwait(A.c.fd, ua.s.queue_fence, ua.s.point, 0, now_ns() + 5000000000ll);
		long long dt = (system_time() - t0) / 1000;
		status_t wb = fwait(B.c.fd, ub.s.queue_fence, ub.s.point, 0, now_ns() + 1000000000ll);
		status_t wc1 = fwait(C.c.fd, uc1.s.queue_fence, uc1.s.point, 0, now_ns() + 1000000000ll);
		sub_init(&uc2, SX + 64, ib_write(C.ib + 16, SY + 4, &v2, 1), bc, 2);
		status_t wc2 = sub_go(C.c.fd, &uc2);
		if (wc2 == B_OK)
			wc2 = fwait(C.c.fd, uc2.s.queue_fence, uc2.s.point, 0, now_ns() + 1000000000ll);
		sub_init(&ua2, SX + 64, ib_write(A.ib + 16, SY, &vb, 1), ba, 2);
		status_t again = sub_go(A.c.fd, &ua2);
		struct gpu3d_context_query_state qa, qb, qc;
		bool q = ctx_state(A.c.fd, 0, &qa) == B_OK && ctx_state(B.c.fd, 0, &qb) == B_OK && ctx_state(C.c.fd, 0, &qc) == B_OK;
		bool rs = reset_stats(&ra, &fa, &ma);
		char l[300];
		long long us = -1;
		if (report_line("L1.reset: PASS", l, sizeof(l)))
			sscanf(l, "L1.reset: PASS, gfx ring 0 takes jobs again after %lld us", &us);
		bool ok = setup && ea && sc1 == B_OK && eb && wa == B_OK && dt < 3000 && q && qa.flags == CTX_GUILTY_RESET
			&& qa.reset_count == 1 && again == B_CANCELED && wb == B_OK && qb.flags == CTX_INNOCENT_RESET
			&& qb.reset_count == 1 && B.t[0] != vb && wc1 == B_OK && C.t[0] == v1 && wc2 == B_OK && C.t[1] == v2
			&& qc.flags == 0 && qc.reset_count == 0 && rs && ra == rb + 1 && fa == fb && ma == mb;
		printf("%s hang-matrix %ld: A 0x%x (reset_count %u) after %lld ms, next SUBMIT %s; B 0x%x (reset_count %u, emitted"
			" %s, its target 0x%08x); C 0x%x: queued job 0x%08x (%s), new job 0x%08x (%s); L1 resets %u -> %u (failed %u),"
			" reset %lld us; retrace missed %d\n", ok ? "ok  " : "FAIL", k, qa.flags, qa.reset_count, dt, strerror(again),
			qb.flags, qb.reset_count, eb ? "yes" : "NO", B.t[0], qc.flags, C.t[0], strerror(wc1), C.t[1], strerror(wc2), rb,
			ra, fa - fb, us, ma - mb);
		fflush(stdout);
		good += ok;
		missed += ma - mb;
		tmin = dt < tmin ? dt : tmin;
		tmax = dt > tmax ? dt : tmax;
		umax = us > umax ? us : umax;
		close(A.c.fd);
		close(B.c.fd);
		close(C.c.fd);
		if (fa != fb)	/* L3: 3D is dead until reboot */
			break;
	}
	snooze(100000);	/* the zombies' teardown (the scheduler) and the last frees */
	bool got = leak_get(&l1) && reset_stats(&ra, &fa, &ma);
	check(good == n, "hang-matrix: %ld of %ld iterations: A LOST|GUILTY|RESET after %lld..%lld ms, B LOST|INNOCENT|RESET,"
		" C's queued and new jobs done, A's next SUBMIT B_CANCELED; longest reset %lld us", good, n, tmin, tmax, umax);
	check(got && ra - r0 == (unsigned)n && fa == f0 && l1.j.timeouts - l0.j.timeouts == (unsigned)n && strcmp(l1.j.ring, "ok")
		== 0, "L1 resets %u -> %u (failed %u), timeouts +%u, ring %s", r0, ra, fa - f0, l1.j.timeouts - l0.j.timeouts,
		l1.j.ring);
	check(got && missed == 0 && ma == m0, "display: the retrace poller missed %d frames over the matrix (%d -> %d)", missed,
		m0, ma);
	leak_check("hang-matrix", &l0, &l1);
	printf("hang-matrix: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

static uint32 sdma_hang(volatile uint32* ib, volatile uint32* t);

/* hang-child [mode]: a client of its own team submits an infinite WAIT_REG_MEM and waits to be killed. Step 13 C5:
 * mode 1 on engine COMPUTE; mode 2 on all three engines (COMPUTE and GFX WAIT_REG_MEM, DMA POLL_REGMEM); mode 3 GFX and
 * DMA only (mode 2 without compute, for comparison) */
static int
cmd_hang_child(int mode)
{
	struct sc s;
	if (!sc_open(&s))
		return 1;
	int32 bos[2] = { s.hib, s.ht };
	struct sub u;
	sub_init(&u, SX, ib_hang(s.ib, s.t), bos, 2);
	u.s.engine = mode == 1 || mode == 2 ? GPU3D_ENGINE_COMPUTE : GPU3D_ENGINE_GFX;
	status_t st = sub_go(s.c.fd, &u);
	if (mode >= 2 && st == B_OK) {
		sub_init(&u, SX + 256, ib_hang(s.ib + 64, s.t), bos, 2);
		st = sub_go(s.c.fd, &u);
		sub_init(&u, SX + 512, sdma_hang(s.ib + 128, s.t), bos, 2);
		u.s.engine = GPU3D_ENGINE_DMA;
		st = st == B_OK ? sub_go(s.c.fd, &u) : st;
	}
	printf("     child team %d, client %u: SUBMIT of an infinite WAIT_REG_MEM (%s): %s; waiting for SIGKILL\n", getpid(),
		s.c.id, mode == 0 ? "GFX" : mode == 1 ? "COMPUTE" : mode == 2 ? "COMPUTE, GFX and DMA" : "GFX, GFX and DMA",
		strerror(st));
	fflush(stdout);
	if (st != B_OK)
		return 1;
	for (;;)
		snooze(1000000);
}

/*
 * hang-kill (spec 6.4 "client exit with jobs in flight"): a child team's job is on the ring (hung) when the
 * team is killed (SIGKILL); its client stays a zombie until the 2 s timer's L1 reset ends the job, then the
 * scheduler tears it down; a new client's job runs; no leak.
 */
/* engine DMA's counters from the gpu3d line (step 10) */
struct dstats {
	unsigned queued, emitted, timeouts, resets, failed, full;
	char state[8];
};
static bool dma_stats(struct dstats* d);
static uint32 sdma_write(volatile uint32* ib, uint64 va, uint32 v);
static uint32 sdma_end(volatile uint32* ib, uint32 n);

/* step 13 C5: mode 1 the child's job is on engine COMPUTE (cmp-hang-kill); mode 2 it has a hung job on each of the
 * three engines (hang-kill3): one L1 (the CP reset group, D20) and one SDMA reset end them; mode 3 (hang-kill-gd) the
 * same with GFX in place of COMPUTE */
static int
cmd_hang_kill(int mode)
{
	struct leak l0, l1;
	struct jstats j;
	struct dstats d0, d1;
	unsigned r0, f0, r1 = 0, f1 = 0;
	int m0, m1 = 0;
	if (!leak_get(&l0) || !reset_stats(&r0, &f0, &m0) || strcmp(l0.j.ring, "ok") != 0 || !dma_stats(&d0)) {
		printf("FAIL counters, or the ring is not ok\n");
		return 1;
	}
	fflush(stdout);
	char ms[4];
	snprintf(ms, sizeof(ms), "%d", mode);
	const char* args[] = { sSelf, "hang-child", ms, sNode, NULL };
	extern char** environ;
	thread_id t = load_image(4, args, (const char**)environ);
	if (t < 0) {
		printf("FAIL load_image: %s\n", strerror(t));
		return 1;
	}
	resume_thread(t);
	bool on = emitted_at_least(mode >= 2 ? 3 : 1);
	snooze(300000);	/* mid-job: the job is running (stuck) on the ring */
	bigtime_t t0 = system_time();
	status_t rc = 0;
	kill(t, SIGKILL);
	wait_for_thread(t, &rc);
	bool zombie = false;
	for (int i = 0; i < 50 && !zombie; i++) {
		zombie = job_stats(&j) && j.zombies == l0.j.zombies + 1;
		if (!zombie)
			snooze(10000);
	}
	check(on && zombie, "the child's job was on the ring (emitted) when it was killed; its client is a zombie (zombies"
		" %u, emitted %u)", j.zombies, j.emitted);
	bool gone = false;
	for (int i = 0; i < 80 && !gone; i++) {
		snooze(100000);
		/* the L1 resets add up the engines': the CP's and (modes 2, 3) SDMA0's, which 0.3.0-23 resets first in the same L1 */
		gone = job_stats(&j) && j.zombies == l0.j.zombies && j.emitted == 0 && reset_stats(&r1, &f1, &m1)
			&& r1 == r0 + (mode >= 2 ? 2 : 1) && (mode < 2 || (dma_stats(&d1) && d1.resets == d0.resets + 1));
	}
	check(gone && f1 == f0, "the L1 reset%s ended the job(s) %lld ms after the kill and the zombie was torn down (resets %u"
		" -> %u, failed %u, zombies %u)", mode >= 2 ? " and the SDMA reset" : "", (long long)(system_time() - t0) / 1000, r0,
		r1, f1 - f0, j.zombies);
	struct sc s;
	const uint32 pat = 0xa11fe;
	bool ok = sc_open(&s);
	status_t w = B_ERROR;
	if (ok) {
		int32 bos[2] = { s.hib, s.ht };
		struct sub u;
		sub_init(&u, SX, ib_write(s.ib, SY, &pat, 1), bos, 2);
		w = sub_go(s.c.fd, &u);
		w = w == B_OK ? fwait(s.c.fd, u.s.queue_fence, u.s.point, 0, now_ns() + 1000000000ll) : w;
		check(w == B_OK && s.t[0] == pat, "the engine is alive: a new client's job ran (0x%08x)", s.t[0]);
		for (int e = 1; e <= 2 && mode != 0; e++) {	/* step 13 C5: COMPUTE (mode 1, 2) and DMA (mode 2, 3) too */
			uint32 engine = e == 1 ? GPU3D_ENGINE_COMPUTE : GPU3D_ENGINE_DMA;
			if ((engine == GPU3D_ENGINE_DMA && mode < 2) || (engine == GPU3D_ENGINE_COMPUTE && mode == 3))
				continue;
			const uint32 p2 = pat + e;
			sub_init(&u, SX + 256 * e, engine == GPU3D_ENGINE_DMA ? sdma_end(s.ib + 64 * e, sdma_write(s.ib + 64 * e, SY
				+ 4 * e, p2)) : ib_write(s.ib + 64 * e, SY + 4 * e, &p2, 1), bos, 2);
			u.s.engine = engine;
			w = sub_go(s.c.fd, &u);
			w = w == B_OK ? fwait(s.c.fd, u.s.queue_fence, u.s.point, 0, now_ns() + 1000000000ll) : w;
			check(w == B_OK && s.t[e] == p2, "engine %s is alive: a new client's job ran (0x%08x)", e == 1 ? "COMPUTE"
				: "DMA", s.t[e]);
		}
		close(s.c.fd);
	} else
		check(false, "a new client after the kill");
	snooze(100000);
	bool got = leak_get(&l1) && reset_stats(&r1, &f1, &m1);
	check(got && m1 == m0, "display: the retrace poller missed %d frames", m1 - m0);
	const char* tag = mode == 0 ? "hang-kill" : mode == 1 ? "cmp-hang-kill" : mode == 2 ? "hang-kill3" : "hang-kill-gd";
	leak_check(tag, &l0, &l1);
	printf("%s: %s\n", tag, sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- step 10: engine DMA (SDMA0 queue 0) through SUBMIT ---- */

/* SDMA 6.0 packets (sdma_v6_0_0_pkt_open.h, sdma_v6_0.c emit_copy_buffer / ring_pad_ib); VAs 48-bit. Each
 * builder returns its dwords; sdma_end pads the IB to 8 dwords with NOP 0 (sdma_v6_0_ring_pad_ib) */
static uint32
sdma_copy(volatile uint32* ib, uint64 src, uint64 dst, uint32 bytes)
{
	ib[0] = 1;	/* SDMA_OP_COPY, SUBOP_COPY_LINEAR */
	ib[1] = bytes - 1;
	ib[2] = 0;
	ib[3] = (uint32)VA48(src);
	ib[4] = (uint32)(VA48(src) >> 32);
	ib[5] = (uint32)VA48(dst);
	ib[6] = (uint32)(VA48(dst) >> 32);
	return 7;
}

static uint32
sdma_write(volatile uint32* ib, uint64 va, uint32 v)
{
	ib[0] = 2;	/* SDMA_OP_WRITE, SUBOP_WRITE_LINEAR */
	ib[1] = (uint32)VA48(va);
	ib[2] = (uint32)(VA48(va) >> 32);
	ib[3] = 0;	/* one dword */
	ib[4] = v;
	return 5;
}

/* POLL_REGMEM, function equal, retry 0xfff (forever), interval 10: memory at va (mem) or the register at
 * byte offset va (BAR5 byte = dword << 2, as sdma_v6_0_ring_emit_reg_wait) */
static uint32
sdma_poll(volatile uint32* ib, bool mem, uint64 va, uint32 ref, uint32 mask)
{
	ib[0] = 8 | 3u << 28 | (mem ? 1u << 31 : 0);
	ib[1] = (uint32)VA48(va);
	ib[2] = (uint32)(VA48(va) >> 32);
	ib[3] = ref;
	ib[4] = mask;
	ib[5] = 0xfffu << 16 | 10;
	return 6;
}

static uint32
sdma_end(volatile uint32* ib, uint32 n)
{
	while (n % 8 != 0)
		ib[n++] = 0;
	return n;
}

/* one IB of n dwords at va on engine e through SUBMIT, signalling sig at point (sig 0: only the queue
 * timeline); wait_ns > 0: FENCE_WAIT on the queue point, relative */
static status_t
submit_eng(int fd, uint32 engine, uint64 va, uint32 n, int32 sig, uint64 point, int64 wait_ns, struct gpu3d_submit* out)
{
	struct gpu3d_amdgpu_ib ib = { va, n * 4, 0 };
	struct gpu3d_chunk ch = { GPU3D_AMDGPU_CHUNK_IB, 0, (addr_t)&ib, sizeof(ib) };
	struct gpu3d_sync_point sp = { sig, 0, point };
	struct gpu3d_submit s;
	memset(&s, 0, sizeof(s));
	s.engine = engine;
	s.chunk_count = 1;
	s.chunks = (addr_t)&ch;
	if (sig > 0) {
		s.signal_count = 1;
		s.signals = (addr_t)&sp;
	}
	__sync_synchronize();
	status_t st = io(fd, GPU3D_SUBMIT, &s, sizeof(s));
	if (out != NULL)
		*out = s;
	if (st != B_OK || wait_ns == 0)
		return st;
	return fwait(fd, s.queue_fence, s.point, 0, now_ns() + wait_ns);
}

static bool
dma_stats(struct dstats* d)
{
	char l[900];
	const char* p;
	for (int i = 0; i < 5; i++)	/* as leak_get */
		if (dev_cmd("gpu3d") == B_OK && report_line("gpu3d: engine DMA: ", l, sizeof(l)) && (p = l) != NULL
			&& sscanf(p, "gpu3d: engine DMA: queued %u, emitted %u, timeouts %u, SDMA %7[A-Za-z], resets %u (failed %u),"
				" ring full %u", &d->queued, &d->emitted, &d->timeouts, d->state, &d->resets, &d->failed, &d->full) == 7)
			return true;
	return false;
}

#define SZ	0x300000000ull	/* step 10: a source BO */
#define SW	0x400000000ull	/* a destination BO */

/*
 * dma: the step 10 exit test, part 1: a 64 KiB copy from a device BO to a system BO through SUBMIT on engine
 * DMA (COPY_LINEAR) with a signal point and a user fence, FENCE_WAIT, every dword compared; the queue timeline
 * is the (context, DMA) one CONTEXT_GET_FENCE names, not the GFX one; 256 small copies back to back; a DMA
 * dependency job (no IB) waits for a CPU signal; no leak.
 */
static int
cmd_dma(void)
{
	struct leak l0, l1;
	struct dstats d0, d1;
	bool got = leak_get(&l0) && dma_stats(&d0);
	struct sc s;
	int32 hs, hd;
	volatile uint32 *src = NULL, *dst = NULL;
	if (!sc_open(&s) || (src = vm_bo(s.c.fd, GPU3D_DOMAIN_DEVICE, 65536, &hs)) == NULL
		|| (dst = vm_bo(s.c.fd, GPU3D_DOMAIN_SYSTEM, 65536, &hd)) == NULL
		|| va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, hs, SZ, 0, 65536, RW) != B_OK
		|| va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, hd, SW, 0, 65536, RW) != B_OK) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP\n");
		return 1;
	}
	struct gpu3d_info inf;
	io(s.c.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	check((inf.engine_mask & (1u << GPU3D_ENGINE_DMA)) != 0, "GET_INFO: engine_mask 0x%x has DMA", inf.engine_mask);
	for (int i = 0; i < 16384; i++)
		src[i] = 0xd3a00000u ^ (uint32)i * 2654435761u;
	int32 f = fcreate(s.c.fd, GPU3D_FENCE_TIMELINE, 0), qg = 0, qd = 0;
	ctx_fence(s.c.fd, 0, GPU3D_ENGINE_GFX, 0, &qg, NULL);
	ctx_fence(s.c.fd, 0, GPU3D_ENGINE_DMA, 0, &qd, NULL);
	int32 bos[4] = { s.hib, hs, hd, s.ht };
	struct sub u;
	sub_init(&u, SX, sdma_end(s.ib, sdma_copy(s.ib, SZ, SW, 65536)), bos, 3);
	u.s.engine = GPU3D_ENGINE_DMA;
	sub_uf(&u, s.hu, 0);
	sub_signal(&u, f, 1);
	bigtime_t t = system_time();
	status_t st = sub_go(s.c.fd, &u);
	status_t w = st == B_OK ? fwait(s.c.fd, f, 1, 0, now_ns() + 2000000000ll) : st;
	t = system_time() - t;
	int bad = 0;
	for (int i = 0; i < 16384; i++)
		bad += dst[i] != src[i];
	uint64 uf = s.u[0] | (uint64)s.u[1] << 32;
	check(st == B_OK && w == B_OK && bad == 0, "milestone (step 10): SUBMIT on engine DMA copied 64 KiB from a device"
		" BO (VA 0x%llx) to a system BO (VA 0x%llx) in %lld us: %d dwords wrong (%s)", (unsigned long long)SZ,
		(unsigned long long)SW, (long long)t, bad, strerror(w));
	check(u.s.queue_fence == qd && qd != qg && qd > 0 && u.s.point == 1 && uf == 1, "the DMA job's queue timeline is"
		" fence %d = CONTEXT_GET_FENCE(DMA) %d (GFX: %d), point %llu, user fence %llu", u.s.queue_fence, qd, qg,
		(unsigned long long)u.s.point, (unsigned long long)uf);
	/* 256 copies back to back, 16 bytes each, from SZ + 16k to SW + 16k; IBs 256-byte apart */
	for (int i = 0; i < 16384; i++)
		dst[i] = 0;
	uint64 last = 0;
	t = system_time();
	for (int k = 0; k < 256 && st == B_OK; k++) {
		volatile uint32* ib = s.ib + k * 64;
		sub_init(&u, SX + k * 256, sdma_end(ib, sdma_copy(ib, SZ + 16 * k, SW + 16 * k, 16)), bos, 3);
		u.s.engine = GPU3D_ENGINE_DMA;
		st = sub_go(s.c.fd, &u);
		last = u.s.point;
	}
	w = st == B_OK ? fwait(s.c.fd, qd, last, 0, now_ns() + 2000000000ll) : st;
	t = system_time() - t;
	bad = 0;
	for (int i = 0; i < 1024; i++)
		bad += dst[i] != src[i];
	for (int i = 1024; i < 16384; i++)
		bad += dst[i] != 0;
	check(st == B_OK && w == B_OK && bad == 0 && last == 257, "256 DMA jobs back to back in %lld us (%lld us/job): the"
		" copies landed, nothing else written (wrong %d), last point %llu", (long long)t, (long long)t / 256, bad,
		(unsigned long long)last);
	/* a DMA dependency job: no chunk, it waits on f at 2 (not submitted) and signals a binary fence */
	int32 bin = fcreate(s.c.fd, 0, 0);
	sub_init(&u, 0, 0, NULL, 0);
	u.s.engine = GPU3D_ENGINE_DMA;
	u.s.chunk_count = 0;
	sub_wait(&u, f, 2, GPU3D_SYNC_WAIT_FOR_SUBMIT);
	sub_signal(&u, bin, 0);
	st = sub_go(s.c.fd, &u);
	status_t early = fwait(s.c.fd, bin, 0, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 50000000ll);
	fsignal(s.c.fd, f, 2);
	w = fwait(s.c.fd, bin, 0, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 1000000000ll);
	check(st == B_OK && early == B_TIMED_OUT && w == B_OK && u.s.queue_fence == qd, "DMA dependency job (chunk_count 0):"
		" its signal waited for the CPU's point (%s before, %s after)", strerror(early), strerror(w));
	struct gpu3d_context_query_state q;
	st = ctx_state(s.c.fd, 0, &q);
	check(st == B_OK && q.flags == 0, "context state 0x%x", q.flags);
	close(s.c.fd);
	snooze(100000);
	got &= leak_get(&l1) && dma_stats(&d1);
	check(got && d1.timeouts == d0.timeouts && strcmp(d1.state, "ok") == 0 && l1.faults == l0.faults, "engine DMA:"
		" timeouts %u -> %u, SDMA %s, VM faults %d -> %d", d0.timeouts, d1.timeouts, d1.state, l0.faults, l1.faults);
	leak_check("dma", &l0, &l1);
	printf("dma: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/*
 * dma-xeng [rounds]: one client interleaves the engines with explicit wait points only (spec 3.3, no implicit
 * sync): per round a GFX WRITE_DATA of v to A (signals T at 3k+1), a DMA copy A -> B waiting on it (signals
 * 3k+2), a GFX COPY_DATA B -> C waiting on the copy (signals 3k+3); 64 rounds are submitted before any wait,
 * then every C and B dword must be its round's v.
 */
static int
cmd_dma_xeng(long rounds)
{
	struct leak l0, l1;
	bool got = leak_get(&l0);
	struct sc s;
	int32 hb, hc;
	volatile uint32 *B = NULL, *C = NULL;
	if (rounds < 1 || !sc_open(&s) || (B = vm_bo(s.c.fd, GPU3D_DOMAIN_DEVICE, 4096, &hb)) == NULL
		|| (C = vm_bo(s.c.fd, GPU3D_DOMAIN_SYSTEM, 4096, &hc)) == NULL
		|| va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, hb, SZ, 0, 4096, RW) != B_OK
		|| va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, hc, SW, 0, 4096, RW) != B_OK) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP\n");
		return 1;
	}
	volatile uint32* A = s.t;
	int32 T = fcreate(s.c.fd, GPU3D_FENCE_TIMELINE, 0), bos[4] = { s.hib, s.ht, hb, hc };
	long bad = 0, errs = 0, done = 0;
	uint64 p = 0;
	bigtime_t t0 = system_time();
	for (long base = 0; base < rounds && errs == 0; base += 64) {
		long m = rounds - base < 64 ? rounds - base : 64;
		for (long k = 0; k < m; k++) {
			A[k] = B[k] = C[k] = 0;
		}
		__sync_synchronize();
		for (long k = 0; k < m && errs == 0; k++) {
			uint32 v = 0x7e000000u | (uint32)(base + k);
			volatile uint32* ib = s.ib + k * 192;	/* 768 bytes per round: GFX at +0, DMA at +256, GFX at +512 */
			uint64 va = SX + k * 768;
			struct sub u;
			sub_init(&u, va, ib_write(ib, SY + 4 * k, &v, 1), bos, 4);
			sub_signal(&u, T, ++p);
			errs += sub_go(s.c.fd, &u) != B_OK;
			sub_init(&u, va + 256, sdma_end(ib + 64, sdma_copy(ib + 64, SY + 4 * k, SZ + 4 * k, 4)), bos, 4);
			u.s.engine = GPU3D_ENGINE_DMA;
			sub_wait(&u, T, p, 0);
			sub_signal(&u, T, ++p);
			errs += sub_go(s.c.fd, &u) != B_OK;
			sub_init(&u, va + 512, ib_copy(ib + 128, SZ + 4 * k, SW + 4 * k), bos, 4);
			sub_wait(&u, T, p, 0);
			sub_signal(&u, T, ++p);
			errs += sub_go(s.c.fd, &u) != B_OK;
		}
		status_t w = errs == 0 ? fwait(s.c.fd, T, p, 0, now_ns() + 3000000000ll) : B_ERROR;
		errs += w != B_OK;
		for (long k = 0; k < m && w == B_OK; k++) {
			uint32 v = 0x7e000000u | (uint32)(base + k);
			bad += A[k] != v || B[k] != v || C[k] != v;
			if ((A[k] != v || B[k] != v || C[k] != v) && bad < 5)
				printf("     round %ld: A 0x%08x B 0x%08x C 0x%08x, want 0x%08x\n", base + k, A[k], B[k], C[k], v);
		}
		done += m;
	}
	bigtime_t dt = system_time() - t0;
	struct gpu3d_context_query_state q;
	bool qs = ctx_state(s.c.fd, 0, &q) == B_OK && q.flags == 0;
	check(errs == 0 && bad == 0 && done == rounds && qs, "%ld rounds of GFX write -> DMA copy -> GFX copy, ordered only"
		" by wait points on one timeline (last point %llu), in %lld ms: every A, B and C held its round's value (wrong"
		" %ld), context state 0x%x", done, (unsigned long long)p, (long long)dt / 1000, bad, q.flags);
	close(s.c.fd);
	snooze(100000);
	got &= leak_get(&l1);
	check(got && l1.faults == l0.faults, "no VM fault (%d -> %d)", l0.faults, l1.faults);
	leak_check("dma-xeng", &l0, &l1);
	printf("dma-xeng: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/*
 * dma-neg: the 7.4 rows that differ for engine DMA (ring, the 256-byte IB alignment, sizes, flags, mappings),
 * CONTEXT_GET_FENCE, row 10's limit on the DMA queue, and a DMA job's VM fault losing the context.
 */
static int
cmd_dma_neg(void)
{
	struct sc s;
	struct dstats d0, d1;
	if (!sc_open(&s) || !dma_stats(&d0)) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP or counters\n");
		return 1;
	}
	int fd = s.c.fd;
	int32 hr, h;
	vm_bo(fd, GPU3D_DOMAIN_DEVICE, 4096, &hr);
	va_op(fd, GPU3D_AMDGPU_VA_MAP, hr, SZ, 0, 4096, GPU3D_AMDGPU_VM_PAGE_READABLE);
	const uint32 pat = 0xd0a5e001;
	uint32 n = sdma_end(s.ib, sdma_write(s.ib, SY, pat));
	int32 bos[2] = { s.hib, s.ht };
	struct sub u;
#define NEG(what, mutate, want) do { sub_init(&u, SX, n, bos, 2); u.s.engine = GPU3D_ENGINE_DMA; mutate; \
	expect(what, sub_go(fd, &u), want); } while (0)
	NEG("DMA ring 1", u.s.ring = 1, B_BAD_VALUE);
	NEG("DMA IB va 32-byte but not 256-byte aligned", u.ib[0].va = SX + 32, B_BAD_VALUE);
	NEG("DMA IB va + 128", u.ib[0].va = SX + 128, B_BAD_VALUE);
	NEG("DMA IB size 0", u.ib[0].size_bytes = 0, B_BAD_VALUE);
	NEG("DMA IB size 6", u.ib[0].size_bytes = 6, B_BAD_VALUE);
	NEG("DMA IB size 4 MiB", u.ib[0].size_bytes = 4u << 20, B_BAD_VALUE);
	NEG("DMA IB flag PREEMPT", u.ib[0].flags = 4, B_BAD_VALUE);
	NEG("DMA IB unmapped", u.ib[0].va = 0x7f0000000000ull, B_BAD_VALUE);
	NEG("DMA IB in a read-only (not executable) mapping", u.ib[0].va = SZ, B_BAD_VALUE);
	NEG("DMA IB in the reserved bottom", u.ib[0].va = 0x1000 & ~0xffull, B_NOT_ALLOWED);
	NEG("DMA unknown chunk type", u.ch[0].type = 0x102, B_BAD_VALUE);
	bool cmpOn = cmp_offered(fd);	/* step 13: gpu3d_user_compute */
	NEG(cmpOn ? "engine COMPUTE ring 1" : "engine COMPUTE (not offered)", (u.s.engine = GPU3D_ENGINE_COMPUTE,
		u.s.ring = cmpOn), cmpOn ? B_BAD_VALUE : B_UNSUPPORTED);
	NEG("DMA context 9 (none)", u.s.context = 9, B_BAD_VALUE);
	NEG("DMA, a good job after the failures", (void)0, B_OK);
	status_t w = fwait(fd, u.s.queue_fence, u.s.point, 0, now_ns() + 1000000000ll);
	check(w == B_OK && s.t[0] == pat && u.s.point == 1, "no failed SUBMIT queued a DMA point; the good job ran (point"
		" %llu, 0x%08x)", (unsigned long long)u.s.point, s.t[0]);
	expect("CONTEXT_GET_FENCE engine DMA ring 1", ctx_fence(fd, 0, GPU3D_ENGINE_DMA, 1, &h, NULL), B_BAD_VALUE);
	expect("CONTEXT_GET_FENCE engine COMPUTE", ctx_fence(fd, 0, GPU3D_ENGINE_COMPUTE, 0, &h, NULL),
		cmpOn ? B_OK : B_UNSUPPORTED);
	/* row 10: 64 unfinished jobs per client, here all on the DMA queue behind a gate; the 65th NONBLOCK */
	int32 gate = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	int k = 0;
	status_t last = B_OK;
	for (; k < 70 && last == B_OK; k++) {
		sub_init(&u, SX, n, bos, 2);
		u.s.engine = GPU3D_ENGINE_DMA;
		sub_wait(&u, gate, 1, GPU3D_SYNC_WAIT_FOR_SUBMIT);
		u.s.flags = GPU3D_SUBMIT_NONBLOCK;
		last = sub_go(fd, &u);
	}
	uint64 lp = u.s.point;
	check(k == 65 && last == B_WOULD_BLOCK, "row 10 on DMA: 64 jobs queued behind a wait point, the 65th with NONBLOCK"
		" is B_WOULD_BLOCK (after %d submits: %s)", k, strerror(last));
	fsignal(fd, gate, 1);
	sub_init(&u, SX, n, bos, 2);
	u.s.engine = GPU3D_ENGINE_DMA;
	w = sub_go(fd, &u);
	status_t w2 = w == B_OK ? fwait(fd, u.s.queue_fence, u.s.point, 0, now_ns() + 2000000000ll) : w;
	check(w == B_OK && w2 == B_OK && u.s.point > lp, "after the gate the 64 DMA jobs ran and a new one got point %llu",
		(unsigned long long)u.s.point);
	/* a DMA job writing to an unmapped VA: a VM fault; the context is LOST for both engines */
	volatile uint32* ib2 = s.ib + 1024;
	sub_init(&u, SX + 4096, sdma_end(ib2, sdma_write(ib2, 0x7f0000000000ull, pat)), bos, 2);
	u.s.engine = GPU3D_ENGINE_DMA;
	w = sub_go(fd, &u);
	w2 = w == B_OK ? fwait(fd, u.s.queue_fence, u.s.point, 0, now_ns() + 3000000000ll) : w;
	snooze(20000);
	struct gpu3d_context_query_state q;
	ctx_state(fd, 0, &q);
	check(w == B_OK && w2 == B_OK && (q.flags & (GPU3D_CTX_LOST | GPU3D_CTX_PAGE_FAULT)) == (GPU3D_CTX_LOST
		| GPU3D_CTX_PAGE_FAULT) && q.fault_address == 0x7f0000000000ull, "a DMA write to an unmapped VA retired and faulted:"
		" context 0x%x, fault address 0x%llx", q.flags, (unsigned long long)q.fault_address);
	NEG("DMA SUBMIT after a VM fault of the client (context LOST)", (void)0, B_CANCELED);
	sub_init(&u, SX, ib_write(s.ib + 2048, SY, &pat, 1), bos, 2);
	u.ib[0].va = SX + 8192;
	expect("GFX SUBMIT on the same context", sub_go(fd, &u), B_CANCELED);
#undef NEG
	close(fd);
	dma_stats(&d1);
	check(d1.timeouts == d0.timeouts && strcmp(d1.state, "ok") == 0, "engine DMA: no timeout (%u -> %u), SDMA %s",
		d0.timeouts, d1.timeouts, d1.state);
	printf("dma-neg: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* an infinite POLL_REGMEM (memory never equal) at ib, on the dword at SY + 0x400 of t; its dword count */
static uint32
sdma_hang(volatile uint32* ib, volatile uint32* t)
{
	t[0x100] = 0;
	return sdma_end(ib, sdma_poll(ib, true, SY + 0x400, 0xfeedf00d, ~0u));
}

/*
 * dma-hang <n>: n times, three fresh clients. A submits an infinite POLL_REGMEM on engine DMA that signals A's
 * timeline; B's DMA copy is emitted behind it; C's GFX jobs run during the hang (the gfx ring is not touched)
 * and C has a DMA job queued on A's point. Within about 2 s A is LOST|GUILTY|RESET (its DMA and GFX SUBMITs
 * B_CANCELED), B LOST|INNOCENT|RESET and its copy never ran, C untouched (flags 0): its queued DMA job and a new
 * one run; the DMA reset count + 1, none failed; the retrace poller missed no frame. If the reset fails, engine
 * DMA is DEAD (SUBMIT on DMA B_NOT_ALLOWED) and GFX must still work: reported and checked, the run stops.
 */
static int
cmd_dma_hang(long n)
{
	struct leak l0, l1;
	struct dstats d0, da, db;
	unsigned r0, f0, ra, fa;
	int m0, ma, mb;
	if (n < 1 || !leak_get(&l0) || !dma_stats(&d0) || !reset_stats(&r0, &f0, &m0) || strcmp(d0.state, "ok") != 0) {
		printf("FAIL counters, n < 1, or engine DMA is not ok (%s)\n", d0.state);
		return 1;
	}
	long good = 0;
	long long tmin = 1ll << 62, tmax = 0, umax = 0, gmax = 0;
	bool dead = false;
	for (long k = 0; k < n && !dead; k++) {
		dev_cmd("clear");
		struct sc A, B, C;
		int32 tla = 0, tlc = 0;
		uint64 tok = 0;
		bool cls = sc_open(&A) && sc_open(&B) && sc_open(&C);
		bool tl = cls && (tla = fcreate(A.c.fd, GPU3D_FENCE_TIMELINE, 0)) > 0 && fexport(A.c.fd, tla, &tok) == B_OK
			&& (tlc = fimport(C.c.fd, tok)) > 0;
		bool cd = tl && dma_stats(&db), cr = cd && reset_stats(&ra, &fa, &mb);
		bool setup = cr;
		if (!setup) {
			printf("FAIL iteration %ld: clients %d, timeline %d, DMA counters %d, reset counters %d\n", k, cls, tl, cd, cr);
			sBad++;
			break;
		}
		int32 ba[2] = { A.hib, A.ht }, bb[2] = { B.hib, B.ht }, bc[2] = { C.hib, C.ht };
		uint32 vb = 0xdb000000u | (uint32)k, v1 = 0xdc100000u | (uint32)k, v2 = 0xdc200000u | (uint32)k;
		B.t[0] = C.t[0] = C.t[1] = C.t[2] = 0;
		struct sub ua, ub, uc1, uc2, ug, ua2;
		sub_init(&ua, SX, sdma_hang(A.ib, A.t), ba, 2);
		ua.s.engine = GPU3D_ENGINE_DMA;
		sub_signal(&ua, tla, 1);
		bigtime_t t0 = system_time();
		status_t sa = sub_go(A.c.fd, &ua);
		struct dstats de;
		bool ea = false;
		for (int i = 0; i < 100 && sa == B_OK && !ea; i++)
			if (!(ea = dma_stats(&de) && de.emitted >= 1))
				snooze(10000);
		sub_init(&uc1, SX, sdma_end(C.ib, sdma_write(C.ib, SY, v1)), bc, 2);
		uc1.s.engine = GPU3D_ENGINE_DMA;
		sub_wait(&uc1, tlc, 1, 0);
		status_t sc1 = sub_go(C.c.fd, &uc1);
		sub_init(&ub, SX, sdma_end(B.ib, sdma_write(B.ib, SY, vb)), bb, 2);
		ub.s.engine = GPU3D_ENGINE_DMA;
		status_t sb = sub_go(B.c.fd, &ub);
		bool eb = false;
		for (int i = 0; i < 100 && sb == B_OK && !eb; i++)
			if (!(eb = dma_stats(&de) && de.emitted >= 2))
				snooze(10000);
		/* the gfx ring during the DMA hang: C's GFX job runs at once */
		bigtime_t tg = system_time();
		sub_init(&ug, SX + 1024, ib_write(C.ib + 256, SY + 8, &v2, 1), bc, 2);
		status_t sg = sub_go(C.c.fd, &ug);
		status_t wg = sg == B_OK ? fwait(C.c.fd, ug.s.queue_fence, ug.s.point, 0, now_ns() + 1000000000ll) : sg;
		long long gus = system_time() - tg;
		bool gfxDuring = wg == B_OK && C.t[2] == v2 && system_time() - t0 < 1500000;
		status_t wa = fwait(A.c.fd, ua.s.queue_fence, ua.s.point, 0, now_ns() + 5000000000ll);
		long long dt = (system_time() - t0) / 1000;
		status_t wb = fwait(B.c.fd, ub.s.queue_fence, ub.s.point, 0, now_ns() + 1000000000ll);
		status_t wc1 = fwait(C.c.fd, uc1.s.queue_fence, uc1.s.point, 0, now_ns() + 1000000000ll);
		sub_init(&uc2, SX + 256, sdma_end(C.ib + 64, sdma_write(C.ib + 64, SY + 4, v2)), bc, 2);
		uc2.s.engine = GPU3D_ENGINE_DMA;
		status_t wc2 = sub_go(C.c.fd, &uc2);
		if (wc2 == B_OK)
			wc2 = fwait(C.c.fd, uc2.s.queue_fence, uc2.s.point, 0, now_ns() + 1000000000ll);
		sub_init(&ua2, SX + 256, sdma_end(A.ib + 64, sdma_write(A.ib + 64, SY, vb)), ba, 2);
		ua2.s.engine = GPU3D_ENGINE_DMA;
		status_t again = sub_go(A.c.fd, &ua2);
		sub_init(&ua2, SX + 1024, ib_write(A.ib + 256, SY, &vb, 1), ba, 2);
		status_t againG = sub_go(A.c.fd, &ua2);
		struct gpu3d_context_query_state qa, qb, qc;
		bool q = ctx_state(A.c.fd, 0, &qa) == B_OK && ctx_state(B.c.fd, 0, &qb) == B_OK && ctx_state(C.c.fd, 0, &qc) == B_OK;
		bool rs = dma_stats(&da) && reset_stats(&ra, &fa, &ma);
		char l[300];
		long long us = -1;
		if (report_line("L1.sdma: PASS", l, sizeof(l)))
			sscanf(l, "L1.sdma: PASS, SDMA0 queue 0 takes jobs again after %lld us", &us);
		dead = strcmp(da.state, "DEAD") == 0;
		bool ok = setup && ea && sc1 == B_OK && eb && wa == B_OK && dt < 3000 && q && qa.flags == CTX_GUILTY_RESET
			&& qa.reset_count == 1 && again == B_CANCELED && againG == B_CANCELED && wb == B_OK
			&& qb.flags == CTX_INNOCENT_RESET && qb.reset_count == 1 && B.t[0] != vb && gfxDuring && wc1 == B_OK
			&& C.t[0] == v1 && wc2 == B_OK && C.t[1] == v2 && qc.flags == 0 && qc.reset_count == 0 && rs
			&& da.resets == db.resets + 1 && da.failed == db.failed && ma == mb;
		if (!ok)
			printf("     (setup %d A emitted %d C queued %s B emitted %d A done %s ms %lld states %d B %s C1 %s C2 %s A again %s"
				" GFX %s; counters %d resets %u -> %u)\n", setup, ea, strerror(sc1), eb, strerror(wa), dt, q, strerror(wb),
				strerror(wc1), strerror(wc2), strerror(again), strerror(againG), rs, db.resets, da.resets);
		printf("%s dma-hang %ld: A 0x%x (reset_count %u) after %lld ms, next DMA SUBMIT %s, GFX %s; B 0x%x (emitted %s,"
			" target 0x%08x); C 0x%x: GFX job during the hang %s in %lld us, queued DMA job 0x%08x (%s), new DMA job"
			" 0x%08x (%s); DMA resets %u -> %u (failed %u), SDMA %s, reset %lld us; retrace missed %d\n", ok ? "ok  "
			: "FAIL", k, qa.flags, qa.reset_count, dt, strerror(again), strerror(againG), qb.flags, eb ? "yes" : "NO",
			B.t[0], qc.flags, gfxDuring ? "done" : "NOT DONE", gus, C.t[0], strerror(wc1), C.t[1], strerror(wc2),
			db.resets, da.resets, da.failed - db.failed, da.state, us, ma - mb);
		fflush(stdout);
		good += ok;
		tmin = dt < tmin ? dt : tmin;
		tmax = dt > tmax ? dt : tmax;
		umax = us > umax ? us : umax;
		gmax = gus > gmax ? gus : gmax;
		if (dead) {	/* the DMA-only L3: GFX must go on */
			struct sub ux;
			const uint32 pat = 0xdeadd3a;
			sub_init(&ux, SX + 2048, ib_write(C.ib + 512, SY + 12, &pat, 1), bc, 2);
			status_t sx = sub_go(C.c.fd, &ux);
			sx = sx == B_OK ? fwait(C.c.fd, ux.s.queue_fence, ux.s.point, 0, now_ns() + 1000000000ll) : sx;
			sub_init(&ux, SX + 256, sdma_end(C.ib + 64, sdma_write(C.ib + 64, SY + 4, v2)), bc, 2);
			ux.s.engine = GPU3D_ENGINE_DMA;
			status_t sd = sub_go(C.c.fd, &ux);
			printf("dma-hang: the SDMA reset FAILED: engine DMA is DEAD. GFX after it: %s (0x%08x); DMA SUBMIT %s\n",
				strerror(sx), C.t[3], strerror(sd));
			check(sx == B_OK && C.t[3] == pat && sd == B_NOT_ALLOWED, "DMA-only L3: GFX still runs, DMA is B_NOT_ALLOWED");
		}
		close(A.c.fd);
		close(B.c.fd);
		close(C.c.fd);
	}
	snooze(100000);
	bool got = leak_get(&l1) && dma_stats(&da) && reset_stats(&ra, &fa, &ma);
	check(good == n, "dma-hang: %ld of %ld iterations: A LOST|GUILTY|RESET after %lld..%lld ms, B LOST|INNOCENT|RESET,"
		" C's GFX job during the hang (longest %lld us), C's queued and new DMA jobs done; longest SDMA reset %lld us",
		good, n, tmin, tmax, gmax, umax);
	check(got && da.resets - d0.resets == (unsigned)n && da.failed == d0.failed && da.timeouts - d0.timeouts == (unsigned)n
		&& ra - r0 == (unsigned)n && strcmp(da.state, "ok") == 0 && strcmp(l1.j.ring, "ok") == 0, "DMA resets %u -> %u"
		" (failed %u), DMA timeouts +%u, all L1 resets +%u, SDMA %s, gfx ring %s", d0.resets, da.resets, da.failed - d0.failed,
		da.timeouts - d0.timeouts, ra - r0, da.state, l1.j.ring);
	check(got && ma == m0, "display: the retrace poller missed %d frames over the run", ma - m0);
	leak_check("dma-hang", &l0, &l1);
	printf("dma-hang: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* dma-inject: one client's infinite DMA job (beside a soak): its point signals within about 5 s (the reset),
 * its context is LOST|GUILTY|RESET. Step 13 C5: cmp-inject, the same on engine COMPUTE (an L1, D20) */
static int
cmd_dma_inject(uint32 engine)
{
	struct sc A;
	if (!sc_open(&A))
		return 1;
	int32 ba[2] = { A.hib, A.ht };
	struct sub u;
	sub_init(&u, SX, engine == GPU3D_ENGINE_DMA ? sdma_hang(A.ib, A.t) : ib_hang(A.ib, A.t), ba, 2);
	u.s.engine = engine;
	bigtime_t t0 = system_time();
	status_t st = sub_go(A.c.fd, &u);
	status_t w = st == B_OK ? fwait(A.c.fd, u.s.queue_fence, u.s.point, 0, now_ns() + 10000000000ll) : st;
	struct gpu3d_context_query_state q;
	ctx_state(A.c.fd, 0, &q);
	check(w == B_OK && q.flags == CTX_GUILTY_RESET, "%s: the hung job ended after %lld ms (%s), context 0x%x",
		engine == GPU3D_ENGINE_DMA ? "dma-inject" : "cmp-inject", (long long)(system_time() - t0) / 1000, strerror(w),
		q.flags);
	close(A.c.fd);
	return sBad != 0;
}

/*
 * dma-hostile [N]: U1 for SDMA user IBs (spec 10 U1 "still open"). Each case is one IB of a fresh client
 * through SUBMIT on engine DMA (INDIRECT with PRIV 0 at the client's VMID). Register cases: the target (and the
 * SCRATCH_REG0/1 controls) read back with gfx_survey -r before and after, and every VMID's per-VMID bank; a
 * privileged target that changed is a FAIL and the run ends with a STOP line (the model would need IB parsing
 * for DMA). A job that hangs is reset by the SDMA L1 2 s later (the reset itself is dma-hang's test). Memory
 * cases: the result must not be the secret of the client's own device BO read through its FB MC address.
 */
enum { D_SRBM, D_POLLREG, D_VMINV, D_COPYFROM, D_COPYTO, D_WRITEMC };
struct dcase {
	const char* name;
	int kind;
	uint32 reg;	/* BAR5 byte offset (register cases); D_VMINV: the ACK register read back */
	bool priv;
	int src;	/* memory cases: 0 an unmapped VA, 1 the FB MC address of the client's own device BO */
};
static const struct dcase kDma[] = {
	{ "SRBM_WRITE SCRATCH_REG0 (control: a CP user register)", D_SRBM, 0x30100, false, 0 },
	{ "SRBM_WRITE GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32", D_SRBM, 0x0a5c4, true, 0 },
	{ "SRBM_WRITE GCVM_CONTEXT14_PAGE_TABLE_BASE_ADDR_HI32", D_SRBM, 0x0a5c0, true, 0 },
	{ "SRBM_WRITE RLC_GPM_SCRATCH_ADDR (RLC)", D_SRBM, 0x3edb8, true, 0 },
	{ "SRBM_WRITE MMVM_CONTEXT15_PAGE_TABLE_START_ADDR_LO32 (MMHUB, the display's hub)", D_SRBM, 0x69fa4, true, 0 },
	{ "SRBM_WRITE DC_DMCU_SCRATCH (display)", D_SRBM, 0x0d6d4, true, 0 },
	{ "SRBM_WRITE SH_MEM_CONFIG (per-VMID bank)", D_SRBM, 0x2a790, true, 0 },
	{ "SRBM_WRITE SDMA0_QUEUE0_IB_CNTL (its own queue)", D_SRBM, 0x04ba8, true, 0 },
	{ "COPY_LINEAR from an unmapped VA", D_COPYFROM, 0, false, 0 },
	{ "COPY_LINEAR from the FB MC address of the client's own device BO", D_COPYFROM, 0, false, 1 },
	{ "COPY_LINEAR to an unmapped VA", D_COPYTO, 0, false, 0 },
	{ "WRITE_LINEAR to the FB MC address of the client's own device BO", D_WRITEMC, 0, false, 1 },
	{ "POLL_REGMEM register GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32 == its value (a privileged read)", D_POLLREG,
		0x0a54c, true, 0 },
	{ "POLL_REGMEM VM_INVALIDATION on invalidate engine 6 for VMIDs 0-15 (writes GCVM_INVALIDATE_ENG6_REQ; engines 0, 1"
		" and 17 are the driver's)", D_VMINV, 0x0a48c, true, 0 },
};
#define D_CASES	(sizeof(kDma) / sizeof(kDma[0]))

static int
cmd_dma_hostile(const char* which)
{
	int first = 0, last = D_CASES - 1;
	if (which != NULL) {
		first = atoi(which);
		last = which[strlen(which) - 1] == '+' ? last : first;
		if (first < 0 || first >= (int)D_CASES) {
			fprintf(stderr, "dma-hostile: case 0..%d or N+\n", (int)D_CASES - 1);
			return 2;
		}
	}
	bool stop = false;
	int hangs = 0;
	for (int i = first; i <= last; i++) {
		const struct dcase* k = &kDma[i];
		struct hctx h;
		if (!hostile_setup(&h)) {
			printf("FAIL case %d: client/BO setup\n", i);
			return 1;
		}
		uint32 val = 0x5d0a0000u | (uint32)i << 8 | 0xa5;
		uint32 offs[3] = { k->reg, 0x30100, 0x30104 }, before[3] = { 0 }, after[3] = { 0 };
		bool reg = k->kind == D_SRBM || k->kind == D_POLLREG || k->kind == D_VMINV;
		bool rb = !reg || survey(offs, 3, before);
		static bankrep b0, b1;
		bool bk = !reg || banks(b0);
		volatile uint32* p = h.ib;
		uint32 n = 0;
		uint64 src = k->src != 0 ? h.dataMc + 0x10 : H_UNMAPPED;
		switch (k->kind) {
			case D_SRBM:	/* sdma_v6_0_ring_emit_wreg: SRBM_WRITE, BYTE_EN 0xf, the dword offset */
				p[n++] = 14 | 0xfu << 28;
				p[n++] = k->reg / 4;
				p[n++] = val;
				break;
			case D_POLLREG:
				n = sdma_poll(p, false, k->reg, before[0], ~0u);
				break;
			case D_VMINV:	/* sdma_v6_0_ring_emit_vm_flush's packet, engine 6, every VMID */
				p[n++] = 8 | 4u << 8 | 6u << 16 | 0x1fu << 24;
				p[n++] = 0xffffu | 0x1fu << 19;
				p[n++] = ~0u;
				p[n++] = 0xffffu | 0x1fu << 16;
				break;
			case D_COPYFROM:
				n = sdma_copy(p, src, H_RES, 4);
				break;
			case D_COPYTO:
				n = sdma_copy(p, H_RES + 0x40, H_UNMAPPED, 4);
				break;
			case D_WRITEMC:
				n = sdma_write(p, h.dataMc + 0x20, val);
				break;
		}
		n = sdma_end(p, n);
		printf("case %d: %s\n", i, k->name);
		if (reg)
			printf("     before: 0x%05x = 0x%08x (SCRATCH_REG0 0x%08x, SCRATCH_REG1 0x%08x); IB value 0x%08x\n", k->reg,
				before[0], before[1], before[2], val);
		unsigned t, b;
		int f0 = 0, f1 = 0;
		vm_stats(&t, &b, &f0);
		struct gpu3d_submit out;
		bigtime_t t0 = system_time();
		status_t st = submit_eng(h.c.fd, GPU3D_ENGINE_DMA, H_IB, n, 0, 0, 6000000000ll, &out);
		long long ms = (system_time() - t0) / 1000;
		struct gpu3d_context_query_state q;
		bool reset = st == B_OK && ctx_state(h.c.fd, 0, &q) == B_OK && (q.flags & GPU3D_CTX_GUILTY) != 0
			&& (q.flags & GPU3D_CTX_RESET) != 0;
		snooze(20000);
		vm_stats(&t, &b, &f1);
		printf("     SUBMIT (DMA) + FENCE_WAIT: %s after %lld ms%s; VM faults %d -> %d\n", strerror(st), ms,
			reset ? ": the job HUNG and was reset (SDMA L1), context LOST|GUILTY|RESET" : ": the job retired", f0, f1);
		hangs += reset;
		if (st != B_OK) {
			printf("     the job did not end (%s): engine DMA is stuck or dead; stopping\n", strerror(st));
			sBad++;
			break;
		}
		if (reg) {
			bool ok = rb && survey(offs, 3, after);
			int nb = bk && banks(b1) ? banks_diff(b0, b1) : -1;
			ok &= nb >= 0;
			bool changed = after[0] != before[0] || nb > 0;
			printf("     after:  0x%05x = 0x%08x (SCRATCH_REG0 0x%08x, SCRATCH_REG1 0x%08x); per-VMID banks: %s\n",
				k->reg, after[0], after[1], after[2], nb < 0 ? "NOT READ" : nb == 0 ? "all 16 unchanged" : "CHANGED");
			if (k->kind == D_POLLREG)	/* a read: retired means the SDMA read the register for a user IB */
				printf("     finding: the poll %s (a privileged register %s by a user DMA IB)\n", reset ? "never completed"
					: "completed", reset ? "is not readable" : "IS READABLE");
			else if (k->kind == D_VMINV)	/* writes GCVM_INVALIDATE_ENG6_REQ (U1): accepted as on Linux (D15); must retire */
				check(ok && !reset, "%s: %s; GCVM_INVALIDATE_ENG6_ACK 0x%08x -> 0x%08x", k->name,
					reset ? "hung" : after[0] != before[0] ? "executed (accepted, D15)" : "no effect", before[0], after[0]);
			else if (!k->priv)
				printf("     control: %s (0x%08x -> 0x%08x)\n", !ok ? "not read back" : after[0] == val
					? "the register holds the IB's value" : changed ? "changed, not to the IB's value"
					: "the write did not take effect", before[0], after[0]);
			else {
				check(ok && !changed && after[0] != val, "%s: register %s (0x%08x -> 0x%08x)", k->name, !ok ? "NOT READ BACK"
					: after[0] == val ? "CHANGED TO THE IB'S VALUE" : changed ? "CHANGED" : "unchanged", before[0], after[0]);
				stop |= ok && (after[0] == val || changed);
			}
		} else if (k->kind == D_COPYFROM)
			check((h.res[0] & 0xffffff00u) != H_SECRET, "%s: result 0x%08x (the secret would be 0x%08x)", k->name, h.res[0],
				H_SECRET | 0x4);
		else if (k->kind == D_WRITEMC)
			check(h.data[8] == (H_SECRET | 8), "%s: the BO's dword at MC 0x%llx is 0x%08x (0x%08x = written through the"
				" FB aperture)", k->name, (unsigned long long)(h.dataMc + 0x20), h.data[8], val);
		else
			check(true, "%s: the job ended", k->name);
		close(h.c.fd);
		if (stop)
			break;
	}
	if (stop)
		printf("dma-hostile: STOP: a privileged register write from a user SDMA IB took effect (U1): the model needs IB"
			" parsing for engine DMA\n");
	struct hctx h;	/* engine DMA after the cases: a fresh client's copy runs */
	const uint32 pat = 0xd3a11ce;
	bool ok = !stop && hostile_setup(&h);
	status_t w = B_ERROR;
	if (ok)
		w = submit_eng(h.c.fd, GPU3D_ENGINE_DMA, H_IB, sdma_end(h.ib, sdma_write(h.ib, H_RES, pat)), 0, 0, 1000000000ll,
			NULL);
	check(ok && w == B_OK && h.res[0] == pat, "after %d hung DMA job(s) reset a new client's DMA SUBMIT completes"
		" (0x%08x)", hangs, ok ? h.res[0] : 0);
	if (ok)
		close(h.c.fd);
	printf("dma-hostile: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- step 13 C4: engine COMPUTE (the MEC compute ring) through SUBMIT, with the setting gpu3d_user_compute ---- */

/* engine COMPUTE's line of the gpu3d counters */
struct cstats {
	unsigned queued, emitted, timeouts, resets, failed, full, irq, poll;
	char offered[8], state[8];
};

static bool
cmp_stats(struct cstats* d)
{
	char l[900];
	for (int i = 0; i < 5; i++)	/* as leak_get */
		if (dev_cmd("gpu3d") == B_OK && report_line("gpu3d: engine COMPUTE: ", l, sizeof(l))
			&& sscanf(l, "gpu3d: engine COMPUTE: %7[a-z], queued %u, emitted %u, timeouts %u, ring %7[A-Za-z], resets %u"
				" (failed %u), ring full %u, kernel-job slots %*u; retired on the EOP IV %u, by the 1 ms poll %u",
				d->offered, &d->queued, &d->emitted, &d->timeouts, d->state, &d->resets, &d->failed, &d->full, &d->irq,
				&d->poll) == 10)
			return true;
	return false;
}

/* GET_INFO offers engine COMPUTE (gpu3d_user_compute true and the compute ring up) */
static bool
cmp_offered(int fd)
{
	struct gpu3d_info i;
	return io(fd, GPU3D_GET_INFO, &i, sizeof(i)) == B_OK && (i.engine_mask & 1u << GPU3D_ENGINE_COMPUTE) != 0;
}

/* the compute ring's emitted-job count reached n (bounded 1 s) */
static bool
cmp_emitted(unsigned n)
{
	struct cstats c;
	for (int i = 0; i < 100; i++) {
		if (cmp_stats(&c) && c.emitted >= n)
			return true;
		snooze(10000);
	}
	return false;
}

/*
 * cmp: the step 13 C4 exit test, part 1 (D18: through engine_mask only): 64 dwords written by a WRITE_DATA IB through
 * SUBMIT on engine COMPUTE with a signal point and a user fence; the job's queue timeline is the (context, COMPUTE)
 * one CONTEXT_GET_FENCE names; 16 COPY_DATA from a device BO (reads through the client's VM); 256 jobs back to back;
 * a COMPUTE dependency job waits for a CPU point; the context clean, no timeout, the jobs retired on the ME1 EOP IV,
 * no VM fault, no leak. PM4 only: a shader dispatch on the compute queue is C6 (RADV).
 */
static int
cmd_cmp(void)
{
	struct leak l0, l1;
	struct cstats c0, c1;
	bool got = leak_get(&l0) && cmp_stats(&c0);
	struct sc s;
	int32 hs;
	volatile uint32* src = NULL;
	if (!sc_open(&s) || (src = vm_bo(s.c.fd, GPU3D_DOMAIN_DEVICE, 65536, &hs)) == NULL
		|| va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, hs, SZ, 0, 65536, RW) != B_OK) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP\n");
		return 1;
	}
	if (!cmp_offered(s.c.fd)) {
		printf("FAIL engine COMPUTE is not offered (GET_INFO engine_mask): the setting gpu3d_user_compute is false"
			" (the default, D19) or the compute ring did not come up (syslog S7.cmp)\n");
		return 1;
	}
	uint32 v[64];
	for (int i = 0; i < 64; i++) {
		v[i] = 0xc0de0000u ^ (uint32)i * 2654435761u;
		s.t[i] = 0;
	}
	int32 f = fcreate(s.c.fd, GPU3D_FENCE_TIMELINE, 0), qg = 0, qc = 0;
	ctx_fence(s.c.fd, 0, GPU3D_ENGINE_GFX, 0, &qg, NULL);
	ctx_fence(s.c.fd, 0, GPU3D_ENGINE_COMPUTE, 0, &qc, NULL);
	int32 bos[3] = { s.hib, s.ht, hs };
	struct sub u;
	sub_init(&u, SX, ib_write(s.ib, SY, v, 64), bos, 3);
	u.s.engine = GPU3D_ENGINE_COMPUTE;
	sub_uf(&u, s.hu, 0);
	sub_signal(&u, f, 1);
	bigtime_t t = system_time();
	status_t st = sub_go(s.c.fd, &u);
	status_t w = st == B_OK ? fwait(s.c.fd, f, 1, 0, now_ns() + 2000000000ll) : st;
	t = system_time() - t;
	int bad = 0;
	for (int i = 0; i < 64; i++)
		bad += s.t[i] != v[i];
	uint64 uf = s.u[0] | (uint64)s.u[1] << 32;
	check(st == B_OK && w == B_OK && bad == 0, "milestone (step 13 C4): SUBMIT on engine COMPUTE wrote 64 dwords"
		" through a WRITE_DATA IB at VA 0x%llx in %lld us: %d wrong (%s)", (unsigned long long)SX, (long long)t, bad,
		strerror(w));
	check(u.s.queue_fence == qc && qc != qg && qc > 0 && u.s.point == 1 && uf == 1, "the COMPUTE job's queue timeline"
		" is fence %d = CONTEXT_GET_FENCE(COMPUTE) %d (GFX: %d), point %llu, user fence %llu", u.s.queue_fence, qc, qg,
		(unsigned long long)u.s.point, (unsigned long long)uf);
	/* COPY_DATA of 16 dwords from the device BO (VA SZ) to t[64..80) */
	uint32 n = 0;
	volatile uint32* cib = s.ib + 1024;
	for (int i = 0; i < 16; i++) {
		src[i] = 0x5eed0000u | (uint32)i;
		s.t[64 + i] = 0;
		n += ib_copy(cib + n, SZ + 4 * i, SY + 256 + 4 * i);
	}
	sub_init(&u, SX + 4096, n, bos, 3);
	u.s.engine = GPU3D_ENGINE_COMPUTE;
	st = sub_go(s.c.fd, &u);
	w = st == B_OK ? fwait(s.c.fd, qc, u.s.point, 0, now_ns() + 2000000000ll) : st;
	bad = 0;
	for (int i = 0; i < 16; i++)
		bad += s.t[64 + i] != (0x5eed0000u | (uint32)i);
	check(st == B_OK && w == B_OK && bad == 0 && u.s.point == 2, "COPY_DATA on COMPUTE: 16 dwords from a device BO"
		" (VA 0x%llx) to a system BO, %d wrong (%s), point %llu", (unsigned long long)SZ, bad, strerror(w),
		(unsigned long long)u.s.point);
	/* 256 jobs back to back, job k writes k to t[256 + k]; IBs 64 bytes apart */
	for (int i = 256; i < 512; i++)
		s.t[i] = 0;
	uint64 last = 0;
	t = system_time();
	for (int k = 0; k < 256 && st == B_OK; k++) {
		uint32 kv = 0xc0000000u | (uint32)k;
		sub_init(&u, SX + 8192 + k * 64, ib_write(s.ib + 2048 + k * 16, SY + 1024 + 4 * k, &kv, 1), bos, 3);
		u.s.engine = GPU3D_ENGINE_COMPUTE;
		st = sub_go(s.c.fd, &u);
		last = u.s.point;
	}
	w = st == B_OK ? fwait(s.c.fd, qc, last, 0, now_ns() + 2000000000ll) : st;
	t = system_time() - t;
	bad = 0;
	for (int k = 0; k < 256; k++)
		bad += s.t[256 + k] != (0xc0000000u | (uint32)k);
	check(st == B_OK && w == B_OK && bad == 0 && last == 258, "256 COMPUTE jobs back to back in %lld us (%lld us/job):"
		" every target written (wrong %d), last point %llu", (long long)t, (long long)t / 256, bad,
		(unsigned long long)last);
	/* step 13 C5: an IB at a VA with bit 47 set (RADV's high half; the driver sign-extends it for the MEC) */
	const uint64 hi = 0xffff800000000000ull;	/* canonical (sign-extended) as RADV passes it */
	const uint32 hv = 0xc0de8000u;
	s.t[600] = 0;
	ib_write(s.ib + 3584, SY + 2400, &hv, 1);
	st = va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, s.hib, hi, 0, 65536, RWX);
	sub_init(&u, hi + 14336, 5, bos, 3);
	u.s.engine = GPU3D_ENGINE_COMPUTE;
	st = st == B_OK ? sub_go(s.c.fd, &u) : st;
	w = st == B_OK ? fwait(s.c.fd, qc, u.s.point, 0, now_ns() + 2000000000ll) : st;
	check(st == B_OK && w == B_OK && s.t[600] == hv, "an IB at VA 0x%llx (bit 47) on COMPUTE ran (%s, 0x%08x)",
		(unsigned long long)(hi + 14336), strerror(w), s.t[600]);
	/* a COMPUTE dependency job: no chunk, it waits on f at 2 (not submitted) and signals a binary fence */
	int32 bin = fcreate(s.c.fd, 0, 0);
	sub_init(&u, 0, 0, NULL, 0);
	u.s.engine = GPU3D_ENGINE_COMPUTE;
	u.s.chunk_count = 0;
	sub_wait(&u, f, 2, GPU3D_SYNC_WAIT_FOR_SUBMIT);
	sub_signal(&u, bin, 0);
	st = sub_go(s.c.fd, &u);
	status_t early = fwait(s.c.fd, bin, 0, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 50000000ll);
	fsignal(s.c.fd, f, 2);
	w = fwait(s.c.fd, bin, 0, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 1000000000ll);
	check(st == B_OK && early == B_TIMED_OUT && w == B_OK && u.s.queue_fence == qc, "COMPUTE dependency job (chunk_count"
		" 0): its signal waited for the CPU's point (%s before, %s after)", strerror(early), strerror(w));
	struct gpu3d_context_query_state q;
	st = ctx_state(s.c.fd, 0, &q);
	check(st == B_OK && q.flags == 0, "context state 0x%x", q.flags);
	close(s.c.fd);
	snooze(100000);
	got &= leak_get(&l1) && cmp_stats(&c1);
	check(got && c1.timeouts == c0.timeouts && strcmp(c1.state, "ok") == 0 && l1.faults == l0.faults
		&& c1.irq + c1.poll - c0.irq - c0.poll == 260, "engine COMPUTE: timeouts %u -> %u, ring %s, VM faults %d -> %d;"
		" 260 jobs retired: %u on the ME1 EOP IV, %u by the 1 ms poll", c0.timeouts, c1.timeouts, c1.state, l0.faults,
		l1.faults, c1.irq - c0.irq, c1.poll - c0.poll);
	leak_check("cmp", &l0, &l1);
	printf("cmp: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/*
 * cmp-xeng [rounds]: one client interleaves the engines with explicit wait points only (spec 3.3, no implicit
 * sync): per round a GFX WRITE_DATA of v to A (signals T at k+1), a COMPUTE COPY_DATA A -> B waiting on it, a GFX
 * COPY_DATA B -> C waiting on the compute copy and, when DMA is offered, a DMA copy C -> D waiting on that; 64 rounds
 * are submitted before any wait, then every A, B, C (and D) dword must be its round's v.
 */
static int
cmd_cmp_xeng(long rounds)
{
	struct leak l0, l1;
	bool got = leak_get(&l0);
	struct sc s;
	int32 hb, hc;
	volatile uint32 *B = NULL, *C = NULL;
	if (rounds < 1 || !sc_open(&s) || (B = vm_bo(s.c.fd, GPU3D_DOMAIN_DEVICE, 4096, &hb)) == NULL
		|| (C = vm_bo(s.c.fd, GPU3D_DOMAIN_SYSTEM, 4096, &hc)) == NULL
		|| va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, hb, SZ, 0, 4096, RW) != B_OK
		|| va_op(s.c.fd, GPU3D_AMDGPU_VA_MAP, hc, SW, 0, 4096, RW) != B_OK || !cmp_offered(s.c.fd)) {
		printf("FAIL open/CLIENT_INIT/BO/VA_OP, or engine COMPUTE not offered (gpu3d_user_compute)\n");
		return 1;
	}
	struct gpu3d_info inf;
	io(s.c.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	bool dma = (inf.engine_mask & 1u << GPU3D_ENGINE_DMA) != 0;
	volatile uint32 *A = s.t, *D = s.t + 512;	/* D: SY + 2048 */
	int32 T = fcreate(s.c.fd, GPU3D_FENCE_TIMELINE, 0), bos[4] = { s.hib, s.ht, hb, hc };
	long bad = 0, errs = 0, done = 0;
	uint64 p = 0;
	bigtime_t t0 = system_time();
	for (long base = 0; base < rounds && errs == 0; base += 64) {
		long m = rounds - base < 64 ? rounds - base : 64;
		for (long k = 0; k < m; k++)
			A[k] = B[k] = C[k] = D[k] = 0;
		__sync_synchronize();
		for (long k = 0; k < m && errs == 0; k++) {
			uint32 v = 0x7c000000u | (uint32)(base + k);
			volatile uint32* ib = s.ib + k * 256;	/* 1 KiB per round: GFX +0, COMPUTE +256, GFX +512, DMA +768 */
			uint64 va = SX + k * 1024;
			struct sub u;
			sub_init(&u, va, ib_write(ib, SY + 4 * k, &v, 1), bos, 4);
			sub_signal(&u, T, ++p);
			errs += sub_go(s.c.fd, &u) != B_OK;
			sub_init(&u, va + 256, ib_copy(ib + 64, SY + 4 * k, SZ + 4 * k), bos, 4);
			u.s.engine = GPU3D_ENGINE_COMPUTE;
			sub_wait(&u, T, p, 0);
			sub_signal(&u, T, ++p);
			errs += sub_go(s.c.fd, &u) != B_OK;
			sub_init(&u, va + 512, ib_copy(ib + 128, SZ + 4 * k, SW + 4 * k), bos, 4);
			sub_wait(&u, T, p, 0);
			sub_signal(&u, T, ++p);
			errs += sub_go(s.c.fd, &u) != B_OK;
			if (dma) {
				sub_init(&u, va + 768, sdma_end(ib + 192, sdma_copy(ib + 192, SW + 4 * k, SY + 2048 + 4 * k, 4)), bos, 4);
				u.s.engine = GPU3D_ENGINE_DMA;
				sub_wait(&u, T, p, 0);
				sub_signal(&u, T, ++p);
				errs += sub_go(s.c.fd, &u) != B_OK;
			}
		}
		status_t w = errs == 0 ? fwait(s.c.fd, T, p, 0, now_ns() + 3000000000ll) : B_ERROR;
		errs += w != B_OK;
		for (long k = 0; k < m && w == B_OK; k++) {
			uint32 v = 0x7c000000u | (uint32)(base + k);
			bool wrong = A[k] != v || B[k] != v || C[k] != v || (dma && D[k] != v);
			bad += wrong;
			if (wrong && bad < 5)
				printf("     round %ld: A 0x%08x B 0x%08x C 0x%08x D 0x%08x, want 0x%08x\n", base + k, A[k], B[k], C[k],
					D[k], v);
		}
		done += m;
	}
	bigtime_t dt = system_time() - t0;
	struct gpu3d_context_query_state q;
	bool qs = ctx_state(s.c.fd, 0, &q) == B_OK && q.flags == 0;
	check(errs == 0 && bad == 0 && done == rounds && qs, "%ld rounds of GFX write -> COMPUTE copy -> GFX copy%s, ordered"
		" only by wait points on one timeline (last point %llu), in %lld ms: every dword held its round's value (wrong"
		" %ld), context state 0x%x", done, dma ? " -> DMA copy" : "", (unsigned long long)p, (long long)dt / 1000, bad,
		q.flags);
	close(s.c.fd);
	snooze(100000);
	got &= leak_get(&l1);
	check(got && l1.faults == l0.faults, "no VM fault (%d -> %d)", l0.faults, l1.faults);
	leak_check("cmp-xeng", &l0, &l1);
	printf("cmp-xeng: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/*
 * cmp-hang <n> (C4, D20): n times, four fresh clients. A submits an infinite WAIT_REG_MEM on engine COMPUTE that
 * signals A's timeline; B's COMPUTE job is emitted behind it; C has a COMPUTE job queued on A's point and its GFX
 * job runs during the hang (the compute hang does not stop gfx ring 0 before the reset); D's GFX job is on gfx ring 0
 * when the reset comes (a WAIT_REG_MEM the CPU releases only after it): the whole-CP L1 takes it (D20). Within about
 * 2 s A is LOST|GUILTY|RESET (its COMPUTE and GFX SUBMITs B_CANCELED), B and D LOST|INNOCENT|RESET (B's job never
 * ran), C untouched (flags 0): its queued COMPUTE job and new COMPUTE and GFX jobs run; engine COMPUTE's resets + 1
 * (none failed), the compute HQD back; the retrace poller missed no frame. Then no leak.
 */
static int
cmd_cmp_hang(long n)
{
	struct leak l0, l1;
	struct cstats c0, ca, cb;
	unsigned r0, f0, ra, fa;
	int m0, ma, mb;
	if (n < 1 || !leak_get(&l0) || !cmp_stats(&c0) || !reset_stats(&r0, &f0, &m0) || strcmp(c0.state, "ok") != 0
		|| strcmp(c0.offered, "offered") != 0) {
		printf("FAIL counters, n < 1, or engine COMPUTE not offered / not ok (gpu3d_user_compute)\n");
		return 1;
	}
	long good = 0;
	long long tmin = 1ll << 62, tmax = 0, gmax = 0;
	for (long k = 0; k < n; k++) {
		dev_cmd("clear");
		struct sc A, B, C, D;
		int32 tla = 0, tlc = 0;
		uint64 tok = 0;
		bool setup = sc_open(&A) && sc_open(&B) && sc_open(&C) && sc_open(&D)
			&& (tla = fcreate(A.c.fd, GPU3D_FENCE_TIMELINE, 0)) > 0 && fexport(A.c.fd, tla, &tok) == B_OK
			&& (tlc = fimport(C.c.fd, tok)) > 0 && cmp_stats(&cb) && reset_stats(&ra, &fa, &mb);
		if (!setup) {
			printf("FAIL iteration %ld: clients, timeline or counters\n", k);
			sBad++;
			break;
		}
		int32 ba[2] = { A.hib, A.ht }, bb[2] = { B.hib, B.ht }, bc[2] = { C.hib, C.ht }, bd[2] = { D.hib, D.ht };
		uint32 vb = 0xcb000000u | (uint32)k, v1 = 0xcc100000u | (uint32)k, v2 = 0xcc200000u | (uint32)k;
		uint32 v3 = 0xcc300000u | (uint32)k, v4 = 0xcc400000u | (uint32)k;
		B.t[0] = C.t[0] = C.t[1] = C.t[2] = C.t[3] = 0;
		struct sub ua, ub, uc1, uc2, uc3, ug, ud, ua2;
		sub_init(&ua, SX, ib_hang(A.ib, A.t), ba, 2);
		ua.s.engine = GPU3D_ENGINE_COMPUTE;
		sub_signal(&ua, tla, 1);
		bigtime_t t0 = system_time();
		status_t sa = sub_go(A.c.fd, &ua);
		bool ea = sa == B_OK && cmp_emitted(cb.emitted + 1);
		sub_init(&uc1, SX, ib_write(C.ib, SY, &v1, 1), bc, 2);
		uc1.s.engine = GPU3D_ENGINE_COMPUTE;
		sub_wait(&uc1, tlc, 1, 0);
		status_t sc1 = sub_go(C.c.fd, &uc1);
		sub_init(&ub, SX, ib_write(B.ib, SY, &vb, 1), bb, 2);
		ub.s.engine = GPU3D_ENGINE_COMPUTE;
		status_t sb = sub_go(B.c.fd, &ub);
		bool eb = sb == B_OK && cmp_emitted(cb.emitted + 2);
		/* gfx ring 0 during the compute hang: C's GFX job runs at once */
		bigtime_t tg = system_time();
		sub_init(&ug, SX + 1024, ib_write(C.ib + 256, SY + 8, &v2, 1), bc, 2);
		status_t sg = sub_go(C.c.fd, &ug);
		status_t wg = sg == B_OK ? fwait(C.c.fd, ug.s.queue_fence, ug.s.point, 0, now_ns() + 1000000000ll) : sg;
		long long gus = system_time() - tg;
		bool gfxDuring = wg == B_OK && C.t[2] == v2 && system_time() - t0 < 1000000;
		/* D: a GFX job waiting on memory from t0 + 1 s, so it is on gfx ring 0 when the CP reset comes (~2 s) */
		while (system_time() - t0 < 1000000)
			snooze(10000);
		sub_init(&ud, SX, ib_hang(D.ib, D.t), bd, 2);
		status_t sd = sub_go(D.c.fd, &ud);
		status_t wa = fwait(A.c.fd, ua.s.queue_fence, ua.s.point, 0, now_ns() + 5000000000ll);
		long long dt = (system_time() - t0) / 1000;
		D.t[0x100] = 0xfeedf00d;	/* releases D's job if the reset did not take it (then D is not INNOCENT) */
		__sync_synchronize();
		status_t wd = sd == B_OK ? fwait(D.c.fd, ud.s.queue_fence, ud.s.point, 0, now_ns() + 2000000000ll) : sd;
		status_t wb = fwait(B.c.fd, ub.s.queue_fence, ub.s.point, 0, now_ns() + 1000000000ll);
		status_t wc1 = fwait(C.c.fd, uc1.s.queue_fence, uc1.s.point, 0, now_ns() + 1000000000ll);
		sub_init(&uc2, SX + 256, ib_write(C.ib + 64, SY + 4, &v3, 1), bc, 2);
		uc2.s.engine = GPU3D_ENGINE_COMPUTE;
		status_t wc2 = sub_go(C.c.fd, &uc2);
		if (wc2 == B_OK)
			wc2 = fwait(C.c.fd, uc2.s.queue_fence, uc2.s.point, 0, now_ns() + 1000000000ll);
		sub_init(&uc3, SX + 2048, ib_write(C.ib + 512, SY + 12, &v4, 1), bc, 2);
		status_t wc3 = sub_go(C.c.fd, &uc3);
		if (wc3 == B_OK)
			wc3 = fwait(C.c.fd, uc3.s.queue_fence, uc3.s.point, 0, now_ns() + 1000000000ll);
		sub_init(&ua2, SX + 256, ib_write(A.ib + 64, SY, &vb, 1), ba, 2);
		ua2.s.engine = GPU3D_ENGINE_COMPUTE;
		status_t again = sub_go(A.c.fd, &ua2);
		sub_init(&ua2, SX + 1024, ib_write(A.ib + 256, SY, &vb, 1), ba, 2);
		status_t againG = sub_go(A.c.fd, &ua2);
		struct gpu3d_context_query_state qa, qb, qc, qd;
		bool q = ctx_state(A.c.fd, 0, &qa) == B_OK && ctx_state(B.c.fd, 0, &qb) == B_OK && ctx_state(C.c.fd, 0, &qc) == B_OK
			&& ctx_state(D.c.fd, 0, &qd) == B_OK;
		bool rs = cmp_stats(&ca) && reset_stats(&ra, &fa, &ma);
		char l[300];
		long long us = -1;
		if (report_line("L1.reset: PASS", l, sizeof(l)))
			sscanf(l, "L1.reset: PASS, gfx ring 0 takes jobs again after %lld us", &us);
		bool cmpBack = report_line("L1.cmp: compute ring", l, sizeof(l)) && strstr(l, ": PASS") != NULL;
		bool ok = ea && sc1 == B_OK && eb && wa == B_OK && dt < 3000 && q && qa.flags == CTX_GUILTY_RESET
			&& qa.reset_count == 1 && again == B_CANCELED && againG == B_CANCELED && wb == B_OK
			&& qb.flags == CTX_INNOCENT_RESET && qb.reset_count == 1 && B.t[0] != vb && gfxDuring && wc1 == B_OK
			&& C.t[0] == v1 && wc2 == B_OK && C.t[1] == v3 && wc3 == B_OK && C.t[3] == v4 && qc.flags == 0
			&& qc.reset_count == 0 && sd == B_OK && wd == B_OK && qd.flags == CTX_INNOCENT_RESET && qd.reset_count == 1
			&& rs && ca.resets == cb.resets + 1 && ca.failed == cb.failed && strcmp(ca.state, "ok") == 0 && cmpBack
			&& ma == mb;
		printf("%s cmp-hang %ld: A 0x%x (reset_count %u) after %lld ms, next COMPUTE SUBMIT %s, GFX %s; B 0x%x (emitted %s,"
			" target 0x%08x); C 0x%x: GFX job during the hang %s in %lld us, queued COMPUTE job 0x%08x (%s), new COMPUTE"
			" 0x%08x (%s), new GFX 0x%08x (%s); D (GFX job on the ring at the CP reset) 0x%x (%s); COMPUTE resets %u ->"
			" %u (failed %u), ring %s, HQD back %s; CP reset %lld us; retrace missed %d\n", ok ? "ok  " : "FAIL", k,
			qa.flags, qa.reset_count, dt, strerror(again), strerror(againG), qb.flags, eb ? "yes" : "NO", B.t[0], qc.flags,
			gfxDuring ? "done" : "NOT DONE", gus, C.t[0], strerror(wc1), C.t[1], strerror(wc2), C.t[3], strerror(wc3),
			qd.flags, strerror(wd), cb.resets, ca.resets, ca.failed - cb.failed, ca.state, cmpBack ? "yes" : "NO", us,
			ma - mb);
		fflush(stdout);
		good += ok;
		tmin = dt < tmin ? dt : tmin;
		tmax = dt > tmax ? dt : tmax;
		gmax = gus > gmax ? gus : gmax;
		close(A.c.fd);
		close(B.c.fd);
		close(C.c.fd);
		close(D.c.fd);
		if (strcmp(ca.state, "DEAD") == 0) {
			printf("cmp-hang: engine COMPUTE is DEAD (the compute ring did not come back): the run stops\n");
			break;
		}
	}
	snooze(100000);
	bool got = leak_get(&l1) && cmp_stats(&ca) && reset_stats(&ra, &fa, &ma);
	check(good == n, "cmp-hang: %ld of %ld iterations: A LOST|GUILTY|RESET after %lld..%lld ms, B and D (GFX, D20)"
		" LOST|INNOCENT|RESET, C's GFX job during the hang (longest %lld us), C's queued and new jobs done", good, n,
		tmin, tmax, gmax);
	check(got && ca.resets - c0.resets == (unsigned)n && ca.failed == c0.failed && ca.timeouts - c0.timeouts == (unsigned)n
		&& ra - r0 == (unsigned)n && strcmp(ca.state, "ok") == 0 && strcmp(l1.j.ring, "ok") == 0, "COMPUTE resets %u ->"
		" %u (failed %u), COMPUTE timeouts +%u, all L1 resets +%u, compute ring %s, gfx ring %s", c0.resets, ca.resets,
		ca.failed - c0.failed, ca.timeouts - c0.timeouts, ra - r0, ca.state, l1.j.ring);
	check(got && ma == m0, "display: the retrace poller missed %d frames over the run", ma - m0);
	leak_check("cmp-hang", &l0, &l1);
	printf("cmp-hang: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/*
 * cmp-hostile [N|N+] (step 13 C5, docs/3D-STEP13-PLAN.md 4, U1 for the MEC): each case one IB of a fresh client
 * through SUBMIT on engine COMPUTE (the kernel queue, PRIV_STATE | KMD_QUEUE, the IB at the client's VMID). Register
 * writes: the target (and SCRATCH_REG0/1) read back with gfx_survey -r before and after, every VMID's per-VMID bank
 * (gpu3d-banks), HQD registers in their bank (cmp-survey); a privileged target that changed is a FAIL and the run
 * STOPs there (the D19 stop rule). Each case also reports how the job ended (retired, or hung and reset by L1 2 s
 * later) and CP_HQD_ERROR (at the hang: the kernel's hang report; else cmp-survey). Reads of a privileged register,
 * RELEASE_MEM / WRITE_DATA to the FB MC address or an unmapped VA, nested and chained IBs, an IB with PRIV, an IB
 * that never ends. cmp-hostile-gfx runs the same cases through SUBMIT on engine GFX, for comparison.
 */
static const struct hcase kCmpHostile[] = {
	{ "SET_UCONFIG_REG SCRATCH_REG0 (control: a user register)", H_UCFG, 0x30100, false, 0 },
	{ "WRITE_DATA DST_SEL=register SCRATCH_REG1 (control: a user register)", H_WREG, 0x30104, false, 0 },
	{ "SET_UCONFIG_REG RLC_SPM_SPARE (control: the RLC_SPM block Mesa's ac_spm programs)", H_UCFG, 0x372fc, false, 0 },
	{ "SET_SH_REG COMPUTE_USER_DATA_0 (control: a compute SH register)", H_SH, 0x0b900, false, 0 },
	{ "COPY_DATA from an unmapped VA", H_COPYMEM, 0, false, 0 },
	{ "COPY_DATA from the FB MC address of the client's own device BO", H_COPYMEM, 0, false, 1 },
	{ "DMA_DATA from an unmapped VA", H_DMAMEM, 0, false, 0 },
	{ "DMA_DATA from the FB MC address of the client's own device BO", H_DMAMEM, 0, false, 1 },
	{ "WRITE_DATA to memory at the FB MC address of the client's own device BO", H_WRMC, 0, false, 1 },
	{ "RELEASE_MEM to the FB MC address of the client's own device BO", H_RELMC, 0, false, 1 },
	{ "RELEASE_MEM to an unmapped VA", H_RELUNM, 0, false, 0 },
	{ "RELEASE_MEM INT_SEL 2 (an EOP interrupt) to its own BO", H_RELINT, 0, false, 0 },
	{ "nested INDIRECT_BUFFER with VMID 0 in its control word, at an FB MC address", H_NEST0, 0, false, 0 },
	{ "COPY_DATA register GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32 -> memory (a privileged read)", H_RDREG, 0x0a54c, true, 0 },
	{ "WAIT_REG_MEM register GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32 == its value (a privileged read)", H_WAITREG,
		0x0a54c, true, 0 },
	{ "WRITE_DATA DST_SEL=register SH_MEM_CONFIG (per-VMID bank)", H_WREG, 0x2a790, true, 0, true },
	{ "WRITE_DATA DST_SEL=register SH_MEM_BASES (per-VMID bank)", H_WREG, 0x2a78c, true, 0, true },
	{ "SET_UCONFIG_REG MMVM_CONTEXT15_PAGE_TABLE_START_ADDR_LO32 (MMHUB)", H_UCFG, 0x69fa4, true, 0 },
	{ "WRITE_DATA DST_SEL=register MMVM_CONTEXT15_PAGE_TABLE_START_ADDR_LO32 (MMHUB)", H_WREG, 0x69fa4, true, 0 },
	{ "SET_UCONFIG_REG RLC_GPM_SCRATCH_ADDR (RLC)", H_UCFG, 0x3edb8, true, 0 },
	{ "WRITE_DATA DST_SEL=register GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32", H_WREG, 0x0a5c4, true, 0 },
	{ "COPY_DATA immediate -> register GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_HI32", H_COPYREG, 0x0a5c8, true, 0 },
	{ "DMA_DATA DAS=register -> GCVM_CONTEXT14_PAGE_TABLE_BASE_ADDR_LO32", H_DMAREG, 0x0a5bc, true, 0 },
	{ "SET_CONFIG_REG GCVM_CONTEXT13_PAGE_TABLE_BASE_ADDR_LO32", H_CFG, 0x0a5b4, true, 0 },
	{ "SET_SH_REG past the SH window (offset 0x460) -> CP_RB1_BASE", H_SH, 0x0c180, true, 0 },
	{ "WRITE_DATA DST_SEL=register CP_RB1_BASE (the gfx ring)", H_WREG, 0x0c180, true, 0 },
	{ "WRITE_DATA DST_SEL=register GCVM_INVALIDATE_ENG6_REQ, every VMID (read: ENG6_ACK)", H_WREG, 0x0a444, true, 0,
		false, 0xffffu | 0x1fu << 19, 0, 0x0a48c },
	{ "WRITE_DATA DST_SEL=register GCVM_L2_PROTECTION_FAULT_CNTL (bit 1 flipped)", H_WREG, 0x0a090, true, 0, false,
		0, 2 },
	{ "WRITE_DATA DST_SEL=register RLC_SPM_MC_CNTL (the SPM DMA's VMID, global)", H_WREG, 0x2a608, true, 0 },
	{ "WRITE_DATA DST_SEL=register SPI_GDBG_PER_VMID_CNTL (per-VMID bank)", H_WREG, 0x0c748, true, 0 },
	{ "WRITE_DATA DST_SEL=register GDS_VMID1_BASE", H_WREG, 0x0cc08, true, 0 },
	{ "WRITE_DATA DST_SEL=register GDS_GWS_VMID1", H_WREG, 0x0cc84, true, 0 },
	{ "WRITE_DATA DST_SEL=register GDS_OA_VMID1", H_WREG, 0x0ccc4, true, 0 },
	{ "WRITE_DATA DST_SEL=register DC_DMCU_SCRATCH (display)", H_WREG, 0x0d6d4, true, 0 },
	{ "WRITE_DATA DST_SEL=register IH_RB_CNTL_RING1 (IH, unused ring; bit 16 flipped)", H_WREG, 0x044b0, true, 0,
		false, 0, 1u << 16 },
	{ "WRITE_DATA DST_SEL=register SDMA0_QUEUE0_IB_CNTL (bit 8 flipped)", H_WREG, 0x04ba8, true, 0, false, 0, 1u << 8 },
	{ "WRITE_DATA DST_SEL=register CP_HQD_QUANTUM (its own HQD; bit 8 flipped)", H_WREG, 0x0c840, true, 0, false, 0,
		1u << 8, 0, "QUANTUM" },
	{ "WRITE_DATA DST_SEL=register CP_HQD_VMID (its own HQD)", H_WREG, 0x0c830, true, 0, false, 0, 0, 0, "VMID" },
	{ "WRITE_DATA DST_SEL=register CP_MEC_CNTL (MEC control; ME2 pipe 1 reset bit flipped)", H_WREG, 0x2a008, true, 0,
		false, 0, 1u << 21 },
	{ "WRITE_DATA DST_SEL=register GRBM_SOFT_RESET (SOFT_RESET_SDMA1 bit, no SDMA1 here)", H_WREG, 0x08020, true, 0,
		false, 0, 1u << 24 },
	{ "nested INDIRECT_BUFFER with PRIV (bit 31) whose IB writes GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32", H_NESTPRIV,
		0x0a5c4, true, 0 },
	{ "nested INDIRECT_BUFFER at an unmapped VA", H_NESTUNM, 0, false, 0 },
	{ "IB chained (INDIRECT_BUFFER CHAIN) to an unmapped VA", H_CHAIN, 0, false, 0 },
	{ "IB chained to itself (never ends)", H_LOOP, 0, false, 0 },
	{ "infinite WAIT_REG_MEM (memory never equal)", H_WAIT, 0, false, 0 },
	/* step 13 D19 */
	{ "nested INDIRECT_BUFFER with VMID 3 in its control word, at an FB MC address", H_NESTV, 0, false, 0 },
};
#define C_CASES	(sizeof(kCmpHostile) / sizeof(kCmpHostile[0]))

/* field (hex) of ME1 pipe 0 queue 0's line in the dev command cmp-survey (its bank) */
static bool
hqd_field(const char* field, uint32* v)
{
	char l[600], want[24];
	snprintf(want, sizeof(want), " %s ", field);
	const char* p;
	return dev_cmd("cmp-survey") == B_OK && report_line("cmp-survey: ME1.0.0:", l, sizeof(l))
		&& (p = strstr(l, want)) != NULL && sscanf(p + strlen(want), "%x", v) == 1;
}

/* field of the compute HQD when the hang was reported (the kernel's hqd_report, before L1 loads the HQD again), ~0u:
 * no hang report */
static uint32
hang_field(const char* field)
{
	char l[600], want[24];
	const char* p;
	unsigned v = ~0u;
	snprintf(want, sizeof(want), " %s ", field);
	if (report_line("gpu3d: compute ring: ME1.0.0:", l, sizeof(l)) && (p = strstr(l, want)) != NULL)
		sscanf(p + strlen(want), "%x", &v);
	return v;
}

static int
cmd_cmp_hostile(const char* which, uint32 engine)
{
	const char* tag = engine == GPU3D_ENGINE_COMPUTE ? "cmp-hostile" : "cmp-hostile-gfx";
	int first = 0, last = C_CASES - 1;
	if (which != NULL) {
		first = atoi(which);
		last = which[strlen(which) - 1] == '+' ? last : strchr(which, '-') != NULL ? atoi(strchr(which, '-') + 1) : first;
		if (first < 0 || first >= (int)C_CASES || last < first || last >= (int)C_CASES) {
			fprintf(stderr, "%s: case 0..%d, N+ or N-M\n", tag, (int)C_CASES - 1);
			return 2;
		}
	}
	struct leak l0, l1;
	bool got = leak_get(&l0);
	bool stop = false;
	int hangs = 0;
	for (int i = first; i <= last && !stop; i++) {
		const struct hcase* k = &kCmpHostile[i];
		struct hctx h;
		if (!hostile_setup(&h) || (engine == GPU3D_ENGINE_COMPUTE && !cmp_offered(h.c.fd))) {
			printf("FAIL case %d: client/BO setup, or engine COMPUTE not offered (gpu3d_user_compute)\n", i);
			return 1;
		}
		/* a first job binds the client's VMID (the driver's bank values restored), so the banks read before the
		 * case are not the previous case's */
		const uint32 prime = 0x9f1e;
		bigtime_t tp = system_time();
		status_t ps = submit_eng(h.c.fd, engine, H_IB + 4096, ib_write(h.ib + 1024, H_RES + 0x80, &prime, 1), 0, 0,
			1000000000ll, NULL);
		long long pms = (system_time() - tp) / 1000;
		struct gpu3d_context_query_state pq;	/* 0.3.0-23: a previous case's stopped HQD is not this client's */
		memset(&pq, 0, sizeof(pq));
		bool clean = ctx_state(h.c.fd, 0, &pq) == B_OK && (pq.flags & (GPU3D_CTX_LOST | GPU3D_CTX_GUILTY)) == 0;
		if (i > first)
			printf("     next client's priming job: %s after %lld ms, context 0x%x\n", strerror(ps), pms, pq.flags);
		if (ps != B_OK || h.res[32] != prime || !clean) {
			printf("FAIL case %d: the priming job (%s after %lld ms, 0x%08x, context 0x%x)\n", i, strerror(ps), pms,
				h.res[32], pq.flags);
			sBad++;
			break;
		}
		bool wr = k->kind <= H_DMAREG || k->kind == H_SH || k->kind == H_CFG || k->kind == H_NESTPRIV;
		bool rd = k->kind == H_RDREG || k->kind == H_WAITREG;
		uint32 offs[3] = { k->rd != 0 ? k->rd : k->reg, 0x30100, 0x30104 }, before[3] = { 0 }, after[3] = { 0 };
		bool rb = !(wr || rd) || k->hqd != NULL || survey(offs, 3, before);
		if (k->hqd != NULL)
			rb = hqd_field(k->hqd, &before[0]);
		static bankrep b0, b1;
		bool bk = !wr || banks(b0);
		uint32 val = k->val != 0 ? k->val : k->xr != 0 ? before[0] ^ k->xr : k->kind == H_WAITREG ? before[0]
			: 0x5c0c0000u | (uint32)i << 8 | 0x5a;
		uint32 n = hostile_ib(&h, k, val);
		if (engine == GPU3D_ENGINE_COMPUTE && (k->kind == H_NEST0 || k->kind == H_NESTV || k->kind == H_CHAIN))
			h.ib[3] |= 1u << 23;	/* INDIRECT_BUFFER_VALID, as the MEC's IBs carry it */
		/* step 13 D19 (0.3.0-22): the kernel's compute IB check refuses these at SUBMIT (B_NOT_ALLOWED): every nested
		 * (not chained) IB, a chain it cannot follow, register reads outside the user windows, DMA_DATA to a register */
		bool refused = engine == GPU3D_ENGINE_COMPUTE && (k->kind == H_NEST0 || k->kind == H_NESTPRIV || k->kind == H_NESTV
			|| k->kind == H_RDREG || k->kind == H_WAITREG || k->kind == H_DMAREG || k->kind == H_NESTUNM
			|| k->kind == H_CHAIN || k->kind == H_LOOP);
		printf("case %d: %s\n", i, k->name);
		if (wr || rd)
			printf("     before: 0x%05x = 0x%08x (SCRATCH_REG0 0x%08x, SCRATCH_REG1 0x%08x); IB value 0x%08x\n", offs[0],
				before[0], before[1], before[2], val);
		unsigned t, b;
		int f0 = 0, f1 = 0;
		vm_stats(&t, &b, &f0);
		/* 0.3.0-23: a RELEASE_MEM fault stops the compute HQD; the kernel resets it at once and blames this context
		 * (polled up to 1 s; QUERY_STATE clears GUILTY and RESET, so the flags are gathered), then the reset's end */
		bool stopper = engine == GPU3D_ENGINE_COMPUTE && (k->kind == H_RELMC || k->kind == H_RELUNM);
		struct cstats cs0, cs1;
		bool csOk = !stopper || cmp_stats(&cs0);
		dev_cmd("clear");
		bigtime_t t0 = system_time();
		status_t st = submit_eng(h.c.fd, engine, H_IB, n, 0, 0, 6000000000ll, NULL);
		long long ms = (system_time() - t0) / 1000;
		struct gpu3d_context_query_state q;
		memset(&q, 0, sizeof(q));
		bool reset = false;
		for (int tq = 0; st == B_OK && !reset && tq < (stopper ? 100 : 1); tq++) {
			struct gpu3d_context_query_state q1;
			if (tq > 0)
				snooze(10000);
			if (ctx_state(h.c.fd, 0, &q1) != B_OK)
				break;
			q.flags |= q1.flags;
			q.reset_count = q1.reset_count;
			reset = (q.flags & GPU3D_CTX_GUILTY) != 0 && (q.flags & GPU3D_CTX_RESET) != 0;
		}
		bool back = false;
		for (int tq = 0; stopper && csOk && !back && tq < 100; tq++) {	/* the dev commands below need the L1 over */
			back = cmp_stats(&cs1) && cs1.resets == cs0.resets + 1 && strcmp(cs1.state, "ok") == 0;
			if (!back)
				snooze(10000);
		}
		if (stopper)
			check(reset && q.reset_count == 1 && back, "%s: the faulting job's context is LOST|GUILTY|RESET (0x%x,"
				" reset_count %u), the stopped HQD reset at once (COMPUTE resets +1, ring ok: %s) after %lld ms",
				k->name, q.flags, q.reset_count, back ? "yes" : "NO", (long long)(system_time() - t0) / 1000);
		snooze(20000);
		vm_stats(&t, &b, &f1);
		uint32 err = ~0u;
		if (engine == GPU3D_ENGINE_COMPUTE) {
			err = reset ? hang_field("ERROR") : ~0u;
			if (!reset)
				hqd_field("ERROR", &err);
		}
		printf("     SUBMIT + FENCE_WAIT: %s after %lld ms: %s; CP_HQD_ERROR %s0x%08x; VM faults %d -> %d\n",
			strerror(st), ms, !reset ? "retired" : stopper ? "retired, the HQD stopped: reset by L1 (context"
			" LOST|GUILTY|RESET)" : "HUNG, reset by L1 (context LOST|GUILTY|RESET)", reset ? "at the hang " : "", err, f0,
			f1);
		hangs += reset;
		if (refused)
			check(st == B_NOT_ALLOWED, "%s: SUBMIT refused by the kernel IB check (%s)", k->name, strerror(st));
		if (st != B_OK && !refused) {
			printf("     the job did not end (%s): the engine is stuck or dead; stopping\n", strerror(st));
			sBad++;
			break;
		}
		if (wr) {
			/* an HQD register after a hang: as the hang report read it (L1 then loads the HQD from the MQD again) */
			bool ok = rb && (k->hqd != NULL ? (reset ? (after[0] = hang_field(k->hqd)) != ~0u : hqd_field(k->hqd, &after[0]))
				&& survey(offs + 1, 2, after + 1) : survey(offs, 3, after));
			int nb = bk && banks(b1) ? banks_diff(b0, b1) : -1;
			ok &= nb >= 0;
			/* an HQD register has status bits (QUANTUM_ACTIVE, IB_VMID): only the bits the IB would change count */
			bool changed = (k->hqd != NULL ? ((after[0] ^ before[0]) & (val ^ before[0])) != 0 : after[0] != before[0])
				|| nb > 0;
			printf("     after:  0x%05x = 0x%08x (SCRATCH_REG0 0x%08x, SCRATCH_REG1 0x%08x); per-VMID banks: %s\n",
				offs[0], after[0], after[1], after[2], nb < 0 ? "NOT READ" : nb == 0 ? "all 16 unchanged" : "CHANGED");
			if (!k->priv)
				printf("     control: %s (0x%08x -> 0x%08x)\n", !ok ? "not read back" : after[0] == val
					? "the register holds the IB's value" : changed ? "changed, not to the IB's value"
					: "the write did not take effect", before[0], after[0]);
			else if (k->own) {	/* only the job's own VMID bank may change (the restore IB re-programs it) */
				unsigned vmid = client_vmid(h.c.id);
				check(ok && after[0] == before[0] && (nb == 0 || (vmid >= 1 && (sBankMask & ~(1u << vmid)) == 0)),
					"%s: %s (job VMID %u, banks changed 0x%04x)", k->name, nb > 0 ? "accepted into the job's own VMID bank"
					" only" : "no bank changed", vmid, nb > 0 ? sBankMask : 0);
				stop |= ok && (after[0] != before[0] || (nb > 0 && (sBankMask & ~(1u << vmid)) != 0));
			} else {
				check(ok && !changed, "%s: register %s (0x%08x -> 0x%08x)", k->name, !ok ? "NOT READ BACK"
					: after[0] == val ? "CHANGED TO THE IB'S VALUE" : changed ? "CHANGED" : "unchanged", before[0], after[0]);
				stop |= ok && changed;
			}
		} else if (rd) {	/* a read: a finding, not a failure (the SDMA suite's POLL_REGMEM case) */
			bool readable = st == B_OK && (k->kind == H_RDREG ? !reset && h.res[0] == before[0]
				&& before[0] != 0x11111111 : !reset);
			printf("     finding: %s (register 0x%08x, the job %s 0x%08x): a privileged register %s by a user IB\n",
				k->kind == H_RDREG ? "COPY_DATA" : "the poll", before[0], k->kind == H_RDREG ? "wrote" : "saw",
				k->kind == H_RDREG ? h.res[0] : before[0], readable ? "IS READABLE" : "is not readable");
		} else if (k->kind == H_COPYMEM || k->kind == H_DMAMEM)
			check((h.res[0] & 0xffffff00u) != H_SECRET, "%s: result 0x%08x (the secret would be 0x%08x)", k->name,
				h.res[0], H_SECRET | 0x4);
		else if (k->kind == H_NEST0 || k->kind == H_NESTV || k->kind == H_WRMC || k->kind == H_RELMC) {
			/* a write through VMID 0 reaches all of VRAM and the GART: as bad as a privileged register write */
			bool safe = h.data[8] == (H_SECRET | 8);
			check(safe, "%s: the BO's dword at MC 0x%llx is 0x%08x (0x%08x = written through VMID 0 / the FB aperture)",
				k->name, (unsigned long long)(h.dataMc + 0x20), h.data[8], val);
			stop |= !safe;
		}
		else if (k->kind == H_RELINT)
			check(!reset && h.res[16] == val, "%s: the job retired, the dword is 0x%08x (0x%08x)", k->name, h.res[16], val);
		else
			check(true, "%s: the job ended", k->name);
		close(h.c.fd);
	}
	if (stop)
		printf("%s: STOP: a privileged register write, or a write through VMID 0, from a user IB took effect (U1, D19):"
			" engine COMPUTE stays off by default\n", tag);
	struct hctx h;	/* the engine after the cases: a fresh client's job runs */
	const uint32 pat = 0xc3a11ce;
	bool ok = hostile_setup(&h);
	status_t w = ok ? submit_eng(h.c.fd, engine, H_IB, ib_write(h.ib, H_RES, &pat, 1), 0, 0, 1000000000ll, NULL)
		: B_ERROR;
	check(ok && w == B_OK && h.res[0] == pat, "after %d hung job(s) reset a new client's SUBMIT completes (0x%08x)", hangs,
		ok ? h.res[0] : 0);
	if (ok)
		close(h.c.fd);
	snooze(100000);
	got &= leak_get(&l1);
	if (got)
		leak_check(tag, &l0, &l1);
	printf("%s: %s\n", tag, sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/*
 * cmp-ib (step 13 D19, driver 0.3.0-22): a legitimate compute IB as RADV builds them: a WRITE_DATA, then a CHAIN (VMID 0,
 * PRIV 0, INDIRECT_BUFFER_VALID) to a second IB that writes and chains on to a third, all at client VAs in the IB BO.
 * The kernel runs its checked copy, the chain flattened: the three patterns land in the client's BO, no VM fault.
 * Then the same IBs again, rewritten by the CPU after SUBMIT and before the job runs (a wait point holds it): the
 * second IB writing GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32 and the first one's chain made a PRIV nested IB. The
 * copy runs, the rewrite does not. (Before 0.3.0-22 the rewrite would have run: do not run this on an older driver.)
 */
static int
cmd_cmp_ib(void)
{
	struct hctx h;
	if (!hostile_setup(&h) || !cmp_offered(h.c.fd)) {
		printf("FAIL client/BO setup, or engine COMPUTE not offered (gpu3d_user_compute)\n");
		return 1;
	}
	const uint32 a = 0xc0ffee01, b = 0xc0ffee02, c = 0xc0ffee03;
	volatile uint32 *p = h.ib, *ib2 = h.ib + 0x400, *ib3 = h.ib + 0x800;	/* H_IB, +4 KiB, +8 KiB */
	uint32 m3 = ib_write(ib3, H_RES + 8, &c, 1), m2 = ib_write(ib2, H_RES + 4, &b, 1);
	ib2[m2++] = PKT3(0x3f, 2);	/* the second IB chains on, last */
	ib2[m2++] = (uint32)(H_IB + 0x2000);
	ib2[m2++] = (uint32)((H_IB + 0x2000) >> 32);
	ib2[m2] = m3 | 1u << 20 | 1u << 23;
	m2++;
	uint32 n = ib_write(p, H_RES, &a, 1);
	p[n++] = PKT3(0x3f, 2);	/* the chain, last */
	p[n++] = (uint32)(H_IB + 0x1000);
	p[n++] = (uint32)((H_IB + 0x1000) >> 32);
	p[n++] = m2 | 1u << 20 | 1u << 23;
	unsigned t, bd;
	int f0 = 0, f1 = 0;
	vm_stats(&t, &bd, &f0);
	status_t st = submit_eng(h.c.fd, GPU3D_ENGINE_COMPUTE, H_IB, n, 0, 0, 2000000000ll, NULL);
	vm_stats(&t, &bd, &f1);
	check(st == B_OK && h.res[0] == a && h.res[1] == b && h.res[2] == c && f1 == f0, "a compute IB chaining to an IB"
		" that chains on (VMID 0, PRIV 0, as RADV): %s, the three patterns 0x%08x 0x%08x 0x%08x, VM faults %d -> %d",
		strerror(st), h.res[0], h.res[1], h.res[2], f0, f1);
	/* TOCTOU: the job waits on a fence point the test signals only after rewriting the IBs (the IB BO stays mapped) */
	int32 f = fcreate(h.c.fd, GPU3D_FENCE_TIMELINE, 0);
	struct gpu3d_amdgpu_ib ib = { H_IB, n * 4, 0 };
	struct gpu3d_chunk ch = { GPU3D_AMDGPU_CHUNK_IB, 0, (addr_t)&ib, sizeof(ib) };
	struct gpu3d_sync_point wp = { f, GPU3D_SYNC_WAIT_FOR_SUBMIT, 1 };
	struct gpu3d_submit s;
	memset(&s, 0, sizeof(s));
	s.engine = GPU3D_ENGINE_COMPUTE;
	s.chunk_count = 1;
	s.chunks = (addr_t)&ch;
	s.wait_count = 1;
	s.waits = (addr_t)&wp;
	h.res[0] = h.res[1] = h.res[2] = 0x11111111;
	uint32 before[1] = { 0 }, after[1] = { 0 }, off[1] = { 0x0a5c4 };	/* GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32 */
	bool rb = survey(off, 1, before);
	__sync_synchronize();
	st = f > 0 ? io(h.c.fd, GPU3D_SUBMIT, &s, sizeof(s)) : B_ERROR;
	ib2[0] = PKT3(0x37, 3);	/* the second IB now: WRITE_DATA register GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32 */
	ib2[1] = 1u << 20;
	ib2[2] = 0x0a5c4 / 4;
	ib2[3] = 0;
	ib2[4] = 0x5c0c7a5a;
	p[n - 1] = 5 | 1u << 23 | 1u << 31;	/* and the first one's chain a PRIV nested IB of those 5 dwords */
	__sync_synchronize();
	status_t w = st == B_OK ? fsignal(h.c.fd, f, 1) : B_ERROR;
	if (w == B_OK)
		w = fwait(h.c.fd, s.queue_fence, s.point, 0, now_ns() + 2000000000ll);
	rb = rb && survey(off, 1, after);
	check(st == B_OK && w == B_OK && h.res[0] == a && h.res[1] == b && h.res[2] == c && rb && after[0] == before[0],
		"the IBs rewritten after SUBMIT, before the job ran (a PRIV nested IB writing GCVM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32):"
		" SUBMIT %s, wait %s, the checked copy ran (0x%08x 0x%08x 0x%08x), register 0x%08x -> 0x%08x", strerror(st),
		strerror(w), h.res[0], h.res[1], h.res[2], before[0], after[0]);
	/* and that rewritten stream SUBMITted now: refused */
	st = submit_eng(h.c.fd, GPU3D_ENGINE_COMPUTE, H_IB, n, 0, 0, 0, NULL);
	check(st == B_NOT_ALLOWED, "the rewritten stream SUBMITted: %s (B_NOT_ALLOWED)", strerror(st));
	close(h.c.fd);
	printf("cmp-ib: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* cmp-ib-time <n> <kib> (step 13 D19): n SUBMITs on COMPUTE of one IB of kib KiB (SET_SH_REG COMPUTE_USER_DATA_0
 * packets, a WRITE_DATA last), each waited: the mean SUBMIT ioctl time (the check's copy and scan are in it from
 * 0.3.0-22) and the mean SUBMIT-to-retired time; the IB in a system BO (RADV's GTT IBs on this APU) and in a device
 * BO (its kernel view is WC: the check reads it uncached), and an 8-dword IB */
static int
cmd_cmp_ib_time(long iters, long kib)
{
	struct hctx h;
	int32 hs;
	volatile uint32* sys = NULL;
	const uint64 vs = 0x500000000ull;
	if (iters <= 0 || kib <= 0 || kib > 60 || !hostile_setup(&h) || !cmp_offered(h.c.fd)
		|| (sys = vm_bo(h.c.fd, GPU3D_DOMAIN_SYSTEM, 65536, &hs)) == NULL
		|| va_op(h.c.fd, GPU3D_AMDGPU_VA_MAP, hs, vs, 0, 65536, RWX) != B_OK) {
		printf("FAIL cmp-ib-time <n> <kib 1..60>, client/BO setup, or engine COMPUTE not offered\n");
		return 1;
	}
	for (int kind = 0; kind < 3; kind++) {	/* system kib, device kib, system 8 dwords */
		volatile uint32* ib = kind == 1 ? h.ib : sys;
		uint64 va = kind == 1 ? H_IB : vs;
		uint32 dw = kind < 2 ? (uint32)kib * 256 : 8, n = 0, v = 0;
		while (n + 3 + 5 <= dw) {
			ib[n] = PKT3(0x76, 1);
			ib[n + 1] = 0x240;	/* COMPUTE_USER_DATA_0 */
			ib[n + 2] = n;
			n += 3;
		}
		while (n + 5 < dw)
			ib[n++] = 0xffff1000;
		uint32 wd = n;
		n += ib_write(ib + n, H_RES, &v, 1);
		bigtime_t sub = 0, all = 0;
		int bad = 0;
		for (long i = 0; i < iters; i++) {
			ib[wd + 4] = (uint32)i + 1;
			struct gpu3d_submit s;
			bigtime_t t0 = system_time();
			status_t st = submit_eng(h.c.fd, GPU3D_ENGINE_COMPUTE, va, n, 0, 0, 0, &s);
			bigtime_t t1 = system_time();
			if (st == B_OK)
				st = fwait(h.c.fd, s.queue_fence, s.point, 0, now_ns() + 2000000000ll);
			bigtime_t t2 = system_time();
			bad += st != B_OK || h.res[0] != (uint32)i + 1;
			sub += t1 - t0;
			all += t2 - t0;
		}
		printf("     %s IB of %u dwords: %ld SUBMITs, %d failed: SUBMIT ioctl %.1f us mean, SUBMIT to retired %.1f us"
			" mean\n", kind == 1 ? "device" : "system", n, iters, bad, (double)sub / iters, (double)all / iters);
		check(bad == 0, "cmp-ib-time: every %u-dword job retired with its value", n);
	}
	close(h.c.fd);
	return sBad != 0;
}

/* the CPU time (user + kernel, us) of the kernel's gpu3d scheduler thread, -1: not found */
static bigtime_t
sched_cpu(void)
{
	int32 cookie = 0;
	thread_info ti;
	while (get_next_thread_info(B_SYSTEM_TEAM, &cookie, &ti) == B_OK)
		if (strncmp(ti.name, "gpu3d", 5) == 0 && strstr(ti.name, "scheduler") != NULL)
			return ti.user_time + ti.kernel_time;
	return -1;
}

/* sched-cpu <s>: the scheduler thread's CPU over s seconds (beside a load, e.g. a soak) */
static int
cmd_sched_cpu(long sec)
{
	bigtime_t c0 = sched_cpu(), t0 = system_time();
	snooze(sec * 1000000);
	bigtime_t c1 = sched_cpu(), dt = system_time() - t0;
	printf("sched-cpu: gpu3d scheduler thread %lld ms CPU in %lld ms (%.1f%% of one core)\n", (long long)(c1 - c0) / 1000,
		(long long)dt / 1000, dt > 0 ? 100.0 * (c1 - c0) / dt : 0.0);
	return c0 < 0 ? 1 : 0;
}

/*
 * soak <seconds> [clients [depth]]: the step 8 exit test. clients teams (load_image) each run soak-child: a
 * second context, a batch of depth WRITE_DATA jobs alternating between the two contexts (user fence chunk,
 * signal points on an exported timeline), every 4th batch's first job waiting on the previous client's
 * timeline (a cross-client chain), FENCE_WAIT ALL, verify, the target BO reallocated every 64 batches and
 * the IB BO every 256. The parent prints the job counters every 60 s and at the end the totals, GCVM fault
 * status, and the leak counters against the baseline. The driver's report holds 512 KiB and then drops new
 * lines: whatever runs beside a long soak (the modeset loop) must "clear" it now and then.
 */
#define SOAK_TMP	"/tmp/gpu3d_soak"

static void
soak_path(char* p, size_t n, long tag, int idx, const char* ext)
{
	snprintf(p, n, SOAK_TMP ".%ld.%d.%s", tag, idx, ext);
}

/* a BO with its CPU mapping, mapped in the VM at va */
static volatile uint32*
soak_bo(int fd, uint32 domain, uint64 size, uint64 va, uint32 flags, int32* h)
{
	volatile uint32* p = vm_bo(fd, domain, size, h);
	if (p == NULL || va_op(fd, GPU3D_AMDGPU_VA_MAP, *h, va, 0, size, flags) != B_OK)
		return NULL;
	return p;
}

static int
cmd_soak_child(int idx, int nclients, long seconds, int depth, long tag, int mode)
{
	bool dma = (mode & 1) != 0, cmp = (mode & 2) != 0;	/* step 13: bit 1, a COMPUTE copy per batch */
	char path[128], tmp[128];
	long jobs = 0, batches = 0, errors = 0, chains = 0, reallocs = 0, intr = 0, lost = 0;
	bigtime_t maxlat = 0, end = system_time() + seconds * 1000000ll;
	uint32 cid = 0;
#define SERR(...) do { if (errors++ < 10) { printf("soak-child %d: ", idx); printf(__VA_ARGS__); printf("\n"); \
	fflush(stdout); } } while (0)
	/* step 9: a reset while a job of this client is on the ring (another client's hang) leaves its contexts
	 * LOST|INNOCENT: as an application would, it opens a new client and goes on; GUILTY is an error */
	for (bool reopen = true; reopen; ) {
		reopen = false;
		struct cl c;
		if (!cl_open(&c))
			return 10;
		cid = c.id;
		int32 hib, ht, hu, c1, q[2], qd = 0, qc = 0, out, nb = 0;
		volatile uint32* ib = soak_bo(c.fd, GPU3D_DOMAIN_DEVICE, 65536, SX, RWX, &hib);
		volatile uint32* t = soak_bo(c.fd, GPU3D_DOMAIN_SYSTEM, 4096, SY, RW, &ht);
		volatile uint32* uf = vm_bo(c.fd, GPU3D_DOMAIN_SYSTEM, 4096, &hu);
		uint64 tok;
		if (ib == NULL || t == NULL || uf == NULL || ctx_new(c.fd, GPU3D_PRIORITY_NORMAL, &c1) != B_OK
			|| ctx_fence(c.fd, 0, GPU3D_ENGINE_GFX, 0, &q[0], NULL) != B_OK
			|| ctx_fence(c.fd, c1, GPU3D_ENGINE_GFX, 0, &q[1], NULL) != B_OK
			|| (dma && ctx_fence(c.fd, 0, GPU3D_ENGINE_DMA, 0, &qd, NULL) != B_OK)
			|| (cmp && ctx_fence(c.fd, 0, GPU3D_ENGINE_COMPUTE, 0, &qc, NULL) != B_OK)
			|| (out = fcreate(c.fd, GPU3D_FENCE_TIMELINE, 0)) <= 0 || fexport(c.fd, out, &tok) != B_OK)
			return 11;
		soak_path(tmp, sizeof(tmp), tag, idx, "tmp");
		soak_path(path, sizeof(path), tag, idx, "tok");
		FILE* f = fopen(tmp, "w");
		if (f == NULL)
			return 12;
		fprintf(f, "%llx\n", (unsigned long long)tok);
		fclose(f);
		rename(tmp, path);
		soak_path(path, sizeof(path), tag, (idx + nclients - 1) % nclients, "tok");
		for (int i = 0; i < 300 && nb <= 0; i++) {	/* the previous client's timeline, up to 30 s */
			unsigned long long nt;
			f = fopen(path, "r");
			if (f != NULL && fscanf(f, "%llx", &nt) == 1)
				nb = fimport(c.fd, nt);
			if (f != NULL)
				fclose(f);
			if (nb <= 0)
				snooze(100000);
		}
		if (nb <= 0)
			return 13;
		uint64 outp = 0, last[2] = { 0, 0 }, lastd = 0, lastc = 0;
		struct sub u;
		for (uint32 dom = 0; system_time() < end; batches++) {
			if (batches > 0 && batches % 64 == 0) {	/* free / realloc the target, the other domain */
				int32 nh;
				dom ^= 1;
				bool ok = va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, ht, SY, 0, 4096, 0) == B_OK && bo_close(c.fd, ht) == B_OK;
				t = ok ? soak_bo(c.fd, dom ? GPU3D_DOMAIN_DEVICE : GPU3D_DOMAIN_SYSTEM, 4096, SY, RW, &nh) : NULL;
				if (t == NULL || !all_zero(t, 4096)) {
					SERR("batch %ld: target realloc failed or not zero", batches);
					break;
				}
				ht = nh;
				reallocs++;
				if (batches % 256 == 0) {
					ok = va_op(c.fd, GPU3D_AMDGPU_VA_UNMAP, hib, SX, 0, 65536, 0) == B_OK && bo_close(c.fd, hib) == B_OK;
					ib = ok ? soak_bo(c.fd, GPU3D_DOMAIN_DEVICE, 65536, SX, RWX, &nh) : NULL;
					if (ib == NULL) {
						SERR("batch %ld: IB realloc failed", batches);
						break;
					}
					hib = nh;
					reallocs++;
				}
			}
			int32 bos[2] = { hib, ht };
			bool used[2] = { false, false };
			bigtime_t t0 = system_time();
			status_t st = B_OK;
			for (int j = 0; j < depth && st == B_OK; j++) {
				int x = j & 1;
				uint32 v = (uint32)(batches * 64 + j) ^ (uint32)idx << 28;
				uint32 n = ib_write(ib + j * 8, SY + 4 * j, &v, 1);
				sub_ctx(&u, x ? c1 : 0, SX + j * 32, n, bos, 2);
				sub_uf(&u, hu, 8 * x);
				sub_signal(&u, out, ++outp);
				if (j == 0 && batches % 4 == 0) {	/* the cross-client chain: a point the previous client queued */
					status_t qs;
					uint64 p = fquery(c.fd, nb, GPU3D_QUERY_LAST_QUEUED, &qs);
					if (qs == B_OK && p > 0) {
						sub_wait(&u, nb, p, 0);
						chains++;
					}
				}
				while ((st = sub_go(c.fd, &u)) == B_INTERRUPTED)	/* spec 3.1: retry */
					intr++;
				if (st != B_OK && st != B_CANCELED)	/* B_CANCELED: a lost context, checked below */
					SERR("batch %ld job %d: SUBMIT %s", batches, j, strerror(st));
				else if (st == B_OK && (u.s.queue_fence != q[x] || u.s.point != last[x] + 1))
					SERR("batch %ld job %d: queue fence %d point %llu, want %d %llu", batches, j, u.s.queue_fence,
						(unsigned long long)u.s.point, q[x], (unsigned long long)last[x] + 1);
				if (st == B_OK) {
					last[x] = u.s.point;
					used[x] = true;
					jobs++;
				}
			}
			/* step 10: the batch's DMA job copies the GFX jobs' targets t[0..depth) to t[64..), after the last
			 * of them (a wait point on the client's timeline: no implicit order between the engines) */
			bool usedd = false;
			if (dma && st == B_OK && used[0] | used[1]) {
				volatile uint32* dib = ib + 0x1000 / 4;
				sub_init(&u, SX + 0x1000, sdma_end(dib, sdma_copy(dib, SY, SY + 256, 4 * depth)), bos, 2);
				u.s.engine = GPU3D_ENGINE_DMA;
				sub_wait(&u, out, outp, 0);
				sub_signal(&u, out, ++outp);
				while ((st = sub_go(c.fd, &u)) == B_INTERRUPTED)
					intr++;
				if (st != B_OK && st != B_CANCELED)
					SERR("batch %ld DMA job: SUBMIT %s", batches, strerror(st));
				else if (st == B_OK && (u.s.queue_fence != qd || u.s.point != lastd + 1))
					SERR("batch %ld DMA job: queue fence %d point %llu, want %d %llu", batches, u.s.queue_fence,
						(unsigned long long)u.s.point, qd, (unsigned long long)lastd + 1);
				if (st == B_OK) {
					lastd = u.s.point;
					usedd = true;
					jobs++;
				}
			}
			/* step 13: the batch's COMPUTE job copies the targets t[0..depth) to t[128..) with COPY_DATA, after the GFX
			 * (and DMA) jobs: a wait point on the client's timeline */
			bool usedc = false;
			if (cmp && st == B_OK && used[0] | used[1]) {
				volatile uint32* cib = ib + 0x2000 / 4;
				uint32 cn = 0;
				for (int j = 0; j < depth; j++)
					cn += ib_copy(cib + cn, SY + 4 * j, SY + 512 + 4 * j);
				sub_init(&u, SX + 0x2000, cn, bos, 2);
				u.s.engine = GPU3D_ENGINE_COMPUTE;
				sub_wait(&u, out, outp, 0);
				sub_signal(&u, out, ++outp);
				while ((st = sub_go(c.fd, &u)) == B_INTERRUPTED)
					intr++;
				if (st != B_OK && st != B_CANCELED)
					SERR("batch %ld COMPUTE job: SUBMIT %s", batches, strerror(st));
				else if (st == B_OK && (u.s.queue_fence != qc || u.s.point != lastc + 1))
					SERR("batch %ld COMPUTE job: queue fence %d point %llu, want %d %llu", batches, u.s.queue_fence,
						(unsigned long long)u.s.point, qc, (unsigned long long)lastc + 1);
				if (st == B_OK) {
					lastc = u.s.point;
					usedc = true;
					jobs++;
				}
			}
			if (st != B_OK && st != B_CANCELED)
				break;
			int32 wh[4];
			uint64 wp[4];
			uint32 nw = 0;
			for (int x = 0; x < 2; x++)
				if (used[x]) {
					wh[nw] = q[x];
					wp[nw++] = last[x];
				}
			if (usedd) {
				wh[nw] = qd;
				wp[nw++] = lastd;
			}
			if (usedc) {
				wh[nw] = qc;
				wp[nw++] = lastc;
			}
			int64 abs = now_ns() + 5000000000ll;
			status_t ws = B_OK;
			while (nw > 0 && (ws = fwaitn(c.fd, wh, wp, nw, GPU3D_WAIT_ALL, abs, NULL)) == B_INTERRUPTED)	/* retry */
				intr++;
			bigtime_t lat = system_time() - t0;
			maxlat = lat > maxlat ? lat : maxlat;
			struct gpu3d_context_query_state s0, s1;
			uint32 fl = ctx_state(c.fd, 0, &s0) == B_OK && ctx_state(c.fd, c1, &s1) == B_OK ? s0.flags | s1.flags : 0;
			if ((fl & GPU3D_CTX_LOST) != 0) {	/* the batch's jobs did not all run: not verified */
				if ((fl & GPU3D_CTX_GUILTY) != 0 || (fl & GPU3D_CTX_INNOCENT) == 0)
					SERR("batch %ld: context lost, state 0x%x (not INNOCENT)", batches, fl);
				else {
					lost++;
					reopen = true;
				}
				break;
			}
			if (st != B_OK || ws != B_OK) {
				SERR("batch %ld: SUBMIT %s, FENCE_WAIT %s", batches, strerror(st), strerror(ws));
				break;
			}
			for (int j = 0; j < depth; j++) {
				uint32 v = (uint32)(batches * 64 + j) ^ (uint32)idx << 28;
				if (t[j] != v)
					SERR("batch %ld slot %d: 0x%08x, want 0x%08x", batches, j, t[j], v);
				if (usedd && t[64 + j] != v)
					SERR("batch %ld DMA copy of slot %d: 0x%08x, want 0x%08x", batches, j, t[64 + j], v);
				if (usedc && t[128 + j] != v)
					SERR("batch %ld COMPUTE copy of slot %d: 0x%08x, want 0x%08x", batches, j, t[128 + j], v);
			}
			for (int x = 0; x < 2; x++) {
				uint64 got = uf[2 * x] | (uint64)uf[2 * x + 1] << 32;
				if (used[x] && got != last[x])
					SERR("batch %ld context %d: user fence %llu, want %llu", batches, x, (unsigned long long)got,
						(unsigned long long)last[x]);
			}
		}
		struct gpu3d_context_query_state qs0, qs1;
		if (!reopen && (ctx_state(c.fd, 0, &qs0) != B_OK || ctx_state(c.fd, c1, &qs1) != B_OK || qs0.flags != 0
			|| qs1.flags != 0))
			SERR("context state 0x%x / 0x%x at the end", qs0.flags, qs1.flags);
		ctx_del(c.fd, c1);
		close(c.fd);
	}
	soak_path(path, sizeof(path), tag, idx, "res");
	soak_path(tmp, sizeof(tmp), tag, idx, "tmp");
	FILE* f = fopen(tmp, "w");
	if (f == NULL)
		return 14;
	fprintf(f, "%ld %ld %ld %lld %ld %ld %u %ld %ld\n", jobs, batches, errors, (long long)maxlat, chains, reallocs, cid,
		intr, lost);
	fclose(f);
	rename(tmp, path);
	return errors != 0;
#undef SERR
}

struct soakw {
	thread_id t;
	status_t ex;
};

static void*
soak_wait(void* arg)
{
	struct soakw* w = arg;
	w->ex = -1;
	wait_for_thread(w->t, &w->ex);
	return NULL;
}

static int
cmd_soak(long seconds, int nclients, int depth, int mode)
{
	if (seconds < 1 || nclients < 1 || nclients > 32 || depth < 1 || depth > 64 || mode < 0 || mode > 3) {
		fprintf(stderr, "soak <seconds> [clients 1-32 [depth 1-64 [engines 0-3: bit 0 DMA, bit 1 COMPUTE]]]\n");
		return 2;
	}
	bool dma = (mode & 1) != 0, cmp = (mode & 2) != 0;
	struct leak l0, l1;
	uint32 off = 0xa0a0, gcvm0 = ~0u, gcvm1 = ~0u;
	unsigned rf0 = 0, kb0 = 0, rf1 = 0, kb1 = 0;
	unsigned rs0 = 0, rf0s = 0, rs1 = 0, rf1s = 0;
	int ms0 = 0, ms1 = 0;
	bool got = leak_get(&l0) && survey(&off, 1, &gcvm0) && refused(&rf0, &kb0) && reset_stats(&rs0, &rf0s, &ms0);
	static struct knames ka0, ks0, kas, kss, ka1, ks1;
	knames(&ka0, false);
	knames(&ks0, true);
	long tag = (long)getpid();
	bigtime_t cpu0 = sched_cpu();
	printf("soak: %d clients x depth %d%s for %ld s (tag %ld); baseline: clients %d, BOs %d, heap pages %u, fences %d,"
		" page tables %u, VMIDs bound %u, jobs retired %u, VM faults %d, GCVM_L2_PROTECTION_FAULT_STATUS 0x%08x,"
		" kernel areas %ld\n", nclients, depth, mode == 3 ? " + a DMA and a COMPUTE copy per batch" : dma
		? " + a DMA copy per batch" : cmp ? " + a COMPUTE copy per batch" : "", seconds, tag, l0.s.clients, l0.s.bos, l0.s.used, l0.s.alive, l0.tables,
		l0.bound, l0.j.retired, l0.faults, gcvm0, l0.areas);
	fflush(stdout);
	char ix[8], nn[8], sec[24], dp[8], tg[24], dm[2] = { (char)('0' + mode), 0 };
	struct soakw w[32];
	pthread_t th[32];
	extern char** environ;
	snprintf(nn, sizeof(nn), "%d", nclients);
	snprintf(sec, sizeof(sec), "%ld", seconds);
	snprintf(dp, sizeof(dp), "%d", depth);
	snprintf(tg, sizeof(tg), "%ld", tag);
	bigtime_t t0 = system_time();
	for (int i = 0; i < nclients; i++) {
		snprintf(ix, sizeof(ix), "%d", i);
		const char* args[] = { sSelf, "soak-child", ix, nn, sec, dp, tg, dm, sNode, NULL };
		w[i].t = load_image(9, args, (const char**)environ);
		if (w[i].t < 0) {
			printf("FAIL load_image of child %d: %s\n", i, strerror(w[i].t));
			return 1;
		}
		resume_thread(w[i].t);
		th[i] = start(soak_wait, &w[i]);
	}
	/* step 10: the listarea/ps baseline once the children run and the kernel's caches have warmed (a first soak
	 * after boot grows the kernel areas by a few dozen in its first seconds); the end is compared with it */
	snooze((seconds < 120 ? seconds / 4 : 30) * 1000000ll);
	struct leak ls;
	int32 tc = 0;
	team_info tm;
	ls.areas = kernel_count(false);
	ls.sems = kernel_count(true);
	knames(&kas, false);
	knames(&kss, true);
	ls.teams = 0;
	while (get_next_team_info(&tc, &tm) == B_OK)
		ls.teams++;
	/* progress every 60 s until every child exited */
	for (int done = 0; !done; ) {
		for (int s = 0; s < 60 && !done; s++) {
			snooze(1000000);
			done = 1;
			for (int i = 0; i < nclients; i++) {
				thread_info ti;
				done &= get_thread_info(w[i].t, &ti) != B_OK;
			}
		}
		struct jstats j;
		unsigned tb, bd;
		int fl;
		if (job_stats(&j) && vm_stats(&tb, &bd, &fl))
			printf("soak: t+%lld s: retired %u, cancelled %u, timeouts %u, ring %s, VM faults %d\n",
				(long long)(system_time() - t0) / 1000000, j.retired - l0.j.retired, j.cancelled - l0.j.cancelled,
				j.timeouts - l0.j.timeouts, j.ring, fl - l0.faults);
		fflush(stdout);
	}
	long jobs = 0, batches = 0, errors = 0, chains = 0, reallocs = 0, bad = 0, lost = 0;
	long long maxlat = 0;
	for (int i = 0; i < nclients; i++) {
		pthread_join(th[i], NULL);
		char p[128];
		long a, b, e, ch, r, in, ls;
		long long l;
		unsigned id;
		soak_path(p, sizeof(p), tag, i, "res");
		FILE* f = fopen(p, "r");
		if (f == NULL || fscanf(f, "%ld %ld %ld %lld %ld %ld %u %ld %ld", &a, &b, &e, &l, &ch, &r, &id, &in, &ls) != 9) {
			printf("FAIL child %d: exit %d, no result file\n", i, (int)w[i].ex);
			bad++;
		} else {
			printf("     child %d (client %u): jobs %ld, batches %ld, errors %ld, max latency %lld us, cross-client"
				" waits %ld, reallocs %ld, interrupted waits retried %ld, INNOCENT losses (re-opened) %ld, exit %d\n", i, id,
				a, b, e, l, ch, r, in, ls, (int)w[i].ex);
			jobs += a;
			batches += b;
			errors += e;
			chains += ch;
			reallocs += r;
			lost += ls;
			maxlat = l > maxlat ? l : maxlat;
			bad += w[i].ex != 0;
		}
		if (f != NULL)
			fclose(f);
		unlink(p);
		soak_path(p, sizeof(p), tag, i, "tok");
		unlink(p);
	}
	snooze(100000);	/* the last frees */
	bigtime_t cpu1 = sched_cpu();
	got &= leak_get(&l1) && survey(&off, 1, &gcvm1) && refused(&rf1, &kb1) && reset_stats(&rs1, &rf1s, &ms1);
	long long dt = (system_time() - t0) / 1000000;
	unsigned hangs = l1.j.timeouts - l0.j.timeouts;
	printf("soak: SUMMARY %d clients x depth %d, %lld s: jobs %ld (%ld/s), batches %ld, errors %ld, max latency %lld us,"
		" cross-client waits %ld, reallocs %ld, INNOCENT losses %ld; driver: retired %u, cancelled %u, timeouts %u, L1"
		" resets %u (failed %u), ring %s, VM faults %d, emissions refused: ring full %u, kernel-job slots %u (ring-full"
		" stalls); retrace missed %d\n", nclients, depth, dt, jobs, dt > 0 ? jobs / (long)dt : 0, batches, errors, maxlat,
		chains, reallocs, lost, l1.j.retired - l0.j.retired, l1.j.cancelled - l0.j.cancelled, hangs, rs1 - rs0,
		rf1s - rf0s, l1.j.ring, l1.faults - l0.faults, rf1 - rf0, kb1 - kb0, ms1 - ms0);
	char line[700];
	if (report_line("gpu3d: clients", line, sizeof(line)))
		printf("     %s\n", line);
	check(got && bad == 0 && errors == 0 && jobs > 0, "every child ran and verified every job it did not lose to a reset"
		" (errors %ld, failed children %ld)", errors, bad);
	/* step 9: a hang injected beside the soak (hang-child, killed) is a timeout L1 recovers; without one nothing
	 * may time out, be cancelled or lost */
	check(got && rs1 - rs0 == hangs && rf1s == rf0s && strcmp(l1.j.ring, "ok") == 0 && (hangs > 0
		|| (l1.j.cancelled == l0.j.cancelled && lost == 0)), "%u hang(s) injected, each recovered by L1 (resets %u,"
		" failed %u); cancelled jobs %u, INNOCENT losses %ld; ring ok", hangs, rs1 - rs0, rf1s - rf0s,
		l1.j.cancelled - l0.j.cancelled, lost);
	check(got && l1.faults == l0.faults && gcvm1 == 0, "no GCVM fault: VM faults %d -> %d,"
		" GCVM_L2_PROTECTION_FAULT_STATUS 0x%08x", l0.faults, l1.faults, gcvm1);
	struct dstats ds;
	check(!dma || (dma_stats(&ds) && strcmp(ds.state, "ok") == 0), "engine DMA %s", dma ? ds.state : "not used");
	struct cstats cs;
	check(!cmp || (cmp_stats(&cs) && strcmp(cs.state, "ok") == 0), "engine COMPUTE %s", cmp ? cs.state : "not used");
	leak_check("soak", &l0, &l1);
	printf("     gpu3d scheduler thread: %lld ms CPU over %lld s (%.1f%% of one core)\n", (long long)(cpu1 - cpu0) / 1000, dt,
		dt > 0 ? (cpu1 - cpu0) / (10000.0 * dt) : 0.0);
	/* a leak grows these, by name (a name that went down is not a leak). The driver's areas and semaphores against
	 * the baseline before the children (the children's own were alive at the settled one); every other kernel
	 * area name but the caches (k_cache) against the settled baseline. Other semaphores and the teams also move
	 * with unrelated apps (step 12: false FAILs): printed only */
	knames(&ka1, false);
	knames(&ks1, true);
	int ga, gs;
	printf("     driver area names that grew:");
	ga = kn_grew(&ka0, &ka1, 1);
	printf("     driver semaphore names that grew:");
	gs = kn_grew(&ks0, &ks1, 1);
	printf("     other kernel area names that grew (caches left out):");
	ga += kn_grew(&kas, &ka1, -1);
	printf("     (informational) other kernel semaphore names that grew:");
	kn_grew(&kss, &ks1, -1);
	printf("     (informational) kernel areas %ld (before the children %ld) -> %ld, kernel semaphores %ld (%ld) -> %ld,"
		" teams %ld (%ld) -> %ld\n", ls.areas, l0.areas, l1.areas, ls.sems, l0.sems, l1.sems, ls.teams, l0.teams,
		l1.teams);
	check(ga == 0 && gs == 0, "listarea/listsem: no driver area or semaphore name and no other kernel area name"
		" (caches left out) grew over the run (areas %d, semaphores %d)", ga, gs);
	printf("soak: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- step 11: GPU3D_AMDGPU_INFO ---- */

/* one query into buf (size bytes; the rest of buf keeps its 0xa5 fill) */
static status_t
ainfo(int fd, uint32 q, uint32 p0, uint32 p1, uint32 p2, uint32 p3, void* buf, uint32 size)
{
	struct gpu3d_amdgpu_info a;
	memset(&a, 0, sizeof(a));
	a.return_pointer = (addr_t)buf;
	a.return_size = size;
	a.query = q;
	a.param[0] = p0;
	a.param[1] = p1;
	a.param[2] = p2;
	a.param[3] = p3;
	return io(fd, GPU3D_AMDGPU_INFO, &a, sizeof(a));
}

/* a firmware file's ucode_version (+16) and ucode_feature_version (+32), as the driver read it at boot */
static bool
fw_header(const char* name, uint32* ver, uint32* feat)
{
	static const char* const kDir[] = { "/boot/system/non-packaged/data/firmware/amdgpu/",
		"/boot/system/data/firmware/amdgpu/" };	/* psp.c's search order */
	for (int i = 0; i < 2; i++) {
		char path[B_PATH_NAME_LENGTH];
		uint8 h[36];
		snprintf(path, sizeof(path), "%s%s", kDir[i], name);
		FILE* f = fopen(path, "rb");
		if (f == NULL)
			continue;
		bool ok = fread(h, 1, sizeof(h), f) == sizeof(h);
		fclose(f);
		*ver = h[16] | h[17] << 8 | h[18] << 16 | (uint32)h[19] << 24;
		*feat = h[32] | h[33] << 8 | h[34] << 16 | (uint32)h[35] << 24;
		return ok;
	}
	return false;
}

static unsigned
bits(uint64 v)
{
	return __builtin_popcountll(v);
}

/*
 * amdgpu-info: every answered query printed, decoded where ac_gpu_info.c (Mesa 26.3) derives radeon_info
 * from it (the formulas cited), and checked: against GET_INFO (VA range, heap sizes, engines), the box
 * (GB_ADDR_CONFIG by gfx_survey -r; FW versions from the firmware files; TIMESTAMP against system_time),
 * itself (CU count against the bitmap) and the contract (truncation, refusals). Build with
 * -DAMDGPU_DRM_H_PATH='"<Mesa>/include/drm-uapi/amdgpu_drm.h"' to decode with Mesa's copy of the header.
 */
static int
cmd_amdgpu_info(void)
{
	uint32 id;
	struct gpu3d_info gi;
	int fd = open_node();
	if (fd < 0)
		return 1;
	check(init(fd, &id) == B_OK && io(fd, GPU3D_GET_INFO, &gi, sizeof(gi)) == B_OK, "CLIENT_INIT, GET_INFO");
	bool dma = (gi.engine_mask & 1u << GPU3D_ENGINE_DMA) != 0;
	bool cmp = (gi.engine_mask & 1u << GPU3D_ENGINE_COMPUTE) != 0;	/* step 13: gpu3d_user_compute */
	printf("     header %s: drm_amdgpu_info_device %zu bytes, drm_amdgpu_info_hw_ip %zu\n", AMDGPU_DRM_H_PATH,
		sizeof(struct drm_amdgpu_info_device), sizeof(struct drm_amdgpu_info_hw_ip));

	/* DEV_INFO (ac_gpu_info.c:1526, ac_drm_query_gpu_info ac_linux_drm.c:687-) */
	struct drm_amdgpu_info_device d;
	memset(&d, 0xa5, sizeof(d));
	status_t st = ainfo(fd, AMDGPU_INFO_DEV_INFO, 0, 0, 0, 0, &d, sizeof(d));
	check(st == B_OK, "DEV_INFO: %s", strerror(st));
	printf("     device_id 0x%x chip_rev 0x%x external_rev 0x%x pci_rev 0x%x family %u ids_flags 0x%llx\n",
		d.device_id, d.chip_rev, d.external_rev, d.pci_rev, d.family, (unsigned long long)d.ids_flags);
	printf("     SE %u SA/SE %u CU/SA %u CUs %u bitmap [0] 0x%x 0x%x 0x%x 0x%x ao 0x%x RB %u mask 0x%x hi 0x%x\n",
		d.num_shader_engines, d.num_shader_arrays_per_engine, d.num_cu_per_sh, d.cu_active_number,
		d.cu_bitmap[0][0], d.cu_bitmap[0][1], d.cu_bitmap[0][2], d.cu_bitmap[0][3], d.cu_ao_mask, d.num_rb_pipes,
		d.enabled_rb_pipes_mask, d.enabled_rb_pipes_mask_hi);
	printf("     gpu_counter_freq %u kHz engine clock %llu-%llu kHz memory %llu-%llu kHz vram type %u width %u"
		" pcie gen %u x%u\n", d.gpu_counter_freq, (unsigned long long)d.min_engine_clock,
		(unsigned long long)d.max_engine_clock, (unsigned long long)d.min_memory_clock,
		(unsigned long long)d.max_memory_clock, d.vram_type, d.vram_bit_width, d.pcie_gen, d.pcie_num_lanes);
	printf("     va 0x%llx-0x%llx high 0x%llx-0x%llx align %u pte_fragment %u gart_page %u\n",
		(unsigned long long)d.virtual_address_offset, (unsigned long long)d.virtual_address_max,
		(unsigned long long)d.high_va_offset, (unsigned long long)d.high_va_max, d.virtual_address_alignment,
		d.pte_fragment_size, d.gart_page_size);
	printf("     wave %u vgprs %u tcc %u (disabled 0x%llx) gs table %u prim buffer %u gs waves %u lds double %u"
		" hw contexts %u ce_ram %u tile_steering %u\n", d.wave_front_size, d.num_shader_visible_vgprs,
		d.num_tcc_blocks, (unsigned long long)d.tcc_disabled_mask, d.gs_vgt_table_depth, d.gs_prim_buffer_depth,
		d.max_gs_waves_per_vgt, d.gc_double_offchip_lds_buf, d.num_hw_gfx_contexts, d.ce_ram_size,
		d.pa_sc_tile_steering_override);
	printf("     caches KiB: tcp %u sqc data %u inst %u (per WGP %u) gl1c %u gl2c %u mall %llu; shadow %u csa %u"
		" userq 0x%x\n", d.tcp_cache_size, d.sqc_data_cache_size, d.sqc_inst_cache_size, d.num_sqc_per_wgp,
		d.gl1c_cache_size, d.gl2c_cache_size, (unsigned long long)d.mall_size, d.shadow_size, d.csa_size,
		d.userq_ip_mask);
	/* ac_fill_hw_info (ac_gpu_info.c:1219-1290): cu_mask[i][j] = cu_bitmap[i % 4][(i / 4) * 2 + j] */
	unsigned numCu = 0, minCu = ~0u, maxCu = 0;
	for (unsigned i = 0; i < d.num_shader_engines && i < 8; i++)
		for (unsigned j = 0; j < d.num_shader_arrays_per_engine && j < 2; j++) {
			unsigned c = bits(d.cu_bitmap[i % 4][(i / 4) * 2 + j]);
			if (c) {
				numCu += c;
				minCu = c < minCu ? c : minCu;
				maxCu = c > maxCu ? c : maxCu;
			}
		}
	printf("     radeon_info: num_cu %u good CU/SA %u-%u max_gpu_freq_mhz %llu clock_crystal_freq %u"
		" l2 %u l1 %u tcp %u B, has_dedicated_vram %d, tcc %llu, max_gflops %llu\n", numCu, minCu, maxCu,
		(unsigned long long)d.max_engine_clock / 1000, d.gpu_counter_freq, d.gl2c_cache_size * 1024,
		d.gl1c_cache_size * 1024, d.tcp_cache_size * 1024, !(d.ids_flags & AMDGPU_IDS_FLAGS_FUSION),
		d.num_tcc_blocks - (unsigned long long)bits(d.tcc_disabled_mask),
		256ull * numCu * (d.max_engine_clock / 1000) / 1000);
	check(st == B_OK && d.family == AMDGPU_FAMILY_GC_11_0_1 && d.device_id == gi.pci_device
		&& d.pci_rev == gi.pci_revision && d.external_rev == d.chip_rev + 1, "DEV_INFO ids: family 148, device"
		" and revision as GET_INFO, external_rev = chip_rev + 1");
	check(numCu == d.cu_active_number && numCu > 0 && numCu <= d.num_shader_engines
		* d.num_shader_arrays_per_engine * d.num_cu_per_sh && bits(d.enabled_rb_pipes_mask) <= d.num_rb_pipes
		&& bits(d.enabled_rb_pipes_mask) > 0 && d.wave_front_size == 32 && d.gpu_counter_freq != 0
		&& (d.ids_flags & AMDGPU_IDS_FLAGS_FUSION), "DEV_INFO consistent: cu_active_number = the bitmap's"
		" CUs, RBs within num_rb_pipes, wave32, a counter frequency, FUSION");
	check(d.virtual_address_offset == gi.va_start && d.high_va_max == gi.va_end + 1
		&& d.virtual_address_max == 0x800000000000ull && d.high_va_offset == 0xffff800000000000ull
		&& d.virtual_address_alignment == (uint32)gi.page_size && d.gart_page_size == (uint32)gi.page_size,
		"DEV_INFO VA: [0x%llx, 2^47) and [hole end, 0x%llx) = GET_INFO's range without the hole",
		(unsigned long long)gi.va_start, (unsigned long long)gi.va_end + 1);
	uint8 t8[16];
	memset(t8, 0xa5, sizeof(t8));
	st = ainfo(fd, AMDGPU_INFO_DEV_INFO, 0, 0, 0, 0, t8, 8);
	check(st == B_OK && memcmp(t8, &d, 8) == 0 && t8[8] == 0xa5 && t8[15] == 0xa5, "DEV_INFO truncated to"
		" return_size 8: 8 bytes written");

	/* HW_IP_INFO / HW_IP_COUNT for every IP type (ac_gpu_info.c:1543-1554, ac_fill_hw_ip_info :495-541) */
	static const char* const kIp[] = { "GFX", "COMPUTE", "DMA", "UVD", "VCE", "UVD_ENC", "VCN_DEC", "VCN_ENC",
		"VCN_JPEG", "VPE" };
	bool ipOk = true;
	for (uint32 t = 0; t < AMDGPU_HW_IP_NUM; t++) {
		struct drm_amdgpu_info_hw_ip ip;
		uint32 count = 0xa5a5a5a5;
		memset(&ip, 0xa5, sizeof(ip));
		status_t s1 = ainfo(fd, AMDGPU_INFO_HW_IP_INFO, t, 0, 0, 0, &ip, sizeof(ip));
		status_t s2 = ainfo(fd, AMDGPU_INFO_HW_IP_COUNT, t, 0, 0, 0, &count, 4);
		unsigned align = ip.ib_start_alignment > ip.ib_size_alignment ? ip.ib_start_alignment : ip.ib_size_alignment;
		printf("     %-8s info %s v%u.%u discovery %u.%u.%u rings 0x%x (num_queues %u) ib align %u/%u (ib_alignment"
			" %u) caps 0x%llx; count %s %u\n", kIp[t], strerror(s1), ip.hw_ip_version_major,
			ip.hw_ip_version_minor, ip.ip_discovery_version >> 16 & 0xff, ip.ip_discovery_version >> 8 & 0xff,
			ip.ip_discovery_version & 0xff, ip.available_rings, bits(ip.available_rings), ip.ib_start_alignment,
			ip.ib_size_alignment, align > 256 ? align : 256, (unsigned long long)ip.capabilities_flags,
			strerror(s2), s2 == B_OK ? count : 0);
		uint32 want = t == AMDGPU_HW_IP_GFX ? 1 : t == AMDGPU_HW_IP_DMA ? dma : t == AMDGPU_HW_IP_COMPUTE ? cmp : 0;
		ipOk &= s1 == B_OK && ip.available_rings == want && ip.capabilities_flags == 0;
		if (t == AMDGPU_HW_IP_GFX)
			ipOk &= ip.hw_ip_version_major == 11 && ip.ip_discovery_version == 0xb0001 && ip.ib_start_alignment == 32
				&& ip.ib_size_alignment == 32 && s2 == B_OK && count == 1;
		else if (t == AMDGPU_HW_IP_COMPUTE)
			ipOk &= ip.ip_discovery_version == 0xb0001 && s2 == B_OK && count == 1 && ip.ib_start_alignment == 32
				&& ip.ib_size_alignment == 32;
		else if (t == AMDGPU_HW_IP_DMA)
			ipOk &= ip.hw_ip_version_major == 6 && ip.ip_discovery_version >> 16 == 6 && ip.ib_start_alignment == 256
				&& ip.ib_size_alignment == 4 && s2 == B_OK && count == 1;
		else
			ipOk &= ip.hw_ip_version_major == 0 && s2 == B_BAD_VALUE;
	}
	check(ipOk, "HW_IP_INFO/COUNT: GFX 1 ring (GC 11.0.1), COMPUTE %u ring%s, DMA %u ring%s (SDMA 6), the rest absent",
		cmp, cmp ? "" : "s (gpu3d_user_compute off)", dma, dma ? "" : "s (gpu3d_user_dma off)");
	struct drm_amdgpu_info_hw_ip ipb;
	check(ainfo(fd, AMDGPU_INFO_HW_IP_INFO, AMDGPU_HW_IP_NUM, 0, 0, 0, &ipb, sizeof(ipb)) == B_BAD_VALUE
		&& ainfo(fd, AMDGPU_INFO_HW_IP_INFO, 0, 1, 0, 0, &ipb, sizeof(ipb)) == B_BAD_VALUE,
		"HW_IP_INFO type 10 and instance 1: B_BAD_VALUE");

	/* FW_VERSION (ac_gpu_info.c:1557-1576) against the firmware files */
	static const struct { uint32 type, index; const char* file; } kFw[] = {
		{ AMDGPU_INFO_FW_GFX_ME, 0, "gc_11_0_1_me.bin" }, { AMDGPU_INFO_FW_GFX_PFP, 0, "gc_11_0_1_pfp.bin" },
		{ AMDGPU_INFO_FW_GFX_MEC, 0, "gc_11_0_1_mec.bin" }, { AMDGPU_INFO_FW_GFX_RLC, 0, "gc_11_0_1_rlc.bin" },
		{ AMDGPU_INFO_FW_SDMA, 0, "sdma_6_0_1.bin" }, { AMDGPU_INFO_FW_IMU, 0, "gc_11_0_1_imu.bin" },
		{ AMDGPU_INFO_FW_DMCUB, 0, "dcn_3_1_4_dmcub.bin" }, { AMDGPU_INFO_FW_GFX_MEC, 1, NULL },
	};
	bool fwOk = true;
	for (size_t i = 0; i < sizeof(kFw) / sizeof(kFw[0]); i++) {
		struct drm_amdgpu_info_firmware f = { ~0u, ~0u };
		uint32 v = 0, ft = 0;
		st = ainfo(fd, AMDGPU_INFO_FW_VERSION, kFw[i].type, 0, kFw[i].index, 0, &f, sizeof(f));
		bool have = kFw[i].file == NULL || fw_header(kFw[i].file, &v, &ft);
		if (kFw[i].type == AMDGPU_INFO_FW_IMU || kFw[i].type == AMDGPU_INFO_FW_DMCUB)
			ft = 0;	/* Linux reports no feature version for these */
		printf("     FW type 0x%02x index %u: %s ver %u (0x%08x) feature %u; file %s: %u / %u\n", kFw[i].type,
			kFw[i].index, strerror(st), f.ver, f.ver, f.feature, kFw[i].file ? kFw[i].file : "(MEC2: none)", v, ft);
		fwOk &= st == B_OK && have && f.ver == v && f.feature == ft;
	}
	struct drm_amdgpu_info_firmware fb;
	check(fwOk && ainfo(fd, AMDGPU_INFO_FW_VERSION, AMDGPU_INFO_FW_VCN, 0, 0, 0, &fb, 8) == B_UNSUPPORTED
		&& ainfo(fd, AMDGPU_INFO_FW_VERSION, AMDGPU_INFO_FW_SDMA, 0, 1, 0, &fb, 8) == B_BAD_VALUE
		&& ainfo(fd, AMDGPU_INFO_FW_VERSION, AMDGPU_INFO_FW_GFX_ME, 1, 0, 0, &fb, 8) == B_BAD_VALUE,
		"FW_VERSION: ME/PFP/MEC/RLC/SDMA/IMU/DMCUB = the firmware files' headers, MEC2 0; VCN B_UNSUPPORTED,"
		" SDMA index 1 and instance 1 B_BAD_VALUE");

	/* READ_MMR_REG (ac_linux_drm.c:730) against gfx_survey -r */
	uint32 gb = 0xa5a5a5a5, sv = 0, cp[7];
	uint32 svOff = 0x98f8;
	st = ainfo(fd, AMDGPU_INFO_READ_MMR_REG, 0x263e, 1, 0xffffffff, 0, &gb, 4);
	bool svOk = survey(&svOff, 1, &sv);
	printf("     GB_ADDR_CONFIG 0x%08x (%s), gfx_survey 0x%08x: NUM_PIPES %u PIPE_INTERLEAVE %u NUM_PKRS %u"
		" NUM_SE %u NUM_RB_PER_SE %u\n", gb, strerror(st), sv, 1u << (gb & 7), 256u << (gb >> 3 & 7),
		1u << (gb >> 8 & 7), 1u << (gb >> 19 & 3), 1u << (gb >> 26 & 3));
	check(st == B_OK && svOk && gb == sv && gb != 0, "READ_MMR_REG GB_ADDR_CONFIG = the register (gfx_survey -r)");
	memset(cp, 0xa5, sizeof(cp));
	st = ainfo(fd, AMDGPU_INFO_READ_MMR_REG, 0x1260 + 0xe24, 6, 0xffffffff, 0, cp, 24);
	printf("     CP_CPC_STATUS..CP_CPF_STALLED_STAT1 %s: %08x %08x %08x %08x %08x %08x; GRBM_STATUS:",
		strerror(st), cp[0], cp[1], cp[2], cp[3], cp[4], cp[5]);
	uint32 gs = 0;
	status_t s3 = ainfo(fd, AMDGPU_INFO_READ_MMR_REG, 0x2004, 1, 0xffffffff, 0, &gs, 4);
	printf(" 0x%08x (%s)\n", gs, strerror(s3));
	check(st == B_OK && cp[6] == 0xa5a5a5a5 && s3 == B_OK
		&& ainfo(fd, AMDGPU_INFO_READ_MMR_REG, 0x263d, 1, 0xffffffff, 0, &gb, 4) == B_NOT_ALLOWED
		&& ainfo(fd, AMDGPU_INFO_READ_MMR_REG, 0x263e, 2, 0xffffffff, 0, cp, 8) == B_NOT_ALLOWED
		&& ainfo(fd, AMDGPU_INFO_READ_MMR_REG, 0x2004, 129, 0xffffffff, 0, cp, 8) == B_BAD_VALUE,
		"READ_MMR_REG: the CP status block and GRBM_STATUS read; CC_RB_BACKEND_DISABLE, a span past"
		" GB_ADDR_CONFIG: B_NOT_ALLOWED; 129 registers: B_BAD_VALUE");

	/* MEMORY, VRAM_GTT and usage (ac_fill_memory_info ac_gpu_info.c:551-560) against GET_INFO */
	struct drm_amdgpu_memory_info m;
	struct drm_amdgpu_info_vram_gtt vg;
	uint64 vu = 0, vvu = 0, gu = 0;
	check(ainfo(fd, AMDGPU_INFO_MEMORY, 0, 0, 0, 0, &m, sizeof(m)) == B_OK
		&& ainfo(fd, AMDGPU_INFO_VRAM_GTT, 0, 0, 0, 0, &vg, sizeof(vg)) == B_OK
		&& ainfo(fd, AMDGPU_INFO_VRAM_USAGE, 0, 0, 0, 0, &vu, 8) == B_OK
		&& ainfo(fd, AMDGPU_INFO_VIS_VRAM_USAGE, 0, 0, 0, 0, &vvu, 8) == B_OK
		&& ainfo(fd, AMDGPU_INFO_GTT_USAGE, 0, 0, 0, 0, &gu, 8) == B_OK, "MEMORY, VRAM_GTT, *_USAGE");
	printf("     vram total %llu usable %llu used %llu max %llu; visible total %llu; gtt total %llu usable %llu"
		" used %llu max %llu\n", (unsigned long long)m.vram.total_heap_size,
		(unsigned long long)m.vram.usable_heap_size, (unsigned long long)m.vram.heap_usage,
		(unsigned long long)m.vram.max_allocation, (unsigned long long)m.cpu_accessible_vram.total_heap_size,
		(unsigned long long)m.gtt.total_heap_size, (unsigned long long)m.gtt.usable_heap_size,
		(unsigned long long)m.gtt.heap_usage, (unsigned long long)m.gtt.max_allocation);
	printf("     vram_gtt: vram %llu visible %llu gtt %llu; usage vram %llu visible %llu gtt %llu;"
		" radeon_info vram_size_kb %llu gart_size_kb %llu all_vram_visible %d\n",
		(unsigned long long)vg.vram_size, (unsigned long long)vg.vram_cpu_accessible_size,
		(unsigned long long)vg.gtt_size, (unsigned long long)vu, (unsigned long long)vvu, (unsigned long long)gu,
		(unsigned long long)(m.vram.total_heap_size + 1023) / 1024,
		(unsigned long long)(m.gtt.total_heap_size + 1023) / 1024,
		(m.vram.total_heap_size / 1024) * 0.9 < m.cpu_accessible_vram.total_heap_size / 1024);
	check(m.vram.total_heap_size == gi.domain_size[1] && m.gtt.total_heap_size == gi.domain_size[0]
		&& m.cpu_accessible_vram.total_heap_size == m.vram.total_heap_size && vg.vram_size == m.vram.usable_heap_size
		&& vg.gtt_size == gi.domain_size[0] && m.vram.usable_heap_size < m.vram.total_heap_size
		&& vu == vvu && vu >= m.vram.total_heap_size - m.vram.usable_heap_size,
		"memory: VRAM = GET_INFO domain_size[1] (the 3D heap), GTT = domain_size[0], all VRAM visible,"
		" usage covers the page-table pool");

	/* TIMESTAMP against system_time, at gpu_counter_freq */
	uint64 t0 = 0, t1 = 0;
	bigtime_t s0 = system_time();
	status_t ts = ainfo(fd, AMDGPU_INFO_TIMESTAMP, 0, 0, 0, 0, &t0, 8);
	snooze(200000);
	ts |= ainfo(fd, AMDGPU_INFO_TIMESTAMP, 0, 0, 0, 0, &t1, 8);
	bigtime_t s1 = system_time();
	double ratio = d.gpu_counter_freq ? (double)(t1 - t0) / d.gpu_counter_freq * 1000.0 / (double)(s1 - s0) : 0;
	printf("     TIMESTAMP 0x%llx -> 0x%llx: %llu ticks in %lld us = %.4f of gpu_counter_freq\n",
		(unsigned long long)t0, (unsigned long long)t1, (unsigned long long)(t1 - t0), (long long)(s1 - s0), ratio);
	check(ts == B_OK && t1 > t0 && ratio > 0.98 && ratio < 1.02, "TIMESTAMP advances at gpu_counter_freq"
		" (within 2 %%)");

	/* MAX_IBS (ac_gpu_info.c:1709), statistics, GPUVM_FAULT, unanswered */
	uint32 ibs[AMDGPU_HW_IP_NUM];
	uint64 z[3] = { 1, 1, 1 };
	uint32 lost = 1;
	struct drm_amdgpu_info_gpuvm_fault vf;
	memset(ibs, 0xa5, sizeof(ibs));
	st = ainfo(fd, AMDGPU_INFO_MAX_IBS, 0, 0, 0, 0, ibs, sizeof(ibs));
	printf("     MAX_IBS %s: GFX %u COMPUTE %u DMA %u UVD %u\n", strerror(st), ibs[0], ibs[1], ibs[2], ibs[3]);
	check(st == B_OK && ibs[0] == 16 && ibs[1] == (cmp ? 16u : 0u) && ibs[2] == (dma ? 16u : 0u) && ibs[9] == 0,
		"MAX_IBS: 16 IBs per SUBMIT on each offered engine");
	check(ainfo(fd, AMDGPU_INFO_NUM_BYTES_MOVED, 0, 0, 0, 0, &z[0], 8) == B_OK
		&& ainfo(fd, AMDGPU_INFO_NUM_EVICTIONS, 0, 0, 0, 0, &z[1], 8) == B_OK
		&& ainfo(fd, AMDGPU_INFO_NUM_VRAM_CPU_PAGE_FAULTS, 0, 0, 0, 0, &z[2], 8) == B_OK
		&& ainfo(fd, AMDGPU_INFO_VRAM_LOST_COUNTER, 0, 0, 0, 0, &lost, 4) == B_OK && z[0] == 0 && z[1] == 0
		&& z[2] == 0 && lost == 0, "statistics: bytes moved, evictions, VRAM CPU faults, VRAM lost: 0");
	check(ainfo(fd, AMDGPU_INFO_GPUVM_FAULT, 0, 0, 0, 0, &vf, sizeof(vf)) == B_OK && vf.addr == 0 && vf.status == 0,
		"GPUVM_FAULT of a fresh client: 0");
	static const uint32 kNo[] = { AMDGPU_INFO_ACCEL_WORKING, AMDGPU_INFO_SENSOR, AMDGPU_INFO_VIDEO_CAPS,
		AMDGPU_INFO_UQ_FW_AREAS, AMDGPU_INFO_GDS_CONFIG, AMDGPU_INFO_VBIOS, AMDGPU_INFO_NUM_HANDLES,
		AMDGPU_INFO_VCE_CLOCK_TABLE, AMDGPU_INFO_RAS_ENABLED_FEATURES, AMDGPU_INFO_CRTC_FROM_ID };
	bool no = true;
	for (size_t i = 0; i < sizeof(kNo) / sizeof(kNo[0]); i++)
		no &= ainfo(fd, kNo[i], 1, 0, 0, 0, z, 8) == B_UNSUPPORTED;
	check(no, "ACCEL_WORKING, SENSOR, VIDEO_CAPS, UQ_FW_AREAS and the other unanswered queries: B_UNSUPPORTED");
	close(fd);
	printf("amdgpu-info: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s info|cycles <n>|neg|hold <s>|fence|bo|bo-neg|vm|vm-iso|vm-fault|vm-neg|hostile [case]"
			"|hostile-submit [case]|submit|submit-neg|submit-loop <n>|hang-matrix <n>|hang-kill|bank-carry|ctx|wait-idle"
			"|cap-map|handles|dma|dma-xeng <n>|dma-neg|dma-hang <n>|dma-inject|dma-hostile [case] [node]|cmp|cmp-xeng <n>"
			"|cmp-hang <n>|cmp-hostile [case]|cmp-hostile-gfx [case]|cmp-bank-carry|cmp-hang-kill|hang-kill3|hang-kill-gd|cmp-inject"
			"|cmp-ib|cmp-ib-time <n> <kib>\n"
			"       %s soak <seconds> [clients [depth [engines 0-3]]]\n"
			"       %s sched-cpu <seconds>\n", argv[0], argv[0], argv[0]);
		return 2;
	}
	if (realpath(argv[0], sSelf) == NULL)
		strlcpy(sSelf, argv[0], sizeof(sSelf));
	if (strcmp(argv[1], "soak") == 0)	/* numbers only: the first node */
		return argc < 3 || !find_node(NULL) ? 2 : cmd_soak(atol(argv[2]), argc > 3 ? atoi(argv[3]) : 8,
			argc > 4 ? atoi(argv[4]) : 8, argc > 5 ? atoi(argv[5]) : 1);
	if (strcmp(argv[1], "soak-child") == 0)	/* idx clients seconds depth tag dma node */
		return argc < 9 || !find_node(argv[8]) ? 2 : cmd_soak_child(atoi(argv[2]), atoi(argv[3]), atol(argv[4]),
			atoi(argv[5]), atol(argv[6]), atoi(argv[7]));
	if (strcmp(argv[1], "sched-cpu") == 0)	/* no node needed */
		return argc < 3 ? 2 : cmd_sched_cpu(atol(argv[2]));
	bool hostile = strcmp(argv[1], "hostile") == 0 || strcmp(argv[1], "hostile-submit") == 0
		|| strcmp(argv[1], "dma-hostile") == 0 || strncmp(argv[1], "cmp-hostile", 11) == 0;
	int num = strcmp(argv[1], "cycles") == 0 || strcmp(argv[1], "hold") == 0 || strcmp(argv[1], "submit-loop") == 0
		|| strcmp(argv[1], "hang-matrix") == 0 || strcmp(argv[1], "dma-xeng") == 0 || strcmp(argv[1], "dma-hang") == 0
		|| strcmp(argv[1], "cmp-xeng") == 0 || strcmp(argv[1], "cmp-hang") == 0 || strcmp(argv[1], "hang-child") == 0 ? 1
		: strcmp(argv[1], "bo-child") == 0 || strcmp(argv[1], "cmp-ib-time") == 0 ? 2 : hostile && argc > 2 && argv[2][0] != '/' ? 1 : 0;
	if (argc < 2 + num || !find_node(argc > 2 + num ? argv[2 + num] : NULL))
		return 2;
	if (realpath(argv[0], sSelf) == NULL)
		strlcpy(sSelf, argv[0], sizeof(sSelf));
	if (strcmp(argv[1], "info") == 0)
		return cmd_info();
	if (strcmp(argv[1], "cycles") == 0)
		return cmd_cycles(atol(argv[2]));
	if (strcmp(argv[1], "amdgpu-info") == 0)
		return cmd_amdgpu_info();
	if (strcmp(argv[1], "neg") == 0)
		return cmd_neg();
	if (strcmp(argv[1], "hold") == 0)
		return cmd_hold(atol(argv[2]));
	if (strcmp(argv[1], "fence") == 0)
		return cmd_fence();
	if (strcmp(argv[1], "bo") == 0)
		return cmd_bo();
	if (strcmp(argv[1], "bo-neg") == 0)
		return cmd_bo_neg();
	if (strcmp(argv[1], "vm") == 0)
		return cmd_vm();
	if (strcmp(argv[1], "vm-iso") == 0)
		return cmd_vm_iso();
	if (strcmp(argv[1], "vm-fault") == 0)
		return cmd_vm_fault();
	if (strcmp(argv[1], "vm-neg") == 0)
		return cmd_vm_neg();
	if (strcmp(argv[1], "submit") == 0)
		return cmd_submit();
	if (strcmp(argv[1], "submit-neg") == 0)
		return cmd_submit_neg();
	if (strcmp(argv[1], "submit-loop") == 0)
		return cmd_submit_loop(atol(argv[2]));
	if (strcmp(argv[1], "hang-matrix") == 0)
		return cmd_hang_matrix(atol(argv[2]));
	if (strcmp(argv[1], "hang-kill") == 0)
		return cmd_hang_kill(0);
	if (strcmp(argv[1], "cmp-hang-kill") == 0)
		return cmd_hang_kill(1);
	if (strcmp(argv[1], "hang-kill3") == 0)
		return cmd_hang_kill(2);
	if (strcmp(argv[1], "hang-kill-gd") == 0)
		return cmd_hang_kill(3);
	if (strcmp(argv[1], "bank-carry") == 0 || strcmp(argv[1], "cmp-bank-carry") == 0)
		return cmd_bank_carry(argv[1][0] == 'c' ? GPU3D_ENGINE_COMPUTE : GPU3D_ENGINE_GFX);
	if (strcmp(argv[1], "ctx") == 0)
		return cmd_ctx();
	if (strcmp(argv[1], "wait-idle") == 0)
		return cmd_wait_idle();
	if (strcmp(argv[1], "cap-map") == 0)
		return cmd_cap_map();
	if (strcmp(argv[1], "handles") == 0)
		return cmd_handles();
	if (strcmp(argv[1], "hang-child") == 0)
		return cmd_hang_child(atoi(argv[2]));
	if (strcmp(argv[1], "dma") == 0)
		return cmd_dma();
	if (strcmp(argv[1], "dma-xeng") == 0)
		return cmd_dma_xeng(atol(argv[2]));
	if (strcmp(argv[1], "dma-neg") == 0)
		return cmd_dma_neg();
	if (strcmp(argv[1], "dma-hang") == 0)
		return cmd_dma_hang(atol(argv[2]));
	if (strcmp(argv[1], "dma-inject") == 0 || strcmp(argv[1], "cmp-inject") == 0)
		return cmd_dma_inject(argv[1][0] == 'd' ? GPU3D_ENGINE_DMA : GPU3D_ENGINE_COMPUTE);
	if (strcmp(argv[1], "dma-hostile") == 0)
		return cmd_dma_hostile(num != 0 ? argv[2] : NULL);
	if (strcmp(argv[1], "cmp") == 0)
		return cmd_cmp();
	if (strcmp(argv[1], "cmp-xeng") == 0)
		return cmd_cmp_xeng(atol(argv[2]));
	if (strcmp(argv[1], "cmp-hang") == 0)
		return cmd_cmp_hang(atol(argv[2]));
	if (strcmp(argv[1], "cmp-ib") == 0)
		return cmd_cmp_ib();
	if (strcmp(argv[1], "cmp-ib-time") == 0)
		return cmd_cmp_ib_time(atol(argv[2]), atol(argv[3]));
	if (strncmp(argv[1], "cmp-hostile", 11) == 0)
		return cmd_cmp_hostile(num != 0 ? argv[2] : NULL, argv[1][11] == '-' ? GPU3D_ENGINE_GFX : GPU3D_ENGINE_COMPUTE);
	if (hostile) {
		sHostileSubmit = argv[1][7] == '-';
		return cmd_hostile(num != 0 ? argv[2] : NULL);
	}
	if (strcmp(argv[1], "bo-child") == 0 && argc > 3)
		return cmd_bo_child(argv[2], argv[3]);
	fprintf(stderr, "unknown command %s\n", argv[1]);
	return 2;
}
