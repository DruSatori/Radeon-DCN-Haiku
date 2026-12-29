/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Host side of radeon_dcn (plan P1c 1.1 rule 3): Haiku code that owns the
 * PCI device, BAR5, the carve-out and the firmware, and serves a display
 * backend through dcn_host_ops. Haiku world only (never includes the shim).
 */
#ifndef RDCN_HOST_H
#define RDCN_HOST_H

#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>
#include <SupportDefs.h>

#include "dcn_backend.h"
#include "gpu3d_info.h"

#define DRIVER_NAME	"radeon_dcn"
#define DEVICE_NAME	"misc/" DRIVER_NAME

/* carve-out (as P1b): 4 MiB of the FB_OFFSET alias at VRAM 64 MiB */
#define CARVE_OFFSET	(64ull << 20)
#define CARVE_MAP	(4ull << 20)
/* DC/DMUB slice [0, 2 MiB): the first allocation (the DMUB bo) lands at 0, where P1b had it */
#define DC_CARVE_OFF	0
#define DC_CARVE_SIZE	0x200000	/* PSP buffers start at 0x200000 (psp.c) */
/* 3D S1/S5-S8 (docs/3D-BRINGUP-SEQUENCE.md 5.5, 7.5.2): a second window, mapped only with the
 * setting gfx_bringup, above the first and below the TMR (128 MiB): the firmware staging area,
 * then the context-0 table, default pages, write-back, rings and IBs (gfx_ring.c gfx_layout) */
#define GFX_CARVE_OFFSET	(72ull << 20)
#define GFX_CARVE_MAP		(4ull << 20)
/* phase 3.4 step 5 (docs/3D-KERNEL-INTERFACE.md 6.1, D7): the 3D heap [256 MiB, VRAM size - 128 MiB),
 * above the TMR's maximum end (192 MiB) and below the reserved top (p1a_gate.h P1A_TOP_RESERVED);
 * psp.c checks it against the TMR and every DMCUB window */
#define GPU3D_HEAP_OFFSET	(256ull << 20)
#define GPU3D_HEAP_TOP_RESERVED	(128ull << 20)

/* write gate stages (plan 8.4) */
enum {
	GATE_CLOSED,	/* P1c.0 / 2a: every write dropped, logged, counted */
	GATE_DMUB,	/* P1c.1a: PSP mailbox + DMCUB/DMUIF registers (P1b's set) */
	GATE_SMU,	/* P1c.1b: only MP1_SMN_C2PMSG_67/83/91, allowlisted messages */
	GATE_OPEN,	/* P1c.2b: all but the deny list */
	GATE_DRY,	/* P1c.2a dc_hardware_init: only create's 10 audio/HPD registers */
	GATE_DDC,	/* P1c.3 detection: DC_I2C engine and DDC pads only */
	GATE_PLAN,	/* P1d.1 modeset plan: every write dropped and recorded (old, new) */
	GATE_COMMIT,	/* P1d.2 seamless commit: lit path by class (trace.c commit_class) */
	GATE_MODESET,	/* P2b.3b full modeset of one head (gate_modeset.c), any refusal aborts */
	GATE_CURSOR,	/* P2c one cursor call on head 0 (gate_cursor.c), only over GATE_CLOSED */
	GATE_PSP_FW,	/* 3D S2: the GFX LOAD_IP_FW / AUTOLOAD_RLC submissions: MP0_C2PMSG_67 only */
	GATE_SMU_GFX,	/* 3D S3: PCIE_INDEX2 (MP1 firmware flags), EnableGfxImu(1) on C2PMSG_66/82/90 */
	/* 3D S5-S8: exact GC register lists (gfx_ring.c gfx_gate_allows), no display register */
	GATE_GC_HUB,	/* S5 GFXHUB and its TLB flush */
	GATE_GC,	/* S6 golden registers, GRBM_CNTL, SH_MEM_CONFIG */
	GATE_GC_RING,	/* S7 CP gfx ring 0, CP_ME_CNTL, SCRATCH_REG0 */
	GATE_SDMA,	/* S8 SDMA0 queue 0 and F32 */
	GATE_IH,	/* 3.2 IH ring 0 (gfx_ring.c), NBIO ih_control via PCIE_INDEX2/DATA2 */
	GATE_VRAM_IDX,	/* gfx.c, the IP discovery read (S6; at load on a 780M relative): MM_INDEX / MM_INDEX_HI only */
};
/* P2c.0b: 0 = no cursor call reaches the backend and GATE_CURSOR refuses every write; P2c.2
 * (the first real cursor, a U stage) sets 1; the setting hw_cursor still gates every call */
