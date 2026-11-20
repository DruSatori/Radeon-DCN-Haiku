/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * radeon_dcn_p1a: P1a GOP plane flip test for the Radeon 780M (DCN 3.1.4).
 * Register offsets and their sources (AMD MIT notice) are in p1a_gate.h.
 *
 * - Loading is read-only: maps BAR5 and the start of BAR0, runs the P1a gate
 *   and the test-buffer checks, and publishes /dev/misc/radeon_dcn_p1a.
 * - write() of "flip" (only if both checks pass, re-run at that moment):
 *   copies the live GOP frame into a buffer at VRAM offset 32 MiB through
 *   BAR0, draws a magenta box, and points HUBP0 at it by writing
 *   DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH then _ADDRESS (the order
 *   hubp3_program_surface_flip_and_addr uses, dc/hubp/dcn30/dcn30_hubp.c).
 * - A one-shot kernel timer writes the saved address back after 5 s. The
 *   address is also restored if the flip is not confirmed within 100 ms, on
 *   a second "flip" while flipped, and on unload.
 * - Those two HUBP0 registers are the only registers this driver writes.
 * - read() returns the report.
 */

#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>

#include <boot_item.h>
#include <frame_buffer_console.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "p1a_gate.h"

#define DRIVER_NAME	"radeon_dcn_p1a"
#define DEVICE_NAME	"misc/" DRIVER_NAME
#define REPORT_SIZE	16384
#define RESTORE_DELAY	5000000		/* hold the test buffer 5 s */
#define POLL_TIMEOUT	100000		/* flip / restore confirmation */
#define BAR0_MAP_SIZE	(64ull << 20)	/* GOP surface + test buffer */
#define BOX_W		400
#define BOX_H		200
#define BOX_BORDER	8
#define MAGENTA		0xffff00ffu
#define WHITE		0xffffffffu

int32 api_version = B_CUR_DRIVER_API_VERSION;

enum { IDLE, FLIPPED, RESTORED };

static pci_module_info* sPci;
static pci_info sInfo;
static area_id sMmioArea = -1, sFbArea = -1;
static volatile uint32* sMmio;
static volatile uint32* sFb;		/* BAR0, first BAR0_MAP_SIZE bytes */
static uint64 sBar0, sBar0Size;
static int64 sHaikuOff = -1;
static bool sAllowed;

static spinlock sLock = B_SPINLOCK_INITIALIZER;	/* state + HUBP0 writes */
static int sState = IDLE;
static bool sShutdown;
static uint32 sSavedHi, sSavedLo, sSavedFlip, sNewHi, sNewLo;
static timer sRestoreTimer, sVerifyTimer;
static int sVerifyTries;

static spinlock sReportLock = B_SPINLOCK_INITIALIZER;
static char sReport[REPORT_SIZE];
static size_t sReportLen;
static const char* sDevices[] = { DEVICE_NAME, NULL };

/* append to the report and the syslog; safe from timer hooks */
static void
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
rd(uint32 off)
{
	return sMmio[off / 4];
}

static uint64
addr64(uint32 hi, uint32 lo)
{
	return (uint64)(hi & 0xffff) << 32 | lo;
}

/* the only register write in this driver; caller holds sLock */
static void
write_hubp0_address(uint32 hi, uint32 lo)
{
	sMmio[HUBP0_ADDRESS_HIGH / 4] = hi;
	sMmio[HUBP0_ADDRESS / 4] = lo;
}

/* lock + interrupts off; usable from thread context */
static cpu_status
lock(void)
{
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sLock);
	return cs;
}

static void
unlock(cpu_status cs)
{
	release_spinlock(&sLock);
	restore_interrupts(cs);
}

