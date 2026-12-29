/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Register access for the backend (plan P1c 4.2, 8.4): bounds check against
 * BAR5 (no silent wrap), the stage write gate, and the write trace that is
 * also the "DC as oracle" record (plan 1.5). Every register write in the
 * add-on (DC, dmub_srv, psp.c) goes through host_wr32. A refused write never
 * reaches the hardware; it returns as if done and is counted.
 */
#include "host.h"
#include "gate_modeset.h"
#include "gate_cursor.h"
#include "gfx_ring.h"
#include "modeset.h"
#include "rdcn_cursor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* MP1_SMN_C2PMSG_67/83/91 (MP1 seg0 0x16000, mp_13_0_5_offset.h; dcn314_smu.c:38,119-164) */
#define C2PMSG_67	(0x58a0c / 4)	/* message id */
#define C2PMSG_83	(0x58a4c / 4)	/* parameter */
#define C2PMSG_91	(0x58a6c / 4)	/* response (cleared by the driver first) */
/* P1b's write set (driver/p1b writable()): DMCUB block, DMUIF reset, PSP mailbox */
#define DMCUB_FIRST	(0x0d938 / 4)	/* DMCUB_REGION0_OFFSET */
#define DMCUB_LAST	(0x0db00 / 4)	/* DMCUB_CNTL2 */
#define MMHUBBUB_SOFT_RESET	(0x0e008 / 4)
#define MP0_C2PMSG(n)	((0x58200 + ((n) - 64) * 4) / 4)
/* GATE_SMU_GFX (docs/3D-BRINGUP-SEQUENCE.md 8): the 13.0.4 driver mailbox C2PMSG_66/82/90
 * (smu_v13_0_4_ppt.c:1134-1136), never 67/83/91; BIF_BX0_PCIE_INDEX2 (nbio_7_7_0_offset.h, dword
 * 0xe, seg0 0) with the MP1 firmware flags' SMN address (smu_v13_0.h:33,38) */
#define C2PMSG_66	(0x58a08 / 4)
#define C2PMSG_82	(0x58a48 / 4)
#define C2PMSG_90	(0x58a68 / 4)
#define PCIE_INDEX2	(0x38 / 4)
#define SMN_MP1_FW_FLAGS	0x3b10028u
#define PPSMC_ENABLE_GFX_IMU	0x16	/* smu_v13_0_4_ppsmc.h */

/*
 * SMU messages dc_create may send (dcn314_clk_mgr_construct ->
 * dcn314_smu_get_smu_version, dcn314_get_dpm_table_from_smu;
 * dcn314_smu.c:64-86): read-only for the PMFW except that 0x10 makes it
 * write the DPM clock table into our carve-out (address from 0x0e/0x0f).
 */
static const uint32 kSmuAllowed[] = {
	0x02,	/* GetSmuVersion */
	0x0e,	/* SetVbiosDramAddrHigh */
	0x0f,	/* SetVbiosDramAddrLow */
	0x10,	/* TransferTableSmu2Dram */
};

