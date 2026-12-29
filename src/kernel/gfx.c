/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (the bring-up sequences follow Linux's gfx_v11_0.c, gfxhub_v3_0.c, gmc_v11_0.c, sdma_v6_0.c and ih_v6_0.c)
 *
 * 3D stages S5-S9 (docs/3D-BRINGUP-SEQUENCE.md 3), run by psp.c right after S4 passed, only with
 * the setting gfx_bringup: the GFXHUB (S5, GATE_GC_HUB), the golden registers and constants (S6,
 * GATE_GC), the register-only CP gfx ring with its ring and IB tests (S7, GATE_GC_RING), SDMA0
 * queue 0 with its ring and IB tests (S8, GATE_SDMA). Every poll is bounded (100 ms, Linux's
 * usec_timeout, amdgpu.h:278); a failure returns false and psp.c stops the 3D path only (the
 * display was loaded before any of this, and no stage may write a display register).
 *
 * End state after a failure: the CP PFP/ME halted again (CP_ME_CNTL 0x15000000, as the firmware
 * left it; gfx_v11_0_cp_gfx_enable(false)) and MEC ME1 halted again (CP_MEC_CNTL 0x40000000 as
 * found), ring 0 still programmed, and SDMA0 queue 0 disabled (RB_ENABLE/IB_ENABLE 0) with the F32
 * halted (sdma_v6_0_enable(false), sdma_v6_0.c:440-466). After a pass (phase 3.4 step 3) the CP gfx
 * ring 0 (with MEC ME1) and SDMA0 queue 0 stay running with the EOP (step 4) and trap (step 10) enables on; the
 * run-time path at the end of this file uses them, and gfx_engines_stop halts them the same way
 * at unload. The GFXHUB stays programmed.
 * S7 and S8 pass only with GCVM_L2_PROTECTION_FAULT_STATUS still 0 after every step (fault_ok).
 *
 * Phase 3.2 (S9.ih, GATE_IH) runs between S6 and S7: IH ring 0 and its MSI (or INTx) handler. The
 * S7 IB test's RELEASE_MEM then requests the CP EOP interrupt and the S8 IB test's fence is
 * followed by an SDMA TRAP; each test passes only if its IV is decoded within 100 ms. The EOP and
 * trap enables are cleared again with the halts; the IH ring and handler stay up after a pass
 * (gfx_ih_stop on any failure and at unload). The display's vblank polling is not touched.
 *
 * Linux citations: 65e4fd94, drivers/gpu/drm/amd/amdgpu/.
 */
#include "host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx_ring.h"
#include "gpu3d_ring.h"

#define WAIT_US		100000	/* usec_timeout (amdgpu.h:278) */
#define SEQ		1	/* the one fence value each IB test waits for */
/* GCVM_L2_CNTL fields gfxhub_v3_0_init_cache_regs sets, and their values */
#define L2_MASK		(0x1 | 0x2 | 0x100 | 0x800 | 0x40000 | 0x180000 | 0x3e00000)
#define L2_WANT		(0x1 | 0x800 | 1u << 19)

static int sW;
static bool sFault;
/* step 9: gfx_reset runs cp_halt and the S7 sequence at run time: every write through host_run_wr32
 * (RUN_RESET), gHost.gate (the display threads') untouched, only failures and changed state logged */
static bool sReset;
static int sResetCls = RUN_RESET;	/* step 10: RUN_SDMA_RESET while sdma_reset runs S8 */
/* step 3: the rings after S7/S8 passed (live: running, not halted) */
static struct gpu3d_ring sGfx, sSdma, sCmp;	/* sCmp: step 13, MEC ME1 pipe 0 queue 0 (C1 dev ring, C2 compute ring) */
static bool sCpLive, sSdmaLive;
static uint32 sPkt[GFX_CSB_DWORDS + 256];	/* packet staging: the clear state + its pad */
static volatile bool sCmpUp;	/* step 13 C1: the compute HQD is active (gfx_reset clears it) */
/* step 13 C2: the compute ring is live (gpu3d_user_compute: brought up after S8 and again by every L1, cmp_up);
 * a failed bring-up after an L1 leaves it off for good (engine COMPUTE dead) */
static bool sCmpLive;
static bool cmp_up(const char* s);

static uint32
rd(uint32 off)
{
	return host_rd32(&gHost, off / 4);
}

static uint64
win_mc(uint32 off)
{
	return gHost.fb_mc_base + GFX_CARVE_OFFSET + off;
}

static uint64
win_pa(uint32 off)	/* amdgpu_gmc_vram_mc2pa: the carve-out's system physical alias */
{
	return gHost.carve_phys - CARVE_OFFSET + GFX_CARVE_OFFSET + off;
}

static volatile uint32*
win(uint32 off)
{
	return (volatile uint32*)(gHost.gfx_carve + off);
}

static volatile uint32*
wb(uint32 slot)
{
	return win(gfx_layout[GFX_SLOT_WB].off + slot);
}

static uint64
wb_mc(uint32 slot)
{
	return win_mc(gfx_layout[GFX_SLOT_WB].off + slot);
}

/* one gated write, logged with the value before and the read-back; a refusal is a fault, and so
 * is a verified write that did not stick (mask: the bits that must read back) */
static void
w(const char* s, const char* name, uint32 off, uint32 v, uint32 mask)
{
	uint32 old = rd(off), done = gHost.writes_done;
	bool refused;
	if (sReset)
		refused = !host_run_wr32(sResetCls, off / 4, ~0u, v);
	else {
		host_wr32(&gHost, off / 4, v, "gfx");
		refused = gHost.writes_done == done;
	}
	uint32 now = rd(off);
	bool ok = !refused && (now & mask) == (v & mask);
	sW++;
	if (!sReset || !ok)
		report("%s W%02d %s [0x%05x] 0x%08x -> 0x%08x, reads 0x%08x%s\n", s, sW, name, off, old, v,
			now, refused ? " REFUSED" : !ok ? " DID NOT STICK" : mask == 0 ? " (not verified)" : "");
	sFault |= !ok;
}

/* the stage's gate, never while gfx_reset runs (the display threads own gHost.gate then) */
static void
gate(int g)
{
	if (!sReset)
		gHost.gate = g;
}
#define W(s, reg, v)		w(s, #reg, reg, v, 0xffffffffu)
#define W_NV(s, reg, v)		w(s, #reg, reg, v, 0)	/* action / pointer registers */

/* read-compare: only bits in mask that differ from val are written (soc15 RMW rule) */
static void
set(const char* s, const char* name, uint32 off, uint32 mask, uint32 val)
{
	uint32 old = rd(off), want = (old & ~mask) | (val & mask);
	if (old == want) {
		if (!sReset)
			report("%s     %s [0x%05x] 0x%08x already as Linux sets it: not written\n", s, name, off,
				old);
		return;
	}
	if (sReset)	/* state the reset changed, or the sequence's own enables: named */
		report("%s     %s [0x%05x] 0x%08x -> 0x%08x\n", s, name, off, old, want);
	w(s, name, off, want, mask);
}
#define SET(s, reg, mask, val)	set(s, #reg, reg, mask, val)

static bool
poll(uint32 off, uint32 mask, uint32 want, uint32* last, bigtime_t* dt)
{
	bigtime_t t0 = system_time();
	for (;;) {
		*last = rd(off);
		*dt = system_time() - t0;
		if ((*last & mask) == want)
			return true;
		if (*dt > WAIT_US || *last == 0xffffffff)
			return false;
		snooze(10);
	}
}

static bool
poll_mem(volatile uint32* p, uint32 want, uint32* last, bigtime_t* dt)
{
	bigtime_t t0 = system_time();
	for (;;) {
		*last = *p;
		*dt = system_time() - t0;
		if (*last == want)
			return true;
		if (*dt > WAIT_US)
			return false;
		snooze(10);
	}
}

static bool
zero(const char* s, uint32 off, uint32 len)
{
	volatile uint32* p = win(off);
	uint32 bad = 0;
	for (uint32 i = 0; i < len / 4; i++)
		p[i] = 0;
	for (uint32 i = 0; i < len / 4; i++)
		bad += p[i] != 0;
	report("%s: zeroed window 0x%x+0x%x (VRAM 0x%llx), read back %s\n", s, off, len,
		(unsigned long long)(GFX_CARVE_OFFSET + off), bad ? "MISMATCH" : "ok");
	return bad == 0;
}

/* n dwords of p into the ring at dword wptr (monotonic; wrapped at the 8 KiB ring as the CP does) */
static void
ring_copy(uint32 slot, uint32 wptr, const uint32* p, uint32 n)
{
	volatile uint32* r = win(gfx_layout[slot].off);
	for (uint32 i = 0; i < n; i++)
		r[(wptr + i) % (GFX_RING_BYTES / 4)] = p[i];
}

static void
ring_put(uint32 slot, uint32 wptr, uint32 n)
{
	ring_copy(slot, wptr, sPkt, n);
}

/* read only: where the CP fetches its microcode and what it is doing (S7 diagnosis) */
static void
cp_dump(const char* s)
{
	static const struct { const char* name; uint32 off; } kCp[] = {
		{ "CP_PFP_IC_BASE_LO", 0x3e100 }, { "CP_PFP_IC_BASE_HI", 0x3e104 },
		{ "CP_PFP_IC_BASE_CNTL", 0x3e108 }, { "CP_ME_IC_BASE_LO", 0x3e110 },
		{ "CP_ME_IC_BASE_HI", 0x3e114 }, { "CP_ME_IC_BASE_CNTL", 0x3e118 },
		{ "CP_PFP_INSTR_PNTR", 0x08694 }, { "CP_ME_INSTR_PNTR", 0x08698 },
		{ "CP_PFP_HEADER_DUMP", 0x08688 }, { "CP_ME_HEADER_DUMP", 0x08684 },
		{ "CP_STAT", CP_STAT_REG }, { "CP_BUSY_STAT", 0x0867c }, { "CP_STALLED_STAT1", 0x08674 },
		{ "CP_STALLED_STAT2", 0x08678 }, { "CP_STALLED_STAT3", 0x08670 },
		{ "CP_CPF_STATUS", 0x0821c }, { "CP_CPF_BUSY_STAT", 0x08220 },
		{ "CP_CPF_STALLED_STAT1", 0x08224 }, { "CP_GFX_ERROR", 0x0c0ec }, { "GRBM_STATUS2", 0x08008 },
		{ "RLC_SRM_CNTL", RLC_SRM_CNTL }, { "RLC_GPM_STAT", 0x3b9ac },
		{ "GCVM_FAULT_STATUS", GCVM_L2_PROTECTION_FAULT_STATUS }, { "MMVM_FAULT_STATUS", 0x69c30 },
		{ "RLC_STAT", 0x3b010 }, { "RLC_SAFE_MODE", 0x2a600 }, { "RLC_CP_SCHEDULERS", 0x2a628 },
		{ "RLC_CSIB_ADDR_LO", RLC_CSIB_ADDR_LO }, { "RLC_CSIB_LENGTH", RLC_CSIB_LENGTH },
		{ "CP_RB_WPTR_POLL_CNTL", 0x08708 }, { "CP_RB0_WPTR", CP_RB0_WPTR },
		{ "CP_GFX_MQD_BASE_ADDR", 0x0c378 }, { "CP_GFX_MQD_BASE_ADDR_HI", 0x0c37c },
		{ "CP_GFX_MQD_CONTROL", 0x0c3e8 }, { "CP_GFX_HQD_ACTIVE", 0x0c380 },
		{ "CP_GFX_HQD_BASE", 0x0c398 }, { "CP_MQD_BASE_ADDR", 0x0c824 },
	};
	for (size_t i = 0; i < sizeof(kCp) / sizeof(kCp[0]); i++)
		report("%s: %-22s [0x%05x] 0x%08x\n", s, kCp[i].name, kCp[i].off, rd(kCp[i].off));
}

/*
 * S5 (spec 5.4, 9.2): gfxhub_v3_0_gart_enable (gfxhub_v3_0.c:357-390), set_fault_enable_default
 * (414-450), then a TLB flush of VMID 0 on invalidate engine 17 (gmc_v11_0.c:224-318; the GFXHUB
 * uses no semaphore, gmc_v11_0.c:198-203). Read-compare first: the IMU already set the FB
 * location, FB offset and the aperture's low end (gfx-survey-haiku780-s4.txt); those are left.
 *
 * VMID 0 and the carve-out: every ring, IB and write-back slot here is an FB (VRAM) MC address in
 * [fb_start, fb_end], which the system aperture covers (LOW/HIGH = fb_start >> 18 / fb_end >> 18,
 * gfxhub_v3_0.c:161-165) and, with SYSTEM_ACCESS_MODE 3 (gfxhub_v3_0.c:196), is translated by
 * the FB aperture (FB_LOCATION/FB_OFFSET), not by a page table: Linux itself hands VMID-0 engines
 * plain VRAM MC addresses (the gfx MQDs, amdgpu_gfx.c:420-431; the RLC buffers, amdgpu_rlc.c:98,
 * 136, 163) and maps only GTT through the GART. So no PTE is needed. Context 0 is still enabled
 * as Linux does, over a 2 MiB GART range outside the aperture whose table is all invalid, so a
 * stray address faults to the dummy page instead of reaching system memory; the table base is its
 * physical address | VALID (amdgpu_gmc_pd_addr, amdgpu_gmc.c:142-157; gmc_v11_0.c:449-455).
 */
static bool
gfx_hub(void)
{
	const char* s = "S5.hub";
	uint32 v;
	bigtime_t dt = 0;
	uint32 fbBase = rd(0x0a360), fbTop = rd(GCMC_VM_FB_LOCATION_TOP), fbOff = rd(0x0a01c);
	report("%s: GCMC FB_LOCATION 0x%08x-0x%08x FB_OFFSET 0x%08x (MMHUB: base MC 0x%llx)\n", s,
		fbBase, fbTop, fbOff, (unsigned long long)gHost.fb_mc_base);
	if (fbBase != gHost.fb_mc_base >> 24 || fbTop < fbBase || fbTop == 0xffffffff
		|| (uint64)fbOff << 24 != gHost.carve_phys - CARVE_OFFSET) {
		report("%s: the IMU did not set the GFXHUB FB location as the MMHUB's (Appendix B S5);"
			" not programmed\n", s);
		return false;
	}
	uint64 fbEnd = (uint64)fbTop << 24 | 0xffffff;
	uint32 first = gfx_layout[GFX_SLOT_PT].off;
	if (!zero("S5.hub", first, GFX_WIN_USED - first))
		return false;
	uint64 pt = win_pa(gfx_layout[GFX_SLOT_PT].off) | 1, scratch = win_pa(gfx_layout[GFX_SLOT_SCRATCH].off);
	uint64 dummy = win_pa(gfx_layout[GFX_SLOT_DUMMY].off);
	report("%s: context0 table PA 0x%llx (PDE 0x%llx), GART 0x%llx-0x%llx, default page PA 0x%llx,"
		" fault page PA 0x%llx\n", s, (unsigned long long)(pt & ~1ull), (unsigned long long)pt,
		GFX_GART_START, GFX_GART_END, (unsigned long long)scratch, (unsigned long long)dummy);
	gHost.gate = GATE_GC_HUB;
	sFault = false;
	/* init_gart_aperture_regs (gfxhub_v3_0.c:133-148) */
	SET(s, GCVM_CONTEXT0_PT_BASE_LO32, ~0u, (uint32)pt);
	SET(s, GCVM_CONTEXT0_PT_BASE_HI32, ~0u, (uint32)(pt >> 32));
	SET(s, GCVM_CONTEXT0_PT_START_LO32, ~0u, (uint32)(GFX_GART_START >> 12));
	SET(s, GCVM_CONTEXT0_PT_START_HI32, ~0u, (uint32)(GFX_GART_START >> 44));
	SET(s, GCVM_CONTEXT0_PT_END_LO32, ~0u, (uint32)(GFX_GART_END >> 12));
	SET(s, GCVM_CONTEXT0_PT_END_HI32, ~0u, (uint32)(GFX_GART_END >> 44));
	/* init_system_aperture_regs (150-185): AGP off (agp_start 0xffffffffffff, end 0) */
	SET(s, GCMC_VM_AGP_BASE, ~0u, 0);
	SET(s, GCMC_VM_AGP_BOT, ~0u, 0xffffff);
	SET(s, GCMC_VM_AGP_TOP, ~0u, 0);
	SET(s, GCMC_VM_SYSTEM_APERTURE_LOW_ADDR, ~0u, (uint32)(gHost.fb_mc_base >> 18));
	/* the IMU left 0x0800003f (spec 5.3); Linux's fb_end >> 18 keeps the aperture to the FB */
	SET(s, GCMC_VM_SYSTEM_APERTURE_HIGH_ADDR, ~0u, (uint32)(fbEnd >> 18));
	SET(s, GCMC_VM_SYSTEM_APERTURE_DEFAULT_LSB, ~0u, (uint32)(scratch >> 12));
	SET(s, GCMC_VM_SYSTEM_APERTURE_DEFAULT_MSB, ~0u, (uint32)(scratch >> 44));
	SET(s, GCVM_L2_PROTECTION_FAULT_DEFAULT_LO32, ~0u, (uint32)(dummy >> 12));
	SET(s, GCVM_L2_PROTECTION_FAULT_DEFAULT_HI32, ~0u, (uint32)(dummy >> 44));
	/* ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY, ENABLE_RETRY_FAULT_INTERRUPT */
	SET(s, GCVM_L2_PROTECTION_FAULT_CNTL2, 3u << 18, 3u << 18);
	/* init_tlb_regs (188-206): ENABLE_L1_TLB, SYSTEM_ACCESS_MODE 3, ADVANCED_DRIVER_MODEL,
	 * UNMAPPED_ACCESS 0, ECO_BITS 0, MTYPE UC (3) */
	SET(s, GCMC_VM_MX_L1_TLB_CNTL, 0x3fff, 0x1 | 0x18 | 0x40 | 3u << 11);
	/* init_cache_regs (208-256): ENABLE_L2_CACHE, no fragment processing, default page out to
	 * system memory, TAG_GENERATION 0, PDE_FAULT_CLASSIFICATION 0, CONTEXT1_IDENTITY_ACCESS_MODE 1,
	 * IDENTITY_MODE_FRAGMENT_SIZE 0 */
	SET(s, GCVM_L2_CNTL, L2_MASK, L2_WANT);
	W_NV(s, GCVM_L2_CNTL2, rd(GCVM_L2_CNTL2) | 3);	/* INVALIDATE_ALL_L1_TLBS | INVALIDATE_L2_CACHE */
	/* defaults 0x80120007 / 0xc1 / 0x3fe0 with BANK_SELECT 9, BIGK 6 / TAP_*_PHYSICAL 0 / SMALLK 0 */
	SET(s, GCVM_L2_CNTL3, ~0u, (0x80120007u & ~0x3fu & ~0xf8000u) | 9 | 6u << 15);
	SET(s, GCVM_L2_CNTL4, ~0u, 0xc1u & ~0xc0u);
	SET(s, GCVM_L2_CNTL5, ~0u, 0x3fe0u & ~0x1fu);
	/* enable_system_domain (258-268): ENABLE_CONTEXT 1, PAGE_TABLE_DEPTH 0, RETRY 0 */
	SET(s, GCVM_CONTEXT0_CNTL, 0x87, 0x1);
	/* disable_identity_aperture (270-291) */
	SET(s, GCVM_L2_CONTEXT1_IDENTITY_LOW_LO32, ~0u, 0xffffffff);
	SET(s, GCVM_L2_CONTEXT1_IDENTITY_LOW_HI32, ~0u, 0xf);
	SET(s, GCVM_L2_CONTEXT1_IDENTITY_HIGH_LO32, ~0u, 0);
	SET(s, GCVM_L2_CONTEXT1_IDENTITY_HIGH_HI32, ~0u, 0);
	SET(s, GCVM_L2_CONTEXT_IDENTITY_PHYS_LO32, ~0u, 0);
	SET(s, GCVM_L2_CONTEXT_IDENTITY_PHYS_HI32, ~0u, 0);
	/* step 6: setup_vmid_config (295-333) for VMIDs 1-15 (D12: all to graphics, no KFD half):
	 * gfx_ring.h GCVM_CTX_CNTL (depth 3 = num_level, gmc_v11_0.c:795; RETRY 0 = !noretry, Linux's
	 * default for GC >= 10.1, amdgpu_gmc.c:1117-1129: a faulting access gets a no-retry XNACK and
	 * completes, the engine does not stall; the interrupt bits of amdgpu_gmc_set_vm_fault_masks,
	 * amdgpu_gmc.c:1135-1157, gfxhub_v3_0.c:497-503), START 0, END max_pfn - 1. The PT bases are
	 * written by the gfx ring when a VMID is bound (spec 6.3). program_invalidation (336-346): engine
	 * 17 (the CPU flush of VMID 0 here) and engine 0 (gfx ring 0's: the first engine of
	 * AMDGPU_VMHUB_INV_ENG_BITMAP 0x1fff3, amdgpu_gmc.c:647-690) */
	for (uint32 i = 0; i < 15; i++) {
		char n[48];
		snprintf(n, sizeof(n), "GCVM_CONTEXT%u_CNTL", i + 1);
		set(s, n, GCVM_CONTEXT1_CNTL + 4 * i, GCVM_CTX_MASK, GCVM_CTX_CNTL);
		snprintf(n, sizeof(n), "GCVM_CONTEXT%u_PT_START_LO32", i + 1);
		set(s, n, GCVM_CONTEXT1_PT_START_LO32 + 8 * i, ~0u, 0);
		snprintf(n, sizeof(n), "GCVM_CONTEXT%u_PT_START_HI32", i + 1);
		set(s, n, GCVM_CONTEXT1_PT_START_LO32 + 8 * i + 4, ~0u, 0);
		snprintf(n, sizeof(n), "GCVM_CONTEXT%u_PT_END_LO32", i + 1);
		set(s, n, GCVM_CONTEXT1_PT_END_LO32 + 8 * i, ~0u, 0xffffffff);
		snprintf(n, sizeof(n), "GCVM_CONTEXT%u_PT_END_HI32", i + 1);
		set(s, n, GCVM_CONTEXT1_PT_END_LO32 + 8 * i + 4, ~0u, 0xf);	/* (2^36 - 1) >> 32 */
	}
	SET(s, GCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32, ~0u, 0xffffffff);
	SET(s, GCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32, ~0u, 0x1f);
	SET(s, GCVM_INVALIDATE_ENG0_ADDR_RANGE_LO32, ~0u, 0xffffffff);
	SET(s, GCVM_INVALIDATE_ENG0_ADDR_RANGE_HI32, ~0u, 0x1f);
	SET(s, GCVM_INVALIDATE_ENG1_ADDR_RANGE_LO32, ~0u, 0xffffffff);	/* step 10: the SDMA ring's engine */
	SET(s, GCVM_INVALIDATE_ENG1_ADDR_RANGE_HI32, ~0u, 0x1f);
	SET(s, GCVM_INVALIDATE_ENG2_ADDR_RANGE_LO32, ~0u, 0xffffffff);	/* step 13: the compute ring's engine */
	SET(s, GCVM_INVALIDATE_ENG2_ADDR_RANGE_HI32, ~0u, 0x1f);
	/* set_fault_enable_default(true) (414-450): CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE; the eleven
	 * *_FAULT_ENABLE_DEFAULT bits (2-12) on, CRASH_ON_(NO_)RETRY_FAULT (30, 31) off */
	SET(s, CP_DEBUG, 1u << 15, 1u << 15);
	SET(s, GCVM_L2_PROTECTION_FAULT_CNTL, 0x1ffcu | 3u << 30, 0x1ffc);
	if (sFault)
		goto out;
	/* flush VMID 0, type 0: PER_VMID_INVALIDATE_REQ 1, INVALIDATE_L2_PTES/PDE0/PDE1/PDE2/L1_PTES
	 * (gfxhub_v3_0_get_invalidate_req, gfxhub_v3_0.c:54-72) = 0x00f80001 */
	W_NV(s, GCVM_INVALIDATE_ENG17_REQ, 0x00f80001);
	bool ack = poll(GCVM_INVALIDATE_ENG17_ACK, 1, 1, &v, &dt);
	report("%s: TLB flush VMID 0 (engine 17): ACK %s after %lld us, 0x%08x\n", s,
		ack ? "ok" : "TIMEOUT", (long long)dt, v);
	sFault |= !ack;
	uint32 ctx = rd(GCVM_CONTEXT0_CNTL), l1 = rd(GCMC_VM_MX_L1_TLB_CNTL), l2 = rd(GCVM_L2_CNTL);
	uint32 pf = rd(GCVM_L2_PROTECTION_FAULT_STATUS);
	bool b = (ctx & 0x87) == 1 && (l1 & 0x3fff) == 0x1859 && (l2 & L2_MASK) == L2_WANT && pf == 0;
	report("%s: Appendix B: CONTEXT0_CNTL 0x%08x, L1_TLB 0x%08x, L2_CNTL 0x%08x, FAULT_STATUS 0x%08x:"
		" %s\n", s, ctx, l1, l2, pf, b ? "S5 PASS" : "S5 FAIL");
	sFault |= !b;
out:
	gHost.gate = GATE_DMUB;
	return !sFault;
}

/*
 * Phase 3.4 step 11 (GPU3D_AMDGPU_INFO DEV_INFO, docs/3D-KERNEL-INTERFACE.md 4.3), at the end of S6 while
 * nothing runs on the GC: (1) the IP discovery binary, read as amdgpu_discovery_init reads it, from VRAM
 * (RCC_CONFIG_MEMSIZE << 20) - 64 KiB (amdgpu_discovery.c:340-342) through MM_INDEX/MM_INDEX_HI/MM_DATA
 * (amdgpu_device_mm_access, amdgpu_device.c:725-750; the CPU alias of that range reads all-ones, PSP
 * firewall), under GATE_VRAM_IDX, checked by g3i_disc_parse; (2) the registers gfx_v11_0_constants_init
 * reads (setup_rb, get_cu_info per SE/SA through GRBM_GFX_INDEX, get_tcc_info, TA_CNTL2;
 * gfx_v11_0.c:2082-2246, 7365-7446), the select left at broadcast as get_cu_info leaves it; (3) the
 * VBIOS clocks, the DMCUB version and PCI. A discovery failure is logged and only leaves gHost.g3.disc/regs
 * false (DEV_INFO answers B_NO_INIT); the 3D path goes on. A refused GRBM_GFX_INDEX write fails S6 as any.
 * Byte offsets: gc_11_0_0_offset.h dword + GC segment (BASE_IDX 0 0x1260, 1 0xa000), * 4; nbio_7_7_0
 * regRCC_DEV0_EPF0_0_RCC_CONFIG_MEMSIZE (nbio_v7_7.c:61) dword 0xde3 (seg 2 0xd20 + 0xc3).
 */
#define CC_GC_SHADER_ARRAY_CONFIG	0x089bc	/* 0x100f, 0 */
#define GC_USER_SHADER_ARRAY_CONFIG	0x3ee40	/* 0x5b90, 1 */
#define CC_GC_SA_UNIT_DISABLE		0x08924	/* 0x0fe9, 0 */
#define GC_USER_SA_UNIT_DISABLE		0x3ee48	/* 0x5b92, 1 */
#define CC_RB_BACKEND_DISABLE		0x098f4	/* 0x13dd, 0 */
#define GC_USER_RB_BACKEND_DISABLE	0x3ee50	/* 0x5b94, 1 */
#define CGTS_TCC_DISABLE		0x3c018	/* 0x5006, 1 */
#define CGTS_USER_TCC_DISABLE		0x3ee58	/* 0x5b96, 1 */
#define TA_CNTL2			0x09514	/* 0x12e5, 0 */
#define RCC_CONFIG_MEMSIZE		0x0378c
#define MM_INDEX_DW	0	/* dwords: mmMM_INDEX, mmMM_DATA, mmMM_INDEX_HI */
#define MM_DATA_DW	1
#define MM_INDEX_HI_DW	6

/* n dwords of VRAM at pos through the index pair; false: a write was refused */
static bool
mm_read(uint64 pos, uint32* out, uint32 n, uint32* hi)
{
	for (uint32 i = 0; i < n; i++, pos += 4) {
		uint32 done = gHost.writes_done + 1;
		host_wr32(&gHost, MM_INDEX_DW, (uint32)pos | 0x80000000u, "gfx disc");
		if ((uint32)(pos >> 31) != *hi) {
			*hi = (uint32)(pos >> 31);
			host_wr32(&gHost, MM_INDEX_HI_DW, *hi, "gfx disc");
			done++;
		}
		if (gHost.writes_done != done)
			return false;
		out[i] = host_rd32(&gHost, MM_DATA_DW);
	}
	return true;
}

/* the IP discovery binary at VRAM pos into bin (G3I_DISC_MAX bytes), *n its size (0: none); the caller
 * holds GATE_VRAM_IDX */
static bool
disc_read(uint64 pos, uint32* bin, uint32* n, const char** why)
{
	uint32 hi = ~0u;
	*n = 0;
	*why = "the MM_INDEX writes were refused";
	if (bin == NULL || !mm_read(pos, bin, 3, &hi))
		return false;
	*n = g3i_disc_size((const uint8*)bin, 12);
	if (*n == 0) {
		*why = "no IP discovery binary signature";
		return false;
	}
	return mm_read(pos + 12, bin + 3, (*n - 12 + 3) / 4, &hi);
}

/* at load (host.c init_driver), before any register whose address depends on the chip: MM_INDEX,
 * MM_INDEX_HI, MM_DATA and RCC_CONFIG_MEMSIZE are where Linux reads them before it knows the chip */
bool
gfx_same_chip(void)
{
	uint32 mib = rd(RCC_CONFIG_MEMSIZE), n = 0;
	uint32* bin = malloc(G3I_DISC_MAX);
	const char* why = "no memory";
	bool ok = false;
	if (mib == 0 || mib == 0xffffffff)
		why = "RCC_CONFIG_MEMSIZE is not a VRAM size";
	else if (bin != NULL) {
		uint32 index = host_rd32(&gHost, MM_INDEX_DW), indexHi = host_rd32(&gHost, MM_INDEX_HI_DW);
		gHost.gate = GATE_VRAM_IDX;
		ok = disc_read(((uint64)mib << 20) - G3I_DISC_OFFSET, bin, &n, &why);
		host_wr32(&gHost, MM_INDEX_DW, index, "gfx disc");
		host_wr32(&gHost, MM_INDEX_HI_DW, indexHi, "gfx disc");
		gHost.gate = GATE_CLOSED;
	}
	if (!ok)
		report("IP discovery: not read: %s (RCC_CONFIG_MEMSIZE 0x%08x)\n", why, mib);
	ok = ok && g3i_disc_same_chip((const uint8*)bin, n, report);
	free(bin);
	return ok;
}

static void
gfx_config(const char* s)
{
	struct g3i_hw* h = &gHost.g3;
	const char* why;
	h->device_id = gHost.pci.device_id;
	h->pci_rev = gHost.pci.revision;
	h->rev_id = gHost.hw_rev_id;
	h->dmcub = gHost.fw.ucode_version;
	g3i_vbios(gHost.vbios, gHost.vbios != NULL ? gHost.vbios_size : 0, h);
	uint64 pos = ((uint64)rd(RCC_CONFIG_MEMSIZE) << 20) - G3I_DISC_OFFSET;
	uint32* bin = malloc(G3I_DISC_MAX);
	uint32 n;
	gHost.gate = GATE_VRAM_IDX;
	bool ok = disc_read(pos, bin, &n, &why) && g3i_disc_parse((const uint8*)bin, n, h, &why);
	gHost.gate = GATE_GC;
	free(bin);
	report("%s: IP discovery at VRAM 0x%llx, %u bytes: %s; GC %u.%u.%u (seg0 0x%x), SDMA0 %u.%u.%u, SMUIO"
		" seg1 0x%x; gc_info SE %u SA/SE %u WGP/SA %u RB/SE %u GL2C %u\n", s, (unsigned long long)pos, n,
		ok ? "ok" : why, h->gc_ip >> 16, h->gc_ip >> 8 & 0xff, h->gc_ip & 0xff, h->gc_base0, h->sdma_ip >> 16,
		h->sdma_ip >> 8 & 0xff, h->sdma_ip & 0xff, h->smuio_base1, h->num_se, h->sa_per_se,
		h->wgp0_per_sa + h->wgp1_per_sa, h->rb_per_se, h->gl2c);
	report("%s: VBIOS sclk %u mclk %u refclk %u (10 kHz), vram_type %u vram_width %u\n", s, h->sclk, h->mclk,
		h->refclk, h->vram_type, h->vram_width);
	if (!ok)
		return;
	h->sa_disable = rd(CC_GC_SA_UNIT_DISABLE) | rd(GC_USER_SA_UNIT_DISABLE);
	h->rb_disable = rd(CC_RB_BACKEND_DISABLE) | rd(GC_USER_RB_BACKEND_DISABLE);
	h->tcc_disable = rd(CGTS_TCC_DISABLE) | rd(CGTS_USER_TCC_DISABLE);
	h->ta_cntl2 = rd(TA_CNTL2);
	for (uint32 se = 0; se < h->num_se; se++)
		for (uint32 sa = 0; sa < h->sa_per_se; sa++) {
			W_NV(s, GRBM_GFX_INDEX, se << 16 | sa << 8 | 1u << 30);	/* INSTANCE_BROADCAST_WRITES */
			h->wgp_inactive[se][sa] = rd(CC_GC_SHADER_ARRAY_CONFIG) | rd(GC_USER_SHADER_ARRAY_CONFIG);
		}
	W_NV(s, GRBM_GFX_INDEX, 0xe0000000u);	/* SE, SA and INSTANCE broadcast */
	h->regs = !sFault;
	report("%s: SA_UNIT_DISABLE 0x%08x RB_BACKEND_DISABLE 0x%08x TCC_DISABLE 0x%08x TA_CNTL2 0x%08x,"
		" SHADER_ARRAY_CONFIG SE0 0x%08x 0x%08x\n", s, h->sa_disable, h->rb_disable, h->tcc_disable,
		h->ta_cntl2, h->wgp_inactive[0][0], h->wgp_inactive[0][1]);
}

/*
 * S6 (spec 9.3): gfx_v11_0_init_golden_registers (gfx_v11_0.c:512-531, the 11.0.1 list then the
 * 11.0 one, soc15_program_register_sequence RMW), and from gfx_v11_0_constants_init (2231-2279)
 * only GRBM_CNTL.READ_TIMEOUT 0xff and SH_MEM_CONFIG of VMID 0 (DEFAULT_SH_MEM_CONFIG 0xc00c:
 * ADDRESS_MODE_64, ALIGNMENT UNALIGNED, INITIAL_INST_PREFETCH 3), and (step 6) SH_MEM_CONFIG/BASES of
 * VMIDs 1-15. Skipped: setup_rb/CU info (reads), DB_RING_CONTROL, GDS/GWS/OA (shaders). Then the PSP
 * branch of gfx_v11_0_rlc_resume (2567-2574): gfx_v11_0_init_csb (2351-2362: the clear-state
 * buffer, gfx_v11_0_get_csb_buffer 881-897, its MC address and length in dwords, amdgpu_rlc.c:134)
 * and rlc_enable_srm (RLC_SRM_CNTL AUTO_INCR_ADDR | SRM_ENABLE, 2413-2421). Clock gating: Linux's
 * hw_init does not touch RLC_CGCG_CGLS_CTRL (gfx_v11_0_rlc_resume, gfx_v11_0.c:2567-2574; the
 * CG-off write at 2585 is the non-PSP path), so it is only read and logged here.
 */
static bool
gfx_golden(void)
{
	const char* s = "S6.gc";
	static const struct { const char* name; uint32 off, and, or; } kGolden[] = {
		{ "CGTT_GS_NGG_CLK_CTRL", CGTT_GS_NGG_CLK_CTRL, 0x9fff8fff, 0x00000010 },
		{ "CGTT_WD_CLK_CTRL", CGTT_WD_CLK_CTRL, 0xffff8fff, 0x00000010 },
		{ "CPF_GCR_CNTL", CPF_GCR_CNTL, 0x0007ffff, 0x0000c200 },
		{ "GL2C_CTRL3", GL2C_CTRL3, 0xffff001b, 0x00f01988 },
		{ "PA_CL_ENHANCE", PA_CL_ENHANCE, 0xf0ffffff, 0x00880007 },
		{ "PA_SC_ENHANCE_3", PA_SC_ENHANCE_3, 0xfffffffd, 0x00000008 },
		{ "PA_SC_VRS_SURFACE_CNTL_1", PA_SC_VRS_SURFACE_CNTL_1, 0xfff891ff, 0x55480100 },
		{ "TA_CNTL_AUX", TA_CNTL_AUX, 0xf7f7ffff, 0x01030000 },
		{ "TCP_CNTL2", TCP_CNTL2, 0xfcffffff, 0x0000000a },
		{ "TCP_CNTL", TCP_CNTL, 0x20000000, 0x20000000 },
	};
	uint32 cg = rd(RLC_CGCG_CGLS_CTRL);
	report("%s: RLC_CGCG_CGLS_CTRL 0x%08x (CGCG_EN %u CGLS_EN %u): left as the firmware set it\n",
		s, cg, cg & 1, (cg >> 1) & 1);
	gHost.gate = GATE_GC;
	sFault = false;
	for (size_t i = 0; i < sizeof(kGolden) / sizeof(kGolden[0]); i++)
		set(s, kGolden[i].name, kGolden[i].off, kGolden[i].and, kGolden[i].or);
	SET(s, GRBM_CNTL, 0xff, 0xff);
	W_NV(s, GRBM_GFX_CNTL, 0);	/* soc21_grbm_select(0, 0, 0, VMID 0); it reads back 0 always */
	SET(s, SH_MEM_CONFIG, ~0u, 0xc00c);
	/* step 6 (spec 6.3): VMIDs 1-15 as constants_init does (gfx_v11_0.c:2258-2271): SH_MEM_CONFIG,
	 * SH_MEM_BASES PRIVATE_BASE private_aperture_start >> 48 (0x1000), SHARED_BASE shared >> 48
	 * (0x2000) (gmc_v11_0.c:633-637); GRBM_GFX_CNTL.VMID (bits 7:4) selects the copy */
	for (uint32 i = 1; i < 16; i++) {
		W_NV(s, GRBM_GFX_CNTL, i << 4);
		W(s, SH_MEM_CONFIG, GFX_SH_MEM_CONFIG);
		W(s, SH_MEM_BASES, GFX_SH_MEM_BASES);
	}
	W_NV(s, GRBM_GFX_CNTL, 0);
	uint32 n = pm4_clear_state(sPkt), bad = 0;
	volatile uint32* csb = win(gfx_layout[GFX_SLOT_CSB].off);
	for (uint32 i = 0; i < n; i++)
		csb[i] = sPkt[i];
	for (uint32 i = 0; i < n; i++)
		bad += csb[i] != sPkt[i];
	uint64 csbMc = win_mc(gfx_layout[GFX_SLOT_CSB].off);
	report("%s: clear-state buffer %u dwords at MC 0x%llx, read back %s\n", s, n,
		(unsigned long long)csbMc, bad ? "MISMATCH" : "ok");
	sFault |= bad != 0 || n != GFX_CSB_DWORDS;
	W(s, RLC_CSIB_ADDR_HI, (uint32)(csbMc >> 32));
	W(s, RLC_CSIB_ADDR_LO, (uint32)csbMc & ~3u);
	W(s, RLC_CSIB_LENGTH, n);
	SET(s, RLC_SRM_CNTL, 3, 3);
	if (!sFault)
		gfx_config("S6.cfg");
	gHost.gate = GATE_DMUB;
	report("%s: %s\n", s, sFault ? "S6 FAIL" : "S6 PASS");
	return !sFault;
}

static void
cp_halt(const char* s)	/* gfx_v11_0_cp_gfx_enable(false), gfx_v11_0.c:3234-3253 */
{
	uint32 v;
	bigtime_t dt = 0;
	gate(GATE_GC_RING);
	SET(s, CP_ME_CNTL, 1u << 26 | 1u << 28, 1u << 26 | 1u << 28);
	SET(s, CP_MEC_CNTL, 1u << 30, 1u << 30);	/* MEC_ME1 halted again, as the firmware left it */
	SET(s, CP_INT_CNTL_RING0, CP_INT_EOP, 0);	/* set_gfx_eop_interrupt_state(DISABLE) */
	SET(s, CP_ME1_PIPE0_INT_CNTL, CP_ME1_INT_EOP, 0);	/* step 13: set_compute_eop_interrupt_state(DISABLE) */
	bool idle = poll(CP_STAT_REG, ~0u, 0, &v, &dt);
	report("%s: CP PFP/ME halted: CP_ME_CNTL 0x%08x, CP_STAT %s 0x%08x after %lld us\n", s,
		rd(CP_ME_CNTL), idle ? "idle" : "BUSY", v, (long long)dt);
	gate(GATE_DMUB);
}

static void
cp_diag(const char* s)
{
	report("%s: CP_STAT 0x%08x GRBM_STATUS 0x%08x CP_RB0_RPTR 0x%08x rptr wb 0x%08x CP_ME_CNTL 0x%08x"
		" GCVM fault 0x%08x\n", s, rd(CP_STAT_REG), rd(GRBM_STATUS_REG), rd(CP_RB0_RPTR),
		*wb(WB_GFX_RPTR), rd(CP_ME_CNTL), rd(GCVM_L2_PROTECTION_FAULT_STATUS));
}

/*
 * The GFXHUB fault status is sticky and S5 leaves it 0, so any value here is a new fault of this
 * stage: false, with the fault decoded as gfxhub_v3_0_print_l2_protection_fault_status does
 * (gfxhub_v3_0.c:74-100; the dummy read first, gmc_v11_0.c:131-135; address bits 47:12 from
 * ADDR_LO32, 51:48 from ADDR_HI32 bits 3:0, as the IV decode in gmc_v11_0_process_interrupt)
 */
static bool
fault_ok(const char* s, const char* step)
{
	rd(GCVM_L2_PROTECTION_FAULT_STATUS);
	uint32 st = rd(GCVM_L2_PROTECTION_FAULT_STATUS);
	if (st == 0)
		return true;
	uint32 lo = rd(GCVM_L2_PROTECTION_FAULT_ADDR_LO32), hi = rd(GCVM_L2_PROTECTION_FAULT_ADDR_HI32);
	uint64 a = ((uint64)lo << 12) | (uint64)(hi & 0xf) << 44;
	report("%s: GCVM FAULT after %s: status 0x%08x client %s (CID %u) %s VMID %u, MORE_FAULTS %u"
		" WALKER_ERROR %u PERMISSION_FAULTS 0x%x MAPPING_ERROR %u, address 0x%llx (LO32 0x%08x HI32"
		" 0x%08x)\n", s, step, st, gfx_fault_client(st), (st >> 9) & 0xff,
		(st >> 18) & 1 ? "write" : "read", (st >> 20) & 0xf, st & 1, (st >> 1) & 7, (st >> 4) & 0xf,
		(st >> 8) & 1, (unsigned long long)a, lo, hi);
	return false;
}

/*
 * 3.2: IH 6.0.1 ring 0 and its interrupt (spec 6). Haiku side (as intel_extreme.cpp:445-480 at the
 * RenkuOS tree): pci_module_info get_msi_count / configure_msi(1 vector) / enable_msi, else the
 * legacy INTx line (pci_info interrupt_line), install_io_interrupt_handler. Linux asks for exactly
 * one vector (amdgpu_irq_init, amdgpu_irq.c:358-414); one MSI is enough, IH raises one message.
 * Top half (ih_irq): reads the wptr write-back; MSI needs no ack (RPTR_REARM: the IH sends no new
 * message until the rptr is written), INTx is acked by clearing ENABLE_INTR; then it releases the
 * bottom half (a kernel thread) and returns. Bottom half (ih_process): amdgpu_ih_process
 * (amdgpu_ih.c:209-250) with ih_v6_0_get_wptr's overflow handling (ih_v6_0.c:462-516): walks the
 * 32-byte IVs from rptr to wptr, decodes and counts them, writes IH_RB_RPTR, re-reads the wptr.
 */
#define IH_LOG_MAX	32	/* IVs logged one by one; later ones only counted */
#define IH_SRCS		16	/* distinct (client, source) pairs counted */
static struct {
	pci_module_info* pci;
	int32 irq;		/* -1: no handler installed */
	bool msi, up;		/* up: the ring is enabled */
	sem_id sem;
	thread_id thread;
	int32 stop, irqs, spurious;
	volatile uint32 rptr;	/* bytes; the bottom half's */
	uint32 entries, overflows, rptr_writes, refused, other;
	uint32 cmp_eop;		/* step 13 C3: CP EOP IVs of MEC ME1 (ring_id me_id 1), the compute ring */
	struct { uint8 client, src; uint32 n; } src[IH_SRCS];
	bigtime_t t0;
} sIh = { .irq = -1, .sem = -1, .thread = -1 };

static uint32
ih_seen(uint8 client, uint8 src)
{
	for (int i = 0; i < IH_SRCS; i++)
		if (sIh.src[i].n != 0 && sIh.src[i].client == client && sIh.src[i].src == src)
			return sIh.src[i].n;
	return 0;
}

/* the bits of v under mask into an IH run-time register, atomically (host_run_wr32's lock: the top
 * half on one CPU and the bottom half on another both read-modify-write IH_RB_CNTL on INTx) */
static void
ih_wr(uint32 off, uint32 mask, uint32 v)
{
	if (host_run_wr32(RUN_IH, off / 4, mask, v))
		sIh.rptr_writes += off == IH_RB_RPTR;
	else
		sIh.refused++;
}

static int32
ih_irq(void* unused)
{
	bool of;
	uint32 w = ih_wptr(*wb(WB_IH_WPTR), IH_RING_BYTES, &of);
	if (!of && w == sIh.rptr) {
		if (!sIh.msi)
			return B_UNHANDLED_INTERRUPT;	/* a shared INTx line: not ours */
		atomic_add(&sIh.spurious, 1);
	}
	atomic_add(&sIh.irqs, 1);
	if (!sIh.msi)	/* INTx ack: the ring's interrupt off until the bottom half caught up */
		ih_wr(IH_RB_CNTL, IH_ENABLE_INTR, 0);
	release_sem_etc(sIh.sem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}

static uint32
ih_get_wptr(void)
{
	bool of;
	uint32 w = ih_wptr(*wb(WB_IH_WPTR), IH_RING_BYTES, &of);
	if (!of)
		return w;
	w = ih_wptr(rd(IH_RB_WPTR), IH_RING_BYTES, &of);
	if (!of)
		return w;
	uint32 r = ih_overflow_rptr(w, IH_RING_BYTES);
	report("IH: ring buffer overflow (wptr 0x%x, rptr 0x%x -> 0x%x)\n", w, sIh.rptr, r);
	sIh.overflows++;
	sIh.rptr = r;
	ih_wr(IH_RB_CNTL, IH_OVERFLOW_CLEAR, IH_OVERFLOW_CLEAR);
	ih_wr(IH_RB_CNTL, IH_OVERFLOW_CLEAR, 0);
	return w;
}

static void
ih_count(const struct ih_entry* e)
{
	int i = 0;
	while (i < IH_SRCS && sIh.src[i].n != 0
		&& (sIh.src[i].client != e->client || sIh.src[i].src != e->src))
		i++;
	if (i == IH_SRCS)
		sIh.other++;
	else {
		sIh.src[i].client = e->client;
		sIh.src[i].src = e->src;
		sIh.src[i].n++;
	}
	if (sIh.entries++ < IH_LOG_MAX)
		report("IH: IV %u at rptr 0x%x: client 0x%02x src 0x%02x (%u) ring_id 0x%02x vmid %u%s pasid"
			" %u node %u timestamp 0x%llx%s src_data 0x%08x 0x%08x 0x%08x 0x%08x\n", sIh.entries,
			sIh.rptr, e->client, e->src, e->src, e->ring, e->vmid, e->vmid_src ? " (src)" : "",
			e->pasid, e->node, (unsigned long long)e->ts, e->ts_src ? " (src)" : "", e->data[0],
			e->data[1], e->data[2], e->data[3]);
}

/*
 * Step 6 (spec 6.3 "VM faults"): a GFXHUB fault IV (client GFX, UTCL2 src 0) as
 * gmc_v11_0_process_interrupt (gmc_v11_0.c:100-167) handles one: the address from src_data[0] << 12
 * and src_data[1] bits 3:0 << 44, write from src_data[1] bit 5 (AMDGPU_GMC9_FAULT_SOURCE_DATA_WRITE),
 * the status after a dummy read, then CLEAR_PROTECTION_FAULT_STATUS_ADDR (CNTL bit 0) through
 * host_run_wr32 (RUN_VM). Linux sets the bit and leaves it; here it is set and cleared again, so the
 * next fault latches whether the bit is a trigger or a level. The VMID names the client
 * (gpu3d_vm_fault, the VMID manager; no IH_VMID_LUT/PASID needed). The engine is not stopped: the
 * contexts are no-retry (S5) and CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE is set.
 */
uint32
gfx_vm_fault_status(void)
{
	rd(GCVM_L2_PROTECTION_FAULT_STATUS);
	return rd(GCVM_L2_PROTECTION_FAULT_STATUS);
}

static void
vm_fault_clear(void)
{
	host_run_wr32(RUN_VM, GCVM_L2_PROTECTION_FAULT_CNTL / 4, 1, 1);
	host_run_wr32(RUN_VM, GCVM_L2_PROTECTION_FAULT_CNTL / 4, 1, 0);
}

static void
vm_fault_iv(const struct ih_entry* e)
{
	uint32 st = gfx_vm_fault_status();
	vm_fault_clear();
	uint64 a = (uint64)e->data[0] << 12 | (uint64)(e->data[1] & 0xf) << 44;
	/* the status names the VMID too; the IV's is used when the status was already cleared */
	gpu3d_vm_fault(st != 0 ? (st >> 20) & 0xf : e->vmid, a, st, (e->data[1] & 0x20) != 0, true);
}

void
gfx_vm_fault_poll(void)
{
	uint32 st = gfx_vm_fault_status();
	if (st == 0)
		return;
	uint32 lo = rd(GCVM_L2_PROTECTION_FAULT_ADDR_LO32), hi = rd(GCVM_L2_PROTECTION_FAULT_ADDR_HI32);
	vm_fault_clear();
	gpu3d_vm_fault((st >> 20) & 0xf, (uint64)lo << 12 | (uint64)(hi & 0xf) << 44, st, (st >> 18) & 1,
		false);
}

/* bit 0: a CP EOP IV of gfx (ME0) was among the entries; bit 1 (step 10): an SDMA trap IV; bit 2 (step 13 C3): a
 * CP EOP IV of MEC ME1, the compute ring (gfx_v11_0_eop_irq: me_id = ring_id bits 3:2, pipe 1:0, queue 6:4) */
static uint32
ih_process(void)
{
	uint32 eop = 0;
	volatile uint32* ring = win(gfx_layout[GFX_SLOT_IH_RING].off);
	uint32 w = ih_get_wptr(), budget = IH_RING_BYTES / 32;
	while (sIh.rptr != w && budget > 0) {
		while (sIh.rptr != w && budget-- > 0) {
			uint32 dw[8];
			struct ih_entry e;
			for (int i = 0; i < 8; i++)
				dw[i] = ring[sIh.rptr / 4 + i];
			ih_decode(dw, &e);
			ih_count(&e);
			if (e.client == IH_CLIENT_GRBM_CP && e.src == IH_SRC_CP_EOP) {
				bool me1 = (e.ring & 0x0c) >> 2 == 1;
				eop |= me1 ? 4 : 1;
				sIh.cmp_eop += me1;
			}
			eop |= (e.client == IH_CLIENT_GFX && e.src == IH_SRC_SDMA_TRAP) ? 2 : 0;
			if (e.client == IH_CLIENT_GFX && e.src == IH_SRC_VM_FAULT)
				vm_fault_iv(&e);
			sIh.rptr = (sIh.rptr + 32) & (IH_RING_BYTES - 1);
		}
		ih_wr(IH_RB_RPTR, ~0u, sIh.rptr);
		w = ih_get_wptr();
	}
	if (!sIh.msi)
		ih_wr(IH_RB_CNTL, IH_ENABLE_INTR, IH_ENABLE_INTR);
	return eop;
}

/* steps 4, 10: the kernel jobs pending on each ring (gfx, SDMA), retired when its fence reaches them */
#define KJOB_MAX	64
struct kq {
	struct { uint64 seq; void* arg; } e[KJOB_MAX];
	int32 n;
	spinlock lock;
};
static struct kq sKq[3] = { { .lock = B_SPINLOCK_INITIALIZER }, { .lock = B_SPINLOCK_INITIALIZER },
	{ .lock = B_SPINLOCK_INITIALIZER } };	/* gfx ring 0, SDMA0 queue 0, step 13: the compute ring */
static void kq_retire(int r, bool irq, bool all);

/* step 4: the bottom half also retires the kernel jobs, on their EOP (step 10: SDMA trap) IV, and polls
 * their fences every 1 ms while one is pending (the fallback of spec 6.4 "Completion") */
static int32
ih_thread(void* unused)
{
	for (;;) {
		status_t st = atomic_get(&sKq[0].n) > 0 || atomic_get(&sKq[1].n) > 0 || atomic_get(&sKq[2].n) > 0
			? acquire_sem_etc(sIh.sem, 1, B_RELATIVE_TIMEOUT, 1000) : acquire_sem(sIh.sem);
		if (atomic_get(&sIh.stop) != 0 || (st != B_OK && st != B_TIMED_OUT))
			break;
		uint32 iv = st == B_OK ? ih_process() : 0;
		for (int r = 0; r < 3; r++)
			if ((iv & 1u << r) != 0 || st == B_TIMED_OUT)
				kq_retire(r, (iv & 1u << r) != 0, false);
	}
	return 0;
}

/* GATE_IH: an SMN register's value through the index pair (0xffffffff: the index did not stick) */
static uint32
smn_rd(const char* s, uint32 smn)
{
	W(s, PCIE_INDEX2_REG, smn);
	return rd(PCIE_INDEX2_REG) == smn ? rd(PCIE_DATA2_REG) : 0xffffffff;
}

static void
ih_diag(const char* s)
{
	uint32 r = sIh.rptr;
	bool of;
	volatile uint32* e = win(gfx_layout[GFX_SLOT_IH_RING].off + r);
	report("%s: IH_RB_CNTL 0x%08x IH_RB_WPTR 0x%08x IH_RB_RPTR 0x%08x wptr wb 0x%08x IH_STATUS 0x%08x"
		" CP_INT_STATUS_RING0 0x%08x; interrupts %d (spurious %d), IVs %u, %u pending in the ring; at"
		" rptr 0x%x: %08x %08x %08x %08x\n", s, rd(IH_RB_CNTL), rd(IH_RB_WPTR), rd(IH_RB_RPTR),
		*wb(WB_IH_WPTR), rd(IH_STATUS), rd(CP_INT_STATUS_RING0), atomic_get(&sIh.irqs),
		atomic_get(&sIh.spurious), sIh.entries,
		ih_pending(r, ih_wptr(rd(IH_RB_WPTR), IH_RING_BYTES, &of), IH_RING_BYTES), r, e[0], e[1], e[2],
		e[3]);
}

/* the IV (client, src) counted more than before within WAIT_US */
static bool
ih_wait(uint8 client, uint8 src, uint32 before, bigtime_t* dt)
{
	bigtime_t t0 = system_time();
	for (;;) {
		*dt = system_time() - t0;
		if (ih_seen(client, src) > before)
			return true;
		if (*dt > WAIT_US)
			return false;
		snooze(10);
	}
}

void
gfx_ih_stop(const char* s)
{
	if (sIh.irq < 0 && !sIh.up && sIh.thread < 0 && sIh.sem < 0 && sIh.pci == NULL)
		return;
	if (sIh.up && gHost.mmio != NULL)	/* no new interrupt; the halves may still run, so locked */
		ih_wr(IH_RB_CNTL, IH_ENABLE_INTR, 0);
	const pci_info* p = &gHost.pci;
	if (sIh.irq >= 0) {
		remove_io_interrupt_handler(sIh.irq, ih_irq, NULL);
		if (sIh.msi) {
			sIh.pci->disable_msi(p->bus, p->device, p->function);
			sIh.pci->unconfigure_msi(p->bus, p->device, p->function);
		}
	}
	if (sIh.thread >= 0) {
		status_t r;
		atomic_set(&sIh.stop, 1);
		release_sem(sIh.sem);
		wait_for_thread(sIh.thread, &r);
	}
	if (sIh.sem >= 0)
		delete_sem(sIh.sem);
	/* ih_v6_0_irq_disable (ih_v6_0.c:445-452), now that no run-time IH writer is left */
	if (sIh.up && gHost.mmio != NULL) {
		int gate = gHost.gate;
		gHost.gate = GATE_IH;
		SET(s, IH_CNTL2, 1u << 8, 0);	/* SELF_IV_FORCE_WPTR_UPDATE_ENABLE */
		w(s, "IH_RB_CNTL", IH_RB_CNTL, rd(IH_RB_CNTL) & ~(IH_RB_ENABLE | IH_ENABLE_INTR),
			~IH_OVERFLOW_CLEAR);
		W_NV(s, IH_RB_RPTR, 0);
		W_NV(s, IH_RB_WPTR, 0);
		snooze(1000);
		gHost.gate = gate;
		sIh.up = false;
	}
	if (sIh.pci != NULL)
		put_module(B_PCI_MODULE_NAME);
	report("%s: IH ring 0 disabled, %s %d handler removed (%d interrupts, %u IVs)\n", s,
		sIh.msi ? "MSI vector" : "INTx IRQ", sIh.irq, atomic_get(&sIh.irqs), sIh.entries);
	sIh.irq = sIh.sem = sIh.thread = -1;
	sIh.pci = NULL;
}

void
gfx_ih_report(void)
{
	if (sIh.irq < 0) {
		report("ih: not running\n");
		return;
	}
	report("ih: %s %d, %lld s since enable: interrupts %d (spurious %d), IVs %u, overflows %u, rptr"
		" writes %u (refused %u), rptr 0x%x, wptr wb 0x%08x\n", sIh.msi ? "MSI vector" : "INTx IRQ",
		sIh.irq, (long long)((system_time() - sIh.t0) / 1000000), atomic_get(&sIh.irqs),
		atomic_get(&sIh.spurious), sIh.entries, sIh.overflows, sIh.rptr_writes, sIh.refused, sIh.rptr,
		*wb(WB_IH_WPTR));
	for (int i = 0; i < IH_SRCS && sIh.src[i].n != 0; i++)
		report("ih:   client 0x%02x src 0x%02x: %u\n", sIh.src[i].client, sIh.src[i].src, sIh.src[i].n);
	report("ih:   of the CP EOP IVs, MEC ME1 (the compute ring, step 13): %u\n", sIh.cmp_eop);
	if (sIh.other != 0)
		report("ih:   other pairs: %u\n", sIh.other);
}

/*
 * S9.ih: ih_v6_0_irq_init (ih_v6_0.c:303-439) for ring 0 on an APU (no ring 1, no retry CAM, no
 * doorbell): interrupts off, nbio_v7_7_ih_control (nbio_v7_7.c:168-189: the dummy-read page, the
 * fault default page of S5, as Linux's dummy_page_addr serves both), IH_CHICKEN left as found
 * (PSP loading: MC_SPACE_GPA_ENABLE is set only for DIRECT/backdoor loading, 333-341), ring base,
 * IH_RB_CNTL, wptr write-back, pointers, doorbell off (and nbio ih_doorbell_range SIZE 0),
 * storm/flood control, then the enable sequence (toggle_ring_interrupts, 127-188) and
 * force_update_wptr_for_self_int(0, 8, true) (93-118). The ring is in the GFX window at an FB MC
 * address with MC_SPACE 4, VMID 0 (spec 6 item 4; the IH reaches it through the MMHUB aperture).
 */
static bool
gfx_ih(void)
{
	const char* s = "S9.ih";
	const pci_info* p = &gHost.pci;
	uint64 ring = win_mc(gfx_layout[GFX_SLOT_IH_RING].off), wptrMc = wb_mc(WB_IH_WPTR);
	uint64 dummy = win_pa(gfx_layout[GFX_SLOT_DUMMY].off);
	uint32 msiVec = 0, msiN = 0, v;
	memset(&sIh, 0, sizeof(sIh));
	sIh.irq = sIh.sem = sIh.thread = -1;
	report("%s: IH_RB_CNTL 0x%08x IH_STATUS 0x%08x IH_CHICKEN 0x%08x (left as found: PSP loading);"
		" ring MC 0x%llx 0x%x bytes, wptr write-back MC 0x%llx\n", s, rd(IH_RB_CNTL), rd(IH_STATUS),
		rd(IH_CHICKEN), (unsigned long long)ring, IH_RING_BYTES, (unsigned long long)wptrMc);
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sIh.pci) != B_OK) {
		sIh.pci = NULL;
		report("%s: no PCI module\n", s);
		return false;
	}
	uint32 cmd = sIh.pci->read_pci_config(p->bus, p->device, p->function, PCI_command, 2);
	msiN = sIh.pci->get_msi_count(p->bus, p->device, p->function);
	if (msiN >= 1 && sIh.pci->configure_msi(p->bus, p->device, p->function, 1, &msiVec) == B_OK) {
		if (sIh.pci->enable_msi(p->bus, p->device, p->function) == B_OK)
			sIh.msi = true;
		else
			sIh.pci->unconfigure_msi(p->bus, p->device, p->function);
	}
	sIh.irq = sIh.msi ? (int32)msiVec : p->u.h0.interrupt_line;
	report("%s: PCI COMMAND 0x%04x (BUSMASTER %u), MSI vectors offered %u: %s %d\n", s, cmd,
		(cmd & PCI_command_master) != 0, msiN, sIh.msi ? "MSI, vector" : "MSI not configured,"
		" legacy INTx IRQ", sIh.irq);
	if (!sIh.msi && (sIh.irq == 0 || sIh.irq == 0xff)) {
		report("%s: no interrupt line either\n", s);
		sIh.irq = -1;
		return false;
	}
	sIh.sem = create_sem(0, DRIVER_NAME " ih");
	sIh.thread = sIh.sem < 0 ? sIh.sem : spawn_kernel_thread(ih_thread, DRIVER_NAME " ih",
		B_URGENT_DISPLAY_PRIORITY, NULL);
	status_t st = sIh.thread < 0 ? sIh.thread : resume_thread(sIh.thread);
	if (st == B_OK)
		st = install_io_interrupt_handler(sIh.irq, ih_irq, NULL, 0);
	if (st != B_OK) {
		report("%s: bottom half / handler: %s\n", s, strerror(st));
		if (sIh.msi) {
			sIh.pci->disable_msi(p->bus, p->device, p->function);
			sIh.pci->unconfigure_msi(p->bus, p->device, p->function);
		}
		sIh.irq = -1;	/* not installed: gfx_ih_stop skips the removal */
		return false;
	}
	gHost.gate = GATE_IH;
	sFault = false;
	/* toggle_interrupts(false) */
	w(s, "IH_RB_CNTL", IH_RB_CNTL, rd(IH_RB_CNTL) & ~(IH_RB_ENABLE | IH_ENABLE_INTR), ~IH_OVERFLOW_CLEAR);
	W_NV(s, IH_RB_RPTR, 0);
	W_NV(s, IH_RB_WPTR, 0);
	/* nbio_v7_7_ih_control */
	v = smn_rd(s, SMN_BIF_BX1_INTERRUPT_CNTL2);
	report("%s: BIF_BX1_INTERRUPT_CNTL2 (SMN 0x%x) 0x%08x\n", s, SMN_BIF_BX1_INTERRUPT_CNTL2, v);
	if (v != (uint32)(dummy >> 8))
		W(s, PCIE_DATA2_REG, (uint32)(dummy >> 8));
	v = smn_rd(s, SMN_BIF_BX1_INTERRUPT_CNTL);
	report("%s: BIF_BX1_INTERRUPT_CNTL (SMN 0x%x) 0x%08x: IH_DUMMY_RD_OVERRIDE %u IH_REQ_NONSNOOP_EN %u\n",
		s, SMN_BIF_BX1_INTERRUPT_CNTL, v, v & 1, (v >> 3) & 1);
	sFault |= v == 0xffffffff;
	if (v != 0xffffffff && (v & 9) != 0)
		W(s, PCIE_DATA2_REG, v & ~9u);
	/* ih_v6_0_enable_ring */
	W(s, IH_RB_BASE, (uint32)(ring >> 8));
	W(s, IH_RB_BASE_HI, (uint32)(ring >> 40) & 0xff);
	w(s, "IH_RB_CNTL", IH_RB_CNTL, ih_rb_cntl(rd(IH_RB_CNTL), IH_RING_BYTES, sIh.msi), ~IH_OVERFLOW_CLEAR);
	*wb(WB_IH_WPTR) = 0;
	W(s, IH_RB_WPTR_ADDR_LO, (uint32)wptrMc);
	W(s, IH_RB_WPTR_ADDR_HI, (uint32)(wptrMc >> 32) & 0xffff);
	W_NV(s, IH_RB_WPTR, 0);
	W_NV(s, IH_RB_RPTR, 0);
	W(s, IH_DOORBELL_RPTR, 0);	/* ENABLE 0 */
	/* nbio_v7_7_ih_doorbell_range(false): SIZE 0 */
	v = smn_rd(s, SMN_GDC0_BIF_IH_DOORBELL_RANGE);
	report("%s: GDC0_BIF_IH_DOORBELL_RANGE (SMN 0x%x) 0x%08x\n", s, SMN_GDC0_BIF_IH_DOORBELL_RANGE, v);
	sFault |= v == 0xffffffff;
	if (v != 0xffffffff && (v & 0x1f0000) != 0)
		W(s, PCIE_DATA2_REG, v & ~0x1f0000u);
	SET(s, IH_STORM_CLIENT_LIST_CNTL, 1u << 18, 1u << 18);	/* CLIENT18_IS_STORM_CLIENT */
	SET(s, IH_INT_FLOOD_CNTL, 1u << 3, 1u << 3);		/* FLOOD_CNTL_ENABLE */
	SET(s, IH_MSI_STORM_CTRL, 0xfff, 3);			/* DELAY 3 */
	if (sFault) {
		gHost.gate = GATE_DMUB;
		report("%s: S9 FAIL (IH registers; the ring was not enabled)\n", s);
		return false;
	}
	/* toggle_ring_interrupts(true): RB_ENABLE with OVERFLOW_CLEAR 0, 1, then 0 with ENABLE_INTR */
	uint32 c = rd(IH_RB_CNTL) | IH_RB_ENABLE;
	sIh.t0 = system_time();
	sIh.up = true;
	w(s, "IH_RB_CNTL", IH_RB_CNTL, c & ~IH_OVERFLOW_CLEAR, ~IH_OVERFLOW_CLEAR);
	w(s, "IH_RB_CNTL", IH_RB_CNTL, c | IH_OVERFLOW_CLEAR, ~IH_OVERFLOW_CLEAR);
	w(s, "IH_RB_CNTL", IH_RB_CNTL, (c & ~IH_OVERFLOW_CLEAR) | IH_ENABLE_INTR, ~IH_OVERFLOW_CLEAR);
	/* force_update_wptr_for_self_int(0, 8, true): RB_USED_INT_THRESHOLD 0; TIMEOUT 8, ENABLE */
	SET(s, IH_RB_CNTL_RING1, 0xf000, 0);
	SET(s, IH_CNTL2, 0x11f, 0x108);
	gHost.gate = GATE_DMUB;
	snooze(1000);
	ih_diag(s);
	report("%s: %s\n", s, sFault ? "S9 FAIL" : "S9 PASS (IH ring 0 enabled, interrupt handler installed)");
	return !sFault;
}

