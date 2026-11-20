/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * radeon_dcn (P1c.0): the host and the driver hooks. Loading is read-only:
 * find the GPU, map BAR5 and the carve-out alias, copy the VBIOS out of the
 * ACPI VFCT table, read the DMUB firmware file, run the P1a scanout gate,
 * and report. It writes no register and no VRAM, starts no thread and does
 * not create the backend (dc_create is P1c.1b, after review). Publishes
 * /dev/misc/radeon_dcn; read() returns the report.
 *
 * Reused from driver/p1b (unchanged logic): the carve-out alias mapping
 * (p1b init_driver), the VFCT parse (p1b load_vbios), the report buffer.
 */
#include "host.h"

#include <ACPI.h>
#include <Drivers.h>
#include <boot_item.h>
#include <frame_buffer_console.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../driver/p1a/p1a_gate.h"

#define EXPORT		__attribute__((visibility("default")))
#define REPORT_SIZE	65536
#define FW_PATH		"/boot/system/non-packaged/data/firmware/amdgpu/dcn_3_1_4_dmcub.bin"
#define FW_MAX_SIZE	(4u << 20)
#define CARVE_OFFSET	(64ull << 20)	/* as P1b: VRAM offset of our buffers */
#define CARVE_MAP	(4ull << 20)
#define DC_CARVE_OFF	0x380000	/* DC's slice: after P1b's PSP buffers (end 0x359000) */
#define DC_CARVE_SIZE	0x80000

/* the backend status codes restated in dcn_backend.h must equal Haiku's */
_Static_assert(B_UNSUPPORTED == (INT32_MIN + 0x6000 + 14), "B_UNSUPPORTED");
_Static_assert(B_NO_INIT == INT32_MIN + 13 && B_BUSY == INT32_MIN + 14, "codes");
_Static_assert(B_BAD_VALUE == INT32_MIN + 5 && B_TIMED_OUT == INT32_MIN + 9, "codes");

EXPORT int32 api_version = B_CUR_DRIVER_API_VERSION;

struct host gHost;

static pci_module_info* sPci;
static area_id sMmioArea = -1, sCarveArea = -1;
static uint64 sBar0, sBar0Size;
static uint8* sFw;
static spinlock sReportLock = B_SPINLOCK_INITIALIZER;
static char sReport[REPORT_SIZE];
static size_t sReportLen;
static const char* sDevices[] = { DEVICE_NAME, NULL };

/* backends linked into this add-on (plan 1.1 rule 2; native is #2, later) */
static const dcn_backend_ops* const kBackends[] = { &dcn_backend_dc };

void
report(const char* fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	dprintf(DRIVER_NAME ": %s", line);
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sReportLock);
	size_t n = strlcpy(sReport + sReportLen, line, REPORT_SIZE - sReportLen);
	sReportLen += n < REPORT_SIZE - sReportLen ? n : REPORT_SIZE - 1 - sReportLen;
	release_spinlock(&sReportLock);
	restore_interrupts(cs);
}

static uint32
rd(uint32 byteOff)
{
	return host_rd32(&gHost, byteOff / 4);
}

static bigtime_t
now_ns(void)
{
	return system_time() * 1000;
}

static uint32
le32(const uint8* p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

/* VBIOS from ACPI VFCT (p1b load_vbios; amdgpu_acpi_vfct_bios, BIO:470-520) */
static bool
load_vbios(void)
{
	acpi_module_info* acpi;
	void* table;
	bool ok = false;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK) {
		report("vfct: no ACPI module\n");
		return false;
	}
	if (acpi->get_table("VFCT", 1, &table) != B_OK || table == NULL) {
		report("vfct: no VFCT table\n");
		goto out;
	}
	const uint8* t = table;
	uint32 len = le32(t + 4);
	if (len < 0x4c) {
		report("vfct FAIL: too short\n");
		goto out;
	}
	for (uint32 off = le32(t + 0x34); off < len;) {
		const uint8* h = t + off;
		if (off + 0x1c > len)
			break;
		uint32 dev = le32(h + 4), func = le32(h + 8);
		uint32 vid = h[12] | h[13] << 8, did = h[14] | h[15] << 8;
		uint32 ilen = le32(h + 0x18);
		if ((uint64)off + 0x1c + ilen > len)
			break;
		off += 0x1c + ilen;
		if (ilen == 0 || vid != gHost.pci.vendor_id || did != gHost.pci.device_id
			|| dev != gHost.pci.device || func != gHost.pci.function)
			continue;
		const uint8* b = h + 0x1c;
		uint32 hs = ilen >= 0x4a ? (uint32)(b[0x48] | b[0x49] << 8) : 0;
		if (ilen < 0x49 || b[0] != 0x55 || b[1] != 0xaa || hs == 0 || hs + 8 > ilen
			|| memcmp(b + hs + 4, "ATOM", 4) != 0) {
			report("vfct FAIL: image is not an ATOM BIOS\n");
			goto out;
		}
		gHost.vbios = malloc(ilen);
		if (gHost.vbios == NULL)
			goto out;
		memcpy(gHost.vbios, b, ilen);
		gHost.vbios_size = ilen;
		report("vfct: VBIOS 0x%x bytes, ATOM header at 0x%x\n", ilen, hs);
		ok = true;
		goto out;
	}
	report("vfct FAIL: no image for this GPU\n");
out:
	put_module(B_ACPI_MODULE_NAME);
	return ok;
}