/* Non-SMU writes dc_create makes (DCN seg2 0x34C0, dcn_3_1_4_offset.h), byte offsets */
static const uint32 kCreateAllowed[] = {
	0x0e118,	/* AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e130,	/* AZF0ENDPOINT1_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e148,	/* AZF0ENDPOINT2_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e160,	/* AZF0ENDPOINT3_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e178,	/* AZF0ENDPOINT4_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x176d0,	/* DC_GPIO_HPD_MASK (HPD GPIO open during link construction) */
	0x14f60,	/* HPD0_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
	0x14f80,	/* HPD1_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
	0x14fa0,	/* HPD2_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
	0x14fe0,	/* HPD4_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
};

/*
 * The lit link's DIG (= its PHY and HPD instance), from the load-time
 * adopt_boot. A range with a stride names instance 0 and moves to this one.
 * P1c's board (DIG1) until trace_lit; no commit runs without an adopt.
 */
static uint32 sLitDig = 1;
typedef struct { uint32 first, last; const char* what; uint32 stride; } range;
/*
 * P1c.2b deny list: the lit path (GOP pipe 0 -> OTG0 -> the adopted DIG ->
 * its PHY and HPD). A write here under GATE_OPEN is refused and reported: it
 * is an assertion (P1c.2a saw none). Byte offsets, inclusive, from
 * dcn_3_1_4_offset.h (seg1 0xc0, seg2 0x34c0); strides from its instances.
 */
static const range kDeny[] = {
	{ 0x00500, 0x0050c, "DCCG OTG0_PIXEL_RATE_CNTL, DP_DTO0_PHASE/MODULO, OTG0_PHYPLL_PIXEL_RATE_CNTL" },
	{ 0x0d448, 0x0d448, "DCCG lit PHYxSYMCLK_CLOCK_CNTL", 4 },
	{ 0x0ea94, 0x0eaf0, "HUBP0 (DCSURF config .. DCHUBP_CNTL .. MEASURE_WIN)" },
	{ 0x0eb1c, 0x0eca0, "HUBPREQ0 (surface pitch/address, FLIP_CONTROL, EARLIEST_INUSE)" },
	{ 0x13e28, 0x13e44, "ODM0 (OPTC0 input/data source)" },
	{ 0x13fa8, 0x14184, "OTG0 (H/V total/blank/sync, OTG_CONTROL, OTG_MASTER_EN, update lock)" },
	{ 0x14f10, 0x14f10, "lit DIO_LINKx_CNTL", 4 },
	{ 0x14f50, 0x14f60, "lit HPDn_DC_HPD_*", 0x20 },
	{ 0x1552c, 0x1552c, "lit DIGn_DIG_FE_CNTL", 0x400 },
	{ 0x155c4, 0x155c8, "lit DIGn_DIG_BE_CNTL, DIGn_DIG_BE_EN_CNTL", 0x400 },
	{ 0x15698, 0x15698, "lit DIGn_FORCE_DIG_DISABLE", 0x400 },
	{ 0x174b4, 0x174b8, "lit UNIPHYx_LINK_CNTL, UNIPHYx_CHANNEL_XBAR_CNTL", 8 },
	/* shortcut: DCIO_UNIPHY0 is not in dcn_3_1_4_offset.h (1..4 are); its range is UNIPHY1's
	 * minus the stride, an unnamed hole there. Name it if a header ever does */
	{ 0x177a0, 0x17884, "lit DCIO_UNIPHYn (transmitter macro)", 0x360 },
};
static uint32 sDenyHits;

/*
 * P1d plan 6.1 classes, used to label the GATE_PLAN record (P1d.1) and,
 * once that record is reviewed, the P1d.2 commit gate. Byte offsets,
 * inclusive (dcn_3_1_4_offset.h; DENTIST is seg1 0xc0 + 0x64).
 */
static const range kHardDeny[] = {	/* may not change in any seamless stage */
	{ 0x13fa8, 0x13fbc, "OTG0 H timing, V_TOTAL" },
	{ 0x13fd8, 0x13fe4, "OTG0 V blank/sync, TRIGA_CNTL" },
	{ 0x13fec, 0x13ffc, "OTG0 TRIGB, force count, flow, stereo" },
	{ 0x14004, 0x14004, "OTG0_OTG_CONTROL" },
	{ 0x14010, 0x14010, "OTG0 interlace" },
	{ 0x1403c, 0x14040, "OTG0 count control" },
	{ 0x14070, 0x14070, "OTG0 0x14070 (plan: MASTER_EN)" },
	{ 0x00500, 0x0050c, "DCCG OTG0 pixel rate / DTO / PHYPLL rate" },
	{ 0x0d448, 0x0d448, "DCCG lit PHYxSYMCLK_CLOCK_CNTL", 4 },
	{ 0x15698, 0x15698, "lit DIGn_FORCE_DIG_DISABLE", 0x400 },
	{ 0x14f10, 0x14f10, "lit DIO_LINKx_CNTL", 4 },
	{ 0x14f50, 0x14f60, "lit HPDn", 0x20 },
	{ 0x174b4, 0x174b8, "lit UNIPHYx_LINK_CNTL/XBAR", 8 },
	{ 0x177a0, 0x17884, "lit DCIO_UNIPHYn", 0x360 },
};
static const range kSameOnly[] = {	/* may be written with the value already there */
	{ 0x13fc0, 0x13fcc, "OTG0 V_TOTAL_MIN/MAX/MID/CONTROL" },
	{ 0x1552c, 0x1552c, "lit DIGn_DIG_FE_CNTL", 0x400 },
	{ 0x155c4, 0x155c8, "lit DIGn_DIG_BE_CNTL/BE_EN_CNTL", 0x400 },
};
static const range kTrigger[] = {	/* a write acts even with the same value: human review */
	{ 0x00490, 0x00490, "DENTIST_DISPCLK_CNTL (DIO FIFO resync)" },
	{ 0x14128, 0x14128, "OTG0_OTG_MASTER_UPDATE_LOCK" },
	{ 0x14068, 0x1406c, "OTG0_OTG_UPDATE_LOCK/DOUBLE_BUFFER_CONTROL" },
	{ 0x0eb6c, 0x0eb70, "HUBPREQ0_DCSURF_FLIP_CONTROL/2" },
	{ 0x13fe8, 0x13fe8, "OTG0_OTG_TRIGA_MANUAL_TRIG (one-shot vupdate; DRR must be off)" },
};

static const char*
in_ranges(const range* r, size_t n, uint32 dword)
{
	for (size_t i = 0; i < n; i++) {
		uint32 o = r[i].stride * sLitDig;
		if (dword >= (r[i].first + o) / 4 && dword <= (r[i].last + o) / 4)
			return r[i].what;
	}
	return NULL;
}
#define CLASS(t, d)	in_ranges(t, sizeof(t) / sizeof(t[0]), d)

/*
 * P1d.2 GATE_COMMIT (plan 6.1). A write outside the former deny list passes
 * (as GATE_OPEN); one inside it passes only if value-identical, a trigger,
 * the lit DIG FE stereosync toggle, or in the plan budget. From the plane add
 * (DCN_STAGE_PLANE, P1d.3) on, also the plane budget, the plane SMU
 * allowlist and DMUB CLK_MGR NOTIFY_CLOCKS. Byte offsets.
 */
#define LIT_FE_CNTL		((0x1552c + sLitDig * 0x400) / 4)
#define STEREOSYNC_GATE_EN	(1u << 8)	/* DIGn_DIG_FE_CNTL (dcn_3_1_4_sh_mask.h) */
#define TRIGA_MANUAL_TRIG	(0x13fe8 / 4)
#define DMCUB_INBOX1_WPTR	(0x0da58 / 4)
#define DMCUB_GPINT_DATAIN1	(0x0dae0 / 4)
/* status 1, DMUB_GPINT__IDLE_OPT_NOTIFY_STREAM_MASK (8), mask 1 = OTG0 (P1d.1 commit) */
#define GPINT_NOTIFY_OTG0	0x10080001
/* former deny-list registers outside the classes that P1d.1's commit changed (seq 303-395) */
static const uint32 kCommitBudget[] = {
	0x13e28,	/* ODM0_OPTC_INPUT_GLOBAL_CONTROL 0 -> 0x1000 (OPTC_UNDERFLOW_CLEAR) */
	0x14104,	/* OTG0_OTG_STATIC_SCREEN_CONTROL 0x02010000 -> 0x00020000 (event mask) */
};
/*
 * Former deny-list registers the P1d.2 plan's plane add changed
 * (p1d2_plan_report.txt "plan plane+flip part", seq 396-620: the plane add,
 * dc_post_update_surfaces_to_stream and the CRC configure). The flip to B
 * (seq 621-632) needs nothing more: its registers are triggers, same-value
 * or the address below. Open only from DCN_STAGE_PLANE on.
 */
#define HUBP0_DCHUBP_CNTL	(0x0eacc / 4)
#define HUBP_BLANK_VTG		0xf1u	/* DCHUBP_CNTL HUBP_BLANK_EN, HUBP_VTG_SEL: never change */
#define HUBPREQ0_ADDRESS	(0x0eb28 / 4)	/* low dword; ADDRESS_HIGH 0x0eb2c stays same-value */
static const uint32 kPlaneBudget[] = {
	0x0ea98,	/* HUBP0_DCSURF_ADDR_CONFIG */
	0x0eab0,	/* HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION_C */
	0x0eac0,	/* HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION_C */
	0x0eac4,	/* HUBP0_DCHUBP_REQ_SIZE_CONFIG */
	0x0eacc,	/* HUBP0_DCHUBP_CNTL (BLANK_EN/VTG_SEL pinned) */
	0x0eadc,	/* HUBP0_HUBPREQ_DEBUG */
	0x0eb28,	/* HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS (scanout range only) */
	0x0eba4,	/* HUBPREQ0_DCN_EXPANSION_MODE */
	0x0eba8,	/* HUBPREQ0_DCN_TTU_QOS_WM */
	0x0ebac,	/* HUBPREQ0_DCN_GLOBAL_TTU_CNTL */
	0x0ebb0,	/* HUBPREQ0_DCN_SURF0_TTU_CNTL0 */
	0x0ebb4,	/* HUBPREQ0_DCN_SURF0_TTU_CNTL1 */
	0x0ebb8,	/* HUBPREQ0_DCN_SURF1_TTU_CNTL0 */
	0x0ebc0,	/* HUBPREQ0_DCN_CUR0_TTU_CNTL0 */
	0x0ec10,	/* HUBPREQ0_BLANK_OFFSET_0 */
	0x0ec14,	/* HUBPREQ0_BLANK_OFFSET_1 */
	0x0ec18,	/* HUBPREQ0_DST_DIMENSIONS */
	0x0ec1c,	/* HUBPREQ0_DST_AFTER_SCALER */
	0x0ec20,	/* HUBPREQ0_PREFETCH_SETTINGS */
	0x0ec2c,	/* HUBPREQ0_VBLANK_PARAMETERS_1 */
	0x0ec34,	/* HUBPREQ0_VBLANK_PARAMETERS_3 */
	0x0ec38,	/* HUBPREQ0_VBLANK_PARAMETERS_4 */
	0x0ec3c,	/* HUBPREQ0_FLIP_PARAMETERS_0 */
	0x0ec40,	/* HUBPREQ0_FLIP_PARAMETERS_1 */
	0x0ec44,	/* HUBPREQ0_FLIP_PARAMETERS_2 */
	0x0ec48,	/* HUBPREQ0_NOM_PARAMETERS_0 */
	0x0ec4c,	/* HUBPREQ0_NOM_PARAMETERS_1 */
	0x0ec58,	/* HUBPREQ0_NOM_PARAMETERS_4 */
	0x0ec5c,	/* HUBPREQ0_NOM_PARAMETERS_5 */
	0x0ec68,	/* HUBPREQ0_PER_LINE_DELIVERY_PRE */
	0x0ec6c,	/* HUBPREQ0_PER_LINE_DELIVERY */
	0x0ec74,	/* HUBPREQ0_REF_FREQ_TO_PIX_FREQ */
	0x140a0,	/* OTG0_OTG_CRC_CNTL */
	0x140a4,	/* OTG0_OTG_CRC0_WINDOWA_X_CONTROL */
	0x140a8,	/* OTG0_OTG_CRC0_WINDOWA_Y_CONTROL */
	0x140ac,	/* OTG0_OTG_CRC0_WINDOWB_X_CONTROL */
	0x140b0,	/* OTG0_OTG_CRC0_WINDOWB_Y_CONTROL */
	0x14118,	/* OTG0_OTG_VSTARTUP_PARAM */
	0x1411c,	/* OTG0_OTG_VUPDATE_PARAM */
	0x14120,	/* OTG0_OTG_VREADY_PARAM */
};
/* allowed first: a class >= C_SMU is refused */
enum { C_OPEN, C_SAME, C_TRIGGER, C_FE, C_BUDGET, C_PLANE, C_DMUB, C_SMUOK, C_SMU, C_REFUSED,
	C_HARD, C_COUNT };
static const char* const kClassName[C_COUNT] = { "open (not lit path)", "same value",
	"trigger", "lit DIG FE stereosync (bit 8 only)", "plan budget", "plane budget",
	"DMUB publish/GPINT", "SMU plane allowlist", "SMU (refused)", "REFUSED", "HARD-DENY" };
static bool sCommitAbort, sDmubVeto, sFeSeen;
/* a DMUB command was refused under GATE_COMMIT: DC's inbox pointer is ahead of the hardware's */
static bool sDmubStale;
static uint32 sFePre, sDmubSent, sDmubRefused, sDmubVbios, sSmu91;
static uint32 sLitClk;	/* the adopted mode's pixel clock, kHz (trace_commit_begin) */
static uint32 sPlaneFrom = ~0u;	/* write seq at DCN_STAGE_PLANE; ~0: not reached */
static uint32 sSeq;	/* writes attempted since load (the trace ring index) */
static struct gm_scope sGm;	/* GATE_MODESET's head (trace_modeset_begin) */
static bool sGmActive;		/* a modeset stage: its DMUB commands follow sGm, dry ones too */

static const char* denied(uint32 dword);
/* P2c GATE_CURSOR: the call (gate_cursor.c), its abort, a quiet (position) call, a DMUB refusal */
static struct gc_call sGc = { .max = RDCN_CURSOR_MAX };
static bool sGcAbort, sGcQuiet, sGcDmub;
static bool sGcRefuse;	/* fail_at cursor-refuse: refuse the first write after DC's lock */
/* P2c.1 cursor-plan (GATE_PLAN): the class's dropped writes read back to DC as written, so its
 * read-modify-writes carry what the hardware would hold; its DMUB commands counted */
static struct { uint32 dword, v; } sCp[16];
static uint32 sCpN, sCpDmub;
static bool sCpOn;
static struct gc_call sCpGc = { .max = RDCN_CURSOR_MAX };	/* the plans' replay, addr kept */

static uint32
cp_read(struct host* h, uint32 dword)
{
	for (uint32 i = 0; sCpOn && h->gate == GATE_PLAN && i < sCpN; i++)
		if (sCp[i].dword == dword)
			return sCp[i].v;
	return h->mmio[dword];
}

/* OTG0 V_TOTAL_MIN/MAX/CONTROL at the no-DRR values P1d.1 read (all 0) */
static bool
drr_off(void)
{
	return gHost.mmio[0x13fc0 / 4] == 0 && gHost.mmio[0x13fc4 / 4] == 0
		&& gHost.mmio[0x13fcc / 4] == 0;
}

/*
 * old: the register's value before this write; pre: DIG1 FE before the stage;
 * plane: at or after DCN_STAGE_PLANE; param: the last C2PMSG_83 value
 */
static int
commit_class(uint32 dword, uint32 old, uint32 v, uint32 pre, bool plane, uint32 param)
{
	if (dword == C2PMSG_83 || dword == C2PMSG_91)	/* closed before the plane: 91 keeps "done" */
		return plane ? C_SMUOK : C_SMU;
	if (dword == C2PMSG_67)
		return plane && gm_smu_ok(v, param, sLitClk) ? C_SMUOK : C_SMU;
	if (dword >= DMCUB_FIRST && dword <= DMCUB_LAST)
		return dword == DMCUB_INBOX1_WPTR || (dword == DMCUB_GPINT_DATAIN1
			&& v == GPINT_NOTIFY_OTG0) ? C_DMUB : C_REFUSED;
	if (dword == TRIGA_MANUAL_TRIG)
		return drr_off() ? C_TRIGGER : C_REFUSED;
	if (CLASS(kTrigger, dword) != NULL)
		return C_TRIGGER;
	if (denied(dword) == NULL)
		return C_OPEN;
	if (v == old)
		return C_SAME;
	if (CLASS(kHardDeny, dword) != NULL)
		return C_HARD;
	if (dword == LIT_FE_CNTL)	/* only STEREOSYNC_GATE_EN may differ (P1d.2: it stays 1) */
		return ((v ^ pre) & ~STEREOSYNC_GATE_EN) == 0 ? C_FE : C_REFUSED;
	for (size_t i = 0; i < sizeof(kCommitBudget) / sizeof(kCommitBudget[0]); i++)
		if (dword == kCommitBudget[i] / 4)
			return C_BUDGET;
	if (!plane)
		return C_REFUSED;
	if (dword == HUBP0_DCHUBP_CNTL && ((v ^ old) & HUBP_BLANK_VTG) != 0)
		return C_REFUSED;
	if (dword == HUBPREQ0_ADDRESS && (v < (8u << 20) || v >= (64u << 20)))
		return C_REFUSED;	/* fb_mc_base's low dword is 0: VRAM [8, 64) MiB (scanout.c) */
	for (size_t i = 0; i < sizeof(kPlaneBudget) / sizeof(kPlaneBudget[0]); i++)
		if (dword == kPlaneBudget[i] / 4)
			return C_PLANE;
	return C_REFUSED;	/* same-value-only or not in a budget */
}

void
trace_lit(uint32 dig)
{
	sLitDig = dig;
}

void
trace_commit_begin(uint32 clock_khz)
{
	sCommitAbort = sFeSeen = false;
	sDmubVeto = sDmubStale;	/* never publish after a refusal: the stale commands would run */
	sDmubSent = sDmubRefused = sDmubVbios = 0;
	sPlaneFrom = ~0u;
	sLitClk = clock_khz;
	sGmActive = false;
}

void
trace_modeset_begin(const struct gm_scope* s)
{
	trace_commit_begin(s->other_khz);
	sGm = *s;
	sGmActive = true;
}

bool
trace_modeset_clean(void)
{
	return !sCommitAbort && sDmubRefused == 0;
}

uint32
trace_dmub_refused(void)
{
	return sDmubRefused;
}

uint32
trace_dmub_vbios(void)
{
	return sDmubVbios;
}

void
trace_commit_plane(void)
{
	sPlaneFrom = sSeq;
}

void
trace_commit_abort(const char* why)
{
	if (!sCommitAbort)
		report("COMMIT ABORT: %s; every later write refused\n", why);
	sCommitAbort = true;
}

/*
 * The DMUB commands P1d.1 saw at commit, exact: DMUB_CMD__VBIOS (128)
 * DIGX_ENCODER_CONTROL (0), 12 bytes: the lit DIG, action STREAM_SETUP (0x0f),
 * mode DVI (2), 4 lanes, the adopted pixel clock in 10 kHz (V: 04020f01
 * 0000379e for DIG1 at 142 380 kHz, 04020f00 00003a02 for DIG0 at 148 500).
 * The engine is DC's stream encoder, the link encoder's preferred engine: the
 * DIG of its transmitter (dcn10_link_encoder_construct), i.e. the DIG BE that
 * adopt_boot found and matched to link_enc_hw_inst. From the plane add on also
 * DMUB_CMD__CLK_MGR (73) NOTIFY_CLOCKS (0), sent by every update_clocks
 * (dcn314_clk_mgr.c): it only tells the DMCUB the clocks DC just set through
 * the SMU, so type/sub_type are exact and dispclk/dppclk/dcfclk/deep sleep
 * (kHz, struct dmub_clocks) must be in the SMU allowlist ranges; payload_bytes
 * (0 in the plan) and the dpm0/bypass fields are not checked. Once one is
 * refused under GATE_COMMIT the inbox stays closed until reboot: DC's write
 * pointer is then past the hardware's, and the next publish would make the
 * DMCUB run the refused commands first (plan P2b 1.2).
 */
static bool
dmub_ok(const uint32* c, uint32 dig, uint32 clk, bool plane)
{
	return gm_stream_setup_ok(c, dig, clk) || (plane && gm_notify_ok(c, clk));
}

void
host_dmub_cmd(void* hp, const uint32* c)
{
	struct host* h = hp;
	if (h->gate == GATE_CURSOR) {	/* none expected (plan 1.2): every one refused, inbox closed */
		sDmubVeto = sDmubStale = sGcAbort = sGcDmub = true;
		report("dmub gate: cmd type %u sub_type %u under GATE_CURSOR -> REFUSED (inbox closed"
			" until reboot)\n", c[0] & 0xff, (c[0] >> 8) & 0xff);
		return;
	}
	if (sCpOn && h->gate == GATE_PLAN) {	/* none expected: counted, the inbox closed (dropped) */
		sCpDmub++;
		sDmubVeto = sDmubStale = true;
		report("dmub gate: cmd type %u sub_type %u in a cursor-plan -> REFUSED (inbox closed until"
			" reboot)\n", c[0] & 0xff, (c[0] >> 8) & 0xff);
		return;
	}
	bool gm = sGmActive && (h->gate == GATE_MODESET || h->gate == GATE_PLAN);
	if (h->gate != GATE_COMMIT && h->gate != GATE_PLAN && h->gate != GATE_MODESET)
		return;
	/* after an abort the publish (DMCUB_INBOX1_WPTR) is refused: the command is stale too */
	bool ok = !sDmubVeto && !sCommitAbort
		&& (gm ? gm_dmub_ok(&sGm, c) : dmub_ok(c, sLitDig, sLitClk, sSeq >= sPlaneFrom));
	sDmubVeto |= !ok;
	sDmubStale |= !ok && h->gate != GATE_PLAN;
	*(ok ? &sDmubSent : &sDmubRefused) += 1;
	sDmubVbios += (c[0] & 0xff) == 128;
	if (!ok && h->gate == GATE_MODESET)
		trace_commit_abort("DMUB command refused");
	report("dmub gate%s: cmd type %u sub_type %u %08x %08x %08x -> %s\n",
		h->gate != GATE_PLAN ? "" : gm ? " (as GATE_MODESET)" : " (as GATE_COMMIT)", c[0] & 0xff,
		(c[0] >> 8) & 0xff, c[1],
		c[2], c[3], ok ? "allowed" : sDmubStale ? "REFUSED (inbox closed until reboot)"
			: "REFUSED (inbox closed for the rest of the stage)");
}

/*
 * selftest (no GPU access): the STREAM_SETUP and NOTIFY_CLOCKS words of three
 * adoptions (P1d.1: DIG1 142 380 kHz, the old Kiwi; twosink log boot 1 DIG1 and
 * boot 2 DIG0 at 148 500; deep sleep words from plan P2b 1.2 and DML), each
 * STREAM_SETUP accepted only for its own adoption, and the lit-relative ranges.
 */
void
trace_selftest(void)
{
	static const struct { uint32 dig, clk, setup[4], notify[5]; } k[] = {
		{ 1, 142380, { 12u << 24 | 128, 0x04020f01, 0x0000379e, 0 },
			{ 73, 0x0002382e, 0x00022fb3, 0x00030d40, 0x000027f9 } },
		{ 1, 148500, { 12u << 24 | 128, 0x04020f01, 0x00003a02, 0 },
			{ 73, 0x0002533c, 0x000247a3, 0x00030d40, 0x000029b1 } },
		{ 0, 148500, { 12u << 24 | 128, 0x04020f00, 0x00003a02, 0 },
			{ 73, 0x0002533c, 0x000247a3, 0x00030d40, 0x000029b1 } },
	};
	enum { N = sizeof(k) / sizeof(k[0]) };
	uint32 n = 0, bad = 0;
	for (uint32 a = 0; a < N; a++)
		for (uint32 w = 0; w < N; w++, n += 3) {
			bool own = k[a].dig == k[w].dig && k[a].clk == k[w].clk;
			bad += dmub_ok(k[w].setup, k[a].dig, k[a].clk, false) != own;
			/* lower bounds: a faster mode's clocks pass, a slower one's do not */
			bad += dmub_ok(k[w].notify, k[a].dig, k[a].clk, true) != (k[w].clk >= k[a].clk);
			bad += dmub_ok(k[w].notify, k[a].dig, k[a].clk, false);	/* before the plane add */
		}
	uint32 lit = sLitDig;
	sLitDig = 0;
	bool rel = denied(0x1552c / 4) && denied(0x14f50 / 4) && denied(0x174b4 / 4)
		&& denied(0x0d448 / 4) && !denied(0x1592c / 4) && !denied(0x14f70 / 4)
		&& !denied(0x174bc / 4) && !denied(0x17b00 / 4);
	sLitDig = 1;
	rel = rel && denied(0x1592c / 4) && denied(0x15a98 / 4) && denied(0x17b00 / 4)
		&& denied(0x17be4 / 4) && denied(0x0d44c / 4) && denied(0x14f14 / 4)
		&& denied(0x14f80 / 4) && !denied(0x1552c / 4) && !denied(0x0d448 / 4);
	sLitDig = lit;
	report("selftest: DMUB allowlist from the adoption (3 adoptions x 3 recorded command sets"
		" x 3 checks): %u cases, wrong %u; lit-relative ranges DIG0/DIG1 %s: %s\n", n, bad,
		rel ? "ok" : "WRONG", bad == 0 && rel ? "PASS" : "FAIL");
}

/* P1c.3 GATE_DDC: rdcn_ddc_allowed (gate_modeset.h, shared with the host replay of P3.2b) */

/* P3.2a hpd force: bit n of on/off forces HPD instance n's sense as DC reads it */
static uint32 sHpdOn, sHpdOff;

void
trace_hpd_force(uint32 inst, int how)
{
	sHpdOn = (sHpdOn & ~(1u << inst)) | (how > 0 ? 1u << inst : 0);
	sHpdOff = (sHpdOff & ~(1u << inst)) | (how == 0 ? 1u << inst : 0);
}


static const char*
denied(uint32 dword)
{
	return CLASS(kDeny, dword);
}

uint32
trace_deny_hits(void)
{
	return sDenyHits;
}

/*
 * Indexed data ports whose read is a codec access (AZF0ENDPOINTn and
 * AZF0INPUTENDPOINTn _ENDPOINT_DATA, n = 0..7): no pre-read for the trace.
 */
static bool
read_sensitive(uint32 dword)
{
	uint32 b = dword * 4;
	return (b >= 0x0e11c && b <= 0x0e1c4 && (b - 0x0e11c) % 0x18 == 0)
		|| (b >= 0x0e3ec && b <= 0x0e45c && (b - 0x0e3ec) % 0x10 == 0);
}

#define TRACE_ENTRIES	65536	/* 1.5 MiB, allocated at the first gated stage */
struct trace_entry {
	uint32 seq, dword, value, old;	/* old: the register read just before the write */
	uint8 refused, gate, noread;
	const char* who;
};
static struct trace_entry* sTrace;
static spinlock sTraceLock = B_SPINLOCK_INITIALIZER;
static uint32 sSmuParam;

static bool
in_bar(struct host* h, uint32 dword, const char* who)
{
	if ((uint64)dword * 4 + 4 <= h->mmio_size)
		return true;
	if (h->oob++ < 16)
		report("reg: %s dword 0x%x (byte 0x%llx) is outside BAR5 (0x%x); refused\n",
			who != NULL ? who : "read", dword, (unsigned long long)dword * 4,
			h->mmio_size);
	return false;
}

uint32
host_rd32(void* hp, uint32 dword)
{
	struct host* h = hp;
	if (h->mmio == NULL || !in_bar(h, dword, NULL))
		return 0xffffffff;
	return cp_read(h, dword);
}

/* DC's reads (dcn_host_ops.rd32) and the HPD poller's: hpd force overrides only the sense bits */
uint32
host_dc_rd32(void* hp, uint32 dword)
{
	return rdcn_hpd_override(dword, host_rd32(hp, dword), sHpdOn, sHpdOff);
}

static bool
smu_allowed(uint32 msg)
{
	for (size_t i = 0; i < sizeof(kSmuAllowed) / sizeof(kSmuAllowed[0]); i++)
		if (kSmuAllowed[i] == msg)
			return true;
	return false;
}

static bool
allowed(struct host* h, uint32 dword, uint32 v)
{
	switch (h->gate) {
		case GATE_DMUB:
			return (dword >= DMCUB_FIRST && dword <= DMCUB_LAST)
				|| dword == MMHUBBUB_SOFT_RESET || dword == MP0_C2PMSG(64)
				|| dword == MP0_C2PMSG(67) || dword == MP0_C2PMSG(69)
				|| dword == MP0_C2PMSG(70) || dword == MP0_C2PMSG(71);
		case GATE_PSP_FW:	/* 3D S2: the ring is up; a submission writes the wptr only */
			return dword == MP0_C2PMSG(67);
		case GATE_SMU_GFX:	/* 3D S3, exact values: no other message (AllowGfxOff ...) */
			return (dword == PCIE_INDEX2 && v == SMN_MP1_FW_FLAGS)
				|| (dword == C2PMSG_66 && v == PPSMC_ENABLE_GFX_IMU)
				|| (dword == C2PMSG_82 && v == 1) || (dword == C2PMSG_90 && v == 0);
		case GATE_GC_HUB:
		case GATE_GC:
		case GATE_GC_RING:
		case GATE_SDMA:	/* 3D S5-S8: the stage's exact register list, any value */
		case GATE_IH:	/* 3.2: IH ring 0, and NBIO ih_control through the SMN index pair */
			return gfx_gate_allows(h->gate - GATE_GC_HUB + GFX_GATE_HUB, dword * 4)
				|| (h->gate == GATE_IH
					&& gfx_ih_nbio_allows(dword * 4, v, h->mmio[PCIE_INDEX2]));
		case GATE_VRAM_IDX:	/* amdgpu_device_mm_access: mmMM_INDEX 0, mmMM_INDEX_HI 6 (MM_DATA only read) */
			return dword == 0 || dword == 6;
		case GATE_SMU:
			if (dword == C2PMSG_67)
				return smu_allowed(v);
			for (size_t i = 0; i < sizeof(kCreateAllowed) / sizeof(kCreateAllowed[0]); i++)
				if (dword == kCreateAllowed[i] / 4)
					return true;
			return dword == C2PMSG_83 || dword == C2PMSG_91;
		case GATE_DRY:
			/* create's 10 audio/HPD registers only; the SMU mailbox stays closed so
			 * C2PMSG_91 keeps its "done" value (no 2 s waits, no busy mailbox left
			 * for the next boot's GOP) */
			for (size_t i = 0; i < sizeof(kCreateAllowed) / sizeof(kCreateAllowed[0]); i++)
				if (dword == kCreateAllowed[i] / 4)
					return true;
			return false;
		case GATE_DDC:
			if (rdcn_ddc_allowed(dword, v))
				return true;
			if (dword == 0x14e78 / 4)
				return false;
			if (denied(dword) != NULL) {
				sDenyHits++;
				report("DENY LIST HIT: [0x%05x] <- 0x%08x (%s); refused\n", dword * 4, v,
					denied(dword));
			}
			return false;	/* host_wr32 reports the refusal */
		case GATE_PLAN:
			return false;	/* P1d.1: every write dropped and recorded (host_wr32) */
		case GATE_COMMIT:
		{
			if (sCommitAbort)
				return false;
			uint32 old = denied(dword) != NULL ? h->mmio[dword] : 0;
			if (dword == LIT_FE_CNTL && !sFeSeen) {
				sFeSeen = true;
				sFePre = old;
			}
			bool plane = sSeq >= sPlaneFrom;
			int c = commit_class(dword, old, v, sFePre, plane, sSmuParam);
			if (dword == DMCUB_INBOX1_WPTR && sDmubVeto)
				c = C_REFUSED;
			if (c == C_HARD)
				sDenyHits++;
			if (dword == C2PMSG_91 && c == C_SMUOK)
				sSmu91 = h->mmio[dword];
			if (c >= C_SMU)
				report("commit: [0x%05x] 0x%08x -> 0x%08x %s\n", dword * 4, old, v,
					kClassName[c]);
			if (c == C_SMU && plane && dword == C2PMSG_67) {
				/* undo DC's clear of the response so it reads the last one, not 2 s of 0 */
				host_revert_wr32(C2PMSG_91, sSmu91);
				report("commit: SMU message 0x%02x param %u refused; C2PMSG_91 put back to"
					" 0x%08x\n", v, sSmuParam, sSmu91);
				trace_commit_abort("SMU message outside the plane allowlist");
			}
			if (c == C_HARD || (c == C_REFUSED && denied(dword) != NULL))
				trace_commit_abort("lit-path write refused");
			return c < C_SMU;
		}
		case GATE_MODESET:
		{
			if (sCommitAbort)
				return false;
			uint32 old = read_sensitive(dword) ? ~v : h->mmio[dword];	/* never "same" */
			int c = dword == DMCUB_INBOX1_WPTR && sDmubVeto ? GM_REFUSED
				: gm_reg_class(&sGm, dword, old, v, sSmuParam);
			if (dword == C2PMSG_91 && c == GM_SMU)
				sSmu91 = old;
			if (dword == C2PMSG_67 && v == 0x06 && c == GM_SMU)	/* SetDppclk: the DTO rule's refclk */
				sGm.dppclk_khz = sSmuParam * 1000;
			if (c != GM_REFUSED)
				return true;
			report("modeset: head %d [0x%05x] 0x%08x -> 0x%08x REFUSED (GATE_MODESET)\n", sGm.head,
				dword * 4, old, v);
			if (dword == C2PMSG_67) {	/* DC reads the last response, not 2 s of 0 */
				host_revert_wr32(C2PMSG_91, sSmu91);
				report("modeset: SMU message 0x%02x param %u refused; C2PMSG_91 put back to"
					" 0x%08x\n", v, sSmuParam, sSmu91);
			}
			trace_commit_abort("a write outside GATE_MODESET");
			return false;
		}
		case GATE_CURSOR:
			if (!RDCN_CURSOR_LIVE || sGcAbort)
				return false;
			if (gc_reg_class(&sGc, dword, v) == GC_OK) {
				if (!sGcRefuse || !sGc.locked || dword == GC_CURSOR_LOCK / 4)
					return true;
				sGcRefuse = false;
				report("cursor: fail_at cursor-refuse (driver settings): refusing %s\n",
					gc_reg_name(dword * 4));
			}
			sGcAbort = true;
			report("cursor: [0x%05x] <- 0x%08x REFUSED (GATE_CURSOR, write %u of the call)\n",
				dword * 4, v, sGc.writes);
			return false;
		case GATE_OPEN:
		{
			const char* what = denied(dword);
			if (what == NULL)
				return true;
			sDenyHits++;
			report("DENY LIST HIT: [0x%05x] <- 0x%08x (%s); refused\n", dword * 4, v, what);
			return false;
		}
		default:
			return false;
	}
}

static void
record(struct host* h, uint32 dword, uint32 v, uint32 old, bool ok, bool noread, const char* who)
{
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sTraceLock);
	if (sTrace != NULL) {
		struct trace_entry* e = &sTrace[sSeq % TRACE_ENTRIES];
		e->seq = sSeq;
		e->dword = dword;
		e->value = v;
		e->old = old;
		e->refused = !ok;
		e->gate = h->gate;
		e->noread = noread;
		e->who = who;
	}
	sSeq++;
	release_spinlock(&sTraceLock);
	restore_interrupts(cs);
}

