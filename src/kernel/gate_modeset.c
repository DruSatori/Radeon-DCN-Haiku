/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * GATE_MODESET (docs/AMDGPU-P2B-PLAN.md 2.5), frozen from the P2b.3 dry plans
 * (tests/fixtures/p2b3-head1-plan.txt: 1280x720@60 on head 1, 285 registers;
 * p2b3-head0-plan.txt: native on head 0, 192). A write is classified by where
 * it lands:
 *   the scope head's own pipe or link instance     open
 *   the other head's (the lit head while it scans)  same value, the OTG lock
 *     triggers, or its DLG/TTU/DET/global-sync budget (DC re-budgets a live
 *     pipe when a second one joins: P2b.3 head 1, seq 900-948), or its DPP DTO
 *     (P3.3c: a head-0 mode under head 1's dppclk, tests/fixtures/p33c-*.txt)
 *   any other instance, HPD (reads only)           same value only
 *   frontend (head 0 at DC's committed timing): its own link and OTG timing
 *     same value only; reprogram (head 0, a new timing): open as any own instance;
 *     poweroff (P3.1b, head 0 DPMS off): as any stream-off; with head 1 lit DC re-budgets
 *     it (OTG1 lock, VSTARTUP, DET1, HUBP1 DLG/TTU: tests/fixtures/p3-dpms-head0-off-lit-plan.txt)
 *   the shared registers both plans wrote          allowed (DPPCLK_DTO_CTRL:
 *     the other head's bits pinned)
 *   SMU mailbox, DMCUB inbox/GPINT                 the allowlists below
 *   anything else                                  REFUSED: the stage aborts
 * Byte offsets from dcn_3_1_4_offset.h (seg1 0xc0, seg2 0x34c0, seg3 0x9000);
 * BIOS_SCRATCH_6 is NBIO seg1 0x14 (dcn314_resource.c).
 */
#include "gate_modeset.h"

#define C2PMSG_67	(0x58a0c / 4)
#define C2PMSG_83	(0x58a4c / 4)
#define C2PMSG_91	(0x58a6c / 4)
#define DMCUB_FIRST	(0x0d938 / 4)
#define DMCUB_LAST	(0x0db00 / 4)
#define DMCUB_INBOX1_WPTR	(0x0da58 / 4)
#define DMCUB_GPINT_DATAIN1	(0x0dae0 / 4)
/* status 1, DMUB_GPINT__IDLE_OPT_NOTIFY_STREAM_MASK (8); bits 15:0 the OTGs that scan after */
#define GPINT_NOTIFY	0x10080000u
#define DENTIST_DISPCLK_CNTL	0x00490	/* DIO FIFO resync trigger (P2a 8b: no blink) */
#define DPPCLK_DTO_CTRL		0x005d8	/* DPPCLKn_DTO_ENABLE / _DB_EN at bits 4n, 4n + 1 */
#define HUBP_BLANK_VTG		0xf1u	/* DCHUBP_CNTL HUBP_BLANK_EN, HUBP_VTG_SEL */

const char* const gm_class_name[GM_COUNT] = { "open (the head's own)", "same value", "trigger",
	"lit budget (DLG/TTU/DET/global sync)", "shared (recorded)", "SMU allowlist",
	"DMUB publish/GPINT", "REFUSED" };

enum { K_PIPE, K_LINK, K_HPD };
/* instance 0's span, stride, instances; the pipe blocks are indexed by pipe = head */
static const struct { uint32 first, last, stride, count, kind; } kInst[] = {
	{ 0x00400, 0x00400, 0x4, 4, K_LINK },	/* PHYPLLx_PIXCLK_RESYNC_CNTL (PLL = link, as DC chose) */
	{ 0x00500, 0x0050c, 0x10, 4, K_PIPE },	/* OTGn_PIXEL_RATE_CNTL, DP_DTOn, OTGn_PHYPLL_PIXEL_RATE */
	{ 0x00564, 0x00564, 0x4, 4, K_PIPE },	/* DPPCLKn_DTO_PARAM */
	{ 0x0d448, 0x0d448, 0x4, 5, K_LINK },	/* PHYxSYMCLK_CLOCK_CNTL */
	{ 0x0e5ec, 0x0e5ec, 0x4, 4, K_PIPE },	/* DCHUBBUB_DETn_CTRL */
	{ 0x0e7b4, 0x0e7b4, 0x4, 4, K_PIPE },	/* VTGn_CONTROL */
	{ 0x0ea94, 0x0ed20, 0x370, 4, K_PIPE },	/* HUBPn, HUBPREQn, HUBPRETn, CURSOR0_n */
	{ 0x10614, 0x10b68, 0x5ac, 4, K_PIPE },	/* DPP_TOPn, CNVC_CFGn, CNVC_CURn, DSCLn, CMn */
	{ 0x133f0, 0x13530, 0x168, 4, K_PIPE },	/* FMTn, DPGn, OPPBUFn, OPP_PIPEn */
	{ 0x13e28, 0x13e44, 0x40, 4, K_PIPE },	/* ODMn */
	{ 0x13fa8, 0x14184, 0x200, 4, K_PIPE },	/* OTGn */
	{ 0x14f10, 0x14f10, 0x4, 5, K_LINK },	/* DIO_LINKx_CNTL */
	{ 0x14f50, 0x14f60, 0x20, 5, K_HPD },	/* HPDn */
	{ 0x154a0, 0x15698, 0x400, 5, K_LINK },	/* VPGn, AFMTn, DMEn, DIGn (FE and BE) */
	{ 0x174b4, 0x174b8, 0x8, 3, K_LINK },	/* UNIPHYx_LINK_CNTL, _CHANNEL_XBAR_CNTL (A-C) */
	/* shortcut: DCIO_UNIPHY0 is UNIPHY1's range minus the stride (not in the header, trace.c) */
	{ 0x177a0, 0x17884, 0x360, 5, K_LINK },	/* DCIO_UNIPHYn */
	{ 0x24000, 0x24034, 0x80, 4, K_PIPE },	/* MPCCn */
	{ 0x24400, 0x2455c, 0x200, 4, K_PIPE },	/* MPCC_OGAMn */
	{ 0x25600, 0x2560c, 0x10, 4, K_PIPE },	/* MPC_OUTn_MUX, _DENORM */
	{ 0x25684, 0x256b4, 0x34, 4, K_PIPE },	/* MPC_OUTn_CSC */
};
/* written by the dry plans outside any instance */
static const struct { uint32 first, last; } kShared[] = {
	{ 0x00148, 0x00148 },	/* BIF_BX2_BIOS_SCRATCH_6 (DC's critical-state flag) */
	{ DPPCLK_DTO_CTRL, DPPCLK_DTO_CTRL },
	{ 0x0d554, 0x0d554 },	/* DC_IP_REQUEST_CNTL */
	{ 0x0e5e8, 0x0e5e8 },	/* DCHUBBUB_COMPBUF_CTRL */
	{ 0x0e6f0, 0x0e780 },	/* DCHUBBUB_ARB_DRAM_STATE_CNTL, watermark sets A-D */
	{ 0x174a0, 0x174a0 },	/* DC_GENERICA */
	{ 0x17620, 0x17628 },	/* DC_GPIO_GENERIC_MASK/_A/_EN (dc_set_generic_gpio_for_stereo) */
	{ 0x25680, 0x25680 },	/* MPC_OUT_CSC_COEF_FORMAT */
};

/* the other head's registers DC re-programs for the new budget (instance 0 bytes) */
static bool
budget(uint32 b0, uint32 old, uint32 v)
{
	if (b0 == 0x0eacc)	/* HUBP0_DCHUBP_CNTL: UNBOUNDED_REQ_MODE changed in P2b.3 */
		return ((v ^ old) & HUBP_BLANK_VTG) == 0;
	return (b0 >= 0x0eba4 && b0 <= 0x0ebd0)	/* HUBPREQ0 EXPANSION_MODE .. DMDATA_VM_CNTL (TTU) */
		|| (b0 >= 0x0ec10 && b0 <= 0x0ec74)	/* HUBPREQ0 BLANK_OFFSET_0 .. REF_FREQ (DLG) */
		|| (b0 >= 0x14118 && b0 <= 0x14120)	/* OTG0 VSTARTUP/VUPDATE/VREADY_PARAM */
		|| b0 == 0x0e5ec;	/* DCHUBBUB_DET0_CTRL */
}

int
gm_reg_class(const struct gm_scope* s, uint32 dword, uint32 old, uint32 v, uint32 smu_param)
{
	uint32 b = dword * 4;
	int other = !s->head;
	if (dword == C2PMSG_83 || dword == C2PMSG_91)
		return GM_SMU;
	if (dword == C2PMSG_67)
		return gm_smu_ok(v, smu_param, s->other_khz) ? GM_SMU : GM_REFUSED;
	if (dword == DMCUB_GPINT_DATAIN1)
		return v == (GPINT_NOTIFY | (s->khz ? 1u << s->head : 0)
			| (s->other_khz ? 1u << other : 0)) ? GM_DMUB : GM_REFUSED;
	if (dword >= DMCUB_FIRST && dword <= DMCUB_LAST)
		return dword == DMCUB_INBOX1_WPTR ? GM_DMUB : GM_REFUSED;
	if (b == DENTIST_DISPCLK_CNTL)
		return GM_TRIGGER;
	for (uint32 k = 0; k < sizeof(kInst) / sizeof(kInst[0]); k++) {
		if (b < kInst[k].first || b > kInst[k].last + (kInst[k].count - 1) * kInst[k].stride)
			continue;
		uint32 i = (b - kInst[k].first) / kInst[k].stride, b0 = b - i * kInst[k].stride;
		if (b0 > kInst[k].last)
			continue;	/* between two instances */
		int owner = kInst[k].kind == K_PIPE ? (int)i : i == s->link[0] ? 0 : i == s->link[1] ? 1 : -1;
		/* frontend: DIG/PHY/PLL/DIO_LINK, OTG H/V timing and OTG_CONTROL (not 0x13fe8, the trigger) */
		bool fixed = s->frontend && (kInst[k].kind == K_LINK || (b0 >= 0x13fa8 && b0 <= 0x13fe4)
			|| b0 == 0x14004);
		if (owner == s->head && kInst[k].kind != K_HPD && !fixed)
			return GM_OPEN;
		/* MPC_OUTn_CSC_MODE bits 8:7 read the current mode */
		if (((v ^ old) & (b0 == 0x25684 ? 3u : ~0u)) == 0)
			return GM_SAME;
		if (owner != other || kInst[k].kind == K_HPD || s->other_khz == 0)
			return GM_REFUSED;
		if (b0 == 0x14128 || b0 == 0x14068 || b0 == 0x1406c)	/* OTG lock, DOUBLE_BUFFER */
			return GM_TRIGGER;
		/*
		 * P3.3c: DPPCLKn_DTO_PARAM re-ratioed when the global dppclk moves (dcn314_clk_mgr.c
		 * 314-325: the DTO raised before the refclk drops, the refclk raised before the DTO
		 * drops); modulo 0xff (dccg31_update_dpp_dto). A raise is more clock; a drop only to a
		 * pipe clock (phase / 255 x this commit's SetDppclk) not under the pixel clock.
		 * shortcut: the SetDppclk that lowers the refclk under a raised DTO is checked by the
		 * global SMU bound only (the gate does not read the other DTO); add it if that ever bites
		 */
		if (b0 == 0x00564)
			return (v & ~0xffu) == 0xff0000u && (old & ~0xffu) == 0xff0000u
				&& ((v & 0xff) > (old & 0xff) || (v & 0xff) * 1ull * s->dppclk_khz
					>= 255ull * s->other_khz) ? GM_BUDGET : GM_REFUSED;
		return budget(b0, old, v) ? GM_BUDGET : GM_REFUSED;
	}
	for (uint32 k = 0; k < sizeof(kShared) / sizeof(kShared[0]); k++)
		if (b >= kShared[k].first && b <= kShared[k].last)
			return b != DPPCLK_DTO_CTRL || ((v ^ old) & 3u << 4 * other) == 0 ? GM_SHARED
				: GM_REFUSED;
	return GM_REFUSED;
}

/*
 * The plane-stage messages (dcn314_smu.c ids), parameter in MHz, upper bounds
 * the hardware's. Lower bound: what the lit head needs (plan 2.10), so a
 * commit of the other head never lowers a shared clock under it: dispclk and
 * dppclk its pixel clock plus DML's 0.5 % downspread, dcfclk DML's 200 MHz,
 * deep sleep 1.15 x pixel clock / 16 (V 10673 kHz at 148 500). 0x12/0x15 only
 * with 0 (no idle optimisations, Z-states disallowed).
 */
static const struct { uint32 msg, hi; } kSmu[] = {
	{ 0x04, 600 },	/* SetDispclkFreq */
	{ 0x06, 600 },	/* SetDppclkFreq */
	{ 0x07, 800 },	/* SetHardMinDcfclkByFreq */
	{ 0x08, 400 },	/* SetMinDeepSleepDcfclk */
	{ 0x12, 0 },	/* SetDisplayIdleOptimizations */
	{ 0x15, 0 },	/* AllowZstatesEntry */
};

bool
gm_smu_ok(uint32 msg, uint32 param, uint32 lit_khz)
{
	uint32 lo = msg == 0x04 || msg == 0x06 ? (uint32)(lit_khz * 1005ull / 1000000)
		: msg == 0x08 ? (lit_khz * 23 / 320 + 999) / 1000 : msg == 0x07 && lit_khz != 0 ? 200 : 0;
	for (uint32 i = 0; i < sizeof(kSmu) / sizeof(kSmu[0]); i++)
		if (kSmu[i].msg == msg)
			return param >= lo && param <= kSmu[i].hi;
	return false;
}

/* DMUB_CMD__CLK_MGR (73) NOTIFY_CLOCKS: dispclk, dppclk, dcfclk, deep sleep (kHz, dmub_clocks) */
bool
gm_notify_ok(const uint32* c, uint32 lit_khz)
{
	static const uint32 kMsg[4] = { 0x04, 0x06, 0x07, 0x08 };
	if ((c[0] & 0xffff) != 73)
		return false;
	for (int i = 0; i < 4; i++)
		if (!gm_smu_ok(kMsg[i], (c[1 + i] + 999) / 1000, lit_khz))
			return false;
	return true;
}

/* DMUB_CMD__VBIOS (128) DIGX_ENCODER_CONTROL: dig, STREAM_SETUP (0x0f), DVI (2), 4 lanes, 10 kHz */
bool
gm_stream_setup_ok(const uint32* c, uint32 dig, uint32 khz)
{
	return (c[0] & 0x3f00ffff) == (12u << 24 | 128) && c[1] == (0x04020f00 | dig)
		&& c[2] == khz / 10 && c[3] == 0;
}

/*
 * The VBIOS commands of the head's full path, each derived from the scope
 * (P2b.3 head 1 recorded the "on" forms: 000b5464 00021e15 00000001 and
 * 04020101 00001d01 f6000002). SET_PIXEL_CLOCK (set_pixel_clock_parameter_v1_7):
 * pixclk_100hz; pll_id COMBOPHY_PLL0 + the head's link, encoderobjid
 * INTERNAL_UNIPHY (0x1e), encoder_mode DVI, misc 0; crtc_id = the head's OTG.
 * Off (dce110_clock_source_power_down): pixclk 0, the same PLL, misc
 * FORCE_PROG_PPLL, crtc ATOM_CRTC_INVALID; encoder bytes not checked.
 * DIG1_TRANSMITTER_CONTROL (dmub_dig_transmitter_control_data_v1_7): phyid =
 * the link, action ENABLE (1) with DVI, 4 lanes, symclk = khz / 10, or
 * DISABLE (0) with DVI, 0 lanes, symclk 0 (dcn10_link_encoder_disable_output);
 * hpdsel = HPD index + 1, digfe_sel 0; connobj_id and HPO_instance (0xf6:
 * ENGINE_ID_UNKNOWN - HPO_0) not checked.
 * The off forms were recorded for link 1 (P2b.4) and link 0 (P2b.7 dry plan; P3.1b: a head-0
 * DPMS off sends TRANSMITTER and SET_PIXEL_CLOCK off, its ON from off only the three on forms).
 * reprogram (a lit head's timing change: DC turns the old stream off first):
 * the on and the off forms, each for the head's own link and PLL.
 */
bool
gm_dmub_ok(const struct gm_scope* s, const uint32* c)
{
	uint32 hdr = c[0] & 0x3f00ffff, link = s->link[s->head], pll = 0x14 + link;
	bool on = s->khz != 0, off = !on || s->reprogram;
	if (s->frontend && (c[0] & 0xff) == 128)
		return false;
	if (hdr == (12u << 24 | 128))
		return on && gm_stream_setup_ok(c, link, s->khz);
	if (hdr == (16u << 24 | 2 << 8 | 128))
		return (on && c[1] == s->khz * 10 && c[2] == (0x021e00 | pll) && c[3] == (uint32)s->head)
			|| (off && c[1] == 0 && (c[2] & 0xff0000ff) == (0x01000000 | pll) && c[3] == 0xff);
	if (hdr == (60u << 24 | 1 << 8 | 128))
		return ((on && c[1] == (0x04020100 | link) && c[2] == s->khz / 10)
			|| (off && c[1] == (0x00020000 | link) && c[2] == 0)) && (c[3] & 0xffff) == link + 1;
	return gm_notify_ok(c, s->other_khz);
}

int
gm_replay_write(struct gm_replay* r, const struct gm_scope* s, uint32 dword, uint32 v, uint32 old)
{
	uint32 i = 0;
	while (i < r->n && r->r[i].dword != dword)
		i++;
	if (i == r->n && r->n < sizeof(r->r) / sizeof(r->r[0])) {
		r->r[i].dword = dword;
		r->r[i].sim = old;
		r->n++;
	}
	struct gm_scope t = *s;
	t.dppclk_khz = r->dppclk;
	int c = gm_reg_class(&t, dword, i < r->n ? r->r[i].sim : old, v, r->param);
	if (i < r->n)
		r->r[i].sim = v;
	if (dword == C2PMSG_83)
		r->param = v;
	if (dword == C2PMSG_67 && v == 0x06 && c == GM_SMU)	/* SetDppclk */
		r->dppclk = r->param * 1000;
	r->count[c]++;
	return c;
}
