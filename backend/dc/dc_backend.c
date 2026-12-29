/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (the DC init sequence follows amdgpu_dm_init in Linux's amdgpu_dm.c)
 *
 * Backend #1 (plan P1c 1.2): dcn_backend_ops on top of Linux DC. Every DC
 * call runs on the host's DC worker (run_big_stack), never on the caller's
 * 16 KiB kernel stack. Stage of each op:
 *   P1c.1b  create (dc_create only, no dc_hardware_init), destroy,
 *           connector_count, connector_info, dump
 *   P1c.3   detect (no link training), read_edid
 *   P1d.0   adopt_boot (registers only, also on a PROBE backend at load),
 *           validate_mode, set_mode (ADOPT: seamless takeover, plan 2.3),
 *           set_surface (flip), flip_status, get_vblank
 *   P2b.0   two heads (P2B plan 2.4): head 0 the adopted link, head 1 any
 *           other; a non-ADOPT set_mode commits a new stream beside the live
 *           ones; set_dpms OFF is stream-off
 *   P2c.0b  cursor_attr, cursor_pos (ABI 3): DC's own program_cursor_* (not the
 *           dc_stream_program_* wrappers: no z10 restore, no DMUB lock)
 *   later   dpms on, backlight, events, suspend/resume: B_UNSUPPORTED
 * At load only a PROBE backend exists (no DC); everything else runs from a
 * host command.
 */
#include "dm_lite.h"
#include "atom_lite.h"
#include "dmub_host.h"

#include "dc.h"
#include "dc_dmub_srv.h"
#include "dal_asic_id.h"
#include "core_types.h"
#include "clk_mgr_internal.h"
#include "dc_bios_types.h"
#include "hw_sequencer_private.h"
#include "dcn20/dcn20_hubp.h"
#include "dcn314/dcn314_smu.h"
#include "dm_helpers.h"

struct dcn_backend {
	struct dm_lite dm;
	struct dc_init_data init;
	struct dc *dc;
	struct dmub_host dmub;
	uint32 stop;
	int dmub_status;
	/* P1d; P2b.0: per head, crtc = head index */
	struct head {
		struct dc_stream_state *stream;
		struct dc_plane_state *plane;
		uint32 conn;
		uint32 hot_x, hot_y;	/* the cursor shape's hotspot (cursor_attr) */
	} head[2];
	uint32 dml_runs, dml_hash, dml_mismatch;
};

struct call {
	struct dcn_backend *b;
	uint32 conn;
	void *out;
	status_t st;
};

static void do_create(void *arg)
{
	struct dcn_backend *b = arg;

	b->dc = dc_create(&b->init);
}

/* P1c.1a: firmware phase only (dm_dmub_sw_init + dm_dmub_hw_init, no DC) */
static void do_dmub(void *arg)
{
	struct dcn_backend *b = arg;

	b->dmub_status = dmub_host_sw_init(&b->dm, &b->dmub);
	if (b->dmub_status == 0)
		b->dmub_status = dmub_host_hw_init(&b->dm, &b->dmub, NULL);
	if (b->dmub_status == 0)
		b->dmub_status = dmub_host_smoke(&b->dm, &b->dmub);
}

static const dcn_host_ops *sOps;	/* for skip_golden_init's log */

/*
 * P1c.2b: dcn10_bios_golden_init (dcn314_init.c:143) sends VBIOS
 * ENABLE_DISP_POWER_GATING through DMUB: pipe 0 ASIC_PIPE_INIT, then
 * ASIC_PIPE_DISABLE for every pipe, including the lit pipe 0 (P1c.2a: the
 * 5 type-128 commands). Replaced here rather than dropped at the inbox: the
 * DMCUB reads inbox1 up to the wptr, so a dropped WPTR write would be
 * published by the next command anyway. Its only other work is a
 * self-refresh workaround that applies only when the command table ran.
 */
static void skip_golden_init(struct dc *dc)
{
	sOps->log("hwinit: bios_golden_init SKIPPED: VBIOS ENABLE_DISP_POWER_GATING not sent"
		" (pipe 0 INIT, pipes 0-%u DISABLE: %u commands)\n",
		dc->res_pool->pipe_count - 1, dc->res_pool->pipe_count + 1);
}

/* P1c.2a/2b: as amdgpu_dm_init after dm_dmub_hw_init (amdgpu_dm.c): attach dmub_srv, hw init */
static void do_hwinit(void *arg)
{
	struct dcn_backend *b = arg;
	const struct dmub_feature_caps *c = &b->dmub.srv.feature_caps;

	b->dc->ctx->dmub_srv = dc_dmub_srv_create(b->dc, &b->dmub.srv);
	if (b->dc->ctx->dmub_srv == NULL) {
		b->dmub_status = -ENOMEM;
		return;
	}
	if (b->stop == DCN_CREATE_HWINIT) {
		b->dc->hwseq->funcs.bios_golden_init = skip_golden_init;
		/* cleared so the log shows what dcn31_init_hw's own query returned */
		memset(&b->dmub.srv.feature_caps, 0, sizeof(b->dmub.srv.feature_caps));
	}
	dc_hardware_init(b->dc);
	b->dm.ops->log("hwinit: dc_dmub_srv_query_caps_cmd -> feature_caps psr %u mclk_switch %u"
		" subvp_psr %u gecc %u replay %u abm_aux %u lsdma %u; dc caps psr %u mclk_sw %u\n",
		c->psr, c->fw_assisted_mclk_switch_ver, c->subvp_psr_support, c->gecc_enable,
		c->replay_supported, c->abm_aux_backlight_support, c->lsdma_support_in_dmu,
		b->dc->caps.dmub_caps.psr, b->dc->caps.dmub_caps.mclk_sw);
}

/*
 * GPU3D DEV_INFO clocks: the table dcn314_clk_mgr_construct reads and frees (dcn314_clk_mgr.c:873,
 * 921-923), fetched again with the same three allowlisted messages. It is Linux's SMU 13.0.4
 * DpmClocks_t (smu13_driver_if_v13_0_4.h): smu_v13_0_4_get_dpm_ultimate_freq takes GFX from
 * Min/MaxGfxClk and memory from DfPstateTable[NumDfPstatesEnabled - 1 / 0].MemClk
 * (smu_v13_0_4_ppt.c:756-835, 429-460). The buffer is zeroed: no answer leaves MaxGfxClk 0.
 */
static void do_dpm_clocks(void *arg)
{
	struct dcn_backend *b = arg;
	struct clk_mgr_internal *ci = TO_CLK_MGR_INTERNAL(b->dc->clk_mgr);
	long long mc = 0;
	DpmClocks314_t *t;
	uint32 n;

	if (!ci->smu_present)
		return;
	t = dm_helpers_allocate_gpu_mem(b->dc->ctx, DC_MEM_ALLOC_TYPE_FRAME_BUFFER, sizeof(*t), &mc);
	if (t == NULL)
		return;
	dcn314_smu_set_dram_addr_high(ci, (uint64)mc >> 32);
	dcn314_smu_set_dram_addr_low(ci, (uint32)mc);
	dcn314_smu_transfer_dpm_table_smu_2_dram(ci);
	n = t->NumDfPstatesEnabled;
	if (t->MaxGfxClk != 0 && n >= 1 && n <= NUM_DF_PSTATE_LEVELS)
		b->dm.ops->dpm_clocks(b->dm.host, t->MinGfxClk, t->MaxGfxClk, t->DfPstateTable[n - 1].MemClk,
			t->DfPstateTable[0].MemClk);
	else
		b->dm.ops->log("dc backend: PMFW DPM table not read (MaxGfxClk %u, %u DF P-states)\n",
			t->MaxGfxClk, n);
	dm_helpers_free_gpu_mem(b->dc->ctx, DC_MEM_ALLOC_TYPE_FRAME_BUFFER, t);
}

static void stage(const dcn_host_ops *ops, void *host, uint32 s)
{
	if (ops->stage != NULL)
		ops->stage(host, s);
}

static void free_backend(struct dcn_backend *b)
{
	atom_lite_destroy(b->dm.adev.mode_info.atom_context);
	kfree(b);
}

