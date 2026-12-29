/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * rdcn_head1 (P3.3b, docs/AMDGPU-P3-PLAN.md): the head-1 node's verifier without app_server.
 * Opens a graphics node by path and loads its accelerant as app_server does
 * (AccelerantHWInterface::_OpenAccelerant: B_GET_ACCELERANT_SIGNATURE, the add-on directories,
 * get_accelerant_hook, B_INIT_ACCELERANT), then drives the hooks. One line per event on stdout.
 *
 *   rdcn_head1 list <node>                    the mode list
 *   rdcn_head1 run <node> <first> <last> <s>  listed modes first..last (-1: the last): SET, the
 *                                              test pattern (rdcn_pattern.h) with a moving bar
 *                                              stepped per retrace for s seconds, retrace rate
 *   rdcn_head1 dpms <node> <s>                DPMS off for s seconds (hook), then on, s more
 *   rdcn_head1 hold <node> <s>                draw and count retraces for s seconds, one line a
 *                                              second (the node unpublished under it: R8)
 *   rdcn_head1 clone <info> <s>               a clone (B_CLONE_ACCELERANT) in this team
 *   rdcn_head1 both <node> <node0>            two images in one team: <node> initialized, <node0>
 *                                              cloned (read-only: no frame buffer, no cursor reset)
 * The mode run and dpms leave the current mode lit at exit; the driver turns head 1 off at the
 * node's last close (P3.4c), also when this client is killed.
 */
#include <Accelerant.h>
#include <FindDirectory.h>
#include <graphic_driver.h>
#include <OS.h>
#include <image.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rdcn_dmode.h"
#include "rdcn_modes.h"
#include "rdcn_pattern.h"

struct acc {
	int fd;
	image_id image;
	GetAccelerantHook hook;
	sem_id retrace;
	display_mode mode;
	uint32* fb;
	uint32 pitch;	/* pixels */
	uint32 id, w, h;
	int32 bar, step;
};

static void*
H(struct acc* a, uint32 f)
{
	void* p = a->hook(f, NULL);
	if (p == NULL && f != B_DPMS_CAPABILITIES && f != B_DPMS_MODE && f != B_SET_DPMS_MODE) {
		printf("FAIL hook %u missing\n", (unsigned)f);
		exit(1);
	}
	return p;
}

/* app_server's add-on search order (AccelerantHWInterface.cpp, _OpenAccelerant) */
static image_id
load_accelerant(const char* sig)
{
	static const directory_which kDirs[] = { B_USER_NONPACKAGED_ADDONS_DIRECTORY,
		B_USER_ADDONS_DIRECTORY, B_SYSTEM_NONPACKAGED_ADDONS_DIRECTORY, B_SYSTEM_ADDONS_DIRECTORY };
	char path[B_PATH_NAME_LENGTH];
	for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
		if (find_directory(kDirs[i], -1, false, path, sizeof(path)) != B_OK)
			continue;
		strlcat(path, "/accelerants/", sizeof(path));
		strlcat(path, sig, sizeof(path));
		image_id img = load_add_on(path);
		if (img >= 0) {
			printf("accelerant %s image %d\n", path, (int)img);
			return img;
		}
	}
	return B_ENTRY_NOT_FOUND;
}

static void
open_image(struct acc* a, const char* sigNode)
{
	char sig[B_FILE_NAME_LENGTH];
	int fd = open(sigNode, B_READ_WRITE);
	if (fd < 0 || ioctl(fd, B_GET_ACCELERANT_SIGNATURE, sig, sizeof(sig)) != 0) {
		printf("FAIL open/signature %s\n", sigNode);
		exit(1);
	}
	a->image = load_accelerant(sig);
	if (a->image < 0 || get_image_symbol(a->image, B_ACCELERANT_ENTRY_POINT, B_SYMBOL_TYPE_ANY,
			(void**)&a->hook) != B_OK) {
		printf("FAIL load %s\n", sig);
		exit(1);
	}
	a->fd = fd;
}

