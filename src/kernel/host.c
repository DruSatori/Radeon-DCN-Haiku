/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * radeon_dcn (P1c.1): the host and the driver hooks. Loading is read-only:
 * find the GPU, map BAR5 and the carve-out alias, read the NBIO revision
 * strap, copy the VBIOS out of the ACPI VFCT table, read the DMUB firmware
 * and PSP TOC, run the P1a scanout gate and the read-only connector probe,
 * and report. It writes no register and no VRAM and starts no thread.
 * Publishes /dev/misc/radeon_dcn; read() returns the report; write() takes
 * one command (each writes to the GPU except selftest; at most one of
 * dmub/create per boot, no retry, reboot to start over):
 *   selftest  P1c.1c: worker, big stack, FPU wrapper; no GPU access
 *   dmub      P1c.1a: PSP loads the DMCUB (psp.c), then the vendored dmub_srv
 *             takes over (sw_init, hw_init, NULL + QUERY_FEATURE_CAPS);
 *             write gate = P1b's set (DMCUB, DMUIF reset, MP0 mailbox)
 *   create    P1c.1b: dc_create only (no dc_hardware_init); write gate = the
 *             3 MP1 SMU mailbox registers with allowlisted messages
 *   hwinit-dry P1c.2a: dmub, then create (each with its gate as above),
 *             then dc_hardware_init with GATE_DRY: every write dropped
 *             except create's 10 audio/HPD registers; DMUB commands are
 *             logged and never reach the DMCUB (DMCUB registers are closed)
 *   hwinit    P1c.2b: as hwinit-dry with dc_hardware_init's writes real
 *             (GATE_OPEN minus the deny list, trace.c), VBIOS golden init
 *             skipped, then 60 s of lit-path sampling
 *   detect    P1c.3: as hwinit, then dc_link_detect on each physical link
 *             under GATE_DDC (DDC/I2C engine only) and each sink's EDID,
 *             then the 60 s sampling (an HDMI sink is detected as DVI
 *             unless hdmi_mode, P1d plan 3)
 *   plan      P1d.1: as detect, then under GATE_PLAN (every write dropped
 *             and recorded with its old value; DMCUB and SMU mailbox closed):
 *             adopt_boot, set_mode ADOPT (dc_commit_streams with the
 *             seamless stream, then the plane on buffer A), one flip to B,
 *             flip status and vblank; the record classified as GATE_COMMIT
 *             would; then the 60 s sampling
 *   plan-full P1d.1 second boot: as plan without the seamless flag (the
 *             full modeset DC would run), every write dropped as in plan
 *   storm     P1c.1c 2-3, opt-in: as plan up to DML validate, quiet and under
 *             a 1 kHz xmm-clobbering timer on every CPU; no set_mode
 *   commit <s> P1d.2: as detect, then the real dc_commit_streams of the
 *             seamless stream, no plane, under GATE_COMMIT (trace.c); then
 *             <s> seconds of sampling. No unload afterwards (reboot)
 *   plane <s> P1d.3: as detect, then buffer A <- GOP copy + static marker
 *             (scanout.c), a dead-man timer armed for <s> s, then commit as
 *             above plus the plane add on A, dc_post_update_surfaces_to_stream
 *             and CRC on (GATE_COMMIT with the plane budget after
 *             DCN_STAGE_PLANE); sampling until the timer writes HUBP0 back to
 *             the GOP surface (P1a mechanism), then no DC call until reboot
 *   flips <s> P1d.4 (5..600): as plane with B filled too, then from t+3 s a
 *             60 Hz vsync flip loop A/B (set_surface, polled completion) with a
 *             grey bar stepping 8 px per flip (drawn off screen); the loop
 *             reverts 1 s before the deadline (the timer is the backstop)
 *   soak <s>  P1d.5 (70..600): as flips with A static until the last 61 s
 *   plan-adopt P2a.2a: as plan with the plane on the adopted GOP surface
 *             (variant S), ADOPT | NO_CRC, no flip
 *   adopt <s> P2a.2b (1..3600): the graphics node's bring-up (cmd_adopt), then
 *             a sampler thread for <s> s; the command returns after the commit
 * At load, a register-only adopt_boot reports the lit mode and surface.
 * P2a.0: when the load-time checks pass, also publishes
 * /dev/graphics/radeon_dcn_<bus><dev><fn> for app_server with the ioctls of
 * the EFI framebuffer driver (signature framebuffer.accelerant, VESA_GET_
 * PRIVATE_DATA, VESA_CLONE_FRAME_BUFFER, VESA_GET_DEVICE_NAME). The first
 * VESA_GET_PRIVATE_DATA runs the bring-up once (rdcn_bringup: detect, then
 * set_mode ADOPT with the plane on the GOP surface, no CRC, under
 * GATE_COMMIT; the gate is closed after it); exclusive with the commands
 * above. Settings ~/config/settings/kernel/drivers/radeon_dcn: disabled,
 * fail_at <step>, stop_after <step|none>, framebuffer_accelerant, gpu3d_user_dma (step 10: SUBMIT on engine DMA,
 * default on, false turns it off; D15), gpu3d_user_compute (step 13: the compute ring and SUBMIT on engine COMPUTE,
 * default off until the C5 hostile suite, D19), gpu3d_debug (the dev commands of kDebugCmds), gfx_bringup (3D S0-S9, psp.c, gfx.c;
 * the dev command ih prints the IH counters, read only; after S0-S9 passed the CP gfx ring 0 and
 * SDMA0 queue 0 stay live, gpu3d-ring <n> runs n WRITE_DATA-IB + fence jobs on each, and the 3D node
 * /dev/gpu/radeon_dcn_<bus><dev><fn> is published, gpu3d_dev.c).
 * P2a.5: the signature is radeon_dcn.accelerant (framebuffer_accelerant true:
 * framebuffer.accelerant as in P2a.4); RDCN_GET_RETRACE_SEM gives the caller's
 * team a semaphore that a read-only poller thread releases once per frame.
 * P2b.0 (docs/AMDGPU-P2B-PLAN.md 2.3, 2.10), on the graphics bring-up (run
 * here if app_server has not): validate <head> (the EDID list through DC +
 * DML, no write), plan-modeset <head> <native|off|WxH@Hz> (the head's slot
 * filled with the test pattern, then the full modeset or stream-off under
 * GATE_PLAN). P2b.3b: modeset 1 <native|WxH@Hz> <s> (1..600) under
 * GATE_MODESET, then a thread steps the pattern's motion bar and turns head 1
 * off after <s> s (the dead-man); stream-off 1. P2b.6: modeset 0 native <s>,
 * the lit head's front-end rebuild, then <s> s of read-only sampling. P2b.7:
 * modeset 0 WxH@Hz <s> (the native geometry), the lit link reprogrammed, the
 * hold, then the return to native and a 5 s hold, in one command.
 * P2b.9 (accelerant): RDCN_GET_MODES (head 0's list, built once: the sink's
 * EDID list of the modes setting, cut to what the machine runs now, native
 * first) and RDCN_SET_MODE (the sink's range, then rdcn_modeset head 0, no
 * hold, no return); both and the head commands share one command lock
 * (B_BUSY to the loser).
 * P2c.0b (docs/AMDGPU-P2C-PLAN.md 2.1-2.7): head 0's hardware cursor behind the
 * setting hw_cursor (default false): RDCN_CURSOR_SET/MOVE/RESET, the machine's
 * quiesce/rearm, the dev commands cursor off|shape <n>|move <x> <y>, settings
 * cursor_tint and fail_at cursor|cursor-verify|cursor-move, GATE_CURSOR. P2c.0b
 * built it with RDCN_CURSOR_LIVE 0 (no cursor write reachable). P2c.1:
 * cursor-plan <n> <x> <y> [<hx> <hy>] runs the three cursor calls into DC
 * under GATE_PLAN only (every write dropped), never GATE_CURSOR. P2c.2
 * (RDCN_CURSOR_LIVE 1, every call still behind hw_cursor): cursor on <s> (the
 * test arrow at the centre, a scripted path with a read-back verify per move,
 * then off from its thread: the dead-man); modeset 0 WxH@Hz <s> cursor-plans
 * (the 8 dry plans at that mode at the end of the hold, before the return).
 * P2c.3: setting hw_cursor dev (dev only, default off) runs the kernel cursor
 * path for the dev commands while RDCN_CURSOR_RESET/SET/MOVE stay refused, so
 * app_server keeps the software cursor on radeon_dcn.accelerant (the retrace
 * poller runs); dev commands cursor shape <16|32|64|128>, alpha, cross, at
 * <x> <y> (unclamped), hide, flip <s>, cursor-test <hz> <s> (the latency
 * histogram).
 * P3.1a (docs/AMDGPU-P3-PLAN.md 2.1): DPMS through the machine (rdcn_ms_dpms):
 * VESA_GET_DPMS_MODE / VESA_SET_DPMS_MODE on the graphics node (head 0) and the
 * shared tail, behind the setting dpms (default false: no capabilities, the
 * accelerant offers no DPMS hook); dev commands dpms <head> on|standby|suspend|off
 * [<s>] (head 0 off needs <s>: the auto-ON dead-man) and plan-dpms <head> off|on
 * (GATE_PLAN, the head-0 off classified in the poweroff scope); fail_at
 * dpms-off|dpms-on. P3.1b: the poweroff scope frozen from the dry plans
 * (tests/fixtures/p3-dpms-*-plan.txt), a real head-0 off allowed (RDCN_REAL_HEAD0_OFF), with head
 * 1 live too since P3.3c (DC's timing sync off).
 * P3.2a (docs/AMDGPU-P3-PLAN.md 2.2): behind the setting hotplug (default false: no thread), an HPD
 * poller on the HDMI/DVI links (hpd_poll_ms, 3 equal samples), a due change rescanned (detect under
 * GATE_DDC, EDID hash) and handed to rdcn_ms_hotplug (decision 6), the head-0 list, the tail and
 * RDCN_GET_HOTPLUG_SEM's semaphore updated; a drop while the head sleeps waits for its wake (R4);
 * fail_at rescan; hotplug_links masks the polled links (bit = link, not head: for
 * unwatched runs leave out head 0's, so 2 with head 0 on link 0, 1 with head 0 on link 1).
 * Head 1 only on an HDMI/DVI link (R17). Dev commands hpd force <link>
 * on|off|auto (DC's and the poller's sense read) and plan-detect <link> (GATE_PLAN, P3.2b).
 * P3.3a (docs/AMDGPU-P3-PLAN.md 2.3, decisions 8-10, 12): setting head1_node (default false: no
 * second node, the P3.2 behaviour) publishes graphics/<name>_1 while head 1's link has a sink (the
 * hotplug poller's view, so hotplug true; devfs_rescan_driver from the poller thread). Its cookie
 * routes every accelerant ioctl to head 1: its own shared info and tail, its slot as the frame
 * buffer (filled black for an app-driven mode), its list (rdcn_ms_list head 1), SET (list-match),
 * DPMS, a retrace semaphore of its own poller (OTG1); no hardware cursor (decision 10). With the
 * node on, a head-0 SET other than the live mode is refused while head 1 is live (decision 12).
 * P3.3d: a hotplug relight keeps head 1's slot (decision 21, no refill); the node stays published
 * while a client holds it open, the head absent (tail sink 0), until the last close (decision 22).
 * P3.4c: the last close of the head-1 node (a client's exit or its team's death) with head 1 lit
 * by a node SET: the poller turns head 1 off as stream-off 1 does (head1_close_off); fail_at
 * close-off.
 * After each: the write trace (refused writes per register) and the state.
 * /dev/misc/radeon_dcn_trace reads back every kept write (trace_read).
 *
 * Reused from driver/p1b (unchanged logic): the carve-out alias mapping
 * (p1b init_driver), the VFCT parse (p1b load_vbios), the report buffer.
 */
#include "host.h"

#include <ACPI.h>
#include <Drivers.h>
#include <boot_item.h>
#include <driver_settings.h>
#include <frame_buffer_console.h>
#include <graphic_driver.h>

#include <edid.h>
/* vesa_info.h uses its enum tag as a type name (C++); C needs the typedef first */
typedef enum bios_type_enum bios_type_enum;
#include <vesa_info.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../include/p1a_gate.h"
#include "gate_cursor.h"
#include "hdcn_os.h"
#include "gate_modeset.h"
#include "modeset.h"
#include "rdcn_cursor.h"
#include "rdcn_ioctl.h"
#include "rdcn_dmode.h"
#include "rdcn_pattern.h"

#define EXPORT		__attribute__((visibility("default")))
#define REPORT_SIZE	(512 * 1024)	/* hwinit-dry / plan log DMUB timeouts and warnings */
/*
 * NBIO 7.7 RCC_STRAP0_RCC_DEV0_EPF0_STRAP0 (nbio_7_7_0_offset.h:3506-3507,
 * dword 0x15, BASE_IDX 2; NBIO seg2 0xd20 from this box's IP discovery),
 * STRAP_ATI_REV_ID_DEV0_F0 bits 27:24 (nbio_7_7_0_sh_mask.h:29844, 29852);
 * read by nbio_v7_7_get_rev_id (nbio_v7_7.c:38-47).
 */
#define NBIO_STRAP0		((0xd20 + 0x15) * 4)
#define STRAP_ATI_REV_ID(v)	(((v) >> 24) & 0xf)

/* the backend status codes restated in dcn_backend.h must equal Haiku's */
_Static_assert(B_UNSUPPORTED == (INT32_MIN + 0x6000 + 14), "B_UNSUPPORTED");
_Static_assert(B_NO_INIT == INT32_MIN + 13 && B_BUSY == INT32_MIN + 14
	&& B_NOT_ALLOWED == INT32_MIN + 15, "codes");
_Static_assert(B_BAD_VALUE == INT32_MIN + 5 && B_TIMED_OUT == INT32_MIN + 9, "codes");

/* private kernel API (vm/vm.h is C++; prototypes as at hrev60107 vm.h:111, :180) */
area_id vm_clone_area(team_id team, const char* name, void** address, uint32 addressSpec,
	uint32 protection, uint32 mapping, area_id sourceArea, bool kernel);
status_t _user_get_area_info(area_id area, area_info* info);
status_t devfs_rescan_driver(const char* driverName);	/* fs/devfs.h (private), P3.3a */

EXPORT int32 api_version = B_CUR_DRIVER_API_VERSION;

struct host gHost;

static pci_module_info* sPci;
static area_id sMmioArea = -1, sCarveArea = -1, sGfxArea = -1;
static uint64 sBar0, sBar0Size;
static struct dcn_backend* sBackend;
static int32 sCommandRan;
static bool sReady;
static int64 sHaikuOff = -1;
static spinlock sReportLock = B_SPINLOCK_INITIALIZER;
static char sReport[REPORT_SIZE];
static size_t sReportLen;
#define TRACE_DEVICE	DEVICE_NAME "_trace"
/* [2]: graphics, then the head-1 node (P3.3a) and gpu3d, no gap (rdcn_node_slots), and the end */
static const char* sDevices[] = { DEVICE_NAME, TRACE_DEVICE, NULL, NULL, NULL, NULL };
#define TRACE_COOKIE	((void*)1)
#define GFX_COOKIE	RDCN_GFX_COOKIE(0)
#define GFX1_COOKIE	RDCN_GFX_COOKIE(1)
/* P2a.5; settings framebuffer_accelerant true: the stock one, P2a.4 (plan 3.1 stage 1) */
static const char* sAccelerant = RDCN_ACCELERANT_NAME;
static uint64 sVramSize;	/* the carve-out (MMHUB FB aperture), for the device info */
#define GUARD_AREA	DRIVER_NAME " up"	/* outlives a reload of the add-on (plan 2.1) */
static char sGfxName[B_OS_NAME_LENGTH], sGfx1Name[B_OS_NAME_LENGTH];
static uint64 sFbPhys;		/* Haiku's boot frame buffer (frame_buffer_boot_info) */
static uint32 sFbW, sFbH, sFbBpr;	/* its size and bytes per row (P2b.9b fix B) */
static uint32 sStageSeq;
/* P1d.0: what the GOP left lit, read at load (adopt_boot on a PROBE backend) */
static dcn_mode sBootMode;
static dcn_surface sBootSurface;
static uint32 sBootConn;
static bool sBootAdopted;
static uint32 sPlaneSeq;	/* write seq at set_mode's plane add (DCN_STAGE_PLANE) */
static bool sCommitted;		/* a commit reached the hardware: never destroy the backend */
/* P1d.2 sampler: lit-path registers that must keep their load-time value (plan 6.3);
 * the DIG and HPD entries are instance 0's, moved to the lit link's at load */
static uint32 sSnapRegs[] = {
	0x13fa8, 0x13fac, 0x13fb0, 0x13fb4, 0x13fb8, 0x13fbc,	/* OTG0 H timing, V_TOTAL */
	0x13fd8, 0x13fdc, 0x14004,	/* OTG0 V_BLANK, V_SYNC_A, OTG_CONTROL */
	0x1552c, 0x155c4, 0x155c8,	/* lit DIG FE_CNTL, BE_CNTL, BE_EN_CNTL */
	0x14f50,			/* lit HPD DC_HPD_INT_STATUS (sense bit 1) */
};
enum { SNAP_FE = 9, SNAP_BE_EN = 11, SNAP_HPD = 12 };
/* P2b.7 (B6, B7): re-taken after each head-0 modeset (ms_publish); sSnapLoad keeps load time */
static uint32 sSnap[sizeof(sSnapRegs) / sizeof(sSnapRegs[0])], sSnapLoad[sizeof(sSnap) / 4];
static uint32 sLitFps = 60;	/* the lit head's nominal frame rate, for the samplers (+- 2) */
#define FE_STEREOSYNC	(1u << 8)	/* DIGn_DIG_FE_CNTL bit 8: P1d.2 leaves it 1 */
/* P1d.3 status registers the sampler reads (dcn_3_1_4_offset.h / _sh_mask.h) */
#define OPTC0_INPUT_GLOBAL_CONTROL	0x13e28	/* bit 10 OPTC_UNDERFLOW_OCCURRED_STATUS */
#define HUBP0_DCHUBP_CNTL		0x0eacc	/* bits 30:28 HUBP_UNDERFLOW_STATUS */
#define OTG0_CRC0_DATA_RG		0x140b4
#define OTG0_CRC0_DATA_B		0x140b8
#define CURSOR0_CONTROL			0x0ece0	/* bit 0 CURSOR_ENABLE */
#define SMU_C2PMSG_91			0x58a6c	/* SMU response, 1 = OK */
#define OTG0_FRAME_COUNT		0x14030	/* bits 23:0 */
#define OTG0_MASTER_UPDATE_LOCK		0x14128	/* bit 0; DC's pipe lock around each flip */
/* P1d.3 dead-man revert (plan 6.3): HUBP0 address at load (the GOP surface) */
static uint32 sGopHi, sGopLo;
static timer sRevertTimer;
static int32 sReverted;		/* the revert ran: no DC call after it until reboot */

/* backends linked into this add-on (plan 1.1 rule 2; native is #2, later) */
static const dcn_backend_ops* const kBackends[] = { &dcn_backend_dc };

void
report(const char* fmt, ...)
{
	static const char kTrunc[] = "...[truncated]\n";
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int len = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (len >= (int)sizeof(line))	/* scripts parse a line's last word: never lose it silently */
		memcpy(line + sizeof(line) - sizeof(kTrunc), kTrunc, sizeof(kTrunc));
	dprintf(DRIVER_NAME ": %s", line);
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sReportLock);
	size_t n = strlcpy(sReport + sReportLen, line, REPORT_SIZE - sReportLen);
	sReportLen += n < REPORT_SIZE - sReportLen ? n : REPORT_SIZE - 1 - sReportLen;
	release_spinlock(&sReportLock);
	restore_interrupts(cs);
}

static uint32
rd(uint32 byteOff)
{
	return host_rd32(&gHost, byteOff / 4);
}

static bigtime_t
now_ns(void)
{
	return system_time() * 1000;
}

/* the backend's read of the PMFW DPM clock table (dc_backend.c do_dpm_clocks), for GPU3D DEV_INFO */
static void
dpm_clocks(void* h, uint32 gfxMin, uint32 gfxMax, uint32 memMin, uint32 memMax)
{
	struct g3i_hw* g = &gHost.g3;
	g->gfx_min = gfxMin;
	g->mem_min = memMin;
	g->mem_max = memMax;
	g->gfx_max = gfxMax;	/* last: DEV_INFO switches to the DPM clocks on it */
	report("smu: PMFW DPM table: GFX %u-%u MHz, memory %u-%u MHz\n", gfxMin, gfxMax, memMin, memMax);
}

static uint32
le32(const uint8* p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

/* VBIOS from ACPI VFCT (p1b load_vbios; amdgpu_acpi_vfct_bios, BIO:470-520) */
static bool
load_vbios(void)
{
	acpi_module_info* acpi;
	void* table;
	bool ok = false;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK) {
		report("vfct: no ACPI module\n");
		return false;
	}
	if (acpi->get_table("VFCT", 1, &table) != B_OK || table == NULL) {
		report("vfct: no VFCT table\n");
		goto out;
	}
	const uint8* t = table;
	uint32 len = le32(t + 4);
	if (len < 0x4c) {
		report("vfct FAIL: too short\n");
		goto out;
	}
	for (uint32 off = le32(t + 0x34); off < len;) {
		const uint8* h = t + off;
		if (off + 0x1c > len)
			break;
		uint32 dev = le32(h + 4), func = le32(h + 8);
		uint32 vid = h[12] | h[13] << 8, did = h[14] | h[15] << 8;
		uint32 ilen = le32(h + 0x18);
		if ((uint64)off + 0x1c + ilen > len)
			break;
		off += 0x1c + ilen;
		if (ilen == 0 || vid != gHost.pci.vendor_id || did != gHost.pci.device_id
			|| dev != gHost.pci.device || func != gHost.pci.function)
			continue;
		const uint8* b = h + 0x1c;
		uint32 hs = ilen >= 0x4a ? (uint32)(b[0x48] | b[0x49] << 8) : 0;
		if (ilen < 0x49 || b[0] != 0x55 || b[1] != 0xaa || hs == 0 || hs + 8 > ilen
			|| memcmp(b + hs + 4, "ATOM", 4) != 0) {
			report("vfct FAIL: image is not an ATOM BIOS\n");
			goto out;
		}
		gHost.vbios = malloc(ilen);
		if (gHost.vbios == NULL)
			goto out;
		memcpy(gHost.vbios, b, ilen);
		gHost.vbios_size = ilen;
		report("vfct: VBIOS 0x%x bytes, ATOM header at 0x%x\n", ilen, hs);
		ok = true;
		goto out;
	}
	report("vfct FAIL: no image for this GPU\n");
out:
	put_module(B_ACPI_MODULE_NAME);
	return ok;
}

static void
map_carve_out(void)
{
	uint32 fbBase = rd(MMMC_VM_FB_LOCATION_BASE), fbTop = rd(MMMC_VM_FB_LOCATION_TOP);
	uint32 fbOff = rd(MMMC_VM_FB_OFFSET);
	uint64 vram = ((uint64)(fbTop & 0xffffff) << 24 | 0xffffff)
		- ((uint64)(fbBase & 0xffffff) << 24) + 1;
	uint64 phys = (uint64)(fbOff & 0xffffff) << 24;
	void* virt;
	if (fbBase == 0xffffffff || fbTop == 0xffffffff || fbOff == 0xffffffff || phys == 0
		|| (fbTop & 0xffffff) < (fbBase & 0xffffff) || CARVE_OFFSET + CARVE_MAP > vram) {
		report("carve-out: MMHUB FB_OFFSET 0x%08x / aperture unusable\n", fbOff);
		return;
	}
	gHost.fb_mc_base = (uint64)(fbBase & 0xffffff) << 24;
	gHost.carve_phys = phys + CARVE_OFFSET;
	gHost.carve_vram_off = CARVE_OFFSET;
	gHost.carve_size = CARVE_MAP;
	gHost.vram_size = sVramSize = vram;
	/* same mapping as P1b: carve-out system-physical alias, uncached */
	sCarveArea = map_physical_memory(DRIVER_NAME " carve-out", gHost.carve_phys, CARVE_MAP,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&virt);
	if (sCarveArea >= 0) {
		gHost.carve = virt;
		carve_init(gHost.carve + DC_CARVE_OFF,
			gHost.fb_mc_base + CARVE_OFFSET + DC_CARVE_OFF, DC_CARVE_SIZE);
	}
	report("carve-out: FB_OFFSET 0x%08x -> phys 0x%llx (VRAM 0x%llx of 0x%llx) %s;"
		" DC slice VRAM 0x%llx + 0x%x\n", fbOff, (unsigned long long)gHost.carve_phys,
		(unsigned long long)CARVE_OFFSET, (unsigned long long)vram,
		sCarveArea >= 0 ? "mapped" : strerror(sCarveArea),
		(unsigned long long)(CARVE_OFFSET + DC_CARVE_OFF), DC_CARVE_SIZE);
	if (!gHost.gfx)
		return;
	/* 3D S1: the GFX staging window, same alias and attributes (psp.c checks its placement) */
	if (GFX_CARVE_OFFSET + GFX_CARVE_MAP <= vram)
		sGfxArea = map_physical_memory(DRIVER_NAME " gfx staging", phys + GFX_CARVE_OFFSET,
			GFX_CARVE_MAP, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (sGfxArea >= 0)
		gHost.gfx_carve = virt;
	report("carve-out: GFX staging window VRAM 0x%llx + 0x%llx %s\n",
		(unsigned long long)GFX_CARVE_OFFSET, (unsigned long long)GFX_CARVE_MAP,
		sGfxArea >= 0 ? "mapped" : "NOT mapped (3D path off)");
	gHost.gfx = sGfxArea >= 0;
}

static void
free_all(void)
{
	if (sBackend != NULL && !sCommitted)
		kBackends[0]->destroy(sBackend);
	else if (sBackend != NULL)	/* shortcut: leaks the DC; dc_destroy on a live pipe is P1f */
		report("unload: a commit ran; backend not destroyed\n");
	sBackend = NULL;
	worker_stop();
	if (sCarveArea >= 0)
		delete_area(sCarveArea);
	if (sGfxArea >= 0)
		delete_area(sGfxArea);
	if (sMmioArea >= 0)
		delete_area(sMmioArea);
	sCarveArea = sMmioArea = sGfxArea = -1;
	gHost.carve = gHost.gfx_carve = NULL;
	gHost.mmio = NULL;
	psp_free();
	free(gHost.vbios);
	gHost.vbios = NULL;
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

/*
 * P2a.0 bring-up state machine (plan 2.1): IDLE -> BUSY -> UP or FAILED, both
 * sticky (reboot to retry, as the one-command rule). The first caller runs
 * the steps in order; a caller during BUSY gets B_BUSY, a later one the
 * result. fail_at: that step fails (before it runs; commit: inside DC with
 * every write refused, plan 5 P2a.3); stop_after: no step after it runs
 * (none: no step at all) and the result is B_NOT_ALLOWED.
 */
enum { BU_IDLE, BU_BUSY, BU_UP, BU_FAILED };
enum { STEP_CHECKS, STEP_DMUB, STEP_CREATE, STEP_HWINIT, STEP_DETECT, STEP_COMMIT, STEP_COUNT };
static const char* const kStep[STEP_COUNT] = { "checks", "dmub", "create", "hwinit", "detect",
	"commit" };
struct bringup {
	int32 state;
	status_t result;
	int failAt, stopAfter;		/* step index; -1: none */
	status_t (*step)(struct bringup* b, int i, bool fail);
	const char* name;		/* log prefix */
};
static status_t bringup_step(struct bringup* b, int i, bool fail);
static struct bringup sBu = { BU_IDLE, B_NO_INIT, -1, STEP_COUNT - 1, bringup_step, "bring-up" };
static area_id sSharedArea = -1, sFbArea = -1;
static struct vesa_shared_info* sShared;
static void* sFb;		/* the kernel mapping of the GOP surface (sFbArea) */
/* P3.3a: the head-1 node's shared info and frame buffer (its slot), made at its first
 * VESA_GET_PRIVATE_DATA (head1_areas), kept on head 1's state by head1_sync */
static area_id sShared1Area = -1, sFb1Area = -1;
static struct vesa_shared_info* sShared1;
static bool sHead1Node;	/* setting head1_node (P3.3a, default false) */
/* P2b.0: the modeset machine (modeset.c); its steps are below rdcn_bringup */
static struct rdcn_ms sMs;
static const char* const kModes[] = { "native", "edid", "standard" };
static int sModes = RDCN_LIST_DEFAULT;	/* setting modes: the policy of the accelerant's list */
static bool sDpms;	/* setting dpms (P3.1a, default false): the VESA DPMS ioctls and hooks */
/* P3.2a settings: hotplug (default false: no HPD poller, the P3.1 behaviour), hpd_poll_ms (20..1000),
 * fail_at rescan (the first rescan fails before its detect) */
static bool sHotplug, sHpdFail;
static bool sCloseOffFail;	/* fail_at close-off (P3.4c): the first close-off fails before its stream-off */
static uint32 sHpdPollMs = 100;
static uint32 sHpdLinks = 3;	/* setting hotplug_links: the links the poller acts on (bit = link) */
/* DCN_DPMS_* -> the B_DPMS_* word */
static const uint32 kDpmsWord[] = { B_DPMS_ON, B_DPMS_STAND_BY, B_DPMS_SUSPEND, B_DPMS_OFF };
/*
 * P2b.9: the command lock of the head commands, RDCN_GET_MODES and RDCN_SET_MODE (their statics
 * and sMs's hold/return sequences). Not blocking: a dev hold runs up to 600 s, and app_server
 * calls SET_DISPLAY_MODE under its drawing lock, so the loser gets B_BUSY at once
 */
static int32 sCmdLock;
/* per head (P3.3a), each built once under the lock; version 0: not yet */
static struct rdcn_modes sModeList[RDCN_HEADS];
/* P2c: head 0's hardware cursor (its code is below the modeset steps) */
enum { CUR_FAIL_NONE, CUR_FAIL_SET, CUR_FAIL_VERIFY, CUR_FAIL_MOVE, CUR_FAIL_REFUSE };
static struct {
	bool on, tint;		/* settings hw_cursor, cursor_tint */
	bool dev;		/* hw_cursor dev (P2c.3): the dev commands only; RDCN_CURSOR_* refused */
	uint32 fail;		/* CUR_FAIL_*: cursor[-verify] once (the first shape), -refuse once (the first
				 * attribute call over a shown cursor), -move every move until lost */
	bool lost;		/* no more cursor writes this boot */
	bool frozen;		/* 3 failed moves (fix B): no more moves, hidden at the next shape */
	bool armed, shown;	/* a shape is programmed; the cursor is to be visible */
	bool acc;		/* the accelerant owns it (RDCN_CURSOR_RESET): dev shapes refused */
	int buf;		/* the buffer the hardware scans (0 A, 1 B), -1: none */
	uint32 w, h, pitch, hx, hy;
	int32 x, y;		/* the hotspot's position (clamped to the published mode) */
	uint32 shapes, moves, writes, refused, moveFails;
	uint32 last, dmub;	/* the last call's writes; calls that sent a DMUB command */
	bigtime_t maxUs;	/* the slowest backend call */
	area_id area;
	uint32* map;		/* the two buffers, write-combined (decision 5) */
} sCur = { .buf = -1, .area = -1 };
/* P2c.6: every position call this boot (accelerant and dev moves, shows, hides), for cursor stats */
static struct rdcn_hist sCurPosHist;

static status_t
bringup_run(struct bringup* b)
{
	int32 was = atomic_test_and_set(&b->state, BU_BUSY, BU_IDLE);
	if (was != BU_IDLE)
		return was == BU_BUSY ? B_BUSY : b->result;
	status_t st = B_OK;
	for (int i = 0; i < STEP_COUNT && st == B_OK; i++) {
		if (i > b->stopAfter) {
			report("%s: stop_after %s: stopped before %s\n", b->name,
				b->stopAfter < 0 ? "none" : kStep[b->stopAfter], kStep[i]);
			st = B_NOT_ALLOWED;
			break;
		}
		st = b->step(b, i, i == b->failAt);
		if (st != B_OK)
			report("%s: %s FAILED (%s)%s\n", b->name, kStep[i], strerror(st),
				i == b->failAt ? ", injected by fail_at" : "");
	}
	b->result = st;
	atomic_set(&b->state, st == B_OK ? BU_UP : BU_FAILED);
	return st;
}

/* a step name, "none" (-1) only when allowed; -2: not a step */
static int
step_index(const char* v, bool none)
{
	for (int i = 0; i < STEP_COUNT; i++)
		if (strcmp(v, kStep[i]) == 0)
			return i;
	return none && strcmp(v, "none") == 0 ? -1 : -2;
}

static void
bringup_settings(void)
{
	void* set = load_driver_settings(DRIVER_NAME);
	const char* f = get_driver_parameter(set, "fail_at", NULL, NULL);
	const char* t = get_driver_parameter(set, "stop_after", NULL, NULL);
	if (f != NULL && (sBu.failAt = step_index(f, false)) < 0) {
		/* P2b plan 2.8: fail_at modeset[1][-verify] injects into the modeset machine */
		int h = strncmp(f, "modeset1", 8) == 0;
		const char* r = f + 7 + h;
		sBu.failAt = -1;
		if (strncmp(f, "modeset", 7) == 0 && (*r == '\0' || strcmp(r, "-verify") == 0))
			sMs.fail[h] = *r == '\0' ? RDCN_FAIL_COMMIT : RDCN_FAIL_VERIFY;
		else if (strcmp(f, "dpms-off") == 0 || strcmp(f, "dpms-on") == 0)	/* P3.1a */
			sMs.fail_dpms = f[6] == 'f' ? RDCN_FAIL_DPMS_OFF : RDCN_FAIL_DPMS_ON;
		else if (strcmp(f, "rescan") == 0)	/* P3.2a */
			sHpdFail = true;
		else if (strcmp(f, "close-off") == 0)	/* P3.4c */
			sCloseOffFail = true;
		/* P2c 2.7: fail_at cursor, cursor-verify, cursor-move, cursor-refuse */
		else if ((sCur.fail = strcmp(f, "cursor") == 0 ? CUR_FAIL_SET
				: strcmp(f, "cursor-verify") == 0 ? CUR_FAIL_VERIFY
				: strcmp(f, "cursor-move") == 0 ? CUR_FAIL_MOVE
				: strcmp(f, "cursor-refuse") == 0 ? CUR_FAIL_REFUSE : CUR_FAIL_NONE) == CUR_FAIL_NONE)
			report("settings: fail_at \"%s\" is not a step; ignored\n", f);
	}
	/* P2c.3: hw_cursor dev turns the kernel path on for the dev commands while the accelerant's
	 * RDCN_CURSOR_RESET stays refused, so app_server keeps the software cursor */
	const char* hc = get_driver_parameter(set, "hw_cursor", NULL, NULL);
	sCur.dev = hc != NULL && strcmp(hc, "dev") == 0;
	sCur.on = sCur.dev || get_driver_boolean_parameter(set, "hw_cursor", false, true);
	sCur.tint = get_driver_boolean_parameter(set, "cursor_tint", false, true);
	if (sCur.on || sCur.tint || sCur.fail != CUR_FAIL_NONE)
		report("settings: hw_cursor %s, cursor_tint %s, fail_at cursor %u (1 set, 2 verify, 3 move,"
			" 4 refuse)%s\n", sCur.dev ? "dev (dev commands only, no accelerant hooks)"
			: sCur.on ? "true" : "false", sCur.tint ? "true" : "false", sCur.fail,
			RDCN_CURSOR_LIVE ? "" : "; this build has no hardware cursor path");
	const char* modes = get_driver_parameter(set, "modes", NULL, NULL);
	for (int i = 0; modes != NULL && i < 3; i++)
		if (strcmp(modes, kModes[i]) == 0)
			sModes = i;
	if (get_driver_boolean_parameter(set, "native_only", false, true))
		sModes = RDCN_LIST_NATIVE;
	sDpms = get_driver_boolean_parameter(set, "dpms", false, true);
	if (sDpms || sMs.fail_dpms != RDCN_FAIL_NONE)
		report("settings: dpms %s, fail_at dpms %u (1 off, 2 on)\n", sDpms ? "true" : "false",
			sMs.fail_dpms);
	sHotplug = get_driver_boolean_parameter(set, "hotplug", false, true);
	const char* hp = get_driver_parameter(set, "hpd_poll_ms", NULL, NULL);
	if (hp != NULL) {
		unsigned long ms = strtoul(hp, NULL, 10);
		sHpdPollMs = ms < 20 ? 20 : ms > 1000 ? 1000 : ms;
	}
	const char* hl = get_driver_parameter(set, "hotplug_links", NULL, NULL);
	if (hl != NULL)
		sHpdLinks = strtoul(hl, NULL, 0) & 3;
	if (sHotplug || hp != NULL || hl != NULL || sHpdFail || sCloseOffFail)
		report("settings: hotplug %s, hpd_poll_ms %u, hotplug_links 0x%x, fail_at rescan %s,"
			" fail_at close-off %s\n", sHotplug ? "true" : "false", sHpdPollMs, sHpdLinks,
			sHpdFail ? "yes" : "no", sCloseOffFail ? "yes" : "no");
	sHead1Node = get_driver_boolean_parameter(set, "head1_node", false, true);
	if (modes != NULL || sMs.fail[0] != RDCN_FAIL_NONE || sMs.fail[1] != RDCN_FAIL_NONE)
		report("settings: modes %s, fail_at modeset head 0 %u head 1 %u (1 commit, 2 verify)\n",
			kModes[sModes], sMs.fail[0], sMs.fail[1]);
	if (t != NULL && (sBu.stopAfter = step_index(t, true)) < -1) {
		report("settings: stop_after \"%s\" is not a step; taken as none\n", t);
		sBu.stopAfter = -1;
	}
	if (get_driver_boolean_parameter(set, "framebuffer_accelerant", false, true))
		sAccelerant = "framebuffer.accelerant";
	if (set != NULL)
		unload_driver_settings(set);
}

/* selftest: the machine with fake steps (no GPU access) */
static struct {
	struct bringup* b;
	int calls[STEP_COUNT], failNat;
	status_t inner;
} sFake;

static status_t
fake_step(struct bringup* unused, int i, bool fail)
{
	sFake.calls[i]++;
	if (i == STEP_DETECT)
		sFake.inner = bringup_run(sFake.b);	/* a second caller while BUSY */
	return fail ? B_ERROR : i == sFake.failNat ? B_IO_ERROR : B_OK;
}

/* steps [0, ran) each called exactly once over two runs, both returning want */
static bool
fake_case(int failAt, int stopAfter, int failNat, int ran, status_t want)
{
	struct bringup b = { BU_IDLE, B_NO_INIT, failAt, stopAfter, fake_step, "selftest (fake)" };
	memset(&sFake, 0, sizeof(sFake));
	sFake.b = &b;
	sFake.failNat = failNat;
	status_t st = bringup_run(&b), again = bringup_run(&b);
	bool ok = st == want && again == want && b.state == (want == B_OK ? BU_UP : BU_FAILED)
		&& (ran <= STEP_DETECT || sFake.inner == B_BUSY);
	for (int i = 0; i < STEP_COUNT; i++)
		ok = ok && sFake.calls[i] == (i < ran);
	return ok;
}

static void
bringup_selftest(void)
{
	uint32 n = 1, bad = !fake_case(-1, STEP_COUNT - 1, -1, STEP_COUNT, B_OK);
	for (int i = 0; i < STEP_COUNT; i++, n += 3) {
		bad += !fake_case(i, STEP_COUNT - 1, -1, i + 1, B_ERROR);
		bad += !fake_case(-1, STEP_COUNT - 1, i, i + 1, B_IO_ERROR);
		bad += !fake_case(-1, i - 1, -1, i, B_NOT_ALLOWED);
	}
	bool names = step_index("commit", false) == STEP_COMMIT && step_index("none", true) == -1
		&& step_index("none", false) == -2 && step_index("bogus", true) == -2;
	report("selftest: bring-up state machine (fake steps): %u cases (all pass, fail_at,"
		" a failing step, stop_after none..detect; sticky result, no re-run, B_BUSY while"
		" running), wrong %u; setting names %s: %s\n", n, bad, names ? "ok" : "WRONG",
		bad == 0 && names ? "PASS" : "FAIL");
}

EXPORT status_t
init_hardware(void)
{
	pci_info info;
	void* set = load_driver_settings(DRIVER_NAME);
	bool off = get_driver_boolean_parameter(set, "disabled", false, true);
	if (set != NULL)
		unload_driver_settings(set);
	if (off) {
		dprintf(DRIVER_NAME ": disabled in the driver settings; not loaded\n");
		return B_ERROR;
	}
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPci) != B_OK)
		return B_ERROR;
	bool found = find_gpu(&info);
	put_module(B_PCI_MODULE_NAME);
	sPci = NULL;
	return found ? B_OK : B_ERROR;
}

static void
report_adopt(const char* s, const dcn_mode* m, const dcn_surface* f, uint32 conn,
	const char* clock)
{
	report("%s: %ux%u %u kHz (%s), htotal %u vtotal %u hsync %u-%u %c vsync %u-%u %c, surface"
		" offset 0x%llx pitch %u %ux%u format %u, conn %u\n", s, m->hdisplay, m->vdisplay,
		m->clock_khz, clock, m->htotal, m->vtotal, m->hsync_start, m->hsync_end,
		m->flags & DCN_MODE_PHSYNC ? '+' : '-', m->vsync_start, m->vsync_end,
		m->flags & DCN_MODE_PVSYNC ? '+' : '-', (unsigned long long)f->carve_offset,
		f->pitch_bytes, f->width, f->height, f->format, conn);
}

static bool
same_geometry(const dcn_mode* a, const dcn_mode* b)
{
	return a->hdisplay == b->hdisplay && a->hsync_start == b->hsync_start
		&& a->hsync_end == b->hsync_end && a->htotal == b->htotal
		&& a->vdisplay == b->vdisplay && a->vsync_start == b->vsync_start
		&& a->vsync_end == b->vsync_end && a->vtotal == b->vtotal;
}

/* the pixel clock of the boot EDID's detailed timing that has the live geometry */
static bool
boot_edid_clock(dcn_mode* m)
{
	const edid1_info* e = get_boot_item(VESA_EDID_BOOT_INFO, NULL);
	if (e == NULL)
		return false;
	for (int i = 0; i < EDID1_NUM_DETAILED_MONITOR_DESC; i++) {
		const edid1_detailed_timing* t = &e->detailed_monitor[i].data.detailed_timing;
		if (e->detailed_monitor[i].monitor_desc_type != EDID1_IS_DETAILED_TIMING)
			continue;
		dcn_mode d = {
			.hdisplay = t->h_active, .hsync_start = t->h_active + t->h_sync_off,
			.hsync_end = t->h_active + t->h_sync_off + t->h_sync_width,
			.htotal = t->h_active + t->h_blank, .vdisplay = t->v_active,
			.vsync_start = t->v_active + t->v_sync_off,
			.vsync_end = t->v_active + t->v_sync_off + t->v_sync_width,
			.vtotal = t->v_active + t->v_blank,
		};
		if (same_geometry(&d, m)) {
			m->clock_khz = t->pixel_clock * 10;
			return true;
		}
	}
	return false;
}

/* P1d.0: register-only adopt_boot at load (no DC, no write) */
static void
adopt_at_load(void)
{
	struct dcn_backend* pb;
	gHost.ops.create_stop = DCN_CREATE_PROBE;
	status_t st = kBackends[0]->create(&gHost.ops, &gHost, &pb);
	if (st == B_OK) {
		st = kBackends[0]->adopt_boot(pb, &sBootMode, &sBootSurface, &sBootConn);
		kBackends[0]->destroy(pb);
	}
	if (st != B_OK) {
		report("adopt: nothing adoptable (%s)\n", strerror(st));
		return;
	}
	sBootAdopted = true;
	trace_lit(sBootConn);	/* on a PROBE backend conn is the DIG index (dcb_adopt_boot) */
	bool clk = boot_edid_clock(&sBootMode);
	report_adopt("adopt", &sBootMode, &sBootSurface, sBootConn,
		clk ? "boot EDID DTD with these timings" : "clock unknown at load: no boot EDID DTD"
			" with these timings; taken from the sink EDID at plan");
	report("adopt: surface %s by the scanout validator (the GOP surface is outside the P1d"
		" range by design)\n", scanout_valid(&sBootSurface) ? "ACCEPTED" : "rejected");
	scanout_adopt(&sBootSurface);	/* P2a variant S: from now on this exact surface is valid */
}

EXPORT status_t
init_driver(void)
{
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPci) != B_OK) {
		sPci = NULL;
		return B_ERROR;
	}
	if (!find_gpu(&gHost.pci)) {
		free_all();
		return B_ERROR;
	}
	gHost.gate = GATE_CLOSED;
	report("P1c.1 GPU %04x:%04x rev %02x at %u:%u:%u (load is read-only; write gate"
		" closed)\n", gHost.pci.vendor_id, gHost.pci.device_id, gHost.pci.revision,
		gHost.pci.bus, gHost.pci.device, gHost.pci.function);
	for (size_t i = 0; i < sizeof(kBackends) / sizeof(kBackends[0]); i++)
		report("backend %zu: %s (abi %u)\n", i, kBackends[i]->name, kBackends[i]->abi);

	uint32 bar5 = gHost.pci.u.h0.base_registers[5] & PCI_address_memory_32_mask;
	uint32 bar5Size = gHost.pci.u.h0.base_register_sizes[5];
	sBar0 = (uint64)gHost.pci.u.h0.base_registers[1] << 32
		| (gHost.pci.u.h0.base_registers[0] & PCI_address_memory_32_mask);
	sBar0Size = (uint64)gHost.pci.u.h0.base_register_sizes[1] << 32
		| gHost.pci.u.h0.base_register_sizes[0];
	report("BAR0 0x%llx size 0x%llx, BAR5 0x%x size 0x%x\n", (unsigned long long)sBar0,
		(unsigned long long)sBar0Size, bar5, bar5Size);
	if (bar5 == 0 || bar5Size < P1A_MMIO_NEEDED) {
		report("BAR5 unusable\n");
		return B_OK;
	}
	void* virt;
	sMmioArea = map_physical_memory(DRIVER_NAME " mmio", bar5, bar5Size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (sMmioArea < 0) {
		report("map BAR5: %s\n", strerror(sMmioArea));
		return B_OK;
	}
	gHost.mmio = virt;
	gHost.mmio_size = bar5Size;
	/* 3D S0-S8 (docs/3D-BRINGUP-SEQUENCE.md 3): off by default; off, nothing of it runs */
	void* set = load_driver_settings(DRIVER_NAME);
	gHost.gfx = get_driver_boolean_parameter(set, "gfx_bringup", false, true);
	gHost.user_dma = get_driver_boolean_parameter(set, "gpu3d_user_dma", true, true);
	gHost.user_compute = get_driver_boolean_parameter(set, "gpu3d_user_compute", false, true);
	gHost.debug3d = get_driver_boolean_parameter(set, "gpu3d_debug", false, true);
	if (gHost.user_compute)
		report("settings: gpu3d_user_compute true: the compute ring (MEC ME1 pipe 0 queue 0) after S8, SUBMIT on"
			" engine COMPUTE (step 13)\n");
	if (set != NULL)
		unload_driver_settings(set);
	if (gHost.gfx)
		report("settings: gfx_bringup true: GFX firmware, EnableGfxImu and the RLC bootload poll"
			" after the PSP's DMCUB load, then the GFXHUB, CP and SDMA ring tests (3D S0-S8)\n");
	map_carve_out();

	uint32 strap = rd(NBIO_STRAP0);
	gHost.hw_rev_id = STRAP_ATI_REV_ID(strap);
	report("nbio: RCC_DEV0_EPF0_STRAP0 [0x%05x] 0x%08x -> ATI_REV_ID 0x%x, hw_internal_rev"
		" (rev_id + 1, soc21.c GC 11.0.1) 0x%x\n", NBIO_STRAP0, strap, gHost.hw_rev_id,
		gHost.hw_rev_id + 1);

	struct frame_buffer_boot_info* fb = get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	sFbPhys = fb != NULL ? fb->physical_frame_buffer : 0;
	if (fb != NULL) {
		sFbW = fb->width;
		sFbH = fb->height;
		sFbBpr = fb->bytes_per_row;
	}
	sHaikuOff = p1a_haiku_vram_offset(rd, report, sBar0, sBar0Size,
		fb != NULL ? fb->physical_frame_buffer : 0);
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	bool gate = p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g);
	bool vbios = load_vbios();
	bool fw = psp_prepare();
	probe_connectors();

	gHost.ops = (dcn_host_ops){
		.rd32 = host_dc_rd32,	/* P3.2a: hpd force overrides DC's sense read */
		.wr32 = host_wr32,
		.carve_alloc = host_carve_alloc,
		.carve_free = host_carve_free,
		.vbios = gHost.vbios,
		.vbios_len = gHost.vbios_size,
		.fw = &gHost.fw,
		.run_big_stack = host_run_big_stack,
		.log = report,
		.now_ns = now_ns,
		.post_event = NULL,
		.pci_device = gHost.pci.device_id,
		.pci_revision = gHost.pci.revision,
		.hw_rev_id = gHost.hw_rev_id,
		.fb_mc_base = gHost.fb_mc_base,
		.fb_phys_base = gHost.carve_phys - gHost.carve_vram_off,
		.dmub_cmd = host_dmub_cmd,
		.dpm_clocks = gHost.gfx ? dpm_clocks : NULL,	/* 3D off: no SMU message of ours */
	};
	adopt_at_load();
	/* DIG stride 0x400, HPD 0x20 (dcn_3_1_4_offset.h); shortcut: HPD instance = DIG, true on
	 * haiku780 (VBIOS hpd source per connector; read it from DC if a board differs) */
	for (int r = SNAP_FE; r <= SNAP_BE_EN; r++)
		sSnapRegs[r] += sBootConn * 0x400;
	sSnapRegs[SNAP_HPD] += sBootConn * 0x20;
	for (size_t i = 0; i < sizeof(sSnapRegs) / sizeof(sSnapRegs[0]); i++)
		sSnap[i] = sSnapLoad[i] = rd(sSnapRegs[i]);
	sGopHi = rd(HUBP0_ADDRESS_HIGH);
	sGopLo = rd(HUBP0_ADDRESS);
	sReady = gate && vbios && fw && gHost.carve != NULL;
	if (find_area(GUARD_AREA) >= 0) {
		report("reload guard: a bring-up or command ran before this load of the add-on (binary"
			" replaced?); commands and the graphics node refused; reboot\n");
		sReady = false;
	}
	report("P1c.1 ready: scanout gate %s, VBIOS %s, firmware %s; commands selftest, dmub,"
		" create, hwinit-dry, hwinit, detect, plan, plan-full, plan-adopt, storm, commit <s>, plane <s>,"
		" flips <s>, soak <s>, adopt <s>: %s\n",
		gate ? "PASS" : "FAIL", vbios ? "ok" : "missing", fw ? "ok" : "missing", sReady ? "allowed" : "REFUSED");
	bringup_settings();
	snprintf(sGfxName, sizeof(sGfxName), "graphics/" DRIVER_NAME "_%02x%02x%02x", gHost.pci.bus,
		gHost.pci.device, gHost.pci.function);
	sDevices[2] = sReady ? sGfxName : NULL;
	report("P2a graphics node /dev/%s: %s; signature %s, bring-up at the first"
		" VESA_GET_PRIVATE_DATA; settings: fail_at %s, stop_after %s, dpms %s\n", sGfxName,
		sReady ? "published" : "NOT published (load-time checks)", sAccelerant,
		sBu.failAt < 0 ? "-" : kStep[sBu.failAt],
		sBu.stopAfter < 0 ? "none" : kStep[sBu.stopAfter], sDpms ? "true" : "false");
	snprintf(sGfx1Name, sizeof(sGfx1Name), "graphics/" DRIVER_NAME "_%02x%02x%02x_1",
		gHost.pci.bus, gHost.pci.device, gHost.pci.function);
	if (sHead1Node)
		report("P3.3a head-1 node /dev/%s: published while head 1's link has a sink%s\n", sGfx1Name,
			sHotplug ? " (the hotplug poller's view)" : "; NEVER with hotplug false (no sink view)");
	return B_OK;
}