static status_t dcb_create(const dcn_host_ops *ops, void *host, struct dcn_backend **out)
{
	struct dcn_backend *b;
	status_t st;

	*out = NULL;
	if (ops->create_stop != DCN_CREATE_STOP_AFTER_FW
		&& ops->create_stop != DCN_CREATE_STOP_AFTER_CORE
		&& ops->create_stop != DCN_CREATE_DRY_HWINIT
		&& ops->create_stop != DCN_CREATE_HWINIT
		&& ops->create_stop != DCN_CREATE_PROBE)
		return B_UNSUPPORTED;	/* full bring-up is P1d */
	b = kzalloc_obj(*b);
	if (b == NULL)
		return B_NO_MEMORY;
	if (dm_lite_init(&b->dm, ops, host) != 0) {
		kfree(b);
		return B_BAD_VALUE;
	}
	b->stop = ops->create_stop;
	if (b->stop == DCN_CREATE_PROBE) {	/* adopt_boot only: no firmware, no DC */
		*out = b;
		return B_OK;
	}
	sOps = ops;

	if (b->stop != DCN_CREATE_STOP_AFTER_CORE) {
		stage(ops, host, DCN_STAGE_FW);
		st = ops->run_big_stack(host, do_dmub, b);
		if (st == B_OK && b->dmub_status != 0)
			st = B_IO_ERROR;
		if (st != B_OK) {
			ops->log("dc backend: DMUB takeover failed (%d)\n", b->dmub_status);
			dmub_host_fini(&b->dm, &b->dmub);
			free_backend(b);
			return st;
		}
		if (b->stop == DCN_CREATE_STOP_AFTER_FW) {
			*out = b;
			return B_OK;
		}
	}

	/* mirrors amdgpu_dm_init (amdgpu_dm.c:511-597), plan 4.3 */
	b->init.asic_id.chip_family = AMDGPU_FAMILY_GC_11_0_1;
	b->init.asic_id.chip_id = ops->pci_device;
	b->init.asic_id.pci_revision_id = ops->pci_revision;
	/* adev->external_rev_id = rev_id + 0x1 for GC 11.0.1 (soc21.c:620-644),
	 * rev_id = NBIO strap (amdgpu_device.c:943-946, nbio_v7_7.c:38-47) */
	b->init.asic_id.hw_internal_rev = ops->hw_rev_id + 0x1;
	b->init.asic_id.atombios_base_address = (void *)ops->vbios;
	b->init.driver = &b->dm.adev;
	b->init.cgs_device = &b->dm.cgs;
	b->init.dce_environment = DCE_ENV_PRODUCTION_DRV;
	b->init.num_virtual_links = 1;
	b->init.flags.gpu_vm_support = false;
	b->init.flags.disable_dmcu = true;
	/* keep the GOP pipe through dc_hardware_init (plan 8.2) */
	b->init.flags.seamless_boot_edp_requested = true;
	b->init.flags.allow_seamless_boot_optimization = true;

	stage(ops, host, DCN_STAGE_CORE);
	st = ops->run_big_stack(host, do_create, b);
	if (st == B_OK && b->dc == NULL)
		st = B_ERROR;
	if (st != B_OK) {
		ops->log("dc backend: dc_create failed (%d)\n", (int)st);
		dmub_host_fini(&b->dm, &b->dmub);
		free_backend(b);
		return st;
	}
	b->dm.dc = b->dc;
	if (ops->dpm_clocks != NULL && b->dc->clk_mgr != NULL)	/* still the SMU gate (stage CORE) */
		ops->run_big_stack(host, do_dpm_clocks, b);
	/* as amdgpu_dm_init after dc_create (amdgpu_dm.c:687-693) */
	b->dc->debug.ignore_cable_id = true;
	*out = b;
	if (b->stop != DCN_CREATE_DRY_HWINIT && b->stop != DCN_CREATE_HWINIT)
		return B_OK;
	stage(ops, host, DCN_STAGE_HWINIT);
	st = ops->run_big_stack(host, do_hwinit, b);
	if (st == B_OK && b->dmub_status != 0)
		st = B_NO_MEMORY;
	return st;	/* *out stays set: the host dumps and destroys it either way */
}

static void do_destroy(void *arg)
{
	struct dcn_backend *b = arg;

	for (int h = 0; h < 2; h++) {
		if (b->head[h].plane != NULL)
			dc_plane_state_release(b->head[h].plane);
		if (b->head[h].stream != NULL)
			dc_stream_release(b->head[h].stream);
	}
	if (b->dc != NULL) {
		dc_dmub_srv_destroy(&b->dc->ctx->dmub_srv);	/* as amdgpu_dm_fini */
		dc_destroy(&b->dc);
	}
	dmub_host_fini(&b->dm, &b->dmub);
}

static void dcb_destroy(struct dcn_backend *b)
{
	if (b == NULL)
		return;
	if (b->stop != DCN_CREATE_PROBE)
		b->dm.ops->run_big_stack(b->dm.host, do_destroy, b);
	free_backend(b);
}

static uint32 dcb_connector_count(struct dcn_backend *b)
{
	return b->dc != NULL ? b->dc->link_count : 0;
}

static uint32 kind_of(enum signal_type s)
{
	switch (s) {
	case SIGNAL_TYPE_DISPLAY_PORT:
	case SIGNAL_TYPE_DISPLAY_PORT_MST:
		return DCN_CONN_DP;
	case SIGNAL_TYPE_EDP:
		return DCN_CONN_EDP;
	case SIGNAL_TYPE_HDMI_TYPE_A:
		return DCN_CONN_HDMI;
	case SIGNAL_TYPE_DVI_SINGLE_LINK:
	case SIGNAL_TYPE_DVI_DUAL_LINK:
		return DCN_CONN_DVI;
	case SIGNAL_TYPE_VIRTUAL:
		return DCN_CONN_VIRTUAL;
	default:
		return DCN_CONN_UNKNOWN;
	}
}

static status_t dcb_connector_info(struct dcn_backend *b, uint32 conn, dcn_connector_info *i)
{
	struct dc_link *link;

	if (b->dc == NULL)
		return B_NO_INIT;
	if (conn >= b->dc->link_count)
		return B_BAD_INDEX;
	link = b->dc->links[conn];
	memset(i, 0, sizeof(*i));
	i->kind = kind_of(link->connector_signal);
	i->flags = (link->ddc != NULL ? DCN_CONN_HAS_DDC : 0)
		| (i->kind == DCN_CONN_DP || i->kind == DCN_CONN_EDP ? DCN_CONN_HAS_AUX : 0);
	snprintf(i->name, sizeof(i->name), "link%u", conn);
	return B_OK;
}

static const char *signal_name(enum signal_type s);

static void do_detect(void *arg)
{
	struct call *c = arg;
	struct dc_link *link = c->b->dc->links[c->conn];
	dcn_connection *out = c->out;

	struct dc_sink *k;
	bool ok;

	/*
	 * Never train the link during detection (plan 8.2, P1c.3). For HDMI the
	 * only destructive verify is FRL pre-training, which also needs
	 * edid_caps.max_frl_rate != 0; dm_helpers_parse_edid_caps never sets it.
	 * With local_sink NULL before the first detect, link_disconnect_sink
	 * only drops a reference: no DPMS or stream change on the lit link.
	 */
	c->b->dc->debug.skip_detection_link_training = true;
	ok = dc_link_detect(link, DETECT_REASON_BOOT);
	k = link->local_sink;
	c->b->dm.ops->log("detect: link %u dc_link_detect %d type %d sink %s signal %s"
		" edid %u B mfr 0x%04x product 0x%04x serial 0x%08x week %u year %u name '%s'"
		" hdmi %d scdc %d hdcp2ver 0x%02x lanes %u\n", link->link_index, ok, (int)link->type,
		k != NULL ? "yes" : "no", k != NULL ? signal_name(k->sink_signal) : "-",
		k != NULL ? k->dc_edid.length : 0, k != NULL ? k->edid_caps.manufacturer_id : 0,
		k != NULL ? k->edid_caps.product_id : 0, k != NULL ? k->edid_caps.serial_number : 0,
		k != NULL ? k->edid_caps.manufacture_week : 0,
		k != NULL ? k->edid_caps.manufacture_year + 1990 : 0,
		k != NULL ? (const char *)k->edid_caps.display_name : "", k != NULL && k->edid_caps.edid_hdmi,
		k != NULL && k->edid_caps.scdc_present, link->hdcp_caps.rx_caps.fields.version,
		link->reported_link_cap.lane_count);
	out->connected = k != NULL;
	out->max_lanes = link->reported_link_cap.lane_count;
	out->max_rate_khz = link->reported_link_cap.link_rate * 27000u;	/* 0.27 Gbps units */
	c->st = B_OK;
}

static status_t dcb_detect(struct dcn_backend *b, uint32 conn, dcn_connection *out)
{
	struct call c = { b, conn, out, B_ERROR };
	status_t st;

	if (b->dc == NULL)
		return B_NO_INIT;
	if (conn >= b->dc->link_count)
		return B_BAD_INDEX;
	/* shortcut: physical connectors only; DPIA HPD is a DMUB query (P1e) */
	if (b->dc->links[conn]->ep_type != DISPLAY_ENDPOINT_PHY
		|| dc_is_virtual_signal(b->dc->links[conn]->connector_signal))
		return B_UNSUPPORTED;
	st = b->dm.ops->run_big_stack(b->dm.host, do_detect, &c);
	return st != B_OK ? st : c.st;
}

