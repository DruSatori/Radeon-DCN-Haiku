/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * gfx_survey: 3D phase 3.0 read-only survey of the blocks a 3D driver needs
 * on a Radeon 780M (Phoenix, GC 11.0.1) under Haiku, as the system firmware
 * (and the 2D driver, if loaded) left them: GC (GRBM, CP ME/PFP/MEC, RLC,
 * IMU), MES, SDMA0 6.0.1, IH 6.0.1, GFXHUB and MMHUB 3.0.1 (FB/AGP/system
 * apertures, VM context0, L2), HDP 5.2.1, the GPU's PCI MSI/MSI-X
 * capabilities, and the AMD-Vi IOMMU (ACPI IVRS, control register, device
 * table entry of the GPU).
 *
 * Read-only by construction: BAR5, the ACPI tables, the IOMMU MMIO and the
 * IOMMU device table are mapped through /dev/misc/poke with B_READ_AREA only;
 * PCI config space is read with POKE_PCI_READ_CONFIG. No register, PCI config
 * or memory writes, no MM_INDEX window. Registers that Linux reads only
 * after selecting a pipe/queue through GRBM_GFX_CNTL (CP_MES_* program
 * counters, SDMA/CP queue registers) show whatever selection is current;
 * GRBM_GFX_CNTL itself is printed.
 *
 * Register byte offsets into BAR5 = (segment base + dword offset) * 4.
 * Segment bases from this box's IP discovery table (tools/ipdisc -m on
 * haiku780, tests/fixtures/ipdisc-haiku780.txt has the run):
 *   GC 11.0.1      0x1260 0xa000 0x2402c00   (SDMA0 6.0.1 has the same bases)
 *   MMHUB 3.0.1    0x13200 0x1a000 0x2408800
 *   OSSSYS(IH) 6.0.1  0x10a0 0x240a000
 *   HDP 5.2.1      0xf20 0x240a400
 * Only BASE_IDX 0 and 1 are inside the 512 KiB BAR5. Dword offsets and
 * BASE_IDX from Linux drivers/gpu/drm/amd/include/asic_reg/ at the pinned
 * commit 65e4fd94 (tools/fetch_regs.py; these four headers are not in
 * tools/MANIFEST.regs.sha256 and were fetched separately):
 *   gc/gc_11_0_0_offset.h, mmhub/mmhub_3_0_1_offset.h,
 *   oss/osssys_6_0_0_offset.h, hdp/hdp_5_2_1_offset.h
 * (Linux uses these for GC 11.0.1, MMHUB 3.0.1, IH 6.0.1 and HDP 5.2.1:
 * gfx_v11_0.c, mmhub_v3_0_1.c, ih_v6_0.c, hdp_v5_2.c). Each table entry
 * below carries ":line dword BASE_IDX" of its header.
 *
 * Fields (_sh_mask.h of the same headers):
 *   GRBM_STATUS GUI_ACTIVE bit 31, CP_BUSY bit 29 (gc :5488/5486)
 *   CP_ME_CNTL PFP_HALT bit 26, ME_HALT bit 28, PFP/ME_PIPE0_RESET 18/20
 *     (gc :24037/24039/24031/24033)
 *   CP_MEC_CNTL MEC_ME1_HALT bit 30 (gc :24000); CP_MEC_RS64_CNTL MEC_HALT
 *     bit 30 (gc :28415)
 *   CP_MES_CNTL MES_PIPE0_RESET bit 16, MES_PIPE0_ACTIVE bit 26, MES_HALT
 *     bit 30 (gc :27823/27827/27831)
 *   CP_RB0_CNTL RB_BUFSZ 5:0 (gc :15108); CP_RB_ACTIVE bit 0 (gc :16998)
 *   RLC_CNTL RLC_ENABLE_F32 bit 0 (gc :34026); RLC_STAT RLC_BUSY bit 0
 *     (gc :34048); RLC_RLCS_BOOTLOAD_STATUS BOOTLOAD_COMPLETE bit 31
 *     (gc :36310); GFX_IMU_CORE_CTRL CRESET bit 0 (gc :39453)
 *   SDMA0_F32_CNTL HALT bit 0 (gc :5112); SDMA0_STATUS_REG IDLE bit 0
 *     (gc :190); SDMA0_QUEUEn_RB_CNTL RB_ENABLE bit 0, RB_SIZE 5:1 (gc :988)
 *   xxVM_CONTEXT0_CNTL ENABLE_CONTEXT bit 0, PAGE_TABLE_DEPTH 2:1
 *     (gc :11392; mmhub :5146); xxVM_L2_CNTL ENABLE_L2_CACHE bit 0
 *     (gc :10865; mmhub :4718); xxMC_VM_MX_L1_TLB_CNTL ENABLE_L1_TLB bit 0,
 *     SYSTEM_ACCESS_MODE 4:3, ENABLE_ADVANCED_DRIVER_MODEL bit 6
 *     (gc :11363-11366; mmhub :7246)
 *   FB_LOCATION_BASE/TOP, FB_OFFSET, AGP_*: 23:0, address >> 24; SYSTEM_
 *     APERTURE_LOW/HIGH: 29:0, address >> 18; APERTURE_DEFAULT_ADDR and
 *     CONTEXT0 START/END: page number (address >> 12); CONTEXT0
 *     PAGE_TABLE_BASE: the PDE value (gfxhub_v3_0.c, mmhub_v3_0_1.c)
 *   IH_RB_CNTL RB_ENABLE bit 0, RB_SIZE 5:1 (log2 dwords),
 *     WPTR_WRITEBACK_ENABLE bit 8, WPTR_OVERFLOW_ENABLE bit 16, ENABLE_INTR
 *     bit 17 (osssys :186-194); IH_RB_WPTR RB_OVERFLOW bit 0 (:216);
 *     IH_RB_BASE = address >> 8, IH_RB_BASE_HI = address >> 40 (ih_v6_0.c)
 *   CP_RB0_BASE / SDMA RB_BASE = address >> 8, _HI = address >> 40
 *
 * AMD-Vi: ACPI IVRS layout and the IOMMU MMIO registers from the AMD I/O
 * Virtualization Technology (IOMMU) Specification (AMD pub. 48882):
 * MMIO 0x0000 device table base (51:12 base, 8:0 size in 4 KiB - 1),
 * 0x0018 control (bit 0 IommuEn, 2 EventLogEn, 12 CmdBufEn, 16 GTEn,
 * 17 GAEn), 0x0030 extended features, 0x2020 status. Device table entry,
 * 32 bytes, indexed by the 16-bit device id (bus << 8 | dev << 3 | fn):
 * bit 0 V, bit 1 TV, 11:9 Mode (paging levels, 0 = no translation),
 * 51:12 page table root, bit 61 IR, bit 62 IW.
 *
 * The register offsets and field definitions above are derived from AMD
 * headers that carry this notice:
 *
 *   Copyright 2020-2022 Advanced Micro Devices, Inc.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a
 *   copy of this software and associated documentation files (the
 *   "Software"), to deal in the Software without restriction, including
 *   without limitation the rights to use, copy, modify, merge, publish,
 *   distribute, sublicense, and/or sell copies of the Software, and to
 *   permit persons to whom the Software is furnished to do so, subject to
 *   the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included
 *   in all copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 *   OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 *   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 *   IN NO EVENT SHALL THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY
 *   CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 *   TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 *   SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <OS.h>
