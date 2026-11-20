/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * amdgpu_p0: P0 bring-up probe for AMD Phoenix/Hawk Point APUs on Haiku.
 * - finds the GPU (1002:1900 or 1002:15bf) without claiming it
 * - maps BAR5 read-only and logs three registers (no register writes)
 * - loads the PSP and DMUB firmware into kernel memory and validates the
 *   AMD common firmware header (nothing is sent to the GPU)
 * - publishes /dev/misc/amdgpu_p0, whose read() returns the report
 */

#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>
#include <FindDirectory.h>

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DRIVER_NAME	"amdgpu_p0"
#define DEVICE_NAME	"misc/" DRIVER_NAME

/* dword register offsets (same as amdgpu_ipdisc.c / amdgpu_discovery.c) */
#define mmRCC_CONFIG_MEMSIZE	0xde3
#define mmIP_DISCOVERY_VERSION	0x16A00
#define mmMP0_SMN_C2PMSG_33		0x16061

#define MAX_FW_SIZE		(4 * 1024 * 1024)
#define REPORT_SIZE		4096

int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sFirmware[] = {
	"psp_13_0_4_toc.bin",
	"psp_13_0_4_ta.bin",
	"dcn_3_1_4_dmcub.bin",
};
#define FW_COUNT (sizeof(sFirmware) / sizeof(sFirmware[0]))

static pci_module_info* sPci = NULL;
static pci_info sInfo;
static area_id sMmioArea = -1;
static void* sFw[FW_COUNT];
static size_t sFwSize[FW_COUNT];
static char* sReport = NULL;
static size_t sReportLen = 0;
static const char* sDevices[] = { DEVICE_NAME, NULL };

/* append to the report and to the syslog */
static void
report(const char* fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	dprintf(DRIVER_NAME ": %s", line);
	if (sReport != NULL && sReportLen < REPORT_SIZE - 1) {
		size_t n = strlcpy(sReport + sReportLen, line, REPORT_SIZE - sReportLen);
		sReportLen += n < REPORT_SIZE - sReportLen ? n : REPORT_SIZE - 1 - sReportLen;
	}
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

static void
probe_mmio(void)
{
	uint32 base = sInfo.u.h0.base_registers[5];
	uint32 size = sInfo.u.h0.base_register_sizes[5];
	uint32 flags = sInfo.u.h0.base_register_flags[5];
	if ((flags & PCI_address_space) != 0 || base == 0
		|| size < (mmIP_DISCOVERY_VERSION + 1) * 4) {
		report("FAIL: unexpected BAR5 base 0x%" B_PRIx32 " size 0x%" B_PRIx32
			" flags 0x%" B_PRIx32 "\n", base, size, flags);
		return;
	}
	void* virt = NULL;
	sMmioArea = map_physical_memory(DRIVER_NAME " mmio", base & PCI_address_memory_32_mask,
		size, B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA, &virt);
	if (sMmioArea < 0) {
		report("FAIL: map BAR5: %s\n", strerror(sMmioArea));
		return;
	}
	const volatile uint32* r = (const volatile uint32*)virt;
	uint32 memsize = r[mmRCC_CONFIG_MEMSIZE];
	report("BAR5 0x%" B_PRIx32 " size 0x%" B_PRIx32 " mapped read-only\n",
		base, size);
	report("RCC_CONFIG_MEMSIZE=0x%08" B_PRIx32 " (%" B_PRIu32 " MiB)\n",
		memsize, memsize);
	report("IP_DISCOVERY_VERSION=0x%08" B_PRIx32 "\n", r[mmIP_DISCOVERY_VERSION]);
	report("MP0_SMN_C2PMSG_33=0x%08" B_PRIx32 "\n", r[mmMP0_SMN_C2PMSG_33]);
}

/* reads <dir>/amdgpu/<name>; returns B_ENTRY_NOT_FOUND if absent */
static status_t
read_file(directory_which which, const char* name, void** _buf, size_t* _size,
	char* path, size_t pathLen)
{
	if (find_directory(which, -1, false, path, pathLen) != B_OK)
		return B_ENTRY_NOT_FOUND;
	strlcat(path, "/firmware/amdgpu/", pathLen);
	strlcat(path, name, pathLen);

	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return B_ENTRY_NOT_FOUND;
	struct stat st;
	status_t status = B_OK;
	void* buf = NULL;
	if (fstat(fd, &st) != 0)
		status = B_IO_ERROR;
	else if (st.st_size <= 0 || st.st_size > MAX_FW_SIZE)
		status = B_BAD_DATA;
	else if ((buf = malloc(st.st_size)) == NULL)
		status = B_NO_MEMORY;
	else if (read(fd, buf, st.st_size) != st.st_size)
		status = B_IO_ERROR;
	close(fd);
	if (status != B_OK) {
		free(buf);
		return status;
	}
	*_buf = buf;
	*_size = st.st_size;
	return B_OK;
}

static uint32
le32(const uint8* p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

static void
load_firmware(void)
{
	/* non-packaged first so a user copy overrides the packaged one */
	static const directory_which dirs[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY, B_SYSTEM_DATA_DIRECTORY };
	for (size_t i = 0; i < FW_COUNT; i++) {
		char path[B_PATH_NAME_LENGTH];
		status_t status = B_ENTRY_NOT_FOUND;
		for (size_t d = 0; d < 2 && status == B_ENTRY_NOT_FOUND; d++)
			status = read_file(dirs[d], sFirmware[i], &sFw[i], &sFwSize[i],
				path, sizeof(path));
		if (status != B_OK) {
			report("FAIL: amdgpu/%s: %s\n", sFirmware[i], strerror(status));
			continue;
		}
		const uint8* p = sFw[i];
		size_t n = sFwSize[i];
		uint32 sum = 0;
		for (size_t k = 0; k < n; k++)
			sum += p[k];
		report("%s: %lu bytes, sum32 0x%08" B_PRIx32 "\n", path,
			(unsigned long)n, sum);
		if (n < 32) {
			report("FAIL: %s: shorter than common_firmware_header\n",
				sFirmware[i]);
			continue;
		}
		/* struct common_firmware_header (amdgpu_ucode.h), little endian */
		uint32 sizeBytes = le32(p), headerSize = le32(p + 4);
		uint16 hdrMajor = p[8] | p[9] << 8, hdrMinor = p[10] | p[11] << 8;
		uint16 ipMajor = p[12] | p[13] << 8, ipMinor = p[14] | p[15] << 8;
		uint32 ucodeVer = le32(p + 16), ucodeSize = le32(p + 20);
		uint32 ucodeOff = le32(p + 24);
		report("  hdr v%u.%u hdr_size %" B_PRIu32 " size_bytes %" B_PRIu32
			" ip %u.%u ucode_ver 0x%08" B_PRIx32 " ucode %" B_PRIu32 "@%" B_PRIu32
			"\n", hdrMajor, hdrMinor, headerSize, sizeBytes, ipMajor, ipMinor,
			ucodeVer, ucodeSize, ucodeOff);
		if (sizeBytes != n)
			report("FAIL: %s: size_bytes %" B_PRIu32 " != file size %lu\n",
				sFirmware[i], sizeBytes, (unsigned long)n);
		else if (hdrMajor < 1 || hdrMajor > 2 || headerSize < 32
			|| headerSize > n)
			report("FAIL: %s: bad header version/size\n", sFirmware[i]);
		else if ((uint64)ucodeOff + ucodeSize > n)
			report("FAIL: %s: ucode range past end of file\n", sFirmware[i]);
		else
			report("  OK: %s header valid\n", sFirmware[i]);
	}
}

static void
free_all(void)
{
	for (size_t i = 0; i < FW_COUNT; i++) {
		free(sFw[i]);
		sFw[i] = NULL;
	}
	if (sMmioArea >= 0)
		delete_area(sMmioArea);
	sMmioArea = -1;
	free(sReport);
	sReport = NULL;
	sReportLen = 0;
	if (sPci != NULL)
		put_module(B_PCI_MODULE_NAME);
	sPci = NULL;
}

status_t
init_hardware(void)
{
	pci_module_info* pci;
	pci_info info;
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&pci) != B_OK)
		return B_ERROR;
	sPci = pci;
	bool found = find_gpu(&info);
	sPci = NULL;
	put_module(B_PCI_MODULE_NAME);
	return found ? B_OK : B_ERROR;
}

