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

#include <stdio.h>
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

/*
 * P1c.2b deny list: the lit path (GOP pipe 0 -> OTG0 -> DIG1 -> PHY B, HDMI
 * link 1, HPD1). A write here under GATE_OPEN is refused and reported: it is
 * an assertion (P1c.2a saw none). Byte offsets, inclusive, from
 * dcn_3_1_4_offset.h (seg1 0xc0, seg2 0x34c0).
 */
static const struct { uint32 first, last; const char* what; } kDeny[] = {
	{ 0x00500, 0x0050c, "DCCG OTG0_PIXEL_RATE_CNTL, DP_DTO0_PHASE/MODULO, OTG0_PHYPLL_PIXEL_RATE_CNTL" },
	{ 0x0d44c, 0x0d44c, "DCCG PHYBSYMCLK_CLOCK_CNTL" },
	{ 0x0ea94, 0x0eaf0, "HUBP0 (DCSURF config .. DCHUBP_CNTL .. MEASURE_WIN)" },
	{ 0x0eb1c, 0x0eca0, "HUBPREQ0 (surface pitch/address, FLIP_CONTROL, EARLIEST_INUSE)" },
	{ 0x13e28, 0x13e44, "ODM0 (OPTC0 input/data source)" },
	{ 0x13fa8, 0x14184, "OTG0 (H/V total/blank/sync, OTG_CONTROL, OTG_MASTER_EN, update lock)" },
	{ 0x14f14, 0x14f14, "DIO_LINKB_CNTL" },
	{ 0x14f70, 0x14f80, "HPD1_DC_HPD_*" },
	{ 0x1592c, 0x1592c, "DIG1_DIG_FE_CNTL" },
	{ 0x159c4, 0x159c8, "DIG1_DIG_BE_CNTL, DIG1_DIG_BE_EN_CNTL" },
	{ 0x15a98, 0x15a98, "DIG1_FORCE_DIG_DISABLE" },
	{ 0x174bc, 0x174c0, "UNIPHYB_LINK_CNTL, UNIPHYB_CHANNEL_XBAR_CNTL" },
	{ 0x17b00, 0x17be4, "DCIO_UNIPHY1 (PHY B transmitter macro)" },
};
static uint32 sDenyHits;

/*
 * P1d plan 6.1 classes, used to label the GATE_PLAN record (P1d.1) and,
 * once that record is reviewed, the P1d.2 commit gate. Byte offsets,
 * inclusive (dcn_3_1_4_offset.h; DENTIST is seg1 0xc0 + 0x64).
 */
typedef struct { uint32 first, last; const char* what; } range;
static const range kHardDeny[] = {	/* may not change in any seamless stage */
	{ 0x13fa8, 0x13fbc, "OTG0 H timing, V_TOTAL" },
	{ 0x13fd8, 0x13ffc, "OTG0 V blank/sync, triggers, flow" },
	{ 0x14004, 0x14004, "OTG0_OTG_CONTROL" },
	{ 0x14010, 0x14010, "OTG0 interlace" },
	{ 0x1403c, 0x14040, "OTG0 count control" },
	{ 0x14070, 0x14070, "OTG0 0x14070 (plan: MASTER_EN)" },
	{ 0x00500, 0x0050c, "DCCG OTG0 pixel rate / DTO / PHYPLL rate" },
	{ 0x0d44c, 0x0d44c, "DCCG PHYBSYMCLK_CLOCK_CNTL" },
	{ 0x15a98, 0x15a98, "DIG1_FORCE_DIG_DISABLE" },
	{ 0x14f14, 0x14f14, "DIO_LINKB_CNTL" },
	{ 0x14f70, 0x14f80, "HPD1" },
	{ 0x174bc, 0x174c0, "UNIPHYB_LINK_CNTL/XBAR" },
	{ 0x17b00, 0x17be4, "DCIO_UNIPHY1" },
};
static const range kSameOnly[] = {	/* may be written with the value already there */
	{ 0x13fc0, 0x13fcc, "OTG0 V_TOTAL_MIN/MAX/MID/CONTROL" },
	{ 0x1592c, 0x1592c, "DIG1_DIG_FE_CNTL" },
	{ 0x159c4, 0x159c8, "DIG1_DIG_BE_CNTL/BE_EN_CNTL" },
};
static const range kTrigger[] = {	/* a write acts even with the same value: human review */
	{ 0x00490, 0x00490, "DENTIST_DISPCLK_CNTL (DIO FIFO resync)" },
	{ 0x14128, 0x14128, "OTG0_OTG_MASTER_UPDATE_LOCK" },
	{ 0x14068, 0x1406c, "OTG0_OTG_UPDATE_LOCK/DOUBLE_BUFFER_CONTROL" },
	{ 0x0eb6c, 0x0eb70, "HUBPREQ0_DCSURF_FLIP_CONTROL/2" },
};

