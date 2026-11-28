/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * radeon_dcn_p1b: P1b.2 DMUB load through the PSP for the Radeon 780M
 * (DCN 3.1.4, PSP/MP0 13.0.4). Hand-written reproduction of Linux's default
 * (PSP) path: amdgpu_device_fw_loading -> psp_hw_init -> psp_load_fw (ring
 * create, LOAD_TOC, SETUP_TMR, LOAD_IP_FW DMUB), then dm_dmub_hw_init ->
 * dmub_srv_hw_init with load_inst_const = false. P1b.1 showed the host cannot
 * write DMCUB_SEC_CNTL / REGION3_CW0 / CW1 on this part, so the direct
 * (backdoor) load is gone.
 *
 * - Loading is read-only: maps BAR5 and 4 MiB of the carve-out's
 *   system-physical alias ((MMHUB FB_OFFSET << 24) + VRAM 64 MiB, where our
 *   buffers live; never BAR0), reads and parses the dmcub and PSP TOC
 *   firmware, copies the VBIOS out of the ACPI VFCT table, checks the PSP
 *   (sOS alive, ring ready, no ring registered), runs the P1a gate (scanout
 *   on HUBP0 at VRAM 0 == Haiku's frame buffer) and checks that our buffers
 *   and the TMR are clear of every enabled DMCUB window.
 *   Publishes /dev/misc/radeon_dcn_p1b.
 * - write() of "load" (once; no retry): re-runs the checks, then S1 PSP
 *   (ring, TOC, TMR, LOAD_IP_FW DMUB), S2 dm_dmub_hw_init (stop the running
 *   DMCUB, copy VBIOS, data windows, mailbox, boot options, release), S3
 *   auto-load wait (warning only, as Linux), S4/S5 DMUB_CMD__NULL and
 *   DMUB_CMD__QUERY_FEATURE_CAPS through INBOX1 (the real gate). On any
 *   failure it stops, holds the DMCUB in reset if it was touched, and
 *   destroys the PSP ring if it was created. Unload also destroys the ring.
 * - Register writes: only DMCUB_* (DMU segment, bytes 0x0d938-0x0db00),
 *   MMHUBBUB_SOFT_RESET and MP0_SMN_C2PMSG_64/67/69/70/71, exactly the ones
 *   Linux's sequence writes; each is read back (see wr()). Memory writes:
 *   only our carve-out, through the FB_OFFSET alias mapped uncached, as Linux
 *   uses the carve-out directly on an APU (gmc_v11_0.c:704-707,
 *   amdgpu_ttm.c:2184). The TMR (VRAM 128 MiB) is handed to the PSP and never
 *   mapped by us.
 * - read() returns the report. Every step is also sent to the syslog with a
 *   step tag (S0..S6).
 *
 * Citations (Linux 7.4-rc3 65e4fd94, drivers/gpu/drm/amd/):
 *   D31 = display/dmub/src/dmub_dcn31.c      SRV = display/dmub/src/dmub_srv.c
 *   ADM = display/amdgpu_dm/amdgpu_dm_dmub.c CMD = display/dmub/inc/dmub_cmd.h
 *   SH  = display/dmub/dmub_srv.h            OFF/MSK = include/asic_reg/dcn/
 *                                            dcn_3_1_4_offset.h / _sh_mask.h
 *   DCS = display/dc/dc_dmub_srv.c           UC  = amdgpu/amdgpu_ucode.{h,c}
 *   BIO = amdgpu/amdgpu_bios.c               AB  = include/atombios.h
 *   PSP = amdgpu/amdgpu_psp.c                P4  = amdgpu/psp_v13_0_4.c
 *   PH  = amdgpu/amdgpu_psp.h                GIF = amdgpu/psp_gfx_if.h
 *   DEV = amdgpu/amdgpu_device.c
 *
 * MP0 (seg1 0x16000) C2PMSG_n byte offset = (0x16000 + 0x40 + n) * 4
 * (mp_13_0_4_offset.h): C2PMSG_64 0x80 (:95) 0x58200, _67 0x83 (:101) 0x5820c,
 * _69 0x85 (:105) 0x58214, _70 0x86 (:107) 0x58218, _71 0x87 (:109) 0x5821c,
 * _81 0x91 (:129) 0x58244.
 *
 * Register byte offset = (DMU seg2 0x34c0 + dword) * 4 (dmub_dcn314.c:33-39,
 * equal to this box's IP discovery):
 *   CC_DC_PIPE_DIS 0xca (OFF:1784) 0x0d628
 *   DMCUB_REGION5_OFFSET/_HIGH 0x198/0x199 (OFF:2116/2118) 0x0d960/0x0d964
 *   DMCUB_REGION5_TOP_ADDRESS 0x1a2 (OFF:2136) 0x0d988
 *   DMCUB_REGION3_CWw_BASE/TOP/OFFSET(_HIGH): see include/p1a_gate.h
 *   DMCUB_INST_FETCH_FAULT_ADDR/DATA_WRITE_FAULT_ADDR 0x1cc/0x1cd 0x0da30/34
 *   DMCUB_SEC_CNTL 0x1ce (OFF:2224) 0x0da38
 *   DMCUB_INBOX1_BASE/SIZE/WPTR/RPTR 0x1d4-0x1d7 (OFF:2236-2242) 0x0da50-5c
 *   DMCUB_OUTBOX0_BASE/SIZE/WPTR/RPTR 0x1d8-0x1db (OFF:2244-2250) 0x0da60-6c
 *   DMCUB_OUTBOX1_BASE/SIZE/WPTR/RPTR 0x1dc-0x1df (OFF:2252-2258) 0x0da70-7c
 *   DMCUB_SCRATCH0..15 0x1e3-0x1f2 (OFF:2266-2296) 0x0da8c + 4n
 *   DMCUB_CNTL 0x1f6 (OFF:2298) 0x0dad8; DMCUB_GPINT_DATAIN1 0x1f8 (OFF:2302)
 *   0x0dae0; DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR 0x0dae8; DMCUB_TIMER_CURRENT
 *   0x0daf4; DMCUB_CNTL2 0x200 (OFF:2316) 0x0db00
 *   MMHUBBUB_SOFT_RESET 0x342 (OFF:2460) 0x0e008
 * Fields (MSK): CC_DC_PIPE_DIS.DC_DMCUB_ENABLE bit 16 (:10305); REGION5/CW
 * TOP_ADDRESS 28:0 + ENABLE bit 31 (:14129-14171); SEC_CNTL MEM_UNIT_ID 13:8,
 * SEC_RESET bit 16, SEC_RESET_STATUS bit 21 (:14433-14444); DMCUB_CNTL ENABLE
 * bit 16, TRACEPORT_EN bit 19, PWAIT_MODE_STATUS bit 20 (:14560-14569);
 * DMCUB_CNTL2 SOFT_RESET bit 0 (:14600); MMHUBBUB_SOFT_RESET.DMUIF_SOFT_RESET
 * bit 8 (:15034-15038).
 *
 * The constants, register offsets, field layouts, structure layouts and the
 * programming sequence above and below are derived from AMD sources that
 * carry this notice:
 *
 *   Copyright 2019-2022 Advanced Micro Devices, Inc.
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

#include <ACPI.h>
#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>

#include <boot_item.h>
#include <frame_buffer_console.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../include/p1a_gate.h"

#define DRIVER_NAME	"radeon_dcn_p1b"
#define DEVICE_NAME	"misc/" DRIVER_NAME
#define REPORT_SIZE	65536
#define FW_DIR		"/boot/system/non-packaged/data/firmware/amdgpu/"
#define FW_PATH		FW_DIR "dcn_3_1_4_dmcub.bin"
#define TOC_PATH	FW_DIR "psp_13_0_4_toc.bin"	/* psp_init_toc_microcode, PSP:4484-4485 */
#define FW_MAX_SIZE	(4u << 20)
#define CARVE_OFFSET	(64ull << 20)	/* VRAM offset of our DMUB buffers */
#define CARVE_MAP	(4ull << 20)	/* carve-out alias mapped there */
/*
 * PSP buffers in the same mapping (bo offsets from CARVE_OFFSET). Linux puts
 * fw_pri and the ucode fw_buf in GTT unless debug_use_vram_fw_buf (PSP:688-692,
 * amdgpu_ucode.c:1188-1195); we have no GART, so VRAM, as that option does.
 */
#define PSP_FW_PRI_OFF	0x200000	/* PSP_1_MEG size, PSP_1_MEG align (PSP:688) */
#define PSP_RING_OFF	0x300000	/* 0x1000, PAGE_SIZE align (PSP:82-88) */
#define PSP_FENCE_OFF	0x301000	/* PSP_FENCE_BUFFER_SIZE, PAGE align (PSP:697) */
#define PSP_CMD_OFF	0x302000	/* PSP_CMD_BUFFER_SIZE, PAGE align (PSP:706) */
#define PSP_FWBUF_OFF	0x303000	/* fw_buf, PAGE align (amdgpu_ucode.c:1190) */
#define TMR_OFFSET	(128ull << 20)	/* VRAM offset of the TMR; PSP_TMR_ALIGNMENT 1 MiB (PH:41) */
#define TMR_MAX		(64u << 20)	/* sanity bound for LOAD_TOC's tmr_size */

/* registers (byte offsets into BAR5, see the table above) */
#define CC_DC_PIPE_DIS			0x0d628
#define DMCUB_REGION5_OFFSET		0x0d960
#define DMCUB_REGION5_OFFSET_HIGH	0x0d964
#define DMCUB_REGION5_TOP_ADDRESS	0x0d988
#define DMCUB_INST_FETCH_FAULT_ADDR	0x0da30
#define DMCUB_DATA_WRITE_FAULT_ADDR	0x0da34
#define DMCUB_SEC_CNTL			0x0da38
#define DMCUB_INBOX1_BASE_ADDRESS	0x0da50
#define DMCUB_INBOX1_SIZE		0x0da54
#define DMCUB_INBOX1_WPTR		0x0da58
#define DMCUB_INBOX1_RPTR		0x0da5c
#define DMCUB_OUTBOX0_BASE_ADDRESS	0x0da60
#define DMCUB_OUTBOX0_SIZE		0x0da64
#define DMCUB_OUTBOX0_WPTR		0x0da68
#define DMCUB_OUTBOX0_RPTR		0x0da6c
#define DMCUB_OUTBOX1_BASE_ADDRESS	0x0da70
#define DMCUB_OUTBOX1_SIZE		0x0da74
#define DMCUB_OUTBOX1_WPTR		0x0da78
#define DMCUB_OUTBOX1_RPTR		0x0da7c
#define DMCUB_SCRATCH(n)		(0x0da8c + (n) * 4)
#define DMCUB_CNTL			0x0dad8
#define DMCUB_GPINT_DATAIN1		0x0dae0
#define DMCUB_UNDEFINED_ADDRESS_FAULT	0x0dae8
#define DMCUB_TIMER_CURRENT		0x0daf4
#define DMCUB_CNTL2			0x0db00
#define MMHUBBUB_SOFT_RESET		0x0e008
#define MP0_C2PMSG_64			0x58200
#define MP0_C2PMSG_67			0x5820c
#define MP0_C2PMSG_69			0x58214
#define MP0_C2PMSG_70			0x58218
#define MP0_C2PMSG_71			0x5821c
#define MP0_C2PMSG_81			0x58244
#define DMCUB_FIRST			0x0d938	/* DMCUB_REGION0_OFFSET */

/* fields */
#define DC_DMCUB_ENABLE		(1u << 16)
#define CNTL_ENABLE		(1u << 16)
#define CNTL_TRACEPORT_EN	(1u << 19)
#define CNTL_PWAIT_MODE_STATUS	(1u << 20)
#define CNTL2_SOFT_RESET	1u
#define DMUIF_SOFT_RESET	(1u << 8)
#define WIN_TOP_MASK		0x1fffffffu
#define WIN_ENABLE		(1u << 31)

/* firmware image (UC, SH, CMD) */
#define PSP_HEADER_BYTES	0x100		/* SH:77 */
#define PSP_FOOTER_BYTES	0x100		/* SH:78 */
#define FW_META_MAGIC		0x444d5542	/* CMD:1008 */
#define FW_META_OFFSET		0x24		/* CMD:1011, legacy (bss) meta */
#define FW_META_SIZE		64		/* union dmub_fw_meta, CMD:1058-1061 */

/* regions (SRV:53-89, CMD) */
#define STACK_SIZE		(128 * 1024)	/* SRV:57 */
#define CONTEXT_SIZE		(512 * 1024)	/* SRV:60 */
#define RB_CMD_SIZE		64		/* CMD:1867 */
#define RB_SIZE			(RB_CMD_SIZE * 128)	/* CMD:1873-1877 */
#define MAILBOX_SIZE		(2 * RB_SIZE)	/* SRV:63 */
#define FW_STATE_SIZE		(64 * 1024)	/* SRV:66, if no meta */
#define TRACE_BUFFER_SIZE	(64 * 1024)	/* SH:75, if no meta */
#define SCRATCH_MEM_SIZE	1024		/* SRV:69 */
/*
 * sizeof(struct dmub_fams2_config_v2) (SRV:72) and sizeof(struct
 * dmub_cursor_offload_v1) (SRV:727, CMD:996-998), measured with gcc 13
 * x86_64 against CMD; DMUB_FW_HEADER_SHARED_STATE_SIZE = (5 + 1) * 256
 * (CMD:1288-1295, 1403-1418). dcn31 never programs these windows.
 */
#define IB_MEM_SIZE		3148
#define CURSOR_OFFLOAD_SIZE	14232
#define SHARED_STATE_SIZE	1536
#define LSDMA_RB_SIZE		(64 * 1024)	/* SRV:75 */
#define CW3_BASE		0x63000000u	/* SRV:81-86 */
#define CW4_BASE		0x64000000u
#define CW5_BASE		0x65000000u
#define CW6_BASE		0x66000000u
#define REGION5_BASE		0xa0000000u	/* SRV:88 */
#define TRACE_ENTRY_OFFSET	16		/* CMD:163 */
#define FW_STATE_OFFSET		0x300		/* CMD:279 */

/* commands and status (CMD) */
#define GPINT_STOP_FW		0x10020000u	/* status 1, cmd 2 (CMD:1499-1505, 1528) */
#define GPINT_STATUS_MASK	0xf0000000u
#define STOP_FW_RESPONSE	0xdeaddeadu	/* CMD:1494 */
#define BOOT_DAL_FW		(1u << 0)	/* CMD:1101-1112 */
#define BOOT_MAILBOX_RDY	(1u << 1)
#define BOOT_SKIP_PANEL_SEQ	(1u << 5)	/* CMD:1229 */
#define CMD_NULL		0		/* CMD:1905 */
#define CMD_QUERY_FEATURE_CAPS	6		/* CMD:1913 */
#define FEATURE_CAPS_SIZE	14		/* struct dmub_feature_caps, CMD:833-846 */

#define RESET_WAIT_US		100000		/* D31:86 */
#define AUTOLOAD_WAIT_US	1000000		/* Linux: 100000 (ADM:305) */
#define CMD_WAIT_US		500000		/* DMUB_CMD_DEFAULT_MAX_WAIT_US, dc_dmub_srv.h:32 */

/* PSP (PH, GIF) */
#define PSP_1_MEG		0x100000	/* PH:39 */
#define PSP_RING_SIZE		0x1000		/* PSP:82 */
#define PSP_FENCE_SIZE		0x1000		/* PH:37 */
#define PSP_CMD_SIZE		0x1000		/* PH:38 */
#define PSP_RB_FRAME_SIZE	64		/* struct psp_gfx_rb_frame, GIF:664-679 */
#define MBOX_RESP_FLAG		0x80000000u	/* GFX_FLAG_RESPONSE, GIF:91; PH:57-65 */
#define MBOX_RESP_MASK		0x8000ffffu	/* GFX_CMD_RESPONSE_MASK | GFX_CMD_STATUS_MASK, GIF:29-32 */
#define PSP_RING_TYPE_KM	2		/* PH:118 */
#define CTRL_DESTROY_RINGS	0x00030000u	/* GFX_CTRL_CMD_ID_DESTROY_RINGS, GIF:44 */
#define GFX_CMD_SETUP_TMR	0x05		/* GIF:100 */
#define GFX_CMD_LOAD_IP_FW	0x06		/* GIF:101 */
#define GFX_CMD_LOAD_TOC	0x20		/* GIF:109 */
#define GFX_FW_TYPE_DMUB	51		/* GIF:276; amdgpu_psp.c:3684-3685 */
/* struct psp_gfx_cmd_resp byte offsets (GIF:631-660; checked with gcc): */
#define CMDB_CMD_ID		8
#define CMDB_CMD		28		/* union psp_gfx_commands */
#define CMDB_RESP_STATUS	864		/* resp.status */
#define CMDB_RESP_FW_ADDR	872		/* resp.fw_addr_lo/hi */
#define CMDB_RESP_TMR_SIZE	880		/* resp.tmr_size */
#define TMR_FLAG_VIRT_PHY	0x2		/* bitfield.virt_phy_addr = 1 (PSP:1014, GIF:210-216) */
#define PSP_WAIT_US		100000		/* adev->usec_timeout x udelay(1), PSP:768-781, amdgpu.h:278 */
#define PSP_CMD_WAIT_US		6000000		/* psp_timeout 20000 x usleep_range(150, 300), PSP:303, 918-929 */

int32 api_version = B_CUR_DRIVER_API_VERSION;

enum { IDLE, LOADING, LOADED, FAILED };

/* enum dmub_window_id (SH:134-146) */
enum { W_INST, W_STACK, W_BSS, W_VBIOS, W_MAIL, W_TRACE, W_STATE, W_SCRATCH,
	W_IB, W_SHARED, W_LSDMA, W_CURSOR, W_TOTAL };
static const char* const kWinName[W_TOTAL] = { "0_INST_CONST", "1_STACK",
	"2_BSS_DATA", "3_VBIOS", "4_MAILBOX", "5_TRACEBUFF", "6_FW_STATE",
	"7_SCRATCH_MEM", "IB_MEM", "SHARED_STATE", "LSDMA_BUFFER",
	"CURSOR_OFFLOAD" };

struct region { uint32 base, top; };	/* struct dmub_region, offsets in the bo */
struct window { uint64 offset; uint32 base, top; };	/* struct dmub_window */

static pci_module_info* sPci;
static pci_info sInfo;
static area_id sMmioArea = -1, sCarveArea = -1;
static volatile uint32* sMmio;
static volatile uint32* sCarve;		/* phys (FB_OFFSET << 24) + CARVE_OFFSET */
static uint64 sCarvePhys;
static uint64 sBar0, sBar0Size;
static int64 sHaikuOff = -1;
static bool sAllowed;
static int32 sState = IDLE;
static int sWrites;
static bool sWriteFault;

static uint8* sFw;
static size_t sFwSize;
static const uint8* sInstConst;
static uint32 sInstSize, sBssSize;	/* adev->dm.fw_inst_size, bss_data_bytes */
static uint32 sFwArrayOff, sFwInstBytes;	/* PSP image: ucode_array_offset, inst_const_bytes */
static const uint8* sBss;
static uint32 sMetaRegion, sMetaTrace, sMetaVersion, sMetaShared, sUcodeVersion;
static bool sMeta;
static uint8* sVbios;
static uint32 sVbiosSize;
static struct region sRegion[W_TOTAL];
static uint32 sFbSize;
static uint32 sWptr;			/* inbox1 rb write pointer (software) */
static uint8* sToc;
static size_t sTocFileSize;
static uint32 sTocSize, sTocOff;	/* psp->toc.size_bytes, start offset */
static bool sRingCreated, sDmcubTouched;
static uint32 sFence;			/* psp->fence_value */
static uint32 sTmrSize;

static spinlock sReportLock = B_SPINLOCK_INITIALIZER;
static char sReport[REPORT_SIZE];
static size_t sReportLen;
static const char* sDevices[] = { DEVICE_NAME, NULL };

/* append to the report and the syslog */
static void
report(const char* fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	dprintf(DRIVER_NAME ": %s", line);
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sReportLock);
	size_t n = strlcpy(sReport + sReportLen, line, REPORT_SIZE - sReportLen);
	sReportLen += n < REPORT_SIZE - sReportLen ? n : REPORT_SIZE - 1 - sReportLen;
	release_spinlock(&sReportLock);
	restore_interrupts(cs);
}

static uint32
rd(uint32 off)
{
	return sMmio[off / 4];
}

static uint32
align(uint32 v, uint32 f)	/* dmub_align, SRV:95-98 */
{
	return (v + f - 1) / f * f;
}

static bool
writable(uint32 off)
{
	return (off >= DMCUB_FIRST && off <= DMCUB_CNTL2) || off == MMHUBBUB_SOFT_RESET
		|| off == MP0_C2PMSG_64 || off == MP0_C2PMSG_67 || off == MP0_C2PMSG_69
		|| off == MP0_C2PMSG_70 || off == MP0_C2PMSG_71;
}

/*
 * Bits of a register that must read back as written. Exempt (0):
 * - MP0_C2PMSG_64: the PSP mailbox; the sOS replaces our command with its
 *   response (bit 31 + status), which wr()'s caller then waits for.
 * - DMCUB_GPINT_DATAIN1: the firmware acks a GPINT by clearing the status
 *   nibble (D31:324-333), which the reset sequence waits for.
 * Partial: REGION3_CWw_BASE_ADDRESS reads back only field 28:0 (seen on the
 * box in P1b.1); *_OFFSET_HIGH fields are 15:0 (MSK:14211-14212).
 */
static uint32
verify_mask(uint32 off)
{
	if (off == MP0_C2PMSG_64 || off == DMCUB_GPINT_DATAIN1)
		return 0;
	if (off >= DMCUB_CW_BASE(0) && off <= DMCUB_CW_BASE(7))
		return WIN_TOP_MASK;
	if (off == DMCUB_REGION5_OFFSET_HIGH
		|| (off >= DMCUB_CW_OFFSET(0) && off <= DMCUB_CW_OFFSET(7) + 4
			&& (off - DMCUB_CW_OFFSET(0)) % 8 == 4))
		return 0xffff;
	return ~0u;
}

/*
 * The only register write path: refuses anything outside DMCUB / DMUIF /
 * the PSP ring registers, reads every write back (verify bits) and sets
 * sWriteFault on a refusal or a write that did not stick.
 */
static void
wr(const char* step, const char* name, uint32 off, uint32 val, uint32 verify,
	const char* cite)
{
	if (!writable(off)) {
		report("%s: REFUSED write of 0x%08x to [0x%05x] %s (not on the list)\n",
			step, val, off, name);
		sWriteFault = true;
		return;
	}
	uint32 old = rd(off);
	sMmio[off / 4] = val;
	sWrites++;
	uint32 now = rd(off);
	bool ok = (now & verify) == (val & verify);
	report("%s W%02d %s [0x%05x] 0x%08x -> 0x%08x, reads 0x%08x%s (%s)\n", step,
		sWrites, name, off, old, val, now,
		verify == 0 ? " (not verified)" : ok ? "" : " DID NOT STICK", cite);
	if (!ok) {
		report("%s: write to %s did not stick (mask 0x%08x)\n", step, name, verify);
		sWriteFault = true;
	}
}

/* REG_UPDATE: read-modify-write of the masked field(s), dmub_reg.c:74-89 */
static void
upd(const char* step, const char* name, uint32 off, uint32 mask, uint32 val,
	const char* cite)
{
	wr(step, name, off, (rd(off) & ~mask) | (val & mask), mask & verify_mask(off),
		cite);
}

#define WR(step, reg, val, cite)	wr(step, #reg, reg, val, verify_mask(reg), cite)
#define UPD(step, reg, mask, val, cite)	upd(step, #reg, reg, mask, val, cite)

/* bounded poll until (reg & mask) == want; *dt = elapsed us either way */
static bool
poll_reg(uint32 off, uint32 mask, uint32 want, bigtime_t timeout, uint32* last,
	bigtime_t* dt)
{
	bigtime_t t0 = system_time();
	for (;;) {
		uint32 v = rd(off);
		*dt = system_time() - t0;
		*last = v;
		if ((v & mask) == want)
			return true;
		if (*dt > timeout || v == 0xffffffff)
			return false;
		snooze(10);
	}
}

static void
dump_state(const char* step)
{
	report("%s: CNTL 0x%08x CNTL2 0x%08x SEC_CNTL 0x%08x SCRATCH0 0x%08x"
		" SCRATCH7 0x%08x SCRATCH14 0x%08x SCRATCH15 0x%08x GPINT_DATAIN1"
		" 0x%08x\n", step, rd(DMCUB_CNTL), rd(DMCUB_CNTL2), rd(DMCUB_SEC_CNTL),
		rd(DMCUB_SCRATCH(0)), rd(DMCUB_SCRATCH(7)), rd(DMCUB_SCRATCH(14)),
		rd(DMCUB_SCRATCH(15)), rd(DMCUB_GPINT_DATAIN1));
	report("%s: INBOX1 base 0x%08x size 0x%x wptr 0x%x rptr 0x%x; OUTBOX0 wptr"
		" 0x%x rptr 0x%x; OUTBOX1 wptr 0x%x rptr 0x%x; faults undef 0x%08x"
		" ifetch 0x%08x dwrite 0x%08x; timer 0x%08x\n", step,
		rd(DMCUB_INBOX1_BASE_ADDRESS), rd(DMCUB_INBOX1_SIZE),
		rd(DMCUB_INBOX1_WPTR), rd(DMCUB_INBOX1_RPTR), rd(DMCUB_OUTBOX0_WPTR),
		rd(DMCUB_OUTBOX0_RPTR), rd(DMCUB_OUTBOX1_WPTR), rd(DMCUB_OUTBOX1_RPTR),
		rd(DMCUB_UNDEFINED_ADDRESS_FAULT), rd(DMCUB_INST_FETCH_FAULT_ADDR),
		rd(DMCUB_DATA_WRITE_FAULT_ADDR), rd(DMCUB_TIMER_CURRENT));
}

/* ---- firmware (dm_dmub_sw_init, ADM:601-713) ---- */

static uint32
le32(const uint8* p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

/* dmub_get_fw_meta_info_from_blob, SRV:122-140; NULL if no magic */
static const uint8*
meta_from_blob(const uint8* blob, uint32 size, uint32 metaOffset)
{
	if (blob == NULL || size == 0 || size < FW_META_SIZE + metaOffset)
		return NULL;
	const uint8* m = blob + size - metaOffset - FW_META_SIZE;
	return le32(m) == FW_META_MAGIC ? m : NULL;
}

/* dmub_get_fw_meta_info, SRV:142-166 */
static const uint8*
meta_find(uint32 instSize)
{
	if (sBss != NULL && sBssSize != 0)
		return meta_from_blob(sBss, sBssSize, FW_META_OFFSET);
	for (uint32 i = 0; i < 16; i++) {
		const uint8* m = meta_from_blob(sInstConst, instSize, i);
		if (m != NULL)
			return m;
	}
	return NULL;
}

static bool
load_firmware(void)
{
	int fd = open(FW_PATH, O_RDONLY);
	if (fd < 0) {
		report("S0.fw: open %s: %s\n", FW_PATH, strerror(errno));
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_size < 0x30 || st.st_size > FW_MAX_SIZE) {
		report("S0.fw: bad size %lld\n", (long long)st.st_size);
		close(fd);
		return false;
	}
	sFwSize = st.st_size;
	sFw = malloc(sFwSize);
	ssize_t n = sFw != NULL ? read_pos(fd, 0, sFw, sFwSize) : -1;
	close(fd);
	if (n != (ssize_t)sFwSize) {
		report("S0.fw: read %ld of %lu bytes\n", (long)n, (unsigned long)sFwSize);
		return false;
	}

	/* struct common_firmware_header + dmcub_firmware_header_v1_0, UC.h:30-41, 425-429 */
	uint32 sizeBytes = le32(sFw), hdrSize = le32(sFw + 4);
	uint32 verMajor = sFw[8] | sFw[9] << 8, verMinor = sFw[10] | sFw[11] << 8;
	uint32 ipMajor = sFw[12] | sFw[13] << 8, ipMinor = sFw[14] | sFw[15] << 8;
	uint32 ucodeSize = le32(sFw + 20), arrayOff = le32(sFw + 24);
	uint32 instBytes = le32(sFw + 32), bssBytes = le32(sFw + 36);
	sUcodeVersion = le32(sFw + 16);
	report("S0.fw: %s %lu bytes: size_bytes 0x%x header 0x%x v%u.%u ip %u.%u"
		" ucode_version 0x%08x ucode_size 0x%x array_offset 0x%x crc32 0x%08x"
		" inst_const_bytes 0x%x bss_data_bytes 0x%x\n", FW_PATH,
		(unsigned long)sFwSize, sizeBytes, hdrSize, verMajor, verMinor, ipMajor,
		ipMinor, sUcodeVersion, ucodeSize, arrayOff, le32(sFw + 28), instBytes,
		bssBytes);
	/* amdgpu_ucode_validate (UC.c:541-550) + bounds the Linux code assumes */
	if (sizeBytes != sFwSize) {
		report("S0.fw FAIL: size_bytes != file size (amdgpu_ucode.c:546)\n");
		return false;
	}
	if (verMajor != 1 || verMinor != 0 || hdrSize < 40) {
		report("S0.fw FAIL: not a dmcub_firmware_header_v1_0\n");
		return false;
	}
	if ((uint64)arrayOff + instBytes + bssBytes > sFwSize
		|| instBytes <= PSP_HEADER_BYTES + 2 * PSP_FOOTER_BYTES) {
		report("S0.fw FAIL: inst_const/bss out of bounds\n");
		return false;
	}
	sInstConst = sFw + arrayOff + PSP_HEADER_BYTES;		/* ADM:216-218, 644-646 */
	sFwArrayOff = arrayOff;		/* PSP loads inst_const_bytes from here, UC.c:1026-1029 */
	sFwInstBytes = instBytes;
	sBssSize = bssBytes;
	sBss = bssBytes ? sFw + arrayOff + instBytes : NULL;	/* ADM:647-649 */

	/* dmub_srv_get_fw_meta_info_from_raw_fw, SRV:168-206 (custom footer 0) */
	uint32 orig = instBytes - PSP_HEADER_BYTES;		/* ADM:641-642 */
	uint32 size = orig - PSP_FOOTER_BYTES;			/* SRV:186-192 */
	const uint8* m = meta_find(size);
	if (m == NULL) {
		size -= PSP_FOOTER_BYTES;			/* SRV:194-200 */
		m = meta_find(size);
	}
	if (m == NULL)
		size = orig - PSP_FOOTER_BYTES;			/* SRV:202-203 */
	sInstSize = size;					/* ADM:713 */
	if (m == NULL) {
		report("S0.fw FAIL: no dmub_fw_meta_info (Linux logs and continues,"
			" ADM:652-656; we refuse)\n");
		return false;
	}
	/* struct dmub_fw_meta_info, CMD:1042-1055 (packed) */
	sMeta = true;
	sMetaRegion = le32(m + 4);
	sMetaTrace = le32(m + 8);
	sMetaVersion = le32(m + 12);
	sMetaShared = le32(m + 20);
	report("S0.fw: meta at file offset 0x%lx: fw_region_size 0x%x"
		" trace_buffer_size 0x%x fw_version 0x%08x dal_fw %u shared_state_size"
		" 0x%x features %u feature_bits 0x%x; fw_inst_size 0x%x\n",
		(unsigned long)(m - sFw), sMetaRegion, sMetaTrace, sMetaVersion,
		m[16], sMetaShared, m[24] | m[25] << 8, le32(m + 28), sInstSize);
	if (m[16] != 1 || sMetaRegion == 0 || sMetaRegion > (1u << 20)
		|| sMetaTrace <= TRACE_ENTRY_OFFSET || sMetaTrace > (1u << 20)
		|| sMetaShared > (1u << 20)) {
		report("S0.fw FAIL: meta not DAL firmware or sizes out of range\n");
		return false;
	}
	if (sMetaVersion != sUcodeVersion)
		report("S0.fw: note: meta fw_version != header ucode_version\n");
	return true;
}

/*
 * PSP TOC (psp_init_toc_microcode, PSP:4474-4498): amdgpu_ucode_validate
 * (UC.c:541-550), then parse_psp_v1_bin_descriptor (PSP:4439-4452):
 * size_bytes = header.ucode_size_bytes, start = ucode_array_offset_bytes.
 */
static bool
load_toc(void)
{
	int fd = open(TOC_PATH, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 32 || st.st_size > PSP_1_MEG) {
		report("S0.toc: %s: %s\n", TOC_PATH, fd < 0 ? strerror(errno) : "bad size");
		if (fd >= 0)
			close(fd);
		return false;
	}
	sTocFileSize = st.st_size;
	sToc = malloc(sTocFileSize);
	ssize_t n = sToc != NULL ? read_pos(fd, 0, sToc, sTocFileSize) : -1;
	close(fd);
	if (n != (ssize_t)sTocFileSize) {
		report("S0.toc: read %ld of %lu bytes\n", (long)n, (unsigned long)sTocFileSize);
		free(sToc);
		sToc = NULL;
		return false;
	}
	sTocSize = le32(sToc + 20);
	sTocOff = le32(sToc + 24);
	report("S0.toc: %s %lu bytes: size_bytes 0x%x v%u.%u ucode_version 0x%x"
		" ucode_size 0x%x array_offset 0x%x\n", TOC_PATH,
		(unsigned long)sTocFileSize, le32(sToc), sToc[8] | sToc[9] << 8,
		sToc[10] | sToc[11] << 8, le32(sToc + 16), sTocSize, sTocOff);
	if (le32(sToc) != sTocFileSize || sTocSize == 0 || sTocSize > PSP_1_MEG
		|| (uint64)sTocOff + sTocSize > sTocFileSize) {
		report("S0.toc FAIL: size mismatch or out of bounds (psp_copy_fw,"
			" PSP:5161-5165)\n");
		free(sToc);
		sToc = NULL;
		return false;
	}
	return true;
}

/* ---- VBIOS from ACPI VFCT (amdgpu_acpi_vfct_bios, BIO:470-520) ---- */

static bool
load_vbios(void)
{
	acpi_module_info* acpi;
	void* table;
	bool ok = false;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK) {
		report("S0.vfct: no ACPI module\n");
		return false;
	}
	if (acpi->get_table("VFCT", 1, &table) != B_OK || table == NULL) {
		report("S0.vfct: no VFCT table\n");
		goto out;
	}
	const uint8* t = table;
	uint32 len = le32(t + 4);
	uint8 sum = 0;
	for (uint32 i = 0; i < len; i++)
		sum += t[i];
	report("S0.vfct: VFCT at %p length 0x%x checksum %s\n", table, len,
		sum == 0 ? "ok" : "BAD");
	if (len < 0x4c) {	/* sizeof(UEFI_ACPI_VFCT), AB:..9278 */
		report("S0.vfct FAIL: too short (amdgpu_bios.c:481-484)\n");
		goto out;
	}
	/* VFCT_IMAGE_HEADER (0x1c bytes, AB:..9290) + image (GOP_VBIOS_CONTENT, AB:9293-9296) */
	for (uint32 off = le32(t + 0x34); off < len;) {
		const uint8* h = t + off;
		if (off + 0x1c > len) {
			report("S0.vfct FAIL: image header truncated\n");
			goto out;
		}
		uint32 bus = le32(h), dev = le32(h + 4), func = le32(h + 8);
		uint32 vid = h[12] | h[13] << 8, did = h[14] | h[15] << 8;
		uint32 ilen = le32(h + 0x18);
		report("S0.vfct: image @+0x%x PCI %u:%u:%u %04x:%04x length 0x%x\n", off,
			bus, dev, func, vid, did, ilen);
		if ((uint64)off + 0x1c + ilen > len) {
			report("S0.vfct FAIL: image truncated\n");
			goto out;
		}
		off += 0x1c + ilen;
		/* amdgpu_acpi_vfct_match, BIO:446-461 */
		if (ilen == 0 || vid != sInfo.vendor_id || did != sInfo.device_id
			|| dev != sInfo.device || func != sInfo.function)
			continue;
		if (bus != sInfo.bus)
			report("S0.vfct: note: bus %u != %u (Linux still matches)\n", bus,
				sInfo.bus);
		const uint8* b = h + 0x1c;
		/* check_atom_bios, BIO:51-86 */
		uint32 hs = ilen >= 0x4a ? (uint32)(b[0x48] | b[0x49] << 8) : 0;
		if (ilen < 0x49 || b[0] != 0x55 || b[1] != 0xaa || hs == 0
			|| hs + 8 > ilen
			|| (memcmp(b + hs + 4, "ATOM", 4) != 0
				&& memcmp(b + hs + 4, "MOTA", 4) != 0)) {
			report("S0.vfct FAIL: image is not an ATOM BIOS (sig %02x %02x,"
				" header 0x%x)\n", b[0], b[1], hs);
			goto out;
		}
		sVbios = malloc(ilen);
		if (sVbios == NULL)
			goto out;
		memcpy(sVbios, b, ilen);
		sVbiosSize = ilen;
		report("S0.vfct: VBIOS 0x%x bytes, 55 AA, ATOM header at 0x%x: OK\n",
			ilen, hs);
		ok = true;
		goto out;
	}
	report("S0.vfct FAIL: no image for %04x:%04x at %u:%u:%u\n", sInfo.vendor_id,
		sInfo.device_id, sInfo.bus, sInfo.device, sInfo.function);
out:
	put_module(B_ACPI_MODULE_NAME);
	return ok;
}

/* ---- regions: dmub_srv_calc_region_info + calc_mem_info (SRV:660-770) ---- */

static void
calc_regions(void)
{
	uint32 size[W_TOTAL] = {
		sInstSize,				/* SRV:716 */
		STACK_SIZE + CONTEXT_SIZE,		/* :717 */
		sBssSize,				/* :718 */
		sVbiosSize,				/* :719 */
		MAILBOX_SIZE,				/* :720 */
		sMeta ? sMetaTrace : TRACE_BUFFER_SIZE,	/* :702, 721 */
		sMeta ? sMetaRegion : FW_STATE_SIZE,	/* :701, 722 */
		align(SCRATCH_MEM_SIZE, 64),		/* :723 */
		align(IB_MEM_SIZE, 64),			/* :724 */
		SHARED_STATE_SIZE > sMetaShared ? SHARED_STATE_SIZE : sMetaShared,
		LSDMA_RB_SIZE,				/* :726 */
		align(CURSOR_OFFLOAD_SIZE, 64),		/* :727 */
	};
	/* all windows are DMUB_WINDOW_MEMORY_TYPE_FB (ADM:526-539), SRV:660-678 */
	uint32 top = 0;
	for (int i = 0; i < W_TOTAL; i++) {
		sRegion[i].base = align(top, 256);
		sRegion[i].top = sRegion[i].base + align(size[i], 64);
		top = sRegion[i].top;
	}
	sFbSize = align(top, 4096);
}

static uint32
fb_size(int w)	/* dmub_fb.size = top - base, SRV:764 */
{
	return sRegion[w].top - sRegion[w].base;
}

static void
report_regions(const struct p1a_gate* g)
{
	report("S0.regions: bo at VRAM 0x%llx MC 0x%llx phys(carve-out) 0x%llx,"
		" fb_size 0x%x\n", (unsigned long long)CARVE_OFFSET,
		(unsigned long long)(g->fbStart + CARVE_OFFSET),
		(unsigned long long)(g->fbOffset + CARVE_OFFSET), sFbSize);
	for (int i = 0; i < W_TOTAL; i++)
		report("  %-15s base 0x%06x top 0x%06x size 0x%06x VRAM 0x%llx\n",
			kWinName[i], sRegion[i].base, sRegion[i].top, fb_size(i),
			(unsigned long long)(CARVE_OFFSET + sRegion[i].base));
	report("S0.regions: PSP fw_pri VRAM 0x%llx (0x%x), ring 0x%llx (0x%x), fence"
		" 0x%llx (0x%x), cmd 0x%llx (0x%x), DMCUB fw_buf 0x%llx (0x%x); TMR at"
		" VRAM 0x%llx (size from LOAD_TOC, max 0x%x, not mapped)\n",
		(unsigned long long)(CARVE_OFFSET + PSP_FW_PRI_OFF), PSP_1_MEG,
		(unsigned long long)(CARVE_OFFSET + PSP_RING_OFF), PSP_RING_SIZE,
		(unsigned long long)(CARVE_OFFSET + PSP_FENCE_OFF), PSP_FENCE_SIZE,
		(unsigned long long)(CARVE_OFFSET + PSP_CMD_OFF), PSP_CMD_SIZE,
		(unsigned long long)(CARVE_OFFSET + PSP_FWBUF_OFF),
		align(sFwInstBytes, 0x1000), (unsigned long long)TMR_OFFSET, TMR_MAX);
}

/* ---- checks ---- */

/* enabled DMCUB windows vs [off, off + len) (same walk as p1a_check_buffer) */
static bool
windows_clear(const struct p1a_gate* g, const char* what, uint64 off, uint64 len)
{
	bool ok = true;
	report("DMCUB windows now (enabled only) vs %s VRAM 0x%llx+0x%llx:\n", what,
		(unsigned long long)off, (unsigned long long)len);
	for (int i = 0; i < 7; i++) {
		uint32 o = rd(kDmcubRegionOffset[i]), oh = rd(kDmcubRegionOffset[i] + 4);
		uint32 t = rd(kDmcubRegionTop[i]);
		char name[8] = "REGx";
		name[3] = '0' + kDmcubRegion[i];
		if (o == 0xffffffff || oh == 0xffffffff || t == 0xffffffff) {
			report("  %s unreadable\n", name);
			ok = false;
		} else if (t >> 31) {
			ok &= p1a_window_ok(g, report, name, (uint64)(oh & 0xffff) << 32 | o,
				(uint64)(t & WIN_TOP_MASK) + 1, t, off, len);
		}
	}
	for (int w = 0; w < 8; w++) {
		uint32 b = rd(DMCUB_CW_BASE(w)), t = rd(DMCUB_CW_TOP(w));
		uint32 o = rd(DMCUB_CW_OFFSET(w)), oh = rd(DMCUB_CW_OFFSET(w) + 4);
		char name[8] = "CWx";
		name[2] = '0' + w;
		if (b == 0xffffffff || t == 0xffffffff || o == 0xffffffff
			|| oh == 0xffffffff) {
			report("  %s unreadable\n", name);
			ok = false;
		} else if (t >> 31) {
			uint32 tt = t & WIN_TOP_MASK, bb = b & WIN_TOP_MASK;
			if (tt < bb) {
				report("  %s enabled with TOP < BASE\n", name);
				ok = false;
				continue;
			}
			ok &= p1a_window_ok(g, report, name, (uint64)(oh & 0xffff) << 32 | o,
				(uint64)(tt - bb) + 1, t, off, len);
		}
	}
	return ok;
}

static bool
check_windows(const struct p1a_gate* g)
{
	uint64 off = CARVE_OFFSET, len = sFbSize;
	bool ok = true;
	if (len == 0 || len > PSP_FW_PRI_OFF || off + CARVE_MAP > g->vramSize
		|| off + len > g->vramSize - P1A_TOP_RESERVED
		|| off < ((g->surfBytes + 0x1fffff) & ~0x1fffffull)
		|| PSP_FWBUF_OFF + align(sFwInstBytes, 0x1000) > CARVE_MAP
		|| TMR_OFFSET < off + CARVE_MAP
		|| TMR_OFFSET + TMR_MAX > g->vramSize - P1A_TOP_RESERVED) {
		report("S0 FAIL: carve-out 0x%llx+0x%llx / PSP buffers / TMR 0x%llx+0x%x"
			" overlap the GOP surface, each other, the mapping or the reserved top"
			" of VRAM\n", (unsigned long long)off, (unsigned long long)len,
			(unsigned long long)TMR_OFFSET, TMR_MAX);
		ok = false;
	}
	/* the mapping must still be [FB_OFFSET << 24, + vram_size) + CARVE_OFFSET */
	if (sCarvePhys != g->fbOffset + off) {
		report("S0 FAIL: mapped bo phys 0x%llx != FB_OFFSET alias 0x%llx\n",
			(unsigned long long)sCarvePhys,
			(unsigned long long)(g->fbOffset + off));
		ok = false;
	}
	ok &= windows_clear(g, "our buffers", off, CARVE_MAP);
	ok &= windows_clear(g, "TMR (max)", TMR_OFFSET, TMR_MAX);
	return ok;
}

/* psp_v13_0_4_is_sos_alive (P4:61-69) and ring-ready (P4:258-265), read only */
static bool
check_psp(void)
{
	uint32 sol = rd(MP0_C2PMSG_81), m64 = rd(MP0_C2PMSG_64);
	report("S0.psp: C2PMSG_81 0x%08x (sOS %s), C2PMSG_64 0x%08x (ring-ready %s),"
		" C2PMSG_67 0x%x 69 0x%08x 70 0x%08x 71 0x%x\n", sol,
		sol != 0 && sol != 0xffffffff ? "alive" : "NOT alive", m64,
		(m64 & MBOX_RESP_MASK) == MBOX_RESP_FLAG ? "yes" : "NO",
		rd(MP0_C2PMSG_67), rd(MP0_C2PMSG_69), rd(MP0_C2PMSG_70),
		rd(MP0_C2PMSG_71));
	if (sol == 0 || sol == 0xffffffff || (m64 & MBOX_RESP_MASK) != MBOX_RESP_FLAG) {
		report("S0 FAIL: PSP sOS not alive or not ready for ring creation\n");
		return false;
	}
	return true;
}

static bool
run_checks(struct p1a_gate* g)
{
	bool ok = p1a_check_gate(rd, report, sBar0Size, sHaikuOff, g);
	ok &= check_windows(g);
	ok &= check_psp();
	/* dmub_dcn31_is_supported (D31:304-311), ADM:198-207 */
	uint32 pipeDis = rd(CC_DC_PIPE_DIS);
	report("S0: CC_DC_PIPE_DIS 0x%08x DC_DMCUB_ENABLE=%u\n", pipeDis,
		(pipeDis & DC_DMCUB_ENABLE) != 0);
	if (pipeDis == 0xffffffff || !(pipeDis & DC_DMCUB_ENABLE)) {
		report("S0 FAIL: DMCUB not supported / unreadable\n");
		ok = false;
	}
	uint32 cntl = rd(DMCUB_CNTL), s0 = rd(DMCUB_SCRATCH(0));
	report("S0: DMCUB_CNTL 0x%08x ENABLE=%u, SCRATCH0 0x%08x dal_fw=%u"
		" mailbox_rdy=%u -> is_hw_init=%u (D31:293-302)\n", cntl,
		(cntl & CNTL_ENABLE) != 0, s0, s0 & 1, (s0 >> 1) & 1,
		(cntl & CNTL_ENABLE) && (s0 & 1));
	if (cntl == 0xffffffff)
		ok = false;
	return ok && sFw != NULL && sMeta && sVbios != NULL && sToc != NULL
		&& sCarve != NULL;
}

/* ---- the Linux sequence ---- */

static volatile uint32*
carve(uint32 boOff)
{
	return sCarve + boOff / 4;
}

/* MC address of a carve-out offset: what Linux hands the PSP and the DMCUB */
static uint64
carve_mc(const struct p1a_gate* g, uint32 boOff)
{
	return g->fbStart + CARVE_OFFSET + boOff;
}

static void
report_poll(const char* s, const char* what, bool ok, bigtime_t dt, uint32 v,
	const char* cite)
{
	report("%s: %s: %s after %lld us, last 0x%08x (%s)\n", s, what,
		ok ? "ok" : "TIMEOUT", (long long)dt, v, cite);
}

/* dmub_dcn31_reset, D31:83-147 */
static void
dcn31_reset(const char* s)
{
	uint32 v, cntl2 = rd(DMCUB_CNTL2);
	bigtime_t dt;
	bool ok;
	report("%s: dmub_dcn31_reset: DMCUB_CNTL2 0x%08x SOFT_RESET=%u (D31:89)\n",
		s, cntl2, cntl2 & CNTL2_SOFT_RESET);
	if (!(cntl2 & CNTL2_SOFT_RESET)) {
		WR(s, DMCUB_GPINT_DATAIN1, GPINT_STOP_FW, "D31:92-96,321 GPINT STOP_FW");
		ok = poll_reg(DMCUB_GPINT_DATAIN1, ~0u, GPINT_STOP_FW & ~GPINT_STATUS_MASK,
			RESET_WAIT_US, &v, &dt);
		report_poll(s, "GPINT ack (DATAIN1 == 0x00020000)", ok, dt, v,
			"D31:103-108,324-333");
		ok = poll_reg(DMCUB_SCRATCH(7), ~0u, STOP_FW_RESPONSE, RESET_WAIT_US, &v,
			&dt);
		report_poll(s, "SCRATCH7 == 0xdeaddead", ok, dt, v, "D31:110-116");
		ok = poll_reg(DMCUB_CNTL, CNTL_PWAIT_MODE_STATUS, CNTL_PWAIT_MODE_STATUS,
			RESET_WAIT_US, &v, &dt);
		report_poll(s, "CNTL.PWAIT_MODE_STATUS", ok, dt, v,
			"D31:118-124; on timeout Linux forces the reset, :125");
	}
	uint32 cntl = rd(DMCUB_CNTL);
	report("%s: DMCUB_CNTL 0x%08x ENABLE=%u (D31:128)\n", s, cntl,
		(cntl & CNTL_ENABLE) != 0);
	if (cntl & CNTL_ENABLE) {
		UPD(s, DMCUB_CNTL2, CNTL2_SOFT_RESET, 1, "D31:131 SOFT_RESET=1");
		UPD(s, MMHUBBUB_SOFT_RESET, DMUIF_SOFT_RESET, DMUIF_SOFT_RESET,
			"D31:132 DMUIF_SOFT_RESET=1");
		UPD(s, DMCUB_CNTL, CNTL_ENABLE, 0, "D31:133 DMCUB_ENABLE=0");
	}
	WR(s, DMCUB_INBOX1_RPTR, 0, "D31:136");
	WR(s, DMCUB_INBOX1_WPTR, 0, "D31:137");
	WR(s, DMCUB_OUTBOX1_RPTR, 0, "D31:138");
	WR(s, DMCUB_OUTBOX1_WPTR, 0, "D31:139");
	WR(s, DMCUB_OUTBOX0_RPTR, 0, "D31:140");
	WR(s, DMCUB_OUTBOX0_WPTR, 0, "D31:141");
	WR(s, DMCUB_SCRATCH(0), 0, "D31:142");
	WR(s, DMCUB_GPINT_DATAIN1, 0, "D31:145-146 clear GPINT");
	sWptr = 0;	/* SRV:843-844, 979-981 */
}

/* the reset half of dmub_dcn31_reset, D31:131-133 */
static void
hold_reset(const char* s)
{
	report("%s: holding the DMCUB in reset\n", s);
	UPD(s, DMCUB_CNTL2, CNTL2_SOFT_RESET, 1, "D31:131 SOFT_RESET=1");
	UPD(s, MMHUBBUB_SOFT_RESET, DMUIF_SOFT_RESET, DMUIF_SOFT_RESET, "D31:132");
	UPD(s, DMCUB_CNTL, CNTL_ENABLE, 0, "D31:133 DMCUB_ENABLE=0");
	dump_state(s);
}

/* memcpy/memset into the carve-out alias at a bo offset, then read it all back */
static bool
fill_at(const char* s, const char* name, uint32 boOff, const uint8* src,
	uint32 len)
{
	volatile uint32* dst = carve(boOff);
	uint32 n = (len + 3) / 4, bad = 0, v = 0;
	for (uint32 i = 0; i < n; i++) {
		v = 0;
		if (src != NULL)
			memcpy(&v, src + i * 4, i * 4 + 4 <= len ? 4 : len - i * 4);
		dst[i] = v;
	}
	for (uint32 i = 0; i < n; i++) {
		v = 0;
		if (src != NULL)
			memcpy(&v, src + i * 4, i * 4 + 4 <= len ? 4 : len - i * 4);
		bad += dst[i] != v;
	}
	report("%s: %s %s 0x%x bytes at VRAM 0x%llx (phys 0x%llx), read back %s"
		" (%u bad dwords)\n", s, src != NULL ? "copied" : "zeroed", name, len,
		(unsigned long long)(CARVE_OFFSET + boOff),
		(unsigned long long)(sCarvePhys + boOff), bad ? "MISMATCH" : "ok", bad);
	return bad == 0;
}

static bool
fill_region(const char* s, int w, const uint8* src, uint32 len)
{
	return fill_at(s, kWinName[w], sRegion[w].base, src, len);
}

/* ---- PSP 13.0.4 (P4, PSP) ---- */

/* psp_v13_0_4_ring_stop, non-SR-IOV branch (P4:192-221) */
static void
psp_ring_stop(const char* s)
{
	uint32 v;
	bigtime_t dt;
	WR(s, MP0_C2PMSG_64, CTRL_DESTROY_RINGS,
		"P4:209-211 GFX_CTRL_CMD_ID_DESTROY_RINGS");
	snooze(20000);	/* mdelay(20), P4:212-213 */
	bool ok = poll_reg(MP0_C2PMSG_64, MBOX_RESP_MASK, MBOX_RESP_FLAG, PSP_WAIT_US,
		&v, &dt);
	report_poll(s, "ring destroy response (C2PMSG_64 & 0x8000ffff == 0x80000000)",
		ok, dt, v, "P4:214-217");
	sRingCreated = false;
}

/* psp_v13_0_4_ring_create, non-SR-IOV branch (P4:223-291) */
static bool
psp_ring_create(const char* s, const struct p1a_gate* g)
{
	uint32 v;
	bigtime_t dt;
	bool ok = poll_reg(MP0_C2PMSG_64, MBOX_RESP_MASK, MBOX_RESP_FLAG, PSP_WAIT_US,
		&v, &dt);
	report_poll(s, "sOS ready for ring creation", ok, dt, v, "P4:258-265");
	if (!ok)
		return false;
	uint64 ring = carve_mc(g, PSP_RING_OFF);
	WR(s, MP0_C2PMSG_69, (uint32)ring, "P4:267-269 ring MC address low");
	WR(s, MP0_C2PMSG_70, (uint32)(ring >> 32), "P4:270-272 ring MC address high");
	WR(s, MP0_C2PMSG_71, PSP_RING_SIZE, "P4:273-275 ring size");
	if (sWriteFault)
		return false;
	WR(s, MP0_C2PMSG_64, PSP_RING_TYPE_KM << 16,
		"P4:276-279 ring_type KM << 16 (GFX_CTRL_CMD_ID_INIT_GPCOM_RING)");
	sRingCreated = true;	/* from here on, destroy the ring on any failure */
	snooze(20000);		/* mdelay(20), P4:281-282 */
	ok = poll_reg(MP0_C2PMSG_64, MBOX_RESP_MASK, MBOX_RESP_FLAG, PSP_WAIT_US, &v,
		&dt);
	report_poll(s, "ring create response (C2PMSG_64 & 0x8000ffff == 0x80000000)",
		ok, dt, v, "P4:284-287");
	return ok && !sWriteFault;
}

/*
 * psp_cmd_submit_buf (PSP:892-967) + psp_ring_cmd_submit (PSP:4383-4433).
 * cmd is a whole struct psp_gfx_cmd_resp (1024 bytes) prepared from zero,
 * as acquire_psp_cmd_buf (PSP:978-987) + psp_prep_*_cmd_buf do; buf_size and
 * buf_version stay 0, as in Linux.
 */
static bool
psp_submit(const char* s, const struct p1a_gate* g, const uint32 cmd[256],
	uint32 resp[8])
{
	volatile uint32* cb = carve(PSP_CMD_OFF);
	for (uint32 i = 0; i < PSP_CMD_SIZE / 4; i++)		/* PSP:906 */
		cb[i] = 0;
	uint32 bad = 0;
	for (int i = 0; i < 256; i++)				/* PSP:908 */
		cb[i] = cmd[i];
	for (int i = 0; i < 256; i++)
		bad += cb[i] != cmd[i];
	uint32 index = ++sFence;				/* PSP:910 */
	/* psp_ring_cmd_submit: frame from the PSP's write pointer */
	uint32 wptr = rd(MP0_C2PMSG_67);			/* P4:311-322 */
	uint32 ringDw = PSP_RING_SIZE / 4, frameDw = PSP_RB_FRAME_SIZE / 4;
	uint32 frame = wptr % ringDw == 0 ? 0 : wptr / frameDw;	/* PSP:4404-4407 */
	if (bad || frame >= PSP_RING_SIZE / PSP_RB_FRAME_SIZE) {	/* PSP:4408-4416 */
		report("%s: cmd buffer read back %u bad dwords / write frame %u out of"
			" bounds (wptr 0x%x)\n", s, bad, frame, wptr);
		return false;
	}
	volatile uint32* f = carve(PSP_RING_OFF + frame * PSP_RB_FRAME_SIZE);
	uint64 cmdMc = carve_mc(g, PSP_CMD_OFF), fenceMc = carve_mc(g, PSP_FENCE_OFF);
	uint32 fr[16] = { (uint32)cmdMc, (uint32)(cmdMc >> 32), 0, (uint32)fenceMc,
		(uint32)(fenceMc >> 32), index };			/* PSP:4419-4426 */
	for (int i = 0; i < 16; i++)
		f[i] = fr[i];
	for (int i = 0; i < 16; i++)
		bad += f[i] != fr[i];
	report("%s: cmd_id 0x%x at MC 0x%llx, frame %u (cmd 0x%llx fence 0x%llx"
		" value %u)%s\n", s, cmd[CMDB_CMD_ID / 4], (unsigned long long)cmdMc,
		frame, (unsigned long long)cmdMc, (unsigned long long)fenceMc, index,
		bad ? " FRAME READ BACK MISMATCH" : "");
	if (bad)
		return false;
	/* amdgpu_device_flush_hdp / invalidate_hdp: no-ops on an x86_64 APU (DEV:6544-6547, 6567-6570) */
	WR(s, MP0_C2PMSG_67, (wptr + frameDw) % ringDw, "PSP:4430-4431, P4:333 set wptr");
	if (sWriteFault)
		return false;
	/* wait for the fence (PSP:918-929) */
	volatile uint32* fence = carve(PSP_FENCE_OFF);
	bigtime_t t0 = system_time(), dt;
	while (fence[0] != index && (dt = system_time() - t0) < PSP_CMD_WAIT_US)
		snooze(200);
	dt = system_time() - t0;
	for (int i = 0; i < 8; i++)
		resp[i] = cb[CMDB_RESP_STATUS / 4 + i];
	bool done = fence[0] == index;
	report("%s: fence %s after %lld us (fence 0x%x, want %u); resp status 0x%08x"
		" fw_addr 0x%08x_%08x tmr_size 0x%x\n", s, done ? "ok" : "TIMEOUT",
		(long long)dt, fence[0], index, resp[0], resp[3], resp[2], resp[4]);
	if (!done)
		return false;	/* PSP:950-953 */
	if (resp[0] != 0)	/* PSP:923-948: Linux only warns */
		report("%s: WARNING: response status 0x%08x != 0 (Linux warns and"
			" continues, PSP:925-948)\n", s, resp[0]);
	return true;
}

/*
 * S1: amdgpu_device_fw_loading runs before DM's hw_init (DEV:2477-2485):
 * psp_hw_init -> amdgpu_ucode_init_bo + psp_load_fw (PSP:4151-4166,
 * 4060-4082) -> psp_hw_start (PSP:3395-3539) -> psp_load_non_psp_fw.
 */
static bool
psp_load_dmcub(const struct p1a_gate* g)
{
	uint32 cmd[256], resp[8];
	const char* s = "S1.fw_buf";
	/* amdgpu_ucode_init_single_fw: inst_const_bytes from ucode_array_offset (UC.c:1026-1029, 1157) */
	if (!fill_at(s, "DMCUB fw_buf", PSP_FWBUF_OFF, sFw + sFwArrayOff, sFwInstBytes)
		|| !fill_at(s, "fence", PSP_FENCE_OFF, NULL, PSP_FENCE_SIZE)	/* PSP:4069 */
		|| !fill_at(s, "ring", PSP_RING_OFF, NULL, PSP_RING_SIZE))
		return false;
	/*
	 * psp_hw_start: no kdb/spl/sys/soc/intf/dbg/ras/sos binaries are loaded
	 * for 13.0.4 (init_microcode: TOC + TA only, P4:35-59), so every
	 * bootloader step is skipped (PSP:3403-3493); the sOS is alive (S0).
	 */
	if (!psp_ring_create("S1.ring", g))
		return false;
	/* psp_update_fw_reservation: no-op for 13.0.4 (PSP:1500-1513) */

	/* psp_tmr_init: boot_time_tmr = false for 13.0.4 (PSP:272-274) -> LOAD_TOC (PSP:1055-1080) */
	s = "S1.toc";
	if (!fill_at(s, "fw_pri (clear)", PSP_FW_PRI_OFF, NULL, PSP_1_MEG)	/* PSP:5167 */
		|| !fill_at(s, "TOC -> fw_pri", PSP_FW_PRI_OFF, sToc + sTocOff, sTocSize))
		return false;
	uint64 fwPri = carve_mc(g, PSP_FW_PRI_OFF);
	memset(cmd, 0, sizeof(cmd));
	cmd[CMDB_CMD_ID / 4] = GFX_CMD_LOAD_TOC;			/* PSP:1019-1026 */
	cmd[CMDB_CMD / 4 + 0] = (uint32)fwPri;
	cmd[CMDB_CMD / 4 + 1] = (uint32)(fwPri >> 32);
	cmd[CMDB_CMD / 4 + 2] = sTocSize;
	if (!psp_submit(s, g, cmd, resp))
		return false;
	sTmrSize = align(resp[4], 0x1000);	/* PSP:1043-1044; bo size is page aligned */
	report("%s: TMR size from TOC 0x%x -> bo 0x%x at VRAM 0x%llx\n", s, resp[4],
		sTmrSize, (unsigned long long)TMR_OFFSET);
	if (resp[4] == 0 || sTmrSize > TMR_MAX) {
		report("%s: TMR size out of range (0 < size <= 0x%x)\n", s, TMR_MAX);
		return false;
	}

	/* psp_tmr_load: not skipped since boot_time_tmr = false (PSP:1100-1124) */
	s = "S1.tmr";
	uint64 tmrMc = g->fbStart + TMR_OFFSET;
	uint64 tmrPa = tmrMc - g->fbStart + g->fbOffset;	/* amdgpu_gmc_vram_mc2pa, amdgpu_gmc.c:1301-1304 */
	memset(cmd, 0, sizeof(cmd));
	cmd[CMDB_CMD_ID / 4] = GFX_CMD_SETUP_TMR;			/* PSP:994-1017 */
	cmd[CMDB_CMD / 4 + 0] = (uint32)tmrMc;
	cmd[CMDB_CMD / 4 + 1] = (uint32)(tmrMc >> 32);
	cmd[CMDB_CMD / 4 + 2] = sTmrSize;
	cmd[CMDB_CMD / 4 + 3] = TMR_FLAG_VIRT_PHY;
	cmd[CMDB_CMD / 4 + 4] = (uint32)tmrPa;
	cmd[CMDB_CMD / 4 + 5] = (uint32)(tmrPa >> 32);
	report("%s: TMR MC 0x%llx phys 0x%llx size 0x%x\n", s,
		(unsigned long long)tmrMc, (unsigned long long)tmrPa, sTmrSize);
	if (!psp_submit(s, g, cmd, resp))
		return false;

	/*
	 * psp_load_non_psp_fw (PSP:3972-4057): the SMU step is a no-op (no SMC
	 * ucode on this APU, PSP:3915); of the ucode list we load only DMCUB.
	 */
	s = "S1.load_ip_fw";
	uint64 fwMc = carve_mc(g, PSP_FWBUF_OFF);
	memset(cmd, 0, sizeof(cmd));
	cmd[CMDB_CMD_ID / 4] = GFX_CMD_LOAD_IP_FW;			/* PSP:3837-3853 */
	cmd[CMDB_CMD / 4 + 0] = (uint32)fwMc;
	cmd[CMDB_CMD / 4 + 1] = (uint32)(fwMc >> 32);
	cmd[CMDB_CMD / 4 + 2] = sFwInstBytes;
	cmd[CMDB_CMD / 4 + 3] = GFX_FW_TYPE_DMUB;
	if (!psp_submit(s, g, cmd, resp))
		return false;
	report("%s: DMCUB loaded by the PSP at TMR address 0x%08x_%08x"
		" (resp.fw_addr, PSP:957-960)\n", s, resp[3], resp[2]);
	return true;
}

/*
 * dmub_srv_fb_cmd_queue + fb_cmd_execute + wait_for_idle + cmd_get_response
 * (SRV:998-1044, 1157-1181, 1478-1489; DCS:188-240, 319-353).
 */
static bool
dmub_submit(const char* s, const uint32 cmd[16], uint32 reply[16])
{
	uint32 rptr = rd(DMCUB_INBOX1_RPTR), v;
	bigtime_t dt;
	if (rptr > RB_SIZE || sWptr > RB_SIZE) {	/* SRV:1007-1010 */
		report("%s: HW_FAILURE: rptr 0x%x wptr 0x%x\n", s, rptr, sWptr);
		return false;
	}
	if ((sWptr + RB_CMD_SIZE) % RB_SIZE == rptr) {	/* dmub_rb_full, CMD:8155-8166 */
		report("%s: QUEUE_FULL\n", s);
		return false;
	}
	/* dmub_rb_push_front, CMD:8176-8199 */
	volatile uint32* slot = carve(sRegion[W_MAIL].base + sWptr);
	for (int i = 0; i < 16; i++)
		slot[i] = cmd[i];
	report("%s: queued header 0x%08x at inbox1+0x%x\n", s, cmd[0], sWptr);
	sWptr = (sWptr + RB_CMD_SIZE) % RB_SIZE;
	/* dmub_rb_flush_pending: read the queued entry back, SRV:1035-1037 */
	uint32 bad = 0;
	for (int i = 0; i < 16; i++)
		bad += slot[i] != cmd[i];
	if (bad) {
		report("%s: inbox1 read back MISMATCH (%u dwords)\n", s, bad);
		return false;
	}
	WR(s, DMCUB_INBOX1_WPTR, sWptr, "SRV:1039, D31:263-266");
	if (sWriteFault)
		return false;
	bool ok = poll_reg(DMCUB_INBOX1_RPTR, ~0u, sWptr, CMD_WAIT_US, &v, &dt);
	report_poll(s, "INBOX1_RPTR == WPTR", ok, dt, v, "SRV:1157-1181");
	if (!ok || v > RB_SIZE)	/* SRV:1580-1581 */
		return false;
	/* dmub_rb_get_return_data, CMD:8393-8402 */
	volatile uint32* r = carve(sRegion[W_MAIL].base
		+ (v == 0 ? RB_SIZE - RB_CMD_SIZE : v - RB_CMD_SIZE));
	for (int i = 0; i < 16; i++)
		reply[i] = r[i];
	report("%s: reply %08x %08x %08x %08x %08x\n", s, reply[0], reply[1],
		reply[2], reply[3], reply[4]);
	return true;
}

/* stop: hold the DMCUB in reset if we touched it, destroy our PSP ring */
static status_t
fail(const char* s, status_t st)
{
	report("%s: FAILED (no retry)\n", s);
	if (sDmcubTouched)
		hold_reset(s);
	if (sRingCreated)
		psp_ring_stop(s);
	return st;
}

static status_t
load_sequence(void)
{
	struct p1a_gate g;
	uint32 v;
	bigtime_t dt;
	const char* s;
	report("--- load requested\n");
	if (!sAllowed) {
		report("load refused: load-time checks failed\n");
		return B_NOT_ALLOWED;
	}
	/* S0: re-check everything right before the first write */
	if (!run_checks(&g)) {
		report("S0: load refused: checks failed now (nothing written)\n");
		return B_NOT_ALLOWED;
	}
	dump_state("S0.before");

	/* S1: PSP loads the DMCUB firmware into the TMR (DEV:2481, before DM, DEV:2485) */
	if (!psp_load_dmcub(&g) || sWriteFault)
		return fail("S1", B_IO_ERROR);
	dump_state("S1.after");

	/* S2: dm_dmub_hw_init (ADM:163-305) */
	sDmcubTouched = true;
	dcn31_reset("S2.hw_reset");				/* ADM:209-212, SRV:971-996 */
	/* PSP load: no inst_const copy, no backdoor (ADM:229-237, 265-267) */
	bool ok = true;
	if (sBssSize)							/* ADM:239-241 */
		ok &= fill_region("S2.copy", W_BSS, sBss, sBssSize);
	else
		report("S2.copy: bss_data_bytes 0: no bss copy (ADM:239)\n");
	ok &= fill_region("S2.copy", W_VBIOS, sVbios, sVbiosSize);	/* :244-245 */
	ok &= fill_region("S2.clear", W_MAIL, NULL, fb_size(W_MAIL));	/* :248-249 */
	ok &= fill_region("S2.clear", W_TRACE, NULL, fb_size(W_TRACE));	/* :251-252 */
	ok &= fill_region("S2.clear", W_STATE, NULL, fb_size(W_STATE));	/* :254-255 */
	ok &= fill_region("S2.clear", W_SHARED, NULL, fb_size(W_SHARED));	/* :257-258 */
	if (!ok || sWriteFault)
		return fail("S2", B_IO_ERROR);

	/* dmub_srv_hw_init (ADM:298, SRV:802-969), load_inst_const = false */
	dcn31_reset("S2.hw_init.reset");				/* SRV:840-841 */
	struct window cw3 = { carve_mc(&g, sRegion[W_VBIOS].base), CW3_BASE,	/* SRV:876-905 */
		CW3_BASE + fb_size(W_VBIOS) };
	struct window cw4 = { carve_mc(&g, sRegion[W_MAIL].base), CW4_BASE,
		CW4_BASE + fb_size(W_MAIL) };
	struct window cw5 = { carve_mc(&g, sRegion[W_TRACE].base), CW5_BASE,
		CW5_BASE + fb_size(W_TRACE) };
	struct window cw6 = { carve_mc(&g, sRegion[W_STATE].base), CW6_BASE,
		CW6_BASE + fb_size(W_STATE) };
	uint32 inbox1Base = cw4.base, inbox1Top = cw4.base + RB_SIZE;	/* SRV:891-894 */
	uint32 outbox1Base = inbox1Top, outbox1Top = inbox1Top + RB_SIZE;
	uint32 outbox0Base = REGION5_BASE + TRACE_ENTRY_OFFSET;		/* SRV:900-901 */
	uint32 outbox0Top = outbox0Base + fb_size(W_TRACE) - TRACE_ENTRY_OFFSET;
	/* SRV:857-870: no flush and no backdoor_load when load_inst_const is false */

	/* dmub_dcn31_setup_windows (SRV:921-922, D31:190-244); CW3-6 = MC address */
	s = "S2.windows";
	WR(s, DMCUB_CW_OFFSET(3), (uint32)cw3.offset, "D31:204");
	WR(s, DMCUB_CW_OFFSET(3) + 4, (uint32)(cw3.offset >> 32), "D31:205 CW3_OFFSET_HIGH");
	WR(s, DMCUB_CW_BASE(3), cw3.base, "D31:206");
	WR(s, DMCUB_CW_TOP(3), (cw3.top & WIN_TOP_MASK) | WIN_ENABLE, "D31:207-209");
	WR(s, DMCUB_CW_OFFSET(4), (uint32)cw4.offset, "D31:213");
	WR(s, DMCUB_CW_OFFSET(4) + 4, (uint32)(cw4.offset >> 32), "D31:214 CW4_OFFSET_HIGH");
	WR(s, DMCUB_CW_BASE(4), cw4.base, "D31:215");
	WR(s, DMCUB_CW_TOP(4), (cw4.top & WIN_TOP_MASK) | WIN_ENABLE, "D31:216-218");
	WR(s, DMCUB_CW_OFFSET(5), (uint32)cw5.offset, "D31:222");
	WR(s, DMCUB_CW_OFFSET(5) + 4, (uint32)(cw5.offset >> 32), "D31:223 CW5_OFFSET_HIGH");
	WR(s, DMCUB_CW_BASE(5), cw5.base, "D31:224");
	WR(s, DMCUB_CW_TOP(5), (cw5.top & WIN_TOP_MASK) | WIN_ENABLE, "D31:225-227");
	WR(s, DMCUB_REGION5_OFFSET, (uint32)cw5.offset, "D31:229");
	WR(s, DMCUB_REGION5_OFFSET_HIGH, (uint32)(cw5.offset >> 32), "D31:230");
	WR(s, DMCUB_REGION5_TOP_ADDRESS,
		((cw5.top - cw5.base - 1) & WIN_TOP_MASK) | WIN_ENABLE, "D31:231-234");
	WR(s, DMCUB_CW_OFFSET(6), (uint32)cw6.offset, "D31:238");
	WR(s, DMCUB_CW_OFFSET(6) + 4, (uint32)(cw6.offset >> 32), "D31:239 CW6_OFFSET_HIGH");
	WR(s, DMCUB_CW_BASE(6), cw6.base, "D31:240");
	WR(s, DMCUB_CW_TOP(6), (cw6.top & WIN_TOP_MASK) | WIN_ENABLE, "D31:241-243");

	s = "S2.mailbox";
	WR(s, DMCUB_OUTBOX0_BASE_ADDRESS, outbox0Base, "SRV:924-925, D31:401");
	WR(s, DMCUB_OUTBOX0_SIZE, outbox0Top - outbox0Base, "D31:403");
	WR(s, DMCUB_INBOX1_BASE_ADDRESS, inbox1Base, "SRV:927-928, D31:249");
	WR(s, DMCUB_INBOX1_SIZE, inbox1Top - inbox1Base, "D31:250");
	WR(s, DMCUB_OUTBOX1_BASE_ADDRESS, outbox1Base, "SRV:929-930, D31:271");
	WR(s, DMCUB_OUTBOX1_SIZE, outbox1Top - outbox1Base, "D31:272");

	/*
	 * dmub_dcn31_enable_dmub_boot_options (SRV:955-956, D31:371-388) with
	 * DCN 3.1.4 hw_params, identical for PSP and direct load: APU
	 * (dcn314_resource.c:2018) with 4 DPIA (:2287), disable_dpia 0 ->
	 * dpia_supported=1 (bit 9) and enable_dpia=1 (bit 7); usb4_bw_alloc_support
	 * only for DCN >= 4.2 (amdgpu_dm.c:628-633) -> disable_dpia_bw_allocation=1
	 * (bit 27); every other field 0 (ADM:261, 274-296). Bit layout
	 * CMD:1222-1255, value checked with gcc: 0x08000280.
	 */
	s = "S2.boot_options";
	WR(s, DMCUB_SCRATCH(14), 0x08000280,
		"D31:371-387 enable_dpia|dpia_supported|disable_dpia_bw_allocation");
	/* skip_dmub_panel_power_sequence(false) (SRV:958-960, D31:390-396) */
	UPD(s, DMCUB_SCRATCH(14), BOOT_SKIP_PANEL_SEQ, 0, "D31:393-395 skip_phy_init_panel_sequence=0");
	if (sWriteFault)
		return fail(s, B_IO_ERROR);

	/* dmub_dcn31_reset_release (SRV:962-963, D31:149-155); psp_version 0 (no DMCU, ADM:269-270) */
	s = "S2.release";
	UPD(s, MMHUBBUB_SOFT_RESET, DMUIF_SOFT_RESET, 0, "D31:151 DMUIF_SOFT_RESET=0");
	WR(s, DMCUB_SCRATCH(15), 0, "D31:152 psp_version & 0x001100ff");
	UPD(s, DMCUB_CNTL, CNTL_ENABLE | CNTL_TRACEPORT_EN,
		CNTL_ENABLE | CNTL_TRACEPORT_EN, "D31:153 ENABLE=1 TRACEPORT_EN=1");
	UPD(s, DMCUB_CNTL2, CNTL2_SOFT_RESET, 0, "D31:154 SOFT_RESET=0");
	if (sWriteFault)
		return fail(s, B_IO_ERROR);

	/* S3: dmub_srv_wait_for_auto_load; a timeout is only a warning (ADM:305-307) */
	ok = poll_reg(DMCUB_SCRATCH(0), BOOT_DAL_FW | BOOT_MAILBOX_RDY,
		BOOT_DAL_FW | BOOT_MAILBOX_RDY, AUTOLOAD_WAIT_US, &v, &dt);
	report_poll("S3.auto_load", "SCRATCH0 dal_fw && mailbox_rdy", ok, dt, v,
		"SRV:1075-1098; Linux waits 100000 us and only warns, ADM:305-307");
	bool dalFw = (v & BOOT_DAL_FW) != 0;
	dump_state("S3");
	if (!(v & BOOT_MAILBOX_RDY))
		return fail("S3 (mailbox_rdy never set)", B_TIMED_OUT);
	if (!ok)
		report("S3: WARNING: dal_fw=0 with mailbox_rdy=1; continuing as Linux does,"
			" the inbox round trip decides\n");

	/* S4: DMUB_CMD__NULL, header all zero (CMD:1905, 2125-2134) */
	uint32 cmd[16] = { 0 }, reply[16];
	cmd[0] = CMD_NULL;
	if (!dmub_submit("S4.null", cmd, reply))
		return fail("S4", B_TIMED_OUT);

	/*
	 * S5: DMUB_CMD__QUERY_FEATURE_CAPS as dc_dmub_srv_query_caps_cmd
	 * (DCS:565-583, sent at init by dcn31_hwseq.c:277): type 6, sub_type 0,
	 * ret_status 1, payload_bytes 14 -> header 0x0e010006 (CMD:2125-2134).
	 */
	memset(cmd, 0, sizeof(cmd));
	cmd[0] = CMD_QUERY_FEATURE_CAPS | 1u << 16 | FEATURE_CAPS_SIZE << 24;
	if (!dmub_submit("S5.query_caps", cmd, reply))
		return fail("S5", B_TIMED_OUT);
	const uint8* c = (const uint8*)&reply[1];	/* struct dmub_feature_caps, CMD:833-846 */
	report("S5.query_caps: reply type %u ret_status %u payload %u; psr %u"
		" fw_assisted_mclk_switch_ver %u subvp_psr %u gecc %u replay %u"
		" abm_aux_backlight %u lsdma %u (Linux copies these if ret_status == 0,"
		" DCS:578-582)\n", reply[0] & 0xff, (reply[0] >> 16) & 1,
		(reply[0] >> 24) & 0x3f, c[0], c[1], c[6], c[7], c[8], c[12], c[13]);

	/* S6: firmware state (SRV:907) and the scanout gate again */
	volatile uint32* fs = carve(sRegion[W_STATE].base + FW_STATE_OFFSET);
	report("S6: fw_state+0x300: %08x %08x %08x %08x %08x %08x %08x %08x\n", fs[0],
		fs[1], fs[2], fs[3], fs[4], fs[5], fs[6], fs[7]);
	dump_state("S6");
	bool gate = p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g);
	report("S6: DMUB up: %s; firmware ucode_version 0x%08x; scanout %s;"
		" load DONE (%d register writes; PSP ring stays until unload)\n",
		dalFw ? "dal_fw=1" : "dal_fw=0 but mailbox_rdy=1 and NULL + QUERY_FEATURE_CAPS"
			" round trip ok", sUcodeVersion,
		gate ? "unchanged (gate PASS)" : "CHANGED (gate FAIL)", sWrites);
	return B_OK;
}