/*
 * S7 (spec 9.6, 12): the async_gfx_ring=0 path. cp_set_doorbell_range, gfx_v11_0_cp_gfx_resume
 * (gfx_v11_0.c:3834-3932, rings 0 and 1; no doorbell: DOORBELL_EN 0, 3809-3824), cp_gfx_start's
 * CP_MAX_CONTEXT 7 / CP_DEVICE_ID 1 and unhalt (3722-3735; the clear-state preamble is skipped,
 * spec 9.6 step 14), then gfx_v11_0_ring_test_ring (581-620: SET_UCONFIG_REG SCRATCH_REG0
 * 0xDEADBEEF) and the IB test (622-686: an IB with WRITE_DATA 0xDEADBEEF to a write-back slot)
 * followed by a RELEASE_MEM fence (6112-6143). wptr in dwords, register-written
 * (gfx_v11_0_ring_set_wptr_gfx, 5974-5989); every commit padded to 256 dwords (align_mask 0xff).
 */
static bool
gfx_ring(void)
{
	const char* s = sReset ? "L1.ring" : "S7.ring";
	uint32 v = 0, n, wptr = 0;
	bigtime_t dt = 0;
	uint64 ring = win_mc(gfx_layout[GFX_SLOT_GFX_RING].off);
	gate(GATE_GC_RING);
	sFault = false;
	/* gfx_v11_0_cp_set_doorbell_range (4175-4188, called by cp_resume first, 4749): gfx ring0
	 * 0x8b .. gfx user queues 0xff, KIQ 0 .. user queues 0x8a (amdgpu_doorbell.h:189-207), * 2 << 2 */
	W(s, CP_RB_DOORBELL_RANGE_LOWER, (0x8b * 2) << 2);
	W(s, CP_RB_DOORBELL_RANGE_UPPER, (0xff * 2) << 2);
	W(s, CP_MEC_DOORBELL_RANGE_LOWER, 0);
	W(s, CP_MEC_DOORBELL_RANGE_UPPER, (0x8a * 2) << 2);
	W(s, CP_RB_WPTR_DELAY, 0);
	W(s, CP_RB_VMID, 0);
	W_NV(s, GRBM_GFX_CNTL, 0);	/* gfx_v11_0_cp_gfx_switch_pipe(PIPE_ID0) */
	uint32 cntl = gfx_rb_cntl(GFX_RING_BYTES);
	W(s, CP_RB0_CNTL, cntl);
	W(s, CP_RB0_WPTR, 0);
	W(s, CP_RB0_WPTR_HI, 0);
	W(s, CP_RB0_RPTR_ADDR, (uint32)wb_mc(WB_GFX_RPTR));
	W(s, CP_RB0_RPTR_ADDR_HI, (uint32)(wb_mc(WB_GFX_RPTR) >> 32) & 0xffff);
	W(s, CP_RB_WPTR_POLL_ADDR_LO, (uint32)wb_mc(WB_GFX_WPTR));
	W(s, CP_RB_WPTR_POLL_ADDR_HI, (uint32)(wb_mc(WB_GFX_WPTR) >> 32));
	snooze(1000);
	W(s, CP_RB0_CNTL, cntl);
	W(s, CP_RB0_BASE, (uint32)(ring >> 8));
	W(s, CP_RB0_BASE_HI, (uint32)(ring >> 40));
	W(s, CP_RB_ACTIVE, 1);
	SET(s, CP_RB_DOORBELL_CONTROL, 1u << 30, 0);
	/*
	 * The gfx MQD of pipe 0 queue 0. CP_RB0 is the legacy alias of that HQD (CP_GFX_HQD_BASE reads
	 * the ring base, HQD_ACTIVE 1), but CP_GFX_MQD_BASE_ADDR stays 0, and on haiku780 the PFP's
	 * first ring fetch then read MC address 0 (CPG read fault, MAPPING_ERROR, during the first
	 * PREAMBLE/CONTEXT_CONTROL submission). Linux maps the gfx queue through MES with an MQD
	 * whose cp_mqd_base_addr is the MQD itself (gfx_v11_0_gfx_mqd_init, gfx_v11_0.c:4220-4222;
	 * hqd base, rptr and wptr-poll at 4238-4253); its async_gfx_ring=0 register path never sets
	 * CP_GFX_MQD_BASE_ADDR. Here: a zeroed MQD with those four fields (v11_gfx_mqd dwords
	 * 128-129, 136-137, 139-142, v11_structs.h); shadow, GDS backup and CSA stay 0 as for a
	 * Linux kernel queue
	 */
	uint64 mqd = win_mc(gfx_layout[GFX_SLOT_GFX_MQD].off);
	volatile uint32* m = win(gfx_layout[GFX_SLOT_GFX_MQD].off);
	m[128] = (uint32)mqd & ~3u;
	m[129] = (uint32)(mqd >> 32);
	m[136] = (uint32)(ring >> 8);
	m[137] = (uint32)(ring >> 40);
	m[139] = (uint32)wb_mc(WB_GFX_RPTR) & ~3u;
	m[140] = (uint32)(wb_mc(WB_GFX_RPTR) >> 32) & 0xffff;
	m[141] = (uint32)wb_mc(WB_GFX_WPTR) & ~3u;
	m[142] = (uint32)(wb_mc(WB_GFX_WPTR) >> 32) & 0xffff;
	W(s, CP_GFX_MQD_BASE_ADDR, (uint32)mqd & ~3u);
	W(s, CP_GFX_MQD_BASE_ADDR_HI, (uint32)(mqd >> 32));
	/* ring 1 on pipe 1 (gfx_v11_0.c:3888-3922): F32 CP firmware means two gfx pipes and two gfx
	 * rings (num_pipe_per_me 2, 1660-1676; GFX11_NUM_GFX_RINGS, 5446-5451). Unprogrammed, pipe 1
	 * reads its wptr poll / rptr addresses as 0 once the CP runs: CPG read faults at address 0.
	 * Ring 1 gets no submission: Linux's non-doorbell set_wptr writes CP_RB0_WPTR for every ring
	 * (5984-5987), so its ring-1 CLEAR_STATE (3781-3792) is never kicked either */
	uint64 ring1 = win_mc(gfx_layout[GFX_SLOT_GFX_RING1].off);
	/* GRBM_GFX_CNTL reads back 0 whatever is selected (haiku780: the pipe-1 WPTR_POLL bank read 0
	 * after the pipe-0 write, so the select works), so it is written, never read-compared;
	 * me/queue/VMID 0 as soc21_grbm_select writes the whole register (soc21.c:270-280) */
	W_NV(s, GRBM_GFX_CNTL, 1);	/* switch_pipe(PIPE_ID1) */
	uint32 cntl1 = cntl & ~(1u << 29);	/* CP_RB1_CNTL: RB_BUFSZ, RB_BLKSZ (no KMD_QUEUE) */
	W(s, CP_RB1_CNTL, cntl1);
	W(s, CP_RB1_WPTR, 0);
	W(s, CP_RB1_WPTR_HI, 0);
	W(s, CP_RB1_RPTR_ADDR, (uint32)wb_mc(WB_GFX1_RPTR));
	W(s, CP_RB1_RPTR_ADDR_HI, (uint32)(wb_mc(WB_GFX1_RPTR) >> 32) & 0xffff);
	W(s, CP_RB_WPTR_POLL_ADDR_LO, (uint32)wb_mc(WB_GFX1_WPTR));
	W(s, CP_RB_WPTR_POLL_ADDR_HI, (uint32)(wb_mc(WB_GFX1_WPTR) >> 32));
	snooze(1000);
	W(s, CP_RB1_CNTL, cntl1);
	W(s, CP_RB1_BASE, (uint32)(ring1 >> 8));
	W(s, CP_RB1_BASE_HI, (uint32)(ring1 >> 40));
	W(s, CP_RB1_ACTIVE, 1);
	SET(s, CP_RB_DOORBELL_CONTROL, 1u << 30, 0);
	W_NV(s, GRBM_GFX_CNTL, 0);	/* switch_pipe(PIPE_ID0) */
	W(s, CP_MAX_CONTEXT, 7);
	W(s, CP_DEVICE_ID, 1);
	if (sFault || !fault_ok(s, "the ring registers")) {
		gate(GATE_DMUB);
		report("%s: S7 FAIL (ring registers; the CP was not unhalted)\n", s);
		return false;
	}
	/* gfx_v11_0_cp_compute_enable(true) (3935-3978, F32): MEC_ME1_HALT 0 (ME2 stays as found: MES
	 * KIQ), 50 us; cp_resume runs it before any gfx unhalt (4751), and in every Linux path the
	 * MEC (and the MES) run before the PFP starts */
	SET(s, CP_MEC_CNTL, 1u << 30, 0);
	snooze(50);
	if (!fault_ok(s, "the MEC unhalt"))
		goto fail;
	SET(s, CP_ME_CNTL, 1u << 26 | 1u << 28, 0);	/* PFP_HALT, ME_HALT cleared */
	bool idle = poll(CP_STAT_REG, ~0u, 0, &v, &dt);
	report("%s: CP unhalted: CP_STAT %s 0x%08x after %lld us\n", s, idle ? "0" : "NOT 0", v,
		(long long)dt);
	/* Linux only logs "failed to unhalt cp gfx" (3249-3250); here the ring would not run */
	if (!idle || !fault_ok(s, "the PFP/ME unhalt"))
		goto fail;
	/* cp_gfx_start (3722-3778): the clear-state stream on the ring first, submitted in its four
	 * parts (PREAMBLE begin + CONTEXT_CONTROL, the SET_CONTEXT_REG extents + TILE_STEERING,
	 * PREAMBLE end, CLEAR_STATE) so a fault is pinned to one of them */
	n = pm4_clear_state(sPkt);
	static const char* const kPart[] = { "the clear-state preamble begin", "the clear-state registers",
		"the clear-state preamble end", "CLEAR_STATE" };
	uint32 cut[] = { 0, 5, n - 4, n - 2, n };
	for (int k = 0; k < 4; k++) {
		static uint32 pad[256];
		uint32 len = cut[k + 1] - cut[k];
		ring_copy(GFX_SLOT_GFX_RING, wptr, sPkt + cut[k], len);
		wptr += len;
		uint32 np = pm4_pad(pad, wptr);
		ring_copy(GFX_SLOT_GFX_RING, wptr, pad, np);
		wptr += np;
		W_NV(s, CP_RB0_WPTR, wptr);
		W_NV(s, CP_RB0_WPTR_HI, 0);
		idle = poll(CP_STAT_REG, ~0u, 0, &v, &dt);
		if (!idle || !fault_ok(s, kPart[k]))
			goto fail;
	}
	n = cut[4];
	report("%s: clear state submitted (%u dwords): CP_STAT %s 0x%08x after %lld us, CP_RB0_RPTR 0x%08x"
		" rptr wb 0x%08x\n", s, n, idle ? "0" : "NOT 0", v, (long long)dt, rd(CP_RB0_RPTR),
		*wb(WB_GFX_RPTR));
	if (!idle || !fault_ok(s, "the clear state"))
		goto fail;

	/* ring test */
	W(s, SCRATCH_REG0, 0xcafedead);
	n = pm4_set_uconfig(sPkt, SCRATCH_REG0, 0xdeadbeef);
	n += pm4_pad(sPkt + n, wptr + n);
	ring_put(GFX_SLOT_GFX_RING, wptr, n);
	wptr += n;
	W_NV(s, CP_RB0_WPTR, wptr);
	W_NV(s, CP_RB0_WPTR_HI, 0);
	bool ringOk = !sFault && poll(SCRATCH_REG0, ~0u, 0xdeadbeef, &v, &dt);
	ringOk &= fault_ok(s, "the ring test");
	report("%s: ring test (SET_UCONFIG_REG SCRATCH_REG0, %u dwords): SCRATCH_REG0 0x%08x after %lld"
		" us: %s\n", s, n, v, (long long)dt, ringOk ? "PASS" : "FAIL");
	cp_diag(s);
	if (!ringOk)
		goto fail;

	/* IB test: WRITE_DATA in an IB, then RELEASE_MEM to the fence slot with INT_SEL 2 (3.2: the
	 * EOP interrupt, enabled as amdgpu_fence_driver_start_ring -> set_gfx_eop_interrupt_state does) */
	*wb(WB_GFX_IB_DST) = 0xcafedead;
	*wb(WB_GFX_FENCE) = 0;
	uint32 eop0 = ih_seen(IH_CLIENT_GRBM_CP, IH_SRC_CP_EOP);
	SET(s, CP_INT_CNTL_RING0, CP_INT_EOP, CP_INT_EOP);
	uint32 ibLen = pm4_write_data(sPkt, wb_mc(WB_GFX_IB_DST), 0xdeadbeef);
	volatile uint32* ib = win(gfx_layout[GFX_SLOT_GFX_IB].off);
	for (uint32 i = 0; i < ibLen; i++)
		ib[i] = sPkt[i];
	n = pm4_ib(sPkt, win_mc(gfx_layout[GFX_SLOT_GFX_IB].off), ibLen);
	n += pm4_release_mem(sPkt + n, wb_mc(WB_GFX_FENCE), SEQ, true);
	n += pm4_pad(sPkt + n, wptr + n);
	ring_put(GFX_SLOT_GFX_RING, wptr, n);
	wptr += n;
	W_NV(s, CP_RB0_WPTR, wptr);
	W_NV(s, CP_RB0_WPTR_HI, 0);
	bool fence = !sFault && poll_mem(wb(WB_GFX_FENCE), SEQ, &v, &dt);
	uint32 dst = *wb(WB_GFX_IB_DST);
	bool ibOk = fence && dst == 0xdeadbeef && fault_ok(s, "the IB test");
	report("%s: IB test (INDIRECT_BUFFER -> WRITE_DATA, RELEASE_MEM fence): fence 0x%08x after %lld"
		" us (%s), target 0x%08x: %s\n", s, v, (long long)dt, fence ? "signalled" : "TIMEOUT", dst,
		ibOk ? "PASS" : "FAIL");
	cp_diag(s);
	if (!ibOk)
		goto fail;
	bool irq = ih_wait(IH_CLIENT_GRBM_CP, IH_SRC_CP_EOP, eop0, &dt);
	report("%s: EOP interrupt (client 0x%02x GRBM_CP, src 0x%02x CP_EOP_INTERRUPT): %s after %lld us\n",
		s, IH_CLIENT_GRBM_CP, IH_SRC_CP_EOP, irq ? "IV decoded" : "NOT RECEIVED", (long long)dt);
	if (!irq) {
		ih_diag(s);
		goto fail;
	}
	/* step 3: the CP stays running (and MEC ME1, as during the tests); step 4: the EOP interrupt stays
	 * enabled, a job asks for it per RELEASE_MEM (INT_SEL 2: the kernel jobs; the gpu3d-ring jobs
	 * use INT_SEL 0 and raise none) */
	gate(GATE_DMUB);
	sGfx = (struct gpu3d_ring){ .buf = win(gfx_layout[GFX_SLOT_GFX_RING].off), .dwords = GFX_RING_BYTES / 4,
		.wptr = wptr, .seq = SEQ };
	sCpLive = true;
	report("%s: S7 PASS (CP gfx ring 0 left live: wptr 0x%x, seq %u)\n", s, wptr, SEQ);
	return true;
fail:
	cp_dump("S7.fail");
	cp_halt(s);
	report("%s: S7 FAIL\n", s);
	return false;
}