#include <PCI.h>
#include <drivers/poke.h>

/* struct p1a_gate and p1a_vram_offset(): MC address -> VRAM offset */
#include "../../include/p1a_gate.h"

struct reg {
	const char*	name;
	uint32		off;
};

/* name, BAR5 byte offset; comment: header line, dword offset, BASE_IDX */
static const struct reg kRegs[] = {
/* GC: gc/gc_11_0_0_offset.h */
	{ "GRBM_STATUS",                               0x08010 },	/* :1846  0x0da4 0 */
	{ "GRBM_STATUS2",                              0x08008 },	/* :1842  0x0da2 0 */
	{ "GRBM_STATUS3",                              0x0801c },	/* :1852  0x0da7 0 */
	{ "GRBM_STATUS_SE0",                           0x08014 },	/* :1848  0x0da5 0 */
	{ "GRBM_GFX_CNTL",                             0x2a400 },	/* :6204  0x0900 1 */
	{ "CP_STAT",                                   0x08680 },	/* :1970  0x0f40 0 */
	{ "CP_BUSY_STAT",                              0x0867c },	/* :1968  0x0f3f 0 */
	{ "CP_CPC_STATUS",                             0x08210 },	/* :1930  0x0e24 0 */
	{ "CP_CPC_BUSY_STAT",                          0x08214 },	/* :1932  0x0e25 0 */
	{ "CP_CPF_STATUS",                             0x0821c },	/* :1936  0x0e27 0 */
	{ "CP_ME_CNTL",                                0x2a00c },	/* :6198  0x0803 1 */
	{ "CP_MEC_CNTL",                               0x2a008 },	/* :6196  0x0802 1 */
	{ "CP_MEC_RS64_CNTL",                          0x32410 },	/* :7762  0x2904 1 */
	{ "CP_ME_INSTR_PNTR",                          0x08698 },	/* :1980  0x0f46 0 */
	{ "CP_MEC1_INSTR_PNTR",                        0x086a0 },	/* :1982  0x0f48 0 */
	{ "CP_MEC_RS64_INSTR_PNTR",                    0x32420 },	/* :7770  0x2908 1 */
	{ "CP_RB0_CNTL",                               0x0c104 },	/* :4118  0x1de1 0 */
	{ "CP_RB0_BASE",                               0x0c100 },	/* :4114  0x1de0 0 */
	{ "CP_RB0_BASE_HI",                            0x0c2c4 },	/* :4312  0x1e51 0 */
	{ "CP_RB_ACTIVE",                              0x0c680 },	/* :4512  0x1f40 0 */
	{ "RLC_CNTL",                                  0x3b000 },	/* :9800  0x4c00 1 */
	{ "RLC_STAT",                                  0x3b010 },	/* :9804  0x4c04 1 */
	{ "RLC_GPM_STAT",                              0x3b9ac },	/* :10370 0x4e6b 1 */
	/* the GC 11.0.1 variant (gfx_v11_0.c:62-63, 3165-3174), not the header's 0x4e82 (0x3ba08) */
	{ "RLC_RLCS_BOOTLOAD_STATUS",                  0x3b9f8 },	/* gfx_v11_0.c:62 0x4e7e 1 */
	{ "RLC_PG_CNTL",                               0x3b10c },	/* :9888  0x4c43 1 */
	{ "RLC_CGCG_CGLS_CTRL",                        0x3b124 },	/* :9898  0x4c49 1 */
	{ "RLC_SAFE_MODE",                             0x2a600 },	/* :10574 0x0980 1 */
	{ "RLC_CP_SCHEDULERS",                         0x2a628 },	/* :10594 0x098a 1 */
	{ "RLC_GPM_THREAD_ENABLE",                     0x3b114 },	/* :9892  0x4c45 1 */
	{ "RLC_SPARE_INT_0",                           0x2a634 },	/* :10600 0x098d 1 */
	{ "GFX_IMU_STATUS",                            0x38154 },	/* :11090 0x4055 1 */
	{ "GFX_IMU_CORE_CTRL",                         0x382d8 },	/* :11227 0x40b6 1 */
	{ "GFX_IMU_CORE_STATUS",                       0x382dc },	/* :11229 0x40b7 1 */
	{ "GFX_IMU_GFX_RESET_CTRL",                    0x382f0 },	/* :11239 0x40bc 1 */
	{ "GFX_IMU_RLC_BOOTLOADER_ADDR_HI",            0x3fe04 },	/* :11307 0x5f81 1 */
	{ "GFX_IMU_RLC_BOOTLOADER_ADDR_LO",            0x3fe08 },	/* :11309 0x5f82 1 */
	{ "GFX_IMU_RLC_BOOTLOADER_SIZE",               0x3fe0c },	/* :11311 0x5f83 1 */
	{ "GFX_IMU_SCRATCH_0",                         0x381a0 },	/* :11106 0x4068 1 */
	{ "GFX_IMU_SCRATCH_10",                        0x381c8 },	/* :11126 0x4072 1 */
	{ "GFX_IMU_C2PMSG_16",                         0x38040 },	/* :10994 0x4010 1 */
	{ "CP_MES_CNTL",                               0x3201c },	/* :7444  0x2807 1 */
	{ "CP_MES_PRGRM_CNTR_START",                   0x32000 },	/* :7434  0x2800 1 */
	{ "CP_MES_PRGRM_CNTR_START_HI",                0x32274 },	/* :7624  0x289d 1 */
	{ "CP_MES_INSTR_PNTR",                         0x3204c },	/* :7468  0x2813 1 */
	{ "CP_MES_MSTATUS_LO",                         0x32058 },	/* :7474  0x2816 1 */
	{ "CP_MES_MCAUSE_LO",                          0x32068 },	/* :7482  0x281a 1 */
	{ "CP_MES_LOCAL_INSTR_BASE_LO",                0x32220 },	/* :7604  0x2888 1 */
	{ "CP_MES_LOCAL_INSTR_BASE_HI",                0x32224 },	/* :7606  0x2889 1 */
	{ "SDMA0_CNTL",                                0x049f0 },	/* :40    0x001c 0 */
	{ "SDMA0_F32_CNTL",                            0x3e268 },	/* :1744  0x589a 1 */
	{ "SDMA0_STATUS_REG",                          0x04a14 },	/* :58    0x0025 0 */
	{ "SDMA0_STATUS1_REG",                         0x04a18 },	/* :60    0x0026 0 */
	{ "SDMA0_STATUS2_REG",                         0x04a60 },	/* :90    0x0038 0 */
	{ "SDMA0_UTCL1_CNTL",                          0x04a70 },	/* :98    0x003c 0 */
	{ "SDMA0_QUEUE0_RB_CNTL",                      0x04b80 },	/* :190   0x0080 0 */
	{ "SDMA0_QUEUE0_RB_BASE",                      0x04b84 },	/* :192   0x0081 0 */
	{ "SDMA0_QUEUE0_RB_BASE_HI",                   0x04b88 },	/* :194   0x0082 0 */
	{ "SDMA0_QUEUE0_RB_RPTR",                      0x04b8c },	/* :196   0x0083 0 */
	{ "SDMA0_QUEUE0_RB_WPTR",                      0x04b94 },	/* :200   0x0085 0 */
	{ "SDMA0_QUEUE0_DOORBELL",                     0x04bc8 },	/* :224   0x0092 0 */
	{ "SDMA0_QUEUE1_RB_CNTL",                      0x04ce0 },	/* :276   0x00d8 0 */
	{ "SDMA0_QUEUE2_RB_CNTL",                      0x04e40 },	/* :362   0x0130 0 */
	{ "GCMC_VM_FB_LOCATION_BASE",                  0x0a360 },	/* :2830  0x1678 0 */
	{ "GCMC_VM_FB_LOCATION_TOP",                   0x0a364 },	/* :2832  0x1679 0 */
	{ "GCMC_VM_FB_OFFSET",                         0x0a01c },	/* :2690  0x15a7 0 */
	{ "GCMC_VM_AGP_BASE",                          0x0a370 },	/* :2838  0x167c 0 */
	{ "GCMC_VM_AGP_BOT",                           0x0a36c },	/* :2836  0x167b 0 */
	{ "GCMC_VM_AGP_TOP",                           0x0a368 },	/* :2834  0x167a 0 */
	{ "GCMC_VM_SYSTEM_APERTURE_LOW_ADDR",          0x0a374 },	/* :2840  0x167d 0 */
	{ "GCMC_VM_SYSTEM_APERTURE_HIGH_ADDR",         0x0a378 },	/* :2842  0x167e 0 */
	{ "GCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB",  0x0a020 },	/* :2692  0x15a8 0 */
	{ "GCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB",  0x0a024 },	/* :2694  0x15a9 0 */
	{ "GCMC_VM_MX_L1_TLB_CNTL",                    0x0a37c },	/* :2844  0x167f 0 */
	{ "GCVM_L2_CNTL",                              0x0a070 },	/* :2730  0x15bc 0 */
	{ "GCVM_L2_CNTL2",                             0x0a074 },	/* :2732  0x15bd 0 */
	{ "GCVM_L2_CNTL3",                             0x0a078 },	/* :2734  0x15be 0 */
	{ "GCVM_CONTEXT0_CNTL",                        0x0a3a0 },	/* :2850  0x1688 0 */
	{ "GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32",   0x0a54c },	/* :3064  0x16f3 0 */
	{ "GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32",   0x0a550 },	/* :3066  0x16f4 0 */
	{ "GCVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32",  0x0a5cc },	/* :3128  0x1713 0 */
	{ "GCVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32",  0x0a5d0 },	/* :3130  0x1714 0 */
	{ "GCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32",    0x0a64c },	/* :3192  0x1733 0 */
	{ "GCVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32",    0x0a650 },	/* :3194  0x1734 0 */
	{ "GCVM_L2_PROTECTION_FAULT_CNTL",             0x0a090 },	/* :2746  0x15c4 0 */
	{ "GCVM_L2_PROTECTION_FAULT_STATUS",           0x0a0a0 },	/* :2754  0x15c8 0 */
	{ "GCVM_L2_PROTECTION_FAULT_ADDR_LO32",        0x0a0a4 },	/* 0x15c9 0: page >> 12 */
	{ "GCVM_L2_PROTECTION_FAULT_ADDR_HI32",        0x0a0a8 },	/* 0x15ca 0 */
/* MMHUB: mmhub/mmhub_3_0_1_offset.h */
	{ "MMMC_VM_FB_LOCATION_BASE",                  0x6a3b0 },	/* :1668  0x08ec 1 */
	{ "MMMC_VM_FB_LOCATION_TOP",                   0x6a3b4 },	/* :1670  0x08ed 1 */
	{ "MMMC_VM_FB_OFFSET",                         0x6a35c },	/* :1626  0x08d7 1 */
	{ "MMMC_VM_AGP_BASE",                          0x6a3c0 },	/* :1676  0x08f0 1 */
	{ "MMMC_VM_AGP_BOT",                           0x6a3bc },	/* :1674  0x08ef 1 */
	{ "MMMC_VM_AGP_TOP",                           0x6a3b8 },	/* :1672  0x08ee 1 */
	{ "MMMC_VM_SYSTEM_APERTURE_LOW_ADDR",          0x6a3c4 },	/* :1678  0x08f1 1 */
	{ "MMMC_VM_SYSTEM_APERTURE_HIGH_ADDR",         0x6a3c8 },	/* :1680  0x08f2 1 */
	{ "MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB",  0x6a360 },	/* :1628  0x08d8 1 */
	{ "MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB",  0x6a364 },	/* :1630  0x08d9 1 */
	{ "MMMC_VM_MX_L1_TLB_CNTL",                    0x6a3cc },	/* :1682  0x08f3 1 */
	{ "MMVM_L2_CNTL",                              0x69c00 },	/* :1034  0x0700 1 */
	{ "MMVM_L2_CNTL2",                             0x69c04 },	/* :1036  0x0701 1 */
	{ "MMVM_L2_CNTL3",                             0x69c08 },	/* :1038  0x0702 1 */
	{ "MMVM_CONTEXT0_CNTL",                        0x69d00 },	/* :1118  0x0740 1 */
	{ "MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32",   0x69eac },	/* :1332  0x07ab 1 */
	{ "MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32",   0x69eb0 },	/* :1334  0x07ac 1 */
	{ "MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32",  0x69f2c },	/* :1396  0x07cb 1 */
	{ "MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32",  0x69f30 },	/* :1398  0x07cc 1 */
	{ "MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32",    0x69fac },	/* :1460  0x07eb 1 */
	{ "MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32",    0x69fb0 },	/* :1462  0x07ec 1 */
	{ "MMVM_L2_PROTECTION_FAULT_CNTL",             0x69c20 },	/* :1050  0x0708 1 */
	{ "MMVM_L2_PROTECTION_FAULT_STATUS",           0x69c30 },	/* :1058  0x070c 1 */
/* IH: oss/osssys_6_0_0_offset.h */
	{ "IH_RB_CNTL",                                0x04480 },	/* :112   0x0080 0 */
	{ "IH_RB_BASE",                                0x04484 },	/* :114   0x0081 0 */
	{ "IH_RB_BASE_HI",                             0x04488 },	/* :116   0x0082 0 */
	{ "IH_RB_RPTR",                                0x0448c },	/* :118   0x0083 0 */
	{ "IH_RB_WPTR",                                0x04490 },	/* :120   0x0084 0 */
	{ "IH_RB_WPTR_ADDR_HI",                        0x04494 },	/* :122   0x0085 0 */
	{ "IH_RB_WPTR_ADDR_LO",                        0x04498 },	/* :124   0x0086 0 */
	{ "IH_DOORBELL_RPTR",                          0x0449c },	/* :126   0x0087 0 */
	{ "IH_RB_CNTL_RING1",                          0x044b0 },	/* :130   0x008c 0 */
	{ "IH_RB_BASE_RING1",                          0x044b4 },	/* :132   0x008d 0 */
	{ "IH_CNTL",                                   0x04580 },	/* :146   0x00c0 0 */
	{ "IH_CNTL2",                                  0x04584 },	/* :148   0x00c1 0 */
	{ "IH_STATUS",                                 0x04588 },	/* :150   0x00c2 0 */
	{ "IH_CHICKEN",                                0x048b4 },	/* :252   0x018d 0 */
	{ "IH_INT_FLOOD_CNTL",                         0x045d4 },	/* :182   0x00d5 0 */
	{ "IH_MSI_STORM_CTRL",                         0x04644 },	/* :224   0x00f1 0 */
	{ "IH_STORM_CLIENT_LIST_CNTL",                 0x045e8 },	/* :190   0x00da 0 */
	{ "IH_CLK_CTRL",                               0x045ec },	/* :192   0x00db 0 */
/* HDP: hdp/hdp_5_2_1_offset.h */
	{ "HDP_VERSION",                               0x03fdc },	/* :68    0x00d7 0 */
	{ "HDP_MISC_CNTL",                             0x03fcc },	/* :62    0x00d3 0 */
	{ "HDP_HOST_PATH_CNTL",                        0x03fb0 },	/* :52    0x00cc 0 */
	{ "HDP_NONSURFACE_BASE",                       0x03d80 },	/* :34    0x0040 0 */
	{ "HDP_NONSURFACE_BASE_HI",                    0x03d88 },	/* :38    0x0042 0 */
	{ "HDP_NONSURFACE_INFO",                       0x03d84 },	/* :36    0x0041 0 */
	{ "HDP_MEM_POWER_CTRL",                        0x03fd0 },	/* :64    0x00d4 0 */
	{ "HDP_CLK_CNTL",                              0x03fe0 },	/* :70    0x00d8 0 */
	{ "HDP_MMHUB_CNTL",                            0x03fd4 },	/* :66    0x00d5 0 */
	{ "HDP_OUTSTANDING_REQ",                       0x03fc8 },	/* :60    0x00d2 0 */
	{ "HDP_XDP_MC_VM_FB_LOCATION_BASE",            0x04194 },	/* :208   0x0145 0 */
	{ "HDP_XDP_BUSY_STS",                          0x04178 },	/* :200   0x013e 0 */
};
#define NREGS	(sizeof(kRegs) / sizeof(kRegs[0]))

