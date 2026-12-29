/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * dcn_mode <-> display_mode (P2b.9): the one conversion of the kernel's
 * published mode (ms_publish, shared current_mode) and the accelerant's list,
 * SET_DISPLAY_MODE and GET_DISPLAY_MODE. Haiku types: the includer brings
 * Accelerant.h first (the host tests restate display_timing and display_mode).
 */
#ifndef RDCN_DMODE_H
#define RDCN_DMODE_H

#include <string.h>

#include "dcn_backend.h"

static inline display_timing
rdcn_timing(const dcn_mode* m)
{
	return (display_timing){ m->clock_khz, m->hdisplay, m->hsync_start, m->hsync_end, m->htotal,
		m->vdisplay, m->vsync_start, m->vsync_end, m->vtotal,
		(m->flags & DCN_MODE_PHSYNC ? B_POSITIVE_HSYNC : 0)
			| (m->flags & DCN_MODE_PVSYNC ? B_POSITIVE_VSYNC : 0)
			| (m->flags & DCN_MODE_INTERLACE ? B_TIMING_INTERLACED : 0) };
}

/* the list entry: 32 bit, start 0, no mode flags; a wide mode is twice as wide as its timing. Without
 * B_SCROLL, so Screen preferences and screenmode list it by its whole size (3840x1080), not as a
 * second 1920x1080 behind a "combine displays" menu that only the old Radeon driver's tunnel shows */
static inline display_mode
rdcn_display_mode(const dcn_mode* m)
{
	display_mode d;
	memset(&d, 0, sizeof(d));
	d.timing = rdcn_timing(m);
	d.space = B_RGB32;
	d.virtual_width = m->flags & DCN_MODE_WIDE ? 2 * m->hdisplay : m->hdisplay;
	d.virtual_height = m->vdisplay;
	return d;
}

static inline dcn_mode
rdcn_from_timing(const display_timing* t)
{
	return (dcn_mode){ t->pixel_clock, t->h_display, t->h_sync_start, t->h_sync_end, t->h_total,
		t->v_display, t->v_sync_start, t->v_sync_end, t->v_total,
		(t->flags & B_POSITIVE_HSYNC ? DCN_MODE_PHSYNC : 0)
			| (t->flags & B_POSITIVE_VSYNC ? DCN_MODE_PVSYNC : 0)
			| (t->flags & B_TIMING_INTERLACED ? DCN_MODE_INTERLACE : 0) };
}

/* false: not a mode the driver scans (other than 32 bit, panning, a virtual desktop other than wide) */
static inline bool
rdcn_from_display(const display_mode* d, dcn_mode* m)
{
	*m = rdcn_from_timing(&d->timing);
	bool wide = d->virtual_width == 2 * d->timing.h_display;
	m->flags |= wide ? DCN_MODE_WIDE : 0;
	return d->space == B_RGB32 && (wide || d->virtual_width == d->timing.h_display)
		&& d->virtual_height == d->timing.v_display && d->h_display_start == 0
		&& d->v_display_start == 0;
}

#endif	/* RDCN_DMODE_H */
