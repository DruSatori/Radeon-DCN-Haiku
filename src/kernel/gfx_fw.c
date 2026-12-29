/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (header layouts and firmware parts follow Linux's amdgpu_ucode.h and amdgpu_ucode.c)
 *
 * The GFX firmware parts (gfx_fw.h; docs/3D-BRINGUP-SEQUENCE.md 7.2, 7.3).
 * Header layouts (byte offsets) re-expressed from the struct definitions in
 * Linux amdgpu_ucode.h (65e4fd94, AMD MIT notice): the 32-byte common header
 * (size_bytes 0, header_size_bytes 4, version major/minor 8/10,
 * ucode_size_bytes 20, ucode_array_offset_bytes 24); gfx v1.0 jt_size 40;
 * rlc v2.3 (204 bytes); imu v1.0; mes v1.0; sdma v2.0. The per-part cut is
 * amdgpu_ucode_init_single_fw's PSP branch (amdgpu_ucode.c:907-1100), the
 * registration conditions amdgpu_rlc.c:552-580 (an RLC sub-image only when its
 * size is non-zero), the order enum AMDGPU_UCODE_ID (amdgpu_ucode.h:478-558),
 * the slots amdgpu_ucode.c:1213-1255 (ALIGN(size, PAGE_SIZE) each).
 */
#include "gfx_fw.h"

const char* const gfx_fw_names[GFX_FW_FILES] = { "gc_11_0_1_pfp.bin", "gc_11_0_1_me.bin",
	"gc_11_0_1_mec.bin", "gc_11_0_1_rlc.bin", "gc_11_0_1_imu.bin", "gc_11_0_1_mes_2.bin",
	"gc_11_0_1_mes1.bin", "sdma_6_0_1.bin" };
const char* const gfx_fw_mes_fallback = "gc_11_0_1_mes.bin";

static uint32
le32(const uint8* p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

/* the field at byte off of file i's header (checked inside the header by hdr_ok) */
#define F(i, off)	le32(f[i].data + (off))

/* common header of file i: whole-file size, header size, the exact version */
static bool
hdr_ok(const struct gfx_fw_file* f, uint32 major, uint32 minor, uint32 hdrMin)
{
	if (f->data == NULL || f->size < 32 || le32(f->data) != f->size)
		return false;
	uint32 hs = le32(f->data + 4);
	uint32 maj = f->data[8] | f->data[9] << 8, min = f->data[10] | f->data[11] << 8;
	return maj == major && min == minor && hs >= hdrMin && hs <= f->size
		&& le32(f->data + 24) <= f->size;
}

int
gfx_fw_parts(const struct gfx_fw_file f[GFX_FW_FILES], struct gfx_fw_part p[GFX_FW_MAX_PARTS],
	uint32* total, const char** why)
{
	static const char* const kBad[GFX_FW_FILES] = { "PFP header not v1.0 / out of bounds",
		"ME header not v1.0 / out of bounds", "MEC header not v1.0 / out of bounds",
		"RLC header not v2.3 / out of bounds", "IMU header not v1.0 / out of bounds",
		"MES header not v1.0 / out of bounds", "MES1 header not v1.0 / out of bounds",
		"SDMA header not v2.0 / out of bounds" };
	/* header version and size of each family this code knows */
	static const uint32 kVer[GFX_FW_FILES][3] = { { 1, 0, 44 }, { 1, 0, 44 }, { 1, 0, 44 },
		{ 2, 3, 204 }, { 1, 0, 48 }, { 1, 0, 72 }, { 1, 0, 72 }, { 2, 0, 64 } };
	*total = 0;
	for (int i = 0; i < GFX_FW_FILES; i++) {
		if (i <= GFX_FW_MEC && f[i].data != NULL && f[i].size >= 12 && f[i].data[8] == 2) {
			/* gfx_v11_0.c:760-764: a v2.0 PFP header means RS64 (other parts, stacks) */
			*why = "CP firmware header v2 (RS64): not supported by this loader";
			return -1;
		}
		if (!hdr_ok(&f[i], kVer[i][0], kVer[i][1], kVer[i][2])) {
			*why = kBad[i];
			return -1;
		}
	}
	uint32 arr[GFX_FW_FILES];
	for (int i = 0; i < GFX_FW_FILES; i++)
		arr[i] = F(i, 24);
	uint32 jt = F(GFX_FW_MEC, 40) * 4, mecSize = F(GFX_FW_MEC, 20);
	if (F(GFX_FW_MEC, 40) > 0x3fffffff || jt > mecSize) {
		*why = "MEC: jump table larger than the ucode";
		return -1;
	}
	uint32 iram = F(GFX_FW_IMU, 32);
	const struct {
		const char* name;
		uint32 type, file, off, size;
		bool optional;	/* RLC sub-images: skipped when size 0 */
	} k[] = {
		{ "SDMA_UCODE_TH0", 71, GFX_FW_SDMA, arr[GFX_FW_SDMA], F(GFX_FW_SDMA, 36) },
		{ "SDMA_UCODE_TH1", 72, GFX_FW_SDMA, F(GFX_FW_SDMA, 48), F(GFX_FW_SDMA, 52) },
		{ "CP_PFP", 2, GFX_FW_PFP, arr[GFX_FW_PFP], F(GFX_FW_PFP, 20) },
		{ "CP_ME", 1, GFX_FW_ME, arr[GFX_FW_ME], F(GFX_FW_ME, 20) },
		{ "CP_MEC1", 4, GFX_FW_MEC, arr[GFX_FW_MEC], mecSize - jt },	/* MEC1_JT skipped */
		{ "CP_MES", 33, GFX_FW_MES, F(GFX_FW_MES, 40), F(GFX_FW_MES, 36) },
		{ "CP_MES_DATA", 34, GFX_FW_MES, F(GFX_FW_MES, 52), F(GFX_FW_MES, 48) },
		{ "CP_MES1", 81, GFX_FW_MES1, F(GFX_FW_MES1, 40), F(GFX_FW_MES1, 36) },
		{ "CP_MES1_DATA", 82, GFX_FW_MES1, F(GFX_FW_MES1, 52), F(GFX_FW_MES1, 48) },
		{ "IMU_I", 68, GFX_FW_IMU, arr[GFX_FW_IMU], iram },
		{ "IMU_D", 69, GFX_FW_IMU, arr[GFX_FW_IMU] + iram, F(GFX_FW_IMU, 40) },
		{ "RLC_RESTORE_LIST_CNTL", 22, GFX_FW_RLC, F(GFX_FW_RLC, 120), F(GFX_FW_RLC, 116), true },
		{ "RLC_RESTORE_LIST_GPM_MEM", 20, GFX_FW_RLC, F(GFX_FW_RLC, 136), F(GFX_FW_RLC, 132), true },
		{ "RLC_RESTORE_LIST_SRM_MEM", 21, GFX_FW_RLC, F(GFX_FW_RLC, 152), F(GFX_FW_RLC, 148), true },
		{ "RLC_IRAM", 26, GFX_FW_RLC, F(GFX_FW_RLC, 160), F(GFX_FW_RLC, 156), true },
		{ "RLC_DRAM", 48, GFX_FW_RLC, F(GFX_FW_RLC, 168), F(GFX_FW_RLC, 164), true },
		{ "RLC_P", 25, GFX_FW_RLC, F(GFX_FW_RLC, 184), F(GFX_FW_RLC, 180), true },
		{ "RLC_V", 7, GFX_FW_RLC, F(GFX_FW_RLC, 200), F(GFX_FW_RLC, 196), true },
		{ "RLC_G", 8, GFX_FW_RLC, arr[GFX_FW_RLC], F(GFX_FW_RLC, 20) },
	};
	_Static_assert(sizeof(k) / sizeof(k[0]) == GFX_FW_MAX_PARTS, "parts");
	int n = 0;
	uint64 slot = 0;
	for (int i = 0; i < GFX_FW_MAX_PARTS; i++) {
		if (k[i].optional && k[i].size == 0)
			continue;
		/* 64-bit sums: a wrapped offset + size must not pass */
		if (k[i].size == 0 || (uint64)k[i].off + k[i].size > f[k[i].file].size
			|| (k[i].file == GFX_FW_IMU && (uint64)arr[GFX_FW_IMU] + iram > f[GFX_FW_IMU].size)) {
			*why = k[i].name;	/* the part that is empty or outside its file */
			return -1;
		}
		p[n] = (struct gfx_fw_part){ k[i].name, k[i].type, k[i].file, k[i].off, k[i].size,
			(uint32)slot };
		slot += (k[i].size + GFX_FW_SLOT_ALIGN - 1) & ~(uint64)(GFX_FW_SLOT_ALIGN - 1);
		n++;
	}
	if (n == 0 || p[n - 1].fw_type != 8 || slot > 0xffffffffu) {
		*why = "RLC_G is not the last part";
		return -1;
	}
	*total = (uint32)slot;
	return n;
}

void
gfx_fw_versions(const struct gfx_fw_file f[GFX_FW_FILES], uint32 ver[GFX_FW_FILES][2])
{
	for (int i = 0; i < GFX_FW_FILES; i++) {
		ver[i][0] = F(i, 16);
		ver[i][1] = i == GFX_FW_IMU || i == GFX_FW_MES || i == GFX_FW_MES1 ? 0 : F(i, 32);
	}
}
