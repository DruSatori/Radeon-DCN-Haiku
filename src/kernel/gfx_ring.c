/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (packets, fields and the clear state follow Linux's nvd.h, sdma_v6_0_0_pkt_open.h and clearstate_gfx11.h)
 *
 * gfx_ring.h. Register offsets from gc_11_0_0_offset.h, packet layouts and field shifts from
 * Linux nvd.h, sdma_v6_0_0_pkt_open.h and gc_11_0_0_sh_mask.h (65e4fd94, AMD MIT notice),
 * re-expressed; the sequences that use them are in gfx.c.
 */
#include "gfx_ring.h"

static const uint32 kHub[] = {	/* S5: gfxhub_v3_0_gart_enable + set_fault_enable_default + flush */
	GCVM_CONTEXT0_PT_BASE_LO32, GCVM_CONTEXT0_PT_BASE_HI32, GCVM_CONTEXT0_PT_START_LO32,
	GCVM_CONTEXT0_PT_START_HI32, GCVM_CONTEXT0_PT_END_LO32, GCVM_CONTEXT0_PT_END_HI32,
	GCMC_VM_AGP_BASE, GCMC_VM_AGP_BOT, GCMC_VM_AGP_TOP, GCMC_VM_SYSTEM_APERTURE_LOW_ADDR,
	GCMC_VM_SYSTEM_APERTURE_HIGH_ADDR, GCMC_VM_SYSTEM_APERTURE_DEFAULT_LSB,
	GCMC_VM_SYSTEM_APERTURE_DEFAULT_MSB, GCVM_L2_PROTECTION_FAULT_DEFAULT_LO32,
	GCVM_L2_PROTECTION_FAULT_DEFAULT_HI32, GCVM_L2_PROTECTION_FAULT_CNTL2, GCMC_VM_MX_L1_TLB_CNTL,
	GCVM_L2_CNTL, GCVM_L2_CNTL2, GCVM_L2_CNTL3, GCVM_L2_CNTL4, GCVM_L2_CNTL5, GCVM_CONTEXT0_CNTL,
	GCVM_L2_CONTEXT1_IDENTITY_LOW_LO32, GCVM_L2_CONTEXT1_IDENTITY_LOW_HI32,
	GCVM_L2_CONTEXT1_IDENTITY_HIGH_LO32, GCVM_L2_CONTEXT1_IDENTITY_HIGH_HI32,
	GCVM_L2_CONTEXT_IDENTITY_PHYS_LO32, GCVM_L2_CONTEXT_IDENTITY_PHYS_HI32,
	GCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32, GCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32, CP_DEBUG,
	GCVM_L2_PROTECTION_FAULT_CNTL, GCVM_INVALIDATE_ENG17_REQ,
	/* step 6: setup_vmid_config of VMIDs 1-15 (CNTL, START/END LO/HI) and engine 0's range */
#define CTX(i)	GCVM_CONTEXT1_CNTL + 4 * (i), GCVM_CONTEXT1_PT_START_LO32 + 8 * (i), \
	GCVM_CONTEXT1_PT_START_LO32 + 8 * (i) + 4, GCVM_CONTEXT1_PT_END_LO32 + 8 * (i), \
	GCVM_CONTEXT1_PT_END_LO32 + 8 * (i) + 4
	CTX(0), CTX(1), CTX(2), CTX(3), CTX(4), CTX(5), CTX(6), CTX(7), CTX(8), CTX(9), CTX(10), CTX(11),
	CTX(12), CTX(13), CTX(14),
#undef CTX
	GCVM_INVALIDATE_ENG0_ADDR_RANGE_LO32, GCVM_INVALIDATE_ENG0_ADDR_RANGE_HI32,
	GCVM_INVALIDATE_ENG1_ADDR_RANGE_LO32, GCVM_INVALIDATE_ENG1_ADDR_RANGE_HI32,	/* step 10: the SDMA ring's */
	GCVM_INVALIDATE_ENG2_ADDR_RANGE_LO32, GCVM_INVALIDATE_ENG2_ADDR_RANGE_HI32,	/* step 13: the compute ring's */
};
static const uint32 kGc[] = {	/* S6: golden settings (11.0.1 list, then 11.0), GRBM_CNTL, SH_MEM_CONFIG, RLC SRM */
	CGTT_GS_NGG_CLK_CTRL, CGTT_WD_CLK_CTRL, CPF_GCR_CNTL, GL2C_CTRL3, PA_CL_ENHANCE,
	PA_SC_ENHANCE_3, PA_SC_VRS_SURFACE_CNTL_1, TA_CNTL_AUX, TCP_CNTL2, TCP_CNTL, GRBM_CNTL,
	GRBM_GFX_CNTL, SH_MEM_CONFIG, RLC_SRM_CNTL, RLC_CSIB_ADDR_HI, RLC_CSIB_ADDR_LO, RLC_CSIB_LENGTH,
	SH_MEM_BASES,	/* step 6: per VMID 1-15 through GRBM_GFX_CNTL */
	GRBM_GFX_INDEX,	/* step 11: the SE/SA select of the CU configuration reads (gfx.c gfx_config) */
};
static const uint32 kRing[] = {	/* S7: cp_set_doorbell_range, cp_gfx_resume/start/enable, the ring test */
	CP_RB_WPTR_DELAY, CP_RB_VMID, GRBM_GFX_CNTL, CP_RB0_CNTL, CP_RB0_WPTR, CP_RB0_WPTR_HI,
	CP_RB0_RPTR_ADDR, CP_RB0_RPTR_ADDR_HI, CP_RB_WPTR_POLL_ADDR_LO, CP_RB_WPTR_POLL_ADDR_HI,
	CP_RB0_BASE, CP_RB0_BASE_HI, CP_RB_ACTIVE, CP_RB_DOORBELL_CONTROL, CP_MAX_CONTEXT,
	CP_DEVICE_ID, CP_ME_CNTL, SCRATCH_REG0, CP_RB_DOORBELL_RANGE_LOWER, CP_RB_DOORBELL_RANGE_UPPER,
	CP_MEC_DOORBELL_RANGE_LOWER, CP_MEC_DOORBELL_RANGE_UPPER, CP_MEC_CNTL,
	CP_RB1_CNTL, CP_RB1_WPTR, CP_RB1_WPTR_HI, CP_RB1_RPTR_ADDR, CP_RB1_RPTR_ADDR_HI, CP_RB1_BASE,
	CP_RB1_BASE_HI, CP_RB1_ACTIVE, CP_GFX_MQD_BASE_ADDR, CP_GFX_MQD_BASE_ADDR_HI, CP_INT_CNTL_RING0,
	CP_ME1_PIPE0_INT_CNTL,	/* step 13 C3: the compute ring's EOP interrupt (set by its bring-up, cleared by cp_halt) */
};
static const uint32 kSdma[] = {	/* S8: sdma_v6_0_start / gfx_resume_instance / enable(false) */
	SDMA0_F32_CNTL, SDMA0_CNTL, SDMA0_SEM_WAIT_FAIL_TIMER_CNTL, SDMA0_QUEUE0_RB_CNTL,
	SDMA0_QUEUE0_RB_RPTR, SDMA0_QUEUE0_RB_RPTR_HI, SDMA0_QUEUE0_RB_WPTR, SDMA0_QUEUE0_RB_WPTR_HI,
	SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO, SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_HI,
	SDMA0_QUEUE0_RB_RPTR_ADDR_HI, SDMA0_QUEUE0_RB_RPTR_ADDR_LO, SDMA0_QUEUE0_RB_BASE,
	SDMA0_QUEUE0_RB_BASE_HI, SDMA0_QUEUE0_MINOR_PTR_UPDATE, SDMA0_QUEUE0_DOORBELL,
	SDMA0_QUEUE0_DOORBELL_OFFSET, SDMA0_WATCHDOG_CNTL, SDMA0_UTCL1_CNTL, SDMA0_UTCL1_PAGE,
	SDMA0_QUEUE0_IB_CNTL,
};
static const uint32 kIh[] = {	/* 3.2: ih_v6_0_irq_init / irq_disable (ring 0, no doorbell, no ring 1) */
	IH_RB_CNTL, IH_RB_BASE, IH_RB_BASE_HI, IH_RB_RPTR, IH_RB_WPTR, IH_RB_WPTR_ADDR_HI,
	IH_RB_WPTR_ADDR_LO, IH_DOORBELL_RPTR, IH_RB_CNTL_RING1, IH_CNTL2, IH_INT_FLOOD_CNTL,
	IH_STORM_CLIENT_LIST_CNTL, IH_MSI_STORM_CTRL,
};

const uint32*
gfx_gate_list(int stage, uint32* n)
{
#define L(a)	(*n = sizeof(a) / sizeof(a[0]), a)
	switch (stage) {
		case GFX_GATE_HUB:	return L(kHub);
		case GFX_GATE_GC:	return L(kGc);
		case GFX_GATE_RING:	return L(kRing);
		case GFX_GATE_SDMA:	return L(kSdma);
		case GFX_GATE_IH:	return L(kIh);
	}
#undef L
	*n = 0;
	return NULL;
}

static bool
smn_ih(uint32 a)
{
	return a == SMN_BIF_BX1_INTERRUPT_CNTL || a == SMN_BIF_BX1_INTERRUPT_CNTL2
		|| a == SMN_GDC0_BIF_IH_DOORBELL_RANGE;
}

bool
gfx_ih_nbio_allows(uint32 byteoff, uint32 v, uint32 index_now)
{
	return (byteoff == PCIE_INDEX2_REG && smn_ih(v)) || (byteoff == PCIE_DATA2_REG && smn_ih(index_now));
}

bool
gfx_ih_runtime_allows(uint32 byteoff)
{
	return byteoff == IH_RB_RPTR || byteoff == IH_RB_CNTL;
}

bool
gfx_run_allows(uint32 byteoff)
{
	return byteoff == CP_RB0_WPTR || byteoff == CP_RB0_WPTR_HI || byteoff == SDMA0_QUEUE0_RB_WPTR
		|| byteoff == SDMA0_QUEUE0_RB_WPTR_HI;
}

bool
gfx_vm_runtime_allows(uint32 byteoff)
{
	return byteoff == GCVM_L2_PROTECTION_FAULT_CNTL;
}

bool
gfx_bank_runtime_allows(uint32 byteoff, uint32 v)
{
	return byteoff == GRBM_GFX_CNTL && (v & ~0xf0u) == 0;
}

bool
gfx_reset_runtime_allows(uint32 byteoff, uint32 v)
{
	static const uint32 kReset[] = { CP_SOFT_RESET_CNTL, RLC_SAFE_MODE, CP_DEBUG };
	if (byteoff == GRBM_SOFT_RESET)
		return (v & ~GRBM_SOFT_RESET_CP_GFX) == 0;
	for (uint32 i = 0; i < sizeof(kReset) / sizeof(kReset[0]); i++)
		if (kReset[i] == byteoff)
			return true;
	return gfx_gate_allows(GFX_GATE_RING, byteoff);
}

bool
gfx_sdma_reset_runtime_allows(uint32 byteoff, uint32 v)
{
	if (byteoff == GRBM_SOFT_RESET)
		return v == 0 || v == GRBM_SOFT_RESET_SDMA0;
	return byteoff == SDMA0_FREEZE || byteoff == SDMA0_QUEUE0_PREEMPT || gfx_gate_allows(GFX_GATE_SDMA, byteoff);
}

bool
gfx_hqd_runtime_allows(uint32 sel, uint32 byteoff, uint32 v, bool wr)
{
	uint32 me = (sel >> 2) & 3, pipe = sel & 3, queue = (sel >> 8) & 7;
	if ((sel & ~0x70fu) != 0 || queue > 3 || !(me == 1 || (me == 3 && pipe <= 1 && queue == 0)))
		return false;	/* VMID, context or another ME selected */
	if (!wr)
		return true;
	if (sel != GFX_HQD_SEL || byteoff % 4 != 0)
		return false;
	if (byteoff == CP_PQ_WPTR_POLL_CNTL || byteoff == CP_PQ_WPTR_POLL_CNTL1)
		return true;
	return byteoff >= CP_MQD_BASE_ADDR && byteoff <= CP_HQD_PQ_WPTR_HI && (byteoff != CP_HQD_DEQUEUE_REQUEST || v == 0);
}

bool
gfx_gate_allows(int stage, uint32 byteoff)
{
	uint32 n;
	const uint32* l = gfx_gate_list(stage, &n);
	for (uint32 i = 0; i < n; i++)
		if (l[i] == byteoff)
			return true;
	return false;
}

const struct gfx_slot gfx_layout[GFX_SLOTS] = {
	{ "firmware staging", 0x000000, 0x200000, 0x1000 },
	{ "context0 page table", 0x200000, 0x1000, 0x1000 },	/* 512 PTEs, all invalid */
	{ "aperture default page", 0x201000, 0x1000, 0x1000 },	/* mem_scratch */
	{ "fault default page", 0x202000, 0x1000, 0x1000 },	/* dummy page */
	{ "write-back", 0x203000, 0x1000, 0x1000 },
	{ "gfx ring", 0x204000, GFX_RING_BYTES, 0x1000 },	/* base >> 8 */
	{ "sdma ring", 0x206000, GFX_RING_BYTES, 0x1000 },
	{ "gfx IB", 0x208000, 0x1000, 0x100 },
	{ "sdma IB", 0x209000, 0x1000, 0x20 },		/* 32-byte aligned (sdma_v6_0.c:281) */
	{ "clear-state buffer", 0x20a000, 0x1000, 0x1000 },	/* RLC CSIB, GFX_CSB_DWORDS */
	{ "gfx ring 1", 0x20b000, GFX_RING_BYTES, 0x1000 },	/* pipe 1 (F32: 2 gfx pipes) */
	{ "gfx MQD", 0x20d000, 0x1000, 0x1000 },	/* v11_gfx_mqd, 512 dwords */
	{ "IH ring 0", 0x20e000, IH_RING_BYTES, 0x1000 },	/* base >> 8 */
	{ "compute ring", 0x24e000, GFX_RING_BYTES, 0x1000 },	/* step 13 C1: MEC ME1 pipe 0 queue 0, base >> 8 */
	{ "compute MQD", 0x250000, 0x1000, 0x1000 },		/* v11_compute_mqd */
	{ "compute EOP", 0x251000, 0x1000, 0x1000 },		/* GFX11_MEC_HPD_SIZE 2048 used, base >> 8 */
};

bool
gfx_layout_ok(uint32 fw_total, uint64 win, const char** why)
{
	uint64 end = 0;
	*why = "ok";
	if (fw_total > gfx_layout[GFX_SLOT_FW].size) {
		*why = "firmware parts larger than their slot";
		return false;
	}
	for (int i = 0; i < GFX_SLOTS; i++) {
		const struct gfx_slot* s = &gfx_layout[i];
		if (s->align == 0 || s->off % s->align != 0 || s->size == 0) {
			*why = s->name;
			return false;
		}
		if (s->off < end || (uint64)s->off + s->size > win) {
			*why = s->name;
			return false;
		}
		end = (uint64)s->off + s->size;
	}
	if (end != GFX_WIN_USED || WB_USED > gfx_layout[GFX_SLOT_WB].size
		|| WB_GFX_WPTR % 8 || WB_SDMA_RPTR % 8 || WB_SDMA_WPTR % 8 || WB_GFX1_WPTR % 8 || WB_CMP_WPTR % 8
		|| WB_CMP_FENCE % 8) {
		*why = "write-back slots / GFX_WIN_USED";
		return false;
	}
	return true;
}

const char*
gfx_fault_client(uint32 status)
{
	/* gfxhub_v3_0.c:33-52 */
	static const char* const kCid[] = { "CB/DB", "Reserved", "GE1", "GE2", "CPF", "CPC", "CPG",
		"RLC", "TCP", "SQC (inst)", "SQC (data)", "SQG", "Reserved", "SDMA0", "SDMA1", "GCR",
		"SDMA2", "SDMA3" };
	uint32 cid = (status >> 9) & 0xff;
	return cid < sizeof(kCid) / sizeof(kCid[0]) ? kCid[cid] : "unknown";
}

static uint32
order(uint32 x)	/* order_base_2 of a power of two */
{
	uint32 n = 0;
	while ((1u << n) < x)
		n++;
	return n;
}

uint32
gfx_rb_cntl(uint32 bytes)
{
	uint32 bufsz = order(bytes / 8);
	return bufsz | (bufsz - 2) << 8 | 1u << 29;
}

uint32
sdma_rb_cntl(uint32 old, uint32 bytes, bool wb, bool en)
{
	uint32 v = (old & ~0x3eu) | order(bytes / 4) << 1 | 1u << 23;
	if (wb)
		v = (v & ~(1u << 8)) | 1u << 12 | 1u << 11;
	return en ? v | 1 : v;
}

#define PACKET3(op, n)	(0xc0000000u | (uint32)(n) << 16 | (uint32)(op) << 8)

uint32
pm4_set_uconfig(uint32* p, uint32 reg_byte, uint32 v)
{
	p[0] = PACKET3(0x79, 1);
	p[1] = reg_byte / 4 - 0xc000;	/* PACKET3_SET_UCONFIG_REG_START */
	p[2] = v;
	return 3;
}

uint32
pm4_write_data(uint32* p, uint64 mc, uint32 v)
{
	p[0] = PACKET3(0x37, 3);
	p[1] = 5u << 8 | 1u << 20;	/* WRITE_DATA_DST_SEL(5) | WR_CONFIRM */
	p[2] = (uint32)mc;
	p[3] = (uint32)(mc >> 32);
	p[4] = v;
	return 5;
}

uint32
pm4_ib(uint32* p, uint64 mc, uint32 len_dw)
{
	p[0] = PACKET3(0x3f, 2);
	p[1] = (uint32)mc & ~3u;
	p[2] = (uint32)(mc >> 32);
	p[3] = len_dw;	/* | vmid 0 << 24 (gfx_v11_0_ring_emit_ib_gfx) */
	return 4;
}

uint32
pm4_release_mem(uint32* p, uint64 mc, uint32 seq, bool intr)
{
	p[0] = PACKET3(0x49, 6);
	/* GCR_SEQ | GL2_WB | GLM_INV | GLM_WB | CACHE_POLICY(3) | CACHE_FLUSH_AND_INV_TS_EVENT
	 * (0x14) | EVENT_INDEX(5) (gfx_v11_0_ring_emit_fence) */
	p[1] = 1u << 22 | 1u << 21 | 1u << 13 | 1u << 12 | 3u << 25 | 0x14 | 5u << 8;
	p[2] = 1u << 29 | (intr ? 2u << 24 : 0);	/* DATA_SEL(1): 32-bit, INT_SEL(2 or 0) */
	p[3] = (uint32)mc;
	p[4] = (uint32)(mc >> 32);
	p[5] = seq;
	p[6] = 0;
	p[7] = 0;
	return 8;
}

uint32
pm4_pad(uint32* p, uint32 wptr)
{
	uint32 n = (0x100 - (wptr & 0xff)) & 0xff;	/* amdgpu_ring_commit */
	if (n == 0)
		return 0;
	if (n == 1) {
		p[0] = PM4_NOP_1DW;
		return 1;
	}
	p[0] = PACKET3(0x10, n - 2);	/* gfx_v11_ring_insert_nop: header + n - 1 filler */
	for (uint32 i = 1; i < n; i++)
		p[i] = PM4_NOP_1DW;
	return n;
}

/*
 * The gfx11 clear-state context registers (clearstate_gfx11.h, gfx11_cs_data, AMD MIT notice):
 * the extents SET_CONTEXT_REG writes, and the registers among them that are not 0 (dword
 * offsets, SET_CONTEXT_REG_START 0xa000 based). Re-expressed from the table; the self-test
 * checks the stream length against gfx_v11_0_get_csb_size.
 */
static const struct { uint16 first, count; } kCsExtent[] = {
	{ 0xa000, 215 }, { 0xa0d8, 272 }, { 0xa1f5, 4 }, { 0xa1ff, 158 }, { 0xa2a0, 2 }, { 0xa2a3, 1 },
	{ 0xa2a6, 282 },
};
static const struct { uint16 reg; uint32 v; } kCsValue[] = {
	{ 0xa00d, 0x40004000 }, { 0xa01f, 0x00150055 }, { 0xa081, 0x80000000 }, { 0xa082, 0x40004000 },
	{ 0xa083, 0x0000ffff }, { 0xa085, 0x40004000 }, { 0xa087, 0x40004000 }, { 0xa089, 0x40004000 },
	{ 0xa08b, 0x40004000 }, { 0xa08c, 0xaa99aaaa }, { 0xa08e, 0xffffffff }, { 0xa08f, 0xffffffff },
	{ 0xa090, 0x80000000 }, { 0xa091, 0x40004000 }, { 0xa094, 0x80000000 }, { 0xa095, 0x40004000 },
	{ 0xa096, 0x80000000 }, { 0xa097, 0x40004000 }, { 0xa098, 0x80000000 }, { 0xa099, 0x40004000 },
	{ 0xa09a, 0x80000000 }, { 0xa09b, 0x40004000 }, { 0xa09c, 0x80000000 }, { 0xa09d, 0x40004000 },
	{ 0xa09e, 0x80000000 }, { 0xa09f, 0x40004000 }, { 0xa0a0, 0x80000000 }, { 0xa0a1, 0x40004000 },
	{ 0xa0a2, 0x80000000 }, { 0xa0a3, 0x40004000 }, { 0xa0a4, 0x80000000 }, { 0xa0a5, 0x40004000 },
	{ 0xa0a6, 0x80000000 }, { 0xa0a7, 0x40004000 }, { 0xa0a8, 0x80000000 }, { 0xa0a9, 0x40004000 },
	{ 0xa0aa, 0x80000000 }, { 0xa0ab, 0x40004000 }, { 0xa0ac, 0x80000000 }, { 0xa0ad, 0x40004000 },
	{ 0xa0ae, 0x80000000 }, { 0xa0af, 0x40004000 }, { 0xa0b0, 0x80000000 }, { 0xa0b1, 0x40004000 },
	{ 0xa0b2, 0x80000000 }, { 0xa0b3, 0x40004000 }, { 0xa0b5, 0x3f800000 }, { 0xa0b7, 0x3f800000 },
	{ 0xa0b9, 0x3f800000 }, { 0xa0bb, 0x3f800000 }, { 0xa0bd, 0x3f800000 }, { 0xa0bf, 0x3f800000 },
	{ 0xa0c1, 0x3f800000 }, { 0xa0c3, 0x3f800000 }, { 0xa0c5, 0x3f800000 }, { 0xa0c7, 0x3f800000 },
	{ 0xa0c9, 0x3f800000 }, { 0xa0cb, 0x3f800000 }, { 0xa0cd, 0x3f800000 }, { 0xa0cf, 0x3f800000 },
	{ 0xa0d1, 0x3f800000 }, { 0xa0d3, 0x3f800000 }, { 0xa104, 0x00550055 }, { 0xa10c, 0x01000000 },
	{ 0xa10d, 0x01000000 }, { 0xa1b6, 0x00000002 }, { 0xa204, 0x00090000 }, { 0xa205, 0x00000004 },
	{ 0xa2f7, 0x00001000 }, { 0xa2f9, 0x00000005 }, { 0xa2fa, 0x3f800000 }, { 0xa2fb, 0x3f800000 },
	{ 0xa2fc, 0x3f800000 }, { 0xa2fd, 0x3f800000 }, { 0xa30e, 0xffffffff }, { 0xa30f, 0xffffffff },
	{ 0xa311, 0x00000003 }, { 0xa313, 0x00100000 },
};

uint32
pm4_clear_state(uint32* p)
{
	uint32 n = 0;
	p[n++] = PACKET3(0x4a, 0);	/* PREAMBLE_CNTL */
	p[n++] = 2u << 28;		/* BEGIN_CLEAR_STATE */
	p[n++] = PACKET3(0x28, 1);	/* CONTEXT_CONTROL */
	p[n++] = 0x80000000;
	p[n++] = 0x80000000;
	for (size_t e = 0; e < sizeof(kCsExtent) / sizeof(kCsExtent[0]); e++) {
		p[n++] = PACKET3(0x69, kCsExtent[e].count);	/* SET_CONTEXT_REG */
		p[n++] = kCsExtent[e].first - 0xa000;
		for (uint32 i = 0; i < kCsExtent[e].count; i++) {
			uint32 reg = kCsExtent[e].first + i, v = 0;
			for (size_t k = 0; k < sizeof(kCsValue) / sizeof(kCsValue[0]); k++)
				if (kCsValue[k].reg == reg)
					v = kCsValue[k].v;
			p[n++] = v;
		}
	}
	p[n++] = PACKET3(0x69, 1);	/* PA_SC_TILE_STEERING_OVERRIDE (0xa0d7) = 0 */
	p[n++] = 0xd7;
	p[n++] = 0;
	p[n++] = PACKET3(0x4a, 0);
	p[n++] = 3u << 28;		/* END_CLEAR_STATE */
	p[n++] = PACKET3(0x12, 0);	/* CLEAR_STATE */
	p[n++] = 0;
	return n;
}

uint32
sdma_write_linear(uint32* p, uint64 mc, uint32 v)
{
	p[0] = 2;	/* SDMA_OP_WRITE, SUBOP_WRITE_LINEAR 0 */
	p[1] = (uint32)mc;
	p[2] = (uint32)(mc >> 32);
	p[3] = 0;	/* COUNT(0): one dword */
	p[4] = v;
	return 5;
}

uint32
sdma_fence(uint32* p, uint64 mc, uint32 seq)
{
	p[0] = 5 | 3u << 16;	/* SDMA_OP_FENCE | MTYPE(3) UC */
	p[1] = (uint32)mc;
	p[2] = (uint32)(mc >> 32);
	p[3] = seq;
	return 4;
}

uint32
sdma_trap(uint32* p)
{
	p[0] = 6;	/* SDMA_OP_TRAP (sdma_v6_0_ring_emit_fence, AMDGPU_FENCE_FLAG_INT) */
	p[1] = 0;	/* INT_CONTEXT 0 */
	return 2;
}

uint32
sdma_ib(uint32* p, uint32 wptr, uint64 mc, uint32 len_dw)
{
	uint32 n = (2 - wptr) & 7;	/* sdma_v6_0_ring_emit_ib */
	for (uint32 i = 0; i < n; i++)
		p[i] = 0;
	p[n + 0] = 4;	/* SDMA_OP_INDIRECT, VMID 0 */
	/* sign-extended from bit 47 (amdgpu_gmc_sign_extend): SDMA 6.0 takes a 48-bit VA at or above
	 * 0x800000000000 as a hole address and stalls inside the IB (INSIDE_IB, idle, no VM fault) */
	if ((mc & 1ull << 47) != 0)
		mc |= 0xffff000000000000ull;
	p[n + 1] = (uint32)mc & ~0x1fu;
	p[n + 2] = (uint32)(mc >> 32);
	p[n + 3] = len_dw;
	p[n + 4] = 0;	/* CSA address: none on VMID 0 */
	p[n + 5] = 0;
	return n + 6;
}

uint32
sdma_pad(uint32* p, uint32 wptr)
{
	uint32 n = (0x10 - (wptr & 0xf)) & 0xf;
	for (uint32 i = 0; i < n; i++)
		p[i] = 0;
	return n;
}

uint32
ih_rb_cntl(uint32 old, uint32 bytes, bool msi)
{
	/* cleared: RB_ENABLE, RB_SIZE, MC_RO, MC_VMID, MC_SPACE, ENABLE_INTR, RPTR_REARM */
	uint32 v = old & ~(IH_RB_ENABLE | 0x3eu | 1u << 22 | 0xfu << 24 | 7u << 28 | IH_ENABLE_INTR
		| 1u << 21);
	v |= 4u << 28 | IH_OVERFLOW_CLEAR | 1u << 16 | order(bytes / 4) << 1 | 1u << 8 | 1u << 20;
	return msi ? v | 1u << 21 : v;
}

void
ih_decode(const uint32 dw[8], struct ih_entry* e)
{
	e->client = dw[0] & 0xff;
	e->src = (dw[0] >> 8) & 0xff;
	e->ring = (dw[0] >> 16) & 0xff;
	e->vmid = (dw[0] >> 24) & 0xf;
	e->vmid_src = dw[0] >> 31;
	e->ts = dw[1] | (uint64)(dw[2] & 0xffff) << 32;
	e->ts_src = dw[2] >> 31;
	e->pasid = dw[3] & 0xffff;
	e->node = (dw[3] >> 16) & 0xff;
	for (int i = 0; i < 4; i++)
		e->data[i] = dw[4 + i];
}

uint32
ih_wptr(uint32 v, uint32 bytes, bool* overflow)
{
	*overflow = v & 1;	/* IH_RB_WPTR.RB_OVERFLOW */
	return v & (bytes - 1) & ~1u;
}

uint32
ih_overflow_rptr(uint32 wptr, uint32 bytes)
{
	return (wptr + 32) & (bytes - 1);
}

uint32
ih_pending(uint32 rptr, uint32 wptr, uint32 bytes)
{
	return ((wptr - rptr) & (bytes - 1)) / 32;
}
