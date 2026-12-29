/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Self-test of amdgpu_ipdisc.c on any host: feeds it fake cards and saved
 * tables made from the 780M's. The versions of the made-up cards are only
 * plausible. Run from the repository root:
 *   cc -g -Wall -Wextra -fsanitize=address,undefined -o /tmp/t tools/ipdisc/test_ipdisc.c && /tmp/t [case to print]
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/wait.h>

typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef uint64_t uint64;
typedef uint64_t phys_addr_t;

/* the parts of Haiku's OS.h, PCI.h and poke.h the tool uses */
#define B_OK 0
#define B_ERROR (-1)
#define B_PAGE_SIZE 4096
#define B_READ_AREA 1
#define B_WRITE_AREA 2
#define B_ANY_ADDRESS 0
#define POKE_DEVICE_FULLNAME "/dev/misc/poke"
#define POKE_SIGNATURE 0
enum { POKE_GET_NTH_PCI_INFO = 1, POKE_MAP_MEMORY };
typedef struct {
	uint16 vendor_id, device_id;
	uint8 bus, device, function, revision, class_api, class_sub, class_base;
	union {
		struct {
			uint32 base_registers[6], base_register_sizes[6];
			uint16 subsystem_vendor_id, subsystem_id;
		} h0;
	} u;
} pci_info;
typedef struct { uint32 signature; uint8 index; pci_info* info; int status; } pci_info_args;
typedef struct {
	uint32 signature;
	const char* name;
	phys_addr_t physical_address;
	size_t size;
	uint32 flags, protection;
	void* address;
	int area;
} mem_map_args;

#define FB_BASE		0x7c00000000ull
#define MMIO_BASE	0xdc600000u
#define OLD_INDEX	0xffe03114u

/* the fake card: its registers, and one 64 KiB piece of VRAM at sTableAt */
static uint32 sRegs[0x20000];
static uint8 sTable[65536], sFbWindow[65536];
static uint64 sTableAt;
static pci_info sGpus[3];
static int sNumGpus;

static uint32
mmio_rd(const volatile uint32* p)
{
	if (p != &sRegs[1])
		return *p;
	uint64 pos = ((uint64)sRegs[6] << 31 | (sRegs[0] & 0x7fffffff)) - sTableAt;
	return pos < sizeof(sTable) ? *(uint32*)(sTable + pos) : 0xffffffff;
}

static void
mmio_wr(volatile uint32* p, uint32 v)
{
	if (p != &sRegs[0] && p != &sRegs[6]) {
		printf("TEST: write to a register other than MM_INDEX\n");
		abort();
	}
	if (sRegs[0xde3] == 0 || sRegs[0xde3] == 0xffffffff)
		printf("TEST: write with an unusable memory size\n");
	*p = v;
}

static int
fake_ioctl(int fd, int op, void* arg, size_t size)
{
	(void)fd, (void)size;
	if (op == POKE_GET_NTH_PCI_INFO) {
		pci_info_args* a = arg;
		a->status = a->index < sNumGpus ? B_OK : B_ERROR;
		if (a->status == B_OK)
			*a->info = sGpus[a->index];
		return 0;
	}
	mem_map_args* m = arg;
	m->area = 1;
	m->address = m->physical_address == MMIO_BASE ? (void*)sRegs : (void*)sFbWindow;
	return 0;
}

static int
fake_open(void)
{
	return 3;
}

#define HAVE_HW
#define MMIO_RD(p)	mmio_rd(p)
#define MMIO_WR(p, v)	mmio_wr(p, v)
#define ioctl		fake_ioctl
#define open(path, mode) fake_open()
#define main		ipdisc_main
#include "amdgpu_ipdisc.c"
#undef main
#undef open

static uint8 s780M[65536], sTest[65536];
static uint32 sSize;
static char sOut[1 << 20];
static char sOutPath[512], sBinPath[512];
static int sFailed;
static const char* sPrint;

static void
put16(uint8* p, uint32 v)
{
	p[0] = v;
	p[1] = v >> 8;
}

static void
fix_checksums(uint8* b)
{
	uint32 ip = le16(b + 12), gc = le16(b + 20);
	if (ip + 80 <= sSize && ip + le16(b + ip + 6) <= sSize)
		put16(b + 14, bytesum(b + ip, le16(b + ip + 6)));
	if (gc + 12 <= sSize && gc + le16(b + gc + 8) <= sSize)
		put16(b + 22, bytesum(b + gc, le16(b + gc + 8)));
	put16(b + 8, bytesum(b + 10, sSize - 10));
}

