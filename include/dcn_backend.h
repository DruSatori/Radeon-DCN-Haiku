/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * dcn_backend.h: the display-backend boundary (docs/AMDGPU-P1C-PLAN.md 1.1,
 * 1.2). Everything above a backend (host, ioctl layer, accelerant, tools)
 * includes only this header. No DC, DMUB or Linux type appears here.
 *
 * Two worlds include it: Haiku code (SupportDefs.h first, the real types)
 * and DC-world code (backend/dc, built against the Linux shim, which must
 * not see Haiku headers). For the latter the Haiku scalar types and the
 * status codes used across the boundary are restated with identical
 * definitions; src/kernel/host.c asserts the codes match Errors.h.
 */
#ifndef DCN_BACKEND_H
#define DCN_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifndef _SUPPORT_DEFS_H
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t int64;
typedef uint64_t uint64;
typedef int32 status_t;
typedef int64 bigtime_t;
#define B_OK		((int)0)
#define B_ERROR		(-1)
#define B_NO_MEMORY	(INT32_MIN + 0)
#define B_IO_ERROR	(INT32_MIN + 1)
#define B_BAD_INDEX	(INT32_MIN + 3)
#define B_BAD_VALUE	(INT32_MIN + 5)
#define B_TIMED_OUT	(INT32_MIN + 9)
#define B_NO_INIT	(INT32_MIN + 13)
#define B_BUSY		(INT32_MIN + 14)
#define B_NOT_ALLOWED	(INT32_MIN + 15)
#define B_UNSUPPORTED	(INT32_MIN + 0x6000 + 14)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DCN_BACKEND_ABI	3	/* P2c decision 10: cursor_attr and cursor_pos replace set_cursor */

/* ---- backend-neutral types: Haiku ints only ---- */
/* WIDE: a list entry (kernel and accelerant) whose surface is twice as wide, one half per head; the
 * backend never sees it */
enum { DCN_MODE_PHSYNC = 1 << 0, DCN_MODE_PVSYNC = 1 << 1, DCN_MODE_INTERLACE = 1 << 2,
	DCN_MODE_WIDE = 1 << 3 };
typedef struct {
	uint32 clock_khz, hdisplay, hsync_start, hsync_end, htotal,
		vdisplay, vsync_start, vsync_end, vtotal, flags;
} dcn_mode;

enum { DCN_FMT_XRGB8888 = 1, DCN_FMT_ARGB8888 = 2 };
typedef struct {
	uint64 carve_offset;		/* VRAM offset, linear */
	uint32 pitch_bytes, width, height, format;
} dcn_surface;

enum { DCN_CONN_UNKNOWN, DCN_CONN_DP, DCN_CONN_EDP, DCN_CONN_HDMI, DCN_CONN_DVI,
	DCN_CONN_USBC, DCN_CONN_VIRTUAL };
enum { DCN_CONN_HAS_AUX = 1 << 0, DCN_CONN_HAS_DDC = 1 << 1 };
typedef struct {
	uint32 kind, flags;
	char name[16];
} dcn_connector_info;

typedef struct {
	uint32 connected, max_lanes, max_rate_khz;
} dcn_connection;

enum { DCN_EVENT_HPD = 1, DCN_EVENT_VBLANK = 2, DCN_EVENT_ERROR = 3 };
typedef struct {
	uint8 type;
	uint32 crtc, conn;
	uint64 timestamp_ns;
} dcn_event;

enum { DCN_FLIP_VSYNC = 1 << 0, DCN_FLIP_IMMEDIATE = 1 << 1 };
/* cursor_attr formats: premultiplied ARGB8888 (CURSOR_MODE 2) only */
enum { DCN_CURSOR_PREMUL = 1 };
enum { DCN_DPMS_ON, DCN_DPMS_STANDBY, DCN_DPMS_SUSPEND, DCN_DPMS_OFF };

/* PSP-loaded DMUB firmware, as the host's firmware loading phase left it */
struct dcn_fw_state {
	const void* image;		/* dcn_3_1_4_dmcub.bin */
	size_t image_size;
	uint32 ucode_version;
	bool psp_loaded;		/* host ran LOAD_IP_FW (P1b); false at P1c.0 */
	uint64 tmr_mc_addr;
};

struct dcn_backend;

/* bring-up staging (plan P1c 8): how far create goes; host policy, set per run */
enum {
	DCN_CREATE_FULL = 0,		/* everything (P1c.2 on; not implemented yet) */
	DCN_CREATE_STOP_AFTER_FW = 1,	/* display firmware up (DMUB), no display core */
	DCN_CREATE_STOP_AFTER_CORE = 2,	/* display core created, no hardware init */
	DCN_CREATE_DRY_HWINIT = 3,	/* firmware, core, then hardware init (P1c.2a: host drops its writes) */
	DCN_CREATE_HWINIT = 4,		/* as 3, writes real, VBIOS golden init skipped (P1c.2b) */
	DCN_CREATE_PROBE = 5,		/* host ops only, for adopt_boot at load: no firmware, no DC */
};

/* set_mode flags: take over the running pipe (P1d plan 2.3); B_BUSY if the live timing differs.
 * NO_CRC: leave the OTG CRC off after a plane add (production, P2a plan 2.1) */
enum { DCN_SETMODE_ADOPT = 1 << 0, DCN_SETMODE_NO_CRC = 1 << 1 };

/* phases of a create, announced to the host before each (host sets its write gate);
 * set_mode announces PLANE before a plane add and ABORT when an ADOPT commit lost its
 * seamless stream (host: refuse every further write) */