/* DMUB firmware image, read only; parsing and the PSP load stay in P1b's code */
static bool
load_firmware(void)
{
	struct stat st;
	int fd = open(FW_PATH, O_RDONLY);
	if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 0x30 || st.st_size > FW_MAX_SIZE) {
		report("fw: %s: %s\n", FW_PATH, fd < 0 ? strerror(errno) : "bad size");
		if (fd >= 0)
			close(fd);
		return false;
	}
	sFw = malloc(st.st_size);
	ssize_t n = sFw != NULL ? read_pos(fd, 0, sFw, st.st_size) : -1;
	close(fd);
	if (n != st.st_size || le32(sFw) != (uint32)st.st_size) {
		report("fw: read/size mismatch\n");
		return false;
	}
	gHost.fw.image = sFw;
	gHost.fw.image_size = st.st_size;
	gHost.fw.ucode_version = le32(sFw + 16);
	gHost.fw.psp_loaded = false;
	report("fw: %s 0x%lx bytes, ucode_version 0x%08x\n", FW_PATH,
		(unsigned long)st.st_size, gHost.fw.ucode_version);
	return true;
}

static void
map_carve_out(void)
{
	uint32 fbBase = rd(MMMC_VM_FB_LOCATION_BASE), fbTop = rd(MMMC_VM_FB_LOCATION_TOP);
	uint32 fbOff = rd(MMMC_VM_FB_OFFSET);
	uint64 vram = ((uint64)(fbTop & 0xffffff) << 24 | 0xffffff)
		- ((uint64)(fbBase & 0xffffff) << 24) + 1;
	uint64 phys = (uint64)(fbOff & 0xffffff) << 24;
	void* virt;
	if (fbBase == 0xffffffff || fbTop == 0xffffffff || fbOff == 0xffffffff || phys == 0
		|| (fbTop & 0xffffff) < (fbBase & 0xffffff) || CARVE_OFFSET + CARVE_MAP > vram) {
		report("carve-out: MMHUB FB_OFFSET 0x%08x / aperture unusable\n", fbOff);
		return;
	}
	gHost.fb_mc_base = (uint64)(fbBase & 0xffffff) << 24;
	gHost.carve_phys = phys + CARVE_OFFSET;
	gHost.carve_vram_off = CARVE_OFFSET;
	gHost.carve_size = CARVE_MAP;
	/* same mapping as P1b: carve-out system-physical alias, uncached */
	sCarveArea = map_physical_memory(DRIVER_NAME " carve-out", gHost.carve_phys, CARVE_MAP,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&virt);
	if (sCarveArea >= 0) {
		gHost.carve = virt;
		carve_init(gHost.carve + DC_CARVE_OFF,
			gHost.fb_mc_base + CARVE_OFFSET + DC_CARVE_OFF, DC_CARVE_SIZE);
	}
	report("carve-out: FB_OFFSET 0x%08x -> phys 0x%llx (VRAM 0x%llx of 0x%llx) %s;"
		" DC slice VRAM 0x%llx + 0x%x\n", fbOff, (unsigned long long)gHost.carve_phys,
		(unsigned long long)CARVE_OFFSET, (unsigned long long)vram,
		sCarveArea >= 0 ? "mapped" : strerror(sCarveArea),
		(unsigned long long)(CARVE_OFFSET + DC_CARVE_OFF), DC_CARVE_SIZE);
}

static void
free_all(void)
{
	worker_stop();
	if (sCarveArea >= 0)
		delete_area(sCarveArea);
	if (sMmioArea >= 0)
		delete_area(sMmioArea);
	sCarveArea = sMmioArea = -1;
	gHost.carve = NULL;
	gHost.mmio = NULL;
	free(sFw);
	free(gHost.vbios);
	sFw = NULL;
	gHost.vbios = NULL;
	if (sPci != NULL)
		put_module(B_PCI_MODULE_NAME);
	sPci = NULL;
}

static bool
find_gpu(pci_info* info)
{
	for (int32 i = 0; sPci->get_nth_pci_info(i, info) == B_OK; i++) {
		if (info->vendor_id == 0x1002
			&& (info->device_id == 0x1900 || info->device_id == 0x15bf)
			&& info->class_base == PCI_display)
			return true;
	}
	return false;
}

EXPORT status_t
init_hardware(void)
{
	pci_info info;
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPci) != B_OK)
		return B_ERROR;
	bool found = find_gpu(&info);
	put_module(B_PCI_MODULE_NAME);
	sPci = NULL;
	return found ? B_OK : B_ERROR;
}