static void
sdma_halt(const char* s)	/* sdma_v6_0_enable(false) -> gfx_stop, then F32 HALT */
{
	gate(GATE_SDMA);
	SET(s, SDMA0_QUEUE0_RB_CNTL, 1, 0);
	SET(s, SDMA0_QUEUE0_IB_CNTL, 1, 0);
	SET(s, SDMA0_CNTL, SDMA0_CNTL_TRAP_ENABLE, 0);	/* set_trap_irq_state(DISABLE) */
	SET(s, SDMA0_F32_CNTL, 1, 1);
	report("%s: SDMA0 queue 0 disabled, F32 halted: F32_CNTL 0x%08x STATUS 0x%08x\n", s,
		rd(SDMA0_F32_CNTL), rd(SDMA0_STATUS_REG));
	gate(GATE_DMUB);
}

static void
sdma_diag(const char* s)
{
	report("%s: SDMA0 STATUS 0x%08x RB_RPTR 0x%08x rptr wb 0x%08x RB_WPTR 0x%08x F32_CNTL 0x%08x"
		" GCVM fault 0x%08x\n", s, rd(SDMA0_STATUS_REG), rd(SDMA0_QUEUE0_RB_RPTR), *wb(WB_SDMA_RPTR),
		rd(SDMA0_QUEUE0_RB_WPTR), rd(SDMA0_F32_CNTL), rd(GCVM_L2_PROTECTION_FAULT_STATUS));
}