static status_t
do_load(void)
{
	if (atomic_test_and_set(&sState, LOADING, IDLE) != IDLE) {
		report("load refused: already ran (no retry; reboot to start over)\n");
		return B_BUSY;
	}
	status_t st = load_sequence();
	/* a refusal before the first write may be retried */
	atomic_set(&sState, st == B_OK ? LOADED : sWrites == 0 ? IDLE : FAILED);
	return st;
}

/* ---- driver hooks ---- */

static void
free_all(void)
{
	if (sCarveArea >= 0)
		delete_area(sCarveArea);
	if (sMmioArea >= 0)
		delete_area(sMmioArea);
	sCarveArea = sMmioArea = -1;
	sCarve = NULL;
	sMmio = NULL;
	free(sFw);
	free(sVbios);
	free(sToc);
	sFw = sVbios = sToc = NULL;
	if (sPci != NULL)
		put_module(B_PCI_MODULE_NAME);
	sPci = NULL;
}

static bool
find_gpu(pci_info* info)
{
	for (int32 i = 0; sPci->get_nth_pci_info(i, info) == B_OK; i++) {
		if (info->vendor_id == 0x1002
			&& (info->device_id == 0x1900 || info->device_id == 0x15bf)
			&& info->class_base == PCI_display)
			return true;
	}
	return false;
}