status_t
init_driver(void)
{
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&sPci) != B_OK) {
		sPci = NULL;
		return B_ERROR;
	}
	if (!find_gpu(&sInfo)) {
		free_all();
		return B_ERROR;
	}
	sReport = malloc(REPORT_SIZE);
	if (sReport == NULL) {
		free_all();
		return B_NO_MEMORY;
	}
	sReport[0] = '\0';
	report("GPU %04x:%04x rev %02x at %u:%u:%u\n", sInfo.vendor_id,
		sInfo.device_id, sInfo.revision, sInfo.bus, sInfo.device,
		sInfo.function);
	probe_mmio();
	load_firmware();
	return B_OK;
}

void
uninit_driver(void)
{
	free_all();
}

static status_t
p0_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}

static status_t
p0_close(void* cookie)
{
	return B_OK;
}

static status_t
p0_free(void* cookie)
{
	return B_OK;
}

static status_t
p0_control(void* cookie, uint32 op, void* arg, size_t len)
{
	return B_DEV_INVALID_IOCTL;
}

static status_t
p0_read(void* cookie, off_t pos, void* buf, size_t* len)
{
	if (pos < 0 || (size_t)pos >= sReportLen) {
		*len = 0;
		return B_OK;
	}
	size_t n = sReportLen - pos;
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
p0_write(void* cookie, off_t pos, const void* buf, size_t* len)
{
	*len = 0;
	return B_NOT_ALLOWED;
}

static device_hooks sHooks = {
	p0_open, p0_close, p0_free, p0_control, p0_read, p0_write,
	NULL, NULL, NULL, NULL
};

const char**
publish_devices(void)
{
	return sDevices;
}

device_hooks*
find_device(const char* name)
{
	return strcmp(name, DEVICE_NAME) == 0 ? &sHooks : NULL;
}