#define HI24(r)		((uint64)((r) & 0x00ffffff) << 24)
#define ONES		0xffffffffu

static int sPoke = -1;
static const volatile uint8* sMmio;
static uint32 sVal[NREGS];

static void
die(const char* msg)
{
	fprintf(stderr, "FATAL: %s\n", msg);
	exit(1);
}

static const volatile uint8*
map_ro(phys_addr_t phys, size_t size, const char* name)
{
	phys_addr_t base = phys & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	size_t len = (size + (phys - base) + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	mem_map_args a;
	memset(&a, 0, sizeof(a));
	a.signature = POKE_SIGNATURE;
	a.name = name;
	a.physical_address = base;
	a.size = len;
	a.flags = B_ANY_ADDRESS;
	a.protection = B_READ_AREA;
	if (ioctl(sPoke, POKE_MAP_MEMORY, &a, sizeof(a)) < 0 || a.area < 0) {
		fprintf(stderr, "map 0x%llx+0x%zx: %s\n", (unsigned long long)base,
			len, strerror(errno));
		return NULL;
	}
	return (const volatile uint8*)a.address + (phys - base);
}

/* value read by dump_block(); aborts on a name missing from kRegs */
static uint32
v(const char* name)
{
	for (size_t i = 0; i < NREGS; i++)
		if (strcmp(kRegs[i].name, name) == 0)
			return sVal[i];
	fprintf(stderr, "no register %s\n", name);
	die("internal: register table");
	return 0;
}

static uint32
vp(const char* prefix, const char* suffix)
{
	char n[64];
	snprintf(n, sizeof(n), "%s%s", prefix, suffix);
	return v(n);
}

/* reads and prints every register whose name starts with one of prefixes */
static void
dump_block(const char* title, const char* const* prefixes)
{
	printf("\n[%s]\n", title);
	for (size_t i = 0; i < NREGS; i++)
		for (const char* const* p = prefixes; *p != NULL; p++)
			if (strncmp(kRegs[i].name, *p, strlen(*p)) == 0) {
				sVal[i] = *(const volatile uint32*)(sMmio + kRegs[i].off);
				printf("  %-42s [0x%05x] = 0x%08x\n", kRegs[i].name,
					kRegs[i].off, sVal[i]);
				break;
			}
}

static const char*
b(uint32 val, int bit)
{
	return val == ONES ? "?" : (val >> bit) & 1 ? "1" : "0";
}

static const char*
where(const struct p1a_gate* g, uint64 a, char* buf, size_t n)
{
	int64 o = p1a_vram_offset(g, a);
	if (a == 0)
		snprintf(buf, n, "unset");
	else if (o >= 0)
		snprintf(buf, n, "VRAM offset 0x%llx", (unsigned long long)o);
	else
		snprintf(buf, n, "outside the FB aperture");
	return buf;
}

/* ---- GC / CP / RLC / IMU / MES / SDMA ---- */
static void
gc_survey(void)
{
	static const char* const gc[] = { "GRBM_", "CP_STAT", "CP_BUSY",
		"CP_CPC", "CP_CPF", "CP_ME_", "CP_MEC", "CP_RB", "RLC_", "GFX_IMU_",
		NULL };
	dump_block("GC 11.0.1: GRBM / CP / RLC / IMU", gc);
	uint32 grbm = v("GRBM_STATUS"), me = v("CP_ME_CNTL");
	uint32 mec = v("CP_MEC_CNTL"), rs64 = v("CP_MEC_RS64_CNTL");
	uint32 rlc = v("RLC_CNTL"), rlcStat = v("RLC_STAT");
	uint32 boot = v("RLC_RLCS_BOOTLOAD_STATUS"), imu = v("GFX_IMU_CORE_CTRL");
	printf("  GRBM: GUI_ACTIVE=%s CP_BUSY=%s%s\n", b(grbm, 31), b(grbm, 29),
		grbm == 0 ? " (all zero: idle, or GC not clocked/powered)" : "");
	printf("  CP gfx: PFP_HALT=%s ME_HALT=%s PFP_PIPE0_RESET=%s"
		" ME_PIPE0_RESET=%s RB_ACTIVE=%s RB0_BUFSZ=%u\n", b(me, 26), b(me, 28),
		b(me, 18), b(me, 20), b(v("CP_RB_ACTIVE"), 0), v("CP_RB0_CNTL") & 0x3f);
	printf("  CP compute: MEC_CNTL.MEC_ME1_HALT=%s MEC_RS64_CNTL.MEC_HALT=%s\n",
		b(mec, 30), b(rs64, 30));
	printf("  RLC: RLC_ENABLE_F32=%s RLC_BUSY=%s BOOTLOAD_COMPLETE=%s\n",
		b(rlc, 0), b(rlcStat, 0), b(boot, 31));
	printf("  IMU: CORE_CTRL.CRESET=%s (1 = IMU core held in reset)\n",
		b(imu, 0));

	static const char* const mes[] = { "CP_MES_", NULL };
	dump_block("MES (GC CP_MES_*, pipe = current GRBM_GFX_CNTL selection)",
		mes);
	uint32 mc = v("CP_MES_CNTL");
	printf("  MES: MES_HALT=%s MES_PIPE0_ACTIVE=%s MES_PIPE0_RESET=%s\n",
		b(mc, 30), b(mc, 26), b(mc, 16));

	static const char* const sdma[] = { "SDMA0_", NULL };
	dump_block("SDMA0 6.0.1", sdma);
	uint32 f32 = v("SDMA0_F32_CNTL"), st = v("SDMA0_STATUS_REG");
	printf("  SDMA0: F32 HALT=%s STATUS.IDLE=%s QUEUE0 RB_ENABLE=%s RB_SIZE=%u"
		" QUEUE1 RB_ENABLE=%s QUEUE2 RB_ENABLE=%s\n", b(f32, 0), b(st, 0),
		b(v("SDMA0_QUEUE0_RB_CNTL"), 0), (v("SDMA0_QUEUE0_RB_CNTL") >> 1) & 0x1f,
		b(v("SDMA0_QUEUE1_RB_CNTL"), 0), b(v("SDMA0_QUEUE2_RB_CNTL"), 0));

	/*
	 * Is GC answering at all? Registers with a nonzero reset default
	 * (gc_11_0_0_default.h, line in the comment) that read 0 mean the block
	 * behind them is not clocked/powered (or held in reset), not "idle".
	 */
	/* .off holds the reset default here */
	static const struct reg kDefaults[] = {
		{ "CP_ME_CNTL", 0x15000000 },		/* :2779 */
		{ "CP_MEC_RS64_CNTL", 0x40000000 },	/* :3625 */
		{ "CP_MES_CNTL", 0x40000000 },		/* :3467 */
		{ "RLC_CNTL", 0x00000001 },		/* :4966 */
		{ "SDMA0_CNTL", 0x00002440 },		/* :33 */
		{ "SDMA0_F32_CNTL", 0x08084001 },	/* :5575 */
		{ "SDMA0_QUEUE0_RB_CNTL", 0x00040800 },	/* :108 */
		{ "GCVM_L2_CNTL", 0x00080602 },		/* :1254 */
		{ "GCVM_CONTEXT0_CNTL", 0x01fffe00 },	/* :1316 */
		{ "GCMC_VM_MX_L1_TLB_CNTL", 0x00000501 },	/* :1312 */
		{ "GFX_IMU_CORE_CTRL", 0x00000009 },	/* :4882 */
		{ "GFX_IMU_GFX_RESET_CTRL", 0x00000010 },	/* :4888 */
	};
	printf("  reset-default check (value / default):\n");
	for (size_t i = 0; i < sizeof(kDefaults) / sizeof(kDefaults[0]); i++) {
		uint32 val = v(kDefaults[i].name);
		printf("    %-24s 0x%08x / 0x%08x  %s\n", kDefaults[i].name, val,
			kDefaults[i].off, val == kDefaults[i].off ? "= reset default"
				: val == 0 ? "reads 0: NOT RESPONDING (or programmed to 0)"
				: "differs (programmed)");
	}
}

/* ---- GFXHUB / MMHUB ---- */
static void
hub_survey(const char* title, const char* mc, const char* vm,
	const struct p1a_gate* g)
{
	const char* const pre[] = { mc, vm, NULL };
	dump_block(title, pre);
	char w[48];
	uint32 base = vp(mc, "FB_LOCATION_BASE"), top = vp(mc, "FB_LOCATION_TOP");
	uint32 agpBot = vp(mc, "AGP_BOT"), agpTop = vp(mc, "AGP_TOP");
	uint32 l1 = vp(mc, "MX_L1_TLB_CNTL"), l2 = vp(vm, "L2_CNTL");
	uint32 ctx = vp(vm, "CONTEXT0_CNTL");
	printf("  FB aperture MC 0x%llx-0x%llx -> FB_OFFSET 0x%llx\n",
		(unsigned long long)HI24(base),
		(unsigned long long)(HI24(top) | 0xffffff),
		(unsigned long long)HI24(vp(mc, "FB_OFFSET")));
	printf("  AGP MC 0x%llx-0x%llx base 0x%llx%s\n",
		(unsigned long long)HI24(agpBot),
		(unsigned long long)(HI24(agpTop) | 0xffffff),
		(unsigned long long)HI24(vp(mc, "AGP_BASE")),
		(agpBot & 0xffffff) > (agpTop & 0xffffff) ? " (BOT > TOP: disabled)"
			: "");
	printf("  system aperture 0x%llx-0x%llx, default page 0x%llx\n",
		(unsigned long long)((uint64)(vp(mc, "SYSTEM_APERTURE_LOW_ADDR")
			& 0x3fffffff) << 18),
		(unsigned long long)((uint64)(vp(mc, "SYSTEM_APERTURE_HIGH_ADDR")
			& 0x3fffffff) << 18),
		(unsigned long long)(((uint64)vp(mc, "SYSTEM_APERTURE_DEFAULT_ADDR_MSB")
			<< 32 | vp(mc, "SYSTEM_APERTURE_DEFAULT_ADDR_LSB")) << 12));
	printf("  L1 TLB: ENABLE_L1_TLB=%s SYSTEM_ACCESS_MODE=%u"
		" ADVANCED_DRIVER_MODEL=%s; L2: ENABLE_L2_CACHE=%s\n", b(l1, 0),
		(l1 >> 3) & 3, b(l1, 6), b(l2, 0));
	uint64 pt = (uint64)vp(vm, "CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32") << 32
		| vp(vm, "CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32");
	uint64 start = ((uint64)vp(vm, "CONTEXT0_PAGE_TABLE_START_ADDR_HI32") << 32
		| vp(vm, "CONTEXT0_PAGE_TABLE_START_ADDR_LO32")) << 12;
	uint64 end = ((uint64)vp(vm, "CONTEXT0_PAGE_TABLE_END_ADDR_HI32") << 32
		| vp(vm, "CONTEXT0_PAGE_TABLE_END_ADDR_LO32")) << 12;
	printf("  VM context0 (GART): ENABLE_CONTEXT=%s PAGE_TABLE_DEPTH=%u,"
		" range 0x%llx-0x%llx, PDE 0x%llx (%s)\n", b(ctx, 0), (ctx >> 1) & 3,
		(unsigned long long)start, (unsigned long long)(end | 0xfff),
		(unsigned long long)pt,
		where(g, pt & 0x0000fffffffff000ull, w, sizeof(w)));
	uint32 fault = vp(vm, "L2_PROTECTION_FAULT_STATUS");
	printf("  L2 protection fault status 0x%08x%s\n", fault,
		fault == 0 ? " (no fault recorded)" : "");
}

/* ---- IH ---- */
static void
ih_survey(const struct p1a_gate* g)
{
	static const char* const ih[] = { "IH_", NULL };
	dump_block("IH 6.0.1 (OSSSYS)", ih);
	char w[48];
	uint32 cntl = v("IH_RB_CNTL"), wptr = v("IH_RB_WPTR");
	uint64 base = (uint64)(v("IH_RB_BASE_HI") & 0xff) << 40
		| (uint64)v("IH_RB_BASE") << 8;
	printf("  ring0: RB_ENABLE=%s RB_SIZE=%u (%u bytes) WPTR_WRITEBACK=%s"
		" WPTR_OVERFLOW_ENABLE=%s ENABLE_INTR=%s\n", b(cntl, 0),
		(cntl >> 1) & 0x1f, cntl == ONES ? 0 : 4u << ((cntl >> 1) & 0x1f),
		b(cntl, 8), b(cntl, 16), b(cntl, 17));
	printf("  ring0: base 0x%llx (%s), rptr 0x%x, wptr 0x%x, overflow %s,"
		" wptr writeback addr 0x%llx\n", (unsigned long long)base,
		where(g, base, w, sizeof(w)), v("IH_RB_RPTR"), wptr & ~1u,
		b(wptr, 0), (unsigned long long)((uint64)(v("IH_RB_WPTR_ADDR_HI")
			& 0xffff) << 32 | v("IH_RB_WPTR_ADDR_LO")));
	printf("  ring1: RB_ENABLE=%s\n", b(v("IH_RB_CNTL_RING1"), 0));
}

/* ---- PCI MSI / MSI-X ---- */
static uint32
cfg(const pci_info* pi, uint8 off, uint8 size)
{
	pci_io_args a = { POKE_SIGNATURE, pi->bus, pi->device, pi->function, size,
		off, 0 };
	if (ioctl(sPoke, POKE_PCI_READ_CONFIG, &a, sizeof(a)) != 0) {
		printf("  config read 0x%02x failed: %s\n", off, strerror(errno));
		return ONES;
	}
	return a.value;
}

static void
pci_survey(const pci_info* pi)
{
	printf("\n[PCI %d:%d:%d config]\n", pi->bus, pi->device, pi->function);
	uint32 cmd = cfg(pi, 0x04, 2), status = cfg(pi, 0x06, 2);
	printf("  COMMAND 0x%04x (MEM=%s BUSMASTER=%s INTX_DISABLE=%s)"
		" STATUS 0x%04x (CAP_LIST=%s)\n", cmd, b(cmd, 1), b(cmd, 2), b(cmd, 10),
		status, b(status, 4));
	printf("  INTERRUPT_LINE %u INTERRUPT_PIN %u (Haiku pci_info irq %u)\n",
		cfg(pi, 0x3c, 1), cfg(pi, 0x3d, 1), pi->u.h0.interrupt_line);
	if (status == ONES || !(status & 0x10))
		return;
	int msi = 0, msix = 0;
	uint8 p = cfg(pi, 0x34, 1) & 0xfc;
	for (int n = 0; p != 0 && n < 48; n++) {
		uint32 hdr = cfg(pi, p, 2);
		uint8 id = hdr & 0xff;
		printf("  cap 0x%02x at 0x%02x\n", id, p);
		if (id == 0x05) {
			msi = 1;
			uint32 c = cfg(pi, p + 2, 2);
			int is64 = (c >> 7) & 1;
			printf("    MSI: control 0x%04x ENABLE=%u multi-msg capable %u"
				" (=%u vectors) enabled %u (=%u) 64-bit=%u per-vector-mask=%u\n",
				c, c & 1, (c >> 1) & 7, 1u << ((c >> 1) & 7), (c >> 4) & 7,
				1u << ((c >> 4) & 7), is64, (c >> 8) & 1);
			printf("    MSI: address 0x%08x_%08x data 0x%04x\n",
				is64 ? cfg(pi, p + 8, 4) : 0, cfg(pi, p + 4, 4),
				cfg(pi, p + (is64 ? 0x0c : 0x08), 2));
		} else if (id == 0x11) {
			msix = 1;
			uint32 c = cfg(pi, p + 2, 2), t = cfg(pi, p + 4, 4),
				pba = cfg(pi, p + 8, 4);
			printf("    MSI-X: control 0x%04x ENABLE=%u FUNCTION_MASK=%u table"
				" size %u; table BAR%u+0x%x, PBA BAR%u+0x%x\n", c, (c >> 15) & 1,
				(c >> 14) & 1, (c & 0x7ff) + 1, t & 7, t & ~7u, pba & 7,
				pba & ~7u);
		}
		p = (hdr >> 8) & 0xfc;
	}
	printf("  => MSI capability %s, MSI-X capability %s\n",
		msi ? "present" : "ABSENT", msix ? "present" : "ABSENT");
}

/* ---- ACPI (RSDP from the syslog, as dcn_survey does) ---- */
static const volatile uint8*
acpi_table(const char* sig, uint64* physOut, uint32* lenOut)
{
	FILE* f = fopen("/var/log/syslog", "r");
	char line[256];
	unsigned long long rsdp = 0;
	while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
		const char* s = strstr(line, "found rsdp at 0x");
		if (s != NULL)
			rsdp = strtoull(s + 14, NULL, 16);
	}
	if (f != NULL)
		fclose(f);
	if (rsdp == 0) {
		printf("  RSDP address not found in /var/log/syslog\n");
		return NULL;
	}
	const volatile uint8* r = map_ro(rsdp, 36, "gfx_survey rsdp");
	if (r == NULL || memcmp((const void*)r, "RSD PTR ", 8) != 0 || r[15] < 2) {
		printf("  RSDP at 0x%llx (from syslog) invalid or ACPI 1.0\n", rsdp);
		return NULL;
	}
	uint64 xsdt = *(const volatile uint64*)(r + 24);
	const volatile uint8* x = map_ro(xsdt, 36, "gfx_survey xsdt hdr");
	uint32 xlen = x != NULL ? *(const volatile uint32*)(x + 4) : 0;
	if (x == NULL || memcmp((const void*)x, "XSDT", 4) != 0 || xlen < 36) {
		printf("  XSDT at 0x%llx invalid\n", (unsigned long long)xsdt);
		return NULL;
	}
	x = map_ro(xsdt, xlen, "gfx_survey xsdt");
	printf("  RSDP 0x%llx (syslog) -> XSDT 0x%llx, %u entries\n", rsdp,
		(unsigned long long)xsdt, (xlen - 36) / 8);
	for (uint32 o = 36; x != NULL && o + 8 <= xlen; o += 8) {
		uint64 t = *(const volatile uint64*)(x + o);
		const volatile uint8* h = map_ro(t, 36, "gfx_survey acpi hdr");
		if (h == NULL || memcmp((const void*)h, sig, 4) != 0)
			continue;
		uint32 len = *(const volatile uint32*)(h + 4);
		const volatile uint8* tab = map_ro(t, len, "gfx_survey acpi table");
		uint8 sum = 0;
		for (uint32 i = 0; tab != NULL && i < len; i++)
			sum += tab[i];
		printf("  %s at phys 0x%llx length 0x%x revision %u checksum %s\n", sig,
			(unsigned long long)t, len, h[8], sum == 0 ? "ok" : "BAD");
		*physOut = t;
		*lenOut = len;
		return tab;
	}
	printf("  no %s entry in the XSDT\n", sig);
	return NULL;
}