#define RDCN_CURSOR_LIVE	1

struct host {
	pci_info pci;
	volatile uint32* mmio;		/* BAR5 */
	uint32 mmio_size;
	uint8* carve;			/* carve-out alias, uncached */
	uint64 carve_phys, carve_vram_off, carve_size;
	uint64 fb_mc_base;		/* MMHUB FB_LOCATION_BASE << 24 */
	uint64 vram_size;		/* FB_LOCATION_TOP - BASE (map_carve_out) */
	uint8* vbios;
	uint32 vbios_size;
	struct dcn_fw_state fw;
	int gate;
	uint32 writes_dropped, writes_done, oob;
	uint32 hw_rev_id;		/* NBIO strap ATI_REV_ID (soc21 adev->rev_id) */
	bool gfx;			/* setting gfx_bringup and the 3D path not stopped (psp.c) */
	bool user_dma;			/* setting gpu3d_user_dma (default true, D15): SUBMIT on engine DMA offered */
	bool user_compute;		/* setting gpu3d_user_compute (default false, D19 until C5): the compute ring
					 * brought up and SUBMIT on engine COMPUTE offered (step 13) */
	bool debug3d;			/* setting gpu3d_debug (default false): the dev commands that act on a client's
					 * objects (gpu3d-vm, gpu3d-bo, gpu3d-fence) or run the cmp-* experiment */
	uint8* gfx_carve;		/* the GFX staging window (GFX_CARVE_OFFSET), uncached */
	struct g3i_hw g3;		/* step 11: what GPU3D_AMDGPU_INFO reports (psp.c, gfx.c S6) */
	dcn_host_ops ops;
};

extern struct host gHost;

