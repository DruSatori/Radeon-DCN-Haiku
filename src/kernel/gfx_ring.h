/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * 3D stages S5-S8 (docs/3D-BRINGUP-SEQUENCE.md 5.4, 9.3, 9.6, 10, 12): the GFX window layout and
 * its placement check, the CP (PM4) and SDMA packets of the ring and IB tests, the ring-buffer
 * register values, and the exact-register allow-lists of the gates GATE_GC_HUB, GATE_GC,
 * GATE_GC_RING and GATE_SDMA. Portable C on the backend types, so the kernel (gfx.c, trace.c) and
 * the host self-test (tests/host_selftest.c) run the same code.
 */
#ifndef RDCN_GFX_RING_H
#define RDCN_GFX_RING_H

#include "dcn_backend.h"

/* BAR5 byte offsets: gc_11_0_0_offset.h dword + GC segment (BASE_IDX 0 0x1260, 1 0xa000), * 4 */
/* S5 GFXHUB 3.0 (gfxhub_v3_0.c) */
#define GCMC_VM_FB_LOCATION_TOP			0x0a364
#define GCVM_CONTEXT0_PT_BASE_LO32		0x0a54c
#define GCVM_CONTEXT0_PT_BASE_HI32		0x0a550
#define GCVM_CONTEXT0_PT_START_LO32		0x0a5cc
#define GCVM_CONTEXT0_PT_START_HI32		0x0a5d0
#define GCVM_CONTEXT0_PT_END_LO32		0x0a64c
#define GCVM_CONTEXT0_PT_END_HI32		0x0a650
#define GCMC_VM_AGP_TOP				0x0a368
#define GCMC_VM_AGP_BOT				0x0a36c
#define GCMC_VM_AGP_BASE			0x0a370
#define GCMC_VM_SYSTEM_APERTURE_LOW_ADDR	0x0a374
#define GCMC_VM_SYSTEM_APERTURE_HIGH_ADDR	0x0a378
#define GCMC_VM_SYSTEM_APERTURE_DEFAULT_LSB	0x0a020
#define GCMC_VM_SYSTEM_APERTURE_DEFAULT_MSB	0x0a024
#define GCVM_L2_PROTECTION_FAULT_DEFAULT_LO32	0x0a0ac
#define GCVM_L2_PROTECTION_FAULT_DEFAULT_HI32	0x0a0b0
#define GCVM_L2_PROTECTION_FAULT_CNTL		0x0a090
#define GCVM_L2_PROTECTION_FAULT_CNTL2		0x0a094
#define GCVM_L2_PROTECTION_FAULT_STATUS		0x0a0a0
#define GCMC_VM_MX_L1_TLB_CNTL			0x0a37c
#define GCVM_L2_CNTL				0x0a070
#define GCVM_L2_CNTL2				0x0a074
#define GCVM_L2_CNTL3				0x0a078
#define GCVM_L2_CNTL4				0x0a0d0
#define GCVM_L2_CNTL5				0x0a0e8
#define GCVM_CONTEXT0_CNTL			0x0a3a0
#define GCVM_L2_CONTEXT1_IDENTITY_LOW_LO32	0x0a0b8
#define GCVM_L2_CONTEXT1_IDENTITY_LOW_HI32	0x0a0bc
#define GCVM_L2_CONTEXT1_IDENTITY_HIGH_LO32	0x0a0c0
#define GCVM_L2_CONTEXT1_IDENTITY_HIGH_HI32	0x0a0c4
#define GCVM_L2_CONTEXT_IDENTITY_PHYS_LO32	0x0a0c8
#define GCVM_L2_CONTEXT_IDENTITY_PHYS_HI32	0x0a0cc
#define GCVM_INVALIDATE_ENG17_ADDR_RANGE_LO32	0x0a544
#define GCVM_INVALIDATE_ENG17_ADDR_RANGE_HI32	0x0a548
#define GCVM_INVALIDATE_ENG17_REQ		0x0a470
#define GCVM_INVALIDATE_ENG17_ACK		0x0a4b8
#define CP_DEBUG				0x0c1fc
/* S6 golden registers and constants (gfx_v11_0.c:319-340, 2231-2279) */
#define CGTT_WD_CLK_CTRL			0x3c218
#define CGTT_GS_NGG_CLK_CTRL			0x3c21c
#define CPF_GCR_CNTL				0x0c6cc
#define GL2C_CTRL3				0x33830
#define PA_CL_ENHANCE				0x08a14
#define PA_SC_ENHANCE_3				0x2a510
#define PA_SC_VRS_SURFACE_CNTL_1		0x2a580
#define TA_CNTL_AUX				0x09508
#define TCP_CNTL2				0x2e68c
#define TCP_CNTL				0x2e688
#define GRBM_CNTL				0x08000
#define SH_MEM_CONFIG				0x2a790
#define RLC_CGCG_CGLS_CTRL			0x3b124
#define RLC_SRM_CNTL				0x3b200
#define RLC_CSIB_ADDR_LO			0x2a61c
#define RLC_CSIB_ADDR_HI			0x2a620
#define RLC_CSIB_LENGTH				0x2a624
/* S7 CP gfx ring 0, register path (gfx_v11_0.c:3834-3932) */
#define CP_RB_WPTR_DELAY			0x08704
#define CP_RB_VMID				0x0c144
#define GRBM_GFX_CNTL				0x2a400
#define CP_RB0_CNTL				0x0c104
#define CP_RB0_WPTR				0x0c150
#define CP_RB0_WPTR_HI				0x0c154
#define CP_RB0_RPTR_ADDR			0x0c10c
#define CP_RB0_RPTR_ADDR_HI			0x0c110
#define CP_RB_WPTR_POLL_ADDR_LO			0x0c3ac
#define CP_RB_WPTR_POLL_ADDR_HI			0x0c3b0
#define CP_RB0_BASE				0x0c100
#define CP_RB0_BASE_HI				0x0c2c4
#define CP_RB_ACTIVE				0x0c680
#define CP_RB_DOORBELL_CONTROL			0x0c3b4
#define CP_RB_DOORBELL_RANGE_LOWER		0x0c168
#define CP_RB_DOORBELL_RANGE_UPPER		0x0c16c
#define CP_MEC_DOORBELL_RANGE_LOWER		0x0c170
#define CP_MEC_DOORBELL_RANGE_UPPER		0x0c174
#define CP_MAX_CONTEXT				0x0c2b8
#define CP_DEVICE_ID				0x0c12c
#define CP_ME_CNTL				0x2a00c
#define CP_MEC_CNTL				0x2a008
#define CP_RB0_RPTR				0x08700
#define CP_RB1_CNTL				0x0c184
#define CP_RB1_WPTR				0x0c158
#define CP_RB1_WPTR_HI				0x0c15c
#define CP_RB1_RPTR_ADDR			0x0c188
#define CP_RB1_RPTR_ADDR_HI			0x0c18c
#define CP_RB1_BASE				0x0c180
#define CP_RB1_BASE_HI				0x0c2c8
#define CP_RB1_ACTIVE				0x0c684
#define CP_RB1_RPTR				0x086fc
#define CP_GFX_MQD_BASE_ADDR			0x0c378
#define CP_GFX_MQD_BASE_ADDR_HI			0x0c37c
#define GCVM_L2_PROTECTION_FAULT_ADDR_LO32	0x0a0a4
#define GCVM_L2_PROTECTION_FAULT_ADDR_HI32	0x0a0a8
#define CP_STAT_REG				0x08680
#define GRBM_STATUS_REG				0x08010
#define SCRATCH_REG0				0x30100
/* S8 SDMA0 queue 0 (sdma_v6_0.c:471-618) */
#define SDMA0_F32_CNTL				0x3e268
#define SDMA0_CNTL				0x049f0
#define SDMA0_SEM_WAIT_FAIL_TIMER_CNTL		0x04a08
#define SDMA0_STATUS_REG			0x04a14
#define SDMA0_WATCHDOG_CNTL			0x04a38
#define SDMA0_UTCL1_CNTL			0x04a70
#define SDMA0_UTCL1_PAGE			0x04a7c
#define SDMA0_QUEUE0_RB_CNTL			0x04b80
#define SDMA0_QUEUE0_RB_BASE			0x04b84
#define SDMA0_QUEUE0_RB_BASE_HI			0x04b88
#define SDMA0_QUEUE0_RB_RPTR			0x04b8c
#define SDMA0_QUEUE0_RB_RPTR_HI			0x04b90
#define SDMA0_QUEUE0_RB_WPTR			0x04b94
#define SDMA0_QUEUE0_RB_WPTR_HI			0x04b98
#define SDMA0_QUEUE0_RB_RPTR_ADDR_HI		0x04ba0
#define SDMA0_QUEUE0_RB_RPTR_ADDR_LO		0x04ba4
#define SDMA0_QUEUE0_IB_CNTL			0x04ba8
#define SDMA0_QUEUE0_DOORBELL			0x04bc8
#define SDMA0_QUEUE0_DOORBELL_OFFSET		0x04c2c
#define SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_HI	0x04c48
#define SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO	0x04c4c
#define SDMA0_QUEUE0_MINOR_PTR_UPDATE		0x04c54

