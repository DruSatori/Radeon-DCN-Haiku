/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Backend #1 (plan P1c 1.2): dcn_backend_ops on top of Linux DC. Every DC
 * call runs on the host's DC worker (run_big_stack), never on the caller's
 * 16 KiB kernel stack. Stage of each op:
 *   P1c.1b  create (dc_create only, no dc_hardware_init), destroy,
 *           connector_count, connector_info, dump
 *   P1c.3   detect (no link training), read_edid
 *   P1d+    adopt_boot, validate/set_mode, set_surface, flip_status, cursor,
 *           dpms, backlight, vblank, events, suspend/resume: B_UNSUPPORTED
 * Nothing here runs at add-on load in P1c.0; init_driver only proves the
 * table links.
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

struct dcn_backend {
	struct dm_lite dm;
	struct dc_init_data init;
	struct dc *dc;
	struct dmub_host dmub;
	uint32 stop;
	int dmub_status;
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
		&& ops->create_stop != DCN_CREATE_HWINIT)
		return B_UNSUPPORTED;	/* full bring-up is P1d */
	b = kzalloc_obj(*b);
	if (b == NULL)
		return B_NO_MEMORY;
	if (dm_lite_init(&b->dm, ops, host) != 0) {
		kfree(b);
		return B_BAD_VALUE;
	}
	b->stop = ops->create_stop;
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
#undef P
	return B_OK;
}

/* P1d and later */
static status_t dcb_adopt_boot(struct dcn_backend *b, dcn_mode *m, dcn_surface *s, uint32 *c)
{
	return B_UNSUPPORTED;
}
static status_t dcb_validate_mode(struct dcn_backend *b, uint32 conn, const dcn_mode *m,
	const dcn_surface *s)
{
	return B_UNSUPPORTED;
}
static status_t dcb_set_mode(struct dcn_backend *b, uint32 conn, const dcn_mode *m,
	const dcn_surface *s, uint32 flags)
{
	return B_UNSUPPORTED;
}
static status_t dcb_set_surface(struct dcn_backend *b, uint32 crtc, const dcn_surface *s,
	uint32 flags)
{
	return B_UNSUPPORTED;
}
static status_t dcb_flip_status(struct dcn_backend *b, uint32 crtc, uint64 *addr, bool *pending)
{
	return B_UNSUPPORTED;
}
static status_t dcb_set_cursor(struct dcn_backend *b, uint32 crtc, const void *img, int32 x,
	int32 y, bool on)
{
	return B_UNSUPPORTED;
}
static status_t dcb_set_dpms(struct dcn_backend *b, uint32 conn, uint32 mode)
{
	return B_UNSUPPORTED;
}
static status_t dcb_set_backlight(struct dcn_backend *b, uint32 conn, uint32 level)
{
	return B_UNSUPPORTED;
}
static status_t dcb_get_vblank(struct dcn_backend *b, uint32 crtc, uint64 *count, uint64 *ts)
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
	.set_cursor = dcb_set_cursor,
	.set_dpms = dcb_set_dpms,
	.set_backlight = dcb_set_backlight,
	.get_vblank = dcb_get_vblank,
	.poll_events = dcb_poll_events,
	.suspend = dcb_suspend,
	.resume = dcb_resume,
	.dump = dcb_dump,
};