/*
 * P1d.3 dead-man revert (plan 6.3) and the plane stage's C2PMSG_91 put-back:
 * no gate, recorded in the trace as written by "revert". Safe in a timer hook
 * (the trace ring exists by then; no allocation).
 */
void
host_revert_wr32(uint32 dword, uint32 v)
{
	if (gHost.mmio == NULL)
		return;
	record(&gHost, dword, v, gHost.mmio[dword], true, false, "revert");
	gHost.mmio[dword] = v;
}

/*
 * Run-time writes (D11; 3.2 IH halves, step 3 ring kicks): from a thread or the interrupt handler,
 * whatever gate the display code holds, never through gHost.gate. Not recorded in the trace ring
 * and not counted in writes_done: those entries would land inside the seq ranges the commit,
 * modeset and cursor reports classify, and gfx.c's w() reads writes_done to detect a refusal. The
 * callers count them. One spinlock, interrupts off, for every class: a read-modify-write here is
 * atomic against the IH top half on another CPU.
 */
static spinlock sRunLock = B_SPINLOCK_INITIALIZER;

bool
host_run_wr32(int cls, uint32 dword, uint32 mask, uint32 v)
{
	bool ok = cls == RUN_IH ? gfx_ih_runtime_allows(dword * 4) : cls == RUN_GFX ? gfx_run_allows(dword * 4)
		: cls == RUN_VM ? gfx_vm_runtime_allows(dword * 4) && mask == 1
		: cls == RUN_RESET ? gfx_reset_runtime_allows(dword * 4, v) && mask == ~0u
		: cls == RUN_SDMA_RESET && gfx_sdma_reset_runtime_allows(dword * 4, v) && mask == ~0u;
	if (gHost.mmio == NULL || !ok)
		return false;
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sRunLock);
	gHost.mmio[dword] = mask == ~0u ? v : (gHost.mmio[dword] & ~mask) | (v & mask);
	release_spinlock(&sRunLock);
	restore_interrupts(cs);
	return true;
}