/* sTest = the 780M's table; set() changes a block, id 0 of set_id removes it */
static uint8*
entry(uint16 id)
{
	uint8* p = sTest + le16(sTest + le16(sTest + 12) + 16);
	for (int n = le16(p + 2), i = 0; i < n; i++) {
		uint8* ip = i == 0 ? p + 4 : p;
		if (le16(ip) == id)
			return ip;
		p = ip + 8 + ip[3] * 4;
	}
	abort();
}

static void
set(uint16 id, uint8 a, uint8 b, uint8 c)
{
	uint8* ip = entry(id);
	ip[4] = a;
	ip[5] = b;
	ip[6] = c;
}

static void
reset(void)
{
	memcpy(sTest, s780M, sizeof(sTest));
}

/* the made-up Radeon RX 7600 */
static void
navi33(void)
{
	reset();
	set(271, 3, 2, 1);
	set(255, 13, 0, 7);
	set(1, 13, 0, 7);
	set(11, 11, 0, 2);
	set(34, 3, 0, 2);
	set(42, 6, 0, 2);
	set(108, 4, 3, 0);
}

/* Runs the tool in a child; its output is in sOut. Returns the exit code. */
static int
run(const char* name, int argc, const char** args)
{
	char* argv[8] = { "amdgpu_ipdisc" };
	for (int i = 0; i < argc; i++)
		argv[i + 1] = (char*)args[i];
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		if (!freopen(sOutPath, "w", stdout) || dup2(fileno(stdout), 2) < 0)
			_exit(99);
		exit(ipdisc_main(argc + 1, argv));
	}
	int status = 0;
	waitpid(pid, &status, 0);
	FILE* f = fopen(sOutPath, "r");
	size_t n = f != NULL ? fread(sOut, 1, sizeof(sOut) - 1, f) : 0;
	sOut[n] = '\0';
	if (f != NULL)
		fclose(f);
	if (sPrint != NULL && !strcmp(name, sPrint))
		fputs(sOut, stdout);
	if (!WIFEXITED(status) || strstr(sOut, "runtime error") || strstr(sOut, "Sanitizer")
		|| strstr(sOut, "TEST:")) {
		printf("FAIL %s: crashed or misbehaved\n%s\n", name, sOut);
		sFailed++;
		return -1;
	}
	return WEXITSTATUS(status);
}

static void
expect(const char* name, int code, int wantCode, const char* text)
{
	int ok = code == wantCode && strstr(sOut, text) != NULL;
	if (!ok) {
		printf("FAIL %s: exit %d, want %d and \"%s\"\n", name, code, wantCode, text);
		sFailed++;
	}
}

/* sTest through -f */
static int
run_file(const char* name, uint32 size)
{
	FILE* f = fopen(sBinPath, "wb");
	if (f == NULL || fwrite(sTest, 1, size, f) != size || fclose(f) != 0)
		abort();
	return run(name, 3, (const char*[]){ "-r", "-f", sBinPath });
}

static int
count(const char* text)
{
	int n = 0;
	for (const char* p = sOut; (p = strstr(p, text)) != NULL; p++)
		n++;
	return n;
}

/* one fake card with sTest at VRAM offset at */
static void
card(uint16 id, uint32 mib, uint64 at)
{
	memset(sRegs, 0, sizeof(sRegs));
	memset(sFbWindow, 0xff, sizeof(sFbWindow));
	sRegs[0] = OLD_INDEX;
	sRegs[6] = 1;
	sRegs[0xde3] = mib;
	sRegs[0x16061] = 0x80000000;
	memcpy(sTable, sTest, sizeof(sTable));
	sTableAt = at;
	sGpus[0] = (pci_info){ .vendor_id = 0x1002, .device_id = id, .bus = 3, .revision = 0xcf,
		.class_base = 3, .u.h0 = { { (uint32)FB_BASE | 0xc, FB_BASE >> 32, 0, 0, 0, MMIO_BASE },
			{ 0x10000000, 0, 0x200000, 0, 0x100, 0x80000 }, 0x1da2, 0xe475 } };
	sNumGpus = 1;
}

static const char* kReport[] = { "-r" };
#define RESTORED "(readback 0xffe03114 0x00000001)"
#define AT(mib)	(((uint64)(mib) << 20) - 65536)