static void
init(struct acc* a, const char* node)
{
	open_image(a, node);
	status_t st = ((init_accelerant)H(a, B_INIT_ACCELERANT))(a->fd);
	printf("init %s -> %s\n", node, strerror(st));
	if (st != B_OK)
		exit(1);
	a->retrace = ((accelerant_retrace_semaphore)H(a, B_ACCELERANT_RETRACE_SEMAPHORE))();
	((get_display_mode)H(a, B_GET_DISPLAY_MODE))(&a->mode);
}

static void
uninit(struct acc* a)
{
	((uninit_accelerant)H(a, B_UNINIT_ACCELERANT))();
	unload_add_on(a->image);
	if (a->fd >= 0)
		close(a->fd);
}

static uint32
modes(struct acc* a, display_mode** out)
{
	uint32 n = ((accelerant_mode_count)H(a, B_ACCELERANT_MODE_COUNT))();
	display_mode* l = calloc(n, sizeof(*l));
	((get_mode_list)H(a, B_GET_MODE_LIST))(l);
	for (uint32 i = 0; i < n; i++) {
		dcn_mode m = rdcn_from_timing(&l[i].timing);
		printf("mode %u %ux%u@%u.%03u %u kHz total %ux%u flags 0x%x\n", (unsigned)i, m.hdisplay,
			m.vdisplay, rdcn_mhz(&m) / 1000, rdcn_mhz(&m) % 1000, m.clock_khz, m.htotal, m.vtotal,
			(unsigned)l[i].flags);
	}
	*out = l;
	return n;
}

/* the pattern at the head's mode; the frame buffer config is read after the SET, as app_server */
static bool
draw(struct acc* a)
{
	frame_buffer_config fc;
	((get_display_mode)H(a, B_GET_DISPLAY_MODE))(&a->mode);
	if (((get_frame_buffer_config)H(a, B_GET_FRAME_BUFFER_CONFIG))(&fc) != B_OK)
		return false;
	dcn_mode m = rdcn_from_timing(&a->mode.timing);
	a->fb = fc.frame_buffer;
	a->pitch = fc.bytes_per_row / 4;
	a->w = m.hdisplay;
	a->h = m.vdisplay;
	a->id = rdcn_pattern_id(a->w, a->h, rdcn_hz(&m));
	a->bar = 8;
	a->step = a->w / 64;
	return a->fb != NULL && rdcn_pattern_fill(a->fb, a->pitch, a->w, a->h, a->id, a->bar);
}

/* the motion band's old and new bar columns only (as the kernel's head-1 watch) */
static void
step_bar(struct acc* a)
{
	int32 bw = a->w / 32, old = a->bar, lo = 8, hi = a->w - 8 - bw;
	if (a->bar + a->step > hi || a->bar + a->step < lo)
		a->step = -a->step;
	a->bar += a->step;
	for (uint32 y = 13 * a->h / 16; y < 15 * a->h / 16; y++)
		for (int k = 0; k < 2; k++)
			for (int32 x = k ? a->bar : old; x < (k ? a->bar : old) + bw; x++)
				a->fb[(size_t)y * a->pitch + x] = rdcn_pattern_px(x, y, a->w, a->h, a->id, a->bar);
}

