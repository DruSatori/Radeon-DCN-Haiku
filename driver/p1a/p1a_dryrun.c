/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * p1a_dryrun: runs the radeon_dcn_p1a gate and test-buffer checks
 * (p1a_gate.h) in userland, read-only. BAR5 is mapped B_READ_AREA through
 * /dev/misc/poke; Haiku's frame buffer phys is found the same way as
 * tools/dcn_survey (VESA_CLONE_FRAME_BUFFER + POKE_GET_PHYSICAL_ADDRESS).
 * No GPU, PCI config or memory writes.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <OS.h>
#include <PCI.h>
#include <Drivers.h>
#include <drivers/poke.h>

#include "p1a_gate.h"

/* headers/private/graphics/vesa/vesa_info.h (C++ only) */
#define VESA_CLONE_FRAME_BUFFER	(B_DEVICE_OP_CODES_END + 2)

static const volatile uint8* sMmio;

static uint32
rd(uint32 off)
{
	return *(const volatile uint32*)(sMmio + off);
}

static void
log_stdout(const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

int
main(void)
{
	int poke = open(POKE_DEVICE_FULLNAME, O_RDONLY);
	if (poke < 0)
		return printf("cannot open poke\n"), 1;
	pci_info pi;
	int found = 0;
	for (uint8 i = 0; i < 255 && !found; i++) {
		pci_info_args a = { POKE_SIGNATURE, i, &pi, B_ERROR };
		if (ioctl(poke, POKE_GET_NTH_PCI_INFO, &a, sizeof(a)) != 0
			|| a.status != B_OK)
			break;
		found = pi.vendor_id == 0x1002 && (pi.device_id == 0x1900
			|| pi.device_id == 0x15bf) && pi.class_base == 0x03;
	}
	if (!found)
		return printf("no Phoenix GPU\n"), 1;
	uint64 bar0 = (uint64)pi.u.h0.base_registers[1] << 32
		| (pi.u.h0.base_registers[0] & ~0xfu);
	uint64 bar0Size = (uint64)pi.u.h0.base_register_sizes[1] << 32
		| pi.u.h0.base_register_sizes[0];
	mem_map_args m;
	memset(&m, 0, sizeof(m));
	m.signature = POKE_SIGNATURE;
	m.name = "p1a_dryrun mmio";
	m.physical_address = pi.u.h0.base_registers[5] & ~0xfu;
	m.size = pi.u.h0.base_register_sizes[5];
	m.flags = B_ANY_ADDRESS;
	m.protection = B_READ_AREA;
	if (m.size < P1A_MMIO_NEEDED || ioctl(poke, POKE_MAP_MEMORY, &m, sizeof(m)) < 0
		|| m.area < 0)
		return printf("cannot map BAR5\n"), 1;
	sMmio = m.address;
	printf("BAR0 0x%llx size 0x%llx\n", (unsigned long long)bar0,
		(unsigned long long)bar0Size);

	uint64 haikuPhys = 0;
	int fb = open("/dev/graphics/framebuffer", O_RDONLY);
	area_info ai;
	if (fb >= 0 && ioctl(fb, VESA_CLONE_FRAME_BUFFER, &ai, sizeof(ai)) == 0) {
		mem_map_args q;
		memset(&q, 0, sizeof(q));
		q.signature = POKE_SIGNATURE;
		q.address = ai.address;
		q.size = B_PAGE_SIZE;
		if (ioctl(poke, POKE_GET_PHYSICAL_ADDRESS, &q, sizeof(q)) == 0
			&& q.size != 0 && !(q.physical_address & (B_PAGE_SIZE - 1)))
			haikuPhys = q.physical_address;
	}

	struct p1a_gate g;
	uint64 bufOff;
	int64 haikuOff = p1a_haiku_vram_offset(rd, log_stdout, bar0, bar0Size,
		haikuPhys);
	int gate = p1a_check_gate(rd, log_stdout, bar0Size, haikuOff, &g);
	int buf = p1a_check_buffer(rd, log_stdout, &g, bar0Size, &bufOff);
	printf("dry run: flips would be %s\n", gate && buf ? "ALLOWED" : "REFUSED");
	return gate && buf ? 0 : 2;
}