static const char*
in_ranges(const range* r, size_t n, uint32 dword)
{
	for (size_t i = 0; i < n; i++)
		if (dword >= r[i].first / 4 && dword <= r[i].last / 4)
			return r[i].what;
	return NULL;
}
#define CLASS(t, d)	in_ranges(t, sizeof(t) / sizeof(t[0]), d)

/*
 * P1c.3 GATE_DDC: what dc_link_detect writes on an HDMI link, or on a link
 * with HPD low, when read: dce_i2c_hw (DC_I2C_*) and the DDC pad setup of
 * hw_ddc set_config (DC_GPIO_DDCn_*, PHY_AUX_CNTL AUX_PAD_RXSEL,
 * DC_GPIO_AUX_CTRL_5 DDC_PAD_I2CMODE), plus DIO_MEM_PWR_CTRL's I2C bit
 * (allowed()). HPD sense is a read (dal_hw_hpd_get_value), so HPD1 stays
 * denied. Everything else is refused.
 * Byte offsets, inclusive, seg2 0x34c0.
 */
static const struct { uint32 first, last; } kDdcAllowed[] = {
	{ 0x14d60, 0x14ddc },	/* DC_I2C_CONTROL .. DC_I2C_READ_REQUEST_INTERRUPT */
	{ 0x17640, 0x176ac },	/* DC_GPIO_DDC1_MASK .. DC_GPIO_DDCVGA_Y */
	{ 0x176fc, 0x176fc },	/* PHY_AUX_CNTL */
	{ 0x17774, 0x17774 },	/* DC_GPIO_AUX_CTRL_5 */
};

static const char*
denied(uint32 dword)
{
	for (size_t i = 0; i < sizeof(kDeny) / sizeof(kDeny[0]); i++)
		if (dword >= kDeny[i].first / 4 && dword <= kDeny[i].last / 4)
			return kDeny[i].what;
	return NULL;
}

uint32
trace_deny_hits(void)
{
	return sDenyHits;
}

/*
 * Indexed data ports whose read is a codec access (AZF0ENDPOINTn and
 * AZF0INPUTENDPOINTn _ENDPOINT_DATA, n = 0..7): no pre-read for the trace.
 */
static bool
read_sensitive(uint32 dword)
{
	uint32 b = dword * 4;
	return (b >= 0x0e11c && b <= 0x0e1c4 && (b - 0x0e11c) % 0x18 == 0)
		|| (b >= 0x0e3ec && b <= 0x0e45c && (b - 0x0e3ec) % 0x10 == 0);
}