static status_t dcb_read_edid(struct dcn_backend *b, uint32 conn, uint8 *buf, size_t *len)
{
	struct dc_sink *sink;

	if (b->dc == NULL)
		return B_NO_INIT;
	if (conn >= b->dc->link_count)
		return B_BAD_INDEX;
	sink = b->dc->links[conn]->local_sink;
	if (sink == NULL || sink->dc_edid.length == 0)
		return B_NO_INIT;	/* detect first */
	if (*len < sink->dc_edid.length)
		return B_BAD_VALUE;
	memcpy(buf, sink->dc_edid.raw_edid, sink->dc_edid.length);
	*len = sink->dc_edid.length;
	return B_OK;
}

static const char *signal_name(enum signal_type s)
{
	switch (s) {
	case SIGNAL_TYPE_NONE: return "none";
	case SIGNAL_TYPE_DVI_SINGLE_LINK: return "DVI";
	case SIGNAL_TYPE_DVI_DUAL_LINK: return "DVI-DL";
	case SIGNAL_TYPE_HDMI_TYPE_A: return "HDMI";
	case SIGNAL_TYPE_LVDS: return "LVDS";
	case SIGNAL_TYPE_RGB: return "RGB";
	case SIGNAL_TYPE_DISPLAY_PORT: return "DP";
	case SIGNAL_TYPE_DISPLAY_PORT_MST: return "DP-MST";
	case SIGNAL_TYPE_EDP: return "eDP";
	case SIGNAL_TYPE_VIRTUAL: return "virtual";
	default: return "?";
	}
}

/* ---- P1d (plan AMDGPU-P1D-PLAN.md) ---- */

/* the live pipe, byte offsets (dcn_3_1_4_offset.h, seg2 0x34c0); DIG stride 0x400 */
#define OTG0_H_TOTAL		0x13fa8
#define OTG0_H_BLANK_START_END	0x13fac
#define OTG0_H_SYNC_A		0x13fb0
#define OTG0_H_SYNC_A_CNTL	0x13fb4
#define OTG0_V_TOTAL		0x13fbc
#define OTG0_V_BLANK_START_END	0x13fd8
#define OTG0_V_SYNC_A		0x13fdc
#define OTG0_V_SYNC_A_CNTL	0x13fe0
#define OTG0_CONTROL		0x14004
#define HUBP0_SURFACE_CONFIG	0x0ea94
#define HUBPREQ0_SURFACE_PITCH	0x0eb1c
#define HUBPREQ0_ADDRESS	0x0eb28
#define HUBPREQ0_ADDRESS_HIGH	0x0eb2c
#define DIG_FE_CNTL(i)		(0x1552c + (i) * 0x400)
#define DIG_BE_CNTL(i)		(0x155c4 + (i) * 0x400)
#define DIG_BE_EN_CNTL(i)	(0x155c8 + (i) * 0x400)

static uint32 rdb(struct dcn_backend *b, uint32 byte)
{
	return b->dm.ops->rd32(b->dm.host, byte / 4);
}

/* what the GOP left lit, from registers only (also on a PROBE backend, no DC) */
static status_t dcb_adopt_boot(struct dcn_backend *b, dcn_mode *m, dcn_surface *s, uint32 *conn)
{
	uint32 ht = (rdb(b, OTG0_H_TOTAL) & 0x7fff) + 1, vt = (rdb(b, OTG0_V_TOTAL) & 0x7fff) + 1;
	uint32 hb = rdb(b, OTG0_H_BLANK_START_END), vb = rdb(b, OTG0_V_BLANK_START_END);
	uint32 hs = rdb(b, OTG0_H_SYNC_A), vs = rdb(b, OTG0_V_SYNC_A);
	uint32 hbs = hb & 0x7fff, hbe = hb >> 16 & 0x7fff, vbs = vb & 0x7fff, vbe = vb >> 16 & 0x7fff;
	uint64 addr = (uint64)(rdb(b, HUBPREQ0_ADDRESS_HIGH) & 0xffff) << 32 | rdb(b, HUBPREQ0_ADDRESS);
	int dig = -1;

	if (!(rdb(b, OTG0_CONTROL) & 1) || hbs <= hbe || vbs <= vbe || addr < b->dm.ops->fb_mc_base)
		return B_NO_INIT;	/* OTG0 not scanning a picture from VRAM */
	/* as optc1_get_hw_timing: active is [blank_end, blank_start), sync A counts from 0 */
	memset(m, 0, sizeof(*m));
	m->hdisplay = hbs - hbe;
	m->hsync_start = ht - hbe + (hs & 0x7fff);
	m->hsync_end = ht - hbe + (hs >> 16 & 0x7fff);
	m->htotal = ht;
	m->vdisplay = vbs - vbe;
	m->vsync_start = vt - vbe + (vs & 0x7fff);
	m->vsync_end = vt - vbe + (vs >> 16 & 0x7fff);
	m->vtotal = vt;
	/* OTG sync polarity 0 = positive (optc1_program_timing) */
	m->flags = (rdb(b, OTG0_H_SYNC_A_CNTL) & 1 ? 0 : DCN_MODE_PHSYNC)
		| (rdb(b, OTG0_V_SYNC_A_CNTL) & 1 ? 0 : DCN_MODE_PVSYNC);
	memset(s, 0, sizeof(*s));
	s->carve_offset = addr - b->dm.ops->fb_mc_base;
	s->width = m->hdisplay;
	s->height = m->vdisplay;
	/* SURFACE_PIXEL_FORMAT 8 = ARGB8888 (hubp2_program_pixel_format); the pitch register is pixels - 1 */
	s->format = (rdb(b, HUBP0_SURFACE_CONFIG) & 0x7f) == 8 ? DCN_FMT_ARGB8888 : 0;
	s->pitch_bytes = s->format != 0 ? ((rdb(b, HUBPREQ0_SURFACE_PITCH) & 0x3fff) + 1) * 4 : 0;
	/* the enabled DIG back end fed by a front end whose source is OTG0 */
	for (int i = 0; i < 5; i++) {
		uint32 fes = rdb(b, DIG_BE_CNTL(i)) >> 8 & 0x7f;

		if (!(rdb(b, DIG_BE_EN_CNTL(i)) & 1))
			continue;
		for (int f = 0; f < 5; f++)
			if ((fes & 1u << f) && (rdb(b, DIG_FE_CNTL(f)) & 7) == 0)
				dig = i;
	}
	if (dig < 0)
		return B_NO_INIT;
	/* shortcut: without DC (load) conn is the DIG index, the DC link index on haiku780 (P1c.3) */
	*conn = (uint32)dig;
	if (b->dc != NULL) {
		*conn = ~0u;
		for (uint32 i = 0; i < b->dc->link_count; i++)
			if (b->dc->links[i]->ep_type == DISPLAY_ENDPOINT_PHY
				&& !dc_is_virtual_signal(b->dc->links[i]->connector_signal)
				&& b->dc->links[i]->link_enc_hw_inst == (uint32)dig)
				*conn = i;
		if (*conn == ~0u)
			return B_ERROR;
	}
	return B_OK;
}

/* conservative first-run knobs (plan 9); none changes the display path */
static void p1d_knobs(struct dc *dc)
{
	dc->debug.disable_stutter = true;
	dc->debug.disable_z10 = true;
	dc->debug.pipe_split_policy = MPC_SPLIT_AVOID;
	/* P3.3c: two independent displays; DC's same-timing sync (dc.c dc_trigger_sync ->
	 * dcn10_enable_timing_synchronization) resets the other head's live OTG (OTG1 TRIGA) */
	dc->debug.disable_timing_sync = true;
}

/* plan 5.1: stream timing from the mode, RGB 8 bpc, no audio, no cursor */
static struct dc_stream_state *build_stream(struct dc_sink *sink, const dcn_mode *m)
{
	struct dc_stream_state *st = dc_create_stream_for_sink(sink);
	struct dc_crtc_timing *t;

	if (st == NULL)
		return NULL;
	t = &st->timing;
	t->h_addressable = m->hdisplay;
	t->h_total = m->htotal;
	t->h_front_porch = m->hsync_start - m->hdisplay;
	t->h_sync_width = m->hsync_end - m->hsync_start;
	t->v_addressable = m->vdisplay;
	t->v_total = m->vtotal;
	t->v_front_porch = m->vsync_start - m->vdisplay;
	t->v_sync_width = m->vsync_end - m->vsync_start;
	t->pix_clk_100hz = m->clock_khz * 10;
	t->display_color_depth = COLOR_DEPTH_888;
	t->pixel_encoding = PIXEL_ENCODING_RGB;
	t->timing_3d_format = TIMING_3D_FORMAT_NONE;
	t->flags.HSYNC_POSITIVE_POLARITY = (m->flags & DCN_MODE_PHSYNC) != 0;
	t->flags.VSYNC_POSITIVE_POLARITY = (m->flags & DCN_MODE_PVSYNC) != 0;
	t->flags.INTERLACE = (m->flags & DCN_MODE_INTERLACE) != 0;
	st->src = st->dst = (struct rect){ 0, 0, (int)m->hdisplay, (int)m->vdisplay };
	st->output_color_space = COLOR_SPACE_SRGB;
	/* keep FMT_BIT_DEPTH_CONTROL as the GOP left it (default is spatial dither at 8 bpc, P1d.1) */
	st->dither_option = DITHER_OPTION_DISABLE;
	st->dpms_off = false;
	return st;
}