status_t
init_hardware(void)
{
	pci_info info;
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPci) != B_OK)
		return B_ERROR;
	bool found = find_gpu(&info);
	put_module(B_PCI_MODULE_NAME);
	sPci = NULL;
	return found ? B_OK : B_ERROR;
}

status_t
init_driver(void)
{
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPci) != B_OK) {
		sPci = NULL;
		return B_ERROR;
	}
	if (!find_gpu(&sInfo)) {
		free_all();
		return B_ERROR;
	}
	report("GPU %04x:%04x rev %02x at %u:%u:%u (load is read-only)\n",
		sInfo.vendor_id, sInfo.device_id, sInfo.revision, sInfo.bus,
		sInfo.device, sInfo.function);

	uint32 bar5 = sInfo.u.h0.base_registers[5] & PCI_address_memory_32_mask;
	uint32 bar5Size = sInfo.u.h0.base_register_sizes[5];
	sBar0 = (uint64)sInfo.u.h0.base_registers[1] << 32
		| (sInfo.u.h0.base_registers[0] & PCI_address_memory_32_mask);
	sBar0Size = (uint64)sInfo.u.h0.base_register_sizes[1] << 32
		| sInfo.u.h0.base_register_sizes[0];
	report("BAR0 0x%llx size 0x%llx, BAR5 0x%x size 0x%x\n",
		(unsigned long long)sBar0, (unsigned long long)sBar0Size, bar5, bar5Size);
	if (bar5 == 0 || bar5Size < P1A_MMIO_NEEDED) {
		report("BAR5 unusable; load REFUSED\n");
		return B_OK;
	}
	void* virt;
	sMmioArea = map_physical_memory(DRIVER_NAME " mmio", bar5, bar5Size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (sMmioArea < 0) {
		report("map BAR5: %s; load REFUSED\n", strerror(sMmioArea));
		return B_OK;
	}
	sMmio = virt;
	/*
	 * DMUB buffers go through the carve-out's system-physical alias, as
	 * Linux does on an x86_64 APU (aper_base = FB_OFFSET << 24,
	 * gmc_v11_0.c:704-707; mapped by ioremap_wc, amdgpu_ttm.c:2184), never
	 * through BAR0/HDP. Mapped uncached: every write reaches DRAM in order
	 * and every read-back comes from DRAM.
	 */
	uint32 fbBase = rd(MMMC_VM_FB_LOCATION_BASE), fbTop = rd(MMMC_VM_FB_LOCATION_TOP);
	uint32 fbOff = rd(MMMC_VM_FB_OFFSET);
	uint64 vram = ((uint64)(fbTop & 0xffffff) << 24 | 0xffffff)
		- ((uint64)(fbBase & 0xffffff) << 24) + 1;
	sCarvePhys = (uint64)(fbOff & 0xffffff) << 24;
	if (fbBase == 0xffffffff || fbTop == 0xffffffff || fbOff == 0xffffffff
		|| sCarvePhys == 0 || (fbTop & 0xffffff) < (fbBase & 0xffffff)
		|| CARVE_OFFSET + CARVE_MAP > vram) {
		report("carve-out: MMHUB FB_OFFSET 0x%08x / aperture unusable or bo"
			" past VRAM; load REFUSED\n", fbOff);
		sCarvePhys = 0;
	} else {
		sCarvePhys += CARVE_OFFSET;
		sCarveArea = map_physical_memory(DRIVER_NAME " carve-out", sCarvePhys,
			CARVE_MAP, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
		if (sCarveArea >= 0)
			sCarve = virt;
		report("carve-out: FB_OFFSET 0x%08x -> bo phys 0x%llx (VRAM 0x%llx,"
			" 0x%llx bytes of 0x%llx VRAM) uncached: %s\n", fbOff,
			(unsigned long long)sCarvePhys, (unsigned long long)CARVE_OFFSET,
			(unsigned long long)CARVE_MAP, (unsigned long long)vram,
			sCarveArea >= 0 ? "mapped" : strerror(sCarveArea));
	}

	struct frame_buffer_boot_info* fb = get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	if (fb != NULL)
		report("boot frame buffer: phys 0x%lx %dx%d depth %d bytes_per_row %d\n",
			(unsigned long)fb->physical_frame_buffer, (int)fb->width,
			(int)fb->height, (int)fb->depth, (int)fb->bytes_per_row);
	sHaikuOff = p1a_haiku_vram_offset(rd, report, sBar0, sBar0Size,
		fb != NULL ? fb->physical_frame_buffer : 0);

	bool fw = load_firmware();
	bool vbios = load_vbios();
	bool toc = load_toc();
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	if (fw && vbios && toc) {
		calc_regions();
		sAllowed = run_checks(&g);
		report_regions(&g);
	} else
		report("firmware, PSP TOC or VBIOS missing\n");
	report("load %s (write \"load\" to /dev/" DEVICE_NAME ")\n",
		sAllowed ? "ALLOWED" : "REFUSED");
	return B_OK;
}

void
uninit_driver(void)
{
	/*
	 * Do not leave the PSP pointing at our ring after we are gone
	 * (psp_v13_0_4_ring_stop, P4:192-221; Linux psp_hw_fini -> ring_destroy).
	 * The DMCUB itself cannot be brought back to the VBIOS state (reboot).
	 */
	if (sRingCreated && sMmio != NULL)
		psp_ring_stop("unload");
	free_all();
}

static status_t
p1b_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}