/* commit: the 64-bit poll shadow first (F32_WPTR_POLL_ENABLE), then the registers (spec 10) */
static void
sdma_commit(const char* s, uint32 wptr)
{
	wb(WB_SDMA_WPTR)[0] = wptr * 4;
	wb(WB_SDMA_WPTR)[1] = 0;
	W_NV(s, SDMA0_QUEUE0_RB_WPTR, wptr * 4);
	W_NV(s, SDMA0_QUEUE0_RB_WPTR_HI, 0);
}

/*
 * S8 (spec 10, 12): sdma_v6_0_start (sdma_v6_0.c:779-812: enable(true), ctxempty_int_enable,
 * gfx_resume_instance 471-618, register path: no doorbell, no NBIO doorbell range), then
 * sdma_v6_0_ring_test_ring (876-936: WRITE_LINEAR 0xDEADBEEF) and the IB test (938-1016: the same
 * write plus three NOPs in an 8-dword IB, then a FENCE packet, 357-394). Pointers in bytes.
 */
static bool
gfx_sdma(void)
{
	const char* s = sReset ? "L1.sdma" : "S8.sdma";
	uint32 v = 0, n, wptr = 0;
	bigtime_t dt = 0;
	uint64 ring = win_mc(gfx_layout[GFX_SLOT_SDMA_RING].off);
	gate(GATE_SDMA);
	sFault = false;
	SET(s, SDMA0_F32_CNTL, 1, 0);			/* sdma_v6_0_enable(true): HALT 0 */
	SET(s, SDMA0_CNTL, 1u << 28, 1u << 28);	/* CTXEMPTY_INT_ENABLE */
	W(s, SDMA0_SEM_WAIT_FAIL_TIMER_CNTL, 0);
	uint32 rb = sdma_rb_cntl(rd(SDMA0_QUEUE0_RB_CNTL), GFX_RING_BYTES, false, false);
	W(s, SDMA0_QUEUE0_RB_CNTL, rb);
	W(s, SDMA0_QUEUE0_RB_RPTR, 0);
	W(s, SDMA0_QUEUE0_RB_RPTR_HI, 0);
	W(s, SDMA0_QUEUE0_RB_WPTR, 0);
	W(s, SDMA0_QUEUE0_RB_WPTR_HI, 0);
	W(s, SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO, (uint32)wb_mc(WB_SDMA_WPTR));
	W(s, SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_HI, (uint32)(wb_mc(WB_SDMA_WPTR) >> 32));
	W(s, SDMA0_QUEUE0_RB_RPTR_ADDR_HI, (uint32)(wb_mc(WB_SDMA_RPTR) >> 32));
	W(s, SDMA0_QUEUE0_RB_RPTR_ADDR_LO, (uint32)wb_mc(WB_SDMA_RPTR) & ~3u);
	rb = sdma_rb_cntl(rb, GFX_RING_BYTES, true, false);
	W(s, SDMA0_QUEUE0_RB_BASE, (uint32)(ring >> 8));
	W(s, SDMA0_QUEUE0_RB_BASE_HI, (uint32)(ring >> 40));
	W_NV(s, SDMA0_QUEUE0_MINOR_PTR_UPDATE, 1);
	W(s, SDMA0_QUEUE0_RB_WPTR, 0);
	W(s, SDMA0_QUEUE0_RB_WPTR_HI, 0);
	SET(s, SDMA0_QUEUE0_DOORBELL, 1u << 28, 0);	/* register path; DOORBELL_OFFSET kept */
	W_NV(s, SDMA0_QUEUE0_MINOR_PTR_UPDATE, 0);
	SET(s, SDMA0_WATCHDOG_CNTL, 0xff, 1);		/* max(usec_timeout / 100000, 1) */
	SET(s, SDMA0_UTCL1_CNTL, 0x600 | 0x1f, 3u << 9 | 9);	/* RESP_MODE 3, REDO_DELAY 9 */
	uint32 page = rd(SDMA0_UTCL1_PAGE);	/* read NOA (2) << 12, write BYPASS (3) << 14, LLC_NOALLOC */
	SET(s, SDMA0_UTCL1_PAGE, ~0u, (page & 0xff0fff) | 2u << 12 | 3u << 14 | 1u << 24);
	SET(s, SDMA0_F32_CNTL, 1 | 1u << 13, 0);	/* HALT 0, TH1_RESET 0 */
	W(s, SDMA0_QUEUE0_RB_CNTL, rb | 1);
	SET(s, SDMA0_QUEUE0_IB_CNTL, 1, 1);
	if (sFault || !fault_ok(s, "the SDMA queue registers"))
		goto fail;	/* a queue register refused or did not stick, or a fault */

	/* ring test */
	*wb(WB_SDMA_RING_DST) = 0xcafedead;
	n = sdma_write_linear(sPkt, wb_mc(WB_SDMA_RING_DST), 0xdeadbeef);
	n += sdma_pad(sPkt + n, wptr + n);
	ring_put(GFX_SLOT_SDMA_RING, wptr, n);
	wptr += n;
	sdma_commit(s, wptr);
	bool ringOk = !sFault && poll_mem(wb(WB_SDMA_RING_DST), 0xdeadbeef, &v, &dt);
	ringOk &= fault_ok(s, "the SDMA ring test");
	report("%s: ring test (WRITE_LINEAR, %u dwords): target 0x%08x after %lld us: %s\n", s, n, v,
		(long long)dt, ringOk ? "PASS" : "FAIL");
	sdma_diag(s);
	if (!ringOk)
		goto fail;

	/* IB test: WRITE_LINEAR + 3 NOPs in the IB, then FENCE and TRAP (3.2: the fence with
	 * AMDGPU_FENCE_FLAG_INT, sdma_v6_0.c:382-386; TRAP_ENABLE as sdma_v6_0_set_trap_irq_state) */
	*wb(WB_SDMA_IB_DST) = 0xcafedead;
	*wb(WB_SDMA_FENCE) = 0;
	uint32 trap0 = ih_seen(IH_CLIENT_GFX, IH_SRC_SDMA_TRAP);
	SET(s, SDMA0_CNTL, SDMA0_CNTL_TRAP_ENABLE, SDMA0_CNTL_TRAP_ENABLE);
	uint32 ibLen = sdma_write_linear(sPkt, wb_mc(WB_SDMA_IB_DST), 0xdeadbeef);
	while (ibLen < 8)
		sPkt[ibLen++] = 0;	/* SDMA_OP_NOP */
	volatile uint32* ib = win(gfx_layout[GFX_SLOT_SDMA_IB].off);
	for (uint32 i = 0; i < ibLen; i++)
		ib[i] = sPkt[i];
	n = sdma_ib(sPkt, wptr, win_mc(gfx_layout[GFX_SLOT_SDMA_IB].off), ibLen);
	n += sdma_fence(sPkt + n, wb_mc(WB_SDMA_FENCE), SEQ);
	n += sdma_trap(sPkt + n);
	n += sdma_pad(sPkt + n, wptr + n);
	ring_put(GFX_SLOT_SDMA_RING, wptr, n);
	wptr += n;
	sdma_commit(s, wptr);
	bool fence = !sFault && poll_mem(wb(WB_SDMA_FENCE), SEQ, &v, &dt);
	uint32 dst = *wb(WB_SDMA_IB_DST);
	bool ibOk = fence && dst == 0xdeadbeef && fault_ok(s, "the SDMA IB test");
	report("%s: IB test (INDIRECT -> WRITE_LINEAR, FENCE): fence 0x%08x after %lld us (%s), target"
		" 0x%08x: %s\n", s, v, (long long)dt, fence ? "signalled" : "TIMEOUT", dst,
		ibOk ? "PASS" : "FAIL");
	sdma_diag(s);
	if (!ibOk)
		goto fail;
	bool irq = ih_wait(IH_CLIENT_GFX, IH_SRC_SDMA_TRAP, trap0, &dt);
	report("%s: trap interrupt (client 0x%02x GFX, src 0x%02x SDMA_TRAP): %s after %lld us\n", s,
		IH_CLIENT_GFX, IH_SRC_SDMA_TRAP, irq ? "IV decoded" : "NOT RECEIVED", (long long)dt);
	if (!irq) {
		ih_diag(s);
		goto fail;
	}
	/* step 10: the trap stays enabled (SUBMIT jobs on engine DMA retire on it); queue 0 stays live */
	gate(GATE_DMUB);
	uint64 seq = sReset ? sSdma.seq : SEQ;	/* a reset keeps the timeline (sdma_reset sets the fence) */
	sSdma = (struct gpu3d_ring){ .buf = win(gfx_layout[GFX_SLOT_SDMA_RING].off), .dwords = GFX_RING_BYTES / 4,
		.wptr = wptr, .seq = seq };
	sSdmaLive = true;
	report("%s: S8 PASS (SDMA0 queue 0 left live: wptr 0x%x dwords, seq %llu, trap enabled)\n", s, wptr,
		(unsigned long long)seq);
	return true;
fail:
	sdma_halt(s);
	report("%s: S8 FAIL\n", s);
	return false;
}