/* the P1a gate, plus pipe 1 on head 1's slot while head 1 is live (P2b): exactly that pipe set */
static bool
scanout_gate(struct p1a_gate* g)
{
	const struct rdcn_ms_head* h = &sMs.head[1];
	return p1a_check_gate_ex(rd, report, sBar0Size, sHaikuOff, g, h->live ? 1 : -1,
		gHost.fb_mc_base + h->surf.carve_offset);
}

static void
report_state(const char* s)
{
	static char buf[8192];
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	if (sBackend != NULL && kBackends[0]->dump(sBackend, buf, sizeof(buf)) == B_OK) {
		/* report() lines are at most 255 bytes */
		for (char* l = buf; *l != '\0';) {
			char* e = strchr(l, '\n');
			size_t n = e != NULL ? (size_t)(e - l) : strlen(l);
			report("%s: %.*s\n", s, (int)(n < 230 ? n : 230), l);
			l += n + (e != NULL);
		}
	}
	report("%s: worker stack high water %u of 131072 bytes; register writes done %u"
		" refused %u out-of-BAR %u\n", s, worker_stack_high_water(), gHost.writes_done,
		gHost.writes_dropped, gHost.oob);
	report("%s: scanout gate after: %s\n", s, scanout_gate(&g) ? "PASS" : "FAIL");
	report("%s: cursor: shapes %u moves %u writes %u refused %u move failures %u max %lld us"
		" lost %s owner %s\n", s, sCur.shapes, sCur.moves, sCur.writes, sCur.refused,
		sCur.moveFails, (long long)sCur.maxUs, sCur.lost ? "yes" : "no",
		sCur.acc ? "accelerant" : "none");
}

/* P1c.1a: PSP firmware load, then dmub_srv takes over (no DC) */
static status_t
cmd_dmub(void)
{
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	report("--- dmub (P1c.1a)\n");
	if (!p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) || !psp_checks(&g)) {
		report("dmub: refused: checks failed now (nothing written)\n");
		return B_NOT_ALLOWED;
	}
	status_t st = worker_start();
	if (st != B_OK)
		return st;
	uint32 seq = trace_seq();
	gHost.gate = GATE_DMUB;
	st = psp_load_dmcub();
	if (st == B_OK) {
		gHost.ops.create_stop = DCN_CREATE_STOP_AFTER_FW;
		st = kBackends[0]->create(&gHost.ops, &gHost, &sBackend);
	}
	gHost.gate = GATE_CLOSED;
	trace_report(seq, true);
	report_state("dmub");
	report("dmub: %s\n", st == B_OK ? "DONE" : "FAILED (no retry; reboot)");
	return st;
}

/* P1c.1b: dc_create with only the SMU mailbox open */
static status_t
cmd_create(void)
{
	report("--- create (P1c.1b)\n");
	status_t st = worker_start();
	if (st != B_OK)
		return st;
	uint32 seq = trace_seq();
	gHost.gate = GATE_SMU;
	gHost.ops.create_stop = DCN_CREATE_STOP_AFTER_CORE;
	bigtime_t t0 = system_time();
	st = kBackends[0]->create(&gHost.ops, &gHost, &sBackend);
	gHost.gate = GATE_CLOSED;
	report("create: dc_create %s after %lld us\n", st == B_OK ? "returned a dc" : "FAILED",
		(long long)(system_time() - t0));
	trace_report(seq, false);
	report_state("create");
	if (sBackend != NULL) {
		uint32 n = kBackends[0]->connector_count(sBackend);
		for (uint32 i = 0; i < n; i++) {
			dcn_connector_info ci;
			if (kBackends[0]->connector_info(sBackend, i, &ci) == B_OK)
				report("create: connector %u %s kind %u flags 0x%x\n", i, ci.name,
					ci.kind, ci.flags);
		}
	}
	return st;
}

/* backend stage -> write gate for hwinit(-dry); summarizes the stage that ended */
static void
host_stage(void* h, uint32 stage)
{
	static const int kGate[] = { GATE_CLOSED, GATE_DMUB, GATE_SMU, GATE_DRY };
	if (stage == DCN_STAGE_PLANE) {	/* inside set_mode: the gate stays */
		sPlaneSeq = trace_seq();
		trace_commit_plane();
		report("--- plane add from write seq %u\n", sPlaneSeq);
		return;
	}
	if (stage == DCN_STAGE_ABORT) {
		trace_commit_abort("backend: ADOPT commit without a seamless stream");
		return;
	}
	if (stage != DCN_STAGE_FW)
		trace_report(sStageSeq, false);
	sStageSeq = trace_seq();
	gHost.gate = stage < sizeof(kGate) / sizeof(kGate[0]) ? kGate[stage] : GATE_CLOSED;
	if (stage == DCN_STAGE_HWINIT && gHost.ops.create_stop == DCN_CREATE_HWINIT)
		gHost.gate = GATE_OPEN;
	report("--- stage %u from write seq %u: gate %d\n", stage, sStageSeq, gHost.gate);
}

/*
 * P1d.3 dead-man revert (plan 6.3): HUBP0 ADDRESS_HIGH then ADDRESS back to
 * the GOP surface read at load (the P1a mechanism; latches at VUPDATE), no DC
 * call. From the timer hook or the sampler, once; every later GATE_COMMIT
 * write is refused and no DC call is made until reboot (DC still believes
 * the plane is on A).
 */
static void
revert(const char* why)
{
	if (atomic_test_and_set(&sReverted, 1, 0) != 0)
		return;
	trace_commit_abort("revert");
	host_revert_wr32(HUBP0_ADDRESS_HIGH / 4, sGopHi);
	host_revert_wr32(HUBP0_ADDRESS / 4, sGopLo);
	/* a timer revert inside a flip: DC's unlock is refused after it, so the address never latched */
	uint32 lock = rd(OTG0_MASTER_UPDATE_LOCK);
	if (lock & 1)
		host_revert_wr32(OTG0_MASTER_UPDATE_LOCK / 4, 0);
	report("revert (%s): wrote HUBP0 ADDRESS_HIGH 0x%08x then ADDRESS 0x%08x (the GOP"
		" surface)%s; no DC call until reboot\n", why, sGopHi, sGopLo,
		lock & 1 ? ", then released OTG0_MASTER_UPDATE_LOCK (it was held)" : "");
}

static int32
revert_hook(timer* t)
{
	revert("dead-man timer");
	return B_HANDLED_INTERRUPT;
}

static uint64
inuse_mc(void)
{
	return (uint64)(rd(HUBP0_EARLIEST_INUSE_HIGH) & 0xffff) << 32 | rd(HUBP0_EARLIEST_INUSE);
}

/*
 * P1d.4 flip loop (plan 5.3). Flip k goes to buffer (k + 1) & 1 (B first; A is
 * on screen after the plane add) with its bar at scanout_bar_x(k), drawn while
 * that buffer is off screen (the previous flip has latched). Vsync flip
 * through set_surface under GATE_COMMIT (the plane budget limits the address
 * to [8, 64) MiB; we only ever pass A or B); completion polled every 500 us:
 * flip_status not pending and EARLIEST_INUSE == the target, 100 ms timeout.
 * The next flip goes out as soon as one completes, so one latches per VUPDATE
 * (60/s). Latency: OTG0 frames and us from submit to the poll that saw it.
 * CRC (replaces "in {crcA, crcB}"; the bar moves every frame): read at
 * completion it is the frame before the latch, flip k - 1's picture, which is
 * a function of the bar x only (A and B are the same image elsewhere), so each
 * x's CRC must repeat every sweep. Keyed by x and the direction it came from
 * (bar_key), so a consistent one-frame CRC delay also repeats. A value other
 * than the key's first is "unknown" (torn, underflowed or wrong frame), unless
 * it is flip k - 2's ("lag": read before the CRC updated; reported, not a
 * tear); the CRC must change on every
 * flip ("unchanged": a flip that did not show). A refused write, an error or a
 * timeout fails the loop and reverts at once; a revert (timer) ends it.
 */
#define BAR_SLOTS	4096	/* 2 x > (16384 - SCANOUT_BAR_W) / SCANOUT_BAR_STEP */
static struct {
	dcn_surface buf[2];
	uint64 mc[2];
	bigtime_t from;		/* the loop starts at this time; 0: no flips (plane) */
	uint32 n, hist[4], timeouts, crcChecked, crcUnknown, crcLag, crcSame, crcTorn, crcRetry,
		crcSkip2;
	bigtime_t sumUs, maxUs;
	uint64 crc[BAR_SLOTS], prev;
	bool have[BAR_SLOTS], failed;
} sFlip;

/*
 * OTG0 CRC0 RG/B, read until two consecutive pair reads agree (the hardware
 * can update it between the two registers); false: no stable pair in 4 tries.
 * *retries counts the extra pair reads.
 */
static bool
read_crc(uint32* rg, uint32* b, uint32* retries)
{
	*rg = rd(OTG0_CRC0_DATA_RG);
	*b = rd(OTG0_CRC0_DATA_B);
	for (int n = 0; n < 4; n++) {
		uint32 rg2 = rd(OTG0_CRC0_DATA_RG), b2 = rd(OTG0_CRC0_DATA_B);
		if (rg2 == *rg && b2 == *b)
			return true;
		*rg = rg2;
		*b = b2;
		(*retries)++;
	}
	return false;
}

/* flip k's bar x and whether it moved right from flip k - 1 */
static uint32
bar_key(uint32 k, uint32 w)
{
	uint32 x = scanout_bar_x(k, w);
	return x / SCANOUT_BAR_STEP * 2 + (k == 0 || x > scanout_bar_x(k - 1, w));
}

static void
flip_until(const char* s, bigtime_t until)
{
	uint32 w = sFlip.buf[0].width;
	while (!sReverted && !sFlip.failed && system_time() < until) {
		uint32 k = sFlip.n, t = (k + 1) & 1, x = scanout_bar_x(k, w);
		scanout_bar(t, x);
		uint32 dropped = gHost.writes_dropped, seq = trace_seq();
		uint32 f0 = rd(OTG0_FRAME_COUNT) & 0xffffff;
		bigtime_t t0 = system_time(), dt;
		gHost.gate = GATE_COMMIT;
		status_t st = kBackends[0]->set_surface(sBackend, 0, &sFlip.buf[t], DCN_FLIP_VSYNC);
		gHost.gate = GATE_PLAN;
		if (k == 0)
			trace_commit_report(seq, trace_seq(), "flips first flip");
		if (st != B_OK || gHost.writes_dropped != dropped) {
			report("%s: flip %u to %c -> %s, %u writes refused; stop\n", s, k, 'A' + t,
				strerror(st), gHost.writes_dropped - dropped);
			sFlip.failed = true;
			break;
		}
		bool done = false;
		do {
			uint64 addr = 0;
			bool pending = true;
			status_t fs = kBackends[0]->flip_status(sBackend, 0, &addr, &pending);
			done = fs == B_OK && !pending && inuse_mc() == sFlip.mc[t];
			dt = system_time() - t0;
			if (!done && !sReverted)
				snooze(500);
		} while (!done && !sReverted && dt < 100000);
		if (sReverted)
			break;	/* the timer reverted: not a flip failure */
		if (!done) {
			sFlip.timeouts++;
			report("%s: flip %u to %c not complete after %lld us (EARLIEST_INUSE 0x%llx); stop\n",
				s, k, 'A' + t, (long long)dt, (unsigned long long)inuse_mc());
			sFlip.failed = true;
			break;
		}
		uint32 frames = ((rd(OTG0_FRAME_COUNT) & 0xffffff) - f0) & 0xffffff;
		sFlip.hist[frames < 3 ? frames : 3]++;
		sFlip.sumUs += dt;
		sFlip.maxUs = dt > sFlip.maxUs ? dt : sFlip.maxUs;
		uint32 rg, b, retry0 = sFlip.crcRetry;
		bool torn = !read_crc(&rg, &b, &sFlip.crcRetry);
		/* a retry: the CRC updated mid-read, so the stable pair is the next frame's, not flip k - 1's */
		bool skip = torn || sFlip.crcRetry != retry0;
		/*
		 * >= 2 frames: seen late (flip 0's report) or a missed VUPDATE; the read
		 * may already be flip k's own frame, so no table check here and no
		 * "unchanged" check at k + 1 (which then legitimately reads flip k's)
		 */
		bool late = !skip && frames >= 2;
		sFlip.crcSkip2 += late;
		skip |= late;
		uint64 crc = (uint64)b << 32 | rg;
		sFlip.crcTorn += torn;
		if (!skip && k > 0) {
			uint32 i = bar_key(k - 1, w), j = k > 1 ? bar_key(k - 2, w) : i;
			sFlip.crcChecked++;
			if (!sFlip.have[i]) {
				sFlip.have[i] = true;
				sFlip.crc[i] = crc;
			} else if (crc != sFlip.crc[i])
				*(j != i && sFlip.have[j] && crc == sFlip.crc[j] ? &sFlip.crcLag
					: &sFlip.crcUnknown) += 1;
			sFlip.crcSame += crc == sFlip.prev;
		}
		sFlip.prev = skip ? ~0ull : crc;
		sFlip.n++;
	}
	if (sFlip.failed)
		revert("flip loop failure");
}

/* the P1d.4 exit criteria for the flip part (plan 8, as replaced in flip_until) */
static bool
flip_report(const char* s)
{
	uint32 slots = 0;
	for (int i = 0; i < BAR_SLOTS; i++)
		slots += sFlip.have[i];
	bool ok = !sFlip.failed && sFlip.n > 0 && sFlip.timeouts == 0 && sFlip.hist[3] == 0
		&& sFlip.crcUnknown == 0 && sFlip.crcSame == 0 && sFlip.crcTorn == 0;
	report("%s: %u flips (A/B, at vsync): latency 0 frames (latched in the same frame-count"
		" interval) %u, 1 %u, 2 %u, >= 3 %u; mean %lld us max %lld us; timeouts %u\n", s,
		sFlip.n, sFlip.hist[0], sFlip.hist[1], sFlip.hist[2], sFlip.hist[3],
		(long long)(sFlip.n ? sFlip.sumUs / sFlip.n : 0), (long long)sFlip.maxUs, sFlip.timeouts);
	report("%s: CRC checked %u over %u bar positions x direction: unknown (torn / underflow /"
		" wrong frame) %u, unchanged %u, torn reads (no stable pair) %u, read retries (not a"
		" failure) %u, lag (not a failure) %u, skipped (2-frame) %u\n", s, sFlip.crcChecked, slots,
		sFlip.crcUnknown, sFlip.crcSame, sFlip.crcTorn, sFlip.crcRetry, sFlip.crcLag,
		sFlip.crcSkip2);
	report("%s: flip checks %s (no failure or refusal, latency <= 2 frames, 0 timeouts, CRC"
		" unknown/unchanged/torn 0; underflow: the sampler)\n", s, ok ? "PASS" : "FAIL");
	return ok;
}

