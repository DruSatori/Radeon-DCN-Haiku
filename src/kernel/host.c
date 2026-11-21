/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * radeon_dcn (P1c.1): the host and the driver hooks. Loading is read-only:
 * find the GPU, map BAR5 and the carve-out alias, read the NBIO revision
 * strap, copy the VBIOS out of the ACPI VFCT table, read the DMUB firmware
 * and PSP TOC, run the P1a scanout gate and the read-only connector probe,
 * and report. It writes no register and no VRAM and starts no thread.
 * Publishes /dev/misc/radeon_dcn; read() returns the report; write() takes
 * one command (each writes to the GPU except selftest; at most one of
 * dmub/create per boot, no retry, reboot to start over):
 *   selftest  P1c.1c: worker, big stack, FPU wrapper; no GPU access
 *   dmub      P1c.1a: PSP loads the DMCUB (psp.c), then the vendored dmub_srv
 *             takes over (sw_init, hw_init, NULL + QUERY_FEATURE_CAPS);
 *             write gate = P1b's set (DMCUB, DMUIF reset, MP0 mailbox)
 *   create    P1c.1b: dc_create only (no dc_hardware_init); write gate = the
 *             3 MP1 SMU mailbox registers with allowlisted messages
 *   hwinit-dry P1c.2a: dmub, then create (each with its gate as above),
 *             then dc_hardware_init with GATE_DRY: every write dropped
 *             except create's 10 audio/HPD registers; DMUB commands are
 *             logged and never reach the DMCUB (DMCUB registers are closed)
 *   hwinit    P1c.2b: as hwinit-dry with dc_hardware_init's writes real
 *             (GATE_OPEN minus the deny list, trace.c), VBIOS golden init
 *             skipped, then 60 s of lit-path sampling
 *   detect    P1c.3: as hwinit, then dc_link_detect on each physical link
 *             under GATE_DDC (DDC/I2C engine only) and each sink's EDID,
 *             then the 60 s sampling
 * After each: the write trace (refused writes per register) and the state.
 * /dev/misc/radeon_dcn_trace reads back every kept write (trace_read).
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
#define REPORT_SIZE	(256 * 1024)	/* hwinit-dry logs DMUB timeouts and warnings */
/*
 * NBIO 7.7 RCC_STRAP0_RCC_DEV0_EPF0_STRAP0 (nbio_7_7_0_offset.h:3506-3507,
 * dword 0x15, BASE_IDX 2; NBIO seg2 0xd20 from this box's IP discovery),
 * STRAP_ATI_REV_ID_DEV0_F0 bits 27:24 (nbio_7_7_0_sh_mask.h:29844, 29852);
 * read by nbio_v7_7_get_rev_id (nbio_v7_7.c:38-47).
 */
#define NBIO_STRAP0		((0xd20 + 0x15) * 4)
#define STRAP_ATI_REV_ID(v)	(((v) >> 24) & 0xf)

/* the backend status codes restated in dcn_backend.h must equal Haiku's */
_Static_assert(B_UNSUPPORTED == (INT32_MIN + 0x6000 + 14), "B_UNSUPPORTED");
_Static_assert(B_NO_INIT == INT32_MIN + 13 && B_BUSY == INT32_MIN + 14, "codes");
_Static_assert(B_BAD_VALUE == INT32_MIN + 5 && B_TIMED_OUT == INT32_MIN + 9, "codes");

EXPORT int32 api_version = B_CUR_DRIVER_API_VERSION;

struct host gHost;