EXPORT status_t
init_driver(void)
{
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPci) != B_OK) {
		sPci = NULL;
		return B_ERROR;
	}
	if (!find_gpu(&gHost.pci)) {
		free_all();
		return B_ERROR;
	}
	gHost.gate = GATE_CLOSED;
	report("P1c.0 GPU %04x:%04x rev %02x at %u:%u:%u (load is read-only; write gate"
		" closed)\n", gHost.pci.vendor_id, gHost.pci.device_id, gHost.pci.revision,
		gHost.pci.bus, gHost.pci.device, gHost.pci.function);
	for (size_t i = 0; i < sizeof(kBackends) / sizeof(kBackends[0]); i++)
		report("backend %zu: %s (abi %u)\n", i, kBackends[i]->name, kBackends[i]->abi);

	uint32 bar5 = gHost.pci.u.h0.base_registers[5] & PCI_address_memory_32_mask;
	uint32 bar5Size = gHost.pci.u.h0.base_register_sizes[5];
	sBar0 = (uint64)gHost.pci.u.h0.base_registers[1] << 32
		| (gHost.pci.u.h0.base_registers[0] & PCI_address_memory_32_mask);
	sBar0Size = (uint64)gHost.pci.u.h0.base_register_sizes[1] << 32
		| gHost.pci.u.h0.base_register_sizes[0];
	report("BAR0 0x%llx size 0x%llx, BAR5 0x%x size 0x%x\n", (unsigned long long)sBar0,
		(unsigned long long)sBar0Size, bar5, bar5Size);
	if (bar5 == 0 || bar5Size < P1A_MMIO_NEEDED) {
		report("BAR5 unusable\n");
		return B_OK;
	}
	void* virt;
	sMmioArea = map_physical_memory(DRIVER_NAME " mmio", bar5, bar5Size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (sMmioArea < 0) {
		report("map BAR5: %s\n", strerror(sMmioArea));
		return B_OK;
	}
	gHost.mmio = virt;
	gHost.mmio_size = bar5Size;
	map_carve_out();

	struct frame_buffer_boot_info* fb = get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	int64 haikuOff = p1a_haiku_vram_offset(rd, report, sBar0, sBar0Size,
		fb != NULL ? fb->physical_frame_buffer : 0);
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	bool gate = p1a_check_gate(rd, report, sBar0Size, haikuOff, &g);
	bool vbios = load_vbios();
	bool fw = load_firmware();

	gHost.ops = (dcn_host_ops){
		.rd32 = host_rd32,
		.wr32 = host_wr32,
		.carve_alloc = host_carve_alloc,
		.carve_free = host_carve_free,
		.vbios = gHost.vbios,
		.vbios_len = gHost.vbios_size,
		.fw = &gHost.fw,
		.run_big_stack = host_run_big_stack,
		.log = report,
		.now_ns = now_ns,
		.post_event = NULL,
		.pci_device = gHost.pci.device_id,
		.pci_revision = gHost.pci.revision,
		.fb_mc_base = gHost.fb_mc_base,
		.fb_phys_base = gHost.carve_phys - gHost.carve_vram_off,
	};
	report("P1c.0 ready: scanout gate %s, VBIOS %s, firmware %s; backend not created"
		" (P1c.1b)\n", gate ? "PASS" : "FAIL", vbios ? "ok" : "missing",
		fw ? "ok" : "missing");
	return B_OK;
}

EXPORT void
uninit_driver(void)
{
	free_all();
}

static status_t
rdcn_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}

static status_t
rdcn_close(void* cookie)
{
	return B_OK;
}

static status_t
rdcn_free(void* cookie)
{
	return B_OK;
}

static status_t
rdcn_control(void* cookie, uint32 op, void* arg, size_t len)
{
	return B_DEV_INVALID_IOCTL;
}

static status_t
rdcn_read(void* cookie, off_t pos, void* buf, size_t* len)
{
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sReportLock);
	size_t total = sReportLen;
	release_spinlock(&sReportLock);
	restore_interrupts(cs);
	if (pos < 0 || (size_t)pos >= total) {
		*len = 0;
		return B_OK;
	}
	size_t n = total - pos;
	if (n > *len)
		n = *len;
	if (user_memcpy(buf, sReport + pos, n) != B_OK) {
		*len = 0;
		return B_BAD_ADDRESS;
	}
	*len = n;
	return B_OK;
}

static status_t
rdcn_write(void* cookie, off_t pos, const void* buf, size_t* len)
{
	*len = 0;
	return B_NOT_ALLOWED;	/* no commands in P1c.0 */
}

static device_hooks sHooks = {
	rdcn_open, rdcn_close, rdcn_free, rdcn_control, rdcn_read, rdcn_write,
	NULL, NULL, NULL, NULL
};

EXPORT const char**
publish_devices(void)
{
	return sDevices;
}

EXPORT device_hooks*
find_device(const char* name)
{
	return strcmp(name, DEVICE_NAME) == 0 ? &sHooks : NULL;
}
