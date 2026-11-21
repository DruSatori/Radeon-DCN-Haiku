/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * dm-lite: the 44 DM callbacks DC links against (plan P1c 4.2; the list is
 * DC-SHIM-MEASUREMENT.md's undef3.txt). Linux implements them in
 * amdgpu_dm/amdgpu_dm{,_helpers,_services,_dmub}.c on top of DRM; here they
 * sit on DC's own engines (dce_aux, dce_i2c_hw, link_ddc) and on the host
 * ops (register gate, carve-out, clock). Grouping and stage as in the plan:
 *   real in P1c: register access, DMUB execute, GPU memory, DPCD, I2C/EDID,
 *                timing/log (FPU is in fpu.c)
 *   stub:        MST, DSC/panel/test pattern, DPIA (USB4) DMUB AUX/set_config
 * Every stub logs its first call and bumps dm_lite.stub_hits.
 */
#include "dm_lite.h"
#include "atom_lite.h"

#include "dc.h"
#include "dc_dmub_srv.h"
#include "dm_helpers.h"
#include "dce/dce_aux.h"
#include "dce/dce_i2c_hw.h"
#include "link/protocols/link_ddc.h"
#include "core_types.h"

#define EDID_BLOCK		128
#define EDID_DDC_ADDR		0x50
#define DPCD_CHUNK		16	/* DP AUX native transaction limit */

static void stub_hit(const struct dc_context *ctx, const char *fn, bool *once)
{
	if (ctx != NULL)
		dm_lite_from_ctx(ctx)->stub_hits++;
	if (!*once) {
		*once = true;
		hdcn_log(HDCN_WARN, "dm-lite: stub %s called (logged once)\n", fn);
	}
}
#define STUB(ctx) do { static bool __once; stub_hit(ctx, __func__, &__once); } while (0)

/* ---- cgs: DC's indirect register access goes through the same gate ---- */

static uint32_t cgs_rd(struct cgs_device *cgs, unsigned int off)
{
	struct dm_lite *dm = container_of(cgs, struct dm_lite, cgs);

	return dm->ops->rd32(dm->host, off);
}

static void cgs_wr(struct cgs_device *cgs, unsigned int off, uint32_t v)
{
	struct dm_lite *dm = container_of(cgs, struct dm_lite, cgs);

	dm->ops->wr32(dm->host, off, v, "cgs_write_register");
}

static uint32_t cgs_rd_ind(struct cgs_device *cgs, enum cgs_ind_reg space, unsigned int idx)
{
	hdcn_warn(__FILE__, __LINE__, "cgs_read_ind_register (no indirect spaces on DCN)");
	return 0;
}

static void cgs_wr_ind(struct cgs_device *cgs, enum cgs_ind_reg space, unsigned int idx,
	uint32_t v)
{
	hdcn_warn(__FILE__, __LINE__, "cgs_write_ind_register (no indirect spaces on DCN)");
}

static const struct cgs_ops sCgsOps = {
	.read_register = cgs_rd,
	.write_register = cgs_wr,
	.read_ind_register = cgs_rd_ind,
	.write_ind_register = cgs_wr_ind,
};

int dm_lite_init(struct dm_lite *dm, const dcn_host_ops *ops, void *host)
{
	memset(dm, 0, sizeof(*dm));
	dm->ops = ops;
	dm->host = host;
	dm->cgs.ops = &sCgsOps;
	dm->adev.mode_info.atom_context = atom_lite_create(ops->vbios, (uint32_t)ops->vbios_len);
	return dm->adev.mode_info.atom_context != NULL ? 0 : -EINVAL;
}

/* ---- register access (2) ---- */

uint32_t dm_read_reg_func(const struct dc_context *ctx, uint32_t address,
	const char *func_name)
{
	struct dm_lite *dm = dm_lite_from_ctx(ctx);

	dm->reg_reads++;
	return dm->ops->rd32(dm->host, address);
}

void dm_write_reg_func(const struct dc_context *ctx, uint32_t address, uint32_t value,
	const char *func_name)
{
	struct dm_lite *dm = dm_lite_from_ctx(ctx);

	dm->reg_writes++;
	dm->ops->wr32(dm->host, address, value, func_name);
}

/* ---- DMUB (4) ---- */

bool dm_execute_dmub_cmd(const struct dc_context *ctx, union dmub_rb_cmd *cmd,
	enum dm_dmub_wait_type wait_type)
{
	if (ctx->dmub_srv == NULL) {
		hdcn_log(HDCN_ERR, "dm-lite: DMUB command %u before dc_dmub_srv_create\n",
			cmd->cmd_common.header.type);
		return false;
	}
	return dc_dmub_srv_cmd_run(ctx->dmub_srv, cmd, wait_type);
}

bool dm_execute_dmub_cmd_list(const struct dc_context *ctx, unsigned int count,
	union dmub_rb_cmd *cmd, enum dm_dmub_wait_type wait_type)
{
	if (ctx->dmub_srv == NULL) {
		hdcn_log(HDCN_ERR, "dm-lite: DMUB command list before dc_dmub_srv_create\n");
		return false;
	}
	return dc_dmub_srv_cmd_run_list(ctx->dmub_srv, count, cmd, wait_type);
}

/* DPIA (USB4 tunnel) AUX and SET_CONFIG: no USB-C displays before P2 */
int dm_helper_dmub_aux_transfer_sync(struct dc_context *ctx, const struct dc_link *link,
	struct aux_payload *payload, enum aux_return_code_type *operation_result)
{
	STUB(ctx);
	*operation_result = AUX_RET_ERROR_ENGINE_ACQUIRE;
	return -1;
}

int dm_helpers_dmub_set_config_sync(struct dc_context *ctx, const struct dc_link *link,
	struct set_config_cmd_payload *payload, enum set_config_status *operation_result)
{
	STUB(ctx);
	*operation_result = SET_CONFIG_UNKNOWN_ERROR;
	return -1;
}

/* ---- GPU memory (2): carve-out; address is the MC address ---- */

void *dm_helpers_allocate_gpu_mem(struct dc_context *ctx, enum dc_gpu_mem_alloc_type type,
	size_t size, long long *addr)
{
	struct dm_lite *dm = dm_lite_from_ctx(ctx);
	uint64 mc = 0;
	void *p = dm->ops->carve_alloc(dm->host, size, 4096, &mc);

	if (p == NULL) {
		hdcn_log(HDCN_ERR, "dm-lite: carve-out allocation of %zu bytes failed\n", size);
		return NULL;
	}
	memset(p, 0, size);
	*addr = (long long)mc;
	return p;
}

void dm_helpers_free_gpu_mem(struct dc_context *ctx, enum dc_gpu_mem_alloc_type type,
	void *pvMem)
{
	struct dm_lite *dm = dm_lite_from_ctx(ctx);

	if (pvMem != NULL)
		dm->ops->carve_free(dm->host, pvMem);
}

/* ---- DPCD (2): every DPCD access in DC lands here; DC's own AUX engine ---- */

static bool dpcd_xfer(const struct dc_link *link, uint32_t address, uint8_t *data,
	uint32_t size, bool write)
{
	while (size > 0) {
		uint32_t n = size < DPCD_CHUNK ? size : DPCD_CHUNK;
		uint8_t reply = 0;
		struct aux_payload p = {
			.i2c_over_aux = false,
			.write = write,
			.mot = false,
			.address = address,
			.length = n,
			.data = data,
			.reply = &reply,
		};

		/* DC's retry policy (defer, nack, timeout), as drm_dp_dpcd_* has in Linux */
		if (!dce_aux_transfer_with_retries(link->ddc, &p))
			return false;
		address += n;
		data += n;
		size -= n;
	}
	return true;
}

bool dm_helpers_dp_read_dpcd(struct dc_context *ctx, const struct dc_link *link,
	uint32_t address, uint8_t *data, uint32_t size)
{
	return dpcd_xfer(link, address, data, size, false);
}

bool dm_helpers_dp_write_dpcd(struct dc_context *ctx, const struct dc_link *link,
	uint32_t address, const uint8_t *data, uint32_t size)
{
	return dpcd_xfer(link, address, (uint8_t *)data, size, true);
}

/* ---- I2C / EDID (7) ---- */

/* DC's hardware DDC engine; the software bit-bang engine is not linked */
bool dm_helpers_submit_i2c(struct dc_context *ctx, const struct dc_link *link,
	struct i2c_command *cmd)
{
	struct ddc *pin = link->ddc != NULL ? link->ddc->ddc_pin : NULL;
	struct dce_i2c_hw *engine;

	if (pin == NULL || cmd == NULL)
		return false;
	engine = acquire_i2c_hw_engine(link->dc->res_pool, pin);
	if (engine == NULL) {
		hdcn_log(HDCN_ERR, "dm-lite: no DDC engine for link %u\n", link->link_index);
		return false;
	}
	return dce_i2c_submit_command_hw(link->dc->res_pool, pin, cmd, engine);
}

/* Linux leaves this unimplemented too (amdgpu_dm_helpers.c: "TODO") */
bool dm_helpers_submit_i2c_over_aux(struct ddc_service *ddc, uint32_t address,
	uint8_t offset, uint8_t *cmdBuffer, uint32_t len, bool read)
{
	STUB(NULL);
	return false;
}

static bool edid_block_ok(const uint8_t *b)
{
	uint8_t sum = 0;

	for (int i = 0; i < EDID_BLOCK; i++)
		sum += b[i];
	return sum == 0;
}

/*
 * Minimal caps (plan 4.2): identity, name, analog flag, HDMI VSDB presence.
 * Audio descriptors are not parsed (the accelerant parses the EDID itself).
 */
enum dc_edid_status dm_helpers_parse_edid_caps(struct dc_link *link,
	const struct dc_edid *edid, struct dc_edid_caps *caps)
{
	static const uint8_t header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	const uint8_t *e;

	if (edid == NULL || caps == NULL || edid->length < EDID_BLOCK)
		return EDID_BAD_INPUT;
	e = edid->raw_edid;
	if (memcmp(e, header, sizeof(header)) != 0 || !edid_block_ok(e))
		return EDID_BAD_CHECKSUM;

	caps->manufacturer_id = e[8] | e[9] << 8;
	caps->product_id = e[10] | e[11] << 8;
	caps->serial_number = get_unaligned_le32(e + 12);
	caps->manufacture_week = e[16];
	caps->manufacture_year = e[17];
	caps->analog = (e[20] & 0x80) == 0;
	memset(caps->display_name, 0, sizeof(caps->display_name));
	for (int d = 54; d <= 108; d += 18) {
		/* display descriptor tag 0xfc = monitor name, 13 chars, 0x0a-terminated */
		if (e[d] == 0 && e[d + 1] == 0 && e[d + 3] == 0xfc) {
			for (int i = 0; i < 13 && e[d + 5 + i] != 0x0a
				&& i < (int)sizeof(caps->display_name) - 1; i++)
				caps->display_name[i] = e[d + 5 + i];
			break;
		}
	}
	caps->edid_hdmi = false;
	for (uint32_t x = EDID_BLOCK; x + EDID_BLOCK <= edid->length; x += EDID_BLOCK) {
		const uint8_t *c = e + x;
		uint8_t dtd = c[2];

		if (c[0] != 0x02 || !edid_block_ok(c))	/* CTA-861 extension */
			continue;
		for (uint8_t i = 4; i < dtd && i < EDID_BLOCK;) {
			uint8_t tag = c[i] >> 5, len = c[i] & 0x1f;

			/* vendor-specific data block with the HDMI OUI 00-0C-03 */
			if (tag == 3 && len >= 3 && i + 3 < EDID_BLOCK && c[i + 1] == 0x03
				&& c[i + 2] == 0x0c && c[i + 3] == 0x00)
				caps->edid_hdmi = true;
			i += len + 1;
		}
	}
	/* P1d policy (plan 3): without hdmi_mode DC picks SIGNAL_TYPE_DVI_SINGLE_LINK, as the GOP drives it */
	if (caps->edid_hdmi && !dm_lite_from_ctx(link->ctx)->ops->hdmi_mode) {
		caps->edid_hdmi = false;
		dm_lite_from_ctx(link->ctx)->ops->log("dm-lite: link %u: HDMI VSDB present; hdmi_mode off,"
			" edid_hdmi cleared (sink driven as DVI)\n", link->link_index);
	}
	return EDID_OK;
}

enum dc_edid_status dm_helpers_read_local_edid(struct dc_context *ctx,
	struct dc_link *link, struct dc_sink *sink)
{
	uint8_t *buf = sink->dc_edid.raw_edid;
	enum dc_edid_status st = EDID_NO_RESPONSE;

	if (link->ddc == NULL)
		return EDID_NO_RESPONSE;
	if (link->dc->hwss.prepare_ddc)
		link->dc->hwss.prepare_ddc(link);
	/* some dongles return a bad first read; Linux retries too */
	for (int retry = 0; retry < 3; retry++) {
		uint8_t off = 0;
		uint32_t blocks;

		if (!link_query_ddc_data(link->ddc, EDID_DDC_ADDR, &off, 1, buf, EDID_BLOCK))
			continue;
		/*
		 * shortcut: base block + 1 extension only (offset byte 0..255, no E-DDC
		 * segment pointer); enough for 1080p/4K sinks, upgrade for HF-EEODB.
		 */
		blocks = 1 + (buf[126] > 0);
		if (blocks > 1) {
			off = EDID_BLOCK;
			if (!link_query_ddc_data(link->ddc, EDID_DDC_ADDR, &off, 1,
				buf + EDID_BLOCK, EDID_BLOCK))
				continue;
		}
		sink->dc_edid.length = blocks * EDID_BLOCK;
		st = dm_helpers_parse_edid_caps(link, &sink->dc_edid, &sink->edid_caps);
		if (st != EDID_BAD_CHECKSUM)
			break;
	}
	if (st != EDID_OK)
		hdcn_log(HDCN_WARN, "dm-lite: EDID on link %u: status %d\n", link->link_index, st);
	return st;
}

bool dm_helpers_is_dp_sink_present(struct dc_link *link)
{
	return dc_link_is_dp_sink_present(link);
}

void dm_helpers_dp_update_branch_info(struct dc_context *ctx, const struct dc_link *link)
{
}

void dm_helpers_read_mccs_caps(struct dc_context *ctx, struct dc_link *link,
	struct dc_sink *sink)
{
}

/* ---- panel / DSC / test pattern (5): external SST monitor needs none ---- */

void dm_helpers_init_panel_settings(struct dc_context *ctx, struct dc_panel_config *config,
	struct dc_sink *sink)
{
}

void dm_helpers_override_panel_settings(struct dc_context *ctx, struct dc_link *link)
{
}

bool dm_helpers_dp_write_dsc_enable(struct dc_context *ctx,
	const struct dc_stream_state *stream, bool enable)
{
	STUB(ctx);
	return false;
}

bool dm_helpers_dp_write_hblank_reduction(struct dc_context *ctx,
	const struct dc_stream_state *stream)
{
	STUB(ctx);
	return false;
}

bool dm_helpers_dp_handle_test_pattern_request(struct dc_context *ctx,
	const struct dc_link *link, union link_test_pattern dpcd_test_pattern,
	union test_misc dpcd_test_params)
{
	STUB(ctx);
	return false;
}

/* ---- MST (10): false keeps detection on SST (link_detection.c) ---- */

bool dm_helpers_dp_mst_write_payload_allocation_table(struct dc_context *ctx,
	const struct dc_stream_state *stream,
	struct dc_dp_mst_stream_allocation_table *proposed_table, bool enable)
{
	STUB(ctx);
	return false;
}

void dm_helpers_dp_mst_poll_pending_down_reply(struct dc_context *ctx,
	const struct dc_link *link)
{
	STUB(ctx);
}

void dm_helpers_dp_mst_clear_payload_allocation_table(struct dc_context *ctx,
	const struct dc_link *link)
{
	STUB(ctx);
}

enum act_return_status dm_helpers_dp_mst_poll_for_allocation_change_trigger(
	struct dc_context *ctx, const struct dc_stream_state *stream)
{
	STUB(ctx);
	return ACT_FAILED;
}

void dm_helpers_dp_mst_send_payload_allocation(struct dc_context *ctx,
	const struct dc_stream_state *stream)
{
	STUB(ctx);
}

void dm_helpers_dp_mst_update_mst_mgr_for_deallocation(struct dc_context *ctx,
	const struct dc_stream_state *stream)
{
	STUB(ctx);
}

bool dm_helpers_dp_mst_start_top_mgr(struct dc_context *ctx, const struct dc_link *link,
	bool boot)
{
	STUB(ctx);
	return false;
}

bool dm_helpers_dp_mst_stop_top_mgr(struct dc_context *ctx, struct dc_link *link)
{
	STUB(ctx);
	return false;
}

void dm_helpers_dp_mst_update_branch_bandwidth(struct dc_context *ctx, struct dc_link *link)
{
	STUB(ctx);
}

void dm_helpers_mst_enable_stream_features(const struct dc_stream_state *stream)
{
	STUB(NULL);
}

/* ---- timing / log (8) ---- */

unsigned long long dm_get_elapse_time_in_ns(struct dc_context *ctx,
	unsigned long long current_time_stamp, unsigned long long last_time_stamp)
{
	return current_time_stamp - last_time_stamp;
}

void dm_perf_trace_timestamp(const char *func_name, unsigned int line, struct dc_context *ctx)
{
}

void dm_helpers_dmu_timeout(struct dc_context *ctx)
{
	hdcn_warn(__FILE__, __LINE__, "DMCUB timeout");
}

void dm_helpers_smu_timeout(struct dc_context *ctx, unsigned int msg_id, unsigned int param,
	unsigned int timeout_us)
{
	hdcn_warn(__FILE__, __LINE__, "SMU message timeout");
	hdcn_log(HDCN_ERR, "dm-lite: SMU msg 0x%x param 0x%x: no reply in %u us\n", msg_id,
		param, timeout_us);
}

/* DTN log (DC's state dump): straight to the log for now; P1c.1 sends it to dump() */
void dm_dtn_log_begin(struct dc_context *ctx, struct dc_log_buffer_ctx *log_ctx)
{
	hdcn_log(HDCN_INFO, "dtn: begin\n");
}

void dm_dtn_log_append_v(struct dc_context *ctx, struct dc_log_buffer_ctx *log_ctx,
	const char *msg, ...)
{
	va_list ap;

	va_start(ap, msg);
	hdcn_vlog(HDCN_INFO, msg, ap);
	va_end(ap);
}

void dm_dtn_log_end(struct dc_context *ctx, struct dc_log_buffer_ctx *log_ctx)
{
	hdcn_log(HDCN_INFO, "dtn: end\n");
}

void dm_acpi_process_phy_transition_interlock(const struct dc_context *ctx,
	struct dm_process_phy_transition_init_params process_phy_transition_init_params)
{
}