/* ---- AMD-Vi ---- */
#define U32(p, o)	(*(const volatile uint32*)((p) + (o)))
#define U64(p, o)	((uint64)U32(p, (o) + 4) << 32 | U32(p, o))
#define B64(x, n)	((unsigned)((x) >> (n)) & 1)

/* returns 1 if DMA from the GPU is remapped by this IOMMU */
static int
iommu_unit(uint64 base, uint16 gpuId)
{
	printf("  IOMMU MMIO 0x%llx:\n", (unsigned long long)base);
	const volatile uint8* m = map_ro(base, 0x4000, "gfx_survey iommu");
	if (m == NULL) {
		printf("    cannot map: control register UNREAD\n");
		return -1;
	}
	uint64 dtb = U64(m, 0x0000), ctl = U64(m, 0x0018), efr = U64(m, 0x0030);
	uint64 st = U64(m, 0x2020);
	printf("    DEV_TABLE_BASE 0x%016llx CONTROL 0x%016llx EXT_FEATURES"
		" 0x%016llx STATUS 0x%016llx\n", (unsigned long long)dtb,
		(unsigned long long)ctl, (unsigned long long)efr,
		(unsigned long long)st);
	if (ctl == ~0ull) {
		printf("    CONTROL reads all-ones: UNKNOWN\n");
		return -1;
	}
	printf("    IommuEn=%u EventLogEn=%u CmdBufEn=%u GTEn=%u GAEn=%u;"
		" status EventLogRun=%u\n", B64(ctl, 0), B64(ctl, 2), B64(ctl, 12),
		B64(ctl, 16), B64(ctl, 17), B64(st, 3));
	uint64 dt = dtb & 0x000ffffffffff000ull;
	uint32 entries = (uint32)(((dtb & 0x1ff) + 1) * 4096 / 32);
	printf("    device table at phys 0x%llx, %u entries\n",
		(unsigned long long)dt, entries);
	if (!(ctl & 1)) {
		printf("    IommuEn=0: the IOMMU is off, DMA passes untranslated\n");
		return 0;
	}
	if (dt == 0 || gpuId >= entries) {
		printf("    no device table entry for the GPU (devid 0x%04x)\n", gpuId);
		return 0;
	}
	const volatile uint8* e = map_ro(dt + gpuId * 32ull, 32, "gfx_survey dte");
	if (e == NULL) {
		printf("    device table entry UNREAD\n");
		return -1;
	}
	uint64 d0 = U64(e, 0), d1 = U64(e, 8), d2 = U64(e, 16), d3 = U64(e, 24);
	unsigned mode = (unsigned)((d0 >> 9) & 7);
	printf("    DTE[0x%04x] = %016llx %016llx %016llx %016llx\n", gpuId,
		(unsigned long long)d0, (unsigned long long)d1, (unsigned long long)d2,
		(unsigned long long)d3);
	printf("    V=%u TV=%u Mode=%u PT root 0x%llx IR=%u IW=%u\n", B64(d0, 0),
		B64(d0, 1), mode, (unsigned long long)(d0 & 0x000ffffffffff000ull),
		B64(d0, 61), B64(d0, 62));
	if (!(d0 & 1)) {
		printf("    V=0: entry invalid, DMA passes untranslated\n");
		return 0;
	}
	if (!(d0 & 2) || mode == 0) {
		printf("    TV=%u Mode=%u: no address translation for the GPU\n",
			B64(d0, 1), mode);
		return 0;
	}
	printf("    TV=1 Mode=%u: GPU DMA IS TRANSLATED\n", mode);
	return 1;
}