/* gate stages (host.h GATE_GC_HUB .. GATE_SDMA map to these) */
enum { GFX_GATE_HUB, GFX_GATE_GC, GFX_GATE_RING, GFX_GATE_SDMA, GFX_GATES };
/* the stage's allow-list holds this BAR5 byte offset (any value; every write is logged) */
bool gfx_gate_allows(int stage, uint32 byteoff);
/* the list itself (count in *n), for the self-test */
const uint32* gfx_gate_list(int stage, uint32* n);

/*
 * The GFX window (host.h GFX_CARVE_OFFSET): the firmware staging area of S2 first (it must stay
 * intact until the RLC bootload completes), then the pages S5-S8 use. MC address of a slot:
 * fb_mc_base + GFX_CARVE_OFFSET + off; physical: the carve-out alias + the same offset.
 */
enum { GFX_SLOT_FW, GFX_SLOT_PT, GFX_SLOT_SCRATCH, GFX_SLOT_DUMMY, GFX_SLOT_WB, GFX_SLOT_GFX_RING,
	GFX_SLOT_SDMA_RING, GFX_SLOT_GFX_IB, GFX_SLOT_SDMA_IB, GFX_SLOT_CSB, GFX_SLOT_GFX_RING1, GFX_SLOT_GFX_MQD, GFX_SLOTS };