static pci_module_info* sPci;
static area_id sMmioArea = -1, sCarveArea = -1;
static uint64 sBar0, sBar0Size;
static struct dcn_backend* sBackend;
static int32 sCommandRan;
static bool sReady;
static int64 sHaikuOff = -1;
static spinlock sReportLock = B_SPINLOCK_INITIALIZER;
static char sReport[REPORT_SIZE];
static size_t sReportLen;
#define TRACE_DEVICE	DEVICE_NAME "_trace"
static const char* sDevices[] = { DEVICE_NAME, TRACE_DEVICE, NULL };
static uint32 sStageSeq;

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
	if (sBackend != NULL)
		kBackends[0]->destroy(sBackend);
	sBackend = NULL;
	worker_stop();
	if (sCarveArea >= 0)
		delete_area(sCarveArea);
	if (sMmioArea >= 0)
		delete_area(sMmioArea);
	sCarveArea = sMmioArea = -1;
	gHost.carve = NULL;
	gHost.mmio = NULL;
	psp_free();
	free(gHost.vbios);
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
	report("P1c.1 GPU %04x:%04x rev %02x at %u:%u:%u (load is read-only; write gate"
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

	uint32 strap = rd(NBIO_STRAP0);
	gHost.hw_rev_id = STRAP_ATI_REV_ID(strap);
	report("nbio: RCC_DEV0_EPF0_STRAP0 [0x%05x] 0x%08x -> ATI_REV_ID 0x%x, hw_internal_rev"
		" (rev_id + 1, soc21.c GC 11.0.1) 0x%x\n", NBIO_STRAP0, strap, gHost.hw_rev_id,
		gHost.hw_rev_id + 1);

	struct frame_buffer_boot_info* fb = get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	sHaikuOff = p1a_haiku_vram_offset(rd, report, sBar0, sBar0Size,
		fb != NULL ? fb->physical_frame_buffer : 0);
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	bool gate = p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g);
	bool vbios = load_vbios();
	bool fw = psp_prepare();
	probe_connectors();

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
		.hw_rev_id = gHost.hw_rev_id,
		.fb_mc_base = gHost.fb_mc_base,
		.fb_phys_base = gHost.carve_phys - gHost.carve_vram_off,
	};
	sReady = gate && vbios && fw && gHost.carve != NULL;
	report("P1c.1 ready: scanout gate %s, VBIOS %s, firmware %s; commands selftest,"
		" dmub, create, hwinit-dry, hwinit, detect: %s\n", gate ? "PASS" : "FAIL", vbios ? "ok" : "missing",
		fw ? "ok" : "missing", sReady ? "allowed" : "REFUSED");
	return B_OK;
}

static void
report_state(const char* s)
{
	static char buf[8192];
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	if (sBackend != NULL && kBackends[0]->dump(sBackend, buf, sizeof(buf)) == B_OK) {
		/* report() lines are at most 255 bytes */
		for (char* l = buf; *l != '\0';) {
			char* e = strchr(l, '\n');
			size_t n = e != NULL ? (size_t)(e - l) : strlen(l);
			report("%s: %.*s\n", s, (int)(n < 230 ? n : 230), l);
			l += n + (e != NULL);
		}
	}
	report("%s: worker stack high water %u of 131072 bytes; register writes done %u"
		" refused %u out-of-BAR %u\n", s, worker_stack_high_water(), gHost.writes_done,
		gHost.writes_dropped, gHost.oob);
	report("%s: scanout gate after: %s\n", s,
		p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) ? "PASS" : "FAIL");
}

/* P1c.1a: PSP firmware load, then dmub_srv takes over (no DC) */
static status_t
cmd_dmub(void)
{
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	report("--- dmub (P1c.1a)\n");
	if (!p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) || !psp_checks(&g)) {
		report("dmub: refused: checks failed now (nothing written)\n");
		return B_NOT_ALLOWED;
	}
	status_t st = worker_start();
	if (st != B_OK)
		return st;
	uint32 seq = trace_seq();
	gHost.gate = GATE_DMUB;
	st = psp_load_dmcub();
	if (st == B_OK) {
		gHost.ops.create_stop = DCN_CREATE_STOP_AFTER_FW;
		st = kBackends[0]->create(&gHost.ops, &gHost, &sBackend);
	}
	gHost.gate = GATE_CLOSED;
	trace_report(seq, true);
	report_state("dmub");
	report("dmub: %s\n", st == B_OK ? "DONE" : "FAILED (no retry; reboot)");
	return st;
}

