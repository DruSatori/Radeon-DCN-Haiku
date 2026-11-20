/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Declarations for the 8 dmub_cacp_* entry points that dmub_abm.c and
 * dcn31_hwseq.c call. The upstream file of this name has no licence grant
 * and is not vendored (upstream/EXCLUDED.txt); these are written from the
 * call sites. Implemented as inert stubs in overlay/stubs/dmub_abm_cacp_stub.c.
 */
#ifndef HDCN_DMUB_ABM_CACP_H
#define HDCN_DMUB_ABM_CACP_H

#include "dmub_cmd.h"

struct abm;
struct dc_context;

void dmub_cacp_init(struct abm *abm, const char *src, unsigned int bytes,
	unsigned int panel_inst);
bool dmub_cacp_set_level(struct abm *abm, unsigned int level,
	unsigned char panel_mask);
bool dmub_cacp_set_pipe(struct abm *abm, unsigned int otg_inst,
	unsigned int option, unsigned int panel_inst, unsigned int pwrseq_inst);
bool dmub_cacp_set_event(struct abm *abm, unsigned int full_screen,
	unsigned int trans_info, unsigned int hdr_mode, unsigned int scaling_enable,
	unsigned int panel_inst);
bool dmub_cacp_set_pause(struct abm *abm, bool pause, unsigned int panel_inst,
	unsigned int otg_inst);
bool dmub_cacp_set_backlight_level(struct abm *abm, unsigned int pwm_u16_16,
	unsigned int frame_ramp, unsigned int panel_inst);
void dmub_cacp_enable_fractional_pwm(struct abm *abm, uint8_t panel_mask);
bool dmub_cacp_get_histogram(struct dc_context *ctx, unsigned int panel_inst,
	unsigned int *histogram, enum dmub_abm_histogram_type type,
	unsigned int size);

#endif