struct gfx_slot {
	const char* name;
	uint32 off, size, align;
};
extern const struct gfx_slot gfx_layout[GFX_SLOTS];
#define GFX_WIN_USED	0x20e000u	/* end of the last slot */
#define GFX_RING_BYTES	0x2000u		/* 8 KiB each, Linux's default (spec 5.5) */
/* write-back page slots (byte offsets in GFX_SLOT_WB; 8-byte aligned where 64-bit) */
#define WB_GFX_RPTR	0x00
#define WB_GFX_WPTR	0x08
#define WB_GFX_IB_DST	0x10	/* WRITE_DATA target of the IB test */
#define WB_GFX_FENCE	0x18	/* RELEASE_MEM target */
#define WB_SDMA_RPTR	0x20	/* 64-bit, bytes */
#define WB_SDMA_WPTR	0x28	/* 64-bit poll shadow, bytes */
#define WB_SDMA_RING_DST 0x30
#define WB_SDMA_IB_DST	0x38
#define WB_SDMA_FENCE	0x40
#define WB_GFX1_RPTR	0x48	/* gfx ring 1 (pipe 1) */
#define WB_GFX1_WPTR	0x50
#define WB_USED		0x58
/* the layout fits a window of win bytes, every slot aligned and after the previous one, the
 * firmware (fw_total bytes) inside its slot, the write-back slots inside their page */
bool gfx_layout_ok(uint32 fw_total, uint64 win, const char** why);

/* the context-0 GART range the zeroed table covers (spec 5.4: outside the FB aperture) */
#define GFX_GART_START	0x7fff00000000ull
#define GFX_GART_END	(GFX_GART_START + 0x200000ull - 1)

/* the GFXHUB client of a GCVM_L2_PROTECTION_FAULT_STATUS value (CID, bits 16:9) */
const char* gfx_fault_client(uint32 status);

/* CP_RB0_CNTL for a ring of bytes (RB_BUFSZ log2(bytes/8), RB_BLKSZ - 2, KMD_QUEUE) */
uint32 gfx_rb_cntl(uint32 bytes);
/* SDMA0_QUEUE0_RB_CNTL from its value old: RB_SIZE log2(bytes/4), RB_PRIV; wb adds
 * RPTR_WRITEBACK_ENABLE and F32_WPTR_POLL_ENABLE, WPTR_POLL_ENABLE cleared; en RB_ENABLE */
uint32 sdma_rb_cntl(uint32 old, uint32 bytes, bool wb, bool en);

/* PM4 (nvd.h): each writes at p and returns the dword count */
#define PM4_NOP_1DW	0xffff1000u	/* PACKET3(NOP, 0x3fff) */
uint32 pm4_set_uconfig(uint32* p, uint32 reg_byte, uint32 v);	/* 3 */
uint32 pm4_write_data(uint32* p, uint64 mc, uint32 v);		/* 5, DST_SEL 5 memory, WR_CONFIRM */
uint32 pm4_ib(uint32* p, uint64 mc, uint32 len_dw);		/* 4, VMID 0 */
uint32 pm4_release_mem(uint32* p, uint64 mc, uint32 seq);	/* 8, 32-bit data, no interrupt */
/* the commit pad of the gfx ring (align_mask 0xff) after wptr dwords */
uint32 pm4_pad(uint32* p, uint32 wptr);
/* the GC 11 clear-state stream (gfx_v11_0_get_csb_buffer / cp_gfx_start): PREAMBLE begin,
 * CONTEXT_CONTROL, SET_CONTEXT_REG per extent, PA_SC_TILE_STEERING_OVERRIDE 0, PREAMBLE end,
 * CLEAR_STATE; GFX_CSB_DWORDS long (gfx_v11_0_get_csb_size) */
#define GFX_CSB_DWORDS	960u
uint32 pm4_clear_state(uint32* p);

/* SDMA 6.0 (sdma_v6_0_0_pkt_open.h) */
uint32 sdma_write_linear(uint32* p, uint64 mc, uint32 v);	/* 5 */
uint32 sdma_fence(uint32* p, uint64 mc, uint32 seq);		/* 4, MTYPE UC */
/* NOPs so the 6-dword INDIRECT ends on 8 dwords (wptr in dwords), then the packet */
uint32 sdma_ib(uint32* p, uint32 wptr, uint64 mc, uint32 len_dw);
/* the commit pad (align_mask 0xf, NOP 0) after wptr dwords */
uint32 sdma_pad(uint32* p, uint32 wptr);

#endif	/* RDCN_GFX_RING_H */