/* plan 5.2: linear 32 bpp surface (XRGB: per-pixel alpha off), no DCC, no rotation */
static struct dc_plane_state *build_plane(struct dcn_backend *b, const dcn_surface *s)
{
	struct dc_plane_state *p = dc_create_plane_state(b->dc);
	struct rect r = { 0, 0, (int)s->width, (int)s->height };

	if (p == NULL)
		return NULL;
	p->address.type = PLN_ADDR_TYPE_GRAPHICS;
	p->address.grph.addr.quad_part = b->dm.ops->fb_mc_base + s->carve_offset;
	p->format = SURFACE_PIXEL_FORMAT_GRPH_ARGB8888;
	p->plane_size.surface_pitch = (int)(s->pitch_bytes / 4);
	p->plane_size.surface_size = r;
	p->src_rect = p->dst_rect = p->clip_rect = r;
	p->tiling_info.gfxversion = DcGfxVersion9;	/* gfx9.swizzle 0 = DC_SW_LINEAR */
	p->dcc.enable = false;
	p->rotation = ROTATION_ANGLE_0;
	p->color_space = COLOR_SPACE_SRGB;
	p->per_pixel_alpha = false;
	p->global_alpha = false;
	p->global_alpha_value = 0xff;
	p->visible = true;
	p->flip_immediate = false;
	p->layer_index = 0;
	return p;
}

/* P1c.1c items 2-3: a hash of DML's output (clocks, watermarks, per-pipe DLG/TTU/RQ registers) */
static uint32 fnv(uint32 h, const void *p, size_t n)
{
	const uint8 *c = p;

	while (n-- > 0)
		h = (h ^ *c++) * 16777619u;
	return h;
}

static uint32 dml_hash(const struct dc *dc, const struct dc_state *ctx)
{
	uint32 h = fnv(2166136261u, &ctx->bw_ctx.bw.dcn, sizeof(ctx->bw_ctx.bw.dcn));

	for (uint32 i = 0; i < dc->res_pool->pipe_count; i++) {
		const struct pipe_ctx *p = &ctx->res_ctx.pipe_ctx[i];

		if (p->stream == NULL)
			continue;
		h = fnv(h, &p->dlg_regs, sizeof(p->dlg_regs));
		h = fnv(h, &p->ttu_regs, sizeof(p->ttu_regs));
		h = fnv(h, &p->rq_regs, sizeof(p->rq_regs));
	}
	return h;
}

struct mcall {
	struct dcn_backend *b;
	uint32 conn, flags, crtc;
	const dcn_mode *m;
	const dcn_surface *s;
	uint64 *addr, *count;
	bool *pending;
	status_t st;
	/* cursor_attr / cursor_pos */
	uint64 cur_off;
	uint32 cur_w, cur_h, cur_pitch, cur_hx, cur_hy;
	int32 cur_x, cur_y;
	bool cur_show;
};

static status_t on_worker(struct dcn_backend *b, void (*fn)(void *), struct mcall *c)
{
	status_t st;

	if (b->dc == NULL)
		return B_NO_INIT;
	if (c->conn >= b->dc->link_count)
		return B_BAD_INDEX;
	c->b = b;
	c->st = B_ERROR;
	st = b->dm.ops->run_big_stack(b->dm.host, fn, c);
	return st != B_OK ? st : c->st;
}

/* stream (+ plane) validated on a copy of the current state: DML runs, nothing is programmed */
static void do_validate(void *arg)
{
	struct mcall *c = arg;
	struct dcn_backend *b = c->b;
	struct dc *dc = b->dc;
	struct dc_sink *sink = dc->links[c->conn]->local_sink;
	struct dc_stream_state *st;
	struct dc_plane_state *p = NULL;
	struct dc_state *ctx = NULL;
	enum dc_status r;
	uint32 h = 0;

	c->st = B_NO_INIT;
	if (sink == NULL)
		return;
	p1d_knobs(dc);
	st = build_stream(sink, c->m);
	if (st == NULL) {
		c->st = B_NO_MEMORY;
		return;
	}
	r = dc_validate_stream(dc, st);
	if (r == DC_OK && c->s != NULL) {
		p = build_plane(b, c->s);
		ctx = dc_state_create_copy(dc->current_state);
		/* a mode change replaces the link's stream; the other head's stays in the copy */
		for (uint32 i = 0; ctx != NULL && i < ctx->stream_count; i++)
			if (ctx->streams[i]->link == dc->links[c->conn]) {
				struct dc_stream_state *old = ctx->streams[i];

				dc_state_rem_all_planes_for_stream(dc, old, ctx);
				dc_state_remove_stream(dc, ctx, old);
				break;
			}
		if (p == NULL || ctx == NULL)
			r = DC_ERROR_UNEXPECTED;
		else if ((r = dc_state_add_stream(dc, ctx, st)) == DC_OK) {
			if (!dc_state_add_plane(dc, st, p, ctx))
				r = DC_FAIL_ATTACH_SURFACES;
			else
				r = dc_validate_global_state(dc, ctx, DC_VALIDATE_MODE_AND_PROGRAMMING);
		}
		if (r == DC_OK) {
			h = dml_hash(dc, ctx);
			if (b->dml_runs++ == 0)
				b->dml_hash = h;
			else if (h != b->dml_hash)
				b->dml_mismatch++;
		}
	}
	/* the storm loop runs hundreds: the first run, failures and the first mismatches only */
	if (r != DC_OK || b->dml_runs <= 1 || (h != b->dml_hash && b->dml_mismatch <= 4))
		b->dm.ops->log("validate: link %u %ux%u %u kHz signal %s: %s%s; DML hash 0x%08x (run %u,"
			" first 0x%08x, mismatches %u) dispclk %d dppclk %d dcfclk %d kHz\n", c->conn,
			c->m->hdisplay, c->m->vdisplay, c->m->clock_khz, signal_name(st->signal),
			dc_status_to_str(r), c->s != NULL ? " (with plane)" : "", h, b->dml_runs,
			b->dml_hash, b->dml_mismatch, ctx != NULL ? ctx->bw_ctx.bw.dcn.clk.dispclk_khz : 0,
			ctx != NULL ? ctx->bw_ctx.bw.dcn.clk.dppclk_khz : 0,
			ctx != NULL ? ctx->bw_ctx.bw.dcn.clk.dcfclk_khz : 0);
	dc_state_release(ctx);
	if (p != NULL)
		dc_plane_state_release(p);
	dc_stream_release(st);
	c->st = r == DC_OK ? B_OK : B_BAD_VALUE;
}

static status_t dcb_validate_mode(struct dcn_backend *b, uint32 conn, const dcn_mode *m,
	const dcn_surface *s)
{
	struct mcall c = { .conn = conn, .m = m, .s = s };

	return on_worker(b, do_validate, &c);
}

/*
 * P1d.1 instrumentation: the hardware-sequencer steps that would blank the
 * pipe on the full path (plan 2.2, 2.4) are wrapped to log each call; the
 * wrapper always calls through (what reaches the hardware is the host gate's
 * business). Installed once, on this dc's own copies of the tables.
 */
static struct {
	void (*accel)(struct dc *, struct dc_state *);
	void (*init_pipes)(struct dc *, struct dc_state *);
	enum dc_status (*timing)(struct pipe_ctx *, struct dc_state *, struct dc *);
	void (*tmds)(struct dc_link *, const struct link_resource *, enum signal_type,
		enum clock_source_id, enum dc_color_depth, uint32_t);
	void (*stream)(struct pipe_ctx *);
	void (*unblank)(struct pipe_ctx *, struct dc_link_settings *);
	void (*resync)(struct dce_hwseq *, struct dc *, struct dc_state *, unsigned int);
	void (*clocks)(struct clk_mgr *, struct dc_state *, bool);
} sOrig;
enum { H_ACCEL, H_INIT_PIPES, H_TIMING, H_TMDS, H_STREAM, H_UNBLANK, H_RESYNC, H_CLOCKS, H_COUNT };
static const char *const kHookName[H_COUNT] = { "enable_accelerated_mode", "init_pipes",
	"enable_stream_timing", "enable_tmds_link_output", "enable_stream", "unblank_stream",
	"resync_fifo_dccg_dio", "update_clocks_lower" };
