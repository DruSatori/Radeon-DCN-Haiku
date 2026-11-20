/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Register access for the backend (plan P1c 4.2, 8.4): bounds check against
 * BAR5 (no silent wrap), the stage write gate, and the write trace that is
 * also the "DC as oracle" record (plan 1.5). Every DC register write goes
 * through host_wr32; nothing else in the add-on writes BAR5.
 */
#include "host.h"

#include <string.h>

/* MP1_SMN_C2PMSG_67/83/91 (MP1 seg0 0x16000, mp_13_0_5_offset.h; dcn314_smu.c) */
#define C2PMSG_67	(0x58a0c / 4)
#define C2PMSG_83	(0x58a4c / 4)
#define C2PMSG_91	(0x58a6c / 4)

/* shortcut: 4096-entry ring (64 KiB), not the plan's 1 MiB; grow for P1c.2a traces */
#define TRACE_ENTRIES	4096
struct trace_entry {
	uint32 seq, dword, value;
	uint8 dropped;
	const char* who;
};
static struct trace_entry sTrace[TRACE_ENTRIES];
static uint32 sSeq;
static spinlock sTraceLock = B_SPINLOCK_INITIALIZER;

static bool
in_bar(struct host* h, uint32 dword, const char* who)
{
	if ((uint64)dword * 4 + 4 <= h->mmio_size)
		return true;
	if (h->oob++ < 16)
		report("reg: %s dword 0x%x (byte 0x%llx) is outside BAR5 (0x%x); refused\n",
			who != NULL ? who : "read", dword, (unsigned long long)dword * 4,
			h->mmio_size);
	return false;
}

uint32
host_rd32(void* hp, uint32 dword)
{
	struct host* h = hp;
	if (h->mmio == NULL || !in_bar(h, dword, NULL))
		return 0xffffffff;
	return h->mmio[dword];
}

static bool
allowed(struct host* h, uint32 dword)
{
	switch (h->gate) {
		case GATE_SMU:
			return dword == C2PMSG_67 || dword == C2PMSG_83 || dword == C2PMSG_91;
		case GATE_OPEN:
			return true;
		default:
			return false;
	}
}

void
host_wr32(void* hp, uint32 dword, uint32 v, const char* who)
{
	struct host* h = hp;
	if (h->mmio == NULL || !in_bar(h, dword, who))
		return;
	bool ok = allowed(h, dword);
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sTraceLock);
	struct trace_entry* e = &sTrace[sSeq % TRACE_ENTRIES];
	e->seq = sSeq++;
	e->dword = dword;
	e->value = v;
	e->dropped = !ok;
	e->who = who;
	release_spinlock(&sTraceLock);
	restore_interrupts(cs);
	if (!ok) {
		/* dropped writes return as if done (P1c.2a dry run semantics) */
		if (h->writes_dropped++ < 64)
			report("reg: gate %d dropped %s: [0x%05x] <- 0x%08x\n", h->gate,
				who != NULL ? who : "?", dword * 4, v);
		return;
	}
	h->writes_done++;
	h->mmio[dword] = v;
}