bool
host_run_banked_rd32(uint32 vmid, const uint32* dwords, int n, uint32* out)
{
	uint32 sel = GRBM_GFX_CNTL / 4;
	if (gHost.mmio == NULL || vmid > 15 || !gfx_bank_runtime_allows(GRBM_GFX_CNTL, vmid << 4))
		return false;
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sRunLock);
	gHost.mmio[sel] = vmid << 4;
	for (int i = 0; i < n; i++)
		out[i] = gHost.mmio[dwords[i]];
	gHost.mmio[sel] = 0;	/* soc21_grbm_select(0, 0, 0, 0), as the bring-up left it */
	release_spinlock(&sRunLock);
	restore_interrupts(cs);
	return true;
}

bool
host_run_hqd(uint32 sel, struct host_bank_op* op, int n)
{
	uint32 bank = GRBM_GFX_CNTL / 4;
	if (gHost.mmio == NULL || !gfx_hqd_runtime_allows(sel, 0, 0, false))
		return false;
	for (int i = 0; i < n; i++)
		if (!gfx_hqd_runtime_allows(sel, op[i].dword * 4, op[i].v, op[i].wr))
			return false;
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sRunLock);
	gHost.mmio[bank] = sel;
	for (int i = 0; i < n; i++) {
		if (op[i].wr)
			gHost.mmio[op[i].dword] = op[i].v;
		else
			op[i].v = gHost.mmio[op[i].dword];
	}
	gHost.mmio[bank] = 0;
	release_spinlock(&sRunLock);
	restore_interrupts(cs);
	return true;
}