static status_t
p1b_close(void* cookie)
{
	return B_OK;
}

static status_t
p1b_free(void* cookie)
{
	return B_OK;
}

static status_t
p1b_control(void* cookie, uint32 op, void* arg, size_t len)
{
	return B_DEV_INVALID_IOCTL;
}

static status_t
p1b_read(void* cookie, off_t pos, void* buf, size_t* len)
{
	/* the report only grows, so bytes below sReportLen never change */
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sReportLock);
	size_t total = sReportLen;
	release_spinlock(&sReportLock);
	restore_interrupts(cs);
	if (pos < 0 || (size_t)pos >= total) {
		*len = 0;
		return B_OK;
	}
	size_t n = total - pos;
	if (n > *len)
		n = *len;
	if (user_memcpy(buf, sReport + pos, n) != B_OK) {
		*len = 0;
		return B_BAD_ADDRESS;
	}
	*len = n;
	return B_OK;
}

static status_t
p1b_write(void* cookie, off_t pos, const void* buf, size_t* len)
{
	char cmd[16];
	size_t n = *len < sizeof(cmd) - 1 ? *len : sizeof(cmd) - 1;
	if (user_memcpy(cmd, buf, n) != B_OK) {
		*len = 0;
		return B_BAD_ADDRESS;
	}
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == ' '))
		cmd[--n] = '\0';
	if (strcmp(cmd, "load") != 0 || sMmio == NULL) {
		*len = 0;
		return B_BAD_VALUE;
	}
	status_t st = do_load();
	if (st != B_OK)
		*len = 0;
	return st;
}

static device_hooks sHooks = {
	p1b_open, p1b_close, p1b_free, p1b_control, p1b_read, p1b_write,
	NULL, NULL, NULL, NULL
};

const char**
publish_devices(void)
{
	return sDevices;
}

device_hooks*
find_device(const char* name)
{
	return strcmp(name, DEVICE_NAME) == 0 ? &sHooks : NULL;
}
