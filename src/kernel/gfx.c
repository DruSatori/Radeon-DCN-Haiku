/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * 3D stages S5-S8 (docs/3D-BRINGUP-SEQUENCE.md 3), run by psp.c right after S4 passed, only with
 * the setting gfx_bringup: the GFXHUB (S5, GATE_GC_HUB), the golden registers and constants (S6,
 * GATE_GC), the register-only CP gfx ring with its ring and IB tests (S7, GATE_GC_RING), SDMA0
 * queue 0 with its ring and IB tests (S8, GATE_SDMA). Every poll is bounded (100 ms, Linux's
 * usec_timeout, amdgpu.h:278); a failure returns false and psp.c stops the 3D path only (the
 * display was loaded before any of this, and no stage may write a display register).
 *
 * End state (success or failure after the engine was started): the CP PFP/ME halted again
 * (CP_ME_CNTL 0x15000000, as the firmware left it; gfx_v11_0_cp_gfx_enable(false)) and MEC ME1 halted
 * again (CP_MEC_CNTL 0x40000000 as found), ring 0
 * still programmed, and SDMA0 queue 0 disabled (RB_ENABLE/IB_ENABLE 0) with the F32 halted
 * (sdma_v6_0_enable(false), sdma_v6_0.c:440-466). The GFXHUB stays programmed. Nothing runs.
 * S7 and S8 pass only with GCVM_L2_PROTECTION_FAULT_STATUS still 0 after every step (fault_ok).
 *
 * Linux citations: 65e4fd94, drivers/gpu/drm/amd/amdgpu/.
 */
#include "host.h"

#include <string.h>

#include "gfx_ring.h"

#define WAIT_US		100000	/* usec_timeout (amdgpu.h:278) */
#define SEQ		1	/* the one fence value each IB test waits for */
/* GCVM_L2_CNTL fields gfxhub_v3_0_init_cache_regs sets, and their values */
#define L2_MASK		(0x1 | 0x2 | 0x100 | 0x800 | 0x40000 | 0x180000 | 0x3e00000)
#define L2_WANT		(0x1 | 0x800 | 1u << 19)

static int sW;
static bool sFault;
static uint32 sPkt[GFX_CSB_DWORDS + 256];	/* packet staging: the clear state + its pad */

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
	host_wr32(&gHost, off / 4, v, "gfx");
	uint32 now = rd(off);
	bool refused = gHost.writes_done == done, ok = !refused && (now & mask) == (v & mask);
	report("%s W%02d %s [0x%05x] 0x%08x -> 0x%08x, reads 0x%08x%s\n", s, ++sW, name, off, old, v,
		now, refused ? " REFUSED" : !ok ? " DID NOT STICK" : mask == 0 ? " (not verified)" : "");
	sFault |= !ok;
}
#define W(s, reg, v)		w(s, #reg, reg, v, 0xffffffffu)
#define W_NV(s, reg, v)		w(s, #reg, reg, v, 0)	/* action / pointer registers */

/* read-compare: only bits in mask that differ from val are written (soc15 RMW rule) */
static void
set(const char* s, const char* name, uint32 off, uint32 mask, uint32 val)
{
	uint32 old = rd(off), want = (old & ~mask) | (val & mask);
	if (old == want) {
		report("%s     %s [0x%05x] 0x%08x already as Linux sets it: not written\n", s, name, off,
			old);
		return;
	}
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
	/* setup_vmid_config (VMIDs 1-15) skipped: user VMs only, spec 5.2. program_invalidation
	 * (336-346): only engine 17, the one this code flushes with */
	SET(s, GCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32, ~0u, 0xffffffff);
	SET(s, GCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32, ~0u, 0x1f);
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
 * S6 (spec 9.3): gfx_v11_0_init_golden_registers (gfx_v11_0.c:512-531, the 11.0.1 list then the
 * 11.0 one, soc15_program_register_sequence RMW), and from gfx_v11_0_constants_init (2231-2279)
 * only GRBM_CNTL.READ_TIMEOUT 0xff and SH_MEM_CONFIG of VMID 0 (DEFAULT_SH_MEM_CONFIG 0xc00c:
 * ADDRESS_MODE_64, ALIGNMENT UNALIGNED, INITIAL_INST_PREFETCH 3). Skipped: setup_rb/CU info
 * (reads), DB_RING_CONTROL, SH_MEM for VMIDs 1-15, GDS/GWS/OA (shaders, user VMs). Then the PSP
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
	gHost.gate = GATE_DMUB;
	report("%s: %s\n", s, sFault ? "S6 FAIL" : "S6 PASS");
	return !sFault;
}