bool
gfx_rings(const char** why)
{
	const char* err;
	sW = 0;
	if (!gfx_layout_ok(0, GFX_CARVE_MAP, &err)) {
		report("gfx: window layout: %s\n", err);
		*why = "the GFX window layout does not fit";
		return false;
	}
	if (!gfx_hub())
		*why = "S5 GFXHUB failed";
	else if (!gfx_golden())
		*why = "S6 golden registers failed";
	else if (!gfx_ih())
		*why = "S9 IH ring / interrupt setup failed";
	else if (!gfx_ring())
		*why = "S7 CP gfx ring (or its EOP interrupt) failed";
	else if (!gfx_sdma())
		*why = "S8 SDMA0 (or its trap interrupt) failed";
	else {
		/* step 13 C2 (D17-D19, D21): the compute ring only with gpu3d_user_compute (default false); a failure
		 * here leaves engine COMPUTE off, gfx and SDMA as they are */
		if (gHost.user_compute)
			sCmpLive = cmp_up("S7.cmp");
		return true;
	}
	gHost.gate = GATE_DMUB;
	gfx_engines_stop("gfx");	/* the CP, when S7 passed and S8 did not */
	gfx_ih_stop("gfx");
	return false;
}

/*
 * Step 3 (docs/3D-KERNEL-INTERFACE.md 6.4, 8): the live rings at run time. A kick is the ring
 * memory, then the write pointer through host_run_wr32 (RUN_GFX: CP_RB0_WPTR/HI, SDMA0 queue 0
 * RB_WPTR/HI only; never gHost.gate, which the display threads own). Every wait is bounded by
 * Linux's 2 s job timeout (amdgpu_device.c:3596). shortcut: one run-time submitter at a time
 * (sRunBusy) and completion by polling; the scheduler (step 7) and the IH fence path (step 4)
 * replace both.
 */
#define JOB_US		2000000
#define RUN_SLOTS	64	/* IBs per ring: 32-byte slots, their write targets at RUN_DST */
#define RUN_DST		0x800
static int32 sRunBusy;
static bool sRunDead;	/* a run timed out or faulted, or (step 9) gfx_reset failed: no more jobs until reboot */
/* step 7: the seq of a job that timed out (gfx_ring_hang), 0: none. While set the ring takes no job
 * (the hung one may still run); cleared once the fence passes it (kq_retire) or gfx_reset passed */
static volatile uint64 sHungSeq;
/* step 10: SDMA0 queue 0 at run time. Hung: a SUBMIT job timed out (sdma_ring_hang) until it retires or
 * sdma_reset passed; dead: sdma_reset failed (the queue is halted, no job until reboot; gfx unaffected) */
static volatile uint64 sSdmaHungSeq;
static bool sSdmaDead;
static volatile uint64 sCmpHungSeq;	/* step 13: the compute ring's, as sSdmaHungSeq (its reset is gfx_reset) */

static void
gfx_kick(void)
{
	host_run_wr32(RUN_GFX, CP_RB0_WPTR / 4, ~0u, (uint32)sGfx.wptr);
	host_run_wr32(RUN_GFX, CP_RB0_WPTR_HI / 4, ~0u, (uint32)(sGfx.wptr >> 32));
}

static void
sdma_kick(void)	/* as sdma_commit: the poll shadow first, in bytes */
{
	uint64 b = sSdma.wptr * 4;
	wb(WB_SDMA_WPTR)[0] = (uint32)b;
	wb(WB_SDMA_WPTR)[1] = (uint32)(b >> 32);
	host_run_wr32(RUN_GFX, SDMA0_QUEUE0_RB_WPTR / 4, ~0u, (uint32)b);
	host_run_wr32(RUN_GFX, SDMA0_QUEUE0_RB_WPTR_HI / 4, ~0u, (uint32)(b >> 32));
}

static uint64
gfx_fence(void)	/* RELEASE_MEM DATA_SEL 2 writes all 8 bytes; one aligned 64-bit read */
{
	return *(volatile uint64*)wb(WB_GFX_FENCE);
}

static uint64
ring_rptr(bool sdma)	/* dwords: the CP writes dwords modulo the ring, SDMA bytes */
{
	return sdma ? *wb(WB_SDMA_RPTR) / 4 : *wb(WB_GFX_RPTR);
}

static bool
seq_done(bool sdma, uint64 seq)
{
	return sdma ? gpu3d_seq32_passed(*wb(WB_SDMA_FENCE), seq) : gfx_fence() >= seq;
}

/* bounded: seq retired (fence) or, with space, n dwords free in the ring */
static bool
run_wait(bool sdma, uint64 seq, uint32 space)
{
	struct gpu3d_ring* r = sdma ? &sSdma : &sGfx;
	bigtime_t t0 = system_time();
	for (int spin = 0;; spin++) {
		if (space != 0 ? gpu3d_ring_space(r, ring_rptr(sdma)) >= space : seq_done(sdma, seq))
			return true;
		if (system_time() - t0 > JOB_US)
			return false;
		if (spin > 64)
			snooze(5);
	}
}

/*
 * n jobs back to back on one ring: IB k (in slot seq % RUN_SLOTS) writes the low 32 bits of its
 * seq to its slot's target, the frame's fence then writes seq. Before a slot is reused its last
 * job must have retired and its target must hold that job's seq (every job ran its own IB). The
 * fence must never move backwards nor past the last emitted seq. gfx: the 64-bit seq starts
 * n / 2 below a 2^32 boundary so its low dword wraps half way (RELEASE_MEM DATA_SEL 2).
 */
static bool
run_ring(const char* s, bool sdma, uint32 n)
{
	struct gpu3d_ring* r = sdma ? &sSdma : &sGfx;
	uint32 ibOff = gfx_layout[sdma ? GFX_SLOT_SDMA_IB : GFX_SLOT_GFX_IB].off;
	volatile uint32* dst = win(ibOff + RUN_DST);
	uint64 fenceMc = wb_mc(sdma ? WB_SDMA_FENCE : WB_GFX_FENCE);
	static uint32 p[256];	/* one gfx frame (<= 256 dwords); sRunBusy: one caller */
	uint32 bad = 0, back = 0, q[32];
	if (!sdma) {
		uint64 base = ((r->seq >> 32) + 1) << 32;
		if (base - n / 2 - 1 > r->seq)
			r->seq = base - n / 2 - 1;	/* forward only: the timeline stays monotonic */
	}
	uint64 first = r->seq + 1, last = sdma ? *wb(WB_SDMA_FENCE) : gfx_fence();
	bigtime_t t0 = system_time();
	for (uint32 k = 0; k < n; k++) {
		uint64 seq = r->seq + 1;
		uint32 slot = seq % RUN_SLOTS;
		if (k >= RUN_SLOTS) {
			if (!run_wait(sdma, seq - RUN_SLOTS, 0))
				goto timeout;
			bad += dst[slot] != (uint32)(seq - RUN_SLOTS);
		}
		uint32 ibLen = sdma ? sdma_write_linear(q, win_mc(ibOff + RUN_DST + slot * 4), (uint32)seq)
			: pm4_write_data(q, win_mc(ibOff + RUN_DST + slot * 4), (uint32)seq);
		while (sdma && ibLen < 8)
			q[ibLen++] = 0;	/* SDMA_OP_NOP: the 8-dword IB of the S8 test */
		volatile uint32* ib = win(ibOff + slot * 32);
		for (uint32 i = 0; i < ibLen; i++)
			ib[i] = q[i];
		uint64 ibMc = win_mc(ibOff + slot * 32);
		uint32 len = sdma ? gpu3d_sdma_job(p, r->wptr, ibMc, ibLen, fenceMc, seq)
			: gpu3d_gfx_job(p, r->wptr, ibMc, ibLen, fenceMc, seq);
		if (!run_wait(sdma, 0, len))
			goto timeout;
		gpu3d_ring_emit(r, p, len);
		r->seq = seq;
		sdma ? sdma_kick() : gfx_kick();
		uint64 f = sdma ? *wb(WB_SDMA_FENCE) : gfx_fence();
		/* sdma: the 32-bit fence widened against the seq it trails */
		if (sdma)
			f = r->seq - (uint32)((uint32)r->seq - (uint32)f);
		back += f < last || f > r->seq;
		last = f;
	}
	if (!run_wait(sdma, r->seq, 0))
		goto timeout;
	for (uint64 seq = r->seq + 1 > RUN_SLOTS ? r->seq + 1 - RUN_SLOTS : 1; seq <= r->seq; seq++)
		if (seq >= first)
			bad += dst[seq % RUN_SLOTS] != (uint32)seq;
	bigtime_t dt = system_time() - t0;
	uint64 fin = sdma ? *wb(WB_SDMA_FENCE) : gfx_fence();
	bool ok = bad == 0 && back == 0 && (sdma ? fin == (uint32)r->seq : fin == r->seq);
	report("%s: %s: %u jobs (IB + fence) seq 0x%llx..0x%llx in %lld us (%lld us/job): final fence"
		" 0x%llx, IB targets wrong %u, fence backwards/ahead %u, wptr 0x%llx dwords: %s\n", s,
		sdma ? "SDMA0 queue 0" : "CP gfx ring 0", n, (unsigned long long)first,
		(unsigned long long)r->seq, (long long)dt, (long long)(dt / n), (unsigned long long)fin, bad,
		back, (unsigned long long)r->wptr, ok ? "PASS" : "FAIL");
	return ok;
timeout:
	report("%s: %s: TIMEOUT after %lld us at seq 0x%llx (fence 0x%llx, rptr 0x%llx, wptr 0x%llx);"
		" ring stopped\n", s, sdma ? "SDMA0" : "CP gfx", (long long)(system_time() - t0),
		(unsigned long long)r->seq, (unsigned long long)(sdma ? *wb(WB_SDMA_FENCE) : gfx_fence()),
		(unsigned long long)ring_rptr(sdma), (unsigned long long)r->wptr);
	sdma ? sdma_diag(s) : cp_diag(s);
	return false;
}