/* P1c.1b: dc_create with only the SMU mailbox open */
static status_t
cmd_create(void)
{
	report("--- create (P1c.1b)\n");
	status_t st = worker_start();
	if (st != B_OK)
		return st;
	uint32 seq = trace_seq();
	gHost.gate = GATE_SMU;
	gHost.ops.create_stop = DCN_CREATE_STOP_AFTER_CORE;
	bigtime_t t0 = system_time();
	st = kBackends[0]->create(&gHost.ops, &gHost, &sBackend);
	gHost.gate = GATE_CLOSED;
	report("create: dc_create %s after %lld us\n", st == B_OK ? "returned a dc" : "FAILED",
		(long long)(system_time() - t0));
	trace_report(seq, false);
	report_state("create");
	if (sBackend != NULL) {
		uint32 n = kBackends[0]->connector_count(sBackend);
		for (uint32 i = 0; i < n; i++) {
			dcn_connector_info ci;
			if (kBackends[0]->connector_info(sBackend, i, &ci) == B_OK)
				report("create: connector %u %s kind %u flags 0x%x\n", i, ci.name,
					ci.kind, ci.flags);
		}
	}
	return st;
}

/* backend stage -> write gate for hwinit(-dry); summarizes the stage that ended */
static void
host_stage(void* h, uint32 stage)
{
	static const int kGate[] = { GATE_CLOSED, GATE_DMUB, GATE_SMU, GATE_DRY };
	if (stage != DCN_STAGE_FW)
		trace_report(sStageSeq, false);
	sStageSeq = trace_seq();
	gHost.gate = stage < sizeof(kGate) / sizeof(kGate[0]) ? kGate[stage] : GATE_CLOSED;
	if (stage == DCN_STAGE_HWINIT && gHost.ops.create_stop == DCN_CREATE_HWINIT)
		gHost.gate = GATE_OPEN;
	report("--- stage %u from write seq %u: gate %d\n", stage, sStageSeq, gHost.gate);
}

/*
 * P1c.2b stand-in for "picture unchanged for 60 s": once a second, the lit
 * path's HUBP0 address and EARLIEST_INUSE, OTG0 enable/status and frame
 * counter (must advance), DIG1 BE enable and HPD1 sense (offsets: p1a_gate.h,
 * probe.c; OTG0_OTG_STATUS 0x14024, _FRAME_COUNT 0x14030 bits 23:0).
 */
static bool
sample_lit_path(const char* s, int seconds)
{
	uint64 addr0 = 0, inuse0 = 0;
	uint32 frame0 = 0, stalls = 0, moved = 0, dark = 0;
	for (int i = 0; i <= seconds; i++) {
		if (i > 0)
			snooze(1000000);
		uint64 addr = (uint64)(rd(HUBP0_ADDRESS_HIGH) & 0xffff) << 32 | rd(HUBP0_ADDRESS);
		uint64 inuse = (uint64)(rd(HUBP0_EARLIEST_INUSE_HIGH) & 0xffff) << 32
			| rd(HUBP0_EARLIEST_INUSE);
		uint32 otg = rd(0x14004), status = rd(0x14024), frame = rd(0x14030) & 0xffffff;
		uint32 be = rd(0x159c8), hpd = rd(0x14f70);
		if (i == 0) {
			addr0 = addr;
			inuse0 = inuse;
		} else {
			stalls += frame == frame0;
			moved += addr != addr0 || inuse != inuse0;
		}
		dark += !(otg & 1) || !(be & 1) || !((hpd >> 1) & 1);
		report("%s: t+%2d s HUBP0 addr 0x%llx inuse 0x%llx OTG0 ctl 0x%08x status 0x%08x"
			" frame %u DIG1 BE_EN 0x%08x HPD1 0x%08x sense %u\n", s, i,
			(unsigned long long)addr, (unsigned long long)inuse, otg, status, frame, be,
			hpd, (hpd >> 1) & 1);
		frame0 = frame;
	}
	bool ok = stalls == 0 && moved == 0 && dark == 0;
	report("%s: %d s sampling %s: frame counter stalled %u, HUBP0 address changed %u,"
		" OTG0/DIG1 BE/HPD1 off %u\n", s, seconds, ok ? "PASS" : "FAIL", stalls, moved, dark);
	return ok;
}

