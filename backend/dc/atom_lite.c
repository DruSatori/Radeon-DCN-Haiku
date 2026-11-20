/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * atom-lite (plan P1c section 6). DC on DCN 3.1.4 runs its VBIOS command
 * tables through DMUB (dcn314_resource.c debug.dmub_command_table = true),
 * so of the AtomBIOS interpreter it only needs the command-table header
 * parse (frev/crev at table init, dc/bios/command_table2.c). The
 * interpreter itself is replaced by a counting refusal: P1c.3's gate is
 * atom_lite_exec_count() == 0, else vendor amdgpu/atom.c (MIT, 1,739 lines).
 * The ROM layout (ATOM_ROM_TABLE_PTR, ATOM_ROM_CMD_PTR, ...) is from the
 * vendored, MIT-licensed amdgpu/atom.h; the logic here is ours.
 */
#include <hdcn_linux.h>
#include "atom.h"
#include "atom_lite.h"

static uint32_t sExecCount;

static bool rd16(const struct atom_context *c, uint32_t off, uint16_t *v)
{
	if (off + 2 > c->bios_size)
		return false;
	*v = get_unaligned_le16((const uint8_t *)c->bios + off);
	return true;
}

struct atom_context *atom_lite_create(const void *bios, uint32_t size)
{
	const uint8_t *b = bios;
	uint16_t base, cmd, data;
	struct atom_context *ctx;

	if (bios == NULL)
		return NULL;
	ctx = kzalloc_obj(*ctx);
	if (ctx == NULL)
		return NULL;
	ctx->bios = (void *)bios;
	ctx->bios_size = size;
	if (size < ATOM_ROM_TABLE_PTR + 2 || get_unaligned_le16(b) != ATOM_BIOS_MAGIC
		|| !rd16(ctx, ATOM_ROM_TABLE_PTR, &base)
		|| base + ATOM_ROM_MAGIC_PTR + 4 > size
		|| memcmp(b + base + ATOM_ROM_MAGIC_PTR, ATOM_ROM_MAGIC, 4) != 0
		|| !rd16(ctx, base + ATOM_ROM_CMD_PTR, &cmd)
		|| !rd16(ctx, base + ATOM_ROM_DATA_PTR, &data)
		|| cmd == 0 || cmd + 4 > size) {
		hdcn_log(HDCN_ERR, "atom-lite: not an ATOM ROM (size 0x%x)\n", size);
		kfree(ctx);
		return NULL;
	}
	ctx->cmd_table = cmd;
	ctx->data_table = data;
	return ctx;
}

void atom_lite_destroy(struct atom_context *ctx)
{
	kfree(ctx);
}

/* frev/crev of command table `index` (the master command table's entry) */
bool amdgpu_atom_parse_cmd_header(struct atom_context *ctx, int index, uint8_t *frev,
	uint8_t *crev)
{
	uint16_t table;

	if (ctx == NULL || index < 0
		|| !rd16(ctx, ctx->cmd_table + 4 + 2 * (uint32_t)index, &table)
		|| table == 0 || table + 4 > ctx->bios_size)
		return false;
	if (frev)
		*frev = ((const uint8_t *)ctx->bios)[table + 2];
	if (crev)
		*crev = ((const uint8_t *)ctx->bios)[table + 3];
	return true;
}

int amdgpu_atom_execute_table(struct atom_context *ctx, int index, uint32_t *params,
	int params_size)
{
	sExecCount++;
	hdcn_warn(__FILE__, __LINE__, "amdgpu_atom_execute_table: no AtomBIOS interpreter");
	hdcn_log(HDCN_ERR, "atom-lite: refused command table %d (params %d bytes)\n", index,
		params_size);
	return -EINVAL;
}

uint32_t atom_lite_exec_count(void)
{
	return sExecCount;
}