status_t
gfx_run_test(uint32 n)
{
	const char* s = "gpu3d-ring";
	uint32 v;
	bigtime_t dt;
	if (!sCpLive || !sSdmaLive || sRunDead || sHungSeq != 0 || sSdmaDead || sSdmaHungSeq != 0) {
		report("%s: the rings are not live (gfx_bringup off, a stage or an earlier run failed)\n", s);
		return B_NO_INIT;
	}
	if (atomic_test_and_set(&sRunBusy, 1, 0) != 0)
		return B_BUSY;
	bool ok = run_ring(s, false, n);
	bool idle = poll(CP_STAT_REG, ~0u, 0, &v, &dt);
	report("%s: CP_STAT %s 0x%08x after %lld us, GRBM_STATUS 0x%08x\n", s, idle ? "idle" : "BUSY", v,
		(long long)dt, rd(GRBM_STATUS_REG));
	ok &= idle && fault_ok(s, "the gfx jobs");
	ok = ok && run_ring(s, true, n);
	ok = ok && fault_ok(s, "the SDMA jobs");
	report("%s: GCVM_L2_PROTECTION_FAULT_STATUS 0x%08x; %s\n", s, rd(GCVM_L2_PROTECTION_FAULT_STATUS),
		ok ? "PASS" : "FAIL");
	/* a ring that timed out or faulted takes no more jobs; it is halted at unload, not here: the
	 * halt goes through gHost.gate, which the display threads own at run time (R7) */
	sRunDead = !ok;
	atomic_set(&sRunBusy, 0);
	return ok ? B_OK : B_ERROR;
}

/*
 * Steps 4-5 (docs/3D-KERNEL-INTERFACE.md 6.4 "Completion", 8): kernel jobs on the live gfx ring, the
 * only GPU work before SUBMIT (step 7): one WRITE_DATA in the ring + RELEASE_MEM64 of the next seq,
 * with INT_SEL 2 unless the caller asks for none. The job is pending (sKq[0]) before the kick; the IH
 * bottom half retires it on the CP EOP IV, or its 1 ms poll does (ih_thread), and hands arg to
 * gpu3d_kjob_done outside the list lock. Emission shares sRunBusy with gpu3d-ring (one submitter).
 * Step 10: the same on SDMA0 queue 0 (sdma_vmjob, sKq[1], the SDMA trap IV).
 */
static uint32 sKjobPkt[512];	/* sRunBusy; a VM job frame is up to 46 + 255 dwords */

static uint64
cmp_fence(void)	/* step 13: the compute ring's RELEASE_MEM64 target */
{
	return *(volatile uint64*)wb(WB_CMP_FENCE);
}

static bool
ring_seq_done(int r, uint64 seq)
{
	return r == 2 ? cmp_fence() >= seq : seq_done(r == 1, seq);
}

/* sRunBusy (the only adder): arg pending on ring r until its fence reaches seq; false: 64 pending */
static void
kq_push(int r, uint64 seq, void* arg)
{
	struct kq* q = &sKq[r];
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&q->lock);
	q->e[q->n].seq = seq;
	q->e[q->n].arg = arg;
	atomic_add(&q->n, 1);
	release_spinlock(&q->lock);
	restore_interrupts(cs);
}

/* vm: a job in a client VM (step 6), else WRITE_DATA v at mc; wait: for ring space (bounded), else
 * B_WOULD_BLOCK at once (the step 7 scheduler) */
static status_t
kjob(const struct gpu3d_vmjob* vm, uint64 mc, uint32 v, bool intr, bool wait, void* arg, uint64* seq)
{
	if (!sCpLive || sRunDead)
		return B_NO_INIT;
	if (sHungSeq != 0)
		return B_NOT_ALLOWED;
	if (atomic_test_and_set(&sRunBusy, 1, 0) != 0)
		return B_BUSY;
	status_t st = B_OK;
	if (mc == 0)
		mc = wb_mc(WB_GFX_IB_DST);	/* the S7 IB test's target: a scratch dword */
	uint32 n = vm != NULL ? gpu3d_gfx_vmjob(sKjobPkt, sGfx.wptr, vm, wb_mc(WB_GFX_FENCE), sGfx.seq, sGfx.seq + 1)
		: gpu3d_gfx_kjob(sKjobPkt, sGfx.wptr, mc, v, wb_mc(WB_GFX_FENCE), sGfx.seq + 1, intr);
	if (atomic_get(&sKq[0].n) == KJOB_MAX)
		st = B_BUSY;	/* only kq_retire removes entries, and sRunBusy keeps other adders out */
	else if (!wait && gpu3d_ring_space(&sGfx, ring_rptr(false)) < n)
		st = B_WOULD_BLOCK;
	else if (wait && !run_wait(false, 0, n))
		st = B_TIMED_OUT;	/* the ring is stuck: no job, nothing pending */
	if (st == B_OK) {
		gpu3d_ring_emit(&sGfx, sKjobPkt, n);
		*seq = ++sGfx.seq;
		kq_push(0, sGfx.seq, arg);
		gfx_kick();
	}
	atomic_set(&sRunBusy, 0);
	if (st == B_OK && sIh.sem >= 0)
		release_sem_etc(sIh.sem, 1, B_DO_NOT_RESCHEDULE);	/* the bottom half starts its 1 ms poll */
	return st;
}

status_t
gfx_kjob(uint64 mc, uint32 v, bool intr, bool wait, void* arg, uint64* seq)
{
	return kjob(NULL, mc, v, intr, wait, arg, seq);
}

status_t
gfx_vmjob(const struct gpu3d_vmjob* j, bool wait, void* arg, uint64* seq)
{
	if (j->vmid == 0 || j->vmid > 15 || j->nib == 0 || j->nib > GPU3D_VMJOB_IBS)
		return B_BAD_VALUE;	/* never VMID 0: client jobs stay off the FB aperture (spec 7.2 item 5) */
	for (uint32 i = 0; i < j->nib; i++)
		if (j->ib_dw[i] == 0 || (j->ib_va[i] & 3) != 0)
			return B_BAD_VALUE;
	return kjob(j, 0, 0, true, wait, arg, seq);
}

/*
 * Step 10: one SUBMIT job on SDMA0 queue 0 (gpu3d_sdma_vmjob: VM bind and flush when j->pt_base, the IBs at
 * the VMID, FENCE + TRAP); j NULL: a dependency job (fence and trap only). Never waits for ring space
 * (B_WOULD_BLOCK). Errors as gfx_kjob's; retired on the SDMA trap IV or the 1 ms poll.
 */
status_t
sdma_vmjob(const struct gpu3d_vmjob* j, void* arg, uint64* seq)
{
	if (j != NULL && (j->vmid == 0 || j->vmid > 15 || j->nib > GPU3D_VMJOB_IBS))
		return B_BAD_VALUE;	/* never VMID 0 (spec 7.2 item 5) */
	for (uint32 i = 0; j != NULL && i < j->nib; i++)
		if (j->ib_dw[i] == 0 || (j->ib_va[i] & 0x1f) != 0)
			return B_BAD_VALUE;	/* the INDIRECT base is 32-byte aligned (sdma_v6_0.c:287) */
	if (!sSdmaLive || sSdmaDead || sRunDead)
		return B_NO_INIT;
	if (sSdmaHungSeq != 0)
		return B_NOT_ALLOWED;
	if (atomic_test_and_set(&sRunBusy, 1, 0) != 0)
		return B_BUSY;
	status_t st = B_OK;
	uint32 n = gpu3d_sdma_vmjob(sKjobPkt, sSdma.wptr, j, wb_mc(WB_SDMA_FENCE), sSdma.seq, sSdma.seq + 1);
	if (atomic_get(&sKq[1].n) == KJOB_MAX)
		st = B_BUSY;
	else if (gpu3d_ring_space(&sSdma, ring_rptr(true)) < n)
		st = B_WOULD_BLOCK;
	if (st == B_OK) {
		gpu3d_ring_emit(&sSdma, sKjobPkt, n);
		*seq = ++sSdma.seq;
		kq_push(1, sSdma.seq, arg);
		sdma_kick();
	}
	atomic_set(&sRunBusy, 0);
	if (st == B_OK && sIh.sem >= 0)
		release_sem_etc(sIh.sem, 1, B_DO_NOT_RESCHEDULE);
	return st;
}

/* step 7: the job at seq timed out; the ring takes no job until the fence passes it */
void
gfx_ring_hang(uint64 seq)
{
	sHungSeq = seq;
	report("gpu3d: gfx ring 0 HUNG at seq %llu (fence %llu, rptr 0x%llx, wptr 0x%llx, CP_STAT 0x%08x, GRBM_STATUS"
		" 0x%08x): no job is emitted until it retires\n", (unsigned long long)seq, (unsigned long long)gfx_fence(),
		(unsigned long long)ring_rptr(false), (unsigned long long)sGfx.wptr, rd(CP_STAT_REG), rd(GRBM_STATUS_REG));
}

void
sdma_ring_hang(uint64 seq)
{
	sSdmaHungSeq = seq;
	report("gpu3d: SDMA0 queue 0 HUNG at seq %llu (fence 0x%08x, rptr 0x%llx, wptr 0x%llx, SDMA0_STATUS 0x%08x,"
		" F32_CNTL 0x%08x): no job is emitted until it retires\n", (unsigned long long)seq, *wb(WB_SDMA_FENCE),
		(unsigned long long)ring_rptr(true), (unsigned long long)sSdma.wptr, rd(SDMA0_STATUS_REG), rd(SDMA0_F32_CNTL));
}

bool
gfx_seq_done(uint64 seq)
{
	return gfx_fence() >= seq;
}

bool
sdma_seq_done(uint64 seq)
{
	return seq_done(true, seq);
}

/* the kernel jobs ring r's fence has reached (all: every one); irq: found on its IV, else by the poll */
static void
kq_retire(int r, bool irq, bool all)
{
	struct kq* q = &sKq[r];
	void* done[KJOB_MAX];
	int n = 0, k = 0;
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&q->lock);
	for (int i = 0; i < q->n; i++) {
		if (all || ring_seq_done(r, q->e[i].seq))
			done[n++] = q->e[i].arg;
		else
			q->e[k++] = q->e[i];
	}
	atomic_set(&q->n, k);
	release_spinlock(&q->lock);
	restore_interrupts(cs);
	volatile uint64* hung = r == 0 ? &sHungSeq : r == 1 ? &sSdmaHungSeq : &sCmpHungSeq;
	uint64 h = *hung;
	if (h != 0 && ring_seq_done(r, h)) {
		*hung = 0;
		report("gpu3d: %s: the hung job (seq %llu) retired; the ring takes jobs again\n",
			r == 0 ? "gfx ring 0" : r == 1 ? "SDMA0 queue 0" : "compute ring", (unsigned long long)h);
	}
	for (int i = 0; i < n; i++)
		gpu3d_kjob_done(done[i], irq);
}

/* the rings idle (bounded), then halted as the stages' failure paths do, through gHost.gate: only
 * where no display code runs (the bring-up's failure path, uninit_driver) */
void
gfx_engines_stop(const char* s)
{
	uint32 v;
	bigtime_t dt;
	if (sCmpLive) {	/* step 13: idle (bounded), its kernel jobs completed, the HQD deactivated (no dequeue) */
		bigtime_t t0 = system_time();
		while (cmp_fence() < sCmp.seq && system_time() - t0 < JOB_US)
			snooze(100);
		bool idle = cmp_fence() >= sCmp.seq;
		kq_retire(2, false, true);
		sCmpLive = false;
		struct host_bank_op off = { CP_HQD_ACTIVE / 4, 0, true };
		if (idle && host_run_hqd(GFX_HQD_SEL, &off, 1))
			sCmpUp = false;
		report("%s: compute ring %s at seq 0x%llx; HQD %s\n", s, idle ? "idle" : "NOT idle",
			(unsigned long long)sCmp.seq, sCmpUp ? "left active (the CP halt stops the MEC)" : "deactivated");
	}
	if (sCpLive) {
		bool idle = run_wait(false, sGfx.seq, 0) && poll(CP_STAT_REG, ~0u, 0, &v, &dt);
		report("%s: CP gfx ring 0 %s at seq 0x%llx\n", s, idle ? "idle" : "NOT idle",
			(unsigned long long)sGfx.seq);
		kq_retire(0, false, true);	/* every kernel job: one that did not run still completes */
		sCpLive = false;
		cp_halt(s);
	}
	if (sSdmaLive) {
		bool idle = !sSdmaDead && run_wait(true, sSdma.seq, 0);
		report("%s: SDMA0 queue 0 %s at seq 0x%llx\n", s, idle ? "idle" : "NOT idle",
			(unsigned long long)sSdma.seq);
		kq_retire(1, false, true);
		sSdmaLive = false;
		sdma_halt(s);
	}
}

/*
 * Step 9 L1 (docs/3D-KERNEL-INTERFACE.md 6.4 "Hang and recovery", D8, U10): gfx ring 0 back after a SUBMIT
 * job timed out, from the scheduler thread (its caller holds sEmitLock: no SUBMIT or gpu3d-vm job is
 * emitted meanwhile; sRunBusy keeps gpu3d-ring and the kernel jobs out). From gfx_v11_0_soft_reset
 * (gfx_v11_0.c:5199-5330), what this register-programmed ring needs: RLC safe mode when the RLC runs
 * (set/unset_safe_mode, 5479-5501); as the spec orders, PFP/ME halted (cp_halt: CP_ME_CNTL, also MEC ME1;
 * its idle poll times out on the hung CP, 100 ms); GRBM_SOFT_RESET CP|GFX|CPF|CPC|CPG on, 50 us, off;
 * CP_SOFT_RESET_CNTL.CMP_HQD_REG_RESET (self-clearing); safe mode off; S5's CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE
 * again (a CP register); then cp_resume's gfx part, which is S7 (gfx_ring: doorbell range, rings 0/1, MQD,
 * MEC ME1 and PFP/ME unhalt, clear state, ring and IB test with the EOP IV) after the write-back pointers and
 * the MQD are zeroed as S5 left them. Left out: the gfx HQD dequeue requests and CP_VMID_RESET under
 * CP_GFX_INDEX_MUTEX (haiku780: either makes the hung CP save its queue state to MC address 0, the save
 * area of an MQD no MES set up, a VMID-0 GCVM fault per reset; the GRBM soft reset alone recovers the CP),
 * CP_INT_CNTL (its busy/idle interrupts are off here), the compute HQD dequeue (no compute queue mapped),
 * CP_ME_CNTL = 0 after the reset (S7 unhalts), CP_MEC_RS64_CNTL (F32 firmware), MES and KIQ (none). Every
 * write is RUN_RESET (gfx_reset_runtime_allows); waits are bounded. Pass: the fence is set to the last seq
 * emitted and every kernel job pending on the old ring goes to gpu3d_kjob_done (the caller marked the
 * SUBMIT ones lost). Fail: sRunDead (S7's failure path halted the CP); the pending jobs stay pending.
 * Step 13 C4 (D20): with the compute ring live, its HQD (cleared by CMP_HQD_REG_RESET, never dequeued) is loaded
 * again after S7 (cmp_up, its timeline continued) and its pending jobs complete as gfx's do; if it does not come
 * back, gfx still passes and the compute ring stays off (engine COMPUTE dead).
 */
bool
gfx_reset(void)
{
	const char* s = "L1.reset";
	uint32 v;
	bigtime_t dt, t0 = system_time();
	if (!sCpLive || sRunDead)
		return false;
	while (atomic_test_and_set(&sRunBusy, 1, 0) != 0) {	/* gpu3d-ring or an emission: bounded by its own 2 s */
		if (system_time() - t0 > 2 * JOB_US) {
			report("%s: the ring's other submitter stayed busy: no reset\n", s);
			return false;
		}
		snooze(1000);
	}
	gfx_vm_fault_poll();	/* a fault the hung job left: its client's, and the sticky status clear for S7 */
	uint64 seq = sGfx.seq;
	uint32 cfg0 = rd(SH_MEM_CONFIG), grbm0 = rd(GRBM_CNTL), tcp0 = rd(TCP_CNTL), gcr0 = rd(CPF_GCR_CNTL);
	report("%s: CP_STAT 0x%08x GRBM_STATUS 0x%08x CP_ME_CNTL 0x%08x CP_GFX_HQD_ACTIVE 0x%08x, rptr wb 0x%x wptr"
		" 0x%llx, fence 0x%llx, last seq 0x%llx\n", s, rd(CP_STAT_REG), rd(GRBM_STATUS_REG), rd(CP_ME_CNTL),
		rd(CP_GFX_HQD_ACTIVE), *wb(WB_GFX_RPTR), (unsigned long long)sGfx.wptr, (unsigned long long)gfx_fence(),
		(unsigned long long)seq);
	sReset = true;
	sFault = false;
	sW = 0;
	bool rlc = (rd(RLC_CNTL) & 1) != 0, safe = false;
	if (rlc) {
		W_NV(s, RLC_SAFE_MODE, 1u | 1u << 1);	/* CMD, MESSAGE 1: enter */
		safe = poll(RLC_SAFE_MODE, 1, 0, &v, &dt);
	}
	report("%s: RLC %s; HQDs before the reset: CP_HQD_ACTIVE 0x%08x CP_GFX_HQD_ACTIVE 0x%08x\n", s, !rlc
		? "not running (no safe mode)" : safe ? "in safe mode" : "SAFE MODE NOT ACKED", rd(CP_HQD_ACTIVE),
		rd(CP_GFX_HQD_ACTIVE));
	cp_halt(s);	/* the spec's order: PFP/ME halted before the reset */
	uint32 g0 = rd(GRBM_SOFT_RESET);
	W_NV(s, GRBM_SOFT_RESET, g0 | GRBM_SOFT_RESET_CP_GFX);
	uint32 g1 = rd(GRBM_SOFT_RESET);
	snooze(50);
	W_NV(s, GRBM_SOFT_RESET, rd(GRBM_SOFT_RESET) & ~GRBM_SOFT_RESET_CP_GFX);
	uint32 g2 = rd(GRBM_SOFT_RESET);
	W_NV(s, CP_SOFT_RESET_CNTL, rd(CP_SOFT_RESET_CNTL) | 1u << 2);	/* CMP_HQD_REG_RESET: self-clearing */
	if (rlc)
		W_NV(s, RLC_SAFE_MODE, 1u);	/* CMD, MESSAGE 0: exit */
	report("%s: GRBM_SOFT_RESET 0x%08x -> 0x%08x -> 0x%08x; CP_STAT 0x%08x GRBM_STATUS 0x%08x CP_ME_CNTL 0x%08x"
		" CP_GFX_HQD_ACTIVE 0x%08x\n", s, g0, g1, g2, rd(CP_STAT_REG), rd(GRBM_STATUS_REG), rd(CP_ME_CNTL),
		rd(CP_GFX_HQD_ACTIVE));
	SET(s, CP_DEBUG, 1u << 15, 1u << 15);
	volatile uint32* m = win(gfx_layout[GFX_SLOT_GFX_MQD].off);
	for (uint32 i = 0; i < gfx_layout[GFX_SLOT_GFX_MQD].size / 4; i++)
		m[i] = 0;
	wb(WB_GFX_RPTR)[0] = wb(WB_GFX_WPTR)[0] = wb(WB_GFX_WPTR)[1] = 0;
	wb(WB_GFX1_RPTR)[0] = wb(WB_GFX1_WPTR)[0] = wb(WB_GFX1_WPTR)[1] = 0;
	gfx_vm_fault_poll();	/* S7 needs the sticky status 0; a fault the reset caused is logged, not left */
	bool ok = !sFault && gfx_ring();
	/* step 13 C4 (D20): the compute HQD went with CMP_HQD_REG_RESET; loaded again, its timeline continued */
	bool cmp = sCmpLive, cmpOk = cmp && ok && cmp_up("L1.cmp");
	sReset = false;
	report("%s: S6 state after the reset (not rewritten): SH_MEM_CONFIG 0x%08x -> 0x%08x, GRBM_CNTL 0x%08x ->"
		" 0x%08x, TCP_CNTL 0x%08x -> 0x%08x, CPF_GCR_CNTL 0x%08x -> 0x%08x; %d writes\n", s, cfg0, rd(SH_MEM_CONFIG),
		grbm0, rd(GRBM_CNTL), tcp0, rd(TCP_CNTL), gcr0, rd(CPF_GCR_CNTL), sW);
	if (!(cmp && ok))
		sCmpUp = false;	/* step 13 C1: CMP_HQD_REG_RESET cleared the compute HQD (cmp_up loads it again) */
	if (cmp && cmpOk)
		sCmpHungSeq = 0;
	else if (cmp) {
		sCmpLive = false;
		report("%s: the compute ring did not come back: engine COMPUTE is dead until reboot\n", s);
	}
	if (ok) {
		sGfx.seq = seq;	/* the timeline goes on: every job emitted before the reset counts as reached */
		*(volatile uint64*)wb(WB_GFX_FENCE) = seq;
		sHungSeq = 0;
	} else
		sRunDead = true;
	atomic_set(&sRunBusy, 0);
	report("%s: %s after %lld us\n", s, ok ? "PASS, gfx ring 0 takes jobs again" : "FAIL, gfx ring 0 is dead (L3)",
		(long long)(system_time() - t0));
	if (ok)
		kq_retire(0, false, true);
	if (ok && cmp) {	/* the CP reset took every compute job: none can run any more */
		if (!cmpOk)
			*(volatile uint64*)wb(WB_CMP_FENCE) = sCmp.seq;
		kq_retire(2, false, true);
	}
	return ok;
}