#define TRACE_ENTRIES	65536	/* 1.5 MiB, allocated at the first gated stage */
struct trace_entry {
	uint32 seq, dword, value, old;	/* old: the register read just before the write */
	uint8 refused, gate, noread;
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
		case GATE_DRY:
			/* create's 10 audio/HPD registers only; the SMU mailbox stays closed so
			 * C2PMSG_91 keeps its "done" value (no 2 s waits, no busy mailbox left
			 * for the next boot's GOP) */
			for (size_t i = 0; i < sizeof(kCreateAllowed) / sizeof(kCreateAllowed[0]); i++)
				if (dword == kCreateAllowed[i] / 4)
					return true;
			return false;
		case GATE_DDC:
			for (size_t i = 0; i < sizeof(kDdcAllowed) / sizeof(kDdcAllowed[0]); i++)
				if (dword >= kDdcAllowed[i].first / 4 && dword <= kDdcAllowed[i].last / 4)
					return true;
			/*
			 * DIO_MEM_PWR_CTRL (0x1ede, seg2): dce_i2c_hw setup_engine clears
			 * I2C_LIGHT_SLEEP_FORCE (bit 0; dcn31_init_hw set it) and
			 * release_engine sets it again. Only that bit may change; the
			 * other DIO memory power fields must stay 0 (their value after
			 * hwinit, P1c.3 first run: old 0x00000001).
			 */
			if (dword == 0x14e78 / 4)
				return (v & ~1u) == 0;
			if (denied(dword) != NULL) {
				sDenyHits++;
				report("DENY LIST HIT: [0x%05x] <- 0x%08x (%s); refused\n", dword * 4, v,
					denied(dword));
			}
			return false;	/* host_wr32 reports the refusal */
		case GATE_PLAN:
			return false;	/* P1d.1: every write dropped and recorded (host_wr32) */
		case GATE_OPEN:
		{
			const char* what = denied(dword);
			if (what == NULL)
				return true;
			sDenyHits++;
			report("DENY LIST HIT: [0x%05x] <- 0x%08x (%s); refused\n", dword * 4, v, what);
			return false;
		}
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
	bool noread = read_sensitive(dword);
	uint32 old = noread ? 0 : h->mmio[dword];
	cpu_status cs = disable_interrupts();
	acquire_spinlock(&sTraceLock);
	if (sTrace != NULL) {
		struct trace_entry* e = &sTrace[sSeq % TRACE_ENTRIES];
		e->seq = sSeq;
		e->dword = dword;
		e->value = v;
		e->old = old;
		e->refused = !ok;
		e->gate = h->gate;
		e->noread = noread;
		e->who = who;
	}
	sSeq++;
	release_spinlock(&sTraceLock);
	restore_interrupts(cs);
	if (dword == C2PMSG_83)
		sSmuParam = v;
	if (dword == C2PMSG_67 && h->gate != GATE_DMUB)
		report("smu: message 0x%02x param 0x%08x from %s: %s\n", v, sSmuParam,
			who != NULL ? who : "?", ok ? "sent" : "REFUSED (not on the allowlist / dry)");
	if (!ok) {
		if (h->writes_dropped++ < 32 && h->gate != GATE_OPEN)	/* GATE_OPEN reports its own */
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
	/* refused writes grouped by register: count, old (first), last value, first caller */
	enum { MAX_REGS = 1024 };
	static struct { uint32 dword, count, old, last, changed; bool noread; const char* who; }
		regs[MAX_REGS];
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
			regs[nregs].count = regs[nregs].changed = 0;
			regs[nregs].old = e->old;
			regs[nregs].noread = e->noread;
			regs[nregs].who = e->who;
			nregs++;
		}
		regs[i].count++;
		regs[i].last = e->value;
		regs[i].changed += e->noread || e->value != e->old;
	}
	/*
	 * One line per register: CHANGE if any write differed from the value
	 * read just before it (a dropped write leaves the register as it was, so
	 * under GATE_PLAN "old" is the live value), else same; and the P1d class.
	 */
	uint32 hard = 0, hardSame = 0, sameBad = 0, trig = 0;
	for (uint32 i = 0; i < nregs; i++) {
		const char* h = CLASS(kHardDeny, regs[i].dword);
		const char* o = CLASS(kSameOnly, regs[i].dword);
		const char* t = CLASS(kTrigger, regs[i].dword);
		if (h != NULL)
			*(regs[i].changed ? &hard : &hardSame) += 1;
		sameBad += o != NULL && regs[i].changed;
		trig += t != NULL;
		char old[11] = "-";
		if (!regs[i].noread)
			snprintf(old, sizeof(old), "0x%08x", regs[i].old);
		report("refused [0x%05x] x%u old %s last 0x%08x %s%s%s first by %s\n",
			regs[i].dword * 4, regs[i].count, old, regs[i].last,
			regs[i].changed ? "CHANGE" : "same", h != NULL ? " [HARD-DENY]"
				: o != NULL ? " [same-value-only]" : t != NULL ? " [trigger]" : "",
			regs[i].changed && o != NULL ? " VIOLATION" : "",
			regs[i].who != NULL ? regs[i].who : "?");
	}
	if (nregs != 0)
		report("refused: %u registers; hard-deny: %u would change, %u same-value;"
			" same-value-only violations %u; trigger registers written %u\n", nregs, hard,
			hardSame, sameBad, trig);
	if (more)
		report("refused: %u more writes to registers beyond the first %d\n", more,
			(int)MAX_REGS);
}

/*
 * /dev/misc/radeon_dcn_trace: every kept write, one fixed-width line each
 * (so pos maps to an entry): seq, gate, W(ritten)/R(efused), byte offset,
 * new value, old value (read just before; "-" for a read-sensitive port), caller.
 */
#define TRACE_LINE	96
size_t
trace_read(off_t pos, void* buf, size_t len)
{
	uint32 end = sSeq, first = end > TRACE_ENTRIES ? end - TRACE_ENTRIES : 0;
	size_t done = 0;
	if (sTrace == NULL || pos < 0)
		return 0;
	for (uint64 i = first + pos / TRACE_LINE; i < end && done < len; i++) {
		struct trace_entry e = sTrace[i % TRACE_ENTRIES];
		char line[TRACE_LINE + 1];
		char old[11] = "-";
		if (!e.noread)
			snprintf(old, sizeof(old), "0x%08x", e.old);
		int n = snprintf(line, sizeof(line), "%7u g%u %c 0x%05x new 0x%08x old %-10s %s",
			e.seq, e.gate, e.refused ? 'R' : 'W', e.dword * 4, e.value, old,
			e.who != NULL ? e.who : "?");
		if (n < 0 || n > TRACE_LINE - 1)
			n = TRACE_LINE - 1;
		memset(line + n, ' ', TRACE_LINE - 1 - n);
		line[TRACE_LINE - 1] = '\n';
		size_t off = done == 0 ? pos % TRACE_LINE : 0;
		size_t m = TRACE_LINE - off < len - done ? TRACE_LINE - off : len - done;
		if (user_memcpy((uint8*)buf + done, line + off, m) != B_OK)
			return done;
		done += m;
	}
	return done;
}