static uint32 sHookCalls[H_COUNT];
static bool sAdopting;	/* an ADOPT dc_commit_streams is running */

static void hook_log(int h, int otg)
{
	sHookCalls[h]++;
	sOps->log("hook: %s called (otg/pipe %d, call %u)\n", kHookName[h], otg, sHookCalls[h]);
}

static int otg_of(const struct pipe_ctx *p)
{
	return p != NULL && p->stream_res.tg != NULL ? p->stream_res.tg->inst : -1;
}

static void w_accel(struct dc *dc, struct dc_state *ctx)
{
	uint32 n = 0;

	for (uint32 i = 0; i < ctx->stream_count; i++)
		n += ctx->streams[i]->apply_seamless_boot_optimization;
	hook_log(H_ACCEL, -1);
	if (sAdopting && n == 0) {	/* never fall back to the full path */
		sOps->log("hook: enable_accelerated_mode: ADOPT but no seamless stream: not called;"
			" host told to refuse every further write\n");
		stage(sOps, dm_lite_from_ctx(dc->ctx)->host, DCN_STAGE_ABORT);
		return;
	}
	sOps->log("hook: enable_accelerated_mode: %u of %u streams seamless -> power_down_all_hw_blocks"
		" %s\n", n, ctx->stream_count, n != 0 ? "skipped" : "RUNS (encoders, OTGs, clock sources off)");
	sOrig.accel(dc, ctx);
}

static void w_init_pipes(struct dc *dc, struct dc_state *ctx)
{
	hook_log(H_INIT_PIPES, -1);
	sOrig.init_pipes(dc, ctx);
}

static enum dc_status w_timing(struct pipe_ctx *p, struct dc_state *ctx, struct dc *dc)
{
	hook_log(H_TIMING, otg_of(p));
	return sOrig.timing(p, ctx, dc);
}

static void w_tmds(struct dc_link *l, const struct link_resource *r, enum signal_type s,
	enum clock_source_id c, enum dc_color_depth d, uint32_t clk)
{
	hook_log(H_TMDS, -1);
	sOrig.tmds(l, r, s, c, d, clk);
}

static void w_stream(struct pipe_ctx *p)
{
	hook_log(H_STREAM, otg_of(p));
	sOrig.stream(p);
}

static void w_unblank(struct pipe_ctx *p, struct dc_link_settings *ls)
{
	hook_log(H_UNBLANK, otg_of(p));
	sOrig.unblank(p, ls);
}

static void w_resync(struct dce_hwseq *hws, struct dc *dc, struct dc_state *ctx, unsigned int i)
{
	hook_log(H_RESYNC, (int)i);
	sOrig.resync(hws, dc, ctx, i);
}

/*
 * P3.1d: with no display left (dcn314_get_active_display_cnt_wa 0: no stream, and the DIG BE
 * the DMCUB's TRANSMITTER disable turned off) a safe-to-lower update_clocks sends SMU
 * SetDisplayIdleOptimizations 0x12 = 7 (DF requests off, PHY refclk off, S0i2 ready), which
 * GATE_MODESET refuses; a dry plan never sees it (the DMCUB runs no command, the DIG stays on).
 * "Already in LOW_POWER" makes dcn314_update_clocks skip it, whatever the DIG reads; the old
 * state back keeps the next raise from sending 0x12 = 0. Every other message is unchanged.
 * shortcut: a faked DC soft state (as decision 20), until display idle power states are supported
 */
static void w_clocks(struct clk_mgr *cm, struct dc_state *ctx, bool safe_to_lower)
{
	enum dcn_pwr_state was = cm->clks.pwr_state;

	if (!safe_to_lower) {
		sOrig.clocks(cm, ctx, false);
		return;
	}
	hook_log(H_CLOCKS, -1);
	cm->clks.pwr_state = DCN_PWR_STATE_LOW_POWER;
	sOrig.clocks(cm, ctx, true);
	cm->clks.pwr_state = was;
}

static void hooks_install(struct dc *dc)
{
	if (sOrig.accel != NULL || dc->hwss.enable_accelerated_mode == NULL)
		return;
	sOrig.accel = dc->hwss.enable_accelerated_mode;
	dc->hwss.enable_accelerated_mode = w_accel;
	sOrig.init_pipes = dc->hwseq->funcs.init_pipes;
	if (sOrig.init_pipes != NULL)
		dc->hwseq->funcs.init_pipes = w_init_pipes;
	sOrig.timing = dc->hwseq->funcs.enable_stream_timing;
	if (sOrig.timing != NULL)
		dc->hwseq->funcs.enable_stream_timing = w_timing;
	sOrig.tmds = dc->hwss.enable_tmds_link_output;
	if (sOrig.tmds != NULL)
		dc->hwss.enable_tmds_link_output = w_tmds;
	sOrig.stream = dc->hwss.enable_stream;
	if (sOrig.stream != NULL)
		dc->hwss.enable_stream = w_stream;
	sOrig.unblank = dc->hwss.unblank_stream;
	if (sOrig.unblank != NULL)
		dc->hwss.unblank_stream = w_unblank;
	sOrig.resync = dc->hwseq->funcs.resync_fifo_dccg_dio;
	if (sOrig.resync != NULL)
		dc->hwseq->funcs.resync_fifo_dccg_dio = w_resync;
	/* dcn314_funcs is DC's one static table (one dc per load, as the guard above) */
	sOrig.clocks = dc->clk_mgr != NULL ? dc->clk_mgr->funcs->update_clocks : NULL;
	if (sOrig.clocks != NULL)
		dc->clk_mgr->funcs->update_clocks = w_clocks;
}

/*
 * Plan 2.3 step 2: the OTG behind the link's enabled DIG runs exactly the
 * stream's timing (the comparison of dc_validate_boot_timing, dc.c:1949-2011,
 * without its eDP-only and preferred-engine tests, plan 2.1).
 */
static bool live_timing_matches(struct dc *dc, struct dc_link *link, const struct dc_crtc_timing *t)
{
	struct dc_crtc_timing hw = { 0 };
	struct link_encoder *le = link->link_enc;
	struct timing_generator *tg;
	unsigned int fe, tg_inst = ~0u;
	bool ok;

	if (le == NULL || !le->funcs->is_dig_enabled(le)) {
		sOps->log("set_mode: adopt refused: link %u DIG not enabled\n", link->link_index);
		return false;
	}
	fe = le->funcs->get_dig_frontend(le);
	for (unsigned int i = 0; i < dc->res_pool->stream_enc_count; i++)
		if (dc->res_pool->stream_enc[i]->id == (enum engine_id)fe)
			tg_inst = dc->res_pool->stream_enc[i]->funcs->dig_source_otg(dc->res_pool->stream_enc[i]);
	if (tg_inst >= dc->res_pool->timing_generator_count) {
		sOps->log("set_mode: adopt refused: no OTG behind DIG FE %u\n", fe);
		return false;
	}
	tg = dc->res_pool->timing_generators[tg_inst];
	if (tg->funcs->get_hw_timing == NULL || !tg->funcs->get_hw_timing(tg, &hw)) {
		sOps->log("set_mode: adopt refused: OTG%u get_hw_timing failed\n", tg_inst);
		return false;
	}
	ok = t->h_total == hw.h_total && t->h_border_left == hw.h_border_left
		&& t->h_addressable == hw.h_addressable && t->h_border_right == hw.h_border_right
		&& t->h_front_porch == hw.h_front_porch && t->h_sync_width == hw.h_sync_width
		&& t->v_total == hw.v_total && t->v_border_top == hw.v_border_top
		&& t->v_addressable == hw.v_addressable && t->v_border_bottom == hw.v_border_bottom
		&& t->v_front_porch == hw.v_front_porch && t->v_sync_width == hw.v_sync_width;
	sOps->log("set_mode: live OTG%u (DIG FE %u, preferred_engine %d): %ux%u total %ux%u fp %u/%u"
		" sync %u/%u; stream %ux%u total %ux%u fp %u/%u sync %u/%u pol h%u v%u: %s\n", tg_inst,
		fe, (int)le->preferred_engine, hw.h_addressable, hw.v_addressable, hw.h_total,
		hw.v_total, hw.h_front_porch, hw.v_front_porch, hw.h_sync_width, hw.v_sync_width,
		t->h_addressable, t->v_addressable, t->h_total, t->v_total, t->h_front_porch,
		t->v_front_porch, t->h_sync_width, t->v_sync_width, t->flags.HSYNC_POSITIVE_POLARITY,
		t->flags.VSYNC_POSITIVE_POLARITY, ok ? "MATCH" : "MISMATCH (adopt refused)");
	return ok;
}