static void
cp_halt(const char* s)	/* gfx_v11_0_cp_gfx_enable(false), gfx_v11_0.c:3234-3253 */
{
	uint32 v;
	bigtime_t dt = 0;
	gHost.gate = GATE_GC_RING;
	SET(s, CP_ME_CNTL, 1u << 26 | 1u << 28, 1u << 26 | 1u << 28);
	SET(s, CP_MEC_CNTL, 1u << 30, 1u << 30);	/* MEC_ME1 halted again, as the firmware left it */
	bool idle = poll(CP_STAT_REG, ~0u, 0, &v, &dt);
	report("%s: CP PFP/ME halted: CP_ME_CNTL 0x%08x, CP_STAT %s 0x%08x after %lld us\n", s,
		rd(CP_ME_CNTL), idle ? "idle" : "BUSY", v, (long long)dt);
	gHost.gate = GATE_DMUB;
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
	const char* s = "S7.ring";
	uint32 v = 0, n, wptr = 0;
	bigtime_t dt = 0;
	uint64 ring = win_mc(gfx_layout[GFX_SLOT_GFX_RING].off);
	gHost.gate = GATE_GC_RING;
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
		gHost.gate = GATE_DMUB;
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

	/* IB test: WRITE_DATA in an IB, then RELEASE_MEM to the fence slot */
	*wb(WB_GFX_IB_DST) = 0xcafedead;
	*wb(WB_GFX_FENCE) = 0;
	uint32 ibLen = pm4_write_data(sPkt, wb_mc(WB_GFX_IB_DST), 0xdeadbeef);
	volatile uint32* ib = win(gfx_layout[GFX_SLOT_GFX_IB].off);
	for (uint32 i = 0; i < ibLen; i++)
		ib[i] = sPkt[i];
	n = pm4_ib(sPkt, win_mc(gfx_layout[GFX_SLOT_GFX_IB].off), ibLen);
	n += pm4_release_mem(sPkt + n, wb_mc(WB_GFX_FENCE), SEQ);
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
	cp_halt(s);
	report("%s: S7 PASS\n", s);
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
	gHost.gate = GATE_SDMA;
	SET(s, SDMA0_QUEUE0_RB_CNTL, 1, 0);
	SET(s, SDMA0_QUEUE0_IB_CNTL, 1, 0);
	SET(s, SDMA0_F32_CNTL, 1, 1);
	report("%s: SDMA0 queue 0 disabled, F32 halted: F32_CNTL 0x%08x STATUS 0x%08x\n", s,
		rd(SDMA0_F32_CNTL), rd(SDMA0_STATUS_REG));
	gHost.gate = GATE_DMUB;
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
	const char* s = "S8.sdma";
	uint32 v = 0, n, wptr = 0;
	bigtime_t dt = 0;
	uint64 ring = win_mc(gfx_layout[GFX_SLOT_SDMA_RING].off);
	gHost.gate = GATE_SDMA;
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

	/* IB test: WRITE_LINEAR + 3 NOPs in the IB, then FENCE */
	*wb(WB_SDMA_IB_DST) = 0xcafedead;
	*wb(WB_SDMA_FENCE) = 0;
	uint32 ibLen = sdma_write_linear(sPkt, wb_mc(WB_SDMA_IB_DST), 0xdeadbeef);
	while (ibLen < 8)
		sPkt[ibLen++] = 0;	/* SDMA_OP_NOP */
	volatile uint32* ib = win(gfx_layout[GFX_SLOT_SDMA_IB].off);
	for (uint32 i = 0; i < ibLen; i++)
		ib[i] = sPkt[i];
	n = sdma_ib(sPkt, wptr, win_mc(gfx_layout[GFX_SLOT_SDMA_IB].off), ibLen);
	n += sdma_fence(sPkt + n, wb_mc(WB_SDMA_FENCE), SEQ);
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
	sdma_halt(s);
	report("%s: S8 PASS\n", s);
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
	else if (!gfx_ring())
		*why = "S7 CP gfx ring failed";
	else if (!gfx_sdma())
		*why = "S8 SDMA0 failed";
	else
		return true;
	gHost.gate = GATE_DMUB;
	return false;
}
