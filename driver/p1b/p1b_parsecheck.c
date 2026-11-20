/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * p1b_parsecheck: userland self-check of radeon_dcn_p1b's firmware parser
 * and DMUB region layout (load_firmware, load_toc, calc_regions). Touches no
 * hardware: the kernel calls it would make are stubbed, the VBIOS size is the
 * one from this box's VFCT (0x4200). Exits 0 if fw_inst_size, fb_size, the
 * PSP image bounds and the TOC descriptor match the values worked out by hand
 * from dmub_srv.c / amdgpu_ucode.c / amdgpu_psp.c for dcn_3_1_4_dmcub.bin
 * 0x08006500 and psp_13_0_4_toc.bin.
 *
 *   gcc -w -I/boot/system/develop/headers/private/kernel -o p1b_parsecheck p1b_parsecheck.c
 */
#include <stdio.h>
#define dprintf(...) printf(__VA_ARGS__)
#include "radeon_dcn_p1b.c"

cpu_status disable_interrupts(void) { return 0; }
void restore_interrupts(cpu_status s) {}
void acquire_spinlock(spinlock* l) {}
void release_spinlock(spinlock* l) {}
void* get_boot_item(const char* n, size_t* s) { return NULL; }
status_t get_module(const char* p, module_info** m) { return B_ERROR; }
status_t put_module(const char* p) { return B_OK; }
area_id map_physical_memory(const char* n, phys_addr_t a, size_t s, uint32 x,
	uint32 p, void** v) { return -1; }
status_t user_memcpy(void* d, const void* s, size_t n) { memcpy(d, s, n); return B_OK; }

int
main(void)
{
	if (!load_firmware() || !load_toc())
		return 1;
	sVbiosSize = 0x4200;
	calc_regions();
	struct p1a_gate g = { 0 };
	g.fbStart = 0x8000000000ull;	/* MMHUB FB_BASE 0x8000 << 24 */
	g.fbOffset = 0x760000000ull;	/* MMHUB FB_OFFSET 0x760 << 24 */
	report_regions(&g);
	bool ok = sInstSize == 0x556a0 && sFbSize == 0x130000
		&& sRegion[W_MAIL].base == 0xf9900 && sRegion[W_STATE].top == 0x11a700
		&& sFwArrayOff == 0x100 && sFwInstBytes == 0x558a0
		&& sTocOff == 0x100 && sTocSize == 0x900
		&& PSP_FWBUF_OFF + align(sFwInstBytes, 0x1000) <= CARVE_MAP;
	printf("parsecheck %s: fw_inst_size 0x%x fb_size 0x%x psp inst 0x%x toc 0x%x\n",
		ok ? "PASS" : "FAIL", sInstSize, sFbSize, sFwInstBytes, sTocSize);
	return ok ? 0 : 1;
}