static void
iommu_survey(const pci_info* pi)
{
	printf("\n[AMD-Vi IOMMU]\n");
	uint16 gpuId = (uint16)(pi->bus << 8 | pi->device << 3 | pi->function);
	uint64 phys;
	uint32 len;
	const volatile uint8* t = acpi_table("IVRS", &phys, &len);
	if (t == NULL || len < 48) {
		printf("  => verdict: no usable IVRS, IOMMU state UNKNOWN\n");
		return;
	}
	uint32 ivinfo = U32(t, 36);
	printf("  IVinfo 0x%08x (EFRSup=%u DMA_remap_support=%u PASize=%u"
		" VASize=%u)\n", ivinfo, ivinfo & 1, (ivinfo >> 1) & 1,
		(ivinfo >> 8) & 0x7f, (ivinfo >> 15) & 0x7f);
	uint64 bases[8];
	int nBases = 0, remapped = 0, unknown = 0;
	for (uint32 o = 48; o + 4 <= len;) {
		uint8 type = t[o];
		uint16 blen = *(const volatile uint16*)(t + o + 2);
		if (blen < 4 || o + blen > len) {
			printf("  block at +0x%x: bad length %u, stopping\n", o, blen);
			break;
		}
		if ((type == 0x10 || type == 0x11 || type == 0x40) && blen >= 24) {
			uint64 base = U64(t, o + 8);
			uint16 dev = *(const volatile uint16*)(t + o + 4);
			printf("  IVHD type 0x%02x flags 0x%02x length %u IOMMU devid"
				" %02x:%02x.%u cap 0x%02x base 0x%llx segment %u\n", type,
				t[o + 1], blen, dev >> 8, (dev >> 3) & 0x1f, dev & 7,
				*(const volatile uint16*)(t + o + 6), (unsigned long long)base,
				*(const volatile uint16*)(t + o + 16));
			int seen = 0;
			for (int i = 0; i < nBases; i++)
				seen |= bases[i] == base;
			if (!seen && nBases < 8)
				bases[nBases++] = base;
		} else
			printf("  block type 0x%02x length %u at +0x%x\n", type, blen, o);
		o += blen;
	}
	printf("  GPU devid 0x%04x (%d:%d:%d)\n", gpuId, pi->bus, pi->device,
		pi->function);
	for (int i = 0; i < nBases; i++) {
		int r = iommu_unit(bases[i], gpuId);
		remapped |= r == 1;
		unknown |= r < 0;
	}
	printf("  => verdict: %s\n", nBases == 0 ? "IVRS lists no IOMMU"
		: remapped ? "DMA REMAPPING ACTIVE for the GPU"
		: unknown ? "UNKNOWN (a read failed, see above)"
		: "DMA remapping NOT active for the GPU (bus address = physical)");
}