/*
 * Step 10 L1 for SDMA (docs/3D-KERNEL-INTERFACE.md 6.4 "Hang and recovery", D8): SDMA0 queue 0 back after a
 * SUBMIT job on engine DMA timed out, from the scheduler thread (its caller holds sEmitLock; sRunBusy keeps
 * every other submitter out). sdma_v6_0_soft_reset (sdma_v6_0.c:735-768) for instance 0: gfx_stop (QUEUE0
 * RB_CNTL.RB_ENABLE and IB_CNTL.IB_ENABLE 0), SDMA0_FREEZE.FREEZE, F32_CNTL HALT | TH1_RESET, QUEUE0_PREEMPT 0,
 * 100 us, GRBM_SOFT_RESET = SOFT_RESET_SDMA0 only, 100 us, 0, 100 us; then FREEZE cleared if the reset left it,
 * the write-back pointers zeroed and sdma_v6_0_start, which is S8 (enable, queue 0 registers, ring and IB test
 * with the trap IV). The gfx ring, the CP, the RLC and the display are not touched: every write is
 * RUN_SDMA_RESET (gfx_sdma_reset_runtime_allows). Pass: the fence is set to the last seq emitted and every
 * kernel job pending on the old queue goes to gpu3d_kjob_done. Fail: sSdmaDead (S8's failure path halted the
 * queue and the F32); the pending jobs stay pending; gfx ring 0 goes on.
 */
bool
sdma_reset(void)
{
	const char* s = "L1.sdma";
	bigtime_t t0 = system_time();
	if (!sSdmaLive || sSdmaDead || sRunDead)
		return false;
	while (atomic_test_and_set(&sRunBusy, 1, 0) != 0) {
		if (system_time() - t0 > 2 * JOB_US) {
			report("%s: the ring's other submitter stayed busy: no reset\n", s);
			return false;
		}
		snooze(1000);
	}
	gfx_vm_fault_poll();	/* a fault the hung job left: its client's, and the sticky status clear for S8 */
	uint64 seq = sSdma.seq;
	report("%s: SDMA0_STATUS 0x%08x F32_CNTL 0x%08x FREEZE 0x%08x RB_RPTR 0x%08x rptr wb 0x%x wptr 0x%llx, fence"
		" 0x%08x, last seq 0x%llx\n", s, rd(SDMA0_STATUS_REG), rd(SDMA0_F32_CNTL), rd(SDMA0_FREEZE),
		rd(SDMA0_QUEUE0_RB_RPTR), *wb(WB_SDMA_RPTR), (unsigned long long)sSdma.wptr, *wb(WB_SDMA_FENCE),
		(unsigned long long)seq);
	sReset = true;
	sResetCls = RUN_SDMA_RESET;
	sFault = false;
	sW = 0;
	SET(s, SDMA0_QUEUE0_RB_CNTL, 1, 0);
	SET(s, SDMA0_QUEUE0_IB_CNTL, 1, 0);
	w(s, "SDMA0_FREEZE", SDMA0_FREEZE, rd(SDMA0_FREEZE) | 1u << 4, 0);
	w(s, "SDMA0_F32_CNTL", SDMA0_F32_CNTL, rd(SDMA0_F32_CNTL) | 1u | 1u << 13, 0);	/* HALT | TH1_RESET */
	W_NV(s, SDMA0_QUEUE0_PREEMPT, 0);
	snooze(100);
	uint32 g0 = rd(GRBM_SOFT_RESET);
	W_NV(s, GRBM_SOFT_RESET, GRBM_SOFT_RESET_SDMA0);
	uint32 g1 = rd(GRBM_SOFT_RESET);
	snooze(100);
	W_NV(s, GRBM_SOFT_RESET, 0);
	uint32 g2 = rd(GRBM_SOFT_RESET);
	snooze(100);
	report("%s: GRBM_SOFT_RESET 0x%08x -> 0x%08x -> 0x%08x; SDMA0_STATUS 0x%08x F32_CNTL 0x%08x FREEZE 0x%08x"
		" CNTL 0x%08x RB_CNTL 0x%08x\n", s, g0, g1, g2, rd(SDMA0_STATUS_REG), rd(SDMA0_F32_CNTL), rd(SDMA0_FREEZE),
		rd(SDMA0_CNTL), rd(SDMA0_QUEUE0_RB_CNTL));
	if ((rd(SDMA0_FREEZE) & 1u << 4) != 0)
		w(s, "SDMA0_FREEZE", SDMA0_FREEZE, rd(SDMA0_FREEZE) & ~(1u << 4), 1u << 4);
	wb(WB_SDMA_RPTR)[0] = wb(WB_SDMA_RPTR)[1] = wb(WB_SDMA_WPTR)[0] = wb(WB_SDMA_WPTR)[1] = 0;
	gfx_vm_fault_poll();	/* S8 needs the sticky status 0 */
	bool ok = !sFault && gfx_sdma();
	sReset = false;
	sResetCls = RUN_RESET;
	if (ok) {
		sSdma.seq = seq;	/* gfx_sdma kept it; every job emitted before the reset counts as reached */
		*wb(WB_SDMA_FENCE) = (uint32)seq;
		sSdmaHungSeq = 0;
	} else
		sSdmaDead = true;
	atomic_set(&sRunBusy, 0);
	report("%s: %s after %lld us (%d writes)\n", s, ok ? "PASS, SDMA0 queue 0 takes jobs again"
		: "FAIL, SDMA0 queue 0 is dead (DMA only; gfx ring 0 goes on)", (long long)(system_time() - t0), sW);
	if (ok)
		kq_retire(1, false, true);
	return ok;
}

/*
 * Step 13 C0/C1 (docs/3D-STEP13-PLAN.md 6, D16/D17): does the F32 MEC firmware run a compute HQD that no MES or
 * KIQ mapped? Dev commands only, no SUBMIT; gfx ring 0 keeps running.
 * cmp-survey (C0): read only: the BARs, the MEC/MES firmware headers, the CPC/MES/RLC-scheduler/doorbell
 *   registers, the MES pipes' version and the 16 HQDs of ME1 through GRBM_GFX_CNTL bank selects (the only writes).
 * cmp-ring <n> <kick> (C1): MEC ME1 pipe 0 queue 0 as a kernel queue at VMID 0 in the GFX window. The MQD as
 *   gfx_v11_0_compute_mqd_init fills it (gfx_v11_0.c:4382-4525: PRIV_STATE | KMD_QUEUE, no doorbell, 2 KiB EOP,
 *   8 KiB ring), loaded as hqd_load_v11 (amdgpu_amdkfd_gfx_v11.c:165-257: the register block from the MQD, the
 *   EOP fetcher, ACTIVE), except that DOORBELL_EN stays 0 and RLC_CP_SCHEDULERS (KFD's HIQ marker) is left alone.
 *   Then n jobs, each WRITE_DATA of a pattern + RELEASE_MEM64 of its seq (INT_SEL 0), kicked by kick: wptr (CPU
 *   write of CP_HQD_PQ_WPTR_LO/HI in the queue's bank), poll1 (hqd_load_v11's one-shot CP_PQ_WPTR_POLL_CNTL1
 *   trigger on the wptr write-back) or poll (CP_PQ_WPTR_POLL_CNTL.EN, periodic), each waited for (JOB_US), its
 *   pattern and fence checked. Then the poll registers as found and, when idle, CP_HQD_ACTIVE 0 (as
 *   gfx_v11_0_kiq_init_register's SR-IOV path); never a dequeue request (no context-save area, plan 5). A timeout
 *   leaves the HQD active: cmp-reset (gfx_reset, L1, CMP_HQD_REG_RESET) clears it.
 * Every bank batch is host_run_hqd (RUN_HQD) under gpu3d_emit_lock.
 */
#define MQD_HQD		128	/* v11_compute_mqd.cp_mqd_base_addr_lo: CP_MQD_BASE_ADDR's dword */
#define HQD_REGS	((CP_HQD_PQ_WPTR_HI - CP_MQD_BASE_ADDR) / 4 + 1)
#define HQD(reg)	(MQD_HQD + ((reg) - CP_MQD_BASE_ADDR) / 4)
static int32 sCmpBusy;
static uint32 sCmpPkt[256];

static bool
hqd_batch(uint32 sel, struct host_bank_op* op, int n)
{
	if (!gpu3d_emit_lock(true))
		return false;
	bool ok = host_run_hqd(sel, op, n);
	gpu3d_emit_lock(false);
	return ok;
}

/* one ME1 HQD's registers, read in its bank; *active its CP_HQD_ACTIVE (NULL: not wanted) */
static bool
hqd_report(const char* s, uint32 pipe, uint32 queue, uint32* active)
{
	static const struct { const char* name; uint32 off; } kHqd[] = {
		{ "ACTIVE", CP_HQD_ACTIVE }, { "VMID", CP_HQD_VMID }, { "MQD", CP_MQD_BASE_ADDR },
		{ "MQD_HI", CP_MQD_BASE_ADDR + 4 }, { "PQ_BASE", CP_HQD_PQ_BASE }, { "PQ_CNTL", CP_HQD_PQ_CONTROL },
		{ "RPTR", CP_HQD_PQ_RPTR }, { "WPTR", CP_HQD_PQ_WPTR_LO }, { "DOORBELL", CP_HQD_PQ_DOORBELL_CONTROL },
		{ "DEQ_REQ", CP_HQD_DEQUEUE_REQUEST }, { "DEQ_ST", CP_HQD_DEQUEUE_STATUS }, { "EOP", CP_HQD_EOP_BASE_ADDR },
		{ "EOP_CNTL", CP_HQD_EOP_CONTROL }, { "EOP_RPTR", CP_HQD_EOP_RPTR }, { "CTX_SAVE", CP_HQD_CTX_SAVE_BASE_ADDR_LO },
		{ "ERROR", CP_HQD_ERROR }, { "QUANTUM", CP_HQD_QUANTUM },	/* step 13 C5: cmp-hostile reads both */
	};
	enum { N = sizeof(kHqd) / sizeof(kHqd[0]) };
	struct host_bank_op op[N];
	char line[400];
	int len = 0;
	for (int i = 0; i < N; i++)
		op[i] = (struct host_bank_op){ kHqd[i].off / 4, 0, false };
	if (!hqd_batch(1u << 2 | pipe | queue << 8, op, N)) {
		report("%s: ME1 pipe %u queue %u: bank read refused\n", s, pipe, queue);
		return false;
	}
	for (int i = 0; i < N && len < (int)sizeof(line); i++)
		len += snprintf(line + len, sizeof(line) - len, " %s %08x", kHqd[i].name, op[i].v);
	report("%s: ME1.%u.%u:%s\n", s, pipe, queue, line);
	if (active != NULL)
		*active = op[0].v;
	return true;
}

static status_t
cmp_survey(void)
{
	const char* s = "cmp-survey";
	const pci_info* p = &gHost.pci;
	static const struct { const char* name; uint32 off; } kCp[] = {
		{ "CP_MEC_CNTL", CP_MEC_CNTL }, { "CP_MEC_RS64_CNTL", CP_MEC_RS64_CNTL }, { "CP_MES_CNTL", CP_MES_CNTL },
		{ "CP_MEC1_INSTR_PNTR", CP_MEC1_INSTR_PNTR }, { "CP_CPC_STATUS", CP_CPC_STATUS },
		{ "CP_CPC_BUSY_STAT", CP_CPC_STATUS + 4 }, { "CP_CPC_STALLED_STAT1", CP_CPC_STATUS + 8 },
		{ "CP_STAT", CP_STAT_REG }, { "GRBM_STATUS", GRBM_STATUS_REG }, { "RLC_CP_SCHEDULERS", RLC_CP_SCHEDULERS },
		{ "CP_PQ_STATUS", CP_PQ_STATUS }, { "CP_PQ_WPTR_POLL_CNTL", CP_PQ_WPTR_POLL_CNTL },
		{ "CP_PQ_WPTR_POLL_CNTL1", CP_PQ_WPTR_POLL_CNTL1 }, { "CP_ME1_PIPE0_INT_CNTL", CP_ME1_PIPE0_INT_CNTL },
		{ "CP_MEC_DOORBELL_RANGE_LOWER", CP_MEC_DOORBELL_RANGE_LOWER },
		{ "CP_MEC_DOORBELL_RANGE_UPPER", CP_MEC_DOORBELL_RANGE_UPPER },
		{ "CP_RB_DOORBELL_RANGE_LOWER", CP_RB_DOORBELL_RANGE_LOWER },
		{ "CP_RB_DOORBELL_RANGE_UPPER", CP_RB_DOORBELL_RANGE_UPPER },
		{ "RCC_DOORBELL_APER_EN", RCC_DOORBELL_APER_EN }, { "GCVM_FAULT_STATUS", GCVM_L2_PROTECTION_FAULT_STATUS },
	};
	for (int i = 0; i < 6; i++)
		report("%s: BAR%d 0x%08x size 0x%08x flags 0x%02x\n", s, i, p->u.h0.base_registers[i],
			p->u.h0.base_register_sizes[i], p->u.h0.base_register_flags[i]);
	report("%s: firmware headers: MEC ucode 0x%08x feature %u, MES (sched pipe) ucode 0x%08x, MES1 (KIQ pipe) ucode"
		" 0x%08x\n", s, gHost.g3.fw[GFX_FW_MEC][0], gHost.g3.fw[GFX_FW_MEC][1], gHost.g3.fw[GFX_FW_MES][0],
		gHost.g3.fw[GFX_FW_MES1][0]);
	for (size_t i = 0; i < sizeof(kCp) / sizeof(kCp[0]); i++)
		report("%s: %-28s [0x%05x] 0x%08x\n", s, kCp[i].name, kCp[i].off, rd(kCp[i].off));
	for (uint32 pipe = 0; pipe < 2; pipe++) {	/* mes_v11_0_get_fw_version: soc21_grbm_select(3, pipe, 0, 0) */
		struct host_bank_op op[2] = { { CP_MES_GP3_LO / 4, 0, false }, { CP_MES_INSTR_PNTR / 4, 0, false } };
		if (!hqd_batch(3u << 2 | pipe, op, 2)) {
			report("%s: MES pipe %u: bank read refused\n", s, pipe);
			return B_NOT_ALLOWED;
		}
		report("%s: MES pipe %u: CP_MES_GP3_LO (firmware version) 0x%08x CP_MES_INSTR_PNTR 0x%08x\n", s, pipe,
			op[0].v, op[1].v);
	}
	for (uint32 pipe = 0; pipe < 4; pipe++)
		for (uint32 q = 0; q < 4; q++)
			if (!hqd_report(s, pipe, q, NULL))
				return B_NOT_ALLOWED;
	report("%s: done; written: GRBM_GFX_CNTL bank selects only, each set back to 0\n", s);
	return B_OK;
}

/* the wptr write-back always (the polls read it), then kick 0: the HQD's wptr registers, 1: the one-shot poll */
static bool
cmp_kick(int kick)
{
	volatile uint32* pw = wb(WB_CMP_WPTR);
	pw[0] = (uint32)sCmp.wptr;
	pw[1] = (uint32)(sCmp.wptr >> 32);
	if (kick == 2)
		return true;
	struct host_bank_op op[2] = { { CP_HQD_PQ_WPTR_LO / 4, (uint32)sCmp.wptr, true },
		{ CP_HQD_PQ_WPTR_HI / 4, (uint32)(sCmp.wptr >> 32), true } };
	if (kick == 1)
		op[0] = (struct host_bank_op){ CP_PQ_WPTR_POLL_CNTL1 / 4, 1, true };	/* QUEUE_MASK: pipe 0 queue 0 */
	return hqd_batch(GFX_HQD_SEL, op, kick == 1 ? 1 : 2);
}

/*
 * The MQD of ME1 pipe 0 queue 0 as gfx_v11_0_compute_mqd_init fills it (gfx_v11_0.c:4382-4525), in a zeroed
 * window with the ring, EOP and write-back slots zeroed too; then the hqd_load_v11 batch for it into op
 * (amdgpu_amdkfd_gfx_v11.c:165-257: the register block, DOORBELL_CONTROL 0, kick 1/2: the one-shot / periodic
 * wptr poll (C1), INIT_FETCHER, ACTIVE); returns the op count, 0 when the window did not read back zero
 */
static int
cmp_mqd(const char* s, struct host_bank_op* op, int kick, uint32 poll0)
{
	uint32 ringOff = gfx_layout[GFX_SLOT_CMP_RING].off, mqdOff = gfx_layout[GFX_SLOT_CMP_MQD].off;
	uint32 eopOff = gfx_layout[GFX_SLOT_CMP_EOP].off;
	uint64 ring = win_mc(ringOff), mqd = win_mc(mqdOff), eop = win_mc(eopOff);
	if (!zero(s, ringOff, GFX_RING_BYTES) || !zero(s, mqdOff, 0x1000) || !zero(s, eopOff, 0x1000))
		return 0;
	wb(WB_CMP_RPTR)[0] = wb(WB_CMP_WPTR)[0] = wb(WB_CMP_WPTR)[1] = 0;
	volatile uint32* m = win(mqdOff);
	m[0] = 0xc0310800;	/* header */
	m[11] = 1;		/* compute_pipelinestat_enable */
	for (int i = 23; i <= 26; i++)
		m[i] = 0xffffffff;	/* compute_static_thread_mgmt_se0-3 */
	m[32] = 7;		/* compute_misc_reserved */
	m[HQD(CP_HQD_EOP_BASE_ADDR)] = (uint32)(eop >> 8);
	m[HQD(CP_HQD_EOP_BASE_ADDR) + 1] = (uint32)(eop >> 40);
	m[HQD(CP_HQD_EOP_CONTROL)] = 8;	/* default 6, EOP_SIZE (5:0) order_base_2(2048 / 4) - 1 */
	m[HQD(CP_MQD_BASE_ADDR)] = (uint32)mqd & ~3u;
	m[HQD(CP_MQD_BASE_ADDR) + 1] = (uint32)(mqd >> 32);
	m[HQD(CP_MQD_CONTROL)] = 0x100;	/* default, VMID 0 */
	m[HQD(CP_HQD_PQ_BASE)] = (uint32)(ring >> 8);
	m[HQD(CP_HQD_PQ_BASE) + 1] = (uint32)(ring >> 40);
	/* default 0x00308509 with QUEUE_SIZE order(8 KiB / 4) - 1, RPTR_BLOCK_SIZE order(4 KiB / 4) - 1,
	 * UNORD_DISPATCH, PRIV_STATE and KMD_QUEUE (a kernel queue) */
	m[HQD(CP_HQD_PQ_CONTROL)] = (0x00308509u & ~0x3f3fu) | 10u | 9u << 8 | 1u << 28 | 1u << 30 | 1u << 31;
	m[HQD(CP_HQD_PQ_RPTR_REPORT_ADDR)] = (uint32)wb_mc(WB_CMP_RPTR) & ~3u;
	m[HQD(CP_HQD_PQ_RPTR_REPORT_ADDR) + 1] = (uint32)(wb_mc(WB_CMP_RPTR) >> 32) & 0xffff;
	m[HQD(CP_HQD_PQ_WPTR_POLL_ADDR)] = (uint32)wb_mc(WB_CMP_WPTR) & ~3u;
	m[HQD(CP_HQD_PQ_WPTR_POLL_ADDR) + 1] = (uint32)(wb_mc(WB_CMP_WPTR) >> 32) & 0xffff;
	m[HQD(CP_HQD_PERSISTENT_STATE)] = 0x0be05501;	/* default, PRELOAD_SIZE 0x55 */
	m[HQD(CP_HQD_IB_CONTROL)] = 0x00300000;	/* default, MIN_IB_AVAIL_SIZE 3 */
	m[HQD(CP_HQD_QUANTUM)] = 1u | 1u << 4 | 1u << 8;	/* QUANTUM_EN, SCALE 1, DURATION 1 */
	int no = 0;
	for (uint32 i = 0; i < HQD_REGS; i++)
		op[no++] = (struct host_bank_op){ CP_MQD_BASE_ADDR / 4 + i, m[MQD_HQD + i], true };
	op[no++] = (struct host_bank_op){ CP_HQD_PQ_DOORBELL_CONTROL / 4, m[HQD(CP_HQD_PQ_DOORBELL_CONTROL)], true };
	if (kick != 0)	/* the one-shot poll with wptr == rptr == 0 */
		op[no++] = (struct host_bank_op){ CP_PQ_WPTR_POLL_CNTL1 / 4, 1, true };
	if (kick == 2)
		op[no++] = (struct host_bank_op){ CP_PQ_WPTR_POLL_CNTL / 4, poll0 | 1u << 31, true };
	op[no++] = (struct host_bank_op){ CP_HQD_EOP_RPTR / 4, m[HQD(CP_HQD_EOP_RPTR)] | 1u << 31, true };	/* INIT_FETCHER */
	op[no++] = (struct host_bank_op){ CP_HQD_ACTIVE / 4, 1, true };
	return no;
}

