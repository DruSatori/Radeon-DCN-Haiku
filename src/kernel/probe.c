/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Read-only connector probe (P1c.1): which connectors the VBIOS declares
 * and which one the GOP lit, without DC. Two sources:
 *  1. The VBIOS display object table (what bios_parser2 reads in dc_create):
 *     ROM header + 0x20 -> master data table; displayobjectinfo is entry 22
 *     of atom_master_list_of_data_tables_v2_1 (atomfirmware.h:390-413), i.e.
 *     table + 4 + 44; display_object_info_table_v1_4/v1_5 (atomfirmware.h:
 *     1037-1054): 4-byte header, supporteddevices u16, number_of_path u8,
 *     reserved u8, then 16-byte paths with display_objid at +0, encoderobjid
 *     at +4, device_tag at +12 (v2: atomfirmware.h:1011-1022; v3: 1024-1035).
 *     Object id: type = (id >> 12) & 7 (3 = connector), id & 0xff
 *     (ObjectID.h:37, 102-122, 156-159).
 *  2. DIGx_DIG_FE_CNTL / DIG_BE_CNTL / DIG_BE_EN_CNTL and HPDx sense
 *     (dcn_3_1_4_offset.h:8810-8866, 9186-10681, DMU seg2 0x34c0;
 *     dcn_3_1_4_sh_mask.h:35417-35423, 37860-37881, 38345-38357). DIG_MODE
 *     0 = DP SST, 2 = DVI, 3 = HDMI, 5 = DP MST (dcn10_link_encoder.c:895-919).
 */
#include "host.h"

#define SEG2		0x34c0
#define REG(dw)		((SEG2 + (dw)) * 4)

static uint16
u16at(uint32 off)
{
	if (off + 2 > gHost.vbios_size)
		return 0;
	return gHost.vbios[off] | gHost.vbios[off + 1] << 8;
}

static const char*
connector_name(uint32 id)
{
	switch (id) {
		case 0x03: return "DVI-D single";
		case 0x04: return "DVI-D dual";
		case 0x0c: return "HDMI-A";
		case 0x13: return "DisplayPort";
		case 0x14: return "eDP";
		case 0x17: return "USB-C";
		default: return "other";
	}
}

static void
probe_vbios(void)
{
	if (gHost.vbios == NULL) {
		report("probe: no VBIOS\n");
		return;
	}
	uint16 rom = u16at(0x48);			/* ATOM_ROM_TABLE_PTR */
	uint16 master = u16at(rom + 0x20);		/* masterdatatable_offset */
	uint16 doi = u16at(master + 4 + 22 * 2);	/* displayobjectinfo */
	if (rom == 0 || master == 0 || doi == 0) {
		report("probe: VBIOS has no display object table\n");
		return;
	}
	uint8 frev = gHost.vbios[doi + 2], crev = gHost.vbios[doi + 3];
	uint8 paths = doi + 7 < gHost.vbios_size ? gHost.vbios[doi + 6] : 0;
	report("probe: VBIOS display object table v%u.%u at 0x%x: %u paths, supported"
		" devices 0x%04x\n", frev, crev, doi, paths, u16at(doi + 4));
	if (frev != 1 || (crev != 4 && crev != 5)) {
		report("probe: unknown table revision, paths not decoded\n");
		return;
	}
	for (uint32 i = 0; i < paths && i < 8; i++) {
		uint32 p = doi + 8 + i * 16;
		uint16 obj = u16at(p), enc = u16at(p + 4), tag = u16at(p + 12);
		report("probe: path %u: object 0x%04x (type %u, %s, enum %u) encoder 0x%04x"
			" device_tag 0x%04x\n", i, obj, (obj >> 12) & 7,
			((obj >> 12) & 7) == 3 ? connector_name(obj & 0xff) : "not a connector",
			(obj >> 8) & 7, enc, tag);
	}
}

static void
probe_regs(void)
{
	static const uint32 kFe[5] = { 0x208b, 0x218b, 0x228b, 0x238b, 0x248b };
	static const uint32 kBe[5] = { 0x20b1, 0x21b1, 0x22b1, 0x23b1, 0x24b1 };
	static const uint32 kHpd[5] = { 0x1f14, 0x1f1c, 0x1f24, 0x1f2c, 0x1f34 };
	static const char* const kMode[8] = { "DP-SST", "LVDS", "DVI", "HDMI", "4?",
		"DP-MST", "6?", "7?" };
	for (int i = 0; i < 5; i++) {
		uint32 fe = host_rd32(&gHost, REG(kFe[i]) / 4);
		uint32 be = host_rd32(&gHost, REG(kBe[i]) / 4);
		uint32 en = host_rd32(&gHost, (REG(kBe[i]) + 4) / 4);	/* DIG_BE_EN_CNTL = BE_CNTL + 1 */
		report("probe: DIG%d FE 0x%08x (OTG %u, symclk_fe %u) BE 0x%08x (mode %s, FE mask"
			" 0x%02x) BE_EN 0x%08x (%s)\n", i, fe, fe & 7, (fe >> 24) & 1, be,
			kMode[(be >> 16) & 7], (be >> 8) & 0x7f, en, en & 1 ? "ENABLED" : "off");
	}
	for (int i = 0; i < 5; i++) {
		uint32 h = host_rd32(&gHost, REG(kHpd[i]) / 4);
		report("probe: HPD%d INT_STATUS 0x%08x sense %u\n", i, h, (h >> 1) & 1);
	}
}

void
probe_connectors(void)
{
	probe_vbios();
	probe_regs();
}
