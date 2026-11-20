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

#include "dc.h"
#include "dal_asic_id.h"
#include "core_types.h"

struct dcn_backend {
	struct dm_lite dm;
	struct dc_init_data init;
	struct dc *dc;
	status_t status;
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

static status_t dcb_create(const dcn_host_ops *ops, void *host, struct dcn_backend **out)
{
	struct dcn_backend *b = kzalloc_obj(*b);
	status_t st;

	*out = NULL;
	if (b == NULL)
		return B_NO_MEMORY;
	if (dm_lite_init(&b->dm, ops, host) != 0) {
		kfree(b);
		return B_BAD_VALUE;
	}
	/* mirrors amdgpu_dm_init (amdgpu_dm.c:511-597), plan 4.3 */
	b->init.asic_id.chip_family = AMDGPU_FAMILY_GC_11_0_1;
	b->init.asic_id.chip_id = ops->pci_device;
	b->init.asic_id.pci_revision_id = ops->pci_revision;
	/*
	 * Linux: external_rev_id = rev_id + 0x1 (soc21.c, GC 11.0.1), where rev_id
	 * is the NBIO strap, not the PCI revision. P1c.1b prints both (open item).
	 */
	b->init.asic_id.hw_internal_rev = ops->pci_revision + 0x1;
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

	st = ops->run_big_stack(host, do_create, b);
	if (st == B_OK && b->dc == NULL)
		st = B_ERROR;
	if (st != B_OK) {
		ops->log("dc backend: dc_create failed (%d)\n", (int)st);
		atom_lite_destroy(b->dm.adev.mode_info.atom_context);
		kfree(b);
		return st;
	}
	b->dm.dc = b->dc;
	ops->log("dc backend: dc_create ok: dce_version %d, %u links, %u pipes\n",
		(int)b->dc->ctx->dce_version, b->dc->link_count, b->dc->res_pool->pipe_count);
	*out = b;
	return B_OK;
}

static void do_destroy(void *arg)
{
	struct dcn_backend *b = arg;

	dc_destroy(&b->dc);
}

static void dcb_destroy(struct dcn_backend *b)
{
	if (b == NULL)
		return;
	if (b->dc != NULL)
		b->dm.ops->run_big_stack(b->dm.host, do_destroy, b);
	atom_lite_destroy(b->dm.adev.mode_info.atom_context);
	kfree(b);
}

static uint32 dcb_connector_count(struct dcn_backend *b)
{
	return b->dc->link_count;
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

static void do_detect(void *arg)
{
	struct call *c = arg;
	struct dc_link *link = c->b->dc->links[c->conn];
	dcn_connection *out = c->out;

	/* never train the link during detection (plan 8.2, P1c.3) */
	c->b->dc->debug.skip_detection_link_training = true;
	dc_link_detect(link, DETECT_REASON_BOOT);
	out->connected = link->local_sink != NULL;
	out->max_lanes = link->reported_link_cap.lane_count;
	out->max_rate_khz = link->reported_link_cap.link_rate * 27000u;	/* 0.27 Gbps units */
	c->st = B_OK;
}

static status_t dcb_detect(struct dcn_backend *b, uint32 conn, dcn_connection *out)
{
	struct call c = { b, conn, out, B_ERROR };
	status_t st;

	if (conn >= b->dc->link_count)
		return B_BAD_INDEX;
	st = b->dm.ops->run_big_stack(b->dm.host, do_detect, &c);
	return st != B_OK ? st : c.st;
}

static status_t dcb_read_edid(struct dcn_backend *b, uint32 conn, uint8 *buf, size_t *len)
{
	struct dc_sink *sink;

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

static status_t dcb_dump(struct dcn_backend *b, char *buf, size_t len)
{
	snprintf(buf, len, "dc: %u links, reg reads %u writes %u, dm stubs hit %u,"
		" atom exec %u, warnings %u\n", b->dc->link_count, b->dm.reg_reads,
		b->dm.reg_writes, b->dm.stub_hits, atom_lite_exec_count(), hdcn_warn_count());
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