int
main(int argc, char** argv)
{
	/* -r OFF...: only those BAR5 registers (byte offsets), one "0xOFF 0xVALUE" line each (the
	 * read-back of the 3D step 7 hostile-IB suite) */
	int regs = argc > 2 && strcmp(argv[1], "-r") == 0;
	if (argc > 1 && !regs)
		die("usage: gfx_survey [-r byte-offset...]");
	setvbuf(stdout, NULL, _IOLBF, 0);	/* keep output if a read hangs */
	sPoke = open(POKE_DEVICE_FULLNAME, O_RDONLY);
	if (sPoke < 0)
		die("cannot open " POKE_DEVICE_FULLNAME);

	pci_info pi;
	int found = 0;
	for (uint8 idx = 0; idx < 255; idx++) {
		pci_info_args a = { POKE_SIGNATURE, idx, &pi, B_ERROR };
		if (ioctl(sPoke, POKE_GET_NTH_PCI_INFO, &a, sizeof(a)) != 0
			|| a.status != B_OK)
			break;
		if (pi.vendor_id == 0x1002 && pi.class_base == 0x03) {
			found = 1;
			break;
		}
	}
	if (!found)
		die("no AMD display controller found");
	printf("GPU %04x:%04x rev %02x at %d:%d:%d\n", pi.vendor_id, pi.device_id,
		pi.revision, pi.bus, pi.device, pi.function);
	if (pi.device_id != 0x15bf && pi.device_id != 0x1900)
		die("not a Phoenix (1002:15bf / 1002:1900); offsets are GC 11.0.1 only");
	if (regs) {
		phys_addr_t b5 = pi.u.h0.base_registers[5] & ~0xfu;
		uint32 n5 = pi.u.h0.base_register_sizes[5];
		const volatile uint8* m = map_ro(b5, n5, "gfx_survey mmio");
		if (m == NULL)
			die("cannot map BAR5");
		for (int i = 2; i < argc; i++) {
			uint32 off = (uint32)strtoul(argv[i], NULL, 0);
			if (off % 4 != 0 || off + 4 > n5)
				die("register offset not dword aligned or outside BAR5");
			printf("0x%05x 0x%08x\n", off, *(const volatile uint32*)(m + off));
		}
		return 0;
	}

	phys_addr_t bar5 = pi.u.h0.base_registers[5] & ~0xfu;
	uint32 bar5Size = pi.u.h0.base_register_sizes[5];
	printf("BAR5 MMIO 0x%llx size 0x%x\n", (unsigned long long)bar5, bar5Size);
	for (size_t i = 0; i < NREGS; i++)
		if (kRegs[i].off + 4 > bar5Size)
			die("BAR5 too small for the register table");
	sMmio = map_ro(bar5, bar5Size, "gfx_survey mmio");
	if (sMmio == NULL)
		die("cannot map BAR5");

	pci_survey(&pi);

	/* MMHUB FB aperture (offsets from p1a_gate.h) translates MC addresses */
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	g.fbStart = HI24(*(const volatile uint32*)(sMmio + MMMC_VM_FB_LOCATION_BASE));
	g.fbEnd = HI24(*(const volatile uint32*)(sMmio + MMMC_VM_FB_LOCATION_TOP))
		| 0xffffff;
	g.fbOffset = HI24(*(const volatile uint32*)(sMmio + MMMC_VM_FB_OFFSET));
	g.vramSize = g.fbEnd - g.fbStart + 1;
	hub_survey("MMHUB 3.0.1 (GMC)", "MMMC_VM_", "MMVM_", &g);
	hub_survey("GFXHUB (GC 11.0.1 GCMC/GCVM)", "GCMC_VM_", "GCVM_", &g);

	gc_survey();
	char w[48];
	uint64 rb0 = (uint64)(v("CP_RB0_BASE_HI") & 0xffff) << 40
		| (uint64)v("CP_RB0_BASE") << 8;
	uint64 sq0 = (uint64)v("SDMA0_QUEUE0_RB_BASE_HI") << 40
		| (uint64)v("SDMA0_QUEUE0_RB_BASE") << 8;
	printf("  rings: CP_RB0 base 0x%llx (%s)", (unsigned long long)rb0,
		where(&g, rb0, w, sizeof(w)));
	printf(", SDMA0 queue0 base 0x%llx (%s)\n", (unsigned long long)sq0,
		where(&g, sq0, w, sizeof(w)));

	ih_survey(&g);

	static const char* const hdp[] = { "HDP_", NULL };
	dump_block("HDP 5.2.1", hdp);

	iommu_survey(&pi);
	return 0;
}