static void log_pipes(struct dcn_backend *b, const char *when)
{
	struct dc *dc = b->dc;

	for (uint32 i = 0; i < dc->res_pool->pipe_count; i++) {
		struct pipe_ctx *p = &dc->current_state->res_ctx.pipe_ctx[i];

		if (p->stream == NULL)
			continue;
		sOps->log("%s: pipe %u stream %s otg %d stream_enc %d hubp %d plane %s seamless %d\n",
			when, i, p->stream == b->head[0].stream || p->stream == b->head[1].stream
				? "ours" : "other", otg_of(p),
			p->stream_res.stream_enc != NULL ? (int)p->stream_res.stream_enc->id : -1,
			p->plane_res.hubp != NULL ? (int)p->plane_res.hubp->inst : -1,
			p->plane_state != NULL ? "yes" : "no", p->stream->apply_seamless_boot_optimization);
	}
}

/* head 0: the adopted link (or the first commit's); head 1: any other */
static int head_of(struct dcn_backend *b, uint32 conn)
{
	return b->head[0].stream == NULL || b->head[0].conn == conn ? 0 : 1;
}

/*
 * plan 2.3 steps 1-6, then OTG CRC on (5.3). ADOPT once per boot (head 0).
 * Otherwise (P2b plan 2.4) a new stream every time, because DC skips a commit
 * of the stream list it already has; the other head's live stream is listed
 * by its own pointer so DC keeps its pipe. The old stream and plane are
 * released only after DC took the new one.
 */
static void do_set_mode(void *arg)
{
	struct mcall *c = arg;
	struct dcn_backend *b = c->b;
	struct dc *dc = b->dc;
	struct dc_link *link = dc->links[c->conn];
	int h = head_of(b, c->conn);
	struct head *hd = &b->head[h], *other = &b->head[!h];
	struct dc_stream_state *st, *list[2];
	struct dc_commit_streams_params cp = { 0 };
	struct dc_surface_update su = { 0 };
	enum dc_status r;
	bigtime_t t0;
	bool ok;

	c->st = B_NO_INIT;
	if (link->local_sink == NULL)
		return;
	if (((c->flags & DCN_SETMODE_ADOPT) && hd->stream != NULL)
		|| (h == 1 && hd->stream != NULL && hd->conn != c->conn)) {
		c->st = B_BUSY;
		return;
	}
	p1d_knobs(dc);
	hooks_install(dc);
	st = build_stream(link->local_sink, c->m);
	if (st == NULL) {
		c->st = B_NO_MEMORY;
		return;
	}
	if (c->flags & DCN_SETMODE_ADOPT) {
		if (!live_timing_matches(dc, link, &st->timing)) {
			dc_stream_release(st);
			c->st = B_BUSY;
			return;
		}
		/* public field; mark_seamless_boot_stream keeps it (dc_resource.c:4229) */
		st->apply_seamless_boot_optimization = true;
	}
	sOps->log("set_mode: link %u stream signal %s %ux%u %u kHz, seamless flag %d (%s)\n",
		c->conn, signal_name(st->signal), c->m->hdisplay, c->m->vdisplay, c->m->clock_khz,
		st->apply_seamless_boot_optimization,
		c->flags & DCN_SETMODE_ADOPT ? "set by the backend" : "not set: full path");
	if (h == 1 && other->stream != NULL)	/* the lit stream first, unchanged */
		list[cp.stream_count++] = other->stream;
	list[cp.stream_count++] = st;
	if (h == 0 && other->stream != NULL)
		list[cp.stream_count++] = other->stream;
	cp.streams = list;
	cp.power_source = DC_POWER_SOURCE_AC;
	/*
	 * P2b.6 (decision 1b): this commit's no-plane context makes DC's optimize_bandwidth send
	 * AllowZstatesEntry 0x700 (decide_zstate_support: 0 planes -> ALLOW), which the gate
	 * refuses. "Already allowed" makes dcn314_update_clocks skip it; the plane add then sends
	 * DISALLOW (0x15/0). shortcut: a faked DC soft state, until Z-states are supported
	 */
	if (h == 0 && !(c->flags & DCN_SETMODE_ADOPT) && dc->clk_mgr != NULL) {
		sOps->log("set_mode: head 0: clk_mgr zstate %d -> ALLOW (soft state only: no"
			" AllowZstatesEntry 0x700 from the no-plane commit)\n", dc->clk_mgr->clks.zstate_support);
		dc->clk_mgr->clks.zstate_support = DCN_ZSTATE_SUPPORT_ALLOW;
	}
	t0 = sOps->now_ns();
	sAdopting = (c->flags & DCN_SETMODE_ADOPT) != 0;
	r = dc_commit_streams(dc, &cp);
	sAdopting = false;
	sOps->log("set_mode: dc_commit_streams -> %s after %lld us; seamless flag after commit %d;"
		" bios is_accelerated_mode %d\n", dc_status_to_str(r),
		(long long)(sOps->now_ns() - t0) / 1000, st->apply_seamless_boot_optimization,
		dc->ctx->dc_bios->funcs->is_accelerated_mode(dc->ctx->dc_bios));
	log_pipes(b, "set_mode: after commit");
	if (r != DC_OK) {
		dc_stream_release(st);
		c->st = B_ERROR;
		return;
	}
	if (hd->plane != NULL)	/* left DC's state with the old stream */
		dc_plane_state_release(hd->plane);
	if (hd->stream != NULL)
		dc_stream_release(hd->stream);
	hd->plane = NULL;
	hd->stream = st;
	hd->conn = c->conn;
	if ((c->flags & DCN_SETMODE_ADOPT) && !st->apply_seamless_boot_optimization) {
		sOps->log("set_mode: ADOPT: seamless flag lost in dc_commit_streams; stop\n");
		c->st = B_ERROR;
		return;
	}
	/* R5: DC picks the pipe; head n must be on OTGn or the verify and gate scope are wrong */
	if (!(c->flags & DCN_SETMODE_ADOPT) && st->out.otg_offset != h) {
		sOps->log("set_mode: head %d stream on OTG%u, not OTG%d; stop\n", h, st->out.otg_offset, h);
		c->st = B_ERROR;
		return;
	}
	if (c->s != NULL) {
		stage(sOps, b->dm.host, DCN_STAGE_PLANE);
		hd->plane = build_plane(b, c->s);
		if (hd->plane == NULL) {
			c->st = B_NO_MEMORY;
			return;
		}
		/* plane count 0 -> 1 makes this a full update (plan 2.3 step 5) */
		su.surface = hd->plane;
		t0 = sOps->now_ns();
		ok = dc_update_planes_and_stream(dc, &su, 1, st, NULL);
		sOps->log("set_mode: plane add (MC 0x%llx pitch %d px) -> %d after %lld us; seamless flag"
			" now %d, optimized_required %d\n",
			(unsigned long long)hd->plane->address.grph.addr.quad_part,
			hd->plane->plane_size.surface_pitch, ok, (long long)(sOps->now_ns() - t0) / 1000,
			st->apply_seamless_boot_optimization, dc->optimized_required);
		log_pipes(b, "set_mode: after plane");
		dc_post_update_surfaces_to_stream(dc);	/* plan 2.3 step 6: optimize_bandwidth */
		sOps->log("set_mode: dc_post_update_surfaces_to_stream done; optimized_required %d\n",
			dc->optimized_required);
		if (!ok) {
			c->st = B_ERROR;
			return;
		}
	}
	if (c->s == NULL || (c->flags & DCN_SETMODE_NO_CRC)) {	/* commit only (P1d.2) or production: no CRC */
		c->st = B_OK;
		return;
	}
	ok = dc_stream_configure_crc(dc, st, NULL, true, true, 0, true, CRC_POLY_MODE_16);
	sOps->log("set_mode: OTG CRC continuous -> %d\n", ok);
	c->st = B_OK;
}

static status_t dcb_set_mode(struct dcn_backend *b, uint32 conn, const dcn_mode *m,
	const dcn_surface *s, uint32 flags)
{
	struct mcall c = { .conn = conn, .m = m, .s = s, .flags = flags };

	return on_worker(b, do_set_mode, &c);
}

/* plan 5.3: an address-only (fast) update; at vsync unless DCN_FLIP_IMMEDIATE */
static void do_flip(void *arg)
{
	struct mcall *c = arg;
	struct dcn_backend *b = c->b;
	struct dc_flip_addrs fa;
	struct dc_surface_update su = { 0 };
	bool ok;

	struct head *hd = &b->head[c->crtc];

	memset(&fa, 0, sizeof(fa));
	fa.address = hd->plane->address;
	fa.address.grph.addr.quad_part = b->dm.ops->fb_mc_base + c->s->carve_offset;
	fa.flip_immediate = (c->flags & DCN_FLIP_IMMEDIATE) != 0;
	su.surface = hd->plane;
	su.flip_addr = &fa;
	ok = dc_update_planes_and_stream(b->dc, &su, 1, hd->stream, NULL);
	if (!ok)	/* P1d.4 flips 60/s: no line per flip */
		sOps->log("flip: to MC 0x%llx %s FAILED\n",
			(unsigned long long)fa.address.grph.addr.quad_part,
			fa.flip_immediate ? "immediate" : "at vsync");
	c->st = ok ? B_OK : B_ERROR;
}

