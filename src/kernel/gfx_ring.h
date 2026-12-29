/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (register offsets and values follow Linux's gc_11_0_0_offset.h, osssys_6_0_0_offset.h and gfx_v11_0.c)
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
/* phase 3.4 step 6, from gc_11_0_0_offset.h (U16: regGCVM_CONTEXT1_CNTL 0x1689,
 * _PAGE_TABLE_BASE/START/END_ADDR_LO32 0x16f5/0x1715/0x1735, regGCVM_INVALIDATE_ENG0_REQ/ACK
 * 0x16ab/0x16bd, _ADDR_RANGE_LO32 0x16cf; BASE_IDX 0): context n at + (n - 1) * 4 (CNTL) or * 8
 * (the LO32/HI32 pairs), engine k at + k * 4 (REQ, ACK) or * 8 (ADDR_RANGE). They agree with the
 * context-0 / engine-17 offsets above. */
#define GCVM_CONTEXT1_CNTL			0x0a3a4
#define GCVM_CONTEXT1_PT_START_LO32		0x0a5d4
#define GCVM_CONTEXT1_PT_END_LO32		0x0a654
#define GCVM_INVALIDATE_ENG0_REQ		0x0a42c
#define GCVM_INVALIDATE_ENG0_ACK		0x0a474
#define GCVM_INVALIDATE_ENG0_ADDR_RANGE_LO32	0x0a4bc
#define GCVM_INVALIDATE_ENG0_ADDR_RANGE_HI32	0x0a4c0
/* step 10: the SDMA ring's invalidate engine (engine 0 is gfx ring 0's; amdgpu_gmc_allocate_vm_inv_eng gives
 * each ring its own, so two rings' flushes never share a REQ/ACK pair) */
#define GPU3D_SDMA_INV_ENG			1
#define GCVM_INVALIDATE_ENG1_ADDR_RANGE_LO32	0x0a4c4
#define GCVM_INVALIDATE_ENG1_ADDR_RANGE_HI32	0x0a4c8
/* step 13 C2: the compute ring's invalidate engine (REQ/ACK at engine 0's + 2 * 4, ADDR_RANGE + 2 * 8) */
#define GPU3D_CMP_INV_ENG			2
#define GCVM_INVALIDATE_ENG2_ADDR_RANGE_LO32	0x0a4cc
#define GCVM_INVALIDATE_ENG2_ADDR_RANGE_HI32	0x0a4d0
#define SH_MEM_BASES				0x2a78c	/* regSH_MEM_BASES 0x09e3, BASE_IDX 1 */
/* every VMID's SH_MEM_CONFIG (DEFAULT_SH_MEM_CONFIG: ADDRESS_MODE_64, ALIGNMENT UNALIGNED, INITIAL_INST_PREFETCH
 * 3) and, VMIDs 1-15, SH_MEM_BASES (PRIVATE_BASE 0x1000, SHARED_BASE 0x2000: gmc_v11_0.c:633-637), as
 * gfx_v11_0_constants_init programs them (gfx_v11_0.c:2258-2271) */
#define GFX_SH_MEM_CONFIG			0xc00cu
#define GFX_SH_MEM_BASES			(0x2000u << 16 | 0x1000u)
#define RLC_SPM_MC_CNTL				0x2a608	/* regRLC_SPM_MC_CNTL 0x0982, BASE_IDX 1; RLC_SPM_VMID 3:0 */
/* GCVM_CONTEXTn_CNTL as gfxhub_v3_0_setup_vmid_config + amdgpu_gmc_set_vm_fault_masks leave it:
 * ENABLE_CONTEXT, PAGE_TABLE_DEPTH 3, BLOCK_SIZE 0, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT 0 (the
 * fields under GCVM_CTX_MASK), the seven *_FAULT_ENABLE_DEFAULT and *_ENABLE_INTERRUPT (bits 9-22) */
#define GCVM_CTX_MASK		0x007ffeffu
#define GCVM_CTX_CNTL		0x007ffe07u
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
#define GRBM_GFX_INDEX				0x30800	/* step 11: regGRBM_GFX_INDEX 0x2200, BASE_IDX 1 (S6 CU reads) */
/* S7 CP gfx ring 0, register path (gfx_v11_0.c:3834-3932) */
#define CP_RB_WPTR_DELAY			0x08704
#define CP_RB_VMID				0x0c144
#define GRBM_GFX_CNTL				0x2a400
/* step 7: the per-VMID registers gfx_v11_0_init_compute_vmid / init_gds_vmid program (gc_11_0_0_offset.h:
 * SPI_GDBG_PER_VMID_CNTL 0x1f72 base 0 is banked by GRBM_GFX_CNTL.VMID like SH_MEM_*; the GDS ones are
 * one register per VMID: GDS_VMID0_BASE/SIZE 0x20a0/0x20a1 + 2n, GWS 0x20c0 + n, OA 0x20d0 + n) */
#define SPI_GDBG_PER_VMID_CNTL			0x0c748
#define GDS_VMID0_BASE				0x0cc00
#define GDS_VMID0_SIZE				0x0cc04
#define GDS_GWS_VMID0				0x0cc80
#define GDS_OA_VMID0				0x0ccc0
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
/* step 9 L1 (gfx_v11_0_soft_reset, gfx_v11_0.c:5199-5330; gc_11_0_0_offset.h, BASE_IDX 0 unless noted) */
#define GRBM_SOFT_RESET				0x08020	/* 0x0da8 */
#define GRBM_SOFT_RESET_CP_GFX			0x000f0001u	/* SOFT_RESET_CP, _GFX, _CPF, _CPC, _CPG */
#define CP_GFX_HQD_ACTIVE			0x0c380	/* 0x1e80 */
#define CP_HQD_ACTIVE				0x0c82c	/* 0x1fab */
#define CP_SOFT_RESET_CNTL			0x0c6e4	/* 0x1f59; CMP_HQD_REG_RESET bit 2 */
/* step 13 C0/C1 (docs/3D-STEP13-PLAN.md 1.1): the MEC HQD registers, banked by GRBM_GFX_CNTL me/pipe/queue
 * (gc_11_0_0_offset.h, BASE_IDX 0). CP_MQD_BASE_ADDR .. CP_HQD_PQ_WPTR_HI is the block hqd_load_v11
 * (amdgpu_amdkfd_gfx_v11.c:197-202) writes from the MQD, v11_compute_mqd dwords 128.. */
#define CP_MQD_BASE_ADDR			0x0c824	/* 0x1fa9 */
#define CP_HQD_VMID				0x0c830	/* 0x1fac */
#define CP_HQD_PERSISTENT_STATE			0x0c834	/* 0x1fad */
#define CP_HQD_QUANTUM				0x0c840	/* 0x1fb0 */
#define CP_HQD_PQ_BASE				0x0c844	/* 0x1fb1, _HI + 4 */
#define CP_HQD_PQ_RPTR				0x0c84c	/* 0x1fb3 */
#define CP_HQD_PQ_RPTR_REPORT_ADDR		0x0c850	/* 0x1fb4, _HI + 4 */
#define CP_HQD_PQ_WPTR_POLL_ADDR		0x0c858	/* 0x1fb6, _HI + 4 */
#define CP_HQD_PQ_DOORBELL_CONTROL		0x0c860	/* 0x1fb8 */
#define CP_HQD_PQ_CONTROL			0x0c868	/* 0x1fba */
#define CP_HQD_IB_CONTROL			0x0c878	/* 0x1fbe */
#define CP_HQD_DEQUEUE_REQUEST			0x0c884	/* 0x1fc1: never written but 0 (plan 5) */
#define CP_MQD_CONTROL				0x0c8ac	/* 0x1fcb */
#define CP_HQD_EOP_BASE_ADDR			0x0c8b8	/* 0x1fce, _HI + 4 */
#define CP_HQD_EOP_CONTROL			0x0c8c0	/* 0x1fd0 */
#define CP_HQD_EOP_RPTR				0x0c8c4	/* 0x1fd1; INIT_FETCHER bit 31 */
#define CP_HQD_CTX_SAVE_BASE_ADDR_LO		0x0c8d0	/* 0x1fd4 */
#define CP_HQD_ERROR				0x0c8f0	/* 0x1fdc */
#define CP_HQD_PQ_WPTR_LO			0x0c8fc	/* 0x1fdf */
#define CP_HQD_PQ_WPTR_HI			0x0c900	/* 0x1fe0 */
#define CP_HQD_DEQUEUE_STATUS			0x0c920	/* 0x1fe8 */
#define CP_PQ_WPTR_POLL_CNTL			0x0c20c	/* 0x1e23: PERIOD 7:0, EN bit 31 (not banked) */
#define CP_PQ_WPTR_POLL_CNTL1			0x0c210	/* 0x1e24: QUEUE_MASK (pipe * 4 + queue) */
#define CP_ME1_PIPE0_INT_CNTL			0x0c214	/* 0x1e25; step 13 C3: TIME_STAMP_INT_ENABLE bit 26 (S7 list) */
#define CP_ME1_INT_EOP				(1u << 26)	/* gfx_v11_0_set_compute_eop_interrupt_state */
#define CP_PQ_STATUS				0x0c2e0	/* 0x1e58 */
#define CP_CPC_STATUS				0x08210	/* 0x0e24, BUSY_STAT + 4, STALLED_STAT1 + 8 */
#define CP_MEC1_INSTR_PNTR			0x086a0	/* 0x0f48 */
#define CP_MES_CNTL				0x3201c	/* 0x2807 BASE_IDX 1 */
#define CP_MES_INSTR_PNTR			0x3204c	/* 0x2813 BASE_IDX 1, banked by pipe (me 3) */
#define CP_MES_GP3_LO				0x32124	/* 0x2849 BASE_IDX 1: the MES firmware's version, me 3 */
#define CP_MEC_RS64_CNTL			0x32410	/* 0x2904 BASE_IDX 1 */
#define RLC_CP_SCHEDULERS			0x2a628	/* 0x098a BASE_IDX 1 */
#define RCC_DOORBELL_APER_EN			0x03780	/* nbio_7_7_0 0x00c0 + segment 2 0xd20 (nbio_v7_7.c:107-117) */
#define RLC_SAFE_MODE				0x2a600	/* 0x0980 BASE_IDX 1; CMD bit 0, MESSAGE 4:1 */
#define RLC_CNTL				0x3b000	/* 0x4c00 BASE_IDX 1; RLC_ENABLE_F32 bit 0 */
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
/* step 10 L1 (sdma_v6_0_soft_reset, sdma_v6_0.c:735-768; gc_11_0_0_offset.h BASE_IDX 0) */
#define SDMA0_FREEZE				0x04a2c	/* 0x002b; FREEZE bit 4, FROZEN bit 5 */
#define SDMA0_QUEUE0_PREEMPT			0x04c40	/* 0x00b0 */
#define GRBM_SOFT_RESET_SDMA0			0x00800000u	/* GRBM_SOFT_RESET__SOFT_RESET_SDMA0_MASK */
/* the EOP interrupt of gfx pipe 0 (gfx_v11_0_set_gfx_eop_interrupt_state): TIME_STAMP | GENERIC0 */
#define CP_INT_CNTL_RING0			0x0c1a8
#define CP_INT_STATUS_RING0			0x0c1b4
#define CP_INT_EOP				(1u << 26 | 1u << 31)
#define SDMA0_CNTL_TRAP_ENABLE			1u
/* 3.2 IH 6.0.1 ring 0 (osssys_6_0_0_offset.h dword + OSSSYS segment 0x10a0, * 4; ih_v6_0.c) */
#define IH_RB_CNTL				0x04480
#define IH_RB_BASE				0x04484
#define IH_RB_BASE_HI				0x04488
#define IH_RB_RPTR				0x0448c
#define IH_RB_WPTR				0x04490
#define IH_RB_WPTR_ADDR_HI			0x04494
#define IH_RB_WPTR_ADDR_LO			0x04498
#define IH_DOORBELL_RPTR			0x0449c
#define IH_RB_CNTL_RING1			0x044b0
#define IH_CNTL2				0x04584
#define IH_STATUS				0x04588
#define IH_INT_FLOOD_CNTL			0x045d4
#define IH_STORM_CLIENT_LIST_CNTL		0x045e8
#define IH_MSI_STORM_CTRL			0x04644
#define IH_CHICKEN				0x048b4	/* read only: PSP loading (ih_v6_0.c:337-345) */
/* IH_RB_CNTL fields (osssys_6_0_0_sh_mask.h) */
#define IH_RB_ENABLE		(1u << 0)
#define IH_ENABLE_INTR		(1u << 17)
#define IH_OVERFLOW_CLEAR	(1u << 31)
/* nbio_v7_7_ih_control / ih_doorbell_range: SMN registers through BIF_BX0_PCIE_INDEX2/DATA2 (BAR5
 * 0x38/0x3c, amdgpu_device_indirect_wreg); byte address (segment + dword) * 4, nbio_7_7_0_offset.h */
#define PCIE_INDEX2_REG				0x00038
#define PCIE_DATA2_REG				0x0003c
#define SMN_BIF_BX1_INTERRUPT_CNTL		0x10123844u	/* (0x4040000 + 0x8e11) * 4 */
#define SMN_BIF_BX1_INTERRUPT_CNTL2		0x10123848u
#define SMN_GDC0_BIF_IH_DOORBELL_RANGE		0x01403bc8u	/* (0x10400 + 0x4f0af2) * 4 */
/* IV client and source ids (soc15_ih_clientid.h, irqsrcs_gfx_11_0_0.h) of the two self-test sources */
#define IH_CLIENT_GRBM_CP	0x14
#define IH_SRC_CP_EOP		0xb5	/* GFX_11_0_0__SRCID__CP_EOP_INTERRUPT */
#define IH_CLIENT_GFX		0x0a	/* SOC21_IH_CLIENTID_GFX: SDMA traps (sdma_v6_0.c:1298) */
#define IH_SRC_SDMA_TRAP	0x31	/* GFX_11_0_0__SRCID__SDMA_TRAP */
#define IH_SRC_VM_FAULT		0x00	/* GFX client: UTCL2_1_0__SRCID__FAULT, the GFXHUB (gmc_v11_0.c:810) */

/* gate stages (host.h GATE_GC_HUB .. GATE_IH map to these) */
enum { GFX_GATE_HUB, GFX_GATE_GC, GFX_GATE_RING, GFX_GATE_SDMA, GFX_GATE_IH, GFX_GATES };
/* the stage's allow-list holds this BAR5 byte offset (any value; every write is logged) */
bool gfx_gate_allows(int stage, uint32 byteoff);
/* the list itself (count in *n), for the self-test */
const uint32* gfx_gate_list(int stage, uint32* n);
/* GATE_IH's indirect NBIO writes: PCIE_INDEX2 only with one of the three SMN addresses, PCIE_DATA2
 * only while PCIE_INDEX2 (index_now, read from the register) holds one of them */
bool gfx_ih_nbio_allows(uint32 byteoff, uint32 v, uint32 index_now);
/* the run-time classes (no gate stage, host_run_wr32): the two registers the IH halves write, and
 * the live rings' write pointers (docs/3D-KERNEL-INTERFACE.md 6.4 item 3: CP_RB0_WPTR/HI, and
 * SDMA0 queue 0's RB_WPTR/HI) */
bool gfx_ih_runtime_allows(uint32 byteoff);
bool gfx_run_allows(uint32 byteoff);
/* step 6: the VM fault handler's one write, GCVM_L2_PROTECTION_FAULT_CNTL bit 0
 * (CLEAR_PROTECTION_FAULT_STATUS_ADDR, gmc_v11_0.c:138); the caller checks the mask is bit 0 */
bool gfx_vm_runtime_allows(uint32 byteoff);
/* step 7 (U1 read-back): GRBM_GFX_CNTL with only a VMID (bits 7:4) selected, the bank select of the
 * per-VMID registers (soc21_grbm_select(0, 0, 0, vmid)); host_run_banked_rd32 restores 0 */
bool gfx_bank_runtime_allows(uint32 byteoff, uint32 v);
/* step 9 (RUN_RESET, gfx.c gfx_reset): the L1 recovery's writes, at run time from the scheduler: the S7
 * ring list (GATE_GC_RING's), RLC_SAFE_MODE, CP_SOFT_RESET_CNTL, CP_DEBUG (S5's
 * CPG_UTCL1_ERROR_HALT_DISABLE again); GRBM_SOFT_RESET only with bits of GRBM_SOFT_RESET_CP_GFX (never
 * RLC, SDMA or any other block) */
bool gfx_reset_runtime_allows(uint32 byteoff, uint32 v);
/* step 10 (RUN_SDMA_RESET, gfx.c sdma_reset): the SDMA L1's writes: the S8 list (GATE_SDMA's), SDMA0_FREEZE,
 * SDMA0_QUEUE0_PREEMPT, and GRBM_SOFT_RESET only with the value 0 or GRBM_SOFT_RESET_SDMA0 (never the CP, RLC,
 * display or any other block) */
bool gfx_sdma_reset_runtime_allows(uint32 byteoff, uint32 v);
/* step 13 C0/C1 (RUN_HQD, trace.c host_run_hqd): a bank select sel of GRBM_GFX_CNTL is ME1 pipe 0-3 queue 0-3 or
 * ME3 (MES) pipe 0-1 queue 0, VMID 0; any register may be read in it; a write (wr) only with sel ME1 pipe 0 queue 0
 * (GFX_HQD_SEL) to CP_MQD_BASE_ADDR .. CP_HQD_PQ_WPTR_HI (CP_HQD_DEQUEUE_REQUEST only 0) or CP_PQ_WPTR_POLL_CNTL(1) */
#define GFX_HQD_SEL	(1u << 2)	/* soc21_grbm_select(1, 0, 0, 0) */
bool gfx_hqd_runtime_allows(uint32 sel, uint32 byteoff, uint32 v, bool wr);

/*
 * The GFX window (host.h GFX_CARVE_OFFSET): the firmware staging area of S2 first (it must stay
 * intact until the RLC bootload completes), then the pages S5-S8 use. MC address of a slot:
 * fb_mc_base + GFX_CARVE_OFFSET + off; physical: the carve-out alias + the same offset.
 */
enum { GFX_SLOT_FW, GFX_SLOT_PT, GFX_SLOT_SCRATCH, GFX_SLOT_DUMMY, GFX_SLOT_WB, GFX_SLOT_GFX_RING,
	GFX_SLOT_SDMA_RING, GFX_SLOT_GFX_IB, GFX_SLOT_SDMA_IB, GFX_SLOT_CSB, GFX_SLOT_GFX_RING1, GFX_SLOT_GFX_MQD,
	GFX_SLOT_IH_RING, GFX_SLOT_CMP_RING, GFX_SLOT_CMP_MQD, GFX_SLOT_CMP_EOP, GFX_SLOTS };
struct gfx_slot {
	const char* name;
	uint32 off, size, align;
};
extern const struct gfx_slot gfx_layout[GFX_SLOTS];
#define GFX_WIN_USED	0x252000u	/* end of the last slot */
#define GFX_RING_BYTES	0x2000u		/* 8 KiB each, Linux's default (spec 5.5) */
#define IH_RING_BYTES	0x40000u	/* 256 KiB, IH_RING_SIZE (amdgpu_ih.h:30) */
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
#define WB_IH_WPTR	0x58	/* IH ring 0 wptr write-back (IH_RB_WPTR format) */
#define WB_CMP_RPTR	0x60	/* step 13 C1: the MEC queue's rptr report (dwords) */
#define WB_CMP_WPTR	0x68	/* its 64-bit wptr poll (dwords) */
#define WB_CMP_FENCE	0x70	/* its RELEASE_MEM64 target */
#define WB_CMP_DST	0x78	/* its WRITE_DATA target */
#define WB_USED		0x80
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
/* 8, 32-bit data; intr: INT_SEL 2 (interrupt once the data is written), else INT_SEL 0 */
uint32 pm4_release_mem(uint32* p, uint64 mc, uint32 seq, bool intr);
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
uint32 sdma_trap(uint32* p);					/* 2, INT_CONTEXT 0 */
/* NOPs so the 6-dword INDIRECT ends on 8 dwords (wptr in dwords), then the packet */
uint32 sdma_ib(uint32* p, uint32 wptr, uint64 mc, uint32 len_dw);
/* the commit pad (align_mask 0xf, NOP 0) after wptr dwords */
uint32 sdma_pad(uint32* p, uint32 wptr);

/* IH v6 (ih_v6_0.c, amdgpu_ih.c) */
/* IH_RB_CNTL of ring 0 from its value old (ih_v6_0_rb_cntl + RPTR_REARM = msi): MC_SPACE 4,
 * WPTR_OVERFLOW_CLEAR and _ENABLE, RB_SIZE log2(bytes / 4), WPTR_WRITEBACK, MC_SNOOP, MC_RO 0,
 * MC_VMID 0; ring and interrupt still off */
uint32 ih_rb_cntl(uint32 old, uint32 bytes, bool msi);
/* one 32-byte IV (amdgpu_ih_decode_iv_helper) */
struct ih_entry {
	uint8 client, src, ring, vmid, vmid_src, ts_src, node;
	uint16 pasid;
	uint64 ts;
	uint32 data[4];
};
void ih_decode(const uint32 dw[8], struct ih_entry* e);
/* a write-back or IH_RB_WPTR value: the byte offset in a ring of bytes, *overflow its RB_OVERFLOW
 * bit (bit 0) */
uint32 ih_wptr(uint32 v, uint32 bytes, bool* overflow);
/* the rptr to resume from after an overflow at wptr (the oldest entry not overwritten) */
uint32 ih_overflow_rptr(uint32 wptr, uint32 bytes);
/* entries between rptr and wptr (bytes, wrapping) */
uint32 ih_pending(uint32 rptr, uint32 wptr, uint32 bytes);

#endif	/* RDCN_GFX_RING_H */