void
host_wr32(void* hp, uint32 dword, uint32 v, const char* who)
{
	struct host* h = hp;
	if (h->mmio == NULL || !in_bar(h, dword, who))
		return;
	bool ok = allowed(h, dword, v);
	if (sTrace == NULL && h->gate != GATE_CLOSED)
		sTrace = calloc(TRACE_ENTRIES, sizeof(*sTrace));
	bool noread = read_sensitive(dword);
	uint32 old = noread ? 0 : cp_read(h, dword);
	if (!ok || h->gate != GATE_CURSOR || !sGcQuiet)	/* positions: counted only (plan 2.3) */
		record(h, dword, v, old, ok, noread, who);
	if (sCpOn && h->gate == GATE_PLAN && gc_reg_name(dword * 4) != NULL) {
		uint32 i = 0;
		while (i < sCpN && sCp[i].dword != dword)
			i++;
		if (i < sizeof(sCp) / sizeof(sCp[0])) {	/* the class has 13 registers */
			sCp[i].dword = dword;
			sCp[i].v = v;
			sCpN += i == sCpN;
		}
	}
	if (dword == C2PMSG_83)
		sSmuParam = v;
	if (dword == C2PMSG_67 && h->gate != GATE_DMUB)
		report("smu: message 0x%02x param 0x%08x from %s: %s\n", v, sSmuParam,
			who != NULL ? who : "?", ok ? "sent" : "REFUSED (not on the allowlist / dry)");
	if (!ok) {
		if (h->writes_dropped++ < 32 && h->gate != GATE_OPEN)	/* GATE_OPEN reports its own */
			report("reg: gate %d refused %s: [0x%05x] <- 0x%08x\n", h->gate,
				who != NULL ? who : "?", dword * 4, v);
		return;
	}
	h->writes_done++;
	h->mmio[dword] = v;
}

