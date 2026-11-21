/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Register access for the backend (plan P1c 4.2, 8.4): bounds check against
 * BAR5 (no silent wrap), the stage write gate, and the write trace that is
 * also the "DC as oracle" record (plan 1.5). Every register write in the
 * add-on (DC, dmub_srv, psp.c) goes through host_wr32. A refused write never
 * reaches the hardware; it returns as if done and is counted.
 */
#include "host.h"

#include <stdlib.h>
#include <string.h>

/* MP1_SMN_C2PMSG_67/83/91 (MP1 seg0 0x16000, mp_13_0_5_offset.h; dcn314_smu.c:38,119-164) */
#define C2PMSG_67	(0x58a0c / 4)	/* message id */
#define C2PMSG_83	(0x58a4c / 4)	/* parameter */
#define C2PMSG_91	(0x58a6c / 4)	/* response (cleared by the driver first) */
/* P1b's write set (driver/p1b writable()): DMCUB block, DMUIF reset, PSP mailbox */
#define DMCUB_FIRST	(0x0d938 / 4)	/* DMCUB_REGION0_OFFSET */
#define DMCUB_LAST	(0x0db00 / 4)	/* DMCUB_CNTL2 */
#define MMHUBBUB_SOFT_RESET	(0x0e008 / 4)
#define MP0_C2PMSG(n)	((0x58200 + ((n) - 64) * 4) / 4)

/*
 * SMU messages dc_create may send (dcn314_clk_mgr_construct ->
 * dcn314_smu_get_smu_version, dcn314_get_dpm_table_from_smu;
 * dcn314_smu.c:64-86): read-only for the PMFW except that 0x10 makes it
 * write the DPM clock table into our carve-out (address from 0x0e/0x0f).
 */
static const uint32 kSmuAllowed[] = {
	0x02,	/* GetSmuVersion */
	0x0e,	/* SetVbiosDramAddrHigh */
	0x0f,	/* SetVbiosDramAddrLow */
	0x10,	/* TransferTableSmu2Dram */
};

/* Non-SMU writes dc_create makes (DCN seg2 0x34C0, dcn_3_1_4_offset.h), byte offsets */
static const uint32 kCreateAllowed[] = {
	0x0e118,	/* AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e130,	/* AZF0ENDPOINT1_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e148,	/* AZF0ENDPOINT2_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e160,	/* AZF0ENDPOINT3_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x0e178,	/* AZF0ENDPOINT4_AZALIA_F0_CODEC_ENDPOINT_INDEX (dce_aud_endpoint_valid, dce_audio.c) */
	0x176d0,	/* DC_GPIO_HPD_MASK (HPD GPIO open during link construction) */
	0x14f60,	/* HPD0_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
	0x14f80,	/* HPD1_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
	0x14fa0,	/* HPD2_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
	0x14fe0,	/* HPD4_DC_HPD_TOGGLE_FILT_CNTL (program_hpd_filter, link_factory.c) */
};

#define TRACE_ENTRIES	32768	/* 768 KiB, allocated at the first gated stage */
struct trace_entry {
	uint32 seq, dword, value;
	uint8 refused;
	const char* who;
};
static struct trace_entry* sTrace;
static uint32 sSeq;
static spinlock sTraceLock = B_SPINLOCK_INITIALIZER;
static uint32 sSmuParam;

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
smu_allowed(uint32 msg)
{
	for (size_t i = 0; i < sizeof(kSmuAllowed) / sizeof(kSmuAllowed[0]); i++)
		if (kSmuAllowed[i] == msg)
			return true;
	return false;
}

