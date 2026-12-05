/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * gpu3d_test: the userland side of docs/3D-KERNEL-INTERFACE.md steps 2, 4 and 5 on the box. Opens the
 * first /dev/gpu/radeon_dcn_* node (or the one named last on the command line).
 *   info          GET_INFO: the fields and the 128 bytes
 *   cycles <n>    n x (open, CLIENT_INIT, close); every id nonzero and new
 *   neg           the error contract: unknown ioctl, a graphics-node op, ops before CLIENT_INIT,
 *                 bad lengths, flags, reserved, versions, CLIENT_INIT twice, two clients in one team
 *   hold <s>      one client open and initialised for s seconds (run beside another instance)
 *   fence         step 4: semantics and errors, timeouts within 5 %, any/all, 1000 waiter threads,
 *                 export/import across two teams, destroy with waiters, fences signalled by GPU jobs
 *                 through the CP EOP interrupt (and one by the 1 ms poll), no leak
 *   bo            step 5: zero fill, a kernel WRITE_DATA job into a device BO read by the client, the
 *                 stale mapping (and a clone of it) faults from a second thread after close, a second
 *                 client gets the same pages zeroed, export/import across teams (device and system)
 *   bo-neg        step 5: the BO ioctls' input validation, caps, IMPORT_AREA
 * fence and bo use the dev commands gpu3d, gpu3d-fence and gpu3d-bo of /dev/misc/radeon_dcn (root).
 * Exit status 0: every check passed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <image.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gpu3d_amdgpu.h"

static char sNode[B_PATH_NAME_LENGTH];
static int sBad;

static status_t
io(int fd, uint32 op, void* buf, size_t len)
{
	return ioctl(fd, op, buf, len) < 0 ? errno : B_OK;
}

static void
expect(const char* what, status_t got, status_t want)
{
	printf("%s %s: %s (0x%08x)\n", got == want ? "ok  " : "FAIL", what, strerror(got), (uint32)got);
	sBad += got != want;
}

static bool
find_node(const char* arg)
{
	if (arg != NULL) {
		strlcpy(sNode, arg, sizeof(sNode));
		return true;
	}
	DIR* d = opendir("/dev/gpu");
	struct dirent* e;
	while (d != NULL && (e = readdir(d)) != NULL) {
		if (strncmp(e->d_name, "radeon_dcn_", 11) == 0) {
			snprintf(sNode, sizeof(sNode), "/dev/gpu/%s", e->d_name);
			closedir(d);
			return true;
		}
	}
	if (d != NULL)
		closedir(d);
	fprintf(stderr, "no /dev/gpu/radeon_dcn_* node\n");
	return false;
}

static int
open_node(void)
{
	int fd = open(sNode, O_RDWR);
	if (fd < 0)
		fprintf(stderr, "open %s: %s\n", sNode, strerror(errno));
	return fd;
}

static status_t
init(int fd, uint32* id)
{
	struct gpu3d_client_init ci;
	memset(&ci, 0, sizeof(ci));
	ci.api_version = GPU3D_API_VERSION;
	ci.features_requested = ~0ull;
	status_t st = io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci));
	*id = st == B_OK ? ci.client_id : 0;
	if (st == B_OK && (ci.kernel_api_version != GPU3D_API_VERSION || ci.client_id == 0))
		return B_ERROR;
	return st;
}

static int
cmd_info(void)
{
	struct gpu3d_info i;
	int fd = open_node();
	if (fd < 0)
		return 1;
	memset(&i, 0xa5, sizeof(i));
	status_t st = io(fd, GPU3D_GET_INFO, &i, sizeof(i));
	close(fd);
	expect("GET_INFO", st, B_OK);
	if (st != B_OK)
		return 1;
	printf("%s: api_version %u driver_id %u driver_version %u page_size %u features 0x%llx\n", sNode,
		i.api_version, i.driver_id, i.driver_version, i.page_size, (unsigned long long)i.features);
	printf("  engine_mask 0x%x domain_mask 0x%x domain_size %llu %llu va 0x%llx-0x%llx\n", i.engine_mask,
		i.domain_mask, (unsigned long long)i.domain_size[0], (unsigned long long)i.domain_size[1],
		(unsigned long long)i.va_start, (unsigned long long)i.va_end);
	printf("  pci %04x:%04x rev %02x location %06x; max chunks %u bos %u sync points %u jobs %u\n",
		i.pci_vendor, i.pci_device, i.pci_revision, i.pci_location, i.max_chunks, i.max_bos,
		i.max_sync_points, i.max_jobs_in_flight);
	const uint8* b = (const uint8*)&i;
	for (size_t k = 0; k < sizeof(i); k++)
		printf("%02x%s", b[k], k % 16 == 15 ? "\n" : " ");
	bool ok = i.api_version == GPU3D_API_VERSION && i.driver_id == GPU3D_DRIVER_AMDGPU
		&& i.driver_version == GPU3D_AMDGPU_API_VERSION && i.pci_vendor == 0x1002
		&& i.reserved[0] == 0 && i.reserved[3] == 0;
	expect("GET_INFO fields (api, driver, vendor, reserved 0)", ok ? B_OK : B_ERROR, B_OK);
	return sBad != 0;
}

static int
cmd_cycles(long n)
{
	uint32 last = 0, id;
	long bad = 0;
	for (long k = 0; k < n; k++) {
		int fd = open_node();
		if (fd < 0)
			return 1;
		status_t st = init(fd, &id);
		close(fd);
		if (st != B_OK || id == last) {
			if (bad++ < 10)
				printf("FAIL cycle %ld: %s, id %u (last %u)\n", k, strerror(st), id, last);
		}
		last = id;
	}
	printf("%s %ld open/CLIENT_INIT/close cycles, %ld failed, last client_id %u\n",
		bad == 0 ? "ok  " : "FAIL", n, bad, last);
	return bad != 0;
}

