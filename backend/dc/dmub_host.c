/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (dmub_host_sw_init and dmub_host_hw_init follow Linux's amdgpu_dm_dmub.c)
 *
 * DC owns dmub_srv (plan P1c 7): the Haiku counterpart of Linux's
 * dm_dmub_sw_init and dm_dmub_hw_init (amdgpu_dm/amdgpu_dm_dmub.c:162-340,
 * 513-716), on the vendored dmub_srv. The host has already run the firmware
 * loading phase (src/kernel/psp.c: LOAD_IP_FW DMUB), so this is the PSP
 * case: no inst_const copy, load_inst_const = false. The DMUB bo comes from
 * the carve-out allocator; being its first allocation it sits at the VRAM
 * offset P1b used, so the register values should match the P1b log
 * (parity gate P1c.1a), addresses included.
 */
#include "dmub_host.h"
#include "dc.h"
#include "core_types.h"
#include "dmub/src/dmub_dcn31.h"

#define PSP_HEADER_BYTES_256	0x100	/* amdgpu_dm_dmub.c, dmub_srv.h:77 */
#define AUTO_LOAD_WAIT_US	100000	/* amdgpu_dm_dmub.c:305 */
#define CMD_WAIT_US		500000	/* DMUB_CMD_DEFAULT_MAX_WAIT_US, dc_dmub_srv.h:32 */

static uint32_t le32p(const uint8_t *p)
{
	return get_unaligned_le32(p);
}

/* amdgpu_dm_dmub_reg_read/write (amdgpu_dm_dmub.c:496-511): dword offsets */
static uint32_t dmub_rd(void *ctx, uint32_t address)
{
	struct dm_lite *dm = ctx;

	return dm->ops->rd32(dm->host, address);
}

static struct dmub_host *sHost;	/* the one dmub_host (log_cmds needs its ring) */

/*
 * The DMCUB only sees inbox1 commands when DMCUB_INBOX1_WPTR is written; log
 * each command being published (dmub_cmd_header type, sub_type, payload_bytes
 * and the first payload dwords) before the write goes to the host gate,
 * which may refuse it (P1c.2a).
 */
static void log_cmds(struct dm_lite *dm, struct dmub_host *d, uint32_t wptr)
{
	const struct dmub_rb *rb = &d->srv.inbox1.rb;

	if (rb->capacity == 0 || wptr != rb->wrpt)	/* not set_inbox1_wptr (a reset) */
		return;
	for (uint32_t p = d->srv.inbox1_last_wptr; p != wptr; p = (p + DMUB_RB_CMD_SIZE) % rb->capacity) {
		const uint32_t *c = (const uint32_t *)((const uint8_t *)rb->base_address + p);

		dm->ops->log("dmub cmd @0x%x: type %u sub_type %u payload %u: %08x %08x %08x %08x\n",
			p, c[0] & 0xff, (c[0] >> 8) & 0xff, (c[0] >> 24) & 0x3f, c[1], c[2], c[3], c[4]);
		if (dm->ops->dmub_cmd != NULL)
			dm->ops->dmub_cmd(dm->host, c);
	}
}

static void dmub_wr(void *ctx, uint32_t address, uint32_t value)
{
	struct dm_lite *dm = ctx;
	struct dmub_host *d = sHost;

	if (d != NULL && d->srv.regs_dcn31 != NULL
		&& address == d->srv.regs_dcn31->offset.DMCUB_INBOX1_WPTR)
		log_cmds(dm, d, value);
	dm->ops->wr32(dm->host, address, value, "dmub_srv");
}

/* dm_dmub_sw_init (amdgpu_dm_dmub.c:513-716), DCN 3.1.4 only, PSP load */
int dmub_host_sw_init(struct dm_lite *dm, struct dmub_host *d)
{
	static const enum dmub_window_memory_type types[DMUB_WINDOW_TOTAL] = {
		DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB,
		DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB,
		DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB,
		DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB, DMUB_WINDOW_MEMORY_TYPE_FB,
	};
	const struct dcn_fw_state *fw = dm->ops->fw;
	struct dmub_srv_create_params cp;
	struct dmub_srv_fw_meta_info_params mp;
	struct dmub_srv_region_params rp;
	struct dmub_srv_region_info ri;
	struct dmub_srv_memory_params mem;
	struct dmub_fw_meta_info meta;
	const uint8_t *img;
	uint32_t array_off, inst_bytes, bss_bytes;
	enum dmub_status st, meta_st;
	uint64 mc = 0;

	memset(d, 0, sizeof(*d));
	sHost = d;
	if (fw == NULL || fw->image == NULL || !fw->psp_loaded) {
		hdcn_log(HDCN_ERR, "dmub: firmware not loaded by the PSP\n");
		return -EINVAL;
	}
	img = fw->image;
	/* dmcub_firmware_header_v1_0 (amdgpu_ucode.h): header.ucode_version +16,
	 * ucode_array_offset_bytes +24, inst_const_bytes +32, bss_data_bytes +36 */
	d->fw_version = le32p(img + 16);
	array_off = le32p(img + 24);
	inst_bytes = le32p(img + 32);
	bss_bytes = le32p(img + 36);

	memset(&cp, 0, sizeof(cp));
	cp.user_ctx = dm;
	cp.funcs.reg_read = dmub_rd;
	cp.funcs.reg_write = dmub_wr;
	cp.asic = DMUB_ASIC_DCN314;
	st = dmub_srv_create(&d->srv, &cp);
	if (st != DMUB_STATUS_OK) {
		hdcn_log(HDCN_ERR, "dmub: dmub_srv_create: %d\n", st);
		return -EINVAL;
	}

	memset(&mp, 0, sizeof(mp));
	mp.inst_const_size = inst_bytes - PSP_HEADER_BYTES_256;
	mp.bss_data_size = bss_bytes;
	mp.fw_inst_const = img + array_off + PSP_HEADER_BYTES_256;
	mp.fw_bss_data = bss_bytes ? img + array_off + inst_bytes : NULL;
	meta_st = dmub_srv_get_fw_meta_info_from_raw_fw(&mp, &meta);
	if (meta_st != DMUB_STATUS_OK)
		hdcn_log(HDCN_ERR, "dmub: no FW meta info: %d (Linux logs and continues)\n",
			meta_st);

	memset(&rp, 0, sizeof(rp));
	rp.inst_const_size = mp.inst_const_size;
	rp.bss_data_size = mp.bss_data_size;
	rp.vbios_size = (uint32_t)dm->ops->vbios_len;
	rp.fw_bss_data = mp.fw_bss_data;
	rp.fw_inst_const = mp.fw_inst_const;
	rp.window_memory_type = types;
	rp.fw_info = meta_st == DMUB_STATUS_OK ? &meta : NULL;
	st = dmub_srv_calc_region_info(&d->srv, &rp, &ri);
	if (st != DMUB_STATUS_OK) {
		hdcn_log(HDCN_ERR, "dmub: calc_region_info: %d\n", st);
		return -EINVAL;
	}

	/* dmub_bo_create_kernel(fb_size, PAGE_SIZE, VRAM): our carve-out */
	d->fb_cpu = dm->ops->carve_alloc(dm->host, ri.fb_size, 4096, &mc);
	if (d->fb_cpu == NULL) {
		hdcn_log(HDCN_ERR, "dmub: no carve-out for the 0x%x byte DMUB bo\n", ri.fb_size);
		return -ENOMEM;
	}
	d->fb_mc = mc;
	d->fb_size = ri.fb_size;

	memset(&mem, 0, sizeof(mem));
	mem.cpu_fb_addr = d->fb_cpu;
	mem.gpu_fb_addr = d->fb_mc;
	mem.region_info = &ri;
	mem.window_memory_type = types;
	st = dmub_srv_calc_mem_info(&d->srv, &mem, &d->fb_info);
	if (st != DMUB_STATUS_OK) {
		hdcn_log(HDCN_ERR, "dmub: calc_mem_info: %d\n", st);
		return -EINVAL;
	}
	d->fw_inst_size = mp.inst_const_size;
	d->sw_up = true;
	dm->ops->log("dmub: sw_init: fw 0x%08x, bo 0x%x bytes at MC 0x%llx, %u regions\n",
		d->fw_version, ri.fb_size, (unsigned long long)d->fb_mc, ri.num_regions);
	for (int i = 0; i < DMUB_WINDOW_TOTAL; i++)
		dm->ops->log("dmub:   window %2d MC 0x%llx size 0x%x\n", i,
			(unsigned long long)d->fb_info.fb[i].gpu_addr, d->fb_info.fb[i].size);
	return 0;
}

/*
 * dm_dmub_hw_init (amdgpu_dm_dmub.c:162-340), PSP case. dc may be NULL
 * (P1c.1a, DMUB takeover without DC): the DPIA boot options then use the
 * DCN 3.1.4 values DC would give (is_apu, 4 USB4 DPIA, dpia not disabled,
 * no USB4 BW allocation below DCN 4.2; P1b boot options 0x08000280).
 */
int dmub_host_hw_init(struct dm_lite *dm, struct dmub_host *d, struct dc *dc)
{
	const struct dcn_fw_state *fw = dm->ops->fw;
	const uint8_t *img = fw->image;
	struct dmub_srv_hw_params hp;
	enum dmub_status st;
	bool hw_support = false;
	uint32_t array_off = le32p(img + 24), inst_bytes = le32p(img + 32);
	uint32_t bss_bytes = le32p(img + 36);

	if (!d->sw_up)
		return -EINVAL;
	st = dmub_srv_has_hw_support(&d->srv, &hw_support);
	if (st != DMUB_STATUS_OK || !hw_support) {
		hdcn_log(HDCN_ERR, "dmub: no DMUB hardware support (%d)\n", st);
		return -EINVAL;
	}
	st = dmub_srv_hw_reset(&d->srv);
	if (st != DMUB_STATUS_OK)
		hdcn_log(HDCN_WARN, "dmub: hw_reset: %d\n", st);

	/* PSP load: no INST_CONST copy (amdgpu_dm_dmub.c:229-237) */
	if (bss_bytes)
		memcpy(d->fb_info.fb[DMUB_WINDOW_2_BSS_DATA].cpu_addr,
			img + array_off + inst_bytes, bss_bytes);
	memcpy(d->fb_info.fb[DMUB_WINDOW_3_VBIOS].cpu_addr, dm->ops->vbios, dm->ops->vbios_len);
	memset(d->fb_info.fb[DMUB_WINDOW_4_MAILBOX].cpu_addr, 0,
		d->fb_info.fb[DMUB_WINDOW_4_MAILBOX].size);
	memset(d->fb_info.fb[DMUB_WINDOW_5_TRACEBUFF].cpu_addr, 0,
		d->fb_info.fb[DMUB_WINDOW_5_TRACEBUFF].size);
	memset(d->fb_info.fb[DMUB_WINDOW_6_FW_STATE].cpu_addr, 0,
		d->fb_info.fb[DMUB_WINDOW_6_FW_STATE].size);
	memset(d->fb_info.fb[DMUB_WINDOW_SHARED_STATE].cpu_addr, 0,
		d->fb_info.fb[DMUB_WINDOW_SHARED_STATE].size);

	memset(&hp, 0, sizeof(hp));
	hp.soc_fb_info.fb_base = dm->ops->fb_mc_base;		/* adev->gmc.fb_start */
	hp.soc_fb_info.fb_offset = dm->ops->fb_phys_base;	/* vm_manager.vram_base_offset */
	hp.load_inst_const = false;				/* PSP loaded it */
	hp.psp_version = 0;					/* no DMCU on DCN 3.1.4 */
	hp.fb_info = &d->fb_info;
	if (dc != NULL) {
		if (dc->caps.is_apu && dc->res_pool->usb4_dpia_count != 0
			&& !dc->debug.dpia_debug.bits.disable_dpia) {
			hp.dpia_supported = true;
			hp.disable_dpia = dc->debug.dpia_debug.bits.disable_dpia;
			hp.enable_non_transparent_setconfig = dc->config.consolidated_dpia_dp_lt;
			hp.disable_dpia_bw_allocation = !dc->config.usb4_bw_alloc_support;
		}
	} else {
		hp.dpia_supported = true;
		hp.disable_dpia = false;
		hp.disable_dpia_bw_allocation = true;
	}
	st = dmub_srv_hw_init(&d->srv, &hp);
	if (st != DMUB_STATUS_OK) {
		hdcn_log(HDCN_ERR, "dmub: hw_init: %d\n", st);
		return -EINVAL;
	}
	st = dmub_srv_wait_for_auto_load(&d->srv, AUTO_LOAD_WAIT_US);
	if (st != DMUB_STATUS_OK)
		hdcn_log(HDCN_WARN, "dmub: wait for auto-load: %d (Linux only warns)\n", st);
	d->hw_up = true;
	dm->ops->log("dmub: hw_init done (auto-load %s)\n", st == DMUB_STATUS_OK ? "ok" : "timeout");
	return 0;
}

/* dc_dmub_srv_cmd_run without a DC: queue, execute, wait, fetch reply */
static bool run(struct dmub_host *d, union dmub_rb_cmd *cmd)
{
	enum dmub_status st = dmub_srv_fb_cmd_queue(&d->srv, cmd);

	if (st == DMUB_STATUS_OK)
		st = dmub_srv_fb_cmd_execute(&d->srv);
	if (st == DMUB_STATUS_OK)
		st = dmub_srv_wait_for_idle(&d->srv, CMD_WAIT_US);
	if (st != DMUB_STATUS_OK) {
		hdcn_log(HDCN_ERR, "dmub: command %u failed: %d\n", cmd->cmd_common.header.type, st);
		return false;
	}
	dmub_srv_cmd_get_response(&d->srv, cmd);
	return true;
}

/* P1c.1a exit check: NULL and QUERY_FEATURE_CAPS round trips (P1b S4/S5) */
int dmub_host_smoke(struct dm_lite *dm, struct dmub_host *d)
{
	union dmub_rb_cmd cmd;
	const struct dmub_feature_caps *c;
	uint32_t boot = 0;
	union dmub_fw_boot_status bs;

	if (!d->hw_up)
		return -EINVAL;
	if (dmub_srv_get_fw_boot_status(&d->srv, &bs) == DMUB_STATUS_OK)
		boot = bs.all;
	dm->ops->log("dmub: boot status 0x%08x (dal_fw %u mailbox_rdy %u)\n", boot, boot & 1,
		(boot >> 1) & 1);

	memset(&cmd, 0, sizeof(cmd));
	cmd.cmd_common.header.type = DMUB_CMD__NULL;
	if (!run(d, &cmd))
		return -EIO;
	dm->ops->log("dmub: NULL round trip ok\n");

	memset(&cmd, 0, sizeof(cmd));		/* dc_dmub_srv_query_caps_cmd, dc_dmub_srv.c:565-584 */
	cmd.query_feature_caps.header.type = DMUB_CMD__QUERY_FEATURE_CAPS;
	cmd.query_feature_caps.header.ret_status = 1;
	cmd.query_feature_caps.header.payload_bytes = sizeof(struct dmub_cmd_query_feature_caps_data);
	if (!run(d, &cmd))
		return -EIO;
	c = &cmd.query_feature_caps.query_feature_caps_data.feature_caps;
	dm->ops->log("dmub: QUERY_FEATURE_CAPS ret_status %u: psr %u mclk_switch %u subvp_psr %u"
		" gecc %u replay %u abm_aux %u lsdma %u (P1b: psr 2, replay 1)\n",
		cmd.query_feature_caps.header.ret_status, c->psr, c->fw_assisted_mclk_switch_ver,
		c->subvp_psr_support, c->gecc_enable, c->replay_supported,
		c->abm_aux_backlight_support, c->lsdma_support_in_dmu);
	if (cmd.query_feature_caps.header.ret_status == 0)
		memcpy(&d->srv.feature_caps, c, sizeof(*c));
	return 0;
}

void dmub_host_fini(struct dm_lite *dm, struct dmub_host *d)
{
	if (d->hw_up)
		dmub_srv_hw_reset(&d->srv);	/* holds the DMCUB in reset, as P1b on failure */
	if (d->fb_cpu != NULL)
		dm->ops->carve_free(dm->host, d->fb_cpu);
	if (d->sw_up)
		dmub_srv_destroy(&d->srv);
	memset(d, 0, sizeof(*d));
	if (sHost == d)
		sHost = NULL;
}