/* P1c.3: EDID bytes, block checksums and the base block's detailed timings */
static void
report_edid(uint32 conn, const uint8* e, size_t len)
{
	for (size_t i = 0; i < len; i += 32) {
		char hex[65] = "";
		for (size_t j = 0; j < 32 && i + j < len; j++)
			snprintf(hex + 2 * j, 3, "%02x", e[i + j]);
		report("detect: link %u edid %03x: %s\n", conn, (unsigned)i, hex);
	}
	for (size_t b = 0; b + 128 <= len; b += 128) {
		uint8 sum = 0;
		for (int i = 0; i < 128; i++)
			sum += e[b + i];
		report("detect: link %u edid block %u tag 0x%02x checksum %s\n", conn,
			(unsigned)(b / 128), e[b], sum == 0 ? "ok" : "BAD");
	}
	/* the first detailed timing is the preferred mode (EDID 1.3+) */
	for (int d = 54; d <= 108 && len >= 128; d += 18) {
		const uint8* t = e + d;
		uint32 khz = (t[0] | t[1] << 8) * 10;
		if (khz == 0)
			continue;	/* display descriptor, not a timing */
		uint32 ha = t[2] | (t[4] >> 4) << 8, hb = t[3] | (t[4] & 0xf) << 8;
		uint32 va = t[5] | (t[7] >> 4) << 8, vb = t[6] | (t[7] & 0xf) << 8;
		if (ha + hb == 0 || va + vb == 0)
			continue;
		uint32 mhz = (uint32)((uint64)khz * 1000000 / ((ha + hb) * (va + vb)));
		report("detect: link %u %s timing %ux%u@%u.%03u Hz pixel clock %u kHz htotal %u"
			" vtotal %u%s\n", conn, d == 54 ? "preferred" : "detailed", ha, va, mhz / 1000,
			mhz % 1000, khz, ha + hb, va + vb, t[17] & 0x80 ? " interlaced" : "");
	}
}

/* P1c.3: detect every physical link with only the DDC/I2C engine writable */
static void
detect_links(void)
{
	static uint8 edid[2048];
	uint32 seq = trace_seq(), n = kBackends[0]->connector_count(sBackend);
	report("--- detect from write seq %u: gate %d (DDC/I2C only)\n", seq, GATE_DDC);
	for (uint32 i = 0; i < n; i++) {
		dcn_connection c;
		memset(&c, 0, sizeof(c));
		gHost.gate = GATE_DDC;
		bigtime_t t0 = system_time();
		status_t st = kBackends[0]->detect(sBackend, i, &c);
		gHost.gate = GATE_CLOSED;
		report("detect: link %u: %s, connected %u, %lld us\n", i,
			st == B_UNSUPPORTED ? "skipped (not a physical connector)"
				: st == B_OK ? "detected" : "FAILED", c.connected,
			(long long)(system_time() - t0));
		size_t len = sizeof(edid);
		if (st == B_OK && c.connected
			&& kBackends[0]->read_edid(sBackend, i, edid, &len) == B_OK)
			report_edid(i, edid, len);
	}
	trace_report(seq, false);
	report("detect: writes from seq %u to %u in /dev/" TRACE_DEVICE "; deny list hits %u;"
		" REG_WAIT timeouts %u\n", seq, trace_seq(), trace_deny_hits(),
		hdcn_regwait_timeouts());
}

/*
 * P1c.2a (dry): dmub, create, then dc_hardware_init with every write dropped.
 * P1c.2b: the same with dc_hardware_init's writes real (GATE_OPEN: all but
 * the deny list, trace.c) and bios_golden_init skipped (dc_backend.c), then
 * 60 s of lit-path sampling. P1c.3 (detect): hwinit, then detect_links
 * before the sampling.
 */