void report(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
size_t report_read(off_t pos, void* buf, size_t len);

/* trace.c: the only register write path */
uint32 host_rd32(void* h, uint32 dword);
void host_wr32(void* h, uint32 dword, uint32 v, const char* who);
/* run-time writers (D11): each class an exact allow-list (gfx_ring.c), any gate, untraced, one
 * lock for all classes with interrupts off, so a read-modify-write (mask != ~0: the bits of v under
 * mask replace the register's) is atomic against the IH top half; false: refused */
/* IH_RB_RPTR / IH_RB_CNTL; CP_RB0_WPTR(_HI), SDMA0 queue 0 RB_WPTR(_HI); GCVM_L2_PROTECTION_FAULT_CNTL
 * bit 0 only (step 6, the VM fault handler); RUN_RESET (step 9 L1, whole-register writes only):
 * gfx_reset_runtime_allows; RUN_SDMA_RESET (step 10 SDMA L1, whole-register writes only):
 * gfx_sdma_reset_runtime_allows */
enum { RUN_IH, RUN_GFX, RUN_VM, RUN_RESET, RUN_SDMA_RESET };
bool host_run_wr32(int cls, uint32 dword, uint32 mask, uint32 v);
/* step 7 (U1 read-back, class RUN_BANK = gfx_bank_runtime_allows): under the run-time lock, select
 * VMID vmid's bank (GRBM_GFX_CNTL = vmid << 4), read the n registers (dwords), select 0 again; false:
 * refused */
bool host_run_banked_rd32(uint32 vmid, const uint32* dwords, int n, uint32* out);
/* step 13 C0/C1 (class RUN_HQD = gfx_hqd_runtime_allows): under the run-time lock, GRBM_GFX_CNTL = sel, then
 * each op in order (wr: write v; else read into v), then GRBM_GFX_CNTL = 0; false: an op or sel refused,
 * nothing done. The caller holds gpu3d_emit_lock (no reset's pipe select in between) */
struct host_bank_op {
	uint32 dword, v;
	bool wr;
};
bool host_run_hqd(uint32 sel, struct host_bank_op* op, int n);
/* P3.2a: DC's reads and the HPD poller's, the hpd force override applied (the driver's own
 * verify and lit snapshot read the wire through host_rd32) */
uint32 host_dc_rd32(void* h, uint32 dword);
/* hpd force: HPD instance inst's sense as DC reads it; how 1 on, 0 off, -1 the wire */
void trace_hpd_force(uint32 inst, int how);
/* P3.2a plan-detect: writes [from, to) outside GATE_DDC's classes, each reported; their count */
uint32 trace_ddc_report(uint32 from, uint32 to, const char* s);

uint32 trace_seq(void);
/* a load refused after gated writes: the trace ring freed */
void trace_free(void);
/* reports the writes since seq: totals, refused per register (with caller), SMU messages */
void trace_report(uint32 since, bool list);
/* the trace device: fixed-width lines of every kept write (user buffer) */
size_t trace_read(off_t pos, void* buf, size_t len);
/* GATE_OPEN writes refused by the deny list (P1c.2b); GATE_COMMIT hard-deny hits */
uint32 trace_deny_hits(void);
/* the lit link's DIG (adopt_boot at load): the deny, same-value and stereosync rules follow it */
void trace_lit(uint32 dig);
/* P1d.2 GATE_COMMIT: reset before a commit (or plan) stage of the adopted mode (its pixel
 * clock sets the DMUB and SMU allowlists); abort refuses every later write */
void trace_commit_begin(uint32 clock_khz);
/* DMUB commands refused since trace_commit_begin; after one under GATE_COMMIT the inbox
 * stays closed until reboot */
uint32 trace_dmub_refused(void);
/* DMUB VBIOS (type 128) commands since trace_commit_begin, allowed or refused */
uint32 trace_dmub_vbios(void);
/* the DMUB allowlist on recorded words and the lit-relative ranges (no GPU access) */
void trace_selftest(void);
void trace_commit_abort(const char* why);
/* P1d.3: DCN_STAGE_PLANE reached; the plane budget, SMU allowlist and NOTIFY_CLOCKS open */
void trace_commit_plane(void);
/* P1d.3 revert: one write past the gate (safe in a timer hook), traced as "revert" */
void host_revert_wr32(uint32 dword, uint32 v);
/* writes [from, to) classified as GATE_COMMIT would (GATE_PLAN entries: simulated);
 * true when nothing would be or was refused on the lit path */
bool trace_commit_report(uint32 from, uint32 to, const char* s);
/* P2b.3b: GATE_MODESET (and a GATE_PLAN dry plan) for the scope's head; resets as
 * trace_commit_begin. Clean: nothing refused, no abort, no DMUB command refused */
struct gm_scope;
void trace_modeset_begin(const struct gm_scope* s);
bool trace_modeset_clean(void);
/* a dry plan's writes [from, to) classified as GATE_MODESET would (simulated old values) */
bool trace_modeset_report(uint32 from, uint32 to, const char* s);
/* P2c GATE_CURSOR: one cursor call (gate_cursor.c); quiet: a position call, its allowed writes
 * counted, not kept in the ring; refuse: fail_at cursor-refuse (the first attribute call over a
 * shown cursor), the first write after DC's MPC lock is refused. End: false when a write or DMUB command was refused (the call aborted; the
 * MPC lock and both enables put back); *writes the call's, *dmub a DMUB refusal */
void trace_cursor_begin(uint64 mc_base, bool quiet, bool refuse);
bool trace_cursor_end(uint32* writes, bool* dmub);
/* the cursor surface is forgotten (reset, lost): an enable needs a new address first */
void trace_cursor_forget(void);
/* P2c.1 cursor-plan, under GATE_PLAN: on, the cursor class's dropped writes read back as written
 * and every DMUB command refused and counted (plan_dmub, since load); the report classifies the
 * writes [from, to) as GATE_CURSOR would (one call each) and returns refused + SMU messages */
void trace_cursor_plan(bool on);
uint32 trace_cursor_plan_dmub(void);
uint32 trace_cursor_plan_report(uint32 from, uint32 to, const char* s, uint64 mc_base);
/* dcn_host_ops.dmub_cmd: the commit's DMUB command allowlist */
void host_dmub_cmd(void* h, const uint32* cmd);

/* shim_impl.c: DC "REG_WAIT timeout" warnings seen */
uint32 hdcn_regwait_timeouts(void);

/* psp.c: the firmware loading phase (P1b S0/S1) */
struct p1a_gate;
bool psp_prepare(void);
bool psp_checks(struct p1a_gate* g);
/* with gHost.gfx also 3D S2-S4 in the same PSP session (GFX parts, AUTOLOAD_RLC, then the
 * DMCUB; EnableGfxImu; the bootload poll); a 3D failure only clears gHost.gfx */
status_t psp_load_dmcub(void);
/* gfx.c, at load on a 780M relative: the chip's IP discovery table is the 780M's (g3i_disc_same_chip);
 * false: the reasons reported */
bool gfx_same_chip(void);
/* gfx.c: 3D S5-S8 after S4 passed; false with *why: psp.c stops the 3D path */
bool gfx_rings(const char** why);
/* gfx.c 3.2: the IH ring and its interrupt stay up after S8 passed; stop disables the ring and
 * removes the handler (any failure, unload; idempotent); report: the "ih" command's counters */
void gfx_ih_stop(const char* s);
void gfx_ih_report(void);
/* gfx.c step 3: the CP gfx ring 0 and SDMA0 queue 0 stay live after S7/S8; stop: wait for them
 * (bounded), halt them (unload, idempotent); test: the dev command gpu3d-ring <n> (n WRITE_DATA-IB
 * + fence jobs on each ring back to back) */
void gfx_engines_stop(const char* s);
status_t gfx_run_test(uint32 n);
/* gfx.c steps 4-5: a kernel job on the live gfx ring (WRITE_DATA v to the VMID-0 MC address mc (0: a
 * scratch dword of the write-back page), then
 * the 64-bit fence, INT_SEL 2 with intr); *seq its fence value; arg goes to gpu3d_kjob_done once the
 * fence reached it (the IH bottom half: irq true on the CP EOP IV, false from its 1 ms poll or the
 * unload). B_NO_INIT: the ring is not live; B_BUSY: gpu3d-ring runs or 64 jobs are pending;
 * B_NOT_ALLOWED: a job hung (gfx_ring_hang). wait: for ring space (bounded, B_TIMED_OUT), else
 * B_WOULD_BLOCK at once (the step 7 scheduler) */
status_t gfx_kjob(uint64 mc, uint32 v, bool intr, bool wait, void* arg, uint64* seq);
void gpu3d_kjob_done(void* arg, bool irq);
/* step 6: a job in a client VM (gpu3d_ring.h struct gpu3d_vmjob: the PT base write and flush when
 * pt_base != 0, then the IBs at its VMID), retired as gfx_kjob's; the errors and wait as there */
struct gpu3d_vmjob;
status_t gfx_vmjob(const struct gpu3d_vmjob* j, bool wait, void* arg, uint64* seq);
/* step 7: the job at seq timed out (logged with CP_STAT/GRBM_STATUS): no job is emitted (B_NOT_ALLOWED,
 * gpu3d-ring refused) until the fence passes it or gfx_reset passes; done: the fence passed seq */
void gfx_ring_hang(uint64 seq);
bool gfx_seq_done(uint64 seq);
/* step 9 L1: soft-reset the CP/GFX and bring gfx ring 0 up again as S7 did (the caller holds sEmitLock,
 * no sLock); true: the ring tests passed, the fence is at the last seq emitted and every pending kernel
 * job went to gpu3d_kjob_done; false: the ring is dead (L3), nothing pending was completed */
bool gfx_reset(void);
/* step 10: SDMA0 queue 0 at run time, as the gfx ring above. sdma_vmjob: one SUBMIT job (gpu3d_sdma_vmjob; j
 * NULL: no IB), never waits for space (B_WOULD_BLOCK), retired on the SDMA trap IV or the 1 ms poll through
 * gpu3d_kjob_done; B_NO_INIT also once sdma_reset failed. sdma_reset: SDMA0 soft reset and S8 again (the
 * caller holds sEmitLock, no sLock); false: the queue is dead, the gfx ring is not affected */
status_t sdma_vmjob(const struct gpu3d_vmjob* j, void* arg, uint64* seq);
void sdma_ring_hang(uint64 seq);
bool sdma_seq_done(uint64 seq);
bool sdma_reset(void);
/* step 13 C2-C4: the compute ring (MEC ME1 pipe 0 queue 0, gpu3d_user_compute), as SDMA0 queue 0 above: cmp_vmjob
 * one SUBMIT job (gpu3d_cmp_vmjob; j NULL: no IB), cmp_kjob a kernel WRITE_DATA of v to the ring's scratch dword
 * (cmp_scratch reads it; the gpu3d-cmp loop); never wait for space (B_WOULD_BLOCK); the caller holds gpu3d_emit_lock (the wptr kick selects
 * the HQD's bank); retired on the ME1 EOP IV or the 1 ms poll through gpu3d_kjob_done; B_NO_INIT when the ring is
 * not live (setting off, bring-up failed, or dead after an L1). Its reset is gfx_reset (D20: the whole CP), which
 * loads the HQD again; live: up and not dead */
status_t cmp_vmjob(const struct gpu3d_vmjob* j, void* arg, uint64* seq);
status_t cmp_kjob(uint32 v, void* arg, uint64* seq);
uint32 cmp_scratch(void);
void cmp_ring_hang(uint64 seq);
/* 0.3.0-23: CP_HQD_ERROR of the compute HQD (0: none, or not up; under gpu3d_emit_lock), and the stop's report */
uint32 cmp_hqd_error(void);
void cmp_ring_stopped(uint32 err);
bool cmp_seq_done(uint64 seq);
bool cmp_live(void);
/* step 6: GCVM_L2_PROTECTION_FAULT_STATUS (the dummy read first) and, when it is not 0, the fault
 * decoded, cleared and handed to gpu3d_vm_fault (the polled fallback of the IH handler) */
uint32 gfx_vm_fault_status(void);
void gfx_vm_fault_poll(void);
/* gpu3d_dev.c: a GFXHUB fault of vmid at addr (iv: from the IH, else polled): its client FAULTED */
void gpu3d_vm_fault(uint32 vmid, uint64 addr, uint32 status, bool write, bool iv);
/* gpu3d_dev.c (docs/3D-KERNEL-INTERFACE.md step 2): the 3D node gpu/radeon_dcn_<bdf>. publish: after
 * S0-S9 passed (psp.c), rescans this driver's devices; node: its devfs name (NULL before); find:
 * its hooks for that name */
void gpu3d_publish(void);
const char* gpu3d_node(void);
device_hooks* gpu3d_find(const char* name);
/* steps 4-7: the dev commands gpu3d (counters), gpu3d-fence, gpu3d-bo, gpu3d-vm, gpu3d-client (the box
 * tests, gpu3d_dev.c); B_DEV_INVALID_IOCTL: not one of them. free: the scheduler and the heap at unload */
status_t gpu3d_command(const char* cmd);
void gpu3d_free(void);
/* step 13 C0/C1: gfx.c's HQD bank batches take the scheduler's emit lock (false: no scheduler); cmp_reset: the
 * L1 reset (gfx_reset) under it, refused (B_BUSY) while a 3D client is open */
bool gpu3d_emit_lock(bool on);
status_t gpu3d_cmp_reset(void);
/* gfx.c step 13 C0/C1 dev commands: "cmp-survey", "cmp-ring <n> <wptr|poll1|poll>", "cmp-reset";
 * B_DEV_INVALID_IOCTL: not one of them */
status_t gfx_cmp_command(const char* cmd);
void psp_ring_stop(const char* s);
void psp_free(void);

/* probe.c: read-only connector probe (VBIOS object table + DIG/HPD state) */
void probe_connectors(void);

/* worker.c self-test (P1c.1c, no GPU access) */
void worker_selftest(void);

/* scanout.c: host-owned scanout surfaces, VRAM [8 MiB, 64 MiB) (P1d plan 5.2, 7.2) */
bool scanout_valid(const dcn_surface* s);
/* P2a variant S: scanout_valid also accepts exactly this surface (NULL: none) */
void scanout_adopt(const dcn_surface* s);
bool scanout_buffer(int i, uint32 width, uint32 height, dcn_surface* s);
/* P1d.3: A (and B, P1d.4) <- GOP copy + static marker via write-combined BAR0; false
 * unless read back ok. With b the mapping stays for scanout_bar until scanout_release */
bool scanout_fill(uint64 bar0, uint64 bar0Size, const dcn_surface* gop, const dcn_surface* a,
	const dcn_surface* b);
/* P1d.4 flip test (plan 5.3): a full-height grey bar stepping across the image */
#define SCANOUT_BAR_W		64
#define SCANOUT_BAR_STEP	8
uint32 scanout_bar_x(uint32 k, uint32 width);	/* flip k's bar x (ping-pong) */
void scanout_bar(int i, uint32 x);		/* buffer i (0 A, 1 B) gets its bar at x */
void scanout_release(void);
void scanout_selftest(void);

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