static status_t dcb_set_surface(struct dcn_backend *b, uint32 crtc, const dcn_surface *s,
	uint32 flags)
{
	struct dc_plane_state *p = crtc < 2 ? b->head[crtc].plane : NULL;
	struct mcall c = { .conn = p != NULL ? b->head[crtc].conn : 0, .s = s, .flags = flags,
		.crtc = crtc };

	if (p == NULL)
		return B_NO_INIT;
	if ((int)s->width != p->plane_size.surface_size.width
		|| (int)s->height != p->plane_size.surface_size.height
		|| (int)(s->pitch_bytes / 4) != p->plane_size.surface_pitch)
		return B_BAD_VALUE;	/* a flip changes the address only */
	return on_worker(b, do_flip, &c);
}

static void do_flip_status(void *arg)
{
	struct mcall *c = arg;
	struct dc_plane_state *plane = c->b->head[c->crtc].plane;
	const struct dc_plane_status *ps = dc_plane_get_status(plane,
		(union dc_plane_status_update_flags){ .bits.address = 1 });

	if (ps == NULL)
		return;
	*c->pending = ps->is_flip_pending;
	/* DC sets current_address only once a flip has latched; 0 before that */
	*c->addr = ps->current_address.grph.addr.quad_part >= c->b->dm.ops->fb_mc_base
		? ps->current_address.grph.addr.quad_part - c->b->dm.ops->fb_mc_base : ~0ull;
	c->st = B_OK;
	for (uint32 i = 0; i < c->b->dc->res_pool->pipe_count; i++) {
		const struct pipe_ctx *p = &c->b->dc->current_state->res_ctx.pipe_ctx[i];

		if (p->plane_state == plane && p->plane_res.hubp != NULL
			&& p->plane_res.hubp->power_gated)
			c->st = B_NOT_ALLOWED;
	}
}

static status_t dcb_flip_status(struct dcn_backend *b, uint32 crtc, uint64 *addr, bool *pending)
{
	struct mcall c = { .addr = addr, .pending = pending, .crtc = crtc };

	if (crtc >= 2 || b->head[crtc].plane == NULL)
		return B_NO_INIT;
	c.conn = b->head[crtc].conn;
	return on_worker(b, do_flip_status, &c);
}

static void do_vblank(void *arg)
{
	struct mcall *c = arg;

	*c->count = dc_stream_get_vblank_counter(c->b->head[c->crtc].stream);
	*c->addr = (uint64)c->b->dm.ops->now_ns();
	c->st = B_OK;
}

static status_t dcb_get_vblank(struct dcn_backend *b, uint32 crtc, uint64 *count, uint64 *ts)
{
	struct mcall c = { .count = count, .addr = ts, .crtc = crtc };

	if (crtc >= 2 || b->head[crtc].stream == NULL)
		return B_NO_INIT;
	c.conn = b->head[crtc].conn;
	return on_worker(b, do_vblank, &c);
}

/* P2c plan 1.2: DC's lower cursor calls on the worker; the host's GATE_CURSOR sees every write */
static void do_cursor_attr(void *arg)
{
	struct mcall *c = arg;
	struct head *hd = &c->b->head[c->crtc];
	struct dc_cursor_attributes a;

	memset(&a, 0, sizeof(a));
	a.address.quad_part = c->b->dm.ops->fb_mc_base + c->cur_off;
	a.pitch = c->cur_pitch;
	a.width = c->cur_w;
	a.height = c->cur_h;
	a.color_format = CURSOR_MODE_COLOR_PRE_MULTIPLIED_ALPHA;
	a.rotation_angle = ROTATION_ANGLE_0;
	c->st = B_BAD_VALUE;
	if (!dc_stream_set_cursor_attributes(hd->stream, &a))
		return;
	program_cursor_attributes(c->b->dc, hd->stream);
	/* a front-end rebuild reprograms a stream's cursor when it has an address (dcn10_hwseq.c
	 * :3168): the host's quiesce/rearm owns the cursor across a modeset (plan 2.4) */
	hd->stream->cursor_attributes.address.quad_part = 0;
	hd->hot_x = c->cur_hx;
	hd->hot_y = c->cur_hy;
	c->st = B_OK;
}

static void do_cursor_pos(void *arg)
{
	struct mcall *c = arg;
	struct head *hd = &c->b->head[c->crtc];
	struct dc_cursor_position p;

	memset(&p, 0, sizeof(p));
	p.x = c->cur_x;
	p.y = c->cur_y;
	p.x_hotspot = hd->hot_x;
	p.y_hotspot = hd->hot_y;
	p.enable = c->cur_show;
	c->st = B_BAD_VALUE;
	if (!dc_stream_set_cursor_position(hd->stream, &p))
		return;
	program_cursor_position(c->b->dc, hd->stream);
	c->st = B_OK;
}

static status_t dcb_cursor_attr(struct dcn_backend *b, uint32 crtc, uint64 offset, uint32 w,
	uint32 h, uint32 pitch, uint32 hot_x, uint32 hot_y, uint32 format)
{
	struct mcall c = { .crtc = crtc, .cur_off = offset, .cur_w = w, .cur_h = h,
		.cur_pitch = pitch, .cur_hx = hot_x, .cur_hy = hot_y };

	if (crtc >= 2 || b->head[crtc].stream == NULL || b->head[crtc].plane == NULL)
		return B_NO_INIT;
	if (format != DCN_CURSOR_PREMUL)
		return B_BAD_VALUE;
	c.conn = b->head[crtc].conn;
	return on_worker(b, do_cursor_attr, &c);
}

static status_t dcb_cursor_pos(struct dcn_backend *b, uint32 crtc, int32 x, int32 y, bool show)
{
	struct mcall c = { .crtc = crtc, .cur_x = x, .cur_y = y, .cur_show = show };

	if (crtc >= 2 || b->head[crtc].stream == NULL || b->head[crtc].plane == NULL)
		return B_NO_INIT;
	/* P2c.3 (the dev command cursor at): DC folds a negative position into the hotspot; down to
	 * -128 the folded hotspot stays <= 255 (hotspot <= 127), the 8-bit HOT_SPOT field */
	if (x < -128 || y < -128)
		return B_BAD_VALUE;
	c.conn = b->head[crtc].conn;
	return on_worker(b, do_cursor_pos, &c);
}