static bool
allowed(struct host* h, uint32 dword, uint32 v)
{
	switch (h->gate) {
		case GATE_DMUB:
			return (dword >= DMCUB_FIRST && dword <= DMCUB_LAST)
				|| dword == MMHUBBUB_SOFT_RESET || dword == MP0_C2PMSG(64)
				|| dword == MP0_C2PMSG(67) || dword == MP0_C2PMSG(69)
				|| dword == MP0_C2PMSG(70) || dword == MP0_C2PMSG(71);
		case GATE_SMU:
			if (dword == C2PMSG_67)
				return smu_allowed(v);
			for (size_t i = 0; i < sizeof(kCreateAllowed) / sizeof(kCreateAllowed[0]); i++)
				if (dword == kCreateAllowed[i] / 4)
					return true;
			return dword == C2PMSG_83 || dword == C2PMSG_91;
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
	bool ok = allowed(h, dword, v);
	if (sTrace == NULL && h->gate != GATE_CLOSED)
		sTrace = calloc(TRACE_ENTRIES, sizeof(*sTrace));
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sTraceLock);
	if (sTrace != NULL) {
		struct trace_entry* e = &sTrace[sSeq % TRACE_ENTRIES];
		e->seq = sSeq;
		e->dword = dword;
		e->value = v;
		e->refused = !ok;
		e->who = who;
	}
	sSeq++;
	release_spinlock(&sTraceLock);
	restore_interrupts(cs);
	if (dword == C2PMSG_83)
		sSmuParam = v;
	if (dword == C2PMSG_67 && h->gate == GATE_SMU)
		report("smu: message 0x%02x param 0x%08x from %s: %s\n", v, sSmuParam,
			who != NULL ? who : "?", ok ? "sent" : "REFUSED (not on the allowlist)");
	if (!ok) {
		if (h->writes_dropped++ < 32)
			report("reg: gate %d refused %s: [0x%05x] <- 0x%08x\n", h->gate,
				who != NULL ? who : "?", dword * 4, v);
		return;
	}
	h->writes_done++;
	h->mmio[dword] = v;
}

uint32
trace_seq(void)
{
	return sSeq;
}

/*
 * The writes since `since`: totals; with list, every entry (the P1c.1a
 * parity list vs P1b); always the refused writes grouped by register.
 */
void
trace_report(uint32 since, bool list)
{
	uint32 end = sSeq, n = end - since, done = 0, refused = 0;
	if (sTrace == NULL) {
		report("trace: no gated writes recorded\n");
		return;
	}
	if (n > TRACE_ENTRIES) {
		report("trace: %u writes, only the last %u kept\n", n, TRACE_ENTRIES);
		since = end - TRACE_ENTRIES;
	}
	for (uint32 s = since; s != end; s++) {
		const struct trace_entry* e = &sTrace[s % TRACE_ENTRIES];
		if (e->refused)
			refused++;
		else
			done++;
		if (list)
			report("trace %5u %s [0x%05x] <- 0x%08x %s\n", e->seq,
				e->refused ? "REFUSED" : "written", e->dword * 4, e->value,
				e->who != NULL ? e->who : "?");
	}
	report("trace: %u register writes attempted, %u written, %u refused\n", done + refused,
		done, refused);
	/* refused writes grouped by register: count, last value, first caller */
	enum { MAX_REGS = 256 };
	static struct { uint32 dword, count, last; const char* who; } regs[MAX_REGS];
	uint32 nregs = 0, more = 0;
	for (uint32 s = since; s != end; s++) {
		const struct trace_entry* e = &sTrace[s % TRACE_ENTRIES];
		if (!e->refused)
			continue;
		uint32 i = 0;
		while (i < nregs && regs[i].dword != e->dword)
			i++;
		if (i == nregs) {
			if (nregs == MAX_REGS) {
				more++;
				continue;
			}
			regs[nregs].dword = e->dword;
			regs[nregs].count = 0;
			regs[nregs].who = e->who;
			nregs++;
		}
		regs[i].count++;
		regs[i].last = e->value;
	}
	for (uint32 i = 0; i < nregs; i++)
		report("refused [0x%05x] x%u last 0x%08x first by %s\n", regs[i].dword * 4,
			regs[i].count, regs[i].last, regs[i].who != NULL ? regs[i].who : "?");
	if (more)
		report("refused: %u more writes to registers beyond the first %d\n", more,
			(int)MAX_REGS);
}