void
trace_cursor_begin(uint64 mc_base, bool quiet, bool refuse)
{
	sGc.mc_base = mc_base;
	gc_begin(&sGc);
	sGcAbort = sGcDmub = false;
	sGcQuiet = quiet;
	sGcRefuse = refuse;
}

bool
trace_cursor_end(uint32* writes, bool* dmub)
{
	*writes = sGc.writes;
	*dmub = sGcDmub;
	/* a lock DC set and never cleared freezes the cursor registers: a failure too */
	if (!sGcAbort && !sGc.locked)
		return true;
	if (!sGcAbort)
		report("cursor: the call left CUR_VUPDATE_LOCK set; put back\n");
	/* safe failure (plan 2.3), past the gate: both enables cleared first, then the lock
	 * released, so the off lands at the same VUPDATE as the call's partial writes */
	host_revert_wr32(GC_CURSOR_CONTROL / 4, gHost.mmio[GC_CURSOR_CONTROL / 4] & ~1u);
	host_revert_wr32(GC_CNVC_CONTROL / 4, gHost.mmio[GC_CNVC_CONTROL / 4] & ~1u);
	if (sGc.locked)
		host_revert_wr32(GC_CURSOR_LOCK / 4, 0);
	sGc.locked = false;
	sGc.addr = 0;
	return false;
}