static int
cmd_neg(void)
{
	struct gpu3d_info i;
	struct gpu3d_client_init ci;
	struct gpu3d_context_create cc;
	int fd = open_node(), fd2 = open_node();
	uint32 id1, id2;
	if (fd < 0 || fd2 < 0)
		return 1;
	/* the driver returns B_DEV_INVALID_IOCTL; the VFS hands it to userland as ENOTTY (fd.cpp
	 * fd_ioctl, POSIX) */
	expect("unknown ioctl (GPU3D_OP_BASE + 0xff)", io(fd, GPU3D_OP_BASE + 0xff, &i, sizeof(i)), ENOTTY);
	expect("a virtgpu op on this node", io(fd, GPU3D_OP_VIRTGPU, &i, sizeof(i)), ENOTTY);
	expect("a graphics-node op (B_DEVICE_OP_CODES_END + 0x100)", io(fd, B_DEVICE_OP_CODES_END + 0x100,
		&i, sizeof(i)), ENOTTY);
	expect("GET_INFO with length 127", io(fd, GPU3D_GET_INFO, &i, sizeof(i) - 1), B_BAD_VALUE);
	expect("GET_INFO to a bad address", io(fd, GPU3D_GET_INFO, (void*)16, sizeof(i)), B_BAD_ADDRESS);
	memset(&cc, 0, sizeof(cc));
	expect("CONTEXT_CREATE before CLIENT_INIT", io(fd, GPU3D_CONTEXT_CREATE, &cc, sizeof(cc)), B_NO_INIT);
	expect("SUBMIT before CLIENT_INIT", io(fd, GPU3D_SUBMIT, NULL, 0), B_NO_INIT);
	expect("AMDGPU_INFO before CLIENT_INIT", io(fd, GPU3D_AMDGPU_INFO, NULL, 0), B_NO_INIT);
	memset(&ci, 0, sizeof(ci));
	ci.api_version = GPU3D_API_VERSION + 1;
	expect("CLIENT_INIT newer api_version", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.api_version = 0;
	expect("CLIENT_INIT api_version 0", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.api_version = GPU3D_API_VERSION;
	ci.flags = 1;
	expect("CLIENT_INIT flags 1", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.flags = 0;
	ci.reserved[1] = 1;
	expect("CLIENT_INIT reserved set", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci)), B_BAD_VALUE);
	ci.reserved[1] = 0;
	expect("CLIENT_INIT length 40", io(fd, GPU3D_CLIENT_INIT, &ci, sizeof(ci) - 8), B_BAD_VALUE);
	expect("CLIENT_INIT from a bad address", io(fd, GPU3D_CLIENT_INIT, (void*)16, sizeof(ci)),
		B_BAD_ADDRESS);
	expect("CLIENT_INIT (client 1)", init(fd, &id1), B_OK);
	expect("CLIENT_INIT again", init(fd, &id2), B_NOT_ALLOWED);
	expect("CONTEXT_CREATE after CLIENT_INIT (not in step 2)", io(fd, GPU3D_CONTEXT_CREATE, &cc,
		sizeof(cc)), B_UNSUPPORTED);
	expect("second file: CONTEXT_CREATE before its CLIENT_INIT", io(fd2, GPU3D_CONTEXT_CREATE, &cc,
		sizeof(cc)), B_NO_INIT);
	expect("CLIENT_INIT (client 2, same team)", init(fd2, &id2), B_OK);
	expect("two clients, two ids", id1 != id2 && id1 != 0 && id2 != 0 ? B_OK : B_ERROR, B_OK);
	printf("     client ids %u and %u\n", id1, id2);
	expect("GET_INFO after CLIENT_INIT", io(fd2, GPU3D_GET_INFO, &i, sizeof(i)), B_OK);
	char c;
	expect("read()", read(fd, &c, 1) < 0 ? errno : B_OK, B_NOT_ALLOWED);
	close(fd);
	close(fd2);
	printf("neg: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

static int
cmd_hold(long s)
{
	uint32 id;
	struct gpu3d_info i;
	int fd = open_node();
	if (fd < 0)
		return 1;
	expect("CLIENT_INIT", init(fd, &id), B_OK);
	printf("hold: client %u for %ld s\n", id, s);
	fflush(stdout);
	sleep(s);
	expect("GET_INFO at the end of the hold", io(fd, GPU3D_GET_INFO, &i, sizeof(i)), B_OK);
	expect("CLIENT_INIT again at the end", init(fd, &id), B_NOT_ALLOWED);
	close(fd);
	return sBad != 0;
}

/* ---- steps 4 and 5 ---- */

#define DEV	"/dev/misc/radeon_dcn"

static void
check(bool ok, const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	printf("%s ", ok ? "ok  " : "FAIL");
	vprintf(fmt, ap);
	printf("\n");
	va_end(ap);
	sBad += !ok;
}

/* one dev command (the driver's text interface); its status */
static status_t
dev_cmd(const char* fmt, ...)
{
	char b[64];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	int fd = open(DEV, O_WRONLY);
	if (fd < 0)
		return errno;
	status_t st = write(fd, b, strlen(b)) < 0 ? errno : B_OK;
	close(fd);
	return st;
}

/* the last report line starting with prefix (the report keeps every line since boot or "clear") */
static bool
report_line(const char* prefix, char* out, size_t n)
{
	static char buf[600 * 1024];
	int fd = open(DEV, O_RDONLY);
	size_t len = 0;
	ssize_t r;
	while (fd >= 0 && len < sizeof(buf) - 1 && (r = read(fd, buf + len, sizeof(buf) - 1 - len)) > 0)
		len += r;
	if (fd >= 0)
		close(fd);
	buf[len] = '\0';
	const char* last = NULL;
	for (const char* p = buf; p != NULL && *p != '\0'; ) {
		if (strncmp(p, prefix, strlen(prefix)) == 0)
			last = p;
		p = strchr(p, '\n');
		p = p != NULL ? p + 1 : NULL;
	}
	if (last == NULL)
		return false;
	size_t k = strcspn(last, "\n");
	k = k < n - 1 ? k : n - 1;
	memcpy(out, last, k);
	out[k] = '\0';
	return true;
}

struct stats {
	int clients, alive, bos;
	unsigned used, pages, shares, irq, poll;
	unsigned long long gtt;
};

static bool
stats(struct stats* s)
{
	char l[512];
	unsigned long long cap;
	return dev_cmd("gpu3d") == B_OK && report_line("gpu3d: clients", l, sizeof(l))
		&& sscanf(l, "gpu3d: clients %d, fence objects alive %d, BOs %d (heap %u of %u pages used, GTT %llu"
			" of %llu bytes), share tokens %u, kernel jobs retired on the EOP IV %u, by the 1 ms poll %u",
			&s->clients, &s->alive, &s->bos, &s->used, &s->pages, &s->gtt, &cap, &s->shares, &s->irq,
			&s->poll) == 10;
}

/* the IH's count of CP EOP IVs (dev command ih) */
static long
eop_ivs(void)
{
	char l[256];
	long n = -1;
	if (dev_cmd("ih") == B_OK && report_line("ih:   client 0x14 src 0xb5:", l, sizeof(l)))
		sscanf(l, "ih:   client 0x14 src 0xb5: %ld", &n);
	return n;
}

static long
kernel_count(bool sems)
{
	int32 cookie = 0;
	long n = 0;
	area_info ai;
	sem_info si;
	if (sems)
		while (get_next_sem_info(B_SYSTEM_TEAM, &cookie, &si) == B_OK)
			n++;
	else {
		ssize_t c = 0;
		while (get_next_area_info(B_SYSTEM_TEAM, &c, &ai) == B_OK)
			n++;
	}
	return n;
}

struct cl {
	int fd;
	uint32 id;
};

static bool
cl_open(struct cl* c)
{
	c->fd = open_node();
	return c->fd >= 0 && init(c->fd, &c->id) == B_OK;
}

static int64
now_ns(void)
{
	return system_time() * 1000;
}

static int32
fcreate(int fd, uint32 flags, uint64 initial)
{
	struct gpu3d_fence_create a = { flags, 0, initial };
	return io(fd, GPU3D_FENCE_CREATE, &a, sizeof(a)) == B_OK ? a.handle : 0;
}

static status_t
fsignal(int fd, int32 h, uint64 p)
{
	struct gpu3d_fence_signal a = { (addr_t)&h, (addr_t)&p, 1, 0 };
	return io(fd, GPU3D_FENCE_SIGNAL, &a, sizeof(a));
}

static status_t
fwaitn(int fd, const int32* h, const uint64* p, uint32 n, uint32 flags, int64 abs, uint32* first)
{
	struct gpu3d_fence_wait a = { (addr_t)h, (addr_t)p, n, flags, abs, 0, 0 };
	status_t st = io(fd, GPU3D_FENCE_WAIT, &a, sizeof(a));
	if (first != NULL)
		*first = a.first_signaled;
	return st;
}

static status_t
fwait(int fd, int32 h, uint64 p, uint32 flags, int64 abs)
{
	return fwaitn(fd, &h, &p, 1, flags, abs, NULL);
}

static uint64
fquery(int fd, int32 h, uint32 flags, status_t* st)
{
	uint64 v = ~0ull;
	struct gpu3d_fence_query a = { (addr_t)&h, (addr_t)&v, 1, flags };
	*st = io(fd, GPU3D_FENCE_QUERY, &a, sizeof(a));
	return v;
}

static status_t
fdestroy(int fd, int32 h)
{
	struct gpu3d_fence_destroy a = { h, 0 };
	return io(fd, GPU3D_FENCE_DESTROY, &a, sizeof(a));
}

struct waiter {
	int fd;
	int32 h;
	uint64 p;
	int64 abs;
	status_t st;
	bigtime_t done;
};

static int32 sStarted;

static void*
wait_thread(void* arg)
{
	struct waiter* w = arg;
	__sync_fetch_and_add(&sStarted, 1);
	w->st = fwait(w->fd, w->h, w->p, GPU3D_WAIT_FOR_SUBMIT, w->abs);
	w->done = system_time();
	return NULL;
}

struct later {
	int fd;
	int32 h[3];
	bigtime_t at[3];
	int n;
};

static void*
signal_thread(void* arg)
{
	struct later* l = arg;
	for (int i = 0; i < l->n; i++) {
		snooze_until(l->at[i], B_SYSTEM_TIMEBASE);
		fsignal(l->fd, l->h[i], 0);
	}
	return NULL;
}

static pthread_t
start(void* (*fn)(void*), void* arg)
{
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setstacksize(&a, 64 * 1024);
	if (pthread_create(&t, &a, fn, arg) != 0) {
		perror("pthread_create");
		exit(1);
	}
	pthread_attr_destroy(&a);
	return t;
}

static void
fence_semantics(int fd)
{
	status_t st;
	int32 b = fcreate(fd, 0, 0), t = fcreate(fd, GPU3D_FENCE_TIMELINE, 2), s = fcreate(fd, GPU3D_FENCE_SIGNALED, 0);
	check(b > 0 && t > 0 && s > 0 && b != t, "FENCE_CREATE binary, timeline at 2, binary signaled: handles %d %d %d",
		b, t, s);
	expect("wait on a binary without payload", fwait(fd, b, 0, 0, INT64_MAX), B_BAD_VALUE);
	expect("... with WAIT_FOR_SUBMIT and a past timeout", fwait(fd, b, 0, GPU3D_WAIT_FOR_SUBMIT, 0), B_TIMED_OUT);
	expect("wait on the signaled binary", fwait(fd, s, 0, 0, 0), B_OK);
	expect("signal the binary", fsignal(fd, b, 0), B_OK);
	expect("wait on it (point 0)", fwait(fd, b, 0, 0, 0), B_OK);
	expect("binary wait at point 1", fwait(fd, b, 1, 0, 0), B_BAD_VALUE);
	struct gpu3d_fence_reset r = { (addr_t)&b, 1, 0 };
	expect("FENCE_RESET binary", io(fd, GPU3D_FENCE_RESET, &r, sizeof(r)), B_OK);
	expect("wait after the reset", fwait(fd, b, 0, 0, 0), B_BAD_VALUE);
	r.handles = (addr_t)&t;
	expect("FENCE_RESET timeline", io(fd, GPU3D_FENCE_RESET, &r, sizeof(r)), B_BAD_VALUE);
	check(fquery(fd, t, 0, &st) == 2 && st == B_OK, "FENCE_QUERY timeline created at 2: 2");
	expect("signal timeline 2 (not above)", fsignal(fd, t, 2), B_BAD_VALUE);
	expect("signal timeline 5", fsignal(fd, t, 5), B_OK);
	check(fquery(fd, t, 0, &st) == 5 && fquery(fd, t, GPU3D_QUERY_LAST_QUEUED, &st) == 5, "query 5, last queued 5");
	expect("wait point 5", fwait(fd, t, 5, 0, 0), B_OK);
	expect("wait point 6 (not queued)", fwait(fd, t, 6, 0, INT64_MAX), B_BAD_VALUE);
	expect("wait point 6 WAIT_FOR_SUBMIT, 20 ms", fwait(fd, t, 6, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 20000000),
		B_TIMED_OUT);
	int32 two[2] = { t, t };
	uint64 pts[2] = { 7, 8 };
	struct gpu3d_fence_signal sg = { (addr_t)two, (addr_t)pts, 2, 0 };
	expect("signal one fence twice in one call", io(fd, GPU3D_FENCE_SIGNAL, &sg, sizeof(sg)), B_BAD_VALUE);
	check(fquery(fd, t, 0, &st) == 5, "... nothing signalled (all or nothing)");
	two[1] = b;
	expect("signal timeline 7 + binary in one call", io(fd, GPU3D_FENCE_SIGNAL, &sg, sizeof(sg)), B_OK);
	check(fquery(fd, t, 0, &st) == 7 && fquery(fd, b, 0, &st) == 1, "... timeline 7, binary signaled");
	int32 d = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	struct gpu3d_fence_transfer x = { d, t, 3, 6, 0, 0 };
	expect("FENCE_TRANSFER timeline 3 <- timeline@6 (signaled)", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_OK);
	check(fquery(fd, d, 0, &st) == 3, "... the destination reached 3");
	x.src_point = 9;
	x.dst_point = 4;
	expect("FENCE_TRANSFER from an unqueued point", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_BAD_VALUE);
	x.src_point = 1;
	x.dst_point = 3;
	expect("FENCE_TRANSFER to a point not above", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_BAD_VALUE);
	x.dst_point = 4;
	x.flags = 1;
	expect("FENCE_TRANSFER flags 1", io(fd, GPU3D_FENCE_TRANSFER, &x, sizeof(x)), B_BAD_VALUE);
	/* the error contract */
	struct gpu3d_fence_create fc = { GPU3D_FENCE_TIMELINE | GPU3D_FENCE_SIGNALED, 0, 0 };
	expect("FENCE_CREATE timeline + signaled", io(fd, GPU3D_FENCE_CREATE, &fc, sizeof(fc)), B_BAD_VALUE);
	fc = (struct gpu3d_fence_create){ 0, 0, 3 };
	expect("FENCE_CREATE binary with a point", io(fd, GPU3D_FENCE_CREATE, &fc, sizeof(fc)), B_BAD_VALUE);
	fc = (struct gpu3d_fence_create){ 4, 0, 0 };
	expect("FENCE_CREATE flags 4", io(fd, GPU3D_FENCE_CREATE, &fc, sizeof(fc)), B_BAD_VALUE);
	expect("FENCE_CREATE length 15", io(fd, GPU3D_FENCE_CREATE, &fc, 15), B_BAD_VALUE);
	struct gpu3d_fence_wait w = { (addr_t)&t, (addr_t)&pts[0], 0, 0, 0, 0, 0 };
	expect("FENCE_WAIT count 0", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.count = 257;
	expect("FENCE_WAIT count 257", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.count = 1;
	w.flags = 4;
	expect("FENCE_WAIT flags 4", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.flags = 0;
	w.reserved = 1;
	expect("FENCE_WAIT reserved", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	w.reserved = 0;
	w.handles = 16;
	expect("FENCE_WAIT handles at address 16", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_ADDRESS);
	w.handles = 0xffffffff80001000ull;
	expect("FENCE_WAIT handles at a kernel address", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_ADDRESS);
	int32 bad = 4000;
	w.handles = (addr_t)&bad;
	expect("FENCE_WAIT unknown handle", io(fd, GPU3D_FENCE_WAIT, &w, sizeof(w)), B_BAD_VALUE);
	struct gpu3d_fence_query q = { (addr_t)&t, 0, 1, 0 };
	expect("FENCE_QUERY without an output array", io(fd, GPU3D_FENCE_QUERY, &q, sizeof(q)), B_BAD_VALUE);
	expect("FENCE_DESTROY unknown", fdestroy(fd, 4000), B_BAD_VALUE);
	struct gpu3d_fence_import im = { 0x1234, 0, 0 };
	expect("FENCE_IMPORT of an unknown token", io(fd, GPU3D_FENCE_IMPORT, &im, sizeof(im)), B_NAME_NOT_FOUND);
	expect("FENCE_DESTROY x5", fdestroy(fd, b) | fdestroy(fd, t) | fdestroy(fd, s) | fdestroy(fd, d), B_OK);
	expect("FENCE_DESTROY again", fdestroy(fd, b), B_BAD_VALUE);
}

static void
fence_timeouts(int fd)
{
	int32 t = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	static const int ms[] = { 20, 50, 200, 1000 };
	for (int i = 0; i < 4; i++) {
		bigtime_t t0 = system_time();
		status_t st = fwait(fd, t, 1, GPU3D_WAIT_FOR_SUBMIT, (t0 + ms[i] * 1000) * 1000);
		bigtime_t dt = system_time() - t0;
		double err = (double)(dt - ms[i] * 1000) / (ms[i] * 1000) * 100;
		check(st == B_TIMED_OUT && err > -5 && err < 5, "timeout %4d ms: %s after %lld us (%+.2f %%)", ms[i],
			strerror(st), (long long)dt, err);
	}
	fdestroy(fd, t);
}

static void
fence_any_all(int fd)
{
	struct later l = { fd, { fcreate(fd, 0, 0), fcreate(fd, 0, 0), fcreate(fd, 0, 0) }, { 0 }, 1 };
	int32 h[3] = { l.h[0], l.h[1], l.h[2] };
	uint64 p[3] = { 0, 0, 0 };
	uint32 first = 99;
	bigtime_t t0 = system_time();
	struct later one = l;
	one.h[0] = l.h[1];
	one.at[0] = t0 + 100000;
	pthread_t th = start(signal_thread, &one);
	status_t st = fwaitn(fd, h, p, 3, GPU3D_WAIT_FOR_SUBMIT, (t0 + 2000000) * 1000, &first);
	bigtime_t dt = system_time() - t0;
	pthread_join(th, NULL);
	check(st == B_OK && first == 1 && dt >= 100000 && dt < 150000, "ANY of 3, the second signalled by a"
		" thread at 100 ms: %s, first_signaled %u, after %lld us", strerror(st), first, (long long)dt);
	struct later all = { fd, { l.h[0], l.h[2], 0 }, { 0 }, 2 };
	t0 = system_time();
	all.at[0] = t0 + 50000;
	all.at[1] = t0 + 150000;
	th = start(signal_thread, &all);
	st = fwaitn(fd, h, p, 3, GPU3D_WAIT_ALL | GPU3D_WAIT_FOR_SUBMIT, (t0 + 2000000) * 1000, &first);
	dt = system_time() - t0;
	pthread_join(th, NULL);
	check(st == B_OK && dt >= 150000 && dt < 200000, "ALL of 3 (one signalled, the others at 50 and 150 ms): %s"
		" after %lld us", strerror(st), (long long)dt);
	for (int i = 0; i < 3; i++)
		fdestroy(fd, h[i]);
}

#define WAITERS	1000
static void
fence_waiters(int fd)
{
	static struct waiter w[WAITERS];
	static pthread_t th[WAITERS];
	int32 t = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	sStarted = 0;
	bigtime_t t0 = system_time();
	for (int i = 0; i < WAITERS; i++) {
		w[i] = (struct waiter){ fd, t, 1, (t0 + 20000000) * 1000, B_ERROR, 0 };
		th[i] = start(wait_thread, &w[i]);
	}
	while (__sync_fetch_and_add(&sStarted, 0) < WAITERS)
		snooze(1000);
	snooze(300000);	/* every thread inside its FENCE_WAIT */
	status_t qs;
	uint64 before = fquery(fd, t, 0, &qs);
	bigtime_t ts = system_time();
	status_t st = fsignal(fd, t, 1);
	int ok = 0, early = 0;
	bigtime_t last = 0;
	for (int i = 0; i < WAITERS; i++) {
		pthread_join(th[i], NULL);
		ok += w[i].st == B_OK;
		early += w[i].done < ts;
		last = w[i].done > last ? w[i].done : last;
	}
	check(st == B_OK && before == 0 && ok == WAITERS && early == 0, "%d threads on one timeline point: %d returned"
		" B_OK, %d before the signal; the last %lld us after it", WAITERS, ok, early, (long long)(last - ts));
	fdestroy(fd, t);
}

static void
fence_destroy_waiters(int fd)
{
	enum { N = 16 };
	struct waiter w[N];
	pthread_t th[N];
	int32 t = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	sStarted = 0;
	bigtime_t t0 = system_time();
	for (int i = 0; i < N; i++) {
		w[i] = (struct waiter){ fd, t, 1, (t0 + 1000000) * 1000, B_ERROR, 0 };
		th[i] = start(wait_thread, &w[i]);
	}
	while (__sync_fetch_and_add(&sStarted, 0) < N)
		snooze(1000);
	snooze(100000);
	bigtime_t td = system_time();
	status_t st = fdestroy(fd, t);
	td = system_time() - td;
	int timedOut = 0;
	bigtime_t first = INT64_MAX;
	for (int i = 0; i < N; i++) {
		pthread_join(th[i], NULL);
		timedOut += w[i].st == B_TIMED_OUT;
		first = w[i].done < first ? w[i].done : first;
	}
	check(st == B_OK && td < 50000 && timedOut == N && first - t0 >= 1000000, "FENCE_DESTROY under %d waiters:"
		" %s in %lld us; the waiters ran to their 1 s timeout (%d B_TIMED_OUT, first after %lld us)", N,
		strerror(st), (long long)td, timedOut, (long long)(first - t0));
	expect("FENCE_WAIT on the destroyed handle", fwait(fd, t, 1, 0, 0), B_BAD_VALUE);
}

static void
fence_cross_team(int fd)
{
	int32 a = fcreate(fd, GPU3D_FENCE_TIMELINE, 0), b = fcreate(fd, GPU3D_FENCE_TIMELINE, 0);
	struct gpu3d_fence_export ea = { a, 0, 0 }, eb = { b, 0, 0 };
	status_t st = io(fd, GPU3D_FENCE_EXPORT, &ea, sizeof(ea));
	st |= io(fd, GPU3D_FENCE_EXPORT, &eb, sizeof(eb));
	uint64 again = ea.share_id;
	ea.share_id = 0;
	st |= io(fd, GPU3D_FENCE_EXPORT, &ea, sizeof(ea));
	check(st == B_OK && ea.share_id != 0 && ea.share_id == again && eb.share_id != ea.share_id,
		"FENCE_EXPORT: tokens 0x%016llx 0x%016llx (stable on a second export)", (unsigned long long)ea.share_id,
		(unsigned long long)eb.share_id);
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		struct cl c;
		if (!cl_open(&c))
			_exit(10);
		struct gpu3d_fence_import ia = { ea.share_id, 0, 0 }, ib = { eb.share_id, 0, 0 };
		if (io(c.fd, GPU3D_FENCE_IMPORT, &ia, sizeof(ia)) != B_OK || io(c.fd, GPU3D_FENCE_IMPORT, &ib,
				sizeof(ib)) != B_OK)
			_exit(11);
		bigtime_t t0 = system_time();
		if (fwait(c.fd, ia.handle, 7, GPU3D_WAIT_FOR_SUBMIT, (t0 + 5000000) * 1000) != B_OK)
			_exit(12);
		bigtime_t dt = system_time() - t0;
		if (fsignal(c.fd, ib.handle, 3) != B_OK)
			_exit(13);
		printf("     child team %d (client %u): imported both, waited %lld us for point 7, signalled point 3\n",
			getpid(), c.id, (long long)dt);
		close(c.fd);
		_exit(0);
	}
	snooze(300000);
	st = fsignal(fd, a, 7);
	status_t wst = fwait(fd, b, 3, GPU3D_WAIT_FOR_SUBMIT, now_ns() + 5000000000ll);
	int status = -1;
	waitpid(pid, &status, 0);
	check(pid > 0 && st == B_OK && wst == B_OK && WIFEXITED(status) && WEXITSTATUS(status) == 0, "fence export/"
		"import across two teams: parent signalled A@7 (%s), child waited and signalled B@3, parent's wait %s,"
		" child exit %d", strerror(st), strerror(wst), WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	fdestroy(fd, a);
	fdestroy(fd, b);
	struct gpu3d_fence_import gone = { ea.share_id, 0, 0 };
	expect("FENCE_IMPORT after the last handle is gone (the token died)", io(fd, GPU3D_FENCE_IMPORT, &gone,
		sizeof(gone)), B_NAME_NOT_FOUND);
}

static void
fence_gpu(struct cl* c)
{
	enum { JOBS = 100 };
	struct stats s0, s1;
	long eop0 = eop_ivs();
	bool got = stats(&s0);
	int32 t = fcreate(c->fd, GPU3D_FENCE_TIMELINE, 0);
	int ok = 0;
	bigtime_t worst = 0;
	for (int i = 1; i <= JOBS; i++) {
		bigtime_t t0 = system_time();
		status_t st = dev_cmd("gpu3d-fence %u %d %d", c->id, t, i);
		if (st == B_OK)
			st = fwait(c->fd, t, i, 0, (t0 + 2000000) * 1000);
		bigtime_t dt = system_time() - t0;
		worst = dt > worst ? dt : worst;
		ok += st == B_OK;
		if (st != B_OK && ok + 5 > i)
			printf("FAIL GPU job %d: %s\n", i, strerror(st));
	}
	long eop1 = eop_ivs();
	got &= stats(&s1);
	check(got && ok == JOBS && eop1 - eop0 >= JOBS && s1.irq - s0.irq >= JOBS - 2, "%d kernel GPU jobs (WRITE_DATA +"
		" RELEASE_MEM INT_SEL 2) each signalled a timeline point: %d waits B_OK (worst %lld us job + wait); CP EOP"
		" IVs +%ld; retired on the EOP IV +%u, by the poll +%u", JOBS, ok, (long long)worst, eop1 - eop0,
		s1.irq - s0.irq, s1.poll - s0.poll);
	bigtime_t t0 = system_time();
	status_t st = dev_cmd("gpu3d-fence %u %d %d nointr", c->id, t, JOBS + 1);
	if (st == B_OK)
		st = fwait(c->fd, t, JOBS + 1, 0, (t0 + 2000000) * 1000);
	bigtime_t dt = system_time() - t0;
	long eop2 = eop_ivs();
	got = stats(&s0);
	check(got && st == B_OK && eop2 == eop1 && s0.poll - s1.poll == 1 && s0.irq == s1.irq, "a job without the"
		" interrupt (INT_SEL 0): %s after %lld us, retired by the 1 ms poll (+%u), no EOP IV (+%ld)", strerror(st),
		(long long)dt, s0.poll - s1.poll, eop2 - eop1);
	int32 bin = fcreate(c->fd, 0, 0);
	st = dev_cmd("gpu3d-fence %u %d 0", c->id, bin);
	expect("a binary fence's payload from a GPU job, waited", st == B_OK ? fwait(c->fd, bin, 0, 0,
		now_ns() + 2000000000ll) : st, B_OK);
	expect("gpu3d-fence on another client's handle", dev_cmd("gpu3d-fence %u %d 1", c->id + 1000, t), B_BAD_VALUE);
	expect("gpu3d-fence at a point not above", dev_cmd("gpu3d-fence %u %d 5", c->id, t), B_BAD_VALUE);
	fdestroy(c->fd, t);
	fdestroy(c->fd, bin);
}

static int
cmd_fence(void)
{
	struct stats s0, s1;
	long areas0 = kernel_count(false), sems0 = kernel_count(true);
	bool got = stats(&s0);
	struct cl c;
	if (!cl_open(&c)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	printf("client %u\n", c.id);
	fence_semantics(c.fd);
	fence_timeouts(c.fd);
	fence_any_all(c.fd);
	fence_waiters(c.fd);
	fence_destroy_waiters(c.fd);
	fence_cross_team(c.fd);
	fence_gpu(&c);
	close(c.fd);
	got &= stats(&s1);
	long areas1 = kernel_count(false), sems1 = kernel_count(true);
	check(got && s1.alive == s0.alive && s1.clients == s0.clients, "no leak: driver fence objects alive %d -> %d,"
		" clients %d -> %d; kernel areas %ld -> %ld, kernel semaphores %ld -> %ld", s0.alive, s1.alive, s0.clients,
		s1.clients, areas0, areas1, sems0, sems1);
	printf("fence: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

/* ---- BOs ---- */
static int32
bo_new(int fd, uint64 size, uint32 domains, uint32 flags, struct gpu3d_bo_create* out)
{
	struct gpu3d_bo_create a = { size, 0, domains, flags, 0, -1, 0 };
	status_t st = io(fd, GPU3D_BO_CREATE, &a, sizeof(a));
	if (out != NULL)
		*out = a;
	return st == B_OK ? a.handle : -(int32)(st & 0xffff) - 1;	/* <= 0 on failure */
}

static status_t
bo_close(int fd, int32 h)
{
	struct gpu3d_bo_close a = { h, 0 };
	return io(fd, GPU3D_BO_CLOSE, &a, sizeof(a));
}

static volatile uint32*
bo_cpu(int fd, int32 h, area_id* area)
{
	struct gpu3d_bo_map m = { h, 0, 0, 0, 0, -1, 0 };
	if (io(fd, GPU3D_BO_MAP, &m, sizeof(m)) != B_OK)
		return NULL;
	if (area != NULL)
		*area = m.area;
	return (volatile uint32*)(addr_t)m.address;
}

static bool
all_zero(volatile uint32* p, uint64 size)
{
	for (uint64 i = 0; i < size / 4; i++)
		if (p[i] != 0)
			return false;
	return true;
}

/* the MC address the kernel job of gpu3d-bo wrote to (its report line) */
static uint64
bo_gpu_write(uint32 client, int32 h, uint32 v, status_t* st)
{
	char l[256], want[64];
	unsigned long long mc = 0;
	*st = dev_cmd("gpu3d-bo %u %d %u", client, h, v);
	snprintf(want, sizeof(want), "gpu3d-bo: client %u handle %d:", client, h);
	if (*st == B_OK && report_line(want, l, sizeof(l))) {
		const char* p = strstr(l, "MC 0x");
		if (p != NULL)
			mc = strtoull(p + 3, NULL, 16);
		printf("     %s\n", l);
	}
	return mc;
}

static sigjmp_buf sJmp;
static void
on_fault(int sig)
{
	siglongjmp(sJmp, sig);
}

struct touch {
	volatile uint32* p;
	int sig;
	uint32 v;
};

static void*
touch_thread(void* arg)
{
	struct touch* t = arg;
	int sig = sigsetjmp(sJmp, 1);
	if (sig == 0)
		t->v = *t->p;
	t->sig = sig;
	return NULL;
}

/* a read of p from a second thread: the signal it took (0: it read t.v) */
static int
touch(volatile uint32* p, uint32* v)
{
	struct sigaction sa, o1, o2;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_fault;
	sigaction(SIGSEGV, &sa, &o1);
	sigaction(SIGBUS, &sa, &o2);
	struct touch t = { p, -1, 0 };
	pthread_join(start(touch_thread, &t), NULL);
	sigaction(SIGSEGV, &o1, NULL);
	sigaction(SIGBUS, &o2, NULL);
	*v = t.v;
	return t.sig;
}

/* bo-child <token> <domain>: a fresh team (load_image, no inherited areas) imports, maps, checks the
 * pattern i * 3 + 1 and writes 0xc0ffee to word 1. Not fork(): on hrev60072 fork() fails while a
 * device BO is mapped (vm_copy_area of the physical-memory clone), and the failed fork leaks the
 * child's copies of the parent's file descriptors (seen as gpu3d clients that never reach free) */
static int
cmd_bo_child(const char* token, const char* domain)
{
	struct cl k;
	if (!cl_open(&k))
		return 10;
	struct gpu3d_bo_import im = { strtoull(token, NULL, 16), 0, 0, 0, 0, 0 };
	if (io(k.fd, GPU3D_BO_IMPORT, &im, sizeof(im)) != B_OK || im.size != 65536 || im.domain != atoi(domain)
		|| im.bo_flags != (GPU3D_BO_SHAREABLE | GPU3D_BO_CPU_MAP))
		return 11;
	volatile uint32* m = bo_cpu(k.fd, im.handle, NULL);
	if (m == NULL)
		return 12;
	for (uint32 i = 0; i < 16384; i++)
		if (m[i] != i * 3 + 1)
			return 13;
	m[1] = 0xc0ffee;
	printf("     child team %d (client %u): imported handle %d, mapped at %p, pattern read, wrote 0xc0ffee\n",
		getpid(), k.id, im.handle, (void*)m);
	close(k.fd);	/* the free hook: the child's handle and mapping go, the BO stays */
	return 0;
}

static char sSelf[B_PATH_NAME_LENGTH];

static void
bo_share(struct cl* c, uint32 domain)
{
	const char* dn = domain == GPU3D_DOMAIN_DEVICE ? "device" : "system";
	struct gpu3d_bo_create a;
	int32 h = bo_new(c->fd, 65536, domain, GPU3D_BO_SHAREABLE | GPU3D_BO_CPU_MAP, &a);
	volatile uint32* p = (volatile uint32*)(addr_t)a.address;
	bool ok = h > 0 && a.domains == domain && p != NULL && all_zero(p, 65536);
	for (uint32 i = 0; ok && i < 16384; i++)
		p[i] = i * 3 + 1;
	struct gpu3d_bo_export e = { h, 0, 0, -1, 0, 0 };
	status_t st = io(c->fd, GPU3D_BO_EXPORT, &e, sizeof(e));
	struct gpu3d_bo_query q = { h, 0, 0, 0, 0, 0, 0 };
	io(c->fd, GPU3D_BO_QUERY, &q, sizeof(q));
	check(ok && st == B_OK && e.share_id != 0 && e.area == a.area && e.size == 65536 && q.share_id == e.share_id,
		"%s BO 64 KiB SHAREABLE, zeroed, pattern written, BO_EXPORT token 0x%016llx area %d (= its mapping)", dn,
		(unsigned long long)e.share_id, e.area);
	fflush(stdout);
	char tok[32], dom[8];
	snprintf(tok, sizeof(tok), "%llx", (unsigned long long)e.share_id);
	snprintf(dom, sizeof(dom), "%u", domain);
	const char* args[] = { sSelf, "bo-child", tok, dom, sNode, NULL };
	extern char** environ;
	thread_id t = load_image(5, args, (const char**)environ);
	status_t ex = -1;
	if (t >= 0) {
		resume_thread(t);
		wait_for_thread(t, &ex);
	}
	check(t >= 0 && ex == 0 && p[1] == 0xc0ffee && p[2] == 7, "%s BO across teams: child team %d exit %d, parent"
		" reads the child's write 0x%x", dn, (int)t, (int)ex, p[1]);
	expect("BO_CLOSE of the exported BO", bo_close(c->fd, h), B_OK);
	struct gpu3d_bo_import gone = { e.share_id, 0, 0, 0, 0, 0 };
	expect("BO_IMPORT after the BO died (the token died with it)", io(c->fd, GPU3D_BO_IMPORT, &gone,
		sizeof(gone)), B_NAME_NOT_FOUND);
}

static int
cmd_bo(void)
{
	struct stats s0, s1;
	struct gpu3d_info inf;
	long areas0 = kernel_count(false);
	bool got = stats(&s0);
	struct cl a, b;
	if (!cl_open(&a) || !cl_open(&b)) {
		printf("FAIL open/CLIENT_INIT\n");
		return 1;
	}
	io(a.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	printf("clients %u, %u; domains 0x%x: system %llu MiB, device %llu MiB; features 0x%llx\n", a.id, b.id,
		inf.domain_mask, (unsigned long long)(inf.domain_size[0] >> 20),
		(unsigned long long)(inf.domain_size[1] >> 20), (unsigned long long)inf.features);
	const uint64 size = (1 << 20) + 4096;
	struct gpu3d_bo_create c;
	int32 h = bo_new(a.fd, size - 100, GPU3D_DOMAIN_DEVICE | GPU3D_DOMAIN_SYSTEM,
		GPU3D_BO_CPU_MAP | GPU3D_BO_SHAREABLE, &c);
	volatile uint32* p = (volatile uint32*)(addr_t)c.address;
	check(h > 0 && c.size == size && c.domains == GPU3D_DOMAIN_DEVICE && c.area >= 0 && p != NULL,
		"BO_CREATE %llu bytes, DEVICE|SYSTEM, CPU_MAP|SHAREABLE: handle %d, size %llu, domain %u, area %d at %p",
		(unsigned long long)(size - 100), h, (unsigned long long)c.size, c.domains, c.area, (void*)p);
	if (h <= 0 || p == NULL)
		return 1;
	check(all_zero(p, size), "the new device BO reads all zero (%llu bytes)", (unsigned long long)size);
	status_t st;
	uint64 mcA = bo_gpu_write(a.id, h, 0xdeadbeef, &st);
	check(st == B_OK && mcA != 0 && p[0] == 0xdeadbeef && p[1] == 0, "a kernel-built WRITE_DATA job (VMID 0, MC"
		" 0x%llx) wrote 0xdeadbeef, the client reads 0x%08x", (unsigned long long)mcA, p[0]);
	for (uint64 i = 1; i < size / 4; i++)
		p[i] = 0xa5a5a5a5;
	void* ca = NULL;
	area_id clone = clone_area("gpu3d_test stale clone", &ca, B_ANY_ADDRESS, B_READ_AREA, c.area);
	volatile uint32* cp = ca;
	check(clone >= 0 && cp[0] == 0xdeadbeef && cp[size / 4 - 1] == 0xa5a5a5a5, "clone_area of the SHAREABLE"
		" mapping (a clone the driver does not record): area %d reads the same data", clone);
	expect("BO_CLOSE (the last handle: the BO dies)", bo_close(a.fd, h), B_OK);
	uint32 v;
	int sig = touch(p, &v);
	check(sig != 0, "the closed BO's mapping touched from a second thread: %s", sig != 0 ? (sig == SIGSEGV
		? "SIGSEGV" : "SIGBUS") : "read a value");
	area_info ai;
	status_t cs = get_area_info(clone, &ai);
	sig = touch(cp, &v);
	check(sig != 0 && cs == B_OK, "the unrecorded clone after the BO died: the area still exists (%s, %s) and a"
		" read from a second thread faults (%s%s)", strerror(cs), ai.name, sig != 0 ? (sig == SIGSEGV ? "SIGSEGV"
		: "SIGBUS") : "read 0x", sig != 0 ? "" : "value");
	if (sig == 0)
		printf("     the stale clone read 0x%08x\n", v);
	delete_area(clone);
	int32 h2 = bo_new(b.fd, size, GPU3D_DOMAIN_DEVICE, 0, NULL);
	volatile uint32* q = h2 > 0 ? bo_cpu(b.fd, h2, NULL) : NULL;
	bool zero = q != NULL && all_zero(q, size);
	uint64 mcB = h2 > 0 ? bo_gpu_write(b.id, h2, 0x12345678, &st) : 0;
	check(zero && st == B_OK && mcB == mcA && q[0] == 0x12345678, "a second client's device BO of the same size: the"
		" same pages (MC 0x%llx) read only zeros before its own GPU write (0x%08x)", (unsigned long long)mcB,
		q != NULL ? q[0] : 0);
	expect("BO_CLOSE (second client)", bo_close(b.fd, h2), B_OK);
	expect("gpu3d-bo on a closed handle", dev_cmd("gpu3d-bo %u %d 1", b.id, h2), B_BAD_VALUE);
	int32 hs = bo_new(a.fd, 8192, GPU3D_DOMAIN_SYSTEM, 0, NULL);
	expect("gpu3d-bo on a system BO (no MC address at VMID 0)", dev_cmd("gpu3d-bo %u %d 1", a.id, hs), B_BAD_VALUE);
	bo_close(a.fd, hs);
	bo_share(&a, GPU3D_DOMAIN_DEVICE);
	bo_share(&a, GPU3D_DOMAIN_SYSTEM);
	close(a.fd);
	close(b.fd);
	got &= stats(&s1);
	long areas1 = kernel_count(false);
	check(got && s1.clients == s0.clients && s1.bos == s0.bos && s1.used == s0.used && s1.gtt == s0.gtt
		&& s1.shares == s0.shares && areas1 == areas0, "no leak: clients %d -> %d, BOs %d -> %d, heap pages used %u -> %u, GTT bytes %llu -> %llu, share tokens"
		" %u -> %u, kernel areas %ld -> %ld", s0.clients, s1.clients, s0.bos, s1.bos, s0.used, s1.used, s0.gtt, s1.gtt, s0.shares,
		s1.shares, areas0, areas1);
	printf("bo: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

static int
cmd_bo_neg(void)
{
	struct cl a, b;
	struct gpu3d_info inf;
	struct stats s0, s1;
	bool got = stats(&s0);
	if (!cl_open(&a) || !cl_open(&b))
		return 1;
	io(a.fd, GPU3D_GET_INFO, &inf, sizeof(inf));
	struct gpu3d_bo_create c = { 4096, 0, GPU3D_DOMAIN_DEVICE, 0, 0, -1, 0 };
#define CREATE(what, want, ...) do { c = (struct gpu3d_bo_create){ __VA_ARGS__ }; \
	status_t s_ = io(a.fd, GPU3D_BO_CREATE, &c, sizeof(c)); expect(what, s_, want); \
	if (s_ == B_OK) bo_close(a.fd, c.handle); } while (0)
	CREATE("BO_CREATE size 0", B_BAD_VALUE, 0, 0, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE size 2^64 - 1 (rounding overflows)", B_BAD_VALUE, ~0ull, 0, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE domains 0", B_BAD_VALUE, 4096, 0, 0, 0);
	CREATE("BO_CREATE domain 4", B_BAD_VALUE, 4096, 0, 4, 0);
	CREATE("BO_CREATE flag 0x10", B_BAD_VALUE, 4096, 0, GPU3D_DOMAIN_DEVICE, 0x10);
	CREATE("BO_CREATE driver flag 1 << 20", B_BAD_VALUE, 4096, 0, GPU3D_DOMAIN_DEVICE, 1u << 20);
	CREATE("BO_CREATE NO_CPU_ACCESS | CPU_MAP", B_BAD_VALUE, 4096, 0, GPU3D_DOMAIN_DEVICE,
		GPU3D_BO_NO_CPU_ACCESS | GPU3D_BO_CPU_MAP);
	CREATE("BO_CREATE alignment 3", B_BAD_VALUE, 4096, 3, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE alignment 2048", B_BAD_VALUE, 4096, 2048, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE alignment 2^33", B_BAD_VALUE, 4096, 1ull << 33, GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE alignment 2 MiB, VM_ALWAYS_VALID | EXPLICIT_SYNC | COHERENT | DISCARDABLE", B_OK, 4096,
		2 << 20, GPU3D_DOMAIN_DEVICE, 0xf0000);
	CREATE("BO_CREATE device > 50 % of the heap (per-client cap)", B_NO_MEMORY, inf.domain_size[1] / 2 + 4096, 0,
		GPU3D_DOMAIN_DEVICE, 0);
	CREATE("BO_CREATE system > 25 % of RAM (per-client cap)", B_NO_MEMORY, inf.domain_size[0] / 2 + 4096, 0,
		GPU3D_DOMAIN_SYSTEM, 0);
	expect("BO_CREATE length 39", io(a.fd, GPU3D_BO_CREATE, &c, 39), B_BAD_VALUE);
	expect("BO_CREATE at address 16", io(a.fd, GPU3D_BO_CREATE, (void*)16, sizeof(c)), B_BAD_ADDRESS);
	int32 nca = bo_new(a.fd, 8192, GPU3D_DOMAIN_DEVICE, GPU3D_BO_NO_CPU_ACCESS, NULL);
	int32 h = bo_new(a.fd, 8192, GPU3D_DOMAIN_DEVICE, 0, NULL);
	struct gpu3d_bo_map m;
#define MAP(what, want, ...) do { m = (struct gpu3d_bo_map){ __VA_ARGS__ }; \
	expect(what, io(a.fd, GPU3D_BO_MAP, &m, sizeof(m)), want); } while (0)
	MAP("BO_MAP of a NO_CPU_ACCESS BO", B_NOT_ALLOWED, nca, 0, 0, 0, 0, -1, 0);
	MAP("BO_MAP offset 1", B_BAD_VALUE, h, 0, 1, 0, 0, -1, 0);
	MAP("BO_MAP offset 4096 (a sub-range)", B_UNSUPPORTED, h, 0, 4096, 0, 0, -1, 0);
	MAP("BO_MAP size 4096 (a sub-range)", B_UNSUPPORTED, h, 0, 0, 4096, 0, -1, 0);
	MAP("BO_MAP offset at the end", B_BAD_VALUE, h, 0, 8192, 0, 0, -1, 0);
	MAP("BO_MAP offset + size overflows", B_BAD_VALUE, h, 0, 4096, ~0ull & ~4095ull, 0, -1, 0);
	MAP("BO_MAP flags 4", B_BAD_VALUE, h, 4, 0, 0, 0, -1, 0);
	MAP("BO_MAP reserved", B_BAD_VALUE, h, 0, 0, 0, 0, -1, 1);
	MAP("BO_MAP FIXED unaligned", B_BAD_VALUE, h, GPU3D_MAP_FIXED, 0, 0, 0x10000001, -1, 0);
	MAP("BO_MAP FIXED at a kernel address", B_BAD_VALUE, h, GPU3D_MAP_FIXED, 0, 0, 0xffffffff80000000ull, -1, 0);
	MAP("BO_MAP handle 0", B_BAD_VALUE, 0, 0, 0, 0, 0, -1, 0);
	MAP("BO_MAP handle 9999", B_BAD_VALUE, 9999, 0, 0, 0, 0, -1, 0);
	MAP("BO_MAP", B_OK, h, 0, 0, 0, 0, -1, 0);
	struct gpu3d_bo_map m1 = m;
	MAP("BO_MAP again", B_OK, h, 0, 0, 8192, 0, -1, 0);
	check(m.area == m1.area && m.address == m1.address, "... the same area and address (%d %p)", m.area,
		(void*)(addr_t)m.address);
	int32 h3 = bo_new(a.fd, 8192, GPU3D_DOMAIN_SYSTEM, 0, NULL);
	MAP("BO_MAP FIXED on the other BO's mapping", B_BAD_VALUE, h3, GPU3D_MAP_FIXED, 0, 0, m1.address, -1, 0);
	struct gpu3d_bo_unmap u = { h, 0 };
	expect("BO_UNMAP", io(a.fd, GPU3D_BO_UNMAP, &u, sizeof(u)), B_OK);
	expect("BO_UNMAP again", io(a.fd, GPU3D_BO_UNMAP, &u, sizeof(u)), B_BAD_VALUE);
	u.reserved = 1;
	expect("BO_UNMAP reserved", io(a.fd, GPU3D_BO_UNMAP, &u, sizeof(u)), B_BAD_VALUE);
	area_info ai;
	check(get_area_info(m1.area, &ai) != B_OK, "the unmapped area is gone");
	struct gpu3d_bo_query q = { h, 0, 0, 0, 0, 0, 0 };
	expect("BO_QUERY", io(a.fd, GPU3D_BO_QUERY, &q, sizeof(q)), B_OK);
	check(q.size == 8192 && q.domain == GPU3D_DOMAIN_DEVICE && q.flags == 0 && q.share_id == 0, "... size %llu domain"
		" %u flags 0x%x share_id %llu", (unsigned long long)q.size, q.domain, q.flags, (unsigned long long)q.share_id);
	q.reserved2 = 1;
	expect("BO_QUERY reserved2", io(a.fd, GPU3D_BO_QUERY, &q, sizeof(q)), B_BAD_VALUE);
	q = (struct gpu3d_bo_query){ h, 0, 0, 0, 0, 0, 0 };
	expect("BO_QUERY of client 1's handle from client 2", io(b.fd, GPU3D_BO_QUERY, &q, sizeof(q)), B_BAD_VALUE);
	struct gpu3d_bo_cpu_access ca;
#define ACCESS(what, want, ...) do { ca = (struct gpu3d_bo_cpu_access){ __VA_ARGS__ }; \
	expect(what, io(a.fd, GPU3D_BO_CPU_ACCESS, &ca, sizeof(ca)), want); } while (0)
	ACCESS("BO_CPU_ACCESS END without BEGIN", B_BAD_VALUE, h, GPU3D_CPU_ACCESS_END | GPU3D_CPU_ACCESS_READ, 0, 0);
	ACCESS("BO_CPU_ACCESS BEGIN | END", B_BAD_VALUE, h, 3 | GPU3D_CPU_ACCESS_READ, 0, 0);
	ACCESS("BO_CPU_ACCESS without READ/WRITE", B_BAD_VALUE, h, GPU3D_CPU_ACCESS_BEGIN, 0, 0);
	ACCESS("BO_CPU_ACCESS flag 0x10", B_BAD_VALUE, h, 0x10 | GPU3D_CPU_ACCESS_BEGIN | GPU3D_CPU_ACCESS_READ, 0, 0);
	ACCESS("BO_CPU_ACCESS past the end", B_BAD_VALUE, h, GPU3D_CPU_ACCESS_BEGIN | GPU3D_CPU_ACCESS_READ, 4096, 4097);
	ACCESS("BO_CPU_ACCESS BEGIN", B_OK, h, GPU3D_CPU_ACCESS_BEGIN | GPU3D_CPU_ACCESS_WRITE, 0, 8192);
	ACCESS("BO_CPU_ACCESS END", B_OK, h, GPU3D_CPU_ACCESS_END | GPU3D_CPU_ACCESS_WRITE, 0, 8192);
	struct gpu3d_bo_export e = { h, 0, 0, -1, 0, 0 };
	expect("BO_EXPORT of a BO without SHAREABLE", io(a.fd, GPU3D_BO_EXPORT, &e, sizeof(e)), B_NOT_ALLOWED);
	e.flags = 1;
	expect("BO_EXPORT flags 1", io(a.fd, GPU3D_BO_EXPORT, &e, sizeof(e)), B_BAD_VALUE);
	struct gpu3d_bo_import im = { 0x1234, 0, 0, 0, 0, 0 };
	expect("BO_IMPORT unknown token", io(a.fd, GPU3D_BO_IMPORT, &im, sizeof(im)), B_NAME_NOT_FOUND);
	im.share_id = 0;
	expect("BO_IMPORT token 0", io(a.fd, GPU3D_BO_IMPORT, &im, sizeof(im)), B_NAME_NOT_FOUND);
	im.flags = 1;
	expect("BO_IMPORT flags 1", io(a.fd, GPU3D_BO_IMPORT, &im, sizeof(im)), B_BAD_VALUE);
	struct gpu3d_bo_close cl = { h, 1 };
	expect("BO_CLOSE reserved", io(a.fd, GPU3D_BO_CLOSE, &cl, sizeof(cl)), B_BAD_VALUE);
	expect("BO_CLOSE from client 2", bo_close(b.fd, h), B_BAD_VALUE);
	expect("BO_CLOSE", bo_close(a.fd, h), B_OK);
	expect("BO_CLOSE twice", bo_close(a.fd, h), B_BAD_VALUE);
	bo_close(a.fd, nca);
	bo_close(a.fd, h3);
	/* IMPORT_AREA (H3) */
	void* ap;
	area_id ar = create_area("gpu3d_test import", &ap, B_ANY_ADDRESS, 65536, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
	for (int i = 0; i < 16384; i++)
		((uint32*)ap)[i] = 0x5a000000 | i;
	struct gpu3d_bo_import_area ia;
#define IMPORT(what, want, ...) do { ia = (struct gpu3d_bo_import_area){ __VA_ARGS__ }; \
	expect(what, io(a.fd, GPU3D_BO_IMPORT_AREA, &ia, sizeof(ia)), want); } while (0)
	IMPORT("IMPORT_AREA domain DEVICE", B_BAD_VALUE, ar, GPU3D_DOMAIN_DEVICE, 0, 65536, 0, 0, 0);
	IMPORT("IMPORT_AREA offset 100", B_BAD_VALUE, ar, GPU3D_DOMAIN_SYSTEM, 100, 4096, 0, 0, 0);
	IMPORT("IMPORT_AREA past the area", B_BAD_VALUE, ar, GPU3D_DOMAIN_SYSTEM, 4096, 65536, 0, 0, 0);
	IMPORT("IMPORT_AREA SHAREABLE", B_UNSUPPORTED, ar, GPU3D_DOMAIN_SYSTEM, 0, 65536, GPU3D_BO_SHAREABLE, 0, 0);
	IMPORT("IMPORT_AREA reserved", B_BAD_VALUE, ar, GPU3D_DOMAIN_SYSTEM, 0, 65536, 0, 0, 1);
	IMPORT("IMPORT_AREA of a kernel area", B_NOT_ALLOWED, 1, GPU3D_DOMAIN_SYSTEM, 0, 4096, 0, 0, 0);
	void* rp;
	area_id ro = create_area("gpu3d_test ro", &rp, B_ANY_ADDRESS, 4096, B_FULL_LOCK, B_READ_AREA);
	IMPORT("IMPORT_AREA of a read-only area", B_NOT_ALLOWED, ro, GPU3D_DOMAIN_SYSTEM, 0, 4096, 0, 0, 0);
	area_id nl = create_area("gpu3d_test nolock", &rp, B_ANY_ADDRESS, 4096, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	IMPORT("IMPORT_AREA of a B_NO_LOCK area", B_NOT_ALLOWED, nl, GPU3D_DOMAIN_SYSTEM, 0, 4096, 0, 0, 0);
	delete_area(ro);
	delete_area(nl);
	IMPORT("IMPORT_AREA 32 KiB at offset 16 KiB", B_OK, ar, GPU3D_DOMAIN_SYSTEM, 16384, 32768, 0, 0, 0);
	int32 hi = ia.handle;
	q = (struct gpu3d_bo_query){ hi, 0, 0, 0, 0, 0, 0 };
	io(a.fd, GPU3D_BO_QUERY, &q, sizeof(q));
	volatile uint32* ip = bo_cpu(a.fd, hi, NULL);
	delete_area(ar);	/* the BO keeps the pages */
	check(q.size == 32768 && q.domain == GPU3D_DOMAIN_SYSTEM && ip != NULL && ip[0] == (0x5a000000 | 4096)
		&& ip[8191] == (0x5a000000 | 12287), "... handle %d, size %llu, domain %u; mapped at %p, it reads the area's"
		" data at the offset after the area was deleted (0x%08x)", hi, (unsigned long long)q.size, q.domain,
		(void*)ip, ip != NULL ? ip[0] : 0);
	expect("BO_CLOSE of the import", bo_close(a.fd, hi), B_OK);
	close(a.fd);
	close(b.fd);
	got &= stats(&s1);
	check(got && s1.clients == s0.clients && s1.bos == s0.bos && s1.used == s0.used && s1.gtt == s0.gtt, "no leak:"
		" clients %d -> %d, BOs %d -> %d, heap pages %u -> %u, GTT bytes %llu -> %llu", s0.clients, s1.clients, s0.bos, s1.bos, s0.used, s1.used, s0.gtt, s1.gtt);
	printf("bo-neg: %s\n", sBad == 0 ? "PASS" : "FAIL");
	return sBad != 0;
}

int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s info|cycles <n>|neg|hold <s>|fence|bo|bo-neg [node]\n", argv[0]);
		return 2;
	}
	int num = strcmp(argv[1], "cycles") == 0 || strcmp(argv[1], "hold") == 0 ? 1
		: strcmp(argv[1], "bo-child") == 0 ? 2 : 0;
	if (argc < 2 + num || !find_node(argc > 2 + num ? argv[2 + num] : NULL))
		return 2;
	if (realpath(argv[0], sSelf) == NULL)
		strlcpy(sSelf, argv[0], sizeof(sSelf));
	if (strcmp(argv[1], "info") == 0)
		return cmd_info();
	if (strcmp(argv[1], "cycles") == 0)
		return cmd_cycles(atol(argv[2]));
	if (strcmp(argv[1], "neg") == 0)
		return cmd_neg();
	if (strcmp(argv[1], "hold") == 0)
		return cmd_hold(atol(argv[2]));
	if (strcmp(argv[1], "fence") == 0)
		return cmd_fence();
	if (strcmp(argv[1], "bo") == 0)
		return cmd_bo();
	if (strcmp(argv[1], "bo-neg") == 0)
		return cmd_bo_neg();
	if (strcmp(argv[1], "bo-child") == 0 && argc > 3)
		return cmd_bo_child(argv[2], argv[3]);
	fprintf(stderr, "unknown command %s\n", argv[1]);
	return 2;
}