/* s seconds: wait for each retrace (100 ms timeout), step the bar; per-second lines when tick */
static void
animate(struct acc* a, double s, bool tick, const char* tag)
{
	bigtime_t t0 = system_time(), end = t0 + (bigtime_t)(s * 1e6), first = 0, last = 0, sec = t0;
	uint32 n = 0, timeouts = 0, other = 0, nsec = 0;
	while (system_time() < end) {
		status_t st = a->retrace >= 0 ? acquire_sem_etc(a->retrace, 1, B_RELATIVE_TIMEOUT, 100000)
			: snooze(16667);
		bigtime_t t = system_time();
		if (st == B_OK && a->retrace >= 0) {
			first = n++ == 0 ? t : first;
			last = t;
			nsec++;
		} else if (st == B_TIMED_OUT)
			timeouts++;
		else if (a->retrace >= 0) {
			other++;
			snooze(100000);	/* a deleted semaphore: no busy loop */
		}
		if (a->fb != NULL)
			step_bar(a);
		if (tick && t - sec >= 1000000) {
			uint32 dpms = a->hook(B_DPMS_MODE, NULL) ? ((dpms_mode)a->hook(B_DPMS_MODE, NULL))() : 0;
			printf("%s t+%llds retraces %u timeouts %u errors %u mode count %u dpms 0x%x\n", tag,
				(long long)((t - t0) / 1000000), nsec, timeouts, other,
				((accelerant_mode_count)H(a, B_ACCELERANT_MODE_COUNT))(), dpms);
			fflush(stdout);
			sec = t;
			nsec = 0;
		}
	}
	dcn_mode m = rdcn_from_timing(&a->mode.timing);
	uint32 mhz = n > 1 ? rdcn_rate_mhz(n - 1, last - first) : 0;
	printf("%s rate %u.%03u Hz nominal %u.%03u (%s) retraces %u timeouts %u errors %u sem %d\n", tag,
		mhz / 1000, mhz % 1000, rdcn_mhz(&m) / 1000, rdcn_mhz(&m) % 1000,
		rdcn_rate_close(mhz, &m) ? "ok" : "BAD", n, timeouts, other, (int)a->retrace);
	fflush(stdout);
}

static void
cmd_run(struct acc* a, display_mode* l, uint32 n, int first, int lastIdx, double s)
{
	uint32 bad = 0;
	for (int i = first; i <= (lastIdx < 0 ? (int)n - 1 : lastIdx) && i < (int)n; i++) {
		display_mode d = l[i];
		dcn_mode m = rdcn_from_timing(&d.timing);
		/* the report starts empty per mode (test harness: the dev node, no GPU write) */
		int r = open("/dev/misc/radeon_dcn", O_WRONLY);
		if (r >= 0) {
			write(r, "clear", 5);
			close(r);
		}
		bigtime_t t = system_time();
		status_t st = ((set_display_mode)H(a, B_SET_DISPLAY_MODE))(&d);
		bool drawn = st == B_OK && draw(a);
		printf("SET %d %ux%u@%u -> %s after %lld us; pattern %s pitch %u\n", i, m.hdisplay,
			m.vdisplay, rdcn_hz(&m), strerror(st), (long long)(system_time() - t),
			drawn ? "drawn" : "NOT drawn", (unsigned)a->pitch * 4);
		printf("READY %d %ux%u@%u\n", i, m.hdisplay, m.vdisplay, rdcn_hz(&m));
		fflush(stdout);
		bad += !drawn;
		if (drawn)
			animate(a, s, false, "RATE");
	}
	printf("DONE run bad %u\n", (unsigned)bad);
}

static void
cmd_dpms(struct acc* a, double s)
{
	set_dpms_mode set = (set_dpms_mode)a->hook(B_SET_DPMS_MODE, NULL);
	dpms_mode get = (dpms_mode)a->hook(B_DPMS_MODE, NULL);
	dpms_capabilities caps = (dpms_capabilities)a->hook(B_DPMS_CAPABILITIES, NULL);
	if (set == NULL || get == NULL || caps == NULL) {
		printf("FAIL dpms hooks not offered\n");
		return;
	}
	printf("dpms capabilities 0x%x mode 0x%x\n", caps(), get());
	if (!draw(a))
		printf("FAIL draw\n");
	status_t st = set(B_DPMS_OFF);
	printf("DPMS-OFF -> %s mode 0x%x\n", strerror(st), get());
	fflush(stdout);
	animate(a, s, false, "OFF");	/* the semaphore idles while OTG1 is off */
	st = set(B_DPMS_ON);
	printf("DPMS-ON -> %s mode 0x%x\n", strerror(st), get());
	fflush(stdout);
	animate(a, s, false, "ON");
}