/*
 * P1c.2b stand-in for "picture unchanged for 60 s": once a second, the lit
 * path's HUBP0 address and EARLIEST_INUSE, OTG0 enable/status and frame
 * counter (60 +- 2 frames/s), the lit DIG's BE enable and HPD sense (offsets:
 * p1a_gate.h, probe.c; OTG0_OTG_STATUS 0x14024, _FRAME_COUNT 0x14030 bits 23:0), and
 * sSnapRegs equal to their load-time values (P1d plan 6.3; not DCHUBP_CNTL,
 * whose status bits move on their own, 8a; the DIG FE without STEREOSYNC_GATE_EN).
 * expect != 0: address and EARLIEST_INUSE must be that MC address (P1d.3: A
 * after the plane add, the GOP surface after the revert). plane (P1d.3): also
 * DC's flip_status (pending, HUBP power-gated; skipped once reverted), the
 * FLIP_CONTROL pending bit, OTG/HUBP underflow, the OTG CRC (read twice,
 * constant from t+1 s while static and before the revert: after it the GOP
 * surface is the live desktop), cursor off, SMU response OK; before the
 * revert any failure but the CRC reverts at once and ends the sampling.
 * P1d.4: from sFlip.from on, the time between samples runs the flip loop and
 * the address and EARLIEST_INUSE must each be A or B.
 */
static bool
sample_lit_path(const char* s, int seconds, uint64 expect, bool plane)
{
	uint64 addr0 = 0, inuse0 = 0;
	uint32 frame0 = 0, stalls = 0, moved = 0, dark = 0, differ = 0;
	uint32 pend = 0, gated = 0, under = 0, crcMoved = 0, crcTorn = 0, crcRetry = 0, other = 0, crc1 = 0;
	bool post = sReverted != 0, flips = plane && !post && sFlip.from != 0;
	bigtime_t t0 = 0, start = system_time();
	int i;
	for (i = 0; i <= seconds; i++) {
		/* on the second from the start: no drift towards the revert deadline */
		bigtime_t next = start + i * 1000000LL;
		if (i > 0 && flips && !sReverted && next > sFlip.from) {
			snooze_until(sFlip.from, B_SYSTEM_TIMEBASE);
			flip_until(s, next);
		} else if (i > 0)
			snooze_until(next, B_SYSTEM_TIMEBASE);
		if (plane && !post && sReverted)
			break;	/* the timer fired early or a flip failed: the post-revert sampling takes over */
		bool flipping = flips && sFlip.n > 0;
		bigtime_t t = system_time();
		uint64 addr = (uint64)(rd(HUBP0_ADDRESS_HIGH) & 0xffff) << 32 | rd(HUBP0_ADDRESS);
		uint64 inuse = (uint64)(rd(HUBP0_EARLIEST_INUSE_HIGH) & 0xffff) << 32
			| rd(HUBP0_EARLIEST_INUSE);
		uint32 otg = rd(0x14004), status = rd(0x14024), frame = rd(0x14030) & 0xffffff;
		uint32 be = rd(sSnapRegs[SNAP_BE_EN]), hpd = rd(sSnapRegs[SNAP_HPD]);
		if (i == 0) {
			addr0 = addr;
			inuse0 = inuse;
		} else {
			uint32 fps = (uint32)(((frame - frame0) & 0xffffff) * 1000000ull / (t - t0));
			stalls += fps + 2 < sLitFps || fps > sLitFps + 2;
			moved += !flipping && (addr != addr0 || inuse != inuse0);
		}
		if (flipping)
			moved += (addr != sFlip.mc[0] && addr != sFlip.mc[1])
				|| (inuse != sFlip.mc[0] && inuse != sFlip.mc[1]);
		else
			moved += expect != 0 && (addr != expect || inuse != expect);
		dark += !(otg & 1) || !(be & 1) || !((hpd >> 1) & 1);
		for (size_t r = 0; r < sizeof(sSnapRegs) / sizeof(sSnapRegs[0]); r++) {
			uint32 m = r == SNAP_FE ? ~FE_STEREOSYNC : ~0u;
			uint32 v = rd(sSnapRegs[r]);
			if (((v ^ sSnap[r]) & m) != 0 && differ++ < 16)
				report("%s: t+%2d s [0x%05x] 0x%08x, load-time 0x%08x\n", s, i, sSnapRegs[r], v,
					sSnap[r]);
		}
		report("%s: t+%2d s HUBP0 addr 0x%llx inuse 0x%llx OTG0 ctl 0x%08x status 0x%08x"
			" frame %u lit DIG BE_EN 0x%08x HPD 0x%08x sense %u\n", s, i,
			(unsigned long long)addr, (unsigned long long)inuse, otg, status, frame, be,
			hpd, (hpd >> 1) & 1);
		if (plane) {
			uint64 dcAddr = 0;
			bool dcPending = false;
			status_t fs = sReverted ? B_NO_INIT
				: kBackends[0]->flip_status(sBackend, 0, &dcAddr, &dcPending);
			uint32 flip = rd(HUBP0_FLIP_CONTROL), uf = rd(OPTC0_INPUT_GLOBAL_CONTROL);
			uint32 hc = rd(HUBP0_DCHUBP_CNTL), cur = rd(CURSOR0_CONTROL), smu = rd(SMU_C2PMSG_91);
			uint32 rg, b;
			bool torn = !read_crc(&rg, &b, &crcRetry);
			uint32 crc = rg ^ (b << 7 | b >> 25);
			uint32 otgUf = (uf >> 10) & 1, hubpUf = (hc >> 28) & 7;
			pend += ((flip >> 8) & 1) || (fs == B_OK && dcPending);
			gated += fs == B_NOT_ALLOWED;
			under += otgUf || hubpUf;
			other += (cur & 1) || smu != 1 || (fs != B_OK && fs != B_NOT_ALLOWED && !sReverted);
			crcTorn += torn;
			if (i == 1)
				crc1 = crc;
			crcMoved += !post && !flipping && i > 1 && !torn && crc != crc1;
			report("%s: t+%2d s flip_status %s pending %d in use 0x%llx; FLIP_CONTROL pending %u;"
				" underflow OTG %u HUBP %u; CRC RG 0x%08x B 0x%08x%s; cursor %u; SMU resp 0x%x\n",
				s, i, sReverted ? "not called (reverted)" : fs == B_NOT_ALLOWED
					? "HUBP POWER-GATED" : fs == B_OK ? "ok" : strerror(fs), dcPending,
				(unsigned long long)dcAddr, (flip >> 8) & 1, otgUf, hubpUf, rg, b,
				torn ? " (TORN READ)" : "", cur & 1, smu);
			if (flipping)
				report("%s: t+%2d s flips %u, latency frames 0/1/2/3+ %u/%u/%u/%u max %lld us,"
					" timeouts %u, CRC unknown %u unchanged %u lag %u\n", s, i, sFlip.n,
					sFlip.hist[0], sFlip.hist[1], sFlip.hist[2], sFlip.hist[3],
					(long long)sFlip.maxUs, sFlip.timeouts, sFlip.crcUnknown, sFlip.crcSame,
					sFlip.crcLag);
			if (!post && moved + pend + gated + under + other + stalls + dark + differ != 0) {
				revert("sampler failure");
				break;
			}
		}
		frame0 = frame;
		t0 = t;
	}
	bool ok = stalls == 0 && moved == 0 && dark == 0 && differ == 0;
	report("%s: %d s sampling %s: frame rate outside %u +- 2/s %u, HUBP0 address %s %u,"
		" OTG0/DIG BE/HPD off %u, OTG0 timing/DIG/HPD differ from the snapshot %u\n", s, i - 1,
		ok ? "PASS" : "FAIL", sLitFps, stalls, expect != 0 ? "not the expected surface" : "changed",
		moved, dark, differ);
	if (plane) {
		bool pok = pend == 0 && gated == 0 && under == 0 && other == 0 && crcMoved == 0
			&& crcTorn == 0;
		report("%s: plane checks %s: expected 0x%llx; flip pending %u, HUBP power-gated %u,"
			" underflow %u, CRC changes %u (from t+1 s, static and before a revert only) torn"
			" reads %u retried %u, cursor on / SMU not OK /"
			" flip_status error %u\n", s, pok ? "PASS" : "FAIL", (unsigned long long)expect,
			pend, gated, under, crcMoved, crcTorn, crcRetry, other);
		ok = ok && pok;
	}
	return ok;
}

/* P1c.3: EDID bytes, block checksums and the base block's detailed timings */
static void
report_edid(uint32 conn, const uint8* e, size_t len)
{
	for (size_t i = 0; i < len; i += 32) {
		char hex[65] = "";
		for (size_t j = 0; j < 32 && i + j < len; j++)
			snprintf(hex + 2 * j, 3, "%02x", e[i + j]);
		report("detect: link %u edid %03x: %s\n", conn, (unsigned)i, hex);
	}
	for (size_t b = 0; b + 128 <= len; b += 128) {
		uint8 sum = 0;
		for (int i = 0; i < 128; i++)
			sum += e[b + i];
		report("detect: link %u edid block %u tag 0x%02x checksum %s\n", conn,
			(unsigned)(b / 128), e[b], sum == 0 ? "ok" : "BAD");
	}
	/* the first detailed timing is the preferred mode (EDID 1.3+) */
	for (int d = 54; d <= 108 && len >= 128; d += 18) {
		const uint8* t = e + d;
		uint32 khz = (t[0] | t[1] << 8) * 10;
		if (khz == 0)
			continue;	/* display descriptor, not a timing */
		uint32 ha = t[2] | (t[4] >> 4) << 8, hb = t[3] | (t[4] & 0xf) << 8;
		uint32 va = t[5] | (t[7] >> 4) << 8, vb = t[6] | (t[7] & 0xf) << 8;
		if (ha + hb == 0 || va + vb == 0)
			continue;
		uint32 mhz = (uint32)((uint64)khz * 1000000 / ((ha + hb) * (va + vb)));
		report("detect: link %u %s timing %ux%u@%u.%03u Hz pixel clock %u kHz htotal %u"
			" vtotal %u%s\n", conn, d == 54 ? "preferred" : "detailed", ha, va, mhz / 1000,
			mhz % 1000, khz, ha + hb, va + vb, t[17] & 0x80 ? " interlaced" : "");
	}
}

/* P1c.3: detect every physical link with only the DDC/I2C engine writable */
static void
detect_links(void)
{
	static uint8 edid[2048];
	uint32 seq = trace_seq(), n = kBackends[0]->connector_count(sBackend);
	report("--- detect from write seq %u: gate %d (DDC/I2C only)\n", seq, GATE_DDC);
	for (uint32 i = 0; i < n; i++) {
		dcn_connection c;
		memset(&c, 0, sizeof(c));
		gHost.gate = GATE_DDC;
		bigtime_t t0 = system_time();
		status_t st = kBackends[0]->detect(sBackend, i, &c);
		gHost.gate = GATE_CLOSED;
		report("detect: link %u: %s, connected %u, %lld us\n", i,
			st == B_UNSUPPORTED ? "skipped (not a physical connector)"
				: st == B_OK ? "detected" : "FAILED", c.connected,
			(long long)(system_time() - t0));
		size_t len = sizeof(edid);
		if (st == B_OK && c.connected
			&& kBackends[0]->read_edid(sBackend, i, edid, &len) == B_OK)
			report_edid(i, edid, len);
	}
	trace_report(seq, false);
	report("detect: writes from seq %u to %u in /dev/" TRACE_DEVICE "; deny list hits %u;"
		" REG_WAIT timeouts %u\n", seq, trace_seq(), trace_deny_hits(),
		hdcn_regwait_timeouts());
}

/*
 * P1c.1c items 2-3 inside the plan: a 1 kHz timer on every CPU (the DC
 * worker may run on any) whose hook clobbers xmm0-15 (Haiku's interrupt
 * entry must save and restore the interrupted DML's state) while DML
 * validates the same state again; the backend compares every run's DML
 * hash with the first (dump: "p1d: DML ...").
 */
static int32 sStormTicks, sStormBad, sStormCpus;
static timer sStormTimers[64];

static int32
storm_hook(timer* t)
{
	uint64 pat = 0x5aa5c33c00000000ull | (uint32)(atomic_get(&sStormTicks) + 1), back;
	__asm__ __volatile__(
		"movq %1, %%xmm0\n\tpshufd $0, %%xmm0, %%xmm0\n\t"
		"movdqa %%xmm0, %%xmm1\n\tmovdqa %%xmm0, %%xmm2\n\tmovdqa %%xmm0, %%xmm3\n\t"
		"movdqa %%xmm0, %%xmm4\n\tmovdqa %%xmm0, %%xmm5\n\tmovdqa %%xmm0, %%xmm6\n\t"
		"movdqa %%xmm0, %%xmm7\n\tmovdqa %%xmm0, %%xmm8\n\tmovdqa %%xmm0, %%xmm9\n\t"
		"movdqa %%xmm0, %%xmm10\n\tmovdqa %%xmm0, %%xmm11\n\tmovdqa %%xmm0, %%xmm12\n\t"
		"movdqa %%xmm0, %%xmm13\n\tmovdqa %%xmm0, %%xmm14\n\tmovdqa %%xmm0, %%xmm15\n\t"
		"movq %%xmm15, %0" : "=r"(back) : "r"(pat));
	if (back != (pat & 0xffffffffull) * 0x100000001ull)
		atomic_add(&sStormBad, 1);
	atomic_add(&sStormTicks, 1);
	return B_HANDLED_INTERRUPT;
}

static void
storm_start(void* unused, int cpu)
{
	if (cpu < (int)(sizeof(sStormTimers) / sizeof(sStormTimers[0]))) {
		add_timer(&sStormTimers[cpu], storm_hook, 1000, B_PERIODIC_TIMER);
		atomic_add(&sStormCpus, 1);
	}
}

static void
dml_storm(const char* s, uint32 conn, const dcn_mode* m, const dcn_surface* a)
{
	enum { QUIET = 5, MAX_STORM = 2000 };
	status_t st = B_OK;
	uint32 n = 0;
	for (int i = 0; i < QUIET && st == B_OK; i++)
		st = kBackends[0]->validate_mode(sBackend, conn, m, a);
	if (st != B_OK) {
		report("%s: DML validate failed (%s); no storm run\n", s, strerror(st));
		return;
	}
	sStormTicks = sStormBad = sStormCpus = 0;
	bigtime_t t0 = system_time();
	call_all_cpus_sync(storm_start, NULL);
	while (st == B_OK && n < MAX_STORM && system_time() - t0 < 2000000) {
		st = kBackends[0]->validate_mode(sBackend, conn, m, a);
		n++;
	}
	bigtime_t dt = system_time() - t0;
	int cpus = atomic_get(&sStormCpus);
	for (int i = 0; i < cpus; i++)
		cancel_timer(&sStormTimers[i]);
	report("%s: DML storm: %d quiet runs, then %u runs under a 1 kHz xmm-clobbering timer on"
		" each of %d CPUs, %d ticks in %lld us, hook readback errors %d, last status %s\n", s,
		QUIET, n, cpus, (int)atomic_get(&sStormTicks), (long long)dt,
		(int)atomic_get(&sStormBad), strerror(st));
}

/*
 * P1d.1: the modeset under GATE_PLAN. Every register write is dropped and
 * recorded with the value it would replace; DMUB commands are published
 * only by a DMCUB_INBOX1_WPTR write (refused, so the DMCUB never sees them)
 * and SMU messages only by C2PMSG_67 (refused; C2PMSG_91 keeps its last
 * "done", so DC reads OK without waiting). The VRAM buffers are not touched.
 * storm: the same prelude, then only the DML storm. commit (P1d.2): the same
 * prelude (reads only), then set_mode ADOPT without a plane under GATE_COMMIT.
 */
enum { RUN_PLAN = 1, RUN_PLAN_FULL, RUN_PLAN_ADOPT, RUN_STORM, RUN_COMMIT, RUN_PLANE, RUN_FLIPS,
	RUN_SOAK, RUN_ADOPT };
static const char* const kRun[] = { "detect", "plan", "plan-full", "plan-adopt", "storm", "commit",
	"plane", "flips", "soak", "adopt" };

/* P1d.3: wait until HUBP0 EARLIEST_INUSE is mc (the switch has latched) */
static void
wait_inuse(const char* s, const char* what, uint64 mc)
{
	bigtime_t t0 = system_time(), dt;
	uint64 e;
	do {	/* plan 5.3: poll every 500 us, 100 ms timeout */
		e = (uint64)(rd(HUBP0_EARLIEST_INUSE_HIGH) & 0xffff) << 32 | rd(HUBP0_EARLIEST_INUSE);
		dt = system_time() - t0;
		if (e != mc)
			snooze(500);
	} while (e != mc && dt < 100000);
	report("%s: EARLIEST_INUSE 0x%llx: %s %s after %lld us\n", s, (unsigned long long)e, what,
		e == mc ? "reached" : "NOT reached", (long long)dt);
}

/*
 * P1d.3 after set_mode: the lit path on buffer A until 1 s before the
 * dead-man deadline (any failure reverts at once), then wait for the timer's
 * revert, confirm EARLIEST_INUSE is the GOP surface again and sample 3 s
 * more (registers only; no DC call after the revert).
 */
static void
plane_watch(const char* s, bool ok, bigtime_t deadline, uint64 mcA, uint64 mcGop)
{
	if (!ok)
		revert("plane stage failed or refused a write");
	else {
		wait_inuse(s, "buffer A", mcA);
		sample_lit_path(s, (int)((deadline - system_time()) / 1000000) - 1, mcA, true);
		if (sFlip.from != 0) {	/* P1d.4/5: the loop thread reverts; the timer is the backstop */
			flip_report(s);
			revert("flip loop done, 1 s before the deadline");
		}
	}
	while (!sReverted && system_time() < deadline + 2000000)
		snooze(10000);
	cancel_timer(&sRevertTimer);
	if (!sReverted)
		revert("the timer had not fired 2 s after the deadline");
	wait_inuse(s, "the GOP surface after the revert", mcGop);
	scanout_release();
	sample_lit_path("plane after revert", 3, mcGop, true);
}

static void
run_plan(int mode, int seconds)
{
	const char* s = kRun[mode];
	bool full = mode == RUN_PLAN_FULL;
	static uint8 edid[2048];
	size_t len = sizeof(edid);
	dcn_mode live, m;
	dcn_surface gop, a, b;
	uint32 conn;
	uint32 seq = trace_seq();
	report("--- %s from write seq %u: gate %d (every write dropped and recorded;"
		" DMCUB and SMU mailbox closed)\n", s, seq, GATE_PLAN);
	gHost.gate = GATE_PLAN;
	status_t st = kBackends[0]->adopt_boot(sBackend, &live, &gop, &conn);
	if (st != B_OK) {
		report("%s: adopt_boot: %s; stop\n", s, strerror(st));
		goto out;
	}
	st = kBackends[0]->read_edid(sBackend, conn, edid, &len);
	if (st != B_OK || len < 128 || !rdcn_dtd(edid + 54, &m)) {
		report("%s: no preferred EDID timing on conn %u; stop\n", s, conn);
		goto out;
	}
	live.clock_khz = same_geometry(&live, &m) ? m.clock_khz : 0;
	report_adopt(s, &live, &gop, conn, live.clock_khz != 0
		? "sink EDID preferred DTD has the live geometry" : "NO EDID DTD with the live geometry");
	bool atLoad = sBootAdopted && same_geometry(&sBootMode, &live)
		&& sBootSurface.carve_offset == gop.carve_offset
		&& sBootSurface.pitch_bytes == gop.pitch_bytes && sBootConn == conn;
	report("%s: EDID preferred mode %ux%u %u kHz hsync %u-%u %c vsync %u-%u %c; equal to the"
		" load-time adopt: %s\n", s, m.hdisplay, m.vdisplay, m.clock_khz, m.hsync_start,
		m.hsync_end, m.flags & DCN_MODE_PHSYNC ? '+' : '-', m.vsync_start, m.vsync_end,
		m.flags & DCN_MODE_PVSYNC ? '+' : '-', atLoad ? "yes" : "NO");
	if (!scanout_buffer(0, m.hdisplay, m.vdisplay, &a)
		|| !scanout_buffer(1, m.hdisplay, m.vdisplay, &b)) {
		report("%s: buffers A/B do not fit %ux%u; stop\n", s, m.hdisplay, m.vdisplay);
		goto out;
	}
	if (mode == RUN_STORM) {
		dml_storm(s, conn, &m, &a);
		goto out;
	}
	if (mode >= RUN_COMMIT) {
		bool pl = mode >= RUN_PLANE;
		uint64 gopMc = (uint64)(sGopHi & 0xffff) << 32 | sGopLo;
		if (live.clock_khz == 0 || !atLoad) {
			report("%s: the live mode is not the EDID preferred DTD and the load-time adopt;"
				" stop (nothing written)\n", s);
			goto out;
		}
		/* the buffer first: a failed fill stops before any register write */
		if (pl && (gopMc != gHost.fb_mc_base + gop.carve_offset
				|| !scanout_fill(sBar0, sBar0Size, &gop, &a, mode >= RUN_FLIPS ? &b : NULL))) {
			report("%s: buffer A (B) not verified, or the load-time HUBP0 address 0x%llx is not the"
				" adopted surface; stop (no register written)\n", s, (unsigned long long)gopMc);
			goto out;
		}
		uint32 cseq = trace_seq();
		trace_commit_begin(m.clock_khz);
		report("--- %s (P1d.%c) from write seq %u: gate %d\n", s, "2345"[mode - RUN_COMMIT], cseq,
			GATE_COMMIT);
		bigtime_t deadline = system_time() + seconds * 1000000LL;
		if (pl && add_timer(&sRevertTimer, revert_hook, seconds * 1000000LL,
				B_ONE_SHOT_RELATIVE_TIMER) != B_OK) {
			report("%s: add_timer failed; stop (no register written)\n", s);
			goto out;
		}
		gHost.gate = GATE_COMMIT;
		sCommitted = true;
		bigtime_t t0 = system_time();
		st = kBackends[0]->set_mode(sBackend, conn, &m, pl ? &a : NULL, DCN_SETMODE_ADOPT);
		gHost.gate = GATE_PLAN;
		uint32 end = trace_seq();
		report("%s: set_mode(ADOPT, %s) -> %s after %lld us\n", s,
			pl ? "plane on buffer A" : "no plane", strerror(st), (long long)(system_time() - t0));
		bool clean;
		if (pl && sPlaneSeq > cseq) {
			clean = trace_commit_report(cseq, sPlaneSeq, "plane commit part");
			clean = trace_commit_report(sPlaneSeq, end, "plane plane part") && clean;
		} else
			clean = trace_commit_report(cseq, end, s);
		report("%s: %s; hard-deny hits %u; lit path %s; revert timer %d s: %s\n", s,
			st == B_OK ? "seamless adopted (flag survived dc_commit_streams)"
				: "NOT adopted (stopped; no fallback to the full path)", trace_deny_hits(),
			clean ? "clean" : "REFUSED WRITES, see above", seconds,
			pl ? "armed (HUBP0 back to the GOP surface)" : "no-op (no plane)");
		if (mode >= RUN_FLIPS) {
			sFlip.buf[0] = a;
			sFlip.buf[1] = b;
			sFlip.mc[0] = gHost.fb_mc_base + a.carve_offset;
			sFlip.mc[1] = gHost.fb_mc_base + b.carve_offset;
			/* flips: 3 s static on A first; soak: flips only in the last 61 s */
			sFlip.from = mode == RUN_FLIPS ? deadline - (seconds - 3) * 1000000LL
				: deadline - 61000000LL;
			report("%s: flip loop from %lld s before the deadline, bar %u px grey, %u px/flip\n",
				s, (long long)((deadline - sFlip.from) / 1000000), SCANOUT_BAR_W, SCANOUT_BAR_STEP);
		}
		if (pl)
			plane_watch(s, st == B_OK && clean, deadline, gHost.fb_mc_base + a.carve_offset,
				gopMc);
		goto out;
	}
	/* P2a.2a variant S: the plane on the adopted surface, as bringup_commit, and no flip */
	bool onGop = mode == RUN_PLAN_ADOPT;
	if (onGop)
		report("%s: plane on the adopted surface MC 0x%llx (load-time HUBP0 0x%llx), scanout"
			" validator %s\n", s, (unsigned long long)(gHost.fb_mc_base + gop.carve_offset),
			(unsigned long long)((uint64)(sGopHi & 0xffff) << 32 | sGopLo),
			scanout_valid(&gop) ? "accepts it" : "REJECTS it");
	uint32 pseq = trace_seq();
	trace_commit_begin(m.clock_khz);	/* the DMUB allowlist labels the plan's commands */
	bigtime_t t0 = system_time();
	st = kBackends[0]->set_mode(sBackend, conn, &m, onGop ? &gop : &a,
		full ? 0 : onGop ? DCN_SETMODE_ADOPT | DCN_SETMODE_NO_CRC : DCN_SETMODE_ADOPT);
	report("%s: set_mode(%s, %s at 0x%llx) -> %s after %lld us\n", s,
		full ? "full path" : onGop ? "ADOPT | NO_CRC" : "ADOPT", onGop ? "adopted surface" : "buffer A",
		(unsigned long long)(onGop ? gop.carve_offset : a.carve_offset), strerror(st),
		(long long)(system_time() - t0));
	uint32 fseq = trace_seq();	/* the flip to B is P1d.4: reported apart */
	if (st == B_OK) {
		uint64 addr = 0, count = 0, ts = 0;
		bool pending = false;
		if (!onGop) {
			st = kBackends[0]->set_surface(sBackend, 0, &b, DCN_FLIP_VSYNC);
			report("%s: flip to buffer B at 0x%llx -> %s\n", s, (unsigned long long)b.carve_offset,
				strerror(st));
		}
		st = kBackends[0]->flip_status(sBackend, 0, &addr, &pending);
		report("%s: flip_status -> %s: in use 0x%llx pending %d (writes dropped: the"
			" flip never latches, so pending 1 and in use unknown = ~0%s)\n", s, strerror(st),
			(unsigned long long)addr, pending, onGop ? "; on the adopted surface the HUBP"
			" already scans the requested address: pending 0 expected" : "");
		st = kBackends[0]->get_vblank(sBackend, 0, &count, &ts);
		report("%s: get_vblank -> %s: count %llu at %lld ns\n", s, strerror(st),
			(unsigned long long)count, (long long)ts);
	}
	if (sPlaneSeq > pseq) {	/* what P1d.2 (commit), P1d.3 (plane) and P1d.4 (flip) would refuse */
		trace_commit_report(pseq, sPlaneSeq, "plan commit part");
		trace_commit_report(sPlaneSeq, fseq, "plan plane part");
		trace_commit_report(fseq, trace_seq(), "plan flip part");
	}
out:
	gHost.gate = GATE_CLOSED;
	trace_report(seq, false);
	report("%s: writes from seq %u to %u in /dev/" TRACE_DEVICE "; REG_WAIT timeouts %u (since"
		" load); deny list hits %u\n", s, seq, trace_seq(), hdcn_regwait_timeouts(),
		trace_deny_hits());
	report_state(s);
}

/*
 * P1c.2a (dry): dmub, create, then dc_hardware_init with every write dropped.
 * P1c.2b: the same with dc_hardware_init's writes real (GATE_OPEN: all but
 * the deny list, trace.c) and bios_golden_init skipped (dc_backend.c), then
 * 60 s of lit-path sampling. P1c.3 (detect): hwinit, then detect_links
 * before the sampling.
 */
static status_t
cmd_hwinit(bool dry, bool detect, int plan, int seconds)
{
	const char* s = plan ? kRun[plan] : detect ? "detect" : dry ? "hwinit-dry" : "hwinit";
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	report("--- %s (P%s)\n", s, plan == RUN_SOAK ? "1d.5" : plan == RUN_FLIPS ? "1d.4"
		: plan == RUN_PLANE ? "1d.3" : plan == RUN_COMMIT ? "1d.2"
		: plan == RUN_STORM ? "1c.1c"
		: plan == RUN_PLAN_ADOPT ? "2a.2a" : plan ? "1d.1" : detect ? "1c.3" : dry ? "1c.2a" : "1c.2b");
	if (!p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) || !psp_checks(&g)) {
		report("%s: refused: checks failed now (nothing written)\n", s);
		return B_NOT_ALLOWED;
	}
	status_t st = worker_start();
	if (st != B_OK)
		return st;
	sStageSeq = trace_seq();
	gHost.gate = GATE_DMUB;
	st = psp_load_dmcub();
	bigtime_t t0 = system_time();
	if (st == B_OK) {
		gHost.ops.create_stop = dry ? DCN_CREATE_DRY_HWINIT : DCN_CREATE_HWINIT;
		gHost.ops.stage = host_stage;
		st = kBackends[0]->create(&gHost.ops, &gHost, &sBackend);
	}
	bool hw = gHost.gate == (dry ? GATE_DRY : GATE_OPEN);
	gHost.gate = GATE_CLOSED;
	report("%s: %s after %lld us; REG_WAIT timeouts %u; deny list hits %u\n", s,
		!hw ? "did not reach dc_hardware_init" : st == B_OK ? "dc_hardware_init returned"
			: "dc_hardware_init FAILED", (long long)(system_time() - t0),
		hdcn_regwait_timeouts(), trace_deny_hits());
	trace_report(sStageSeq, false);
	report_state(s);
	report("%s: dc_hardware_init writes from seq %u to %u in /dev/" TRACE_DEVICE "\n", s,
		sStageSeq, trace_seq());
	if (detect && hw && st == B_OK)
		detect_links();
	if (plan && hw && st == B_OK)
		run_plan(plan, seconds);
	if (!dry && hw) {
		if (plan < RUN_PLANE)	/* plane_watch sampled */
			sample_lit_path(s, seconds, 0, false);
		report("%s: scanout gate after %d s: %s\n", s, seconds,
			p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) ? "PASS" : "FAIL");
	}
	return st;
}

/* one DC bring-up per boot, by a text command or the graphics path (plan 2.3) */
static bool
claim(void)
{
	void* p;
	if (atomic_test_and_set(&sCommandRan, 1, 0) != 0)
		return false;
	if (create_area(GUARD_AREA, &p, B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
			B_KERNEL_READ_AREA) < 0)
		report("reload guard: create_area failed\n");
	return true;
}

/* decision 15: UP with a refused DMUB command is UP-DEGRADED (desktop on the adopted mode;
 * the P2b modeset path must refuse while this is non-zero) */
static uint32 sDmubRefused;

/* the live pipe the bring-up takes over (detect step), for the commit step */
static struct {
	dcn_mode m;
	dcn_surface gop;
	uint32 conn;
	bool hw;
	bool rebuild;		/* fix B: the GOP buffer is smaller than the timing; gop is the native
				 * surface, the commit adopts without a plane, then the front-end rebuild */
	const uint8* edid;	/* the sink's, from detect */
} sLive;

/* the run_plan prelude, reads only: the lit mode is the sink's preferred DTD and the load-time
 * adopt, and the surface is Haiku's boot frame buffer */
static status_t
bringup_adopt(const char* s)
{
	static uint8 edid[2048];
	size_t len = sizeof(edid);
	dcn_mode live;
	dcn_surface* gop = &sLive.gop;
	status_t st = kBackends[0]->adopt_boot(sBackend, &live, gop, &sLive.conn);
	if (st != B_OK) {
		report("%s: adopt_boot: %s\n", s, strerror(st));
		return st;
	}
	st = kBackends[0]->read_edid(sBackend, sLive.conn, edid, &len);
	if (st != B_OK || len < 128 || !rdcn_dtd(edid + 54, &sLive.m)
		|| !same_geometry(&live, &sLive.m)) {
		report("%s: no preferred EDID timing with the live geometry on conn %u\n", s, sLive.conn);
		return B_BAD_VALUE;
	}
	live.clock_khz = sLive.m.clock_khz;
	sLive.edid = edid;
	report_adopt(s, &live, gop, sLive.conn, "sink EDID preferred DTD has the live geometry");
	uint64 gopMc = (uint64)(sGopHi & 0xffff) << 32 | sGopLo;
	bool atLoad = sBootAdopted && same_geometry(&sBootMode, &live)
		&& sBootSurface.carve_offset == gop->carve_offset
		&& sBootSurface.pitch_bytes == gop->pitch_bytes && sBootConn == sLive.conn;
	if (!atLoad || gopMc != gHost.fb_mc_base + gop->carve_offset || sFbPhys == 0
		|| sHaikuOff != (int64)gop->carve_offset || !scanout_valid(gop)) {
		report("%s: the live pipe is not the load-time adopt on Haiku's boot frame buffer"
			" (HUBP0 0x%llx, Haiku VRAM offset %lld, surface valid %d)\n", s,
			(unsigned long long)gopMc, (long long)sHaikuOff, scanout_valid(gop));
		return B_BAD_VALUE;
	}
	dcn_surface std;
	int plan = rdcn_gop_plan(&sLive.m, gop, sFbW, sFbH, sFbBpr, &std);
	if (plan == RDCN_GOP_FAIL) {
		report("%s: GOP surface offset 0x%llx pitch %u format %u, boot frame buffer %ux%u pitch %u:"
			" not adoptable on the %ux%u timing\n", s, (unsigned long long)gop->carve_offset,
			gop->pitch_bytes, gop->format, sFbW, sFbH, sFbBpr, sLive.m.hdisplay, sLive.m.vdisplay);
		return B_BAD_VALUE;
	}
	sLive.rebuild = plan == RDCN_GOP_REBUILD;
	if (sLive.rebuild) {
		report("%s: GOP buffer %ux%u pitch %u is smaller than the %ux%u timing (the loader's mode,"
			" scaled): adopt the stream without a plane, then the native front-end rebuild onto"
			" VRAM 0 pitch %u (fix B)\n", s, sFbW, sFbH, sFbBpr, sLive.m.hdisplay, sLive.m.vdisplay,
			std.pitch_bytes);
		*gop = std;
		scanout_adopt(gop);	/* the surface head 0 scans from now on */
	}
	return B_OK;
}