/* poll until EARLIEST_INUSE == want and no flip pending; returns usecs or -1 */
static bigtime_t
poll_inuse(uint64 want, const char* what)
{
	bigtime_t t0 = system_time(), dt;
	uint32 flip = 0;
	uint64 e = 0;
	do {
		flip = rd(HUBP0_FLIP_CONTROL);
		e = p1a_earliest(rd);
		dt = system_time() - t0;
		if (flip == 0xffffffff)
			break;
		if (!((flip >> 8) & 1) && e == want) {
			report("%s confirmed after %lld us: EARLIEST_INUSE 0x%llx"
				" FLIP_CONTROL 0x%08x\n", what, (long long)dt,
				(unsigned long long)e, flip);
			return dt;
		}
		snooze(100);
	} while (dt < POLL_TIMEOUT);
	report("%s NOT confirmed after %lld us: EARLIEST_INUSE 0x%llx (want 0x%llx)"
		" FLIP_CONTROL 0x%08x\n", what, (long long)dt, (unsigned long long)e,
		(unsigned long long)want, flip);
	return -1;
}

static int32
verify_hook(timer* t)
{
	uint64 e = p1a_earliest(rd);
	uint32 flip = rd(HUBP0_FLIP_CONTROL);
	bool done = !((flip >> 8) & 1) && e == addr64(sSavedHi, sSavedLo);
	report("timer restore check %d: EARLIEST_INUSE 0x%llx FLIP_CONTROL 0x%08x"
		" -> %s\n", sVerifyTries, (unsigned long long)e, flip,
		done ? "restored" : "not yet");
	if (!done && ++sVerifyTries < 5 && !sShutdown)
		add_timer(&sVerifyTimer, verify_hook, 20000, B_ONE_SHOT_RELATIVE_TIMER);
	return B_HANDLED_INTERRUPT;
}

static int32
restore_hook(timer* t)
{
	bool did = false;
	acquire_spinlock(&sLock);	/* hooks run with interrupts disabled */
	if (sState == FLIPPED) {
		write_hubp0_address(sSavedHi, sSavedLo);
		sState = RESTORED;
		did = true;
	}
	release_spinlock(&sLock);
	if (did) {
		report("timer: restored ADDRESS_HIGH 0x%08x ADDRESS 0x%08x\n",
			sSavedHi, sSavedLo);
		sVerifyTries = 0;
		if (!sShutdown)
			add_timer(&sVerifyTimer, verify_hook, 50000,
				B_ONE_SHOT_RELATIVE_TIMER);
	}
	return B_HANDLED_INTERRUPT;
}

/* thread context: restore if flipped, then cancel the timer and verify */
static void
do_restore(const char* why)
{
	cpu_status cs = lock();
	bool did = sState == FLIPPED;
	if (did) {
		write_hubp0_address(sSavedHi, sSavedLo);
		sState = RESTORED;
	}
	unlock(cs);
	cancel_timer(&sRestoreTimer);
	if (did) {
		report("restore (%s): ADDRESS_HIGH 0x%08x ADDRESS 0x%08x\n", why,
			sSavedHi, sSavedLo);
		poll_inuse(addr64(sSavedHi, sSavedLo), "restore");
	}
}

static bool
run_checks(struct p1a_gate* g, uint64* bufOff)
{
	bool gate = p1a_check_gate(rd, report, sBar0Size, sHaikuOff, g);
	bool buf = p1a_check_buffer(rd, report, g, sBar0Size, bufOff);
	if (gate && buf && *bufOff + g->surfBytes > BAR0_MAP_SIZE) {
		report("buffer end 0x%llx past the BAR0 mapping\n",
			(unsigned long long)(*bufOff + g->surfBytes));
		buf = false;
	}
	return gate && buf && sFb != NULL;
}