int
main(int argc, char** argv)
{
	sPrint = argc > 1 ? argv[1] : NULL;
	FILE* f = fopen("tests/fixtures/ipdisc-haiku780-bin.txt", "r");
	char line[256];
	while (f != NULL && fgets(line, sizeof(line), f)) {
		unsigned v;
		for (char* p = line; line[0] != '#' && sscanf(p, "%2x", &v) == 1; p += 2)
			s780M[sSize++] = v;
	}
	const char* tmp = getenv("TMPDIR") != NULL ? getenv("TMPDIR") : "/tmp";
	snprintf(sOutPath, sizeof(sOutPath), "%s/ipdisc-out-XXXXXX", tmp);
	snprintf(sBinPath, sizeof(sBinPath), "%s/ipdisc-bin-XXXXXX", tmp);
	if (sSize != 1212 || close(mkstemp(sOutPath)) != 0 || close(mkstemp(sBinPath)) != 0) {
		printf("cannot read the fixture (run from the repository root) or make temp files\n");
		return 1;
	}
	fclose(f);

	reset();
	expect("780M", run_file("780M", sSize), 0, "VERDICT: same hardware as the 780M\n");
	if (count(" same\n") != 11 || count("not in tools") != 0)
		expect("780M", 0, 0, "11 blocks the same and nothing to add");

	set(255, 13, 0, 11);
	set(1, 13, 0, 11);
	set(11, 11, 0, 4);
	fix_checksums(sTest);
	expect("phoenix2", run_file("phoenix2", sSize), 0, "same display engine, other firmware");
	expect("phoenix2", 0, 0, "amdgpu/psp_13_0_11_toc.bin amdgpu/psp_13_0_11_ta.bin: not in");
	expect("phoenix2", 0, 0, "Memory type: APU");

	reset();
	entry(271)[8] ^= 1;
	fix_checksums(sTest);
	expect("moved", run_file("moved", sSize), 0, "same version, other addresses");
	expect("moved", 0, 0, "VERDICT: same display engine, other firmware or addresses");

	reset();
	set(271, 3, 1, 5);
	fix_checksums(sTest);
	expect("dcn315", run_file("dcn315", sSize), 0, "VERDICT: close relative (DCN 3.1.x)");

	reset();
	set(271, 3, 5, 0);
	set(255, 14, 0, 0);
	set(1, 14, 0, 0);
	set(11, 11, 5, 0);
	fix_checksums(sTest);
	expect("dcn35", run_file("dcn35", sSize), 0, "amdgpu/dcn_3_5_dmcub.bin");
	expect("dcn35", 0, 0, "Memory type: APU");
	expect("dcn35", 0, 0, "VERDICT: needs a new port");

	reset();
	set(271, 9, 1, 0);
	set(255, 99, 0, 0);
	set(1, 99, 0, 0);
	set(11, 99, 0, 0);
	fix_checksums(sTest);
	expect("future", run_file("future", sSize), 0, "VERDICT: needs a new port");
	expect("future", 0, 0, "Memory type: unknown");
	if (count("unconfirmed") != 4 || count(".bin") != 0)
		expect("future", 0, 0, "4 unconfirmed parts and no firmware name");

	reset();
	put16(entry(271), 282);
	fix_checksums(sTest);
	expect("no display", run_file("no display", sSize), 0, "3.1.4     missing");
	expect("no display", 0, 0, "VERDICT: needs a new port");
	reset();
	put16(entry(4), 282);
	fix_checksums(sTest);
	expect("no SMUIO", run_file("no SMUIO", sSize), 0, "13.0.7    missing");

	/* damaged input */
	reset();
	for (uint32 n = 0; n < sSize; n += 13)
		expect("truncated", run_file("truncated", n), 1, "FATAL");
	sTest[600] ^= 1;
	expect("corrupted", run_file("corrupted", sSize), 1, "checksum mismatch");
	reset();
	put16(sTest + le16(sTest + 12) + 16, sSize - 2);
	fix_checksums(sTest);
	expect("die outside", run_file("die outside", sSize), 1, "die header lies outside");
	reset();
	entry(216)[3] = 255;
	fix_checksums(sTest);
	expect("list outside", run_file("list outside", sSize), 1, "IP list runs past binary");
	if (count(" 216 ") != 0)
		expect("list outside", 0, 0, "the entry not printed");
	srand(1);
	for (int i = 0; i < 2000; i++) {
		reset();
		for (int k = rand() % 6; k >= 0; k--)
			sTest[(rand() % 2 ? 10 + rand() % 160 : 10 + rand() % (sSize - 10))] = rand();
		put16(sTest + 10, i % 4 == 0 ? (uint32)rand() % sSize : sSize);
		fix_checksums(sTest);
		run_file("fuzz", sSize);
	}

	/* fake cards: 4 GiB carve-out as on the 780M, then an 8 GiB card */
	reset();
	card(0x1900, 4096, AT(4096));
	expect("card 780M", run("card 780M", 1, kReport), 0, "VERDICT: same hardware as the 780M");
	expect("card 780M", 0, 0, RESTORED);
	/* without -r the output is still that of the recorded run */
	sGpus[0].revision = 0xc4;
	sGpus[0].bus = 101;
	sRegs[0x16a00] = 2;
	expect("recorded", run("recorded", 3, (const char*[]){ "-m", "-o", sBinPath }), 0, "GC info");
	f = fopen("tests/fixtures/ipdisc-haiku780.txt", "r");
	const char* p = sOut;
	while (f != NULL && fgets(line, sizeof(line), f)) {
		if (line[0] == '#' || !strncmp(line, "exit status", 11))
			continue;
		if (strncmp(p, line, strncmp(line, "saved 1212", 10) ? strlen(line) : 10) != 0) {
			expect("recorded", 0, 0, line);
			break;
		}
		p = strchr(p, '\n') + 1;
	}
	if (f == NULL || *p != '\0')
		expect("recorded", 0, 1, "exactly the recorded lines");
	navi33();
	fix_checksums(sTest);
	card(0x7480, 8192, AT(8192));
	expect("7480", run("7480", 1, kReport), 0, "VERDICT: needs a new port");
	expect("7480", 0, 0, RESTORED);
	expect("7480", 0, 0, "amdgpu/dcn_3_2_1_dmcub.bin");
	expect("7480", 0, 0, "amdgpu/gmc_v11_0.c");
	expect("7480", 0, 0, "Memory type: dedicated");

	/* resizable BAR: readable through BAR0, so no register is written */
	memcpy(sFbWindow, sTest, sizeof(sFbWindow));
	sGpus[0].u.h0.base_register_sizes[0] = 0;
	sGpus[0].u.h0.base_register_sizes[1] = 2;
	expect("rebar", run("rebar", 1, kReport), 0, "VERDICT: needs a new port");
	if (count("saved MM_INDEX") != 0)
		expect("rebar", 0, 0, "no MM_INDEX write");

	/* newer cards: the table is where DRIVER_SCRATCH says */
	card(0x7480, 8192, 0x123450000);
	sRegs[0x94] = 0x23450000;
	sRegs[0x95] = 1;
	sRegs[0x96] = 0x10000;
	expect("scratch", run("scratch", 1, kReport), 0, "VERDICT: needs a new port");
	if (count(RESTORED) != 2)
		expect("scratch", 0, 0, "two restores");
	sRegs[0x95] = 2;
	expect("scratch outside", run("scratch outside", 1, kReport), 1, "points outside VRAM");
	expect("scratch outside", 0, 0, RESTORED);

	/* nothing there, a broken size, a switched off card */
	card(0x9999, 8192, 0);
	expect("no table", run("no table", 1, kReport), 1, "VERDICT: unknown, no IP discovery table");
	expect("no table", 0, 0, RESTORED);
	card(0x7480, 8192, AT(8192));
	put16(sTable + 10, 0xffff);
	expect("bad size", run("bad size", 1, kReport), 1, "binary size field out of range");
	expect("bad size", 0, 0, RESTORED);
	for (int i = 0; i < 2; i++) {
		sRegs[0xde3] = i - 1;
		expect("no memory", run("no memory", 1, kReport), 1, "VERDICT: unknown");
		if (count("saved MM_INDEX") != 0)
			expect("no memory", 0, 0, "no MM_INDEX write");
	}
	sGpus[0].u.h0.base_registers[5] = 0;
	expect("no BAR5", run("no BAR5", 1, kReport), 1, "VERDICT: unknown");

	/* known by PCI ID; no register may be touched */
	card(0x15d8, 0, 0);
	expect("raven", run("raven", 1, kReport), 0, "DCN 1.0.0, or 1.0.1");
	expect("raven", 0, 0, "VERDICT: needs a new port");
	card(0x687f, 0, 0);
	expect("vega", run("vega", 1, kReport), 0, "DCE 12, not DCN");

	/* an APU and a card, and another maker's in between */
	reset();
	card(0x15bf, 4096, AT(4096));
	sGpus[1] = sGpus[2] = sGpus[0];
	sGpus[1].vendor_id = 0x10de;
	sGpus[2].device_id = 0x7480;
	sNumGpus = 3;
	expect("two", run("two", 1, kReport), 0, "AMD GPU 2: 1002:7480 at 3:0:0\n");
	expect("two", 0, 0, "PCI ID 1002:15bf");
	expect("two -g 2", run("two -g 2", 3, (const char*[]){ "-r", "-g", "2" }), 0, "PCI ID 1002:7480");
	expect("two -g 3", run("two -g 3", 3, (const char*[]){ "-r", "-g", "3" }), 1, "fewer AMD GPUs");

	unlink(sOutPath);
	unlink(sBinPath);
	printf("%s\n", sFailed != 0 ? "FAILED" : "all ipdisc tests passed");
	return sFailed != 0;
}