static status_t
cmp_ring(uint32 n, int kick)
{
	const char* s = "cmp-ring";
	static const char* const kKick[] = { "CPU CP_HQD_PQ_WPTR write", "one-shot wptr poll (CP_PQ_WPTR_POLL_CNTL1)",
		"periodic wptr poll (CP_PQ_WPTR_POLL_CNTL.EN)" };
	uint32 active = 0, good = 0, badPat = 0, badFence = 0, k, v;
	bigtime_t dt, worst = 0;
	if (!sCpLive || sRunDead || sHungSeq != 0 || (rd(CP_MEC_CNTL) & 1u << 30) != 0) {
		report("%s: gfx ring 0 or MEC ME1 not running (CP_MEC_CNTL 0x%08x)\n", s, rd(CP_MEC_CNTL));
		return B_NO_INIT;
	}
	if (sCmpLive) {
		report("%s: the compute ring (gpu3d_user_compute, step 13 C2) owns the HQD: use gpu3d-cmp\n", s);
		return B_BUSY;
	}
	if (sCmpUp) {
		report("%s: the HQD is still active from a run that did not finish: cmp-reset first\n", s);
		return B_BUSY;
	}
	if (!hqd_report(s, 0, 0, &active))
		return B_NOT_ALLOWED;
	if ((active & 1) != 0) {
		report("%s: ME1 pipe 0 queue 0 is active and not ours: not touched\n", s);
		return B_BUSY;
	}
	uint32 ringOff = gfx_layout[GFX_SLOT_CMP_RING].off, mqdOff = gfx_layout[GFX_SLOT_CMP_MQD].off;
	uint64 ring = win_mc(ringOff), mqd = win_mc(mqdOff), eop = win_mc(gfx_layout[GFX_SLOT_CMP_EOP].off);
	wb(WB_CMP_FENCE)[0] = wb(WB_CMP_FENCE)[1] = 0;
	volatile uint32* m = win(mqdOff);
	uint32 poll0 = rd(CP_PQ_WPTR_POLL_CNTL), poll1 = rd(CP_PQ_WPTR_POLL_CNTL1);
	uint32 vmf0 = ih_seen(IH_CLIENT_GFX, IH_SRC_VM_FAULT), eop0 = ih_seen(IH_CLIENT_GRBM_CP, IH_SRC_CP_EOP);
	static struct host_bank_op op[HQD_REGS + 6];
	int no = cmp_mqd(s, op, kick, poll0);
	if (no == 0)
		return B_ERROR;
	report("%s: MQD at MC 0x%llx, ring 0x%llx (8 KiB), EOP 0x%llx; PQ_CONTROL 0x%08x; kick: %s; poll CNTL 0x%08x"
		" CNTL1 0x%08x as found\n", s, (unsigned long long)mqd, (unsigned long long)ring, (unsigned long long)eop,
		m[HQD(CP_HQD_PQ_CONTROL)], kKick[kick], poll0, poll1);
	if (!hqd_batch(GFX_HQD_SEL, op, no)) {
		report("%s: the HQD load was refused (nothing written)\n", s);
		return B_NOT_ALLOWED;
	}
	sCmpUp = true;
	snooze(100);
	hqd_report(s, 0, 0, &active);
	report("%s: after the load: CP_STAT 0x%08x CPC_STATUS 0x%08x CPC_BUSY 0x%08x CP_PQ_STATUS 0x%08x\n", s,
		rd(CP_STAT_REG), rd(CP_CPC_STATUS), rd(CP_CPC_STATUS + 4), rd(CP_PQ_STATUS));
	bool hung = !fault_ok(s, "the HQD load");
	sCmp = (struct gpu3d_ring){ .buf = win(ringOff), .dwords = GFX_RING_BYTES / 4 };
	uint64 dstMc = wb_mc(WB_CMP_DST), fenceMc = wb_mc(WB_CMP_FENCE);
	bigtime_t t0 = system_time();
	for (k = 1; k <= n && !hung; k++) {
		uint32 pat = k * 0x9e3779b9u ^ 0xc0de0000u;
		*wb(WB_CMP_DST) = ~pat;
		/* the ring is empty here (the job before retired), so the 256-dword frame always fits */
		uint32 len = gpu3d_gfx_kjob(sCmpPkt, sCmp.wptr, dstMc, pat, fenceMc, k, false);
		gpu3d_ring_emit(&sCmp, sCmpPkt, len);
		sCmp.seq = k;
		if (!cmp_kick(kick)) {
			report("%s: job %u: the kick was refused\n", s, k);
			hung = true;
			break;
		}
		bigtime_t j0 = system_time();
		for (int spin = 0; cmp_fence() < k && sCmpUp && system_time() - j0 < JOB_US; spin++)
			if (spin > 64)
				snooze(5);
		dt = system_time() - j0;
		if (dt > worst)
			worst = dt;
		if (cmp_fence() < k) {
			report("%s: job %u TIMEOUT after %lld us%s: fence 0x%llx, rptr wb 0x%x, wptr 0x%llx\n", s, k,
				(long long)dt, sCmpUp ? "" : " (an L1 reset took the HQD)", (unsigned long long)cmp_fence(),
				*wb(WB_CMP_RPTR), (unsigned long long)sCmp.wptr);
			hung = true;
			break;
		}
		badFence += cmp_fence() != k;
		if (*wb(WB_CMP_DST) == pat)
			good++;
		else
			badPat++;
	}
	bigtime_t total = system_time() - t0;
	report("%s: %u of %u jobs retired with the pattern (pattern wrong %u, fence not the seq %u), worst %lld us, %lld"
		" us in all; fence 0x%llx, rptr wb 0x%x, wptr 0x%llx\n", s, good, n, badPat, badFence, (long long)worst,
		(long long)total, (unsigned long long)cmp_fence(), *wb(WB_CMP_RPTR), (unsigned long long)sCmp.wptr);
	if (hung) {
		cp_diag(s);
		report("%s: CPC_STATUS 0x%08x CPC_BUSY 0x%08x CPC_STALLED1 0x%08x CP_MEC1_INSTR_PNTR 0x%08x\n", s,
			rd(CP_CPC_STATUS), rd(CP_CPC_STATUS + 4), rd(CP_CPC_STATUS + 8), rd(CP_MEC1_INSTR_PNTR));
	}
	/* the poll registers as found */
	struct host_bank_op rest[2] = { { CP_PQ_WPTR_POLL_CNTL / 4, poll0, true }, { CP_PQ_WPTR_POLL_CNTL1 / 4, poll1, true } };
	if (kick != 0 && sCmpUp && !hqd_batch(GFX_HQD_SEL, rest, 2))
		report("%s: restoring the poll registers was refused\n", s);
	if (sCmpUp)
		hqd_report(s, 0, 0, &active);
	if (!hung && sCmpUp) {	/* idle: deactivate (never a dequeue request) */
		struct host_bank_op off[2] = { { CP_HQD_ACTIVE / 4, 0, true }, { CP_HQD_ACTIVE / 4, 0, false } };
		if (hqd_batch(GFX_HQD_SEL, off, 2) && (off[1].v & 1) == 0)
			sCmpUp = false;
		report("%s: CP_HQD_ACTIVE 0 written, reads 0x%08x%s\n", s, off[1].v,
			sCmpUp ? ": STILL ACTIVE" : "");
	} else if (sCmpUp)
		report("%s: the HQD is left active (it did not go idle): cmp-reset\n", s);
	bool fault = !fault_ok(s, "the compute jobs");
	bool idle = poll(CP_STAT_REG, ~0u, 0, &v, &dt);
	report("%s: GCVM fault IVs %u, CP EOP IVs %u during the run; CP_STAT %s 0x%08x; MEC_CNTL 0x%08x; %s\n", s,
		ih_seen(IH_CLIENT_GFX, IH_SRC_VM_FAULT) - vmf0, ih_seen(IH_CLIENT_GRBM_CP, IH_SRC_CP_EOP) - eop0,
		idle ? "idle" : "BUSY", v, rd(CP_MEC_CNTL), !hung && !fault && good == n ? "PASS" : "FAIL");
	return !hung && !fault && good == n ? B_OK : B_ERROR;
}

status_t
gfx_cmp_command(const char* cmd)
{
	if (strncmp(cmd, "cmp-", 4) != 0)
		return B_DEV_INVALID_IOCTL;
	if (!sCpLive)
		return B_NO_INIT;
	if (atomic_test_and_set(&sCmpBusy, 1, 0) != 0)
		return B_BUSY;
	status_t st = B_BAD_VALUE;
	if (strcmp(cmd, "cmp-survey") == 0)
		st = cmp_survey();
	else if (strcmp(cmd, "cmp-reset") == 0) {
		st = gpu3d_cmp_reset();
		report("cmp-reset: %s; HQD %s\n", strerror(st), sCmpUp ? "still marked active" : "not active");
	} else if (strncmp(cmd, "cmp-ring ", 9) == 0) {
		char* e;
		unsigned long n = strtoul(cmd + 9, &e, 10);
		int kick = strcmp(e, " wptr") == 0 ? 0 : strcmp(e, " poll1") == 0 ? 1 : strcmp(e, " poll") == 0 ? 2 : -1;
		if (n >= 1 && n <= 100000 && kick >= 0)
			st = cmp_ring((uint32)n, kick);
	}
	atomic_set(&sCmpBusy, 0);
	return st;
}

/*
 * Step 13 C2-C4 (docs/3D-STEP13-PLAN.md 5, 6; D17 (a), D20-D22): the compute ring, MEC ME1 pipe 0 queue 0 as the
 * third run-time ring, only with the setting gpu3d_user_compute (default false, D19). Brought up after S8 (and
 * by every L1, from gfx_reset) rather than on first use: the load is then the same call in both places, never
 * inside an emission, and with the setting off nothing touches the MEC. The HQD as C1 proved it (cmp_mqd: PRIV_STATE
 * | KMD_QUEUE kernel queue at VMID 0, no doorbell, D22), kicked by a CPU write of CP_HQD_PQ_WPTR_LO/HI in its bank
 * (host_run_hqd, RUN_HQD; every caller holds gpu3d_emit_lock or runs where nothing else does: S7 at boot, L1 under
 * the scheduler's emit lock). The EOP interrupt: CP_ME1_PIPE0_INT_CNTL.TIME_STAMP_INT_ENABLE, the IV routed by
 * ring_id (ih_process bit 2, sKq[2]) with the 1 ms poll as fallback. Its jobs: gpu3d_cmp_vmjob frames (C2) or a
 * kernel WRITE_DATA job (the gpu3d-cmp loop); never a dequeue request.
 */
static bool
cmp_wptr(void)
{
	volatile uint32* pw = wb(WB_CMP_WPTR);
	pw[0] = (uint32)sCmp.wptr;
	pw[1] = (uint32)(sCmp.wptr >> 32);
	struct host_bank_op op[2] = { { CP_HQD_PQ_WPTR_LO / 4, (uint32)sCmp.wptr, true },
		{ CP_HQD_PQ_WPTR_HI / 4, (uint32)(sCmp.wptr >> 32), true } };
	return host_run_hqd(GFX_HQD_SEL, op, 2);
}

/* the HQD loaded, its EOP interrupt on, and its test: WRITE_DATA + RELEASE_MEM64 (INT_SEL 2) of the next seq
 * (the timeline goes on across resets), the fence and the ME1 EOP IV waited for (100 ms each) */
static bool
cmp_up(const char* s)
{
	static struct host_bank_op op[HQD_REGS + 6];
	uint32 v = 0, active = 0;
	bigtime_t dt = 0;
	sCmpUp = false;
	int no = cmp_mqd(s, op, 0, 0);
	if (no == 0 || !host_run_hqd(GFX_HQD_SEL, op, no)) {
		report("%s: compute ring: %s\n", s, no == 0 ? "the window did not read back zero" : "the HQD load was refused");
		return false;
	}
	sCmpUp = true;
	sCmp = (struct gpu3d_ring){ .buf = win(gfx_layout[GFX_SLOT_CMP_RING].off), .dwords = GFX_RING_BYTES / 4,
		.seq = sCmp.seq };
	sFault = false;
	gate(GATE_GC_RING);
	SET(s, CP_ME1_PIPE0_INT_CNTL, CP_ME1_INT_EOP, CP_ME1_INT_EOP);
	gate(GATE_DMUB);
	*wb(WB_CMP_DST) = 0xcafedead;
	uint32 eop0 = sIh.cmp_eop;
	uint32 n = gpu3d_gfx_kjob(sPkt, sCmp.wptr, wb_mc(WB_CMP_DST), 0xdeadbeef, wb_mc(WB_CMP_FENCE), sCmp.seq + 1, true);
	gpu3d_ring_emit(&sCmp, sPkt, n);
	sCmp.seq++;
	bool kick = !sFault && cmp_wptr();
	bool fence = kick && poll_mem(wb(WB_CMP_FENCE), (uint32)sCmp.seq, &v, &dt);
	bigtime_t t0 = system_time();
	while (fence && sIh.cmp_eop == eop0 && system_time() - t0 < WAIT_US)
		snooze(10);
	bool irq = sIh.cmp_eop != eop0;
	bool ok = fence && irq && *wb(WB_CMP_DST) == 0xdeadbeef && fault_ok(s, "the compute ring test");
	struct host_bank_op rd1 = { CP_HQD_ACTIVE / 4, 0, false };
	if (host_run_hqd(GFX_HQD_SEL, &rd1, 1))
		active = rd1.v;
	report("%s: compute ring (MEC ME1 pipe 0 queue 0, gpu3d_user_compute): HQD ACTIVE 0x%x, test seq %llu: fence %s"
		" after %lld us, target 0x%08x, ME1 EOP IV %s; CP_ME1_PIPE0_INT_CNTL 0x%08x: %s\n", s, active,
		(unsigned long long)sCmp.seq, fence ? "reached" : "NOT REACHED", (long long)dt, *wb(WB_CMP_DST),
		irq ? "decoded" : "NOT RECEIVED", rd(CP_ME1_PIPE0_INT_CNTL), ok ? "PASS" : "FAIL (engine COMPUTE off)");
	if (!ok && fence) {	/* idle: deactivate (never a dequeue request); a hung HQD stays for the next L1 */
		struct host_bank_op off = { CP_HQD_ACTIVE / 4, 0, true };
		if (host_run_hqd(GFX_HQD_SEL, &off, 1))
			sCmpUp = false;
	}
	return ok;
}

/* one job on the compute ring: vm (a SUBMIT frame), else WRITE_DATA v at mc (mc 0: a dependency job, the fence
 * only); never waits for space. The caller holds gpu3d_emit_lock (the kick's bank select) */
static status_t
cmp_job(const struct gpu3d_vmjob* vm, uint64 mc, uint32 v, void* arg, uint64* seq)
{
	if (!sCmpLive || sRunDead)
		return B_NO_INIT;
	if (sCmpHungSeq != 0)
		return B_NOT_ALLOWED;
	if (atomic_test_and_set(&sRunBusy, 1, 0) != 0)
		return B_BUSY;
	status_t st = B_OK;
	uint32 n = mc != 0 ? gpu3d_gfx_kjob(sKjobPkt, sCmp.wptr, mc, v, wb_mc(WB_CMP_FENCE), sCmp.seq + 1, true)
		: gpu3d_cmp_vmjob(sKjobPkt, sCmp.wptr, vm, wb_mc(WB_CMP_FENCE), sCmp.seq, sCmp.seq + 1);
	if (atomic_get(&sKq[2].n) == KJOB_MAX)
		st = B_BUSY;
	else if (gpu3d_ring_space(&sCmp, *wb(WB_CMP_RPTR)) < n)
		st = B_WOULD_BLOCK;
	if (st == B_OK) {
		gpu3d_ring_emit(&sCmp, sKjobPkt, n);
		*seq = ++sCmp.seq;
		kq_push(2, sCmp.seq, arg);
		if (!cmp_wptr())	/* never (RUN_HQD allows it); the job then times out and L1 runs */
			report("gpu3d: compute ring: the wptr kick of seq %llu was refused\n", (unsigned long long)sCmp.seq);
	}
	atomic_set(&sRunBusy, 0);
	if (st == B_OK && sIh.sem >= 0)
		release_sem_etc(sIh.sem, 1, B_DO_NOT_RESCHEDULE);
	return st;
}

status_t
cmp_vmjob(const struct gpu3d_vmjob* j, void* arg, uint64* seq)
{
	if (j != NULL && (j->vmid == 0 || j->vmid > 15 || j->nib == 0 || j->nib > GPU3D_VMJOB_IBS))
		return B_BAD_VALUE;	/* never VMID 0 (spec 7.2 item 5) */
	for (uint32 i = 0; j != NULL && i < j->nib; i++)
		if (j->ib_dw[i] == 0 || (j->ib_va[i] & 3) != 0)
			return B_BAD_VALUE;
	return cmp_job(j, 0, 0, arg, seq);
}

status_t
cmp_kjob(uint32 v, void* arg, uint64* seq)
{
	return cmp_job(NULL, wb_mc(WB_CMP_DST), v, arg, seq);
}

uint32
cmp_scratch(void)
{
	return *wb(WB_CMP_DST);
}

void
cmp_ring_hang(uint64 seq)
{
	sCmpHungSeq = seq;
	report("gpu3d: compute ring HUNG at seq %llu (fence %llu, rptr wb 0x%x, wptr 0x%llx, CP_STAT 0x%08x, CPC_STATUS"
		" 0x%08x CPC_BUSY 0x%08x CPC_STALLED1 0x%08x CP_MEC1_INSTR_PNTR 0x%08x): no job is emitted until it retires\n",
		(unsigned long long)seq, (unsigned long long)cmp_fence(), *wb(WB_CMP_RPTR), (unsigned long long)sCmp.wptr,
		rd(CP_STAT_REG), rd(CP_CPC_STATUS), rd(CP_CPC_STATUS + 4), rd(CP_CPC_STATUS + 8), rd(CP_MEC1_INSTR_PNTR));
	hqd_report("gpu3d: compute ring", 0, 0, NULL);
}

/* 0.3.0-23: the compute HQD's CP_HQD_ERROR, 0 when the ring is not up; the caller holds gpu3d_emit_lock (bank select) */
uint32
cmp_hqd_error(void)
{
	struct host_bank_op op = { CP_HQD_ERROR / 4, 0, false };
	return sCmpLive && sCmpUp && host_run_hqd(GFX_HQD_SEL, &op, 1) ? op.v : 0;
}

/* the HQD stopped on err with nothing hung: reported (its registers as cmp_ring_hang's); not under gpu3d_emit_lock */
void
cmp_ring_stopped(uint32 err)
{
	report("gpu3d: compute ring STOPPED: CP_HQD_ERROR 0x%08x (fence %llu, last seq %llu, rptr wb 0x%x, wptr 0x%llx):"
		" no job is emitted until the reset\n", err, (unsigned long long)cmp_fence(), (unsigned long long)sCmp.seq,
		*wb(WB_CMP_RPTR), (unsigned long long)sCmp.wptr);
	hqd_report("gpu3d: compute ring", 0, 0, NULL);
}

bool
cmp_seq_done(uint64 seq)
{
	return cmp_fence() >= seq;
}

bool
cmp_live(void)
{
	return sCmpLive;
}