static status_t
cmd_hwinit(bool dry, bool detect)
{
	const char* s = detect ? "detect" : dry ? "hwinit-dry" : "hwinit";
	struct p1a_gate g;
	memset(&g, 0, sizeof(g));
	report("--- %s (P1c.%s)\n", s, detect ? "3" : dry ? "2a" : "2b");
	if (!p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) || !psp_checks(&g)) {
		report("%s: refused: checks failed now (nothing written)\n", s);
		return B_NOT_ALLOWED;
	}
	status_t st = worker_start();
	if (st != B_OK)
		return st;
	sStageSeq = trace_seq();
	gHost.gate = GATE_DMUB;
	st = psp_load_dmcub();
	bigtime_t t0 = system_time();
	if (st == B_OK) {
		gHost.ops.create_stop = dry ? DCN_CREATE_DRY_HWINIT : DCN_CREATE_HWINIT;
		gHost.ops.stage = host_stage;
		st = kBackends[0]->create(&gHost.ops, &gHost, &sBackend);
	}
	bool hw = gHost.gate == (dry ? GATE_DRY : GATE_OPEN);
	gHost.gate = GATE_CLOSED;
	report("%s: %s after %lld us; REG_WAIT timeouts %u; deny list hits %u\n", s,
		!hw ? "did not reach dc_hardware_init" : st == B_OK ? "dc_hardware_init returned"
			: "dc_hardware_init FAILED", (long long)(system_time() - t0),
		hdcn_regwait_timeouts(), trace_deny_hits());
	trace_report(sStageSeq, false);
	report_state(s);
	report("%s: dc_hardware_init writes from seq %u to %u in /dev/" TRACE_DEVICE "\n", s,
		sStageSeq, trace_seq());
	if (detect && hw && st == B_OK)
		detect_links();
	if (!dry && hw) {
		sample_lit_path(s, 60);
		report("%s: scanout gate after 60 s: %s\n", s,
			p1a_check_gate(rd, report, sBar0Size, sHaikuOff, &g) ? "PASS" : "FAIL");
	}
	return st;
}

EXPORT void
uninit_driver(void)
{
	/* do not leave the PSP pointing at our ring (as P1b) */
	if (gHost.mmio != NULL) {
		gHost.gate = GATE_DMUB;
		psp_ring_stop("unload");
		gHost.gate = GATE_CLOSED;
	}
	free_all();
}

static status_t
rdcn_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = strcmp(name, TRACE_DEVICE) == 0 ? (void*)1 : NULL;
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
	if (cookie != NULL) {
		*len = trace_read(pos, buf, *len);
		return B_OK;
	}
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
	char cmd[16];
	size_t n = *len < sizeof(cmd) - 1 ? *len : sizeof(cmd) - 1;
	if (cookie != NULL) {
		*len = 0;
		return B_NOT_ALLOWED;
	}
	if (user_memcpy(cmd, buf, n) != B_OK) {
		*len = 0;
		return B_BAD_ADDRESS;
	}
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == ' '))
		cmd[--n] = '\0';
	if (strcmp(cmd, "selftest") == 0) {
		worker_selftest();
		return B_OK;
	}
	if (strcmp(cmd, "dmub") != 0 && strcmp(cmd, "create") != 0
		&& strcmp(cmd, "hwinit-dry") != 0 && strcmp(cmd, "hwinit") != 0
		&& strcmp(cmd, "detect") != 0) {
		*len = 0;
		return B_BAD_VALUE;
	}
	if (!sReady) {
		report("%s: refused: load-time checks failed\n", cmd);
		*len = 0;
		return B_NOT_ALLOWED;
	}
	if (atomic_test_and_set(&sCommandRan, 1, 0) != 0) {
		report("%s: refused: dmub/create/hwinit-dry already ran this boot (reboot)\n", cmd);
		*len = 0;
		return B_BUSY;
	}
	status_t st = strcmp(cmd, "dmub") == 0 ? cmd_dmub()
		: strcmp(cmd, "create") == 0 ? cmd_create()
		: cmd_hwinit(strcmp(cmd, "hwinit-dry") == 0, strcmp(cmd, "detect") == 0);
	if (st != B_OK)
		*len = 0;
	return st;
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
	return strcmp(name, DEVICE_NAME) == 0 || strcmp(name, TRACE_DEVICE) == 0 ? &sHooks : NULL;
}