void
trace_cursor_forget(void)
{
	sGc.addr = 0;
}

void
trace_cursor_plan(bool on)
{
	sCpOn = on;
}

uint32
trace_cursor_plan_dmub(void)
{
	return sCpDmub;
}

uint32
trace_cursor_plan_report(uint32 from, uint32 to, const char* s, uint64 mc_base)
{
	uint32 refused = 0, smu = 0;
	if (sTrace == NULL || to - from > TRACE_ENTRIES)
		return to - from;	/* not kept: nothing to show, nothing passes */
	sCpGc.mc_base = mc_base;
	gc_begin(&sCpGc);
	for (uint32 q = from; q != to; q++) {
		const struct trace_entry* e = &sTrace[q % TRACE_ENTRIES];
		const char* name = gc_reg_name(e->dword * 4);
		bool ok = gc_reg_class(&sCpGc, e->dword, e->value) == GC_OK;
		refused += !ok;
		smu += e->dword == C2PMSG_67;
		report("%s: seq %u [0x%05x] %s 0x%08x -> 0x%08x %s\n", s, e->seq, e->dword * 4,
			name != NULL ? name : "(not in the class)", e->old, e->value, ok ? "ok" : "REFUSED");
	}
	report("%s as GATE_CURSOR: %u writes (budget %u), refused %u, SMU messages %u\n", s, to - from,
		GC_WRITE_BUDGET, refused, smu);
	return refused + smu;
}

uint32
trace_seq(void)
{
	return sSeq;
}

void
trace_free(void)
{
	free(sTrace);
	sTrace = NULL;
}

/*
 * The writes since `since`: totals; with list, every entry (the P1c.1a
 * parity list vs P1b); always the refused writes grouped by register.
 */
void
trace_report(uint32 since, bool list)
{
	uint32 end = sSeq, n = end - since, done = 0, refused = 0;
	if (sTrace == NULL) {
		report("trace: no gated writes recorded\n");
		return;
	}
	if (n > TRACE_ENTRIES) {
		report("trace: %u writes, only the last %u kept\n", n, TRACE_ENTRIES);
		since = end - TRACE_ENTRIES;
	}
	for (uint32 s = since; s != end; s++) {
		const struct trace_entry* e = &sTrace[s % TRACE_ENTRIES];
		if (e->refused)
			refused++;
		else
			done++;
		if (list)
			report("trace %5u %s [0x%05x] <- 0x%08x %s\n", e->seq,
				e->refused ? "REFUSED" : "written", e->dword * 4, e->value,
				e->who != NULL ? e->who : "?");
	}
	report("trace: %u register writes attempted, %u written, %u refused\n", done + refused,
		done, refused);
	/* refused writes grouped by register: count, old (first), last value, first caller */
	enum { MAX_REGS = 1024 };
	static struct { uint32 dword, count, old, last, changed; bool noread; const char* who; }
		regs[MAX_REGS];
	uint32 nregs = 0, more = 0;
	for (uint32 s = since; s != end; s++) {
		const struct trace_entry* e = &sTrace[s % TRACE_ENTRIES];
		if (!e->refused)
			continue;
		uint32 i = 0;
		while (i < nregs && regs[i].dword != e->dword)
			i++;
		if (i == nregs) {
			if (nregs == MAX_REGS) {
				more++;
				continue;
			}
			regs[nregs].dword = e->dword;
			regs[nregs].count = regs[nregs].changed = 0;
			regs[nregs].old = e->old;
			regs[nregs].noread = e->noread;
			regs[nregs].who = e->who;
			nregs++;
		}
		regs[i].count++;
		regs[i].last = e->value;
		regs[i].changed += e->noread || e->value != e->old;
	}
	/*
	 * One line per register: CHANGE if any write differed from the value
	 * read just before it (a dropped write leaves the register as it was, so
	 * under GATE_PLAN "old" is the live value), else same; and the P1d class.
	 */
	uint32 hard = 0, hardSame = 0, sameBad = 0, trig = 0;
	for (uint32 i = 0; i < nregs; i++) {
		const char* h = CLASS(kHardDeny, regs[i].dword);
		const char* o = CLASS(kSameOnly, regs[i].dword);
		const char* t = CLASS(kTrigger, regs[i].dword);
		if (h != NULL)
			*(regs[i].changed ? &hard : &hardSame) += 1;
		sameBad += o != NULL && regs[i].changed;
		trig += t != NULL;
		char old[11] = "-";
		if (!regs[i].noread)
			snprintf(old, sizeof(old), "0x%08x", regs[i].old);
		report("refused [0x%05x] x%u old %s last 0x%08x %s%s%s first by %s\n",
			regs[i].dword * 4, regs[i].count, old, regs[i].last,
			regs[i].changed ? "CHANGE" : "same", h != NULL ? " [HARD-DENY]"
				: o != NULL ? " [same-value-only]" : t != NULL ? " [trigger]" : "",
			regs[i].changed && o != NULL ? " VIOLATION" : "",
			regs[i].who != NULL ? regs[i].who : "?");
	}
	if (nregs != 0)
		report("refused: %u registers; hard-deny: %u would change, %u same-value;"
			" same-value-only violations %u; trigger registers written %u\n", nregs, hard,
			hardSame, sameBad, trig);
	if (more)
		report("refused: %u more writes to registers beyond the first %d\n", more,
			(int)MAX_REGS);
}

/*
 * Writes [from, to) through commit_class: under GATE_COMMIT what happened,
 * under GATE_PLAN what would have (a dropped write leaves the register as it
 * was, so "old" is the value the stage's earlier writes would have left).
 * One line per write that is not "open", then the totals.
 */