/* areas first (a failure stops before any commit write), then the P1d.3 commit with the plane on
 * the adopted surface, CRC off; the gate is GATE_CLOSED after it */
static status_t
bringup_commit(const char* s, bool fail)
{
	const dcn_surface* gop = &sLive.gop;
	size_t size = ((size_t)gop->pitch_bytes * gop->height + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	/* as the framebuffer driver: Haiku's boot frame buffer, write-combined (scanout.c fill) */
	sFbArea = map_physical_memory(DRIVER_NAME " frame buffer", sFbPhys, size,
		B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&sFb);
	sSharedArea = create_area(DRIVER_NAME " shared info", (void**)&sShared, B_ANY_KERNEL_ADDRESS,
		(RDCN_TAIL_OFFSET(sShared) + sizeof(struct rdcn_tail) + B_PAGE_SIZE - 1)
			& ~(B_PAGE_SIZE - 1), B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (sFbArea < 0 || sSharedArea < 0) {
		report("%s: frame buffer area %s, shared area %s\n", s, strerror(sFbArea < 0 ? sFbArea : 0),
			strerror(sSharedArea < 0 ? sSharedArea : 0));
		return sFbArea < 0 ? sFbArea : sSharedArea;
	}
	if (sLive.rebuild) {	/* fix B: the loader's picture at its own pitch would show as garbage */
		uint32* p = sFb;
		for (size_t i = 0; i < (size_t)gop->pitch_bytes / 4 * gop->height; i++)
			p[i] = 0xff000000;
		__asm__ __volatile__("sfence" ::: "memory");
		report("%s: native surface VRAM 0 %ux%u pitch %u cleared to black\n", s, gop->width,
			gop->height, gop->pitch_bytes);
	}
	/* what framebuffer_init fills (framebuffer.cpp): the accelerant builds its one mode from it */
	memset(sShared, 0, RDCN_TAIL_OFFSET(sShared) + sizeof(struct rdcn_tail));
	sShared->current_mode.virtual_width = gop->width;
	sShared->current_mode.virtual_height = gop->height;
	sShared->current_mode.space = B_RGB32;
	sShared->bytes_per_row = gop->pitch_bytes;
	/* P2a.5 (radeon_dcn.accelerant): the live timing, the sink EDID DTD with the OTG geometry */
	const dcn_mode* m = &sLive.m;
	sShared->current_mode.timing = rdcn_timing(m);
	strlcpy(sShared->name, "Radeon 780M (DCN 3.1.4)", sizeof(sShared->name));
	sShared->vram_size = sVramSize > UINT32_MAX ? UINT32_MAX : (uint32)sVramSize;
	/* the loader decoded the EDID the GOP read; no decoder here, so check it is this sink's */
	const edid1_info* e = get_boot_item(VESA_EDID_BOOT_INFO, NULL);
	const uint8* r = sLive.edid;
	if (e != NULL && e->vendor.prod_id == (r[10] | r[11] << 8) && e->vendor.serial == le32(r + 12)) {
		sShared->has_edid = true;
		memcpy(&sShared->edid_info, e, sizeof(*e));
	}
	report("%s: shared info %ux%u %u kHz, EDID %s\n", s, gop->width, gop->height, m->clock_khz,
		sShared->has_edid ? "boot EDID = the sink's (product, serial)"
			: "none (no boot EDID, or not the sink's)");
	uint32 cseq = trace_seq();
	trace_commit_begin(sLive.m.clock_khz);
	if (fail)
		trace_commit_abort("fail_at commit (driver settings)");
	report("--- %s commit from write seq %u: gate %d\n", s, cseq, GATE_COMMIT);
	gHost.gate = GATE_COMMIT;
	sCommitted = true;
	bigtime_t t0 = system_time();
	status_t st = kBackends[0]->set_mode(sBackend, sLive.conn, &sLive.m,
		sLive.rebuild ? NULL : gop, DCN_SETMODE_ADOPT | DCN_SETMODE_NO_CRC);
	gHost.gate = GATE_CLOSED;
	uint32 end = trace_seq();
	report("%s: set_mode(ADOPT | NO_CRC, %s) -> %s after %lld us\n", s, sLive.rebuild
		? "no plane: the front-end rebuild adds it" : "plane on the adopted surface",
		strerror(st), (long long)(system_time() - t0));
	bool clean;
	if (sPlaneSeq > cseq) {
		clean = trace_commit_report(cseq, sPlaneSeq, "bring-up commit part");
		clean = trace_commit_report(sPlaneSeq, end, "bring-up plane part") && clean;
	} else
		clean = trace_commit_report(cseq, end, s);
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	bool gate = p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g);
	report("%s: hard-deny hits %u; lit path %s; scanout gate after: %s; write gate closed\n", s,
		trace_deny_hits(), clean ? "clean" : "REFUSED WRITES, see above", gate ? "PASS" : "FAIL");
	if (st == B_OK && (!clean || !gate || fail))
		st = B_ERROR;
	sDmubRefused = trace_dmub_refused();
	if (st == B_OK && sDmubRefused != 0)
		report("%s: DEGRADED: %u DMUB command(s) refused; native adopt only, modesets refused,"
			" DMUB inbox closed until reboot (decision 15)\n", s, sDmubRefused);
	return st;
}

/* the real steps (plan 2.1), from cmd_hwinit and run_plan's commit path */
static status_t
bringup_step(struct bringup* b, int i, bool fail)
{
	const char* s = "bring-up";
	struct p1a_gate g;
	status_t st;
	if (fail && i != STEP_COMMIT) {
		report("%s: fail_at %s (driver settings): failing it before it runs\n", s, kStep[i]);
		return B_ERROR;
	}
	report("--- %s: %s\n", s, kStep[i]);
	switch (i) {
		case STEP_CHECKS:
			if (!sReady)
				return B_NOT_ALLOWED;
			if (!claim()) {
				report("%s: a text command already ran this boot\n", s);
				return B_BUSY;
			}
			memset(&g, 0, sizeof(g));
			if (!p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) || !psp_checks(&g))
				return B_NOT_ALLOWED;
			return worker_start();
		case STEP_DMUB:
			sStageSeq = trace_seq();
			gHost.gate = GATE_DMUB;
			st = psp_load_dmcub();
			gHost.gate = GATE_CLOSED;
			return st;
		case STEP_CREATE:
		{
			bigtime_t t0 = system_time();
			/* hwinit runs inside create: stop after the core when no step may go past it */
			bool core = b->stopAfter == STEP_CREATE || b->failAt == STEP_HWINIT;
			gHost.gate = GATE_DMUB;
			gHost.ops.create_stop = core ? DCN_CREATE_STOP_AFTER_CORE : DCN_CREATE_HWINIT;
			gHost.ops.stage = host_stage;
			st = kBackends[0]->create(&gHost.ops, &gHost, &sBackend);
			sLive.hw = gHost.gate == GATE_OPEN;
			gHost.gate = GATE_CLOSED;
			report("%s: create (%s) -> %s, dc_hardware_init %s, after %lld us; REG_WAIT timeouts %u;"
				" deny list hits %u\n", s, core ? "stop after the core" : "hwinit", strerror(st),
				sLive.hw ? "ran" : "not reached", (long long)(system_time() - t0),
				hdcn_regwait_timeouts(), trace_deny_hits());
			trace_report(sStageSeq, false);
			return st;
		}
		case STEP_HWINIT:
			return sLive.hw ? B_OK : B_ERROR;
		case STEP_DETECT:
			detect_links();
			return bringup_adopt(s);
		default:
			return bringup_commit(s, fail);
	}
}

static void ms_up(void);
static void hpd_start(void);

static status_t
rdcn_bringup(struct bringup* b)
{
	bigtime_t t0 = system_time();
	bool first = atomic_get(&b->state) == BU_IDLE;
	status_t st = bringup_run(b);
	if (first && st == B_OK) {
		ms_up();
		if (sLive.rebuild) {	/* fix B: the P2b.6 native front-end rebuild, under GATE_MODESET */
			st = rdcn_modeset(&sMs, 0, &sMs.native, RDCN_MS_FORCE);
			report("%s: native front-end rebuild onto VRAM 0 pitch %u -> %s\n", b->name,
				sLive.gop.pitch_bytes, strerror(st));
			if (st != B_OK) {
				b->result = st;
				atomic_set(&b->state, BU_FAILED);
			}
		}
		if (st == B_OK && sHotplug)
			hpd_start();
	}
	if (first && st != B_BUSY)
		report("%s: %s (%s) after %lld us; worker stack high water %u; writes done %u"
			" refused %u; DMUB commands refused %u\n", b->name, st != B_OK
				? "FAILED, sticky until reboot" : sDmubRefused != 0 ? "UP-DEGRADED" : "UP",
			strerror(st), (long long)(system_time() - t0), worker_stack_high_water(),
			gHost.writes_done, gHost.writes_dropped, sDmubRefused);
	return st;
}

/*
 * P2a.2b adopt <s>: the graphics node's bring-up steps (bringup_step, so the
 * same code app_server will run; its own machine, so the settings' fail_at /
 * stop_after do not apply), then a kernel thread samples the lit path once a
 * second for <s> s while the framebuffer driver's desktop stays live;
 * registers only, no DC call, gate closed. Variant S has no dead-man revert:
 * the plane is on the surface the GOP scanned, so there is nothing to go back
 * to; a sampler failure is logged only.
 */
static struct bringup sAdoptBu = { BU_IDLE, B_NO_INIT, -1, STEP_COUNT - 1, bringup_step, "adopt" };
static thread_id sAdoptThread = -1;
static int32 sAdoptStop, sAdoptSeconds;

static int32
adopt_sampler(void* unused)
{
	const char* s = "adopt sampler";
	int seconds = sAdoptSeconds;
	uint64 mc = gHost.fb_mc_base + sLive.gop.carve_offset;
	uint32 stalls = 0, moved = 0, dark = 0, differ = 0, under = 0, pend = 0, other = 0, bad = 0;
	uint32 dropped0 = gHost.writes_dropped, frame0 = rd(OTG0_FRAME_COUNT) & 0xffffff;
	bigtime_t start = system_time(), t0 = start;
	int i;
	report("%s: %d s from now, every second: frame rate 60 +- 2, HUBP0 address and EARLIEST_INUSE"
		" == 0x%llx, OTG0/DIG/HPD as at load (DIG FE bit 8 masked), underflow OTG/HUBP, flip"
		" pending, cursor off, SMU resp 1; a line per bad second (first 32), a summary every 30 s;"
		" no revert (variant S)\n", s, seconds, (unsigned long long)mc);
	for (i = 1; i <= seconds && atomic_get(&sAdoptStop) == 0; i++) {
		snooze_until(start + i * 1000000LL, B_SYSTEM_TIMEBASE);
		bigtime_t t = system_time();
		uint32 frame = rd(OTG0_FRAME_COUNT) & 0xffffff;
		uint32 fps = (uint32)(((frame - frame0) & 0xffffff) * 1000000ull / (t - t0));
		uint64 addr = (uint64)(rd(HUBP0_ADDRESS_HIGH) & 0xffff) << 32 | rd(HUBP0_ADDRESS);
		uint64 inuse = inuse_mc();
		uint32 otg = rd(0x14004), be = rd(sSnapRegs[SNAP_BE_EN]), hpd = rd(sSnapRegs[SNAP_HPD]);
		uint32 uf = rd(OPTC0_INPUT_GLOBAL_CONTROL), hc = rd(HUBP0_DCHUBP_CNTL);
		uint32 flip = rd(HUBP0_FLIP_CONTROL), cur = rd(CURSOR0_CONTROL), smu = rd(SMU_C2PMSG_91);
		uint32 diff = 0, otgUf = (uf >> 10) & 1, hubpUf = (hc >> 28) & 7;
		for (size_t r = 0; r < sizeof(sSnapRegs) / sizeof(sSnapRegs[0]); r++) {
			uint32 m = r == SNAP_FE ? ~FE_STEREOSYNC : ~0u;
			diff += ((rd(sSnapRegs[r]) ^ sSnap[r]) & m) != 0;
		}
		bool b[] = { fps < 58 || fps > 62, addr != mc || inuse != mc,
			!(otg & 1) || !(be & 1) || !((hpd >> 1) & 1), diff != 0, otgUf || hubpUf,
			((flip >> 8) & 1) != 0, (cur & 1) || smu != 1 };
		stalls += b[0];
		moved += b[1];
		dark += b[2];
		differ += b[3];
		under += b[4];	/* the status bits are sticky (no write may clear them): seconds since the first */
		pend += b[5];
		other += b[6];
		if ((b[0] || b[1] || b[2] || b[3] || b[4] || b[5] || b[6]) && bad++ < 32)
			report("%s: t+%d s BAD: %u fps, HUBP0 0x%llx inuse 0x%llx, OTG0 ctl 0x%08x DIG BE_EN"
				" 0x%08x HPD 0x%08x, %u snapshot registers differ, underflow OTG %u HUBP %u, flip"
				" pending %u, cursor %u, SMU 0x%x\n", s, i, fps, (unsigned long long)addr,
				(unsigned long long)inuse, otg, be, hpd, diff, otgUf, hubpUf, (flip >> 8) & 1,
				cur & 1, smu);
		if (i % 30 == 0 || i == seconds)
			report("%s: t+%d s: %u fps; bad seconds: frame rate %u, address %u, off %u, differ %u,"
				" underflow %u, flip pending %u, cursor/SMU %u; writes refused since the commit"
				" %u\n", s, i, fps, stalls, moved, dark, differ, under, pend, other,
				gHost.writes_dropped - dropped0);
		frame0 = frame;
		t0 = t;
	}
	bool ok = stalls + moved + dark + differ + under + pend + other == 0
		&& gHost.writes_dropped == dropped0;
	report("%s: %s after %d of %d s%s: frame rate outside 60 +- 2/s %u, HUBP0 not 0x%llx %u,"
		" OTG0/DIG BE/HPD off %u, snapshot differs %u, underflow %u, flip pending %u, cursor on /"
		" SMU not 1 %u, writes refused %u\n", s, ok ? "PASS" : "FAIL", i - 1, seconds,
		atomic_get(&sAdoptStop) ? " (stopped: unload)" : "", stalls, (unsigned long long)mc, moved,
		dark, differ, under, pend, other, gHost.writes_dropped - dropped0);
	return 0;
}

static status_t
cmd_adopt(int seconds)
{
	static int32 ran;
	if (atomic_test_and_set(&ran, 1, 0) != 0)	/* the machine's sticky result would start a second sampler */
		return B_BUSY;
	report("--- adopt %d (P2a.2b): the graphics bring-up steps, then the sampler thread\n", seconds);
	status_t st = rdcn_bringup(&sAdoptBu);
	if (st != B_OK)
		return st;
	sAdoptSeconds = seconds;
	sAdoptThread = spawn_kernel_thread(adopt_sampler, DRIVER_NAME " adopt sampler",
		B_NORMAL_PRIORITY, NULL);
	st = sAdoptThread < 0 ? sAdoptThread : resume_thread(sAdoptThread);
	if (st != B_OK)
		report("adopt: sampler thread not started (%s); the commit stands\n", strerror(st));
	return st;
}

/*
 * P2a.5 retrace poller (plan 3.5): no vblank IRQ before P1e, so a kernel
 * thread watches OTG0's frame counter and, on each new frame, wakes the
 * semaphore's waiters (intel_extreme release_vblank_sem: only a negative
 * count, so it never accumulates). Register reads only. After an edge it
 * sleeps until 200 us before the earliest possible next edge (next_wake),
 * then polls every 250 us (10 ms when the counter stalls). Logs the period, frame rate, missed frames, underflow
 * status and its own CPU time every 60 s for 10 min, then every 10 min.
 * P2b.7: a new nominal (set before a head-0 commit), a counter jump over 2^20
 * (OTG0 restarted) or an edge after more than 50 ms (OTG0 off: the blank,
 * logged) re-seeds the statistics without counting misses.
 */
static int32 sRetraceSem = -1, sRetraceSem1 = -1;	/* sem_id; head 1's (P3.3a) */
static int64 sPollNominal;	/* ns; 0: the bring-up's mode. Set by a head-0 modeset (P2b plan 2.3 step 8) */
static int32 sPollMissed;	/* frames the poller missed since it started (a head-1 commit checks it) */
static thread_id sVblankThread = -1, sVblank1Thread = -1;
static int32 sVblankStop;

static uint64
period_ns(const dcn_mode* m)
{
	return (uint64)m->htotal * m->vtotal * 1000000 / m->clock_khz;
}

struct vstats {
	bigtime_t t0, last, minUs, maxUs;	/* first and last edge of the window; per-edge period */
	uint32 frame, frames, edges, missed;
};

/* an edge seen at t with OTG0 frame count frame (24 bits, wraps) */
static void
vstats_edge(struct vstats* v, bigtime_t t, uint32 frame)
{
	uint32 d = (frame - v->frame) & 0xffffff;
	if (v->edges++ == 0) {
		v->t0 = t;
		v->minUs = INT64_MAX;
		v->maxUs = 0;
	} else if (d > 0) {
		bigtime_t p = (t - v->last) / d;
		v->minUs = p < v->minUs ? p : v->minUs;
		v->maxUs = p > v->maxUs ? p : v->maxUs;
		v->frames += d;
		v->missed += d - 1;
	}
	v->last = t;
	v->frame = frame;
}

/* a new window starting at the last edge */
static void
vstats_reset(struct vstats* v)
{
	v->t0 = v->last;
	v->minUs = INT64_MAX;
	v->maxUs = 0;
	v->frames = v->missed = 0;
	v->edges = 1;
}

/* an edge after a gap or a counter restart: the next periods count from it, the gap does not */
static void
vstats_reseed(struct vstats* v, bigtime_t t, uint32 frame)
{
	if (v->edges == 0) {
		vstats_edge(v, t, frame);
		return;
	}
	v->t0 += t - v->last;
	v->last = t;
	v->frame = frame;
	v->edges++;
}

static uint64
vstats_mean_ns(const struct vstats* v)
{
	return v->frames ? (uint64)(v->last - v->t0) * 1000 / v->frames : 0;
}

/* plan 5 P2a.5 exit: period within 0.3 ms of the nominal one */
static bool
period_ok(uint64 mean, uint64 nominal)
{
	return mean + 300000 >= nominal && mean <= nominal + 300000;
}

/*
 * When to wake for the next edge: the edge just seen came after prevRead (the
 * last read that still showed the old count), so the next one comes after
 * prevRead + one period. Wake 200 us before that, then poll every 250 us.
 * shortcut: assumes the real period is within 200 us of nominal (it is the
 * mode's own timing); a shorter one would drift into late detection.
 */
static bigtime_t
next_wake(bigtime_t prevRead, uint64 nominal)
{
	return prevRead + (bigtime_t)(nominal / 1000) - 200;
}

static bigtime_t
thread_cpu_us(void)
{
	thread_info ti;
	return get_thread_info(find_thread(NULL), &ti) == B_OK ? ti.user_time + ti.kernel_time : 0;
}

static uint32 sHeadConn[RDCN_HEADS];	/* defined with the modeset ops below */

static int32
vblank_poller(void* unused)
{
	const char* s = "retrace poller";
	const dcn_mode* m = &sLive.m;
	uint64 nominal = (uint64)m->htotal * m->vtotal * 1000000 / m->clock_khz;	/* ns */
	struct vstats w, all;
	memset(&w, 0, sizeof(w));
	memset(&all, 0, sizeof(all));
	uint32 last = rd(OTG0_FRAME_COUNT) & 0xffffff, windows = 0, badWindows = 0, wakeups = 0;
	bigtime_t start = system_time(), edge = start, logAt = start + 60000000, wall0 = start;
	bigtime_t cpu0 = thread_cpu_us(), prevRead = start;
	report("%s: started; nominal period %llu ns; a line every 60 s for 10 min, then every 10 min;"
		" verdict per window: period %llu +- 300000 ns, CPU < 1 %%, underflow 0\n", s,
		(unsigned long long)nominal, (unsigned long long)nominal);
	/* P2b.8 (8g item 24): OTG0 master enable and the lit DIG's BE_EN, read only, every poll */
	uint32 en = 3;
	bigtime_t offAt[2] = { start, start };
	while (atomic_get(&sVblankStop) == 0) {
		bigtime_t t = system_time();
		uint32 f = rd(OTG0_FRAME_COUNT) & 0xffffff, conn = sHeadConn[0];
		uint32 now = (rd(0x14004) & 1) | (conn != ~0u ? (rd(0x155c8 + conn * 0x400) & 1) << 1 : 2);
		for (int b = 0; b < 2; b++) {
			if (((now ^ en) >> b & 1) == 0)
				continue;
			const char* name = b == 0 ? "OTG0" : "DIG BE_EN";
			if (!(now >> b & 1)) {
				offAt[b] = t;
				report("%s: %s off at %lld us (frame %u)\n", s, name, (long long)t, f);
			} else
				report("%s: %s on at %lld us after %lld us off (frame %u)\n", s, name, (long long)t,
					(long long)(t - offAt[b]), f);
		}
		en = now;
		if (f == last) {
			prevRead = t;
			/* fine while OTG0 is off, for at most 5 s, so the on edge is timed to 250 us */
			bool dark = !(en & 1) && t - offAt[0] < 5000000;
			snooze(t - edge > 100000 && !dark ? 10000 : 250);
			continue;
		}
		uint64 relatch = (uint64)atomic_get64(&sPollNominal);
		uint32 d = (f - last) & 0xffffff;
		bool reseed = d > 1u << 20 || t - edge > 50000;
		if (relatch != 0 && relatch != nominal) {	/* a new mode: a new window at its period */
			report("%s: nominal period %llu -> %llu ns\n", s, (unsigned long long)nominal,
				(unsigned long long)relatch);
			nominal = relatch;
			vstats_reset(&w);
			reseed = true;
		}
		if (t - edge > 50000 || d > 1u << 20)	/* P2b.7: the OTG0-off measurement */
			report("%s: edge after a %lld us gap, frame %u -> %u (+%u): OTG0 off, stalled or"
				" restarted; statistics re-seeded, not counted as missed\n", s,
				(long long)(t - edge), last, f, d);
		bigtime_t wake = next_wake(prevRead, nominal);
		if (!reseed && d > 1)
			atomic_add(&sPollMissed, (int32)(d - 1));
		prevRead = t;
		last = f;
		edge = t;
		if (reseed) {
			vstats_reseed(&w, t, f);
			vstats_reseed(&all, t, f);
		} else {
			vstats_edge(&w, t, f);
			vstats_edge(&all, t, f);
		}
		int32 count;
		sem_id sem = atomic_get(&sRetraceSem);
		if (get_sem_count(sem, &count) == B_OK && count < 0) {
			release_sem_etc(sem, -count, B_DO_NOT_RESCHEDULE);
			wakeups++;
		}
		if (t >= logAt && w.frames > 0) {
			bigtime_t cpu = thread_cpu_us(), wall = t - wall0;
			uint32 cpuPpm = (uint32)((cpu - cpu0) * 1000000 / wall);	/* parts per million */
			uint32 otgUf = (rd(OPTC0_INPUT_GLOBAL_CONTROL) >> 10) & 1;
			uint32 hubpUf = (rd(HUBP0_DCHUBP_CNTL) >> 28) & 7;
			uint64 mean = vstats_mean_ns(&w), mfps = w.frames * 1000000000ull / (w.last - w.t0);
			bool ok = period_ok(mean, nominal) && cpuPpm < 10000 && otgUf == 0 && hubpUf == 0;
			badWindows += !ok;
			windows++;
			report("%s: t+%lld s: %u frames, %llu.%03llu fps, period mean %llu ns, per edge %lld..%lld us,"
				" missed %u, wakeups %u; underflow OTG %u HUBP %u (sticky); CPU %u.%04u %%: %s\n", s,
				(long long)((t - start) / 1000000), w.frames,
				(unsigned long long)(mfps / 1000), (unsigned long long)(mfps % 1000),
				(unsigned long long)mean, (long long)w.minUs, (long long)w.maxUs, w.missed, wakeups,
				otgUf, hubpUf, cpuPpm / 10000, cpuPpm % 10000, ok ? "ok" : "BAD");
			report("%s: total %u frames, period mean %llu ns, missed %u; windows %u, bad %u: %s\n", s,
				all.frames, (unsigned long long)vstats_mean_ns(&all), all.missed, windows, badWindows,
				badWindows == 0 ? "PASS" : "FAIL");
			vstats_reset(&w);
			wakeups = 0;
			cpu0 = cpu;
			wall0 = t;
			logAt = t + (windows < 10 ? 60000000LL : 600000000LL);
		}
		snooze_until(wake, B_SYSTEM_TIMEBASE);
	}
	report("%s: stopped (unload)\n", s);
	return 0;
}

/*
 * P3.3a head 1's poller: OTG1's frame counter while head 1 is live, the waiters woken per edge as
 * head 0's. shortcut: wakes only (no statistics, misses or log windows like head 0's); P3.3b
 * measures the rate from the client
 */
static int32
vblank1_poller(void* unused)
{
	const struct rdcn_ms_head* h = &sMs.head[1];
	uint32 last = ~0u;
	while (atomic_get(&sVblankStop) == 0) {
		uint32 khz = h->mode.clock_khz;
		if (!h->live || khz == 0) {	/* OTG1 off: its counter is not read */
			last = ~0u;
			snooze(10000);
			continue;
		}
		bigtime_t t = system_time();
		uint32 f = rd(OTG0_FRAME_COUNT + 0x200) & 0xffffff;
		if (f == last || last == ~0u) {
			last = f;
			snooze(250);
			continue;
		}
		last = f;
		int32 count;
		sem_id sem = atomic_get(&sRetraceSem1);
		if (get_sem_count(sem, &count) == B_OK && count < 0)
			release_sem_etc(sem, -count, B_DO_NOT_RESCHEDULE);
		snooze_until(next_wake(t, (uint64)h->mode.htotal * h->mode.vtotal * 1000000 / khz),
			B_SYSTEM_TIMEBASE);
	}
	return 0;
}

/*
 * RDCN_GET_RETRACE_SEM: the semaphore, created for the caller's team when
 * none is alive (the first app_server; a restarted one, since a team's
 * semaphores die with it), and the poller, started once. A later caller (a
 * clone) gets the same semaphore, its owner unchanged. P3.3a: per head.
 */
static status_t
retrace_sem(int head, sem_id* out)
{
	static int32 busy;
	int32 count, *rs = head == 0 ? &sRetraceSem : &sRetraceSem1;
	thread_id* th = head == 0 ? &sVblankThread : &sVblank1Thread;
	thread_info ti;
	status_t st = B_OK;
	if (atomic_test_and_set(&busy, 1, 0) != 0)
		return B_BUSY;
	sem_id sem = atomic_get(rs);
	if (get_sem_count(sem, &count) != B_OK) {
		sem = create_sem(0, head == 0 ? DRIVER_NAME " retrace" : DRIVER_NAME " retrace 1");
		st = sem < 0 ? sem : get_thread_info(find_thread(NULL), &ti);
		if (st == B_OK)
			st = set_sem_owner(sem, ti.team);
		if (st != B_OK && sem >= 0)
			delete_sem(sem);
		atomic_set(rs, st == B_OK ? sem : -1);
		report("retrace: %ssemaphore %d for team %d: %s\n", head == 0 ? "" : "head 1 ", (int)sem,
			st == B_OK ? (int)ti.team : -1, strerror(st));
	}
	if (st == B_OK && *th < 0) {
		/* real-time: at 20 a 16 yes + 4 dd load woke it up to 16 ms late (32.6 ms edge gap) */
		thread_id t = spawn_kernel_thread(head == 0 ? vblank_poller : vblank1_poller,
			head == 0 ? DRIVER_NAME " vblank" : DRIVER_NAME " vblank 1",
			B_REAL_TIME_DISPLAY_PRIORITY, NULL);
		st = t < 0 ? t : resume_thread(t);
		*th = t;
		if (st != B_OK)
			report("retrace: %spoller thread not started (%s)\n", head == 0 ? "" : "head 1 ",
				strerror(st));
	}
	*out = atomic_get(rs);
	atomic_set(&busy, 0);
	return st;
}

/* selftest: the period statistics on synthetic edges (no GPU access) */
static void
retrace_selftest(void)
{
	struct vstats v;
	memset(&v, 0, sizeof(v));
	uint32 f = 0xfffffd;	/* wraps after 2 edges */
	bigtime_t t = 1000000;
	for (int i = 0; i < 600; i++) {
		uint32 d = i == 300 ? 2 : 1;	/* one missed frame */
		f = (f + d) & 0xffffff;
		t += 16667 * d + (i & 1 ? 200 : -200);	/* +- 200 us poll jitter */
		vstats_edge(&v, t, f);
	}
	uint64 mean = vstats_mean_ns(&v);
	bool ok = v.edges == 600 && v.frames == 600 && v.missed == 1 && v.minUs == 16467
		&& v.maxUs == 16867 && mean >= 16666000 && mean <= 16668000;
	vstats_reset(&v);
	vstats_edge(&v, t + 16667, (f + 1) & 0xffffff);
	ok = ok && v.frames == 1 && v.missed == 0 && vstats_mean_ns(&v) == 16667000;
	/* P2b.7: 60 Hz, a 200 ms dark gap with the counter restarted, then 50 Hz: the gap and the
	 * jump are not counted, the mean is the frames' own */
	struct vstats g;
	memset(&g, 0, sizeof(g));
	bigtime_t tg = 1000000;
	for (uint32 i = 0; i < 60; i++)
		vstats_edge(&g, tg += 16667, 100 + i);
	vstats_reseed(&g, tg += 200000, 3);
	for (uint32 i = 1; i <= 50; i++)
		vstats_edge(&g, tg += 20000, 3 + i);
	uint64 gm = vstats_mean_ns(&g), gw = (59 * 16667ull + 50 * 20000ull) * 1000 / 109;
	bool gap = g.frames == 109 && g.missed == 0 && g.maxUs == 20000 && gm + 1000 >= gw
		&& gm <= gw + 1000;
	report("selftest: retrace re-seed (60 Hz, 200 ms gap, counter restart, 50 Hz): frames %u"
		" missed %u, max %lld us, mean %llu ns (want %llu): %s\n", g.frames, g.missed,
		(long long)g.maxUs, (unsigned long long)gm, (unsigned long long)gw, gap ? "PASS" : "FAIL");
	ok = ok && gap;
	bool limits = period_ok(16666667, 16666667) && period_ok(16966667, 16666667)
		&& !period_ok(16966668, 16666667) && period_ok(16366667, 16666667)
		&& !period_ok(16366666, 16666667);
	report("selftest: retrace period statistics (600 synthetic edges, 24-bit wrap, a missed frame,"
		" +- 200 us jitter, window reset): mean %llu ns; limits %s: %s\n", (unsigned long long)mean,
		limits ? "ok" : "WRONG", ok && limits ? "PASS" : "FAIL");

	/* the poller's wake schedule against edges every period (24, 50, 60, 85 Hz: P2b modes, 5f
	 * item 5), wakes 0..150 us late */
	static const uint32 kPeriod[] = { 41667, 20000, 16667, 11765 };	/* us */
	uint32 reads = 0, missed = 0, frames = 0, late = 0;
	for (int p = 0; p < 4; p++) {
		bigtime_t base = 1000000, now = base + 30, prev = base - 100;
		uint32 last = 0, n = 0, i = 0;
		bool woke = true;
		while (n < 600) {
			uint32 fc = (uint32)((now - base) / kPeriod[p]);
			reads++;
			if (fc == last) {
				prev = now;
				now += 250 + (i++ * 37) % 151;
				woke = false;
				continue;
			}
			late += woke && n > 0;	/* the first read after the long sleep already past the edge */
			missed += fc - last - 1;
			n += fc - last;
			last = fc;
			bigtime_t wake = next_wake(prev, kPeriod[p] * 1000ull);
			prev = now;
			now = wake + (i++ * 37) % 151;
			now = now < prev ? prev : now;
			woke = true;
		}
		frames += n;
	}
	report("selftest: retrace wake schedule (600 frames each at 24/50/60/85 Hz, 0..150 us wake"
		" latency): missed %u, late %u, %u reads per 100 frames: %s\n", missed, late,
		reads * 100 / frames,
		missed == 0 && late == 0 && reads <= frames * 4 ? "PASS" : "FAIL");
}

/*
 * P2b.0 modeset steps (P2B plan 2.3) for the machine in modeset.c. Head n
 * is OTGn/HUBPn (the backend checks DC's choice); its DIG and HPD are the
 * link index (shortcut: true on haiku780, plan 1.2; read DC's encoder if a
 * board differs). Byte strides (dcn_3_1_4_offset.h): OTG 0x200, HUBP/HUBPREQ
 * 0x370, ODM 0x40, DIG 0x400, HPD 0x20.
 * Real commits run under GATE_MODESET for the head (gate_modeset.c); head 0
 * any geometry (P2b.9b, sMs.real), scope frontend or reprogram. A pipe other
 * than the head's is refused at its first write (P2b.3: DPPCLKn_DTO_PARAM, before any DMUB
 * command), so DC's choice is caught before that pipe is touched; R5 in the
 * backend then fails the step and the machine turns head 1 off.
 */
static uint32 sHeadConn[RDCN_HEADS] = { ~0u, ~0u };
static area_id sSlotArea = -1;
static uint8* sSlots;		/* VRAM [8, 56) MiB write-combined, mapped at the first fill */
static bool sFillBlack;		/* P3.3a: the fill of an app-driven head-1 mode: black, no pattern */
static bool sHead1App;		/* P3.3a: head 1's slot holds the node's picture (no dev pattern since) */
static bool sModesetClean;	/* the last commit's gate report */
/* the target head's flags after the plane add, and when DC cleared them (0: not in this commit) */
static struct uflags sUfPlane;
static uint32 sUfFrames;
static bigtime_t sUfClearAt;
static bool sFeFail;	/* the last head-0 commit's assertions (front end or reprogram) failed */

