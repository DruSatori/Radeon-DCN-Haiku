/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Inert replacements for the 8 dmub_cacp_* functions (the upstream
 * dmub_abm_cacp.c has no licence grant; upstream/EXCLUDED.txt). CACP is a
 * panel (eDP) backlight feature; every call reports "not done" and is
 * counted through hdcn_warn so a use on this hardware is visible.
 */
#include "dm_services.h"
#include "dmub_abm_cacp.h"

#define CACP() hdcn_warn(__FILE__, __LINE__, __func__)

void dmub_cacp_init(struct abm *abm, const char *src, unsigned int bytes,
	unsigned int panel_inst)
{
	CACP();
}

bool dmub_cacp_set_level(struct abm *abm, unsigned int level, unsigned char panel_mask)
{
	CACP();
	return false;
}

bool dmub_cacp_set_pipe(struct abm *abm, unsigned int otg_inst, unsigned int option,
	unsigned int panel_inst, unsigned int pwrseq_inst)
{
	CACP();
	return false;
}

bool dmub_cacp_set_event(struct abm *abm, unsigned int full_screen,
	unsigned int trans_info, unsigned int hdr_mode, unsigned int scaling_enable,
	unsigned int panel_inst)
{
	CACP();
	return false;
}

bool dmub_cacp_set_pause(struct abm *abm, bool pause, unsigned int panel_inst,
	unsigned int otg_inst)
{
	CACP();
	return false;
}

bool dmub_cacp_set_backlight_level(struct abm *abm, unsigned int pwm_u16_16,
	unsigned int frame_ramp, unsigned int panel_inst)
{
	CACP();
	return false;
}

void dmub_cacp_enable_fractional_pwm(struct abm *abm, uint8_t panel_mask)
{
	CACP();
}

bool dmub_cacp_get_histogram(struct dc_context *ctx, unsigned int panel_inst,
	unsigned int *histogram, enum dmub_abm_histogram_type type, unsigned int size)
{
	CACP();
	return false;
}