/* state summary for the report (P1c.1b exit criteria, plan 8 table) */
static status_t dcb_dump(struct dcn_backend *b, char *buf, size_t len)
{
	size_t n = 0;
	struct dc *dc = b->dc;

#define P(...) do { if (n < len) n += snprintf(buf + n, len - n, __VA_ARGS__); } while (0)
	P("dm: reg reads %u writes %u, dm stubs hit %u, atom exec %u, warnings %u\n",
		b->dm.reg_reads, b->dm.reg_writes, b->dm.stub_hits, atom_lite_exec_count(),
		hdcn_warn_count());
	if (b->dmub.sw_up)
		P("dmub: fw 0x%08x bo MC 0x%llx size 0x%x hw_up %d\n", b->dmub.fw_version,
			(unsigned long long)b->dmub.fb_mc, b->dmub.fb_size, b->dmub.hw_up);
	if (dc == NULL) {
		P("dc: not created\n");
		return B_OK;
	}
	P("dc: dce_version %d (DCN_VERSION_3_14 = %d), hw_internal_rev 0x%x, chip 0x%x rev 0x%x\n",
		(int)dc->ctx->dce_version, (int)DCN_VERSION_3_14,
		dc->ctx->asic_id.hw_internal_rev, dc->ctx->asic_id.chip_id,
		dc->ctx->asic_id.pci_revision_id);
	P("dc: caps max_streams %u max_links %u max_audios %u max_planes %u max_cursor %u"
		" i2c %u kHz is_apu %d dmcub_support %d zstate %d ips %d dp_hpo %d\n",
		dc->caps.max_streams, dc->caps.max_links, dc->caps.max_audios, dc->caps.max_planes,
		dc->caps.max_cursor_size, dc->caps.i2c_speed_in_khz, dc->caps.is_apu,
		dc->caps.dmcub_support, dc->caps.zstate_support, dc->caps.ips_support,
		dc->caps.dp_hpo);
	if (dc->res_pool != NULL)
		P("dc: res_pool pipes %u stream_enc %u audio %u clk_src %u dpia %u\n",
			dc->res_pool->pipe_count, dc->res_pool->stream_enc_count,
			dc->res_pool->audio_count, dc->res_pool->clk_src_count,
			dc->res_pool->usb4_dpia_count);
	if (dc->clk_mgr != NULL) {
		struct clk_mgr_internal *ci = TO_CLK_MGR_INTERNAL(dc->clk_mgr);

		P("dc: clk_mgr smu_present %d smu_ver 0x%x dprefclk %d kHz dentist_vco %d kHz\n",
			ci->smu_present, ci->smu_ver, dc->clk_mgr->dprefclk_khz,
			dc->clk_mgr->dentist_vco_freq_khz);
	}
	if (dc->ctx->dc_bios != NULL) {
		struct dc_bios *bios = dc->ctx->dc_bios;

		if (bios->fw_info_valid)
			P("vbios: crystal %u kHz, display engine pll %u kHz, max pixel clock %u kHz,"
				" smu_gpu_pll %u kHz\n", bios->fw_info.pll_info.crystal_frequency,
				bios->fw_info.default_display_engine_pll_frequency,
				bios->fw_info.max_pixel_clock, bios->fw_info.smu_gpu_pll_output_freq);
		if (bios->integrated_info != NULL)
			P("vbios: integrated_info memory_type %u\n", bios->integrated_info->memory_type);
	}
	for (uint32 i = 0; i < dc->link_count; i++) {
		struct dc_link *l = dc->links[i];

		P("link %u: signal %s, connector object id 0x%x enum %u type %u, ddc_hw_inst %d,"
			" hpd irq %d, link_enc_hw_inst %u, internal %d\n", i,
			signal_name(l->connector_signal), l->link_id.id, l->link_id.enum_id,
			l->link_id.type, (int)l->ddc_hw_inst, (int)l->irq_source_hpd,
			l->link_enc_hw_inst, l->is_internal_display);
	}
	if (b->dml_runs != 0)
		P("p1d: DML validate runs %u, first hash 0x%08x, mismatches %u\n", b->dml_runs,
			b->dml_hash, b->dml_mismatch);
	for (int h = 0; h < 2; h++) {
		const struct head *hd = &b->head[h];

		if (hd->stream != NULL)
			P("p1d: %sstream link %u signal %s seamless %d, plane %s MC 0x%llx, optimized_required"
				" %d\n", h ? "head 1 " : "", hd->conn, signal_name(hd->stream->signal),
				hd->stream->apply_seamless_boot_optimization, hd->plane != NULL ? "yes" : "no",
				hd->plane != NULL ? (unsigned long long)hd->plane->address.grph.addr.quad_part
					: 0ull, dc->optimized_required);
	}
	uint32_t blocks, areas;

	hdcn_alloc_counts(&blocks, &areas);
	P("p2b: live allocations %u (own areas %u)", blocks, areas);
	if (dc->current_state != NULL) {
		P(", current_state streams %u", dc->current_state->stream_count);
		for (int i = 0; i < dc->current_state->stream_count; i++)
			P(", stream %d refs %u planes %d", i,
				kref_read(&dc->current_state->streams[i]->refcount),
				dc->current_state->stream_status[i].plane_count);
	}
	P("\n");
	if (sOrig.accel != NULL)
		for (int i = 0; i < H_COUNT; i++)
			P("p1d: hook %s called %u\n", kHookName[i], sHookCalls[i]);
#undef P
	return B_OK;
}

/* P2b plan 2.4 stream-off: commit the other head's stream alone, then release this one's */
static void do_stream_off(void *arg)
{
	struct mcall *c = arg;
	struct dcn_backend *b = c->b;
	int h = head_of(b, c->conn);
	struct head *hd = &b->head[h], *other = &b->head[!h];
	struct dc_commit_streams_params cp = { 0 };
	enum dc_status r;
	bigtime_t t0 = sOps->now_ns();

	c->st = B_NO_INIT;
	if (hd->stream == NULL || hd->conn != c->conn)
		return;
	cp.streams = &other->stream;
	cp.stream_count = other->stream != NULL;
	cp.power_source = DC_POWER_SOURCE_AC;
	r = dc_commit_streams(b->dc, &cp);
	sOps->log("stream-off: head %d link %u: dc_commit_streams (%u stream left) -> %s after %lld us\n",
		h, c->conn, cp.stream_count, dc_status_to_str(r), (long long)(sOps->now_ns() - t0) / 1000);
	log_pipes(b, "stream-off: after commit");
	if (r != DC_OK) {
		c->st = B_ERROR;
		return;
	}
	if (hd->plane != NULL)
		dc_plane_state_release(hd->plane);
	dc_stream_release(hd->stream);
	hd->plane = NULL;
	hd->stream = NULL;
	c->st = B_OK;
	/* P3.1a R3: the remaining head stays on its OTG (dc_commit_streams refreshes otg_offset) */
	if (other->stream != NULL && other->stream->out.otg_offset != !h) {
		sOps->log("stream-off: head %d stream now on OTG%u, not OTG%d; stop\n", !h,
			other->stream->out.otg_offset, !h);
		c->st = B_ERROR;
	}
}

/* shortcut: OFF is stream-off; ON is a modeset (DPMS proper is P2b.11) */
static status_t dcb_set_dpms(struct dcn_backend *b, uint32 conn, uint32 mode)
{
	struct mcall c = { .conn = conn };

	return mode == DCN_DPMS_OFF ? on_worker(b, do_stream_off, &c) : B_UNSUPPORTED;
}

/* later */
/* pipe crtc: optc1_clear_optc_underflow and hubp2_clear_underflow on DCN 3.1.4 */
static void do_clear_underflow(void *arg)
{
	struct mcall *c = arg;
	const struct resource_pool *rp = c->b->dc->res_pool;
	struct timing_generator *tg;
	struct hubp *hubp;

	c->st = B_BAD_INDEX;
	if (c->crtc >= rp->timing_generator_count || c->crtc >= rp->pipe_count)
		return;
	tg = rp->timing_generators[c->crtc];
	hubp = rp->hubps[c->crtc];
	c->st = B_UNSUPPORTED;
	if (tg->funcs->clear_optc_underflow == NULL || hubp->funcs->hubp_clear_underflow == NULL)
		return;
	tg->funcs->clear_optc_underflow(tg);
	hubp->funcs->hubp_clear_underflow(hubp);
	/*
	 * HUBP_UNDERFLOW_CLEAR does not self-clear (0.1.0-8 trace: 0xee3c reads back 0x800f0012
	 * and later RMWs keep bit 31), Linux never writes it back; release it, as a pulse.
	 * OPTC_UNDERFLOW_CLEAR does self-clear (seq 428 wrote 0x1000, seq 3978 read old 0x400).
	 */
	struct dcn20_hubp *hubp2 = TO_DCN20_HUBP(hubp);
	generic_reg_update_ex(hubp->ctx, hubp2->hubp_regs->DCHUBP_CNTL, 1,
		hubp2->hubp_shift->HUBP_UNDERFLOW_CLEAR, hubp2->hubp_mask->HUBP_UNDERFLOW_CLEAR, 0);
	c->st = B_OK;
}

static status_t dcb_clear_underflow(struct dcn_backend *b, uint32 crtc)
{
	struct mcall c = { .crtc = crtc };

	return on_worker(b, do_clear_underflow, &c);
}

static status_t dcb_set_backlight(struct dcn_backend *b, uint32 conn, uint32 level)
{
	return B_UNSUPPORTED;
}
static status_t dcb_poll_events(struct dcn_backend *b, dcn_event *out, uint32 max, uint32 *n)
{
	*n = 0;
	return B_OK;
}
static status_t dcb_suspend(struct dcn_backend *b)
{
	return B_UNSUPPORTED;
}
static status_t dcb_resume(struct dcn_backend *b)
{
	return B_UNSUPPORTED;
}

const dcn_backend_ops dcn_backend_dc = {
	.abi = DCN_BACKEND_ABI,
	.name = "dc",
	.create = dcb_create,
	.destroy = dcb_destroy,
	.adopt_boot = dcb_adopt_boot,
	.connector_count = dcb_connector_count,
	.connector_info = dcb_connector_info,
	.detect = dcb_detect,
	.read_edid = dcb_read_edid,
	.validate_mode = dcb_validate_mode,
	.set_mode = dcb_set_mode,
	.set_surface = dcb_set_surface,
	.flip_status = dcb_flip_status,
	.cursor_attr = dcb_cursor_attr,
	.cursor_pos = dcb_cursor_pos,
	.set_dpms = dcb_set_dpms,
	.set_backlight = dcb_set_backlight,
	.get_vblank = dcb_get_vblank,
	.poll_events = dcb_poll_events,
	.suspend = dcb_suspend,
	.resume = dcb_resume,
	.dump = dcb_dump,
	.clear_underflow = dcb_clear_underflow,
};