static void
cmd_clone(const char* info, double s)
{
	struct acc a = { -1 };
	char node[B_PATH_NAME_LENGTH];
	snprintf(node, sizeof(node), "/dev/%s", info);
	open_image(&a, node);	/* the signature from the node, as app_server's clone path */
	close(a.fd);
	a.fd = -1;	/* the clone opens its own (uninit closes it) */
	status_t st = ((clone_accelerant)H(&a, B_CLONE_ACCELERANT))((void*)info);
	printf("clone %s team %d -> %s\n", info, (int)getpid(), strerror(st));
	if (st != B_OK)
		exit(1);
	a.retrace = ((accelerant_retrace_semaphore)H(&a, B_ACCELERANT_RETRACE_SEMAPHORE))();
	((get_display_mode)H(&a, B_GET_DISPLAY_MODE))(&a.mode);
	display_mode* l;
	modes(&a, &l);
	dcn_mode m = rdcn_from_timing(&a.mode.timing);
	printf("clone mode %ux%u@%u\n", m.hdisplay, m.vdisplay, rdcn_hz(&m));
	animate(&a, s, false, "CLONE");
	uninit(&a);
}

int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 3) {
		fprintf(stderr, "usage: see the header of rdcn_head1.c\n");
		return 2;
	}
	const char* c = argv[1];
	if (strcmp(c, "clone") == 0) {
		cmd_clone(argv[2], argc > 3 ? atof(argv[3]) : 5);
		return 0;
	}
	struct acc a = { -1 };
	init(&a, argv[2]);
	display_mode* l;
	uint32 n = modes(&a, &l);
	char info[B_PATH_NAME_LENGTH];
	ssize_t sz = ((accelerant_clone_info_size)H(&a, B_ACCELERANT_CLONE_INFO_SIZE))();
	if (sz > 0 && sz <= (ssize_t)sizeof(info))
		((get_accelerant_clone_info)H(&a, B_GET_ACCELERANT_CLONE_INFO))(info);
	printf("clone info %s\n", sz > 0 ? info : "-");
	if (strcmp(c, "run") == 0 && argc == 6)
		cmd_run(&a, l, n, atoi(argv[3]), atoi(argv[4]), atof(argv[5]));
	else if (strcmp(c, "dpms") == 0 && argc == 4)
		cmd_dpms(&a, atof(argv[3]));
	else if (strcmp(c, "hold") == 0 && argc == 4) {
		if (!draw(&a))
			printf("FAIL draw\n");
		animate(&a, atof(argv[3]), true, "HOLD");
	} else if (strcmp(c, "both") == 0 && argc == 4) {
		/* a second image of the same add-on; its clone of the other node must not see ours */
		struct acc b = { -1 };
		open_image(&b, argv[3]);
		close(b.fd);
		b.fd = -1;
		char info0[B_PATH_NAME_LENGTH];
		strlcpy(info0, argv[3] + 5, sizeof(info0));	/* "/dev/" off: the clone info */
		status_t st = ((clone_accelerant)H(&b, B_CLONE_ACCELERANT))(info0);
		accelerant_device_info da, db;
		((get_accelerant_device_info)H(&a, B_GET_ACCELERANT_DEVICE_INFO))(&da);
		((get_accelerant_device_info)H(&b, B_GET_ACCELERANT_DEVICE_INFO))(&db);
		display_mode ma, mb;
		((get_display_mode)H(&a, B_GET_DISPLAY_MODE))(&ma);
		((get_display_mode)H(&b, B_GET_DISPLAY_MODE))(&mb);
		uint32 na = ((accelerant_mode_count)H(&a, B_ACCELERANT_MODE_COUNT))();
		uint32 nb = ((accelerant_mode_count)H(&b, B_ACCELERANT_MODE_COUNT))();
		printf("both: images %d/%d hooks %p/%p clone -> %s\n", (int)a.image, (int)b.image,
			(void*)a.hook, (void*)b.hook, strerror(st));
		printf("both: A '%s' %ux%u modes %u; B '%s' %ux%u modes %u\n", da.name,
			ma.timing.h_display, ma.timing.v_display, na, db.name, mb.timing.h_display,
			mb.timing.v_display, nb);
		bool sep = a.image != b.image && a.hook != b.hook && st == B_OK
			&& strcmp(da.name, db.name) != 0;
		printf("both: image separation %s\n", sep ? "PASS" : "FAIL");
		if (st == B_OK)
			uninit(&b);
		else
			unload_add_on(b.image);
	} else if (strcmp(c, "list") != 0)
		printf("FAIL usage\n");
	uninit(&a);
	return 0;
}