bool
trace_commit_report(uint32 from, uint32 to, const char* s)
{
	enum { MAX_REGS = 512 };
	static struct { uint32 dword, sim, pre; } r[MAX_REGS];
	uint32 nr = 0, n[C_COUNT] = { 0 }, hardSame = 0, dropped = 0, fePre = 0, feEnd = 0;
	uint32 param = 0;
	bool fe = false;
	if (sTrace == NULL)
		return true;
	if (to - from > TRACE_ENTRIES)
		from = to - TRACE_ENTRIES;
	for (uint32 q = from; q != to; q++) {
		const struct trace_entry* e = &sTrace[q % TRACE_ENTRIES];
		bool plan = e->gate == GATE_PLAN;
		uint32 i = 0;
		while (i < nr && r[i].dword != e->dword)
			i++;
		if (i == nr && nr < MAX_REGS) {
			r[nr].dword = e->dword;
			r[nr].sim = r[nr].pre = e->old;
			nr++;
		}
		uint32 old = i < nr && plan ? r[i].sim : e->old;
		int c = commit_class(e->dword, old, e->value, i < nr ? r[i].pre : e->old,
			e->seq >= sPlaneFrom, param);
		if (e->dword == C2PMSG_83)
			param = e->value;
		bool drop = !plan && e->refused && c < C_SMU;	/* after an abort or a DMUB refusal */
		n[c]++;
		dropped += drop;
		hardSame += c == C_SAME && CLASS(kHardDeny, e->dword) != NULL;
		if (i < nr && plan)
			r[i].sim = e->value;
		if (e->dword == LIT_FE_CNTL) {
			fe = true;
			fePre = i < nr ? r[i].pre : e->old;
			feEnd = plan ? e->value : gHost.mmio[LIT_FE_CNTL];
		}
		if (c != C_OPEN)
			report("%s: seq %u [0x%05x] 0x%08x -> 0x%08x %s%s\n", s, e->seq, e->dword * 4, old,
				e->value, kClassName[c], drop ? " (dropped: commit aborted / DMUB inbox closed)"
					: "");
	}
	report("%s as GATE_COMMIT: %u writes: open %u, same value %u (hard-deny registers %u), trigger"
		" %u, DIG%u FE stereosync %u, plan budget %u, plane budget %u, DMUB publish/GPINT %u, SMU"
		" plane allowlist %u\n", s, to - from, n[C_OPEN], n[C_SAME], hardSame, n[C_TRIGGER],
		sLitDig, n[C_FE], n[C_BUDGET], n[C_PLANE], n[C_DMUB], n[C_SMUOK]);
	report("%s as GATE_COMMIT: refused: SMU %u, lit path/DMCUB %u, HARD-DENY %u; dropped after"
		" abort/DMUB refusal %u\n", s, n[C_SMU], n[C_REFUSED], n[C_HARD], dropped);
	if (fe)	/* P1d.2 left STEREOSYNC_GATE_EN at 1: reported, not a failure */
		report("%s: DIG%u_DIG_FE_CNTL before 0x%08x, at the end 0x%08x (only bit 8 may differ;"
			" end value not checked)\n", s, sLitDig, fePre, feEnd);
	report("%s: DMUB commands since the stage began: allowed %u, refused %u\n", s, sDmubSent,
		sDmubRefused);
	return n[C_REFUSED] == 0 && n[C_HARD] == 0 && n[C_SMU] == 0 && !sCommitAbort;
}

/*
 * A dry plan's writes [from, to) through GATE_MODESET for sGm (as the host
 * replay of tests/fixtures/p2b3-head*-plan.txt): one line per write that is not
 * open or same value, then the totals.
 */
bool
trace_modeset_report(uint32 from, uint32 to, const char* s)
{
	static struct gm_replay r;
	memset(&r, 0, sizeof(r));
	if (sTrace == NULL)
		return true;
	if (to - from > TRACE_ENTRIES)
		from = to - TRACE_ENTRIES;
	for (uint32 q = from; q != to; q++) {
		const struct trace_entry* e = &sTrace[q % TRACE_ENTRIES];
		uint32 old = e->noread ? ~e->value : e->old;
		int c = gm_replay_write(&r, &sGm, e->dword, e->value, old);
		if (c > GM_SAME)
			report("%s: seq %u [0x%05x] -> 0x%08x %s\n", s, e->seq, e->dword * 4, e->value,
				gm_class_name[c]);
	}
	report("%s as GATE_MODESET (head %d, link %u, %u kHz; other head %u kHz): %u writes, %u"
		" registers: open %u, same %u, trigger %u, lit budget %u, shared %u, SMU %u, DMUB %u,"
		" REFUSED %u; DMUB commands allowed %u, refused %u\n", s, sGm.head, sGm.link[sGm.head],
		sGm.khz, sGm.other_khz, to - from, r.n, r.count[GM_OPEN], r.count[GM_SAME],
		r.count[GM_TRIGGER], r.count[GM_BUDGET], r.count[GM_SHARED], r.count[GM_SMU],
		r.count[GM_DMUB], r.count[GM_REFUSED], sDmubSent, sDmubRefused);
	return r.count[GM_REFUSED] == 0 && sDmubRefused == 0;
}

/* P3.2a plan-detect: a dry detect's writes [from, to) classified as GATE_DDC would; the count outside */
uint32
trace_ddc_report(uint32 from, uint32 to, const char* s)
{
	uint32 out = 0;
	if (sTrace == NULL)
		return 0;
	if (to - from > TRACE_ENTRIES)
		from = to - TRACE_ENTRIES;
	for (uint32 q = from; q != to; q++) {
		const struct trace_entry* e = &sTrace[q % TRACE_ENTRIES];
		if (rdcn_ddc_allowed(e->dword, e->value))
			continue;
		out++;
		report("%s: seq %u [0x%05x] 0x%08x -> 0x%08x (%s) OUTSIDE GATE_DDC%s\n", s, e->seq,
			e->dword * 4, e->old, e->value, e->who != NULL ? e->who : "?",
			denied(e->dword) != NULL ? ", deny list" : "");
	}
	report("%s as GATE_DDC: %u writes, %u outside kDdcAllowed (DMUB and SMU mailboxes included)\n",
		s, to - from, out);
	return out;
}

/*
 * /dev/misc/radeon_dcn_trace: every kept write, one fixed-width line each
 * (so pos maps to an entry): seq, gate, W(ritten)/R(efused), byte offset,
 * new value, old value (read just before; "-" for a read-sensitive port), caller.
 */
#define TRACE_LINE	96
size_t
trace_read(off_t pos, void* buf, size_t len)
{
	uint32 end = sSeq, first = end > TRACE_ENTRIES ? end - TRACE_ENTRIES : 0;
	size_t done = 0;
	if (sTrace == NULL || pos < 0)
		return 0;
	for (uint64 i = first + pos / TRACE_LINE; i < end && done < len; i++) {
		struct trace_entry e = sTrace[i % TRACE_ENTRIES];
		char line[TRACE_LINE + 1];
		char old[11] = "-";
		if (!e.noread)
			snprintf(old, sizeof(old), "0x%08x", e.old);
		int n = snprintf(line, sizeof(line), "%7u g%u %c 0x%05x new 0x%08x old %-10s %s",
			e.seq, e.gate, e.refused ? 'R' : 'W', e.dword * 4, e.value, old,
			e.who != NULL ? e.who : "?");
		if (n < 0 || n > TRACE_LINE - 1)
			n = TRACE_LINE - 1;
		memset(line + n, ' ', TRACE_LINE - 1 - n);
		line[TRACE_LINE - 1] = '\n';
		size_t off = done == 0 ? pos % TRACE_LINE : 0;
		size_t m = TRACE_LINE - off < len - done ? TRACE_LINE - off : len - done;
		if (user_memcpy((uint8*)buf + done, line + off, m) != B_OK)
			return done;
		done += m;
	}
	return done;
}
