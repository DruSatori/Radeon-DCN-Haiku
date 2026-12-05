/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * gpu3d_test: the userland side of docs/3D-KERNEL-INTERFACE.md step 2 on the box. Opens the first
 * /dev/gpu/radeon_dcn_* node (or the one named last on the command line).
 *   info          GET_INFO: the fields and the 128 bytes
 *   cycles <n>    n x (open, CLIENT_INIT, close); every id nonzero and new
 *   neg           the error contract: unknown ioctl, a graphics-node op, ops before CLIENT_INIT,
 *                 bad lengths, flags, reserved, versions, CLIENT_INIT twice, two clients in one team
 *   hold <s>      one client open and initialised for s seconds (run beside another instance)
 * Exit status 0: every check passed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

int
main(int argc, char** argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s info|cycles <n>|neg|hold <s> [node]\n", argv[0]);
		return 2;
	}
	bool num = strcmp(argv[1], "cycles") == 0 || strcmp(argv[1], "hold") == 0;
	if ((num && argc < 3) || !find_node(argc > 2 + num ? argv[2 + num] : NULL))
		return 2;
	if (strcmp(argv[1], "info") == 0)
		return cmd_info();
	if (strcmp(argv[1], "cycles") == 0)
		return cmd_cycles(atol(argv[2]));
	if (strcmp(argv[1], "neg") == 0)
		return cmd_neg();
	if (strcmp(argv[1], "hold") == 0)
		return cmd_hold(atol(argv[2]));
	fprintf(stderr, "unknown command %s\n", argv[1]);
	return 2;
}
