/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * GATE_MODESET (docs/AMDGPU-P2B-PLAN.md 2.5, P2b.3b): the write, DMUB and SMU
 * rules of a full modeset of one head, frozen from the P2b.3 dry plans
 * (tests/fixtures/p2b3-head*-plan.txt). Portable C on the backend types, so the
 * kernel gate (trace.c) and the host replay (tests/host_selftest.c) run the
 * same tables.
 */
#ifndef RDCN_GATE_MODESET_H
#define RDCN_GATE_MODESET_H

#include "dcn_backend.h"

struct gm_scope {
	int head;		/* the head being set: its pipe (= head index) and its link are open */
	uint32 link[2];		/* each head's link: its DIG, PHY, HPD and PLL index (haiku780) */
	uint32 khz;		/* the requested pixel clock; 0: stream-off */
	uint32 other_khz;	/* the other head's live pixel clock (0: off); the SMU lower bounds */
	bool frontend;		/* P2b.6 head 0 native: own link and OTG timing same value only,
				 * no DMUB VBIOS (128) command */
	bool reprogram;		/* P2b.7 head 0 live, a new timing: its own link and PLL take the
				 * DMUB "off" forms before the "on" ones */
	uint32 dppclk_khz;	/* P3.3c: this commit's last allowed SetDppclk (0: none yet) */
};
/* poweroff (P3.1b, head 0 DPMS off): khz 0, neither frontend nor reprogram, so the stream-off
 * rules of head 1 mirrored (tests/fixtures/p3-dpms-head0-off*-plan.txt) */

/* allowed first: GM_REFUSED and above abort the stage */
enum { GM_OPEN, GM_SAME, GM_TRIGGER, GM_BUDGET, GM_SHARED, GM_SMU, GM_DMUB, GM_REFUSED, GM_COUNT };
extern const char* const gm_class_name[GM_COUNT];

/* a register write; old: the value before it; smu_param: the last C2PMSG_83 write */
int gm_reg_class(const struct gm_scope* s, uint32 dword, uint32 old, uint32 v, uint32 smu_param);
/* SMU message msg with param (MHz) against the bounds; lit_khz 0: lower bound 0 */
bool gm_smu_ok(uint32 msg, uint32 param, uint32 lit_khz);
/* DMUB CLK_MGR NOTIFY_CLOCKS: its four clocks (kHz) inside gm_smu_ok */
bool gm_notify_ok(const uint32* c, uint32 lit_khz);
/* DMUB DIGX_ENCODER_CONTROL STREAM_SETUP for DIG dig at khz */
bool gm_stream_setup_ok(const uint32* c, uint32 dig, uint32 khz);
/* a DMUB command (c[0] the header) inside the scope */
bool gm_dmub_ok(const struct gm_scope* s, const uint32* c);

/* a recorded sequence: a dropped write leaves the register as it was, so "old" is the
 * value the sequence's own earlier writes would have left (as trace_commit_report) */
struct gm_replay {
	uint32 n, param, dppclk, count[GM_COUNT];
	struct { uint32 dword, sim; } r[512];
};
int gm_replay_write(struct gm_replay* r, const struct gm_scope* s, uint32 dword, uint32 v,
	uint32 old);

/*
 * P1c.3 GATE_DDC: what dc_link_detect writes on an HDMI link, or on a link
 * with HPD low, when read: dce_i2c_hw (DC_I2C_*) and the DDC pad setup of
 * hw_ddc set_config (DC_GPIO_DDCn_*, PHY_AUX_CNTL AUX_PAD_RXSEL,
 * DC_GPIO_AUX_CTRL_5 DDC_PAD_I2CMODE), plus DIO_MEM_PWR_CTRL's I2C bit
 * (below). HPD sense is a read (dal_hw_hpd_get_value), so HPD1 stays
 * denied. Everything else is refused.
 * Byte offsets, inclusive, seg2 0x34c0.
 */
static inline bool
rdcn_ddc_allowed(uint32 dword, uint32 v)
{
	static const struct { uint32 first, last; } kDdcAllowed[] = {
		{ 0x14d60, 0x14ddc },	/* DC_I2C_CONTROL .. DC_I2C_READ_REQUEST_INTERRUPT */
		{ 0x17640, 0x176ac },	/* DC_GPIO_DDC1_MASK .. DC_GPIO_DDCVGA_Y */
		{ 0x176fc, 0x176fc },	/* PHY_AUX_CNTL */
		{ 0x17774, 0x17774 },	/* DC_GPIO_AUX_CTRL_5 */
	};
	for (size_t i = 0; i < sizeof(kDdcAllowed) / sizeof(kDdcAllowed[0]); i++)
		if (dword >= kDdcAllowed[i].first / 4 && dword <= kDdcAllowed[i].last / 4)
			return true;
	/*
	 * DIO_MEM_PWR_CTRL (0x1ede, seg2): dce_i2c_hw setup_engine clears
	 * I2C_LIGHT_SLEEP_FORCE (bit 0; dcn31_init_hw set it) and
	 * release_engine sets it again. Only that bit may change; the
	 * other DIO memory power fields must stay 0 (their value after
	 * hwinit, P1c.3 first run: old 0x00000001).
	 */
	return dword == 0x14e78 / 4 && (v & ~1u) == 0;
}

#endif	/* RDCN_GATE_MODESET_H */