/* copy the GOP frame to the buffer and draw a bordered magenta box */
static void
fill_buffer(const struct p1a_gate* g, uint64 bufOff)
{
	volatile uint32* dst = sFb + bufOff / 4;
	size_t n = g->surfBytes / 4;
	for (size_t i = 0; i < n; i++)
		dst[i] = sFb[i];
	uint32 x0 = (g->width - BOX_W) / 2, y0 = (g->height - BOX_H) / 2;
	for (uint32 y = 0; y < BOX_H; y++) {
		volatile uint32* row = dst + (size_t)(y0 + y) * g->pitchPx + x0;
		for (uint32 x = 0; x < BOX_W; x++) {
			bool edge = x < BOX_BORDER || y < BOX_BORDER
				|| x >= BOX_W - BOX_BORDER || y >= BOX_H - BOX_BORDER;
			row[x] = edge ? WHITE : MAGENTA;
		}
	}
	report("buffer filled: %lu dwords copied, %ux%u box at (%u,%u)\n",
		(unsigned long)n, BOX_W, BOX_H, x0, y0);
}

static status_t
flip(void)
{
	cpu_status cs = lock();
	int state = sState;
	unlock(cs);
	if (state == FLIPPED) {
		report("flip refused: already flipped; restoring now\n");
		do_restore("second flip");
		return B_BUSY;
	}
	if (!sAllowed) {
		report("flip refused: load-time checks failed\n");
		return B_NOT_ALLOWED;
	}
	report("--- flip requested: re-running checks\n");
	struct p1a_gate g;
	uint64 bufOff;
	if (!run_checks(&g, &bufOff) || g.width < BOX_W || g.height < BOX_H) {
		report("flip refused: checks failed now\n");
		return B_NOT_ALLOWED;
	}
	fill_buffer(&g, bufOff);

	uint64 newMc = g.fbStart + bufOff;
	cs = lock();
	if (sState == FLIPPED) {
		unlock(cs);
		return B_BUSY;
	}
	sSavedHi = rd(HUBP0_ADDRESS_HIGH);
	sSavedLo = rd(HUBP0_ADDRESS);
	sSavedFlip = rd(HUBP0_FLIP_CONTROL);
	sNewHi = (sSavedHi & ~0xffffu) | (uint32)(newMc >> 32);
	sNewLo = (uint32)newMc;
	bool same = addr64(sSavedHi, sSavedLo) == g.mc;
	if (same) {
		write_hubp0_address(sNewHi, sNewLo);
		sState = FLIPPED;
	}
	unlock(cs);
	if (!same) {
		report("flip refused: address changed since the gate (0x%llx)\n",
			(unsigned long long)addr64(sSavedHi, sSavedLo));
		return B_NOT_ALLOWED;
	}
	bigtime_t t0 = system_time();
	report("flip: saved ADDRESS_HIGH 0x%08x ADDRESS 0x%08x FLIP_CONTROL 0x%08x;"
		" wrote ADDRESS_HIGH 0x%08x then ADDRESS 0x%08x (MC 0x%llx)\n",
		sSavedHi, sSavedLo, sSavedFlip, sNewHi, sNewLo,
		(unsigned long long)newMc);
	status_t st = add_timer(&sRestoreTimer, restore_hook, RESTORE_DELAY,
		B_ONE_SHOT_RELATIVE_TIMER);
	if (st != B_OK) {
		report("add_timer failed: %s\n", strerror(st));
		do_restore("no timer");
		return st;
	}
	if (poll_inuse(newMc, "flip") < 0) {
		do_restore("flip not confirmed");
		return B_TIMED_OUT;
	}
	report("flip held; timer restores in %lld us\n",
		(long long)(RESTORE_DELAY - (system_time() - t0)));
	return B_OK;
}