enum { FE_HOOKS = 5 };
/*
 * DC's hook call counts, parsed from the backend dump ("p1d: hook <name> called <n>");
 * ~0u: not found. shortcut: text parsing of the dump, until the backend ABI exports them
 */
static void
hook_counts(uint32 n[FE_HOOKS])
{
	static const char* const kName[FE_HOOKS] = { "enable_stream_timing",
		"enable_tmds_link_output", "enable_stream", "unblank_stream", "enable_accelerated_mode" };
	static char buf[8192];
	char key[64];
	if (kBackends[0]->dump(sBackend, buf, sizeof(buf)) != B_OK)
		buf[0] = '\0';
	for (int i = 0; i < FE_HOOKS; i++) {
		snprintf(key, sizeof(key), "p1d: hook %s called ", kName[i]);
		const char* p = strstr(buf, key);
		n[i] = p != NULL ? (uint32)strtoul(p + strlen(key), NULL, 10) : ~0u;
	}
}

static status_t
ms_validate(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	return kBackends[0]->validate_mode(sBackend, sHeadConn[head], m, s);
}

/* the slot gets the test pattern (dev commands; shortcut: app_server's black fill is P2b.9) */
static status_t
ms_fill(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	if (s->carve_offset < RDCN_SLOT_A)
		return B_OK;	/* the GOP surface: the live desktop, never written */
	if (sSlots == NULL) {
		void* virt;
		sSlotArea = sBar0Size < RDCN_SLOT_RESERVE ? B_BAD_VALUE
			: map_physical_memory(DRIVER_NAME " slots", sBar0 + RDCN_SLOT_A,
				RDCN_SLOT_RESERVE - RDCN_SLOT_A, B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
				B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
		if (sSlotArea < 0) {
			report("modeset: map VRAM slots: %s\n", strerror(sSlotArea));
			return sSlotArea;
		}
		sSlots = virt;
	}
	uint32* d = (uint32*)(sSlots + (s->carve_offset - RDCN_SLOT_A));
	if (sFillBlack) {	/* P3.3a (2.3): app_server draws the picture */
		memset(d, 0, (size_t)s->pitch_bytes * s->height);
		__asm__ __volatile__("sfence" ::: "memory");
		report("modeset: head %d slot VRAM 0x%llx %ux%u pitch %u: black (an app-driven mode)\n",
			head, (unsigned long long)s->carve_offset, s->width, s->height, s->pitch_bytes);
		return B_OK;
	}
	if (head == 1 && sHead1App)
		return B_OK;	/* P3.3a: a DPMS ON or a relight keeps the node's picture */
	uint32 pitch = s->pitch_bytes / 4, id = rdcn_pattern_id(m->hdisplay, m->vdisplay, rdcn_hz(m));
	uint32 bad = 0;
	bigtime_t t0 = system_time();
	if (!rdcn_pattern_fill(d, pitch, s->width, s->height, id, 8))
		return B_BAD_VALUE;
	__asm__ __volatile__("sfence" ::: "memory");
	for (uint32 y = 0; y < s->height; y++)
		for (uint32 x = 0; x < s->width; x++)
			bad += ((volatile uint32*)d)[(size_t)y * pitch + x]
				!= rdcn_pattern_px(x, y, s->width, s->height, id, 8);
	report("modeset: head %d slot VRAM 0x%llx %ux%u pitch %u: pattern v%d id 0x%08x, read-back"
		" mismatches %u, %lld us\n", head, (unsigned long long)s->carve_offset, s->width, s->height,
		s->pitch_bytes, RDCN_PATTERN_VERSION, id, bad, (long long)(system_time() - t0));
	return bad == 0 ? B_OK : B_IO_ERROR;
}

/* the lit head against its load-time snapshot (DIG FE bit 8 masked, as the samplers) and surface */
static uint32
lit_differ(void)
{
	uint32 differ = 0;
	uint64 gop = (uint64)(rd(HUBP0_ADDRESS_HIGH) & 0xffff) << 32 | rd(HUBP0_ADDRESS);
	for (size_t r = 0; r < sizeof(sSnapRegs) / sizeof(sSnapRegs[0]); r++)
		differ += ((rd(sSnapRegs[r]) ^ sSnap[r]) & (r == SNAP_FE ? ~FE_STEREOSYNC : ~0u)) != 0;
	return differ + (gop != gHost.fb_mc_base + sMs.head[0].surf.carve_offset);
}

/* a pipe's sticky underflow flags: OPTCn bit 10, HUBPn bits 30:28, and the raw registers */
struct uflags { uint32 head, optc, hubp, ro, rh; };
#define UF_FMT		"optc %u hubp %u (raw 0x%x=0x%08x, 0x%x=0x%08x)"
#define UF_ARGS(u)	(u).optc, (u).hubp, OPTC0_INPUT_GLOBAL_CONTROL + (u).head * 0x40, (u).ro, \
	HUBP0_DCHUBP_CNTL + (u).head * 0x370, (u).rh
#define UF_CODE(u)	((u).optc | (u).hubp << 1)	/* OPTC bit 0, HUBP bits 3:1 */

static struct uflags
head_flags(uint32 head)
{
	struct uflags u = { head, 0, 0, rd(OPTC0_INPUT_GLOBAL_CONTROL + head * 0x40),
		rd(HUBP0_DCHUBP_CNTL + head * 0x370) };
	u.optc = u.ro >> 10 & 1;
	u.hubp = u.rh >> 28 & 7;
	return u;
}

static uint32
head_underflow(uint32 head)
{
	struct uflags u = head_flags(head);
	return UF_CODE(u);
}

static uint32
lit_underflow(void)
{
	return head_underflow(0);
}

/*
 * 2.3 step 6. Dry: GATE_PLAN, classified as GATE_MODESET would. Real:
 * GATE_MODESET, then the lit head checked whatever DC returned, also for a
 * stream-off and the revert: its snapshot, OTG0 frames over the commit at its
 * rate, no new poller miss, no new underflow. A difference sets lit_changed
 * and fails the step, so the machine turns head 1 off and marks it stuck.
 * Head 0 at DC's committed timing (P2b.6): the frontend scope, the same lit
 * checks, the front-end assertions. Another head-0 timing (P2b.7): the
 * reprogram scope, no lit check (B5), the reprogram assertions (hooks +1,
 * five DMUB VBIOS commands, OTG1/DIG1 off); the verify fails on either.
 */
static status_t
ms_commit(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f)
{
	const char* what = m != NULL ? "modeset" : "stream-off";
	bool dry = (f & RDCN_STEP_DRY) != 0;
	const struct rdcn_ms_head* o = &sMs.head[!head];
	/*
	 * P2b.6: head 0 at the timing DC has committed (the machine's flag) is a front-end rebuild;
	 * its link and timing stay. P2b.7: any other head-0 timing is a reprogram of the lit link
	 * (DC turns the old stream off first: the DMUB off forms) and the lit check is not for it
	 */
	bool fe = head == 0 && (f & RDCN_STEP_FRONTEND), target = head == 0 && !fe;
	/* P3.1a: head 0 off by DPMS is the target too (its own stream goes: the poweroff scope, P3.1b);
	 * its DPMS ON from off takes the reprogram scope (plan 2.1) */
	struct gm_scope sc = { head, { sHeadConn[0], sHeadConn[1] }, m != NULL ? m->clock_khz : 0,
		o->live ? o->mode.clock_khz : 0, fe, target && m != NULL };
	/* before DC: a refusal inside DC would close the DMUB inbox until reboot */
	if (!dry && (f & RDCN_STEP_FAIL)) {
		report("modeset: head %d %s: fail_at modeset%d or dpms-* (driver settings): B_ERROR before"
			" DC, no register write\n", head, what, head);
		/* no write: the gate report is the last real commit's (clean on a fresh boot), for the
		 * verify-only revert; a refusal in that commit stays a refusal */
		sModesetClean = trace_modeset_clean();
		return B_ERROR;
	}
	/* the lit frame check's window: f0 and tf0 together, frames and tf1 together (P2b.10) */
	uint32 seq = trace_seq(), f0 = rd(OTG0_FRAME_COUNT) & 0xffffff;
	bigtime_t tf0 = system_time();
	uint32 miss0 = atomic_get(&sPollMissed), uf0 = lit_underflow(), hk0[FE_HOOKS];
	if (head == 0 && m != NULL)
		hook_counts(hk0);
	trace_modeset_begin(&sc);
	report("--- %s head %d %s from write seq %u: gate %d (%s)%s\n", dry ? "plan-modeset" : "modeset",
		head, what, seq, dry ? GATE_PLAN : GATE_MODESET, dry ? "every write dropped and recorded"
			: "any refusal aborts", fe ? ", scope frontend" : sc.reprogram ? ", scope reprogram"
			: target ? ", scope poweroff" : "");
	/* the poller measures the new period from the change on (P2b.7 section 4) */
	int64 pn0 = atomic_get64(&sPollNominal);
	if (!dry && head == 0 && m != NULL)
		atomic_set64(&sPollNominal, (int64)period_ns(m));
	if (!dry)
		sCommitted = true;
	gHost.gate = dry ? GATE_PLAN : GATE_MODESET;
	bigtime_t t0 = system_time();
	/*
	 * the stage's own pipe only (crtc == sc.head, GM_OPEN): head 1, or head 0 in its own real
	 * modeset; the other head's flags are never cleared
	 */
	bool clr = !dry && m != NULL;
	uint32 crtc = (uint32)sc.head, otg = crtc * 0x200;
	sUfClearAt = 0;
	if (clr) {	/* a flag left by an earlier run would hide whether this one underflows */
		struct uflags u = head_flags(crtc);
		report("modeset: head %u underflow before commit: " UF_FMT "%s\n", crtc, UF_ARGS(u),
			UF_CODE(u) != 0 ? ", stale: DC clears it" : "");
		if (UF_CODE(u) != 0) {
			status_t cs = kBackends[0]->clear_underflow(sBackend, crtc);
			u = head_flags(crtc);
			report("modeset: head %u underflow clear before commit -> %s: " UF_FMT "\n", crtc,
				strerror(cs), UF_ARGS(u));
		}
	}
	status_t st = m != NULL
		? kBackends[0]->set_mode(sBackend, sHeadConn[head], m, s, DCN_SETMODE_NO_CRC)
		: kBackends[0]->set_dpms(sBackend, sHeadConn[head], DCN_DPMS_OFF);
	if (clr && st == B_OK) {	/* a start-up one-shot is cleared here; the verify re-reads */
		uint32 f0 = rd(OTG0_FRAME_COUNT + otg) & 0xffffff;
		bigtime_t end = system_time() + 100000;
		while ((sUfFrames = ((rd(OTG0_FRAME_COUNT + otg) & 0xffffff) - f0) & 0xffffff) < 2
			&& system_time() < end)
			snooze(250);
		sUfPlane = head_flags(crtc);
		status_t cs = kBackends[0]->clear_underflow(sBackend, crtc);
		sUfClearAt = system_time();
		report("modeset: head %u underflow after plane + %u frames: " UF_FMT "; DC clear -> %s\n",
			crtc, sUfFrames, UF_ARGS(sUfPlane), strerror(cs));
	}
	gHost.gate = GATE_CLOSED;
	bigtime_t dt = system_time() - t0;
	uint32 end = trace_seq();
	report("%s: head %d %s -> %s after %lld us; writes seq %u..%u in /dev/" TRACE_DEVICE "\n",
		dry ? "plan-modeset" : "modeset", head, what, strerror(st), (long long)dt, seq, end);
	sModesetClean = dry ? trace_modeset_report(seq, end, "plan-modeset") : trace_modeset_clean();
	trace_report(seq, false);
	if (m == NULL && st == B_NO_INIT)
		st = B_OK;	/* the backend has no stream for the head: off already (a revert) */
	if (dry)
		return st;
	const dcn_mode* l = &sMs.head[0].mode;	/* the lit head's live mode */
	uint64 period = (uint64)l->htotal * l->vtotal * 1000 / l->clock_khz;	/* us */
	uint32 frames = ((rd(OTG0_FRAME_COUNT) & 0xffffff) - f0) & 0xffffff;
	bigtime_t tf1 = system_time();
	uint32 want = (uint32)((tf1 - tf0) / period), differ = lit_differ(), uf = lit_underflow();
	uint32 missed = (uint32)(atomic_get(&sPollMissed) - miss0);
	sFeFail = false;
	if (head == 0 && m != NULL) {
		/*
		 * decision 19: a front-end rebuild calls none of these hooks and no DMUB VBIOS command;
		 * a reprogram (P2b.7, the 0.1.0-10 dry plans) each of the first four once and the five
		 * type-128 commands (transmitter off, pixel clock off, on, stream setup, transmitter
		 * on). Both leave OTG1 and DIG1 off, or still on while head 1 is live (P3.3c)
		 */
		static const uint32 kRe[FE_HOOKS] = { 1, 1, 1, 1, 0 };
		uint32 hk[FE_HOOKS], bad = 0, unknown = 0, dig1 = sHeadConn[1] != ~0u ? sHeadConn[1]
			: sHeadConn[0] != 1 ? 1 : 0;
		hook_counts(hk);
		for (int i = 0; i < FE_HOOKS; i++) {
			unknown += hk0[i] == ~0u || hk[i] == ~0u;
			bad += hk[i] - hk0[i] != (fe ? 0 : kRe[i]);
		}
		uint32 otg1 = rd(0x14004 + 0x200), be1 = rd(0x155c8 + dig1 * 0x400), vb = trace_dmub_vbios();
		/* a DPMS ON from off has no old stream, so no off forms: 3 (V, P3.1b
		 * tests/fixtures/p3-dpms-head0-on-plan.txt) */
		uint32 vbWant = fe ? 0u : sMs.head[0].live ? 5u : 3u;
		bool on1 = sMs.head[1].live;
		sFeFail = bad + unknown != 0 || vb != vbWant
			|| (on1 ? !((otg1 & 1) && (be1 & 1)) : (otg1 & 1) || (be1 & 1));
		report("modeset: head 0 %s assertions: hook deltas enable_stream_timing %d"
			" enable_tmds_link_output %d enable_stream %d unblank_stream %d enable_accelerated_mode"
			" %d (unknown %u), DMUB VBIOS (128) commands %u (want %u), OTG1 ctl 0x%08x, DIG%u BE_EN"
			" 0x%08x: %s\n", fe ? "front-end" : "reprogram", (int)(hk[0] - hk0[0]),
			(int)(hk[1] - hk0[1]), (int)(hk[2] - hk0[2]), (int)(hk[3] - hk0[3]),
			(int)(hk[4] - hk0[4]), unknown, vb, vbWant, otg1, dig1, be1,
			sFeFail ? "FAIL" : "PASS");
	}
	/* B5: the target head's timing, counter and surface change by design; verify checks it */
	bool lit = target || (differ == 0 && frames + 1 >= want && frames <= want + 1 && missed == 0
		&& (uf & ~uf0) == 0);
	report("modeset: lit head after the head-%d %s: snapshot differs %u, OTG0 %u frames in a %lld us"
		" window (DC call %lld us) (want %u +- 1), poller missed %u%s, underflow 0x%x (before 0x%x),"
		" gate %s: %s\n", head, what, differ, frames, (long long)(tf1 - tf0), (long long)dt, want,
		missed, sVblankThread >= 0 ? ""
			: " (poller not running)", uf, uf0, sModesetClean ? "clean" : "REFUSED",
		target ? m != NULL ? "not checked (the target: a new timing)" : "not checked (the target: off)"
			: lit ? "unchanged" : "DISTURBED");
	if (!lit)
		sMs.lit_changed = true;
	st = st != B_OK ? st : sModesetClean && lit ? B_OK : B_ERROR;
	if (st != B_OK && head == 0 && m != NULL)
		atomic_set64(&sPollNominal, pn0);
	return st;
}

/* OTGn's timing as optc1_get_hw_timing reads it (dcb_adopt_boot, any OTG) */
static void
otg_timing(uint32 otg, dcn_mode* m)
{
	uint32 ht = (rd(0x13fa8 + otg) & 0x7fff) + 1, vt = (rd(0x13fbc + otg) & 0x7fff) + 1;
	uint32 hb = rd(0x13fac + otg), vb = rd(0x13fd8 + otg), hs = rd(0x13fb0 + otg);
	uint32 vs = rd(0x13fdc + otg), hbe = hb >> 16 & 0x7fff, vbe = vb >> 16 & 0x7fff;
	memset(m, 0, sizeof(*m));
	m->hdisplay = (hb & 0x7fff) - hbe;
	m->hsync_start = ht - hbe + (hs & 0x7fff);
	m->hsync_end = ht - hbe + (hs >> 16 & 0x7fff);
	m->htotal = ht;
	m->vdisplay = (vb & 0x7fff) - vbe;
	m->vsync_start = vt - vbe + (vs & 0x7fff);
	m->vsync_end = vt - vbe + (vs >> 16 & 0x7fff);
	m->vtotal = vt;
	m->flags = (rd(0x13fb4 + otg) & 1 ? 0 : DCN_MODE_PHSYNC)
		| (rd(0x13fe0 + otg) & 1 ? 0 : DCN_MODE_PVSYNC);
}

/* OTGn frames over about four periods of m, within one frame of the nominal count */
static bool
rate_ok(uint32 otg, const dcn_mode* m, uint32* frames)
{
	uint64 period = (uint64)m->htotal * m->vtotal * 1000 / m->clock_khz;	/* us */
	uint32 f0 = rd(OTG0_FRAME_COUNT + otg) & 0xffffff;
	bigtime_t t0 = system_time();
	snooze(4 * period + period / 2);
	*frames = ((rd(OTG0_FRAME_COUNT + otg) & 0xffffff) - f0) & 0xffffff;
	uint64 want = (uint64)(system_time() - t0) / period;
	return *frames >= 3 && *frames + 1 >= want && *frames <= want + 1;
}

/* 2.3 step 7: registers only; m NULL: the head is off */
static status_t
ms_verify(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f)
{
	uint32 otg = head * 0x200, hubp = head * 0x370;
	uint32 dig = sHeadConn[head] * 0x400, hpd = sHeadConn[head] * 0x20;
	uint32 ctl = rd(0x14004 + otg), be = rd(0x155c8 + dig);
	bool ok;
	uint32 differ = head == 1 ? lit_differ() : 0;
	/* a head-0 revert's verify skips them: the assertions belong to the first verify */
	bool fe = head == 0 && !(f & (RDCN_STEP_DRY | RDCN_STEP_REVERT)) && sFeFail;
	if (differ != 0)
		sMs.lit_changed = true;
	if (m == NULL) {
		/* P3.1a head 0 off: a lit head 1 still runs OTG1 and scans its slot (R3) */
		const struct rdcn_ms_head* h1 = &sMs.head[1];
		uint64 a1 = (uint64)(rd(HUBP0_ADDRESS_HIGH + 0x370) & 0xffff) << 32 | rd(HUBP0_ADDRESS + 0x370);
		bool other = head == 1 || !h1->live || ((rd(0x14004 + 0x200) & 1)
			&& a1 == gHost.fb_mc_base + h1->surf.carve_offset);
		ok = !(ctl & 1) && !(be & 1) && differ == 0 && other;
		report("verify: head %d off: OTG%d ctl 0x%08x, DIG BE_EN 0x%08x, lit snapshot differs %u%s:"
			" %s\n", head, head, ctl, be, differ, head == 0 && h1->live ? other
			? ", head 1 still on its slot" : ", head 1 DISTURBED" : "", ok ? "PASS" : "FAIL");
		return ok ? B_OK : B_ERROR;
	}
	dcn_mode hw;
	otg_timing(otg, &hw);
	uint64 mc = gHost.fb_mc_base + s->carve_offset;
	uint64 addr = (uint64)(rd(HUBP0_ADDRESS_HIGH + hubp) & 0xffff) << 32 | rd(HUBP0_ADDRESS + hubp);
	uint64 inuse = (uint64)(rd(HUBP0_EARLIEST_INUSE_HIGH + hubp) & 0xffff) << 32
		| rd(HUBP0_EARLIEST_INUSE + hubp);
	uint32 sense = rd(0x14f50 + hpd) >> 1 & 1, frames = 0;
	bool cleared = sUfClearAt != 0;	/* by this head's commit (every commit resets it) */
	if (cleared && sUfClearAt + 100000 > system_time())
		snooze(sUfClearAt + 100000 - system_time());
	struct uflags u = head_flags(head);
	uint32 under = UF_CODE(u);
	char ufs[128] = "";
	if (cleared)
		snprintf(ufs, sizeof(ufs), "after plane + %u frames " UF_FMT ", 100 ms after DC clear ",
			sUfFrames, UF_ARGS(sUfPlane));
	bool timing = same_geometry(&hw, m) && (hw.flags & 3) == (m->flags & 3);
	bool rate = (ctl & 1) && rate_ok(otg, m, &frames);
	/* the gate result means nothing for a dry plan: nothing reached the hardware */
	bool gate = (f & RDCN_STEP_DRY) || (sModesetClean && trace_dmub_refused() == 0);
	ok = timing && rate && addr == mc && inuse == mc && (be & 1) && sense && under == 0 && gate
		&& differ == 0 && !fe && !(f & RDCN_STEP_FAIL);
	report("verify: head %d: OTG%d %ux%u total %ux%u %s, %u frames in 4.5 periods %s, HUBP%d 0x%llx"
		" inuse 0x%llx (want 0x%llx), DIG BE_EN 0x%08x, HPD sense %u, underflow 0x%x, gate %s, lit"
		" snapshot differs %u, underflow %s" UF_FMT "%s: %s\n", head, head, hw.hdisplay,
		hw.vdisplay, hw.htotal, hw.vtotal, timing ? "as requested" : "NOT the request", frames,
		rate ? "ok" : "BAD", head, (unsigned long long)addr, (unsigned long long)inuse,
		(unsigned long long)mc, be, sense, under, gate ? "clean" : "REFUSED", differ, ufs,
		UF_ARGS(u), f & RDCN_STEP_FAIL ? ", fail_at modeset-verify" : fe
			? ", head-0 commit assertions FAILED" : "", ok ? "PASS" : "FAIL");
	return ok ? B_OK : B_ERROR;
}

/* 2.3 step 8, head 0: always the GOP surface (P2b.9 D1), so the accelerant's clone and
 * bytes_per_row stay valid; it reads current_mode after SET returns */
static void
ms_publish(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	sShared->current_mode.timing = rdcn_timing(m);
	sShared->current_mode.virtual_width = s->width;
	sShared->current_mode.virtual_height = s->height;
	sShared->bytes_per_row = s->pitch_bytes;
	atomic_set64(&sPollNominal, (int64)period_ns(m));
	uint8* k = s->carve_offset < RDCN_SLOT_A ? sFb : sSlots + (s->carve_offset - RDCN_SLOT_A);
	frame_buffer_update((addr_t)k, s->width, s->height, 32, s->pitch_bytes);
	/*
	 * B6/B7: the samplers and the lit checks follow the mode verify passed. Against load time
	 * (the GOP's programming): after a return to native these lines are the DC-programmed
	 * native's differences
	 */
	uint32 n = 0;
	for (size_t r = 0; r < sizeof(sSnapRegs) / sizeof(sSnapRegs[0]); r++) {
		sSnap[r] = rd(sSnapRegs[r]);
		if (sSnap[r] != sSnapLoad[r] && n++ < 16)
			report("modeset: head 0 snapshot [0x%05x] 0x%08x, load-time 0x%08x\n", sSnapRegs[r],
				sSnap[r], sSnapLoad[r]);
	}
	sLitFps = rdcn_hz(m);
	report("modeset: head 0 snapshot re-taken: %u of %u registers differ from load time; samplers"
		" at %u +- 2 frames/s\n", n, (uint32)(sizeof(sSnapRegs) / sizeof(sSnapRegs[0])), sLitFps);
}

/*
 * P2c (docs/AMDGPU-P2C-PLAN.md 2.1-2.7): head 0's hardware cursor. Every call runs under the
 * command lock, opens GATE_CURSOR only over GATE_CLOSED and closes it on every path; any refusal
 * makes the cursor lost for the boot (2.3 safe failure), a refused DMUB command also DEGRADED.
 */
static uint32 sCurPx[RDCN_CURSOR_MAX * RDCN_CURSOR_MAX];	/* the shape copied in (64 KiB) */

static status_t
cur_ready(void)
{
	if (!RDCN_CURSOR_LIVE || !sCur.on)
		return B_UNSUPPORTED;	/* the setting off (and this build): the path is never entered */
	if (atomic_get(&sBu.state) != BU_UP || atomic_get(&sMs.state) != RDCN_MS_UP
		|| !sMs.head[0].live || sCur.lost)
		return B_NOT_ALLOWED;	/* decision 7: DEAD or DEGRADED; stuck is allowed */
	return B_OK;
}

static void
cur_lose(const char* why)
{
	if (!sCur.lost)
		report("cursor: lost for the boot: %s\n", why);
	sCur.lost = true;
	sCur.frozen = sCur.armed = sCur.shown = false;
	trace_cursor_forget();
}

static uint32 otg_edge(uint32 otg, bigtime_t* t);

/* one backend call under GATE_CURSOR: attr (the shape in buffer buf) or the position */
static status_t
cur_call(bool attr, int buf, bool show)
{
	const struct dcn_backend_ops* k = kBackends[0];
	if (sCur.lost)
		return B_NOT_ALLOWED;
	if (gHost.gate != GATE_CLOSED)
		return B_BUSY;
	bigtime_t t0 = system_time();
	gHost.gate = GATE_CURSOR;
	/* the first attribute call over a shown cursor, so the put-back has a visible cursor to clear */
	bool refuse = attr && sCur.armed && sCur.shown && sCur.fail == CUR_FAIL_REFUSE;
	if (refuse)
		sCur.fail = CUR_FAIL_NONE;
	trace_cursor_begin(gHost.fb_mc_base, !attr, refuse);
	status_t st = attr ? k->cursor_attr(sBackend, 0, RDCN_CURSOR_BUF(buf), sCur.w, sCur.h,
			sCur.pitch, sCur.hx, sCur.hy, DCN_CURSOR_PREMUL)
		: k->cursor_pos(sBackend, 0, sCur.x, sCur.y, show);
	uint32 n;
	bool dmub, clean = trace_cursor_end(&n, &dmub);
	gHost.gate = GATE_CLOSED;
	bigtime_t us = system_time() - t0;
	sCur.writes += n;
	sCur.last = n;
	sCur.dmub += dmub;
	if (us > sCur.maxUs)
		sCur.maxUs = us;
	if (!attr)
		rdcn_hist_add(&sCurPosHist, (uint32)us);
	if (dmub)
		atomic_set(&sMs.state, RDCN_MS_DEGRADED);	/* P2B decision 15 */
	if (!clean) {
		sCur.refused++;
		cur_lose(dmub ? "a DMUB command under GATE_CURSOR" : "a write refused by GATE_CURSOR");
		if (attr) {	/* the put-back as scanned, 2 frames later (reads only) */
			bigtime_t t;
			otg_edge(0, &t);
			otg_edge(0, &t);
			uint32 ctl = rd(GC_CURSOR_CONTROL), cnvc = rd(GC_CNVC_CONTROL);
			uint32 lock = rd(GC_CURSOR_LOCK);
			report("cursor: after the put-back: CONTROL 0x%08x CNVC 0x%08x LOCK 0x%x: enable 0,"
				" unlocked: %s\n", ctl, cnvc, lock,
				(ctl & 1) == 0 && (cnvc & 1) == 0 && (lock & 1) == 0 ? "PASS" : "FAIL");
		}
		return B_NOT_ALLOWED;
	}
	return st;
}

/* fix B (2.6): the frozen arrow is hidden when the next shape (or a reset, a modeset) would
 * replace it, so the software cursor never runs beside it; true: it was frozen, now lost */
static bool
cur_thaw(void)
{
	if (!sCur.frozen)
		return false;
	sCur.frozen = false;
	report("cursor: the frozen cursor hidden before giving up: %s\n",
		strerror(cur_call(false, 0, false)));
	cur_lose("3 failed moves");
	return true;
}

/* the hotspot inside the published mode (plan 2.2) */
static void
cur_clamp(void)
{
	const dcn_mode* m = &sMs.head[0].mode;
	sCur.x = sCur.x < 0 ? 0 : sCur.x >= (int32)m->hdisplay ? (int32)m->hdisplay - 1 : sCur.x;
	sCur.y = sCur.y < 0 ? 0 : sCur.y >= (int32)m->vdisplay ? (int32)m->vdisplay - 1 : sCur.y;
}

/* the cursor off; the shape is forgotten (reset) or kept (the machine's quiesce) */
static status_t
cur_off(bool forget)
{
	status_t st = sCur.armed ? cur_call(false, 0, false) : B_OK;
	if (forget) {
		sCur.armed = sCur.shown = false;
		trace_cursor_forget();
	}
	return st;
}

/*
 * sCurPx (pitch x h, premultiplied) -> the idle buffer, read back, then its attributes and the
 * position: the hardware switches shape and surface in one frame (DC's cursor lock). An error
 * leaves the cursor off and the shape not kept (2.6)
 */
static status_t
cur_set(uint32 w, uint32 h, uint32 hx, uint32 hy)
{
	status_t st = cur_ready();
	uint32 pitch = rdcn_cursor_pitch(w);
	if (st != B_OK)
		return st;
	if (cur_thaw())
		return B_NOT_ALLOWED;
	if (!rdcn_cursor_ok(w, h, pitch, hx, hy))
		return B_BAD_VALUE;
	if (sCur.fail == CUR_FAIL_SET) {
		sCur.fail = CUR_FAIL_NONE;
		report("cursor: fail_at cursor (driver settings): shape refused before any write\n");
		cur_off(true);
		return B_ERROR;
	}
	if (sCur.map == NULL) {
		void* virt;
		sCur.area = sBar0Size < RDCN_CURSOR_VRAM + RDCN_CURSOR_MAP_BYTES ? B_BAD_VALUE
			: map_physical_memory(DRIVER_NAME " cursor", sBar0 + RDCN_CURSOR_VRAM,
				RDCN_CURSOR_MAP_BYTES, B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
				B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
		if (sCur.area < 0) {
			report("cursor: map VRAM [56, 56.5) MiB: %s\n", strerror(sCur.area));
			return sCur.area;
		}
		sCur.map = virt;
	}
	int i = rdcn_cursor_idle(sCur.buf);
	volatile uint32* d = sCur.map + (size_t)i * RDCN_CURSOR_BUF_BYTES / 4;
	uint32 n = pitch * h, bad = 0;
	for (uint32 k = 0; k < n; k++)	/* cursor_tint: green dropped, so grey and white look magenta */
		d[k] = sCurPx[k] = sCur.tint ? sCurPx[k] & 0xffff00ffu : sCurPx[k];
	__asm__ __volatile__("sfence" ::: "memory");
	for (uint32 k = 0; k < n; k += n / 8 + 1)	/* as ms_fill: a few dwords back */
		bad += d[k] != sCurPx[k];
	if (bad != 0) {
		report("cursor: buffer %c read-back: %u mismatches\n", 'A' + i, bad);
		cur_off(true);
		return B_IO_ERROR;
	}
	sCur.w = w;
	sCur.h = h;
	sCur.pitch = pitch;
	sCur.hx = hx;
	sCur.hy = hy;
	st = cur_call(true, i, false);
	if (st == B_OK && sCur.fail == CUR_FAIL_VERIFY) {
		sCur.fail = CUR_FAIL_NONE;
		report("cursor: fail_at cursor-verify (driver settings): the programmed shape fails\n");
		st = B_ERROR;
	}
	if (st == B_OK) {
		sCur.buf = i;
		sCur.armed = true;
		sCur.shapes++;
		st = cur_call(false, 0, sCur.shown);
	}
	if (st != B_OK) {
		report("cursor: shape %ux%u hot %u,%u in buffer %c: %s; the cursor is off\n", w, h, hx, hy,
			'A' + i, strerror(st));
		sCur.armed = true;	/* the hardware has an address: the off goes through DC */
		cur_off(true);
	}
	return st;
}

/* the hotspot to (x, y), show or hide; no shape yet: only remembered. clamp false (the dev
 * command cursor at): the position as given, off the plane too */
static status_t
cur_move(int32 x, int32 y, bool show, bool clamp)
{
	status_t st = sCur.frozen ? B_NOT_ALLOWED : cur_ready();
	if (st != B_OK)
		return st;
	sCur.x = x;
	sCur.y = y;
	sCur.shown = show;
	if (clamp)
		cur_clamp();
	if (!sCur.armed)
		return B_OK;
	if (sCur.fail == CUR_FAIL_MOVE) {	/* every move until lost (cur_ready refuses then) */
		report("cursor: fail_at cursor-move (driver settings): this move fails\n");
		st = B_ERROR;
	} else
		st = cur_call(false, 0, show);
	sCur.moves++;
	if (st != B_OK && ++sCur.moveFails >= 3) {	/* decision 6, fix B: frozen, lost at the next shape */
		sCur.frozen = true;
		report("cursor: frozen for the boot: 3 failed moves; hidden at the next shape\n");
	} else if (st != B_OK)
		report("cursor: move to %d,%d failed (%s); frozen, %u of 3\n", sCur.x, sCur.y,
			strerror(st), sCur.moveFails);
	return st;
}

/* the machine's step (2.4): head 0 only, and only with a shape */
static status_t
ms_cursor(void* c, int head, uint32 how)
{
	if (head != 0 || !sCur.armed || cur_ready() != B_OK || cur_thaw())
		return B_OK;
	if (how == RDCN_CUR_QUIESCE)
		return cur_off(false);
	cur_clamp();	/* the new stream: its attributes again, then the clamped position */
	status_t st = cur_call(true, sCur.buf, false);
	if (st == B_OK)
		st = cur_call(false, 0, sCur.shown);
	if (st != B_OK)
		cur_lose("rearm failed");
	return st;
}

static const struct rdcn_ms_ops kMsOps = { ms_validate, ms_fill, ms_commit, ms_verify, ms_publish,
	report, ms_cursor };

/* after the first UP of a bring-up machine: head 0 runs the adopted mode on the GOP surface */
static void
ms_up(void)
{
	sMs.ops = &kMsOps;
	/* P2b.9b: head 0 any geometry, on the GOP surface; P3.1b: head 0 DPMS off */
	uint32 lit = 0;	/* shortcut: the HDMI links 0-1 only (HPD_LINKS); P3.2f adds the DP links */
	for (uint32 l = 0; l < 2; l++)
		lit |= (rd(0x155c8 + l * 0x400) & 1) << l;
	sMs.real = rdcn_ms_real(lit, sLive.conn);
	bool cloned = !(sMs.real & RDCN_REAL_HEAD0_OFF);
	if (cloned) {
		report("modeset: the firmware lit links 0x%x, head 0 is link %u: head 1, DPMS and hotplug"
			" refused this boot (boot with one monitor lit)\n", lit, sLive.conn);
		sHotplug = false;	/* no poller, so no head-1 node and no relight */
	}
	sMs.native = sLive.m;
	sMs.gop = sLive.gop;
	sMs.head[0].live = true;
	sMs.head[0].mode = sLive.m;
	sMs.head[0].dc_mode = sLive.m;	/* the adopt committed the GOP's timing */
	sMs.head[0].surf = sLive.gop;
	sMs.node1 = sHead1Node;
	sHeadConn[0] = sLive.conn;
	atomic_set(&sMs.state, sDmubRefused != 0 ? RDCN_MS_DEGRADED : RDCN_MS_UP);
	/* P3.1a: the DPMS hooks only with the setting and the bring-up UP; all four states (decision 3) */
	struct rdcn_tail* t = RDCN_TAIL(sShared);
	t->version = RDCN_TAIL_VERSION;
	t->dpms[0] = t->dpms[1] = B_DPMS_ON;
	t->sink[0] = 1;	/* P3.2a: head 1's is the poller's (hpd_start) */
	sShared->dpms_capabilities = sDpms && !cloned && sDmubRefused == 0
		? B_DPMS_ON | B_DPMS_STAND_BY | B_DPMS_SUSPEND | B_DPMS_OFF : 0;
}

/* P3.3a: the head-1 node's shared info from head 1's state and head 0's tail (no-op until made).
 * The mode app_server set stays published while the head is off (DPMS, hotplug), as head 0's */
static void
head1_sync(void)
{
	struct vesa_shared_info* s = sShared1;
	if (s == NULL)
		return;
	const struct rdcn_ms_head* h = &sMs.head[1];
	bool on = h->live || h->asleep || h->relight;
	struct rdcn_tail* t = RDCN_TAIL(s);
	*t = *RDCN_TAIL(sShared);
	t->head = 1;
	s->current_mode.timing = on ? rdcn_timing(&h->mode) : (display_timing){ 0 };
	s->current_mode.virtual_width = on ? h->surf.width : 0;
	s->current_mode.virtual_height = on ? h->surf.height : 0;
	s->bytes_per_row = on ? h->surf.pitch_bytes : 0;
	s->dpms_capabilities = sShared->dpms_capabilities;
}

/* P3.3a, after the bring-up's UP: the head-1 node's areas, once (the slot as its frame buffer) */
static status_t
head1_areas(void)
{
	static int32 busy;
	struct vesa_shared_info* s = NULL;
	void* fb;
	if (sShared1 != NULL)
		return B_OK;
	if (atomic_test_and_set(&busy, 1, 0) != 0)
		return B_BUSY;
	sFb1Area = sBar0Size < RDCN_SLOT_RESERVE ? B_BAD_VALUE
		: map_physical_memory(DRIVER_NAME " head 1 frame buffer", sBar0 + RDCN_SLOT_HEAD1,
			RDCN_SLOT_BYTES, B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &fb);
	sShared1Area = sFb1Area < 0 ? sFb1Area : create_area(DRIVER_NAME " head 1 shared info",
		(void**)&s, B_ANY_KERNEL_ADDRESS, (RDCN_TAIL_OFFSET(s) + sizeof(struct rdcn_tail)
			+ B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1), B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (sShared1Area >= 0) {
		memset(s, 0, RDCN_TAIL_OFFSET(s) + sizeof(struct rdcn_tail));
		s->current_mode.space = B_RGB32;
		strlcpy(s->name, "Radeon 780M head 1", sizeof(s->name));
		s->vram_size = sShared->vram_size;
		sShared1 = s;
		head1_sync();
	} else if (sFb1Area >= 0) {
		delete_area(sFb1Area);
		sFb1Area = -1;
	}
	report("head 1 node: shared info and frame buffer (VRAM 0x%llx, %llu MiB): %s\n",
		(unsigned long long)RDCN_SLOT_HEAD1, (unsigned long long)(RDCN_SLOT_BYTES >> 20),
		strerror(sShared1Area < 0 ? sShared1Area : B_OK));
	atomic_set(&busy, 0);
	return sShared1Area < 0 ? sShared1Area : B_OK;
}

static uint32
link_kind(uint32 i)
{
	dcn_connector_info ci;
	return kBackends[0]->connector_info(sBackend, i, &ci) == B_OK ? ci.kind : DCN_CONN_UNKNOWN;
}

/* the head's link and EDID; head 1 is the first other HDMI/DVI link with a sink (R17: the machine
 * programs TMDS, so a DP sink on links 2-3, USB-C, is never head 1) */
static bool
head_edid(int head, uint8* e, size_t* len)
{
	uint32 n = kBackends[0]->connector_count(sBackend), kind[16];
	bool sink[16];
	if (head == 1 && sHeadConn[1] == ~0u) {
		n = n < 16 ? n : 16;
		for (uint32 i = 0; i < n; i++) {
			size_t l = *len;
			kind[i] = link_kind(i);
			sink[i] = kBackends[0]->read_edid(sBackend, i, e, &l) == B_OK;
		}
		sHeadConn[1] = rdcn_head1_pick(kind, sink, n, sLive.conn);
	}
	return sHeadConn[head] != ~0u && kBackends[0]->read_edid(sBackend, sHeadConn[head], e, len) == B_OK;
}

static uint32
parse_num(const char** p)
{
	uint32 v = 0;
	while (**p >= '0' && **p <= '9' && v < 100000)
		v = v * 10 + *(*p)++ - '0';
	return v;
}

/* native, or WxH@Hz: the head's EDID list first, then the VIC and DMT tables (P2b.5 tries
 * timings the sink's range drops) */
static bool
parse_mode(int head, const char* a, const uint8* e, size_t len, dcn_mode* m)
{
	static dcn_mode list[RDCN_LIST_MAX];
	struct rdcn_sink k;
	uint32 n = rdcn_edid_list(e, len, RDCN_LIST_EDID, &k, list, RDCN_LIST_MAX);
	if (strcmp(a, "native") == 0) {
		*m = head == 0 ? sLive.m : k.pref;
		return m->clock_khz != 0;
	}
	uint32 w = parse_num(&a), h = *a == 'x' ? (a++, parse_num(&a)) : 0;
	uint32 hz = *a == '@' ? (a++, parse_num(&a)) : 0;
	if (*a != '\0' || w == 0 || h == 0 || hz == 0)
		return false;
	for (uint32 i = 0; i < n; i++)
		if (list[i].hdisplay == w && list[i].vdisplay == h && rdcn_hz(&list[i]) == hz) {
			*m = list[i];
			return true;
		}
	for (uint32 v = 1; v <= 64; v++) {
		const dcn_mode* t = rdcn_vic(v);
		if (t != NULL && t->hdisplay == w && t->vdisplay == h && rdcn_hz(t) == hz) {
			*m = *t;
			return true;
		}
	}
	const dcn_mode* t = rdcn_dmt_find(w, h, hz);
	if (t == NULL)
		t = rdcn_neg_find(w, h, hz);	/* the machine refuses these at sane(), no write */
	if (t != NULL)
		*m = *t;
	return t != NULL;
}

/* the EDID list through DC + DML with a plane (no register write), then the negatives of P2b.3 */
static status_t
cmd_validate(int head, const uint8* e, size_t len)
{
	static dcn_mode list[RDCN_LIST_MAX];
	uint32 nNeg;
	const dcn_mode* kNeg = rdcn_neg(&nNeg);
	struct rdcn_sink k;
	dcn_surface s;
	int policy = sModes == RDCN_LIST_STANDARD ? RDCN_LIST_STANDARD : RDCN_LIST_EDID;
	uint32 n = rdcn_edid_list(e, len, policy, &k, list, RDCN_LIST_MAX), ok = 0, refused = 0;
	report("validate: head %d link %u (bring-up %s): EDID %u blocks, range %s %u-%u Hz %u-%u kHz"
		" %u kHz, TMDS %u kHz, preferred %ux%u %u kHz: %u %s modes\n", head, sHeadConn[head],
		sMs.state == RDCN_MS_UP ? "UP" : "UP-DEGRADED", k.blocks, k.range ? "yes" : "no", k.vmin,
		k.vmax, k.hmin, k.hmax, k.max_khz, k.tmds_khz, k.pref.hdisplay, k.pref.vdisplay,
		k.pref.clock_khz, n, kModes[policy]);
	for (uint32 i = 0; i < n + nNeg; i++) {
		const dcn_mode* m = i < n ? &list[i] : &kNeg[i - n];
		bool fits = i < n || rdcn_mode_fits(&k, m);
		status_t st = rdcn_slot_pick(&sMs, head, m, &s)
			? kBackends[0]->validate_mode(sBackend, sHeadConn[head], m, &s) : B_BAD_VALUE;
		ok += i < n && st == B_OK;
		refused += i >= n && (st != B_OK || !fits);
		report("validate: head %d %s%ux%u@%u.%03u %u kHz total %ux%u %c%c on 0x%llx: list filters %s,"
			" DC %s\n", head, i < n ? "" : "negative ", m->hdisplay, m->vdisplay, rdcn_mhz(m) / 1000,
			rdcn_mhz(m) % 1000, m->clock_khz, m->htotal, m->vtotal,
			m->flags & DCN_MODE_PHSYNC ? '+' : '-', m->flags & DCN_MODE_PVSYNC ? '+' : '-',
			(unsigned long long)s.carve_offset, fits ? "pass" : "drop", strerror(st));
	}
	report("validate: head %d: DC accepts %u of %u listed modes; negatives refused %u of %u; writes"
		" refused since load %u\n", head, ok, n, refused, nNeg,
		gHost.writes_dropped);
	return B_OK;
}

/*
 * P2b.4 head-1 watch (plan 2.6 L5, 2.10): while head 1 scans the test
 * pattern, its motion bar moves W/64 px every 100 ms (ping-pong; only the
 * old and new bar columns of the band are redrawn, about 2 x W/32 x H/8
 * pixels) for the capture's motion check; at the deadline, stream-off.
 * P2b.5: OTG1's rate from its frame counter, edge to edge over 2 s; head 1's
 * underflow flags sampled once a second (reported, never acted on).
 */
static thread_id sWatchThread = -1;
static int32 sWatchStop, sWatchRunning;
static bigtime_t sWatchDeadline;

/*
 * The watch's re-arm: DC clears head 1's flags under GATE_MODESET for head 1,
 * holding the modeset machine so no commit runs meanwhile. B_BUSY: a modeset or
 * stream-off holds it, or head 1 went off; B_NOT_ALLOWED: the gate refused a write.
 */
static status_t
watch_clear(void)
{
	if (__atomic_exchange_n(&sMs.busy, 1, __ATOMIC_ACQUIRE) != 0)
		return B_BUSY;
	if (!sMs.head[1].live) {	/* a stream-off ran since the sample */
		__atomic_store_n(&sMs.busy, 0, __ATOMIC_RELEASE);
		return B_BUSY;
	}
	const struct rdcn_ms_head* o = &sMs.head[0];
	struct gm_scope sc = { 1, { sHeadConn[0], sHeadConn[1] }, sMs.head[1].mode.clock_khz,
		o->live ? o->mode.clock_khz : 0 };
	trace_modeset_begin(&sc);
	gHost.gate = GATE_MODESET;
	status_t st = kBackends[0]->clear_underflow(sBackend, 1);
	gHost.gate = GATE_CLOSED;
	if (st == B_OK && !trace_modeset_clean())
		st = B_NOT_ALLOWED;
	__atomic_store_n(&sMs.busy, 0, __ATOMIC_RELEASE);
	return st;
}

/* OTGn's frame count at its next edge and when it was seen (250 us polls, up to 50 ms) */
static uint32
otg_edge(uint32 otg, bigtime_t* t)
{
	uint32 f0 = rd(OTG0_FRAME_COUNT + otg) & 0xffffff, f;
	bigtime_t end = system_time() + 50000;
	while ((f = rd(OTG0_FRAME_COUNT + otg) & 0xffffff) == f0 && system_time() < end)
		snooze(250);
	*t = system_time();
	return f;
}

static int32
head1_watch(void* unused)
{
	const struct rdcn_ms_head* h = &sMs.head[1];
	uint32 w = h->surf.width, ht = h->surf.height, pitch = h->surf.pitch_bytes / 4, bw = w / 32;
	uint32 id = rdcn_pattern_id(w, ht, rdcn_hz(&h->mode)), lo = 8, span = w - 16 - bw, bar = lo;
	uint32* d = (uint32*)(sSlots + (h->surf.carve_offset - RDCN_SLOT_A));
	uint32 nominal = rdcn_mhz(&h->mode), uf = 0, ufSamples = 0, samples = 0, rearmed = 0, busy = 0;
	status_t rearm = B_OK;	/* any other result stops the re-arms */
	bool deadman = false;
	report("head-1 watch: bar %u px every 100 ms; stream-off in %lld s\n", w / 64,
		(long long)((sWatchDeadline - system_time()) / 1000000));
	bigtime_t r0, r1 = 0;
	uint32 f0 = otg_edge(0x200, &r0);
	for (uint32 k = 1; atomic_get(&sWatchStop) == 0 && h->live; k++) {
		if (r1 == 0 && system_time() - r0 >= 2000000) {
			uint32 frames = (otg_edge(0x200, &r1) - f0) & 0xffffff;
			uint32 mhz = rdcn_rate_mhz(frames, r1 - r0);
			report("head-1 watch: head 1 rate %u.%03u Hz: %s (%u frames in %lld us, nominal %u.%03u"
				" +- 0.100 Hz)\n", mhz / 1000, mhz % 1000, rdcn_rate_close(mhz, &h->mode) ? "ok"
					: "BAD", frames, (long long)(r1 - r0), nominal / 1000, nominal % 1000);
		}
		if (k % 10 == 0) {
			struct uflags u = head_flags(1);
			samples++;
			if (UF_CODE(u) != 0) {
				ufSamples++;
				if ((UF_CODE(u) & ~uf) != 0)
					report("head-1 watch: head 1 underflow " UF_FMT " at sample %u\n", UF_ARGS(u),
						samples);
				uf |= UF_CODE(u);
				if (rearm == B_OK || rearm == B_BUSY) {
					rearm = watch_clear();
					rearmed += rearm == B_OK;
					busy += rearm == B_BUSY;
					if (rearm != B_OK && rearm != B_BUSY)
						report("head-1 watch: DC clear at sample %u -> %s; no more re-arms\n",
							samples, strerror(rearm));
				}
			}
		}
		if (system_time() >= sWatchDeadline) {
			status_t st = rdcn_modeset(&sMs, 1, NULL, 0);
			if (st != B_BUSY) {
				report("head-1 watch: dead-man stream-off -> %s\n", strerror(st));
				head1_sync();
				deadman = true;
				break;
			}
		} else {
			uint32 x = k * (w / 64) % (2 * span), nb = lo + (x > span ? 2 * span - x : x);
			for (uint32 y = 13 * ht / 16; y < 15 * ht / 16; y++)
				for (uint32 i = 0; i < bw; i++) {
					d[(size_t)y * pitch + bar + i] = rdcn_pattern_px(bar + i, y, w, ht, id, nb);
					d[(size_t)y * pitch + nb + i] = rdcn_pattern_px(nb + i, y, w, ht, id, nb);
				}
			bar = nb;
		}
		snooze(100000);
	}
	if (r1 == 0)
		report("head-1 watch: head 1 rate not measured (on for less than 2 s)\n");
	report("head-1 watch: head 1 underflow in %u of %u samples (flags 0x%x, OPTC1 bit 0, HUBP1 3:1);"
		" a sample counts a fresh underflow in the second before it: DC re-cleared the flags after"
		" each flagged sample (re-armed %u, machine busy %u%s)\n", ufSamples, samples, uf, rearmed,
		busy, rearm == B_OK || rearm == B_BUSY ? "" : ", re-arms stopped");
	if (deadman)	/* "stream-off 1" reports its own state */
		report_state("head-1 watch");
	atomic_set(&sWatchRunning, 0);
	return 0;
}

/* after a real head-1 modeset: the watch; without it head 1 goes off now */
static status_t
watch_start(uint32 seconds)
{
	sWatchDeadline = system_time() + seconds * 1000000LL;
	atomic_set(&sWatchRunning, 1);
	thread_id t = spawn_kernel_thread(head1_watch, DRIVER_NAME " head1 watch", B_NORMAL_PRIORITY,
		NULL);
	status_t st = t < 0 ? t : resume_thread(t);
	if (st == B_OK) {
		sWatchThread = t;
		return B_OK;
	}
	atomic_set(&sWatchRunning, 0);
	report("head-1 watch: not started (%s); stream-off now -> %s\n", strerror(st),
		strerror(rdcn_modeset(&sMs, 1, NULL, 0)));
	return st;
}

/*
 * P2b.6 hold after a real head-0 modeset (no head-0 dead-man): P2b.7 first OTG0's rate edge
 * to edge over 2 s (+- 0.1 Hz of the live mode), then the P1c.2b sampler for the rest,
 * read-only (plane false: no flip_status, no revert), on the surface verify passed, at the
 * live mode's rate (sLitFps), then the lit head's underflow flags and the poller's misses over
 * the hold. Reported only; true: PASS.
 */
static bool
head0_hold(const char* s, uint32 seconds)
{
	const dcn_mode* m = &sMs.head[0].mode;
	uint32 miss0 = atomic_get(&sPollMissed), nominal = rdcn_mhz(m);
	bigtime_t r0, r1;
	uint32 f0 = otg_edge(0, &r0);
	snooze_until(r0 + 1990000, B_SYSTEM_TIMEBASE);
	uint32 frames = (otg_edge(0, &r1) - f0) & 0xffffff, mhz = rdcn_rate_mhz(frames, r1 - r0);
	bool rate = rdcn_rate_close(mhz, m);
	report("%s: OTG0 rate %u.%03u Hz: %s (%u frames in %lld us, nominal %u.%03u +- 0.100 Hz)\n",
		s, mhz / 1000, mhz % 1000, rate ? "ok" : "BAD", frames, (long long)(r1 - r0),
		nominal / 1000, nominal % 1000);
	bool smp = sample_lit_path(s, seconds > 2 ? (int)seconds - 2 : 0,
		gHost.fb_mc_base + sMs.head[0].surf.carve_offset, false);
	struct uflags u = head_flags(0);
	uint32 missed = (uint32)(atomic_get(&sPollMissed) - miss0);
	bool ok = smp && rate && UF_CODE(u) == 0 && missed == 0;
	report("%s: %u s: rate %s, sampler %s, underflow " UF_FMT ", poller missed %u%s: %s\n", s,
		seconds, rate ? "ok" : "BAD", smp ? "PASS" : "FAIL", UF_ARGS(u), missed,
		sVblankThread >= 0 ? "" : " (poller not running)", ok ? "PASS" : "FAIL");
	return ok;
}

static status_t cmd_cursor_plan(const char* cmd, bool held);

/*
 * P2c.2: P2c.1's 8 cursor-plans scaled to head 0's mode m, at the end of a modeset 0 hold (the
 * command lock is the hold's, and a dry plan needs DC's real plane viewport at m): corner, centre,
 * the last pixel, a folded negative hotspot, wholly off the right and the bottom edges. The hold
 * then returns to native: cursor-plan's DC state is cursor-only (no DMUB command: one closes the
 * inbox and the return is refused; the stream's cursor address is zeroed, so a front-end rebuild
 * does not reprogram the cursor, dcn10_hwseq.c:3168), and the boot is marked planned after it
 */
static bool
cursor_plans_at(const dcn_mode* m)
{
	uint32 w = m->hdisplay, h = m->vdisplay;
	const uint32 kPlan[8][5] = { { 16, 0, 0 }, { 16, w / 2, h / 2 }, { 16, w - 1, h - 1 },
		{ 64, 0, 0, 31, 31 }, { 64, w, h / 2 }, { 64, w / 2, h }, { 128, w / 2, h / 2 },
		{ 128, w - 1, h - 1, 127, 127 } };
	uint32 bad = 0;
	for (int i = 0; i < 8; i++) {
		char c[48];
		const uint32* q = kPlan[i];
		if (q[3] != 0)
			snprintf(c, sizeof(c), "cursor-plan %u %u %u %u %u", q[0], q[1], q[2], q[3], q[4]);
		else
			snprintf(c, sizeof(c), "cursor-plan %u %u %u", q[0], q[1], q[2]);
		bad += cmd_cursor_plan(c, true) != B_OK;
	}
	report("modeset 0: cursor-plans at %ux%u: %u of 8 FAIL\n", w, h, bad);
	return bad == 0;
}

/*
 * validate <head> | plan-modeset <head> <native|off|WxH@Hz>
 * | modeset 1 <native|WxH@Hz> <s> | modeset 0 <native|WxH@Hz> <s> | stream-off 1
 * Head 0 (P2b.6): FORCE, or the live native mode is a no-op; after success the
 * lit path is sampled for s seconds (a hold). P2b.7 (decision 2): a head-0 mode
 * other than native is one blocking command: modeset, verify, hold s, then the
 * machine's own return to native (a full reprogram, verify) and a 5 s hold;
 * "modeset 0 native <s>" stays the operator's return. A failed step leaves head
 * 0 stuck (the machine), so nothing is tried again this boot.
 */
static status_t
cmd_head_run(const char* cmd)
{
	static uint8 e[2048];
	size_t len = sizeof(e);
	bool plan = cmd[0] == 'p', real = cmd[0] == 'm', off = cmd[0] == 's';
	const char* a = strchr(cmd, ' ') + 1;
	int head = a[0] - '0';
	char arg[24];
	uint32 seconds = 0;
	dcn_mode m;
	if ((head != 0 && head != 1) || a[1] != (plan || real ? ' ' : '\0'))
		return B_BAD_VALUE;
	bool plans = false;
	if (real) {	/* "<mode> <s>": the dead-man turns head 1 off after s seconds */
		const char* sp = strchr(a + 2, ' ');
		const char* p = sp != NULL ? sp + 1 : "";
		seconds = parse_num(&p);
		plans = head == 0 && strcmp(p, " cursor-plans") == 0;	/* P2c.2 */
		p += plans ? strlen(p) : 0;
		if (sp == NULL || sp - (a + 2) >= (int)sizeof(arg) || *p != '\0' || seconds < 1
			|| seconds > 600)
			return B_BAD_VALUE;
		strlcpy(arg, a + 2, sp - (a + 2) + 1);
	} else
		strlcpy(arg, off ? "off" : a + 2, sizeof(arg));
	if (off && head != 1) {	/* the machine refuses other head-0 modes (P2b.7) */
		report("%s: REFUSED: the lit head has no stream-off (DPMS, P2b.11)\n", cmd);
		return B_NOT_ALLOWED;
	}
	if (real && atomic_get(&sWatchRunning) != 0) {
		report("%s: refused: head 1 is on with its dead-man armed; stream-off 1 first\n", cmd);
		return B_BUSY;
	}
	if (!sReady) {
		report("%s: refused: load-time checks failed\n", cmd);
		return B_NOT_ALLOWED;
	}
	if (atomic_get(&sMs.state) == RDCN_MS_DOWN)
		rdcn_bringup(&sBu);	/* the graphics node's, if app_server has not run it */
	if (atomic_get(&sMs.state) == RDCN_MS_DOWN) {
		report("%s: refused: the bring-up is not UP\n", cmd);
		return B_NO_INIT;
	}
	if (!head_edid(head, e, &len)) {
		report("%s: head %d has no link with a sink EDID\n", cmd, head);
		return B_NO_INIT;
	}
	if (!plan && !real && !off)
		return cmd_validate(head, e, len);
	off = strcmp(arg, "off") == 0;
	if ((!off && !parse_mode(head, arg, e, len, &m)) || (real && off)) {
		report("%s: not a mode (native, off (plan only) or WxH@Hz in the EDID list or the"
			" tables)\n", cmd);
		return B_BAD_VALUE;
	}
	const char* s = plan ? "plan-modeset" : real ? "modeset" : "stream-off";
	sHead1App = sHead1App && head != 1;	/* P3.3a: a dev head-1 mode gets the pattern again */
	status_t st = rdcn_modeset(&sMs, head, off ? NULL : &m, plan ? RDCN_MS_DRY | RDCN_MS_FORCE
		: real && head == 0 ? RDCN_MS_FORCE : 0);
	report("%s: head %d %s -> %s%s\n", s, head, arg, strerror(st), plan && sMs.planned
		? "; DC's state is now ahead of the hardware: real modesets refused until reboot" : "");
	if (real && st == B_OK && head == 1 && sMs.head[1].live)
		st = watch_start(seconds);
	if (real && st == B_OK && head == 0) {
		bool hold = head0_hold("modeset 0 hold", seconds), ret = false, hold2 = true;
		dcn_mode n = sMs.native;
		if (plans)
			hold = cursor_plans_at(&m) && hold;
		if (memcmp(&m, &n, sizeof(m)) != 0) {
			st = rdcn_modeset(&sMs, 0, &n, RDCN_MS_FORCE);
			ret = true;
			report("modeset 0: return to native -> %s\n", strerror(st));
			hold2 = st == B_OK && head0_hold("modeset 0 return hold", 5);
		}
		if (plans) {
			sMs.planned = true;
			report("modeset 0: cursor-plans ran: real modesets refused until reboot\n");
		}
		report("modeset 0 %s %u: modeset PASS, hold %s%s%s%s: stage %s\n", arg, seconds,
			hold ? "PASS" : "FAIL", ret ? ", return " : "", ret ? (st == B_OK ? "PASS" : "FAIL")
				: "", ret ? (hold2 ? ", return hold PASS" : ", return hold FAIL") : "",
			hold && hold2 && st == B_OK ? "PASS" : "FAIL");
	}
	report_state(s);
	return st;
}

static bool
cmd_lock(void)
{
	return __atomic_exchange_n(&sCmdLock, 1, __ATOMIC_ACQUIRE) == 0;
}

static void
cmd_unlock(void)
{
	__atomic_store_n(&sCmdLock, 0, __ATOMIC_RELEASE);
}

static status_t cmd_dpms_run(const char* cmd);

static status_t
cmd_head(const char* cmd)
{
	if (!cmd_lock()) {
		report("%s: refused: another head command or an accelerant mode call runs\n", cmd);
		return B_BUSY;
	}
	status_t st = strncmp(cmd, "dpms ", 5) == 0 || strncmp(cmd, "plan-dpms ", 10) == 0
		? cmd_dpms_run(cmd) : cmd_head_run(cmd);
	head1_sync();
	cmd_unlock();
	return st;
}

static const char* const kDpmsName[] = { "on", "standby", "suspend", "off" };

/* P3.1a, under the command lock: one DPMS call, the shared tail updated */
static status_t
dpms_call(int head, uint32 d, uint32 flags, const char* s)
{
	status_t st = rdcn_ms_dpms(&sMs, head, d, flags);
	RDCN_TAIL(sShared)->dpms[head] = kDpmsWord[sMs.head[head].dpms];
	head1_sync();
	report("%s: head %d %s -> %s\n", s, head, kDpmsName[d], strerror(st));
	return st;
}

/*
 * P3.1a dpms <head> on|standby|suspend|off [<s>] | plan-dpms <head> off|on (dry). <s> (1..600):
 * the head on again after s seconds, the command blocking meanwhile: the dead-man a head-0 off
 * needs
 */
static status_t
cmd_dpms_run(const char* cmd)
{
	bool plan = cmd[0] == 'p';
	const char* a = strchr(cmd, ' ') + 1;
	int head = a[0] - '0';
	uint32 d = 0, seconds = 0;
	size_t l = 0;
	if ((head != 0 && head != 1) || a[1] != ' ')
		return B_BAD_VALUE;
	a += 2;
	while (d < 4 && (strncmp(a, kDpmsName[d], l = strlen(kDpmsName[d])) != 0
			|| (a[l] != '\0' && a[l] != ' ')))
		d++;
	const char* p = d < 4 ? a + l : "?";
	if (*p == ' ' && !plan && d != DCN_DPMS_ON) {
		p++;
		seconds = parse_num(&p);
		if (seconds < 1 || seconds > 600)
			p = "?";
	}
	if (*p != '\0' || (plan && d != DCN_DPMS_ON && d != DCN_DPMS_OFF)) {
		report("%s: usage: dpms <0|1> on|standby|suspend|off [<s> 1..600] | plan-dpms <0|1> off|on\n",
			cmd);
		return B_BAD_VALUE;
	}
	if (!plan && head == 0 && d != DCN_DPMS_ON && seconds == 0) {
		report("%s: refused: a head-0 off needs <s>, the auto-ON dead-man\n", cmd);
		return B_BAD_VALUE;
	}
	if (!sReady) {
		report("%s: refused: load-time checks failed\n", cmd);
		return B_NOT_ALLOWED;
	}
	if (atomic_get(&sMs.state) == RDCN_MS_DOWN)
		rdcn_bringup(&sBu);	/* the graphics node's, if app_server has not run it */
	if (atomic_get(&sMs.state) == RDCN_MS_DOWN) {
		report("%s: refused: the bring-up is not UP\n", cmd);
		return B_NO_INIT;
	}
	const char* s = plan ? "plan-dpms" : "dpms";
	status_t st = dpms_call(head, d, plan ? RDCN_MS_DRY : 0, s);
	if (plan && sMs.planned)
		report("%s: DC's state is now ahead of the hardware: real modesets refused until reboot\n", s);
	if (st == B_OK && seconds != 0 && sMs.head[head].asleep) {
		snooze(seconds * 1000000LL);
		st = dpms_call(head, DCN_DPMS_ON, 0, "dpms auto-ON");
	}
	report_state(s);
	return st;
}

/*
 * P2c.2 read-back verify. The cursor registers are double-buffered: a write lands in the pending
 * copy, which moves to the active one at OTG0's VUPDATE while CUR_VUPDATE_LOCK is 0, so a read
 * just after the call may show either copy. The call has returned (DC wrote the lock back to 0),
 * then two OTG0 frame-counter edges pass: at least one VUPDATE lies between, pending and active
 * agree, and the read is what scans out. on: the cursor to be shown at sCur.x, sCur.y (the plane
 * 1:1 at 0,0). P2c.3: the enables are expected only when the shape is on the plane, and DC folds
 * a negative position into the hotspot (dcn10_hwseq.c: x 0, hotspot + |x|)
 */
static bool
cur_verify(const char* s, bool on, bool quiet)
{
	bigtime_t t;
	otg_edge(0, &t);
	otg_edge(0, &t);
	uint64 a = gHost.fb_mc_base + RDCN_CURSOR_BUF(sCur.buf);
	uint32 hi = rd(GC_SURFACE_HI), lo = rd(GC_SURFACE), sz = rd(GC_SIZE), ctl = rd(GC_CURSOR_CONTROL);
	uint32 cnvc = rd(GC_CNVC_CONTROL), pos = rd(GC_POSITION), lock = rd(GC_CURSOR_LOCK);
	uint32 hot = rd(GC_HOT_SPOT);
	uint32 px = sCur.x < 0 ? 0 : (uint32)sCur.x, py = sCur.y < 0 ? 0 : (uint32)sCur.y;
	uint32 hx = sCur.hx + (sCur.x < 0 ? (uint32)-sCur.x : 0), hy = sCur.hy + (sCur.y < 0 ? (uint32)-sCur.y : 0);
	on = on && rdcn_cursor_visible(sCur.x, sCur.y, sCur.hx, sCur.hy, sCur.w, sCur.h,
		sMs.head[0].mode.hdisplay, sMs.head[0].mode.vdisplay);
	bool ok = sCur.buf >= 0 && hi == (uint32)(a >> 32) && lo == (uint32)a
		&& sz == (sCur.w << 16 | sCur.h) && (ctl >> 8 & 7) == 2 && (ctl & 1) == on
		&& (cnvc >> 4 & 7) == 2 && (cnvc & 1) == on && pos == (px << 16 | py)
		&& hot == (hx << 16 | hy) && (lock & 1) == 0;
	if (!quiet || !ok)
		report("%s: read-back ADDRESS 0x%x_%08x SIZE 0x%08x CONTROL 0x%08x CNVC 0x%08x POSITION"
			" 0x%08x HOT_SPOT 0x%08x LOCK 0x%x (want buffer %c 0x%llx, %ux%u, mode 2, enable %d, at"
			" %d,%d hot %u,%u): verify %s\n", s, hi, lo, sz, ctl, cnvc, pos, hot, lock,
			'A' + (sCur.buf > 0), (unsigned long long)a, sCur.w, sCur.h, on, sCur.x, sCur.y, sCur.hx,
			sCur.hy, ok ? "PASS" : "FAIL");
	return ok;
}

/* the lit head's state the stop rule watches (plan P2b.6): before and after a cursor run */
struct cur_watch { uint32 uf, differ, dropped, refused, dmub; int32 missed; };

static struct cur_watch
cur_watch(void)
{
	struct cur_watch w = { lit_underflow(), lit_differ(), gHost.writes_dropped, sCur.refused,
		sCur.dmub, atomic_get(&sPollMissed) };
	return w;
}

/* the first change of the watched state, NULL: none */
static const char*
cur_changed(const struct cur_watch* a, const struct cur_watch* b)
{
	return b->refused != a->refused || b->dropped != a->dropped ? "a refused write"
		: b->dmub != a->dmub ? "a DMUB command" : b->uf != a->uf ? "underflow"
		: b->differ != a->differ ? "the lit snapshot changed" : b->missed != a->missed
		? "the poller missed a frame" : NULL;
}

static int32 sCurRun, sCurStop;	/* cursor on: its thread runs; stop it (cursor off) */
static thread_id sCurThread = -1;
static struct cur_watch sCurW0;

/*
 * cursor on's thread: 10 moves a second on a path from the centre round the four corners and
 * edge midpoints (the 64x64 box touching each edge), one verify per move, a line per waypoint;
 * the stop rule (P2b.6) ends it early. Then the dead-man: the cursor off from here, verified
 */
static int32
cursor_on_run(void* arg)
{
	static const char* const kName[] = { "centre", "top-left", "top", "top-right", "right",
		"bottom-right", "bottom", "bottom-left", "left" };
	static const uint8 kWay[][2] = { { 1, 1 }, { 0, 0 }, { 1, 0 }, { 2, 0 }, { 2, 1 }, { 2, 2 },
		{ 1, 2 }, { 0, 2 }, { 0, 1 } };	/* in halves of (W - 64, H - 64) */
	bigtime_t end = system_time() + (bigtime_t)(addr_t)arg * 1000000;
	int32 hw = ((int32)sMs.head[0].mode.hdisplay - 64) / 2, hh = ((int32)sMs.head[0].mode.vdisplay - 64) / 2;
	uint32 moves = 0, busy = 0, vfail = 0, wmin = ~0u, wmax = 0;
	const char* stop = NULL;
	for (uint32 k = 0; stop == NULL && system_time() < end; k++) {
		snooze(100000);
		if (atomic_get(&sCurStop) != 0)
			break;
		uint32 leg = k / 10, step = k % 10 + 1;
		uint32 a = leg == 0 ? 0 : (leg - 1) % 8 + 1, b = leg % 8 + 1;
		int32 x = (kWay[a][0] * hw * (10 - (int32)step) + kWay[b][0] * hw * (int32)step) / 10;
		int32 y = (kWay[a][1] * hh * (10 - (int32)step) + kWay[b][1] * hh * (int32)step) / 10;
		if (!cmd_lock()) {
			busy++;
			continue;
		}
		uint32 m0 = sCur.moves;
		status_t st = cur_move(x, y, true, true);
		uint32 n = sCur.last;
		cmd_unlock();
		if (sCur.moves != m0) {
			moves++;
			wmin = n < wmin ? n : wmin;
			wmax = n > wmax ? n : wmax;
		}
		char s[48];
		snprintf(s, sizeof(s), "cursor on: move %u", moves);
		bool v = st == B_OK && cur_verify(s, true, step != 10);
		if (atomic_get(&sCurStop) != 0)
			break;	/* cursor off ran between the move and the read */
		struct cur_watch w = cur_watch();
		vfail += !v;
		stop = st != B_OK ? "a move failed" : !v ? "verify FAIL" : cur_changed(&sCurW0, &w);
		if (step == 10 || stop != NULL)
			report("cursor on: at %s %d,%d: move %s, %u writes, verify %s\n", step == 10 ? kName[b]
				: "(between)", x, y, strerror(st), n, v ? "PASS" : "FAIL");
	}
	if (stop != NULL)
		report("cursor on: STOP RULE: %s; the cursor goes off now\n", stop);
	while (!cmd_lock())
		snooze(10000);
	bool armed = sCur.armed;	/* false: cursor off ran first */
	status_t st = armed ? cur_off(true) : B_OK;
	uint32 n = armed ? sCur.last : 0;
	cmd_unlock();
	bool v = cur_verify("cursor on: off", false, false);
	struct cur_watch w = cur_watch();
	struct uflags u = head_flags(0);
	const char* ch = cur_changed(&sCurW0, &w);
	report("cursor on: off by the %s -> %s (%u writes); moves %u (writes per move %u..%u), skipped"
		" busy %u, verify failures %u; refused %u, writes dropped %u, DMUB %u; underflow " UF_FMT
		" (before 0x%x); poller missed %d; lit snapshot differs %u (before %u);"
		" CURSOR_MEM_PWR_STATUS 0x%08x: %s\n", atomic_get(&sCurStop) ? "cursor off command"
		: "dead-man", strerror(st), n, moves, moves ? wmin : 0, wmax, busy, vfail,
		w.refused - sCurW0.refused, w.dropped - sCurW0.dropped, w.dmub - sCurW0.dmub, UF_ARGS(u),
		sCurW0.uf, w.missed - sCurW0.missed, w.differ, sCurW0.differ, rd(GC_MEM_PWR_STATUS),
		stop == NULL && ch == NULL && v && vfail == 0 && st == B_OK ? "PASS" : "FAIL");
	atomic_set(&sCurRun, 0);
	return 0;
}

/* cursor on <s>, under the command lock: the shape at the centre, verified, then the thread */
static status_t
cursor_on(uint32 seconds, uint32* arrow)
{
	const dcn_mode* m = &sMs.head[0].mode;
	status_t st = atomic_get(&sCurRun) != 0 ? B_BUSY : cur_ready();
	if (st != B_OK)
		return st;
	sCurW0 = cur_watch();
	struct uflags u = head_flags(0);
	report("--- cursor on %u: head 0 at %ux%u; before: underflow " UF_FMT ", lit snapshot differs %u,"
		" poller missed %d, writes dropped %u; CURSOR_MEM_PWR_STATUS 0x%08x (R8, before the first"
		" enable)\n", seconds, m->hdisplay, m->vdisplay, UF_ARGS(u), sCurW0.differ, sCurW0.missed,
		sCurW0.dropped, rd(GC_MEM_PWR_STATUS));
	rdcn_cursor_arrow(64, arrow);
	for (uint32 k = 0; k < 64 * 64; k++)	/* bright green inside: not the software cursor */
		arrow[k] = arrow[k] == 0xffffffffu ? 0xff00ff00u : arrow[k];
	rdcn_cursor_convert(RDCN_SPACE_RGBA32, arrow, 64 * 4, 64, 64, 0, 0, sCurPx, true);
	uint32 w0 = sCur.writes;
	cur_move(m->hdisplay / 2, m->vdisplay / 2, true, true);	/* no shape yet: remembered */
	st = cur_set(64, 64, 0, 0);
	report("cursor on: shape 64x64 in buffer %c, at %d,%d -> %s; attribute call %u writes, position"
		" call %u\n", 'A' + (sCur.buf > 0), sCur.x, sCur.y, strerror(st), sCur.writes - w0 - sCur.last,
		sCur.last);
	if (st == B_OK && !cur_verify("cursor on: first enable", true, false))
		st = B_IO_ERROR;
	struct cur_watch w = cur_watch();
	const char* ch = cur_changed(&sCurW0, &w);
	report("cursor on: after the first enable: CURSOR_MEM_PWR_STATUS 0x%08x (R8)%s%s\n",
		rd(GC_MEM_PWR_STATUS), ch != NULL ? "; STOP RULE: " : "", ch != NULL ? ch : "");
	if (st == B_OK && ch != NULL)
		st = B_ERROR;
	if (st == B_OK) {
		atomic_set(&sCurStop, 0);
		atomic_set(&sCurRun, 1);
		sCurThread = spawn_kernel_thread(cursor_on_run, DRIVER_NAME " cursor on", B_NORMAL_PRIORITY,
			(void*)(addr_t)seconds);
		st = sCurThread < 0 ? sCurThread : resume_thread(sCurThread);
		if (st != B_OK)
			atomic_set(&sCurRun, 0);
	}
	if (st != B_OK && sCur.armed) {
		report("cursor on: %s; the cursor goes off now\n", strerror(st));
		cur_off(true);
		cur_verify("cursor on: off", false, false);
	}
	return st;
}

/*
 * P2c.3 cursor-test <hz> <s> and cursor flip <s>: this thread moves the cursor on a bouncing path
 * at hz moves a second, each move timed round cur_move (the backend call on the DC worker: what
 * app_server's RDCN_CURSOR_MOVE costs less the syscall) into the histogram. flip: 60 Hz, the shape
 * swapped A/B every 6th move (10 a second, each a fill of the idle buffer and an attribute call
 * under DC's cursor lock). The stop rule every 100 ms; at the end the cursor is hidden with its
 * shape kept, or off and lost after a stop
 */
static struct { uint32 hz, seconds, flip; } sCurTest;
static struct rdcn_hist sCurHist;

static int32
cursor_test_run(void* arg)
{
	static uint32 px[64 * 64];
	static const uint32 kUpTo[] = { 25, 50, 100, 200, 500, 1000, 2000, ~0u };
	const char* s = sCurTest.flip != 0 ? "cursor flip" : "cursor-test";
	const dcn_mode* m = &sMs.head[0].mode;
	uint32 hz = sCurTest.hz, d = hz < 480 ? 480 / hz : 1, every = hz / 10 ? hz / 10 : 1;
	uint32 moves = 0, flips = 0, busy = 0, late = 0, wmin = ~0u, wmax = 0, blk, ar;
	int32 x = sCur.x, y = sCur.y, dx = d, dy = d;
	bigtime_t t0 = system_time(), end = t0 + (bigtime_t)sCurTest.seconds * 1000000, flipMax = 0;
	status_t st = B_OK;
	const char* stop = NULL;
	memset(&sCurHist, 0, sizeof(sCurHist));
	for (uint32 k = 0; stop == NULL && atomic_get(&sCurStop) == 0; k++) {
		bigtime_t due = t0 + (bigtime_t)k * 1000000 / hz;
		if (due >= end)
			break;
		snooze_until(due, B_SYSTEM_TIMEBASE);
		late += system_time() - due > 1000000 / hz;	/* started more than a period late */
		dx = x + dx < 0 || x + dx + (int32)sCur.w > (int32)m->hdisplay ? -dx : dx;
		dy = y + dy < 0 || y + dy + (int32)sCur.h > (int32)m->vdisplay ? -dy : dy;
		x += dx;
		y += dy;
		if (!cmd_lock()) {
			busy++;
			continue;
		}
		if (sCurTest.flip != 0 && k % sCurTest.flip == sCurTest.flip - 1) {
			uint32 w;
			rdcn_cursor_test(++flips & 1 ? RDCN_TEST_B : RDCN_TEST_A, 64, px, &w);
			rdcn_cursor_convert(RDCN_SPACE_RGBA32, px, w * 4, w, w, 0, 0, sCurPx, true);
			bigtime_t a = system_time();
			st = cur_set(w, w, 0, 0);
			a = system_time() - a;
			flipMax = a > flipMax ? a : flipMax;
		}
		bigtime_t a = system_time();
		if (st == B_OK)
			st = cur_move(x, y, true, true);
		uint32 us = (uint32)(system_time() - a), n = sCur.last;
		cmd_unlock();
		if (st != B_OK) {
			stop = "a move or a flip failed";
			break;
		}
		rdcn_hist_add(&sCurHist, us);
		moves++;
		wmin = n < wmin ? n : wmin;
		wmax = n > wmax ? n : wmax;
		if (k % every == 0) {
			struct cur_watch w = cur_watch();
			stop = cur_changed(&sCurW0, &w);
		}
	}
	bigtime_t el = system_time() - t0;
	if (stop != NULL)
		report("%s: STOP RULE: %s (%s); the cursor goes off now\n", s, stop, strerror(st));
	while (!cmd_lock())
		snooze(10000);
	bool armed = sCur.armed;	/* false: cursor off ran first */
	status_t off = !armed ? B_OK : stop != NULL ? cur_off(true) : cur_move(x, y, false, true);
	if (stop != NULL)
		cur_lose("the stop rule of a cursor test");
	cmd_unlock();
	bool v = cur_verify(s, false, false);
	struct cur_watch w = cur_watch();
	struct uflags u = head_flags(0);
	const char* ch = cur_changed(&sCurW0, &w);
	hdcn_alloc_counts(&blk, &ar);
	uint32 p50 = rdcn_hist_pct(&sCurHist, 50), p90 = rdcn_hist_pct(&sCurHist, 90);
	uint32 p99 = rdcn_hist_pct(&sCurHist, 99), mx = sCurHist.max;
	bool budget = moves > 0 && p99 <= 200 && mx <= 2000;
	report("%s %u Hz %u s: ended by %s; moves %u in %lld ms (%llu.%llu/s), late %u, skipped busy %u;"
		" flips %u (slowest %lld us); writes per move %u..%u; hidden -> %s\n", s, hz,
		sCurTest.seconds, atomic_get(&sCurStop) ? "cursor off" : stop != NULL ? "the stop rule"
		: "the clock", moves, (long long)(el / 1000), (unsigned long long)(moves * 10000000ull / el / 10),
		(unsigned long long)(moves * 10000000ull / el % 10), late, busy, flips, (long long)flipMax,
		moves ? wmin : 0, wmax, strerror(off));
	char hist[160];
	size_t hn = 0;
	for (uint32 i = 0, lo = 0, c; i < sizeof(kUpTo) / sizeof(kUpTo[0]); lo = kUpTo[i++]) {
		c = 0;
		for (uint32 b = lo; b < RDCN_HIST_US && b < kUpTo[i]; b++)
			c += sCurHist.b[b];
		c += kUpTo[i] == ~0u ? sCurHist.over : 0;
		hn += kUpTo[i] == ~0u ? snprintf(hist + hn, sizeof(hist) - hn, " >=%u:%u", lo, c)
			: snprintf(hist + hn, sizeof(hist) - hn, " <%u:%u", kUpTo[i], c);
	}
	report("%s %u Hz: per move us p50 %u p90 %u p99 %u max %u (n %u, over 2047 us %u); buckets%s;"
		" budget p99 <= 200 us and max <= 2000 us: %s\n", s, hz, p50, p90, p99, mx, sCurHist.n,
		sCurHist.over, hist, budget ? "met" : "MISSED");
	report("%s %u Hz: refused %u, writes dropped %u, DMUB %u; underflow " UF_FMT " (before 0x%x);"
		" poller missed %d; lit snapshot differs %u (before %u); DC live allocations %u (areas %u);"
		" verify %s: %s\n", s, hz, w.refused - sCurW0.refused, w.dropped - sCurW0.dropped,
		w.dmub - sCurW0.dmub, UF_ARGS(u), sCurW0.uf, w.missed - sCurW0.missed, w.differ, sCurW0.differ,
		blk, ar, v ? "PASS" : "FAIL", stop == NULL && ch == NULL && v && off == B_OK ? "PASS" : "FAIL");
	atomic_set(&sCurRun, 0);
	return 0;
}

/* cursor-test / cursor flip under the command lock: the start shape at the centre, then the
 * thread (B_URGENT_DISPLAY_PRIORITY, about app_server's input thread) */
static status_t
cursor_test(uint32 hz, uint32 seconds, uint32 flip)
{
	static uint32 px[64 * 64];
	const dcn_mode* m = &sMs.head[0].mode;
	uint32 w, blk, ar;
	status_t st = atomic_get(&sCurRun) != 0 ? B_BUSY : cur_ready();
	if (st != B_OK)
		return st;
	sCurTest.hz = hz;
	sCurTest.seconds = seconds;
	sCurTest.flip = flip;
	sCurW0 = cur_watch();
	hdcn_alloc_counts(&blk, &ar);
	struct uflags u = head_flags(0);
	report("--- %s %u Hz %u s: head 0 at %ux%u; before: underflow " UF_FMT ", lit snapshot differs"
		" %u, poller missed %d, writes dropped %u, DC live allocations %u (areas %u)\n",
		flip ? "cursor flip" : "cursor-test", hz, seconds, m->hdisplay, m->vdisplay, UF_ARGS(u),
		sCurW0.differ, sCurW0.missed, sCurW0.dropped, blk, ar);
	rdcn_cursor_test(flip ? RDCN_TEST_A : RDCN_TEST_SIZE, 64, px, &w);
	rdcn_cursor_convert(RDCN_SPACE_RGBA32, px, w * 4, w, w, 0, 0, sCurPx, true);
	cur_move(m->hdisplay / 2, m->vdisplay / 2, true, true);
	st = cur_set(w, w, 0, 0);
	if (st == B_OK && !cur_verify(flip ? "cursor flip: start" : "cursor-test: start", true, false))
		st = B_IO_ERROR;
	if (st == B_OK) {
		atomic_set(&sCurStop, 0);
		atomic_set(&sCurRun, 1);
		sCurThread = spawn_kernel_thread(cursor_test_run, DRIVER_NAME " cursor test",
			B_URGENT_DISPLAY_PRIORITY, NULL);
		st = sCurThread < 0 ? sCurThread : resume_thread(sCurThread);
		if (st != B_OK)
			atomic_set(&sCurRun, 0);
	}
	if (st != B_OK && sCur.armed)
		cur_off(true);
	return st;
}

/* a signed number (the dev command cursor at) */
static int32
parse_int(const char** p)
{
	bool neg = **p == '-';
	*p += neg;
	int32 v = (int32)parse_num(p);
	return neg ? -v : v;
}

/*
 * P2c 2.7 dev commands: cursor off (disabled and lost: restart app_server for the software
 * cursor; it also stops cursor on and the tests), cursor on <1..600> (P2c.2), cursor move <x> <y>
 * (clamped to the mode). P2c.3: cursor shape <16|32|64|128> (the arrow of that size in its own
 * colour, hotspot at the tip), cursor alpha (the alpha-edge square), cursor cross (the 1-px
 * hotspot at 16,16), cursor at <x> <y> (not clamped: -128..4096, partly or wholly off the plane),
 * cursor hide, cursor flip <1..600>, cursor-test <1..1000 Hz> <1..600 s>. Each shape, move or hide
 * is read back and the stop rule's state compared over it. P2c.5: cursor stats (reads only)
 */
/* P2c.5 cursor stats: the counters and the registers as scanned; reads only, no lock taken, so
 * also while the accelerant owns the cursor */
static void
cur_stats(void)
{
	report("cursor stats: shapes %u moves %u writes %u refused %u move failures %u DMUB %u max %lld"
		" us lost %s frozen %s owner %s; shape %ux%u hot %u,%u buffer %c at %d,%d %s\n", sCur.shapes,
		sCur.moves, sCur.writes, sCur.refused, sCur.moveFails, sCur.dmub, (long long)sCur.maxUs,
		sCur.lost ? "yes" : "no", sCur.frozen ? "yes" : "no", sCur.acc ? "accelerant" : "none",
		sCur.w, sCur.h, sCur.hx, sCur.hy, sCur.buf < 0 ? '-' : 'A' + sCur.buf, sCur.x, sCur.y,
		!sCur.armed ? "not armed" : sCur.shown ? "shown" : "hidden");
	/* unlocked: a move landing mid-scan can skew a percentile by one sample */
	const struct rdcn_hist* h = &sCurPosHist;
	uint32 p99 = rdcn_hist_pct(h, 99);
	report("cursor stats: per move us p50 %u p90 %u p99 %u max %u (n %u, over 2047 us %u);"
		" budget p99 <= 200 us and max <= 2000 us: %s\n", rdcn_hist_pct(h, 50), rdcn_hist_pct(h, 90),
		p99, h->max, h->n, h->over, h->n == 0 ? "no moves" : p99 <= 200 && h->max <= 2000 ? "met"
		: "MISSED");
	if (atomic_get(&sBu.state) != BU_UP)
		return;	/* no read-back before the bring-up */
	uint32 ctl = rd(GC_CURSOR_CONTROL);
	report("cursor stats: ADDRESS 0x%x_%08x SIZE 0x%08x CONTROL 0x%08x (enable %u) CNVC 0x%08x"
		" POSITION 0x%08x HOT_SPOT 0x%08x LOCK 0x%x\n", rd(GC_SURFACE_HI), rd(GC_SURFACE), rd(GC_SIZE),
		ctl, ctl & 1, rd(GC_CNVC_CONTROL), rd(GC_POSITION), rd(GC_HOT_SPOT), rd(GC_CURSOR_LOCK));
}

static status_t
cmd_cursor(const char* cmd)
{
	static uint32 arrow[RDCN_CURSOR_MAX * RDCN_CURSOR_MAX];
	const char* p = cmd + 7;
	if (strcmp(p, "stats") == 0) {	/* P2c.5 */
		cur_stats();
		return B_OK;
	}
	bool off = strcmp(p, "off") == 0, locked, step = false;
	status_t st;
	uint32 w = 0, hot = 0;
	struct cur_watch w0 = cur_watch();
	if (off)
		atomic_set(&sCurStop, 1);
	locked = cmd_lock();
	for (int i = 0; off && !locked && i < 100; i++) {	/* cursor on's thread holds it per move */
		snooze(10000);
		locked = cmd_lock();
	}
	if (!locked) {
		report("%s: refused: another head command or an accelerant call runs\n", cmd);
		return B_BUSY;
	}
	if (off) {
		st = sCur.armed ? cur_off(true) : B_OK;
		cur_lose("dev command cursor off");
	} else if (sCur.acc)
		st = B_NOT_ALLOWED;	/* the accelerant owns the cursor */
	else if (strncmp(p, "on ", 3) == 0) {
		p += 3;
		uint32 s = parse_num(&p);
		st = s < 1 || s > 600 || *p != '\0' ? B_BAD_VALUE : cursor_on(s, arrow);
	} else if (strncmp(p, "flip ", 5) == 0) {
		p += 5;
		uint32 s = parse_num(&p);
		st = s < 1 || s > 600 || *p != '\0' ? B_BAD_VALUE : cursor_test(60, s, 6);
	} else if (strncmp(cmd, "cursor-test ", 12) == 0) {
		p = cmd + 12;
		uint32 hz = parse_num(&p);
		p += *p == ' ';
		uint32 s = parse_num(&p);
		st = hz < 1 || hz > 1000 || s < 1 || s > 600 || *p != '\0' ? B_BAD_VALUE
			: cursor_test(hz, s, 0);
	} else if (strncmp(p, "shape ", 6) == 0 || strcmp(p, "alpha") == 0 || strcmp(p, "cross") == 0) {
		uint32 n = p[0] == 's' ? (p += 6, parse_num(&p)) : (p += strlen(p), 64);
		int kind = cmd[7] == 's' ? RDCN_TEST_SIZE : cmd[7] == 'a' ? RDCN_TEST_ALPHA : RDCN_TEST_CROSS;
		st = (n != 16 && n != 32 && n != 64 && n != 128) || *p != '\0' ? B_BAD_VALUE
			: (rdcn_cursor_test(kind, n, arrow, &w), hot = kind == RDCN_TEST_CROSS ? 16 : 0,
				rdcn_cursor_convert(RDCN_SPACE_RGBA32, arrow, w * 4, w, w, hot, hot, sCurPx, true));
		if (st == B_OK && atomic_get(&sCurRun) != 0)
			st = B_BUSY;
		else if (st == B_OK)
			st = cur_set(w, w, hot, hot);
		step = st == B_OK;
	} else if (strncmp(p, "move ", 5) == 0 || strncmp(p, "at ", 3) == 0) {
		bool clamp = p[0] == 'm';
		p += clamp ? 5 : 3;
		int32 x = parse_int(&p);
		p += *p == ' ';
		int32 y = parse_int(&p);
		st = *p != '\0' || x < -128 || y < -128 || x > 4096 || y > 4096 ? B_BAD_VALUE
			: atomic_get(&sCurRun) != 0 ? B_BUSY : cur_move(x, y, true, clamp);
		step = st == B_OK;
	} else if (strcmp(p, "hide") == 0) {
		st = atomic_get(&sCurRun) != 0 ? B_BUSY : cur_move(sCur.x, sCur.y, false, false);
		step = st == B_OK;
	} else
		st = B_BAD_VALUE;
	cmd_unlock();
	report("%s: %s\n", cmd, strerror(st));
	if (step && sCur.armed) {	/* P2c.3: what the hardware has now, and the stop rule's state */
		struct cur_watch w1 = cur_watch();
		const char* ch = cur_changed(&w0, &w1);
		bool v = cur_verify(cmd, sCur.shown, false);
		report("%s: shape %ux%u hot %u,%u in buffer %c at %d,%d, %s; %u writes; refused %u, DMUB %u,"
			" underflow 0x%x (before 0x%x), lit snapshot differs %u (before %u): %s\n", cmd, sCur.w,
			sCur.h, sCur.hx, sCur.hy, 'A' + (sCur.buf > 0), sCur.x, sCur.y, sCur.shown ? "shown"
			: "hidden", sCur.last, w1.refused - w0.refused, w1.dmub - w0.dmub, w1.uf, w0.uf, w1.differ,
			w0.differ, v && ch == NULL ? "PASS" : "FAIL");
		if (ch != NULL)
			report("%s: STOP RULE: %s; send cursor off\n", cmd, ch);
	}
	return st;
}

/*
 * P2c.1 cursor-plan <16|32|64|128> <x> <y> [<hx> <hy>] (plan 2.7, P2c.1): an n x n shape's
 * attributes in the next of buffer A/B (its address only: no VRAM write), then the hotspot at
 * (x, y) unclamped, shown, then hidden: three DC calls under GATE_PLAN (every write dropped and
 * recorded), never GATE_CURSOR, so it runs in a RDCN_CURSOR_LIVE 0 build. Each call's writes are
 * classified as GATE_CURSOR would. DC's cursor state is then ahead of the hardware: the cursor is
 * lost and real modesets are refused until reboot (as plan-modeset). held (P2c.2): the caller is
 * the modeset 0 hold, which has the command lock and marks the boot planned after its return to
 * native
 */
static status_t
cmd_cursor_plan(const char* cmd, bool held)
{
	static int buf = -1;
	static const char* const kCall[] = { "cursor-plan attr", "cursor-plan pos show",
		"cursor-plan pos hide" };
	const struct dcn_backend_ops* k = kBackends[0];
	const char* p = cmd + 12;
	uint32 a[5] = { 0 }, n = 0;
	while (n < 5 && *p >= '0' && *p <= '9') {
		a[n++] = parse_num(&p);
		p += *p == ' ';
	}
	uint32 w = a[0], pitch = rdcn_cursor_pitch(w);
	if (*p != '\0' || (n != 3 && n != 5) || (w != 16 && w != 32 && w != 64 && w != 128)
		|| !rdcn_cursor_ok(w, w, pitch, a[3], a[4]) || a[1] > 0x3fff || a[2] > 0x3fff)
		return B_BAD_VALUE;
	if (!sReady || atomic_get(&sBu.state) != BU_UP || atomic_get(&sMs.state) != RDCN_MS_UP
		|| !sMs.head[0].live) {
		report("%s: refused: the bring-up is not UP with head 0 live\n", cmd);
		return B_NOT_ALLOWED;
	}
	if (!held && !cmd_lock()) {
		report("%s: refused: another head command or an accelerant call runs\n", cmd);
		return B_BUSY;
	}
	if (gHost.gate != GATE_CLOSED || sCur.armed) {
		if (!held)
			cmd_unlock();
		return B_BUSY;
	}
	buf = rdcn_cursor_idle(buf);
	uint32 pwr = rd(GC_MEM_PWR_STATUS), seq[4], bad = 0;
	status_t st[3];
	report("--- %s: head 0 at %ux%u, buffer %c (MC 0x%llx), MC base 0x%llx, pitch %u;"
		" CURSOR_MEM_PWR_STATUS 0x%08x (read); gate %d (every write dropped and recorded)\n", cmd,
		sMs.head[0].mode.hdisplay, sMs.head[0].mode.vdisplay, 'A' + buf,
		(unsigned long long)(gHost.fb_mc_base + RDCN_CURSOR_BUF(buf)),
		(unsigned long long)gHost.fb_mc_base, pitch, pwr, GATE_PLAN);
	uint32 dmub0 = trace_cursor_plan_dmub();
	gHost.gate = GATE_PLAN;
	trace_cursor_plan(true);
	seq[0] = trace_seq();
	st[0] = k->cursor_attr(sBackend, 0, RDCN_CURSOR_BUF(buf), w, w, pitch, a[3], a[4],
		DCN_CURSOR_PREMUL);
	seq[1] = trace_seq();
	st[1] = k->cursor_pos(sBackend, 0, a[1], a[2], true);
	seq[2] = trace_seq();
	st[2] = k->cursor_pos(sBackend, 0, a[1], a[2], false);
	seq[3] = trace_seq();
	trace_cursor_plan(false);
	gHost.gate = GATE_CLOSED;
	cur_lose("cursor-plan ran: DC's cursor state is ahead of the hardware");
	if (!held) {
		sMs.planned = true;
		cmd_unlock();
	}
	uint32 dmub = trace_cursor_plan_dmub() - dmub0;
	for (int i = 0; i < 3; i++) {
		report("%s %ux%u hot %u,%u at %u,%u -> %s; writes seq %u..%u (%u)\n", kCall[i], w, w, a[3],
			a[4], a[1], a[2], strerror(st[i]), seq[i], seq[i + 1], seq[i + 1] - seq[i]);
		bad += trace_cursor_plan_report(seq[i], seq[i + 1], kCall[i], gHost.fb_mc_base)
			+ (seq[i + 1] - seq[i] > GC_WRITE_BUDGET) + (st[i] != B_OK);
	}
	report("%s: %u writes in 3 calls (%u/%u/%u), DMUB commands %u: %s; real modesets refused until"
		" reboot%s\n", cmd, seq[3] - seq[0], seq[1] - seq[0], seq[2] - seq[1], seq[3] - seq[2], dmub,
		bad == 0 && dmub == 0 ? "PASS" : "FAIL", held ? " (after this hold's return to native)" : "");
	return bad == 0 && dmub == 0 ? B_OK : B_ERROR;
}

/* P2b.9, under the command lock: the head's list for its node's accelerant, once (D2, D5) */
static status_t
modes_build(int head)
{
	static uint8 e[2048];
	size_t len = sizeof(e);
	struct rdcn_modes* l = &sModeList[head];
	if (l->version != 0)
		return B_OK;
	if (!head_edid(head, e, &len))
		return B_NO_INIT;
	uint32 n = rdcn_edid_list(e, len, sModes, &l->sink, l->modes, RDCN_LIST_MAX), all = n;
	status_t st = rdcn_ms_list(&sMs, head, l->modes, &n, RDCN_LIST_MAX);
	if (st != B_OK)
		return st;
	l->count = n;
	l->version = RDCN_MODES_VERSION;
	char line[320] = "";
	size_t o = 0;
	for (uint32 i = 0; i < n && o < sizeof(line); i++)	/* the report truncates visibly */
		o += snprintf(line + o, sizeof(line) - o, " %ux%u@%u.%03u", l->modes[i].hdisplay,
			l->modes[i].vdisplay, rdcn_mhz(&l->modes[i]) / 1000, rdcn_mhz(&l->modes[i]) % 1000);
	report("modes: head %d %s list: %u sink modes, %u the machine runs now (head %d %s):%s\n",
		head, kModes[sModes], all, n, head, head == 1 || sMs.real & RDCN_REAL_HEAD0_ANY
			? "any geometry" : "the native geometry only", line);
	return B_OK;
}

/*
 * P3.2a hotplug (docs/AMDGPU-P3-PLAN.md 2.2, decisions 5-7, R4, R17). A thread reads the HPD sense
 * of the HDMI/DVI links every hpd_poll_ms (reads only), debounced (rdcn_hpd_sample). A due change
 * (rdcn_hpd_due: a drop while the head sleeps waits for its wake) is rescanned under the command
 * lock and the machine: detect under GATE_DDC, the EDID compared by hash, rdcn_ms_hotplug, then on
 * a change the head-0 list rebuilt, the tail (generation, sink, lost) and the hotplug semaphore.
 * The lock or the machine busy, or head 1's change while head 0 sleeps: retried at the next poll.
 * shortcut: HPD instance = link index, true for the HDMI links 0-1 of this VBIOS (links 2-3 are
 * HPD2 and HPD4); P3.2f maps the DP links when it polls them
 */
#define HPD_LINKS	2
static struct rdcn_hpd sHpd[HPD_LINKS];
static bool sHpdPolled[HPD_LINKS];
static uint32 sHpdHash[HPD_LINKS];	/* the last sink's EDID hash on the link, 0: none yet */
static thread_id sHpdThread = -1;
static int32 sHpdStop, sHotplugSem = -1;
static int32 sRepublish;	/* P3.3a: the head-1 node's publication is due (the poller rescans) */
static int32 sHead1Opens;	/* P3.3d decision 22: open cookies of the head-1 node */
static int32 sHead1Off;	/* P3.4c: the last node client gone after a node SET: the poller's close-off */

static uint32
hpd_sense(uint32 l)
{
	/* DC_HPD_SENSE_DELAYED, the bit dc_link_detect reads: it rises 500 ms after a plug (link_hpd.c), so
	 * a rescan on the raw bit 1 found no sink and was not repeated */
	return host_dc_rd32(&gHost, (RDCN_HPD_STATUS + l * 0x20) / 4) >> 4 & 1;
}

/* the head a link serves: head 0's link, else head 1's (or the link that will be: R17, polled
 * links are HDMI/DVI only); -1 none */
static int
hpd_head(uint32 l)
{
	return l == sHeadConn[0] ? 0 : sHeadConn[1] == ~0u || l == sHeadConn[1] ? 1 : -1;
}

/* under the command lock: the rescan and the policy; B_BUSY: retry at the next poll */
static status_t
hpd_rescan(uint32 l, int sense)
{
	static uint8 e[2048];
	int head = hpd_head(l);
	if (sHpdFail) {
		sHpdFail = false;
		report("hpd: link %u rescan: fail_at rescan (driver settings): B_ERROR before detect, no"
			" action\n", l);
		return B_ERROR;
	}
	/* holding the machine: a head-1 watch re-arm sets the gate too */
	if (__atomic_exchange_n(&sMs.busy, 1, __ATOMIC_ACQUIRE) != 0)
		return B_BUSY;
	dcn_connection c;
	memset(&c, 0, sizeof(c));
	uint32 seq = trace_seq(), refused = gHost.writes_dropped;
	bigtime_t t0 = system_time();
	gHost.gate = GATE_DDC;
	status_t st = kBackends[0]->detect(sBackend, l, &c);
	gHost.gate = GATE_CLOSED;
	__atomic_store_n(&sMs.busy, 0, __ATOMIC_RELEASE);
	size_t len = sizeof(e);
	bool present = st == B_OK && c.connected
		&& kBackends[0]->read_edid(sBackend, l, e, &len) == B_OK;
	uint32 hash = present ? rdcn_edid_hash(e, len) : 0;
	bool changed = present && hash != sHpdHash[l];
	report("hpd: link %u rescan (sense %d, head %d): detect %s, %s, EDID %s; %lld us, writes seq"
		" %u..%u, refused %u\n", l, sense, head, strerror(st), present ? "a sink" : "no sink",
		!present ? "-" : !changed ? "the same" : sHpdHash[l] == 0 ? "new" : "ANOTHER",
		(long long)(system_time() - t0), seq, trace_seq(), gHost.writes_dropped - refused);
	if (st != B_OK || head < 0)
		return st;
	if (head == 1 && present)
		sHeadConn[1] = l;
	bool listed = present && rdcn_hp_listed(e, len, sModes, &sMs.head[head].mode);
	st = rdcn_ms_hotplug(&sMs, head, present, changed, listed);
	if (st == B_BUSY)
		return st;
	struct rdcn_tail* t = RDCN_TAIL(sShared);
	bool gen = changed || present != (t->sink[head] != 0);
	if (head == 1 && sHead1Node && present != (t->sink[1] != 0))
		atomic_set(&sRepublish, 1);	/* decision 9: the node follows its link's sink */
	report("hotplug: head %d %s -> %s%s\n", head, !present ? "sink gone" : changed ? "a sink"
		" (another EDID)" : "sink back", strerror(st), sMs.head[head].lost
		? "; its mode is not in the new list (lost), the head as it is" : "");
	if (present)
		sHpdHash[l] = hash;
	if (gen && head == 1)
		sModeList[1].version = 0;	/* P3.3a: the head-1 node's RDCN_GET_MODES rebuilds it */
	if (gen && head == 0) {
		sModeList[0].version = 0;	/* RDCN_GET_MODES rebuilds it (no sink: the live mode alone) */
		if (present)
			modes_build(0);
		/* shortcut: no EDID decoder in the kernel, so B_GET_EDID_INFO only for the boot EDID's
		 * sink (product, serial); another sink has none until a decoder (P3.4) */
		const edid1_info* b = get_boot_item(VESA_EDID_BOOT_INFO, NULL);
		sShared->has_edid = present && b != NULL && b->vendor.prod_id == (e[10] | e[11] << 8)
			&& b->vendor.serial == le32(e + 12);
		if (sShared->has_edid)
			memcpy(&sShared->edid_info, b, sizeof(*b));
	}
	t->sink[head] = present;
	t->lost[head] = sMs.head[head].lost;
	t->dpms[head] = kDpmsWord[sMs.head[head].dpms];	/* an ON that waited for the sink ran */
	if (gen) {
		t->generation++;
		sem_id s = atomic_get(&sHotplugSem);
		if (s >= 0)
			release_sem_etc(s, 1, B_DO_NOT_RESCHEDULE);
		report("hotplug: generation %u, head %d sink %u lost %u, list %s\n", t->generation, head,
			t->sink[head], t->lost[head], head != 0 ? (sHead1Node ? "head 1's at its next"
				" RDCN_GET_MODES" : "unchanged (head 0's only)")
				: sModeList[0].version != 0 ? "rebuilt" : "none (the live mode alone)");
		report_state("hotplug");	/* P3.2c: DC's live allocations per event (leak check) */
	}
	head1_sync();
	return st;
}

/*
 * P3.4c, under the command lock: the last head-1 node client gone (its exit or its team's death)
 * after a node SET. Head 1 lit: off as "stream-off 1" (rdcn_modeset head 1 off); a sink gone
 * with its relight pending: the relight dropped (head 1 dark already, so no frozen picture when
 * the sink is back). A reopened node or a dev head-1 command since: head 1 kept. B_BUSY: the
 * machine busy, retried at the next poll
 */
static status_t
head1_close_off(void)
{
	struct rdcn_ms_head* h = &sMs.head[1];
	status_t st = B_OK;
	const char* what;
	if (atomic_get(&sHead1Opens) != 0)
		what = "the node open again: head 1 kept";
	else if (!sHead1App)
		what = "a dev head-1 command since: head 1 kept";
	else if (h->live && sCloseOffFail) {
		sCloseOffFail = false;
		st = B_ERROR;
		what = "fail_at close-off (driver settings): failed before the stream-off, head 1 lit";
	} else if (h->live) {
		st = rdcn_modeset(&sMs, 1, NULL, 0);
		if (st == B_BUSY)
			return st;
		what = h->live ? "stream-off FAILED, head 1 lit" : "stream-off, head 1 dark";
	} else if (h->relight) {
		h->relight = false;	/* the hotplug machine's own flag; its callers hold this lock */
		what = "sink gone: its pending relight dropped, head 1 dark";
	} else
		what = h->asleep ? "head 1 asleep (DPMS off): nothing" : "head 1 dark: nothing";
	head1_sync();
	report("head 1 close-off: the last node client gone: %s -> %s\n", what, strerror(st));
	return st;
}

static int32
hpd_poller(void* unused)
{
	bool planned = false;
	while (atomic_get(&sHpdStop) == 0) {
		for (uint32 l = 0; l < HPD_LINKS; l++) {
			if (!sHpdPolled[l])
				continue;
			int head = hpd_head(l);
			bool asleep = head >= 0 && sMs.head[head].asleep;
			if (rdcn_hpd_sample(&sHpd[l], hpd_sense(l)))
				report("hpd: link %u sense %u (%u equal samples)%s\n", l, sHpd[l].stable,
					RDCN_HPD_SAMPLES, asleep && !sHpd[l].stable ? "; head asleep (DPMS): not acted"
						" until it wakes (R4)" : "");
			int due = rdcn_hpd_due(&sHpd[l], asleep);
			/* head 1's lit checks read head 0: no head-1 call while head 0 sleeps */
			if (due < 0 || (head == 1 && sMs.head[0].asleep))
				continue;
			if (sMs.planned) {	/* DC's state is ahead of the hardware: no rescan */
				if (!planned)
					report("hpd: a dry plan ran: no rescans until reboot\n");
				planned = true;
				continue;
			}
			if (!cmd_lock())
				continue;	/* a head command or an accelerant call: the next poll */
			status_t st = hpd_rescan(l, due);
			cmd_unlock();
			if (st != B_BUSY)
				sHpd[l].acted = due;
		}
		/* P3.4c: head 1's lit checks read head 0 (run()), so the close-off waits for its wake */
		if (atomic_get(&sHead1Off) != 0 && !sMs.head[0].asleep && cmd_lock()) {
			status_t st = head1_close_off();
			cmd_unlock();
			if (st != B_BUSY)
				atomic_set(&sHead1Off, 0);
		}
		/* P3.3a, decision 9: outside the command lock; devfs re-runs publish_devices.
		 * shortcut: uninit_driver waits for this thread under devfs' driver lock, which the rescan
		 * takes: an unload that starts between this test and the call hangs; a cancellable
		 * rescan if the driver is ever reloaded with hotplug on */
		if (atomic_get(&sHpdStop) == 0 && atomic_get_and_set(&sRepublish, 0) != 0) {
			status_t r = devfs_rescan_driver(DRIVER_NAME);
			report("head 1 node: /dev/%s %s (%d open): devfs rescan %s\n", sGfx1Name,
				sDevices[3] == sGfx1Name ? "published" : "not published", (int)atomic_get(&sHead1Opens),
				strerror(r));
		}
		snooze(sHpdPollMs * 1000LL);
	}
	return 0;
}

/* after the bring-up's UP (setting hotplug): the links' state as boot detect left it, the thread */
static void
hpd_start(void)
{
	static uint8 e[2048];
	struct rdcn_tail* t = RDCN_TAIL(sShared);
	uint32 n = kBackends[0]->connector_count(sBackend);
	for (uint32 l = 0; l < HPD_LINKS && l < n; l++) {
		size_t len = sizeof(e);
		uint8 s = hpd_sense(l);
		sHpdPolled[l] = rdcn_hpd_polled(link_kind(l), sHpdLinks, l);
		sHpd[l] = (struct rdcn_hpd){ s, RDCN_HPD_SAMPLES, s, s };
		sHpdHash[l] = kBackends[0]->read_edid(sBackend, l, e, &len) == B_OK
			? rdcn_edid_hash(e, len) : 0;
		if (sHpdPolled[l] && hpd_head(l) == 1)
			t->sink[1] = sHpdHash[l] != 0;
		if (sHead1Node && t->sink[1])
			atomic_set(&sRepublish, 1);	/* P3.3a: the poller publishes the head-1 node */
		report("hpd: link %u %s, sense %u, EDID hash 0x%08x\n", l, sHpdPolled[l] ? "polled"
			: !(sHpdLinks >> l & 1) ? "not polled (hotplug_links)" : "not polled (not HDMI/DVI)", s,
			sHpdHash[l]);
	}
	thread_id th = spawn_kernel_thread(hpd_poller, DRIVER_NAME " hpd", B_NORMAL_PRIORITY, NULL);
	status_t st = th < 0 ? th : resume_thread(th);
	sHpdThread = st == B_OK ? th : -1;
	report("hpd: poller every %u ms, %u equal samples, links 0x%x: %s\n", sHpdPollMs,
		RDCN_HPD_SAMPLES, sHpdLinks, strerror(st));
}

/* RDCN_GET_HOTPLUG_SEM: as retrace_sem, the semaphore for the caller's team when none is alive */
static status_t
hotplug_sem(sem_id* out)
{
	static int32 busy;
	int32 count;
	thread_info ti;
	status_t st = B_OK;
	if (atomic_test_and_set(&busy, 1, 0) != 0)
		return B_BUSY;
	sem_id sem = atomic_get(&sHotplugSem);
	if (get_sem_count(sem, &count) != B_OK) {
		sem = create_sem(0, DRIVER_NAME " hotplug");
		st = sem < 0 ? sem : get_thread_info(find_thread(NULL), &ti);
		if (st == B_OK)
			st = set_sem_owner(sem, ti.team);
		if (st != B_OK && sem >= 0)
			delete_sem(sem);
		atomic_set(&sHotplugSem, st == B_OK ? sem : -1);
	}
	*out = atomic_get(&sHotplugSem);
	atomic_set(&busy, 0);
	return st;
}

/*
 * hpd force <0|1> on|off|auto: the link's HPD sense as DC and the poller read it (no write);
 * plan-detect <0|1> (P3.2b): one detect of the link under GATE_PLAN (every write dropped and
 * recorded), classified as GATE_DDC would; the boot is planned after it (DC's link state)
 */
static status_t
cmd_hpd(const char* cmd)
{
	static const char* const kHow[] = { "off", "on", "auto" };
	bool plan = cmd[0] == 'p';
	const char* a = plan ? cmd + 12 : strncmp(cmd, "hpd force ", 10) == 0 ? cmd + 10 : "?";
	uint32 l = a[0] - '0';
	int how = 0;
	while (!plan && how < 3 && (a[1] != ' ' || strcmp(a + 2, kHow[how]) != 0))
		how++;
	if (l >= HPD_LINKS || (plan ? a[1] != '\0' : how == 3)) {
		report("%s: usage: hpd force <0|1> on|off|auto | plan-detect <0|1>\n", cmd);
		return B_BAD_VALUE;
	}
	if (!plan) {
		trace_hpd_force(l, how == 2 ? -1 : how);
		report("hpd: link %u sense %s for DC's and the poller's reads (no write)\n", l,
			how == 2 ? "from the wire" : how ? "forced on" : "forced off");
		return B_OK;
	}
	if (!sReady) {
		report("%s: refused: load-time checks failed\n", cmd);
		return B_NOT_ALLOWED;
	}
	if (atomic_get(&sMs.state) == RDCN_MS_DOWN)
		rdcn_bringup(&sBu);
	if (atomic_get(&sMs.state) == RDCN_MS_DOWN) {
		report("%s: refused: the bring-up is not UP\n", cmd);
		return B_NO_INIT;
	}
	if (!cmd_lock())
		return B_BUSY;
	if (__atomic_exchange_n(&sMs.busy, 1, __ATOMIC_ACQUIRE) != 0) {
		cmd_unlock();
		return B_BUSY;
	}
	dcn_connection c;
	memset(&c, 0, sizeof(c));
	uint32 seq = trace_seq();
	report("--- plan-detect link %u from write seq %u: gate %d (every write dropped)\n", l, seq,
		GATE_PLAN);
	gHost.gate = GATE_PLAN;
	status_t st = kBackends[0]->detect(sBackend, l, &c);
	gHost.gate = GATE_CLOSED;
	sMs.planned = true;
	__atomic_store_n(&sMs.busy, 0, __ATOMIC_RELEASE);
	uint32 end = trace_seq(), out = trace_ddc_report(seq, end, "plan-detect");
	report("plan-detect: link %u: detect %s, connected %u, %u writes dropped, outside GATE_DDC %u:"
		" %s; DC's link state may be ahead of the hardware: real modesets refused until reboot\n",
		l, strerror(st), c.connected, end - seq, out, st == B_OK && out == 0 ? "PASS" : "FAIL");
	cmd_unlock();
	report_state("plan-detect");
	return st == B_OK && out == 0 ? B_OK : B_ERROR;
}

EXPORT void
uninit_driver(void)
{
	if (sHpdThread >= 0) {	/* the poller's code is in this add-on */
		status_t r;
		atomic_set(&sHpdStop, 1);
		wait_for_thread(sHpdThread, &r);
	}
	if (sWatchThread >= 0) {	/* the head-1 watch's code is in this add-on */
		status_t r;
		atomic_set(&sWatchStop, 1);
		wait_for_thread(sWatchThread, &r);
	}
	if (sCurThread >= 0) {	/* cursor on's thread: it turns the cursor off as it ends */
		status_t r;
		atomic_set(&sCurStop, 1);
		wait_for_thread(sCurThread, &r);
	}
	if (sVblank1Thread >= 0) {	/* head 1's poller (P3.3a); head 0's stops with it */
		status_t r;
		atomic_set(&sVblankStop, 1);
		wait_for_thread(sVblank1Thread, &r);
	}
	if (sVblankThread >= 0) {	/* the poller's code is in this add-on */
		status_t r;
		atomic_set(&sVblankStop, 1);
		wait_for_thread(sVblankThread, &r);
	}
	if (sAdoptThread >= 0) {	/* the sampler's code is in this add-on */
		status_t r;
		atomic_set(&sAdoptStop, 1);
		wait_for_thread(sAdoptThread, &r);
	}
	gfx_engines_stop("unload");	/* the CP and SDMA0 rings stay live after the bring-up (3D step 3) */
	gpu3d_free();
	gfx_ih_stop("unload");	/* the handler's code is in this add-on */
	/* do not leave the PSP pointing at our ring (as P1b) */
	if (gHost.mmio != NULL) {
		gHost.gate = GATE_DMUB;
		psp_ring_stop("unload");
		gHost.gate = GATE_CLOSED;
	}
	free_all();
}

static status_t
rdcn_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = strcmp(name, TRACE_DEVICE) == 0 ? TRACE_COOKIE
		: strcmp(name, sGfxName) == 0 ? GFX_COOKIE : strcmp(name, sGfx1Name) == 0 ? GFX1_COOKIE
		: NULL;
	if (*cookie == GFX1_COOKIE)
		atomic_add(&sHead1Opens, 1);
	return B_OK;
}

static status_t
rdcn_close(void* cookie)
{
	return B_OK;
}

static status_t
rdcn_free(void* cookie)
{
	/* decision 22: the last client gone without a sink: the poller unpublishes the node (never
	 * devfs_rescan_driver from here, inside devfs). P3.4c: and after a node SET the poller's
	 * close-off (the free hook runs on a team's death too; no DC work inside devfs's close) */
	if (cookie == GFX1_COOKIE && atomic_add(&sHead1Opens, -1) == 1 && sShared != NULL) {
		if (sHead1App)
			atomic_set(&sHead1Off, 1);
		if (RDCN_TAIL(sShared)->sink[1] == 0)
			atomic_set(&sRepublish, 1);
	}
	return B_OK;
}

/*
 * The graphics node: the EFI framebuffer driver's ioctls (framebuffer/
 * device.cpp device_ioctl), so framebuffer.accelerant works unchanged. Only
 * VESA_GET_PRIVATE_DATA writes to the GPU (the bring-up, once). P3.3a: every op
 * acts on the node's head (the cookie, decision 8).
 */
static status_t
rdcn_control(void* cookie, uint32 op, void* arg, size_t len)
{
	int head = rdcn_cookie_head(cookie);
	if (head < 0)
		return B_DEV_INVALID_IOCTL;
	if (head == 1 && (op == RDCN_CURSOR_SET || op == RDCN_CURSOR_MOVE || op == RDCN_CURSOR_RESET))
		return B_UNSUPPORTED;	/* decision 10: app_server's software cursor on head 1 */
	switch (op) {
		case B_GET_ACCELERANT_SIGNATURE:
			dprintf(DRIVER_NAME ": acc: %s\n", sAccelerant);
			return user_strlcpy(arg, sAccelerant, B_FILE_NAME_LENGTH) < B_OK
				? B_BAD_ADDRESS : B_OK;
		case VESA_GET_PRIVATE_DATA:
		{
			status_t st = rdcn_bringup(&sBu);
			if (st == B_OK && head == 1)
				st = head1_areas();
			return st != B_OK ? st : user_memcpy(arg, head == 1 ? &sShared1Area : &sSharedArea,
				sizeof(area_id));
		}
		case VESA_CLONE_FRAME_BUFFER:
		{
			if (atomic_get(&sBu.state) != BU_UP || (head == 1 && sFb1Area < 0))
				return B_NO_INIT;
			void* dummy;
			area_id a = vm_clone_area(B_CURRENT_TEAM, "cloned framebuffer", &dummy, B_ANY_ADDRESS,
				B_READ_AREA | B_WRITE_AREA, 0, head == 1 ? sFb1Area : sFbArea, true);
			return a < 0 ? a : _user_get_area_info(a, arg);
		}
		case VESA_GET_DEVICE_NAME:
			return user_strlcpy(arg, head == 1 ? sGfx1Name : sGfxName, B_PATH_NAME_LENGTH) < B_OK
				? B_BAD_ADDRESS : B_OK;
		case RDCN_GET_RETRACE_SEM:
		{
			sem_id sem;
			if (atomic_get(&sBu.state) != BU_UP)
				return B_NO_INIT;
			status_t st = retrace_sem(head, &sem);
			return st != B_OK ? st : user_memcpy(arg, &sem, sizeof(sem));
		}
		case RDCN_GET_HOTPLUG_SEM:	/* P3.2a, decision 7 */
		{
			sem_id sem;
			if (!sHotplug)
				return B_UNSUPPORTED;
			if (atomic_get(&sBu.state) != BU_UP)
				return B_NO_INIT;
			status_t st = hotplug_sem(&sem);
			return st != B_OK ? st : user_memcpy(arg, &sem, sizeof(sem));
		}
		case RDCN_GET_MODES:
		{
			if (atomic_get(&sBu.state) != BU_UP)
				return B_NO_INIT;
			if (len < sizeof(sModeList[0]))
				return B_BAD_VALUE;
			if (!cmd_lock())
				return B_BUSY;
			status_t st = modes_build(head);
			cmd_unlock();
			return st != B_OK ? st : user_memcpy(arg, &sModeList[head], sizeof(sModeList[0]));
		}
		case RDCN_SET_MODE:
		{
			dcn_mode m;
			if (atomic_get(&sBu.state) != BU_UP)
				return B_NO_INIT;
			if (len < sizeof(m))
				return B_BAD_VALUE;
			if (user_memcpy(&m, arg, sizeof(m)) != B_OK)
				return B_BAD_ADDRESS;
			if (!cmd_lock())
				return B_BUSY;
			/* P3.3a: a dev head-1 run with its dead-man owns head 1 (stream-off 1 first) */
			const struct rdcn_modes* l = &sModeList[head];
			status_t st = head == 1 && atomic_get(&sWatchRunning) != 0 ? B_BUSY : modes_build(head);
			sFillBlack = head == 1;
			if (st == B_OK)
				st = rdcn_ms_set(&sMs, head, &l->sink, l->modes, l->count, &m);
			sFillBlack = false;
			sHead1App = sHead1App || (head == 1 && st == B_OK);
			head1_sync();
			cmd_unlock();
			report("set-mode: head %d %ux%u@%u.%03u %u kHz total %ux%u -> %s\n", head, m.hdisplay,
				m.vdisplay, rdcn_mhz(&m) / 1000, rdcn_mhz(&m) % 1000, m.clock_khz, m.htotal, m.vtotal,
				strerror(st));
			return st;
		}
		/* P3.1a: the node's head (P3.3a: the cookie's); the command lock as SET */
		case VESA_GET_DPMS_MODE:
		case VESA_SET_DPMS_MODE:
		{
			uint32 w, d = 0;
			if (!sDpms)
				return B_UNSUPPORTED;
			if (atomic_get(&sBu.state) != BU_UP)
				return B_NO_INIT;
			if (op == VESA_GET_DPMS_MODE)
				return user_memcpy(arg, &RDCN_TAIL(sShared)->dpms[head], sizeof(w));
			if (len < sizeof(w))
				return B_BAD_VALUE;
			if (user_memcpy(&w, arg, sizeof(w)) != B_OK)
				return B_BAD_ADDRESS;
			while (d < 4 && kDpmsWord[d] != w)
				d++;
			if (d == 4)
				return B_BAD_VALUE;	/* not one state (B_DPMS_REDUCED_ON is not offered) */
			if (!cmd_lock())
				return B_BUSY;
			status_t st = dpms_call(head, d, 0, "set-dpms");
			cmd_unlock();
			return st;
		}
		/* P2c 2.5: the command lock, B_BUSY to the loser (app_server holds its own write lock) */
		case RDCN_CURSOR_SET:
		{
			struct rdcn_cursor_shape c;
			if (sCur.dev)
				return B_UNSUPPORTED;	/* hw_cursor dev: app_server keeps the software cursor */
			if (len < sizeof(c))
				return B_BAD_VALUE;
			if (user_memcpy(&c, arg, sizeof(c)) != B_OK)
				return B_BAD_ADDRESS;
			status_t st = cur_ready();
			if (st != B_OK)
				return st;
			if (!rdcn_cursor_ok(c.width, c.height, c.pitch, c.hot_x, c.hot_y))
				return B_BAD_VALUE;
			if (!cmd_lock())
				return B_BUSY;
			st = user_memcpy(sCurPx, c.bits, (size_t)c.pitch * c.height * 4) != B_OK
				? B_BAD_ADDRESS : cur_set(c.width, c.height, c.hot_x, c.hot_y);
			cmd_unlock();
			return st;
		}
		case RDCN_CURSOR_MOVE:
		{
			struct rdcn_cursor_move c;
			if (sCur.dev)
				return B_UNSUPPORTED;
			if (len < sizeof(c))
				return B_BAD_VALUE;
			if (user_memcpy(&c, arg, sizeof(c)) != B_OK)
				return B_BAD_ADDRESS;
			if (!cmd_lock())
				return B_BUSY;
			status_t st = cur_move(c.x, c.y, (c.flags & RDCN_CURSOR_SHOW) != 0, true);
			cmd_unlock();
			return st;
		}
		case RDCN_CURSOR_RESET:
		{
			if (sCur.dev)
				return B_UNSUPPORTED;	/* no hooks for the accelerant (P2c.3) */
			if (!cmd_lock())
				return B_BUSY;
			status_t st = cur_ready();
			if (st == B_OK)
				st = cur_thaw() ? B_NOT_ALLOWED : cur_off(true);
			sCur.acc = sCur.acc || st == B_OK;
			cmd_unlock();
			return st;
		}
	}
	return B_DEV_INVALID_IOCTL;
}

static status_t
rdcn_read(void* cookie, off_t pos, void* buf, size_t* len)
{
	if (cookie == GFX_COOKIE || cookie == GFX1_COOKIE) {
		*len = 0;
		return B_NOT_ALLOWED;
	}
	if (cookie != NULL) {
		*len = trace_read(pos, buf, *len);
		return B_OK;
	}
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

/* refused without the setting gpu3d_debug: they reach any client's objects, or run the compute HQD experiment (the
 * reports gpu3d, gpu3d-client, gpu3d-banks, cmp-survey and ih stay) */
static const char* const kDebugCmds[] = { "gpu3d-vm", "gpu3d-bo", "gpu3d-fence", "cmp-ring", "cmp-reset" };

static status_t
rdcn_write(void* cookie, off_t pos, const void* buf, size_t* len)
{
	char cmd[48];
	size_t n = *len < sizeof(cmd) - 1 ? *len : sizeof(cmd) - 1;
	if (cookie != NULL) {
		*len = 0;
		return B_NOT_ALLOWED;
	}
	if (user_memcpy(cmd, buf, n) != B_OK) {
		*len = 0;
		return B_BAD_ADDRESS;
	}
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == ' '))
		cmd[--n] = '\0';
	if (strcmp(cmd, "clear") == 0) {	/* the loop's report starts empty; syslog keeps it all */
		cpu_status cs = disable_interrupts();
		acquire_spinlock(&sReportLock);
		sReportLen = 0;
		release_spinlock(&sReportLock);
		restore_interrupts(cs);
		report("report: cleared\n");
		return B_OK;
	}
	for (size_t i = 0; !gHost.debug3d && i < sizeof(kDebugCmds) / sizeof(kDebugCmds[0]); i++)
		if (strncmp(cmd, kDebugCmds[i], strlen(kDebugCmds[i])) == 0) {
			report("%s: refused: needs the driver setting gpu3d_debug true\n", kDebugCmds[i]);
			*len = 0;
			return B_NOT_ALLOWED;
		}
	if (strcmp(cmd, "ih") == 0) {	/* 3.2: the IH counters (read only) */
		gfx_ih_report();
		return B_OK;
	}
	if (strncmp(cmd, "gpu3d-ring ", 11) == 0) {	/* 3D step 3: n jobs on each live ring */
		const char* p = cmd + 11;
		uint32 n = parse_num(&p);
		if (*p != '\0' || n < 1 || n > 1000000) {
			*len = 0;
			return B_BAD_VALUE;
		}
		int32 missed = atomic_get(&sPollMissed);
		status_t st = gfx_run_test(n);
		report("gpu3d-ring: retrace poller missed %d frames during the run\n",
			atomic_get(&sPollMissed) - missed);
		if (st != B_OK)
			*len = 0;
		return st;
	}
	if (strncmp(cmd, "cmp-", 4) == 0) {	/* 3D step 13 C0/C1: the MEC compute HQD experiment (gfx.c) */
		status_t st = gfx_cmp_command(cmd);
		if (st != B_OK)
			*len = 0;
		return st;
	}
	if (strncmp(cmd, "gpu3d", 5) == 0) {	/* 3D steps 4-5: counters and kernel jobs (gpu3d_dev.c) */
		status_t st = gpu3d_command(cmd);
		if (st == B_OK && strcmp(cmd, "gpu3d") == 0)	/* step 9: the hang matrix's display check */
			report("gpu3d: retrace poller missed %d frames since it started\n", atomic_get(&sPollMissed));
		if (st != B_DEV_INVALID_IOCTL) {
			if (st != B_OK)
				*len = 0;
			return st;
		}
	}
	if (strcmp(cmd, "selftest") == 0) {
		worker_selftest();
		scanout_selftest();
		bringup_selftest();
		retrace_selftest();
		trace_selftest();
		rdcn_ms_selftest(report);
		return B_OK;
	}
	if (strncmp(cmd, "cursor ", 7) == 0 || strncmp(cmd, "cursor-test ", 12) == 0) {
		status_t st = cmd_cursor(cmd);
		if (st != B_OK)
			*len = 0;
		return st;
	}
	if (strncmp(cmd, "hpd ", 4) == 0 || strncmp(cmd, "plan-detect ", 12) == 0) {	/* P3.2a */
		status_t st = cmd_hpd(cmd);
		if (st != B_OK)
			*len = 0;
		return st;
	}
	if (strncmp(cmd, "cursor-plan ", 12) == 0) {
		status_t st = cmd_cursor_plan(cmd, false);
		if (st != B_OK)
			*len = 0;
		return st;
	}
	if (strncmp(cmd, "validate ", 9) == 0 || strncmp(cmd, "plan-modeset ", 13) == 0
		|| strncmp(cmd, "modeset ", 8) == 0 || strncmp(cmd, "stream-off ", 11) == 0
		|| strncmp(cmd, "dpms ", 5) == 0 || strncmp(cmd, "plan-dpms ", 10) == 0) {
		status_t st = cmd_head(cmd);
		if (st != B_OK)
			*len = 0;
		return st;
	}
	int plan = strcmp(cmd, "plan") == 0 ? RUN_PLAN : strcmp(cmd, "plan-full") == 0 ? RUN_PLAN_FULL
		: strcmp(cmd, "plan-adopt") == 0 ? RUN_PLAN_ADOPT : strncmp(cmd, "adopt ", 6) == 0 ? RUN_ADOPT
		: strcmp(cmd, "storm") == 0 ? RUN_STORM : strncmp(cmd, "commit ", 7) == 0 ? RUN_COMMIT
		: strncmp(cmd, "plane ", 6) == 0 ? RUN_PLANE : strncmp(cmd, "flips ", 6) == 0 ? RUN_FLIPS
		: strncmp(cmd, "soak ", 5) == 0 ? RUN_SOAK : 0;
	int seconds = 60;
	int most = plan == RUN_ADOPT ? 3600 : 600;
	if (plan >= RUN_COMMIT) {	/* "commit|plane <1..600>", "flips <5..600>", "soak <70..600>", "adopt <1..3600>" */
		const char* p = strchr(cmd, ' ') + 1;
		for (seconds = 0; *p >= '0' && *p <= '9' && seconds <= most; p++)
			seconds = seconds * 10 + *p - '0';
		if (*p != '\0')
			seconds = 0;
	}
	if (seconds < (plan == RUN_FLIPS ? 5 : plan == RUN_SOAK ? 70 : 1) || seconds > most) {
		*len = 0;
		return B_BAD_VALUE;
	}
	if (strcmp(cmd, "dmub") != 0 && strcmp(cmd, "create") != 0
		&& strcmp(cmd, "hwinit-dry") != 0 && strcmp(cmd, "hwinit") != 0
		&& strcmp(cmd, "detect") != 0 && plan == 0) {
		*len = 0;
		return B_BAD_VALUE;
	}
	if (!sReady) {
		report("%s: refused: load-time checks failed\n", cmd);
		*len = 0;
		return B_NOT_ALLOWED;
	}
	if (plan == RUN_ADOPT) {	/* the bring-up's checks step claims */
		status_t st = cmd_adopt(seconds);
		if (st != B_OK)
			*len = 0;
		return st;
	}
	if (!claim()) {
		report("%s: refused: a command or the graphics bring-up already ran this boot (reboot)\n",
			cmd);
		*len = 0;
		return B_BUSY;
	}
	status_t st = strcmp(cmd, "dmub") == 0 ? cmd_dmub()
		: strcmp(cmd, "create") == 0 ? cmd_create()
		: cmd_hwinit(strcmp(cmd, "hwinit-dry") == 0, strcmp(cmd, "detect") == 0 || plan, plan,
			seconds);
	if (st != B_OK)
		*len = 0;
	return st;
}

static device_hooks sHooks = {
	rdcn_open, rdcn_close, rdcn_free, rdcn_control, rdcn_read, rdcn_write,
	NULL, NULL, NULL, NULL
};

EXPORT const char**
publish_devices(void)
{
	/* P3.3a, decision 9: the head-1 node while head 1's link has a sink (devfs_rescan_driver
	 * re-asks); decision 22: or while a client holds it open (the head absent: tail sink 0) */
	bool head1 = rdcn_head1_node(sHead1Node, sDevices[2] != NULL,
		sShared != NULL && RDCN_TAIL(sShared)->sink[1] != 0, atomic_get(&sHead1Opens));
	rdcn_node_slots(&sDevices[2], head1 ? sGfx1Name : NULL, gpu3d_node());
	return sDevices;
}

EXPORT device_hooks*
find_device(const char* name)
{
	return strcmp(name, DEVICE_NAME) == 0 || strcmp(name, TRACE_DEVICE) == 0
		|| (sDevices[2] != NULL && strcmp(name, sGfxName) == 0)
		|| (sDevices[3] == sGfx1Name && strcmp(name, sGfx1Name) == 0) ? &sHooks : gpu3d_find(name);
}