enum { DCN_STAGE_FW = 1, DCN_STAGE_CORE = 2, DCN_STAGE_HWINIT = 3, DCN_STAGE_PLANE = 4,
	DCN_STAGE_ABORT = 5 };

typedef struct dcn_host_ops {		/* host -> backend */
	/* BAR5 dword offsets; out of range is reported and returns ~0, never wraps */
	uint32 (*rd32)(void* h, uint32 dword_off);
	/* write gate + trace (plan 8.4); who = calling DC function */
	void (*wr32)(void* h, uint32 dword_off, uint32 v, const char* who);
	void* (*carve_alloc)(void* h, size_t size, size_t align, uint64* mc_addr);
	void (*carve_free)(void* h, void* p);
	const void* vbios;
	size_t vbios_len;
	const struct dcn_fw_state* fw;
	/* runs fn(arg) on the DC worker thread's big stack; waits for it */
	status_t (*run_big_stack)(void* h, void (*fn)(void*), void* arg);
	void (*log)(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
	bigtime_t (*now_ns)(void);
	void (*post_event)(void* h, const dcn_event* e);	/* P1e; polled before that */
	uint16 pci_device, pci_revision;
	uint32 hw_rev_id;		/* NBIO strap STRAP_ATI_REV_ID (Linux adev->rev_id) */
	uint32 create_stop;		/* DCN_CREATE_* */
	void (*stage)(void* h, uint32 stage);	/* DCN_STAGE_*; may be NULL */
	uint64 fb_mc_base, fb_phys_base;
	bool hdmi_mode;		/* false: an HDMI sink is driven as DVI (no infoframes; P1d plan 3) */
	/* each DMUB inbox1 command (64 bytes) before it is published; the host's gate then
	 * decides the publishing register write; may be NULL */
	void (*dmub_cmd)(void* h, const uint32* cmd);
	/* after dc_create: the PMFW DPM clock table's GFX and memory min/max, MHz; may be NULL */
	void (*dpm_clocks)(void* h, uint32 gfx_min, uint32 gfx_max, uint32 mem_min, uint32 mem_max);
} dcn_host_ops;

typedef struct dcn_backend_ops {	/* core -> backend; 21 ops */
	uint32 abi;
	const char* name;
	status_t (*create)(const dcn_host_ops* ops, void* host, struct dcn_backend** out);
	void (*destroy)(struct dcn_backend* b);
	/* what firmware left lit; read-only, registers only (works on a PROBE backend);
	 * m->clock_khz is 0: the host takes it from the EDID DTD with these timings */
	status_t (*adopt_boot)(struct dcn_backend* b, dcn_mode* m, dcn_surface* s, uint32* conn);
	uint32 (*connector_count)(struct dcn_backend* b);
	status_t (*connector_info)(struct dcn_backend* b, uint32 conn, dcn_connector_info* i);
	status_t (*detect)(struct dcn_backend* b, uint32 conn, dcn_connection* c);
	status_t (*read_edid)(struct dcn_backend* b, uint32 conn, uint8* buf, size_t* len);
	status_t (*validate_mode)(struct dcn_backend* b, uint32 conn, const dcn_mode* m,
		const dcn_surface* s);
	status_t (*set_mode)(struct dcn_backend* b, uint32 conn, const dcn_mode* m,
		const dcn_surface* s, uint32 flags);
	status_t (*set_surface)(struct dcn_backend* b, uint32 crtc, const dcn_surface* s,
		uint32 flags);
	/* B_NOT_ALLOWED (results filled) when DC holds the HUBP power-gated: its pending
	 * check is then meaningless (hubp2_is_flip_pending, dcn20_hubp.c) */
	status_t (*flip_status)(struct dcn_backend* b, uint32 crtc, uint64* addr_in_use,
		bool* pending);
	/* the crtc's cursor shape: w x h at VRAM offset `offset`, pitch pixels, the hotspot (kept for
	 * cursor_pos), DCN_CURSOR_*; DC programs it under its cursor lock, the enable is cursor_pos's */
	status_t (*cursor_attr)(struct dcn_backend* b, uint32 crtc, uint64 offset, uint32 w, uint32 h,
		uint32 pitch, uint32 hot_x, uint32 hot_y, uint32 format);
	/* the hotspot at (x, y) of the crtc's stream (x, y >= 0); show 0: the cursor off */
	status_t (*cursor_pos)(struct dcn_backend* b, uint32 crtc, int32 x, int32 y, bool show);
	status_t (*set_dpms)(struct dcn_backend* b, uint32 conn, uint32 mode);
	status_t (*set_backlight)(struct dcn_backend* b, uint32 conn, uint32 level_q16);
	status_t (*get_vblank)(struct dcn_backend* b, uint32 crtc, uint64* count, uint64* ts_ns);
	status_t (*poll_events)(struct dcn_backend* b, dcn_event* out, uint32 max, uint32* n);
	status_t (*suspend)(struct dcn_backend* b);
	status_t (*resume)(struct dcn_backend* b);
	status_t (*dump)(struct dcn_backend* b, char* buf, size_t len);	/* for dcnctl */
	/* DC clears pipe crtc's sticky underflow flags (OPTC and HUBP); the host gates the writes */
	status_t (*clear_underflow)(struct dcn_backend* b, uint32 crtc);
} dcn_backend_ops;

/* backend #1: Linux DC (backend/dc) */
extern const dcn_backend_ops dcn_backend_dc;

#ifdef __cplusplus
}
#endif

#endif