static void
free_all(void)
{
	if (sFbArea >= 0)
		delete_area(sFbArea);
	if (sMmioArea >= 0)
		delete_area(sMmioArea);
	sFbArea = sMmioArea = -1;
	sFb = NULL;
	sMmio = NULL;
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

status_t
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
	report("GPU %04x:%04x rev %02x at %u:%u:%u (load is read-only)\n",
		sInfo.vendor_id, sInfo.device_id, sInfo.revision, sInfo.bus,
		sInfo.device, sInfo.function);

	uint32 bar5 = sInfo.u.h0.base_registers[5] & PCI_address_memory_32_mask;
	uint32 bar5Size = sInfo.u.h0.base_register_sizes[5];
	sBar0 = (uint64)sInfo.u.h0.base_registers[1] << 32
		| (sInfo.u.h0.base_registers[0] & PCI_address_memory_32_mask);
	sBar0Size = (uint64)sInfo.u.h0.base_register_sizes[1] << 32
		| sInfo.u.h0.base_register_sizes[0];
	report("BAR0 0x%llx size 0x%llx, BAR5 0x%x size 0x%x\n",
		(unsigned long long)sBar0, (unsigned long long)sBar0Size, bar5, bar5Size);
	if (bar5 == 0 || bar5Size < P1A_MMIO_NEEDED) {
		report("BAR5 unusable; flips refused\n");
		return B_OK;
	}
	void* virt;
	sMmioArea = map_physical_memory(DRIVER_NAME " mmio", bar5, bar5Size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (sMmioArea < 0) {
		report("map BAR5: %s; flips refused\n", strerror(sMmioArea));
		return B_OK;
	}
	sMmio = virt;
	if (sBar0 != 0 && sBar0Size >= BAR0_MAP_SIZE) {
		sFbArea = map_physical_memory(DRIVER_NAME " vram", sBar0, BAR0_MAP_SIZE,
			B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
		if (sFbArea >= 0)
			sFb = virt;
		else
			report("map BAR0: %s\n", strerror(sFbArea));
	}

	struct frame_buffer_boot_info* fb = get_boot_item(FRAME_BUFFER_BOOT_INFO, NULL);
	if (fb != NULL)
		report("boot frame buffer: phys 0x%lx %dx%d depth %d bytes_per_row %d\n",
			(unsigned long)fb->physical_frame_buffer, (int)fb->width,
			(int)fb->height, (int)fb->depth, (int)fb->bytes_per_row);
	sHaikuOff = p1a_haiku_vram_offset(rd, report, sBar0, sBar0Size,
		fb != NULL ? fb->physical_frame_buffer : 0);

	struct p1a_gate g;
	uint64 bufOff;
	sAllowed = run_checks(&g, &bufOff);
	report("flips %s (write \"flip\" to /dev/" DEVICE_NAME ")\n",
		sAllowed ? "ALLOWED" : "REFUSED");
	return B_OK;
}

void
uninit_driver(void)
{
	cpu_status cs = lock();
	sShutdown = true;
	unlock(cs);
	if (sMmio != NULL)
		do_restore("unload");
	cancel_timer(&sRestoreTimer);
	cancel_timer(&sVerifyTimer);
	free_all();
}

static status_t
p1a_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}

static status_t
p1a_close(void* cookie)
{
	return B_OK;
}

static status_t
p1a_free(void* cookie)
{
	return B_OK;
}

static status_t
p1a_control(void* cookie, uint32 op, void* arg, size_t len)
{
	return B_DEV_INVALID_IOCTL;
}

static status_t
p1a_read(void* cookie, off_t pos, void* buf, size_t* len)
{
	/* the report only grows, so bytes below sReportLen never change */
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
p1a_write(void* cookie, off_t pos, const void* buf, size_t* len)
{
	char cmd[16];
	size_t n = *len < sizeof(cmd) - 1 ? *len : sizeof(cmd) - 1;
	if (user_memcpy(cmd, buf, n) != B_OK) {
		*len = 0;
		return B_BAD_ADDRESS;
	}
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == ' '))
		cmd[--n] = '\0';
	if (strcmp(cmd, "flip") != 0 || sMmio == NULL) {
		*len = 0;
		return B_BAD_VALUE;
	}
	status_t st = flip();
	if (st != B_OK)
		*len = 0;
	return st;
}

static device_hooks sHooks = {
	p1a_open, p1a_close, p1a_free, p1a_control, p1a_read, p1a_write,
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
