/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * rdcn_modeset (docs/AMDGPU-P2B-PLAN.md 2.3): one machine for both heads.
 *   1 UP, not DEGRADED (decision 15) or DEAD, head not stuck; real modesets
 *     only for the allowed heads (head 0: the native geometry only unless
 *     RDCN_REAL_HEAD0_ANY) and no dry plan ran this boot; one caller at a time
 *   2 sanity and a surface (2.2)         3 validate (DC + DML, no write)
 *   4 the head runs the mode already: done (unless FORCE)
 *   5 fill the slot (VRAM only)          6 commit (new stream; m NULL: stream-off;
 *     head 0: RDCN_STEP_FRONTEND when m is the timing DC has committed)
 *   7 verify                             8 publish (head 0)
 *   9 on a commit or verify failure, revert once: head 0 a full modeset to
 *     its previous (published) mode only when the commit succeeded and verify
 *     failed (P2b.7 B8), else (and for a request of the previous mode) verify
 *     only (P2b.9: the previous mode, not native, is what app_server shows);
 *     head 0 is stuck after either; head 1 stream-off; if that fails too head 0
 *     is DEAD (sticky) and head 1 stuck; head 1 is stuck too when a step saw
 *     the lit head disturbed (lit_changed). Returns the original error.
 * A dry run (RDCN_MS_DRY) stops after 6, logs a read-only verify of the
 * unchanged hardware and marks the boot planned.
 * P2c (docs/AMDGPU-P2C-PLAN.md 2.4): the cursor step quiesces the head's cursor
 * before its commit (dry too) and re-arms head 0's after each publish (also the
 * revert's); its result never changes the modeset's.
 * P3.1a (docs/AMDGPU-P3-PLAN.md 2.1): rdcn_ms_dpms drives run() with MS_DPMS:
 * head 0 may go off (stream-off, no publish, its revert a verify of the lit
 * mode), and a failed head-0 ON skips the revert for the native retry.
 * The wide desktop (rdcn_ms_set, DCN_MODE_WIDE) is two run() calls, each head
 * at its own timing; head 0's may change only the surface (FRONTEND), so the no-op and the
 * revert compare the surface too.
 */
#include "modeset.h"
#include "rdcn_edid.h"

#include <string.h>

/* run()'s internal flags: a DPMS step (rdcn_ms_dpms); fail_at dpms-* injected into its commit */
enum { MS_DPMS = 1 << 8, MS_FAIL = 1 << 9 };

static bool
same_timing(const dcn_mode* a, const dcn_mode* b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

static bool
same_size(const dcn_mode* a, const dcn_mode* b)
{
	return a->hdisplay == b->hdisplay && a->vdisplay == b->vdisplay;
}

static bool
sane(const dcn_mode* m)
{
	return m->clock_khz >= 25000 && m->clock_khz <= 165000 && !(m->flags & DCN_MODE_INTERLACE)
		&& m->hdisplay != 0 && m->hdisplay <= m->hsync_start && m->hsync_start < m->hsync_end
		&& m->hsync_end <= m->htotal && m->vdisplay != 0 && m->vdisplay <= m->vsync_start
		&& m->vsync_start < m->vsync_end && m->vsync_end <= m->vtotal && m->htotal <= 16384
		&& m->vtotal <= 16384;
}

/* head's half of the wide surface for m */
static bool
wide_half(int head, const dcn_mode* m, dcn_surface* s)
{
	*s = (dcn_surface){ RDCN_SLOT + head * m->hdisplay * 4, (m->hdisplay * 8 + 255) & ~255u,
		m->hdisplay, m->vdisplay, DCN_FMT_XRGB8888 };
	/* shortcut: a linear surface starts at a multiple of 256 bytes, so only widths of a multiple of
	 * 64 (not 1680, 1440, 1366, 1360, 800, 720); a source x in dcn_surface if one of them is needed */
	return m->hdisplay % 64 == 0 && (uint64)s->pitch_bytes * m->vdisplay <= RDCN_SLOT_BYTES;
}

bool
rdcn_slot_pick(const struct rdcn_ms* ms, int head, const dcn_mode* m, dcn_surface* s)
{
	memset(s, 0, sizeof(*s));
	if (ms->wide) {
		bool ok = wide_half(head, m, s);
		if (head == 0)
			s->format = ms->gop.format;
		return ok;
	}
	if (head == 0) {	/* P2b.9 D1: every geometry on the GOP surface at the GOP pitch */
		*s = ms->gop;
		s->width = m->hdisplay;
		s->height = m->vdisplay;
		return m->hdisplay * 4 <= ms->gop.pitch_bytes && m->vdisplay <= ms->gop.height;
	}
	s->carve_offset = RDCN_SLOT;
	s->pitch_bytes = (m->hdisplay * 4 + 255) & ~255u;
	s->width = m->hdisplay;
	s->height = m->vdisplay;
	s->format = DCN_FMT_XRGB8888;
	return (uint64)s->pitch_bytes * s->height <= RDCN_SLOT_BYTES;
}

int
rdcn_gop_plan(const dcn_mode* m, const dcn_surface* gop, uint32 fbw, uint32 fbh, uint32 fbpitch,
	dcn_surface* out)
{
	*out = *gop;
	if (gop->carve_offset != 0 || (gop->format != DCN_FMT_ARGB8888
			&& gop->format != DCN_FMT_XRGB8888) || m->hdisplay == 0 || m->vdisplay == 0)
		return RDCN_GOP_FAIL;
	if (gop->pitch_bytes >= (uint32)m->hdisplay * 4)
		return RDCN_GOP_ADOPT;
	/* the loader's buffer, as Haiku's boot info and HUBP0 both describe it, inside the timing */
	if (fbw == 0 || fbh == 0 || fbw > m->hdisplay || fbh > m->vdisplay || fbpitch != gop->pitch_bytes
		|| fbpitch < fbw * 4)
		return RDCN_GOP_FAIL;
	*out = (dcn_surface){ 0, ((uint32)m->hdisplay * 4 + 255) & ~255u, m->hdisplay, m->vdisplay,
		DCN_FMT_ARGB8888 };
	return RDCN_GOP_REBUILD;
}

static void
cursor(struct rdcn_ms* ms, int head, uint32 how)
{
	if (ms->ops->cursor != NULL && ms->ops->cursor(ms->ctx, head, how) != B_OK
		&& how == RDCN_CUR_REARM)
		ms->ops->log("modeset: head %d cursor rearm failed: the cursor stays off; the modeset"
			" result is unchanged\n", head);
}

/* step 9: the original error stays the result. reread: verify only, no rebuild of the lit pipe,
 * unless only head 0's surface was to change (moved) and that verify fails: a front-end rebuild.
 * Head 0 is stuck for the boot after any revert (decision 4: no second try) */
static void
revert(struct rdcn_ms* ms, int head, bool reread, bool moved)
{
	const struct rdcn_ms_ops* o = ms->ops;
	struct rdcn_ms_head* h = &ms->head[head];
	const dcn_mode* m = head == 0 ? &h->mode : NULL;	/* F2: the mode app_server still shows */
	const dcn_surface* s = head == 0 ? &h->surf : NULL;
	bool ok = reread && o->verify(ms->ctx, head, m, s, RDCN_STEP_REVERT) == B_OK;
	if (!ok && (!reread || moved)) {
		reread = false;
		ok = o->commit(ms->ctx, head, m, s, RDCN_STEP_REVERT | (head == 0
			&& same_timing(m, &h->dc_mode) ? RDCN_STEP_FRONTEND : 0)) == B_OK;
		if (ok && m != NULL)
			h->dc_mode = *m;
		ok = ok && o->verify(ms->ctx, head, m, s, RDCN_STEP_REVERT) == B_OK;
	}
	if (ok && head == 0) {
		h->live = true;
		o->publish(ms->ctx, 0, m, s);
		cursor(ms, 0, RDCN_CUR_REARM);
	} else if (ok)
		h->live = false;
	else if (head == 0)
		ms->state = RDCN_MS_DEAD;
	ms->head[0].stuck |= head == 0;	/* gcc 13 -Warray-bounds misfires on h here */
	if (head == 1 && (!ok || ms->lit_changed))
		h->stuck = true;
	o->log("modeset: head %d revert (%s) %s\n", head, reread ? "verify only, no rebuild"
		: head == 0 ? "the previous mode" : "stream-off", ok ? "done" : head == 0
		? "FAILED: DEAD, no more DC calls; reboot" : "FAILED: head 1 stuck, no more head-1 calls");
	if (ok && h->stuck)
		o->log("modeset: head %d stuck: %s; no more head-%d calls\n", head, head == 0
			? "no second try this boot (decision 4)" : "the lit head was disturbed", head);
}

static status_t
run(struct rdcn_ms* ms, int head, const dcn_mode* m, uint32 flags)
{
	const struct rdcn_ms_ops* o = ms->ops;
	struct rdcn_ms_head* h = &ms->head[head];
	bool dry = (flags & RDCN_MS_DRY) != 0;
	dcn_surface s;
	status_t st;
	if (ms->state == RDCN_MS_DOWN)
		return B_NO_INIT;
	if (ms->state != RDCN_MS_UP || h->stuck)
		return B_NOT_ALLOWED;
	/* a dry commit leaves DC's state and the DMUB write pointer ahead of the hardware */
	if (!dry && (!(ms->real >> head & 1) || ms->planned))
		return B_NOT_ALLOWED;
	/* P3.1a: head 1's lit checks read head 0, so no head-1 call while head 0 sleeps; a sleeping
	 * head wakes by DPMS only */
	if (!dry && ((head == 1 && ms->head[0].asleep) || (h->asleep && !(flags & MS_DPMS))))
		return B_NOT_ALLOWED;
	/* P2b.7: a real head-0 call keeps the native geometry, so the GOP surface (no stream-off) */
	if (!dry && head == 0 && !(ms->real & RDCN_REAL_HEAD0_ANY)
		&& (m == NULL || !same_size(m, &ms->native)))
		return B_NOT_ALLOWED;
	if (m == NULL) {
		if (head == 0 && !(flags & MS_DPMS))
			return B_BAD_VALUE;	/* head 0 goes off through DPMS only */
		if (head == 0 && !dry && !(ms->real & RDCN_REAL_HEAD0_OFF))
			return B_NOT_ALLOWED;	/* the poweroff scope (P3.1b) */
		memset(&s, 0, sizeof(s));
		if (!h->live && !dry)
			return B_OK;
	} else {
		if (!sane(m) || !rdcn_slot_pick(ms, head, m, &s))
			return B_BAD_VALUE;
		if (o->validate(ms->ctx, head, m, &s) != B_OK)
			return B_BAD_VALUE;	/* hardware untouched */
		if (!dry && !(flags & RDCN_MS_FORCE) && h->live && same_timing(&h->mode, m)
			&& h->surf.carve_offset == s.carve_offset)
			return B_OK;
		/* wide: cleared once by set_wide, then the desktop's picture (a DPMS on, a relight) */
		if (!ms->wide && o->fill(ms->ctx, head, m, &s) != B_OK)
			return B_IO_ERROR;
	}
	uint32 f = (dry ? RDCN_STEP_DRY : 0)
		| (!dry && (ms->fail[head] == RDCN_FAIL_COMMIT || (flags & MS_FAIL)) ? RDCN_STEP_FAIL : 0)
		| (head == 0 && m != NULL && same_timing(m, &h->dc_mode) ? RDCN_STEP_FRONTEND : 0);
	cursor(ms, head, RDCN_CUR_QUIESCE);
	st = o->commit(ms->ctx, head, m, m != NULL ? &s : NULL, f);
	bool committed = st == B_OK;
	if (committed && m != NULL)
		h->dc_mode = *m;	/* DC's state, also after a dry commit */
	else if (committed)
		memset(&h->dc_mode, 0, sizeof(h->dc_mode));	/* DC holds no stream for the head */
	if (dry) {
		ms->planned = true;
		status_t v = o->verify(ms->ctx, head, m, m != NULL ? &s : NULL, RDCN_STEP_DRY);
		o->log("modeset: head %d dry commit %s; verify against the unchanged hardware %s\n",
			head, st == B_OK ? "ok" : "FAILED", v == B_OK ? "passes" : "fails");
		return st;
	}
	if (st == B_OK)
		st = o->verify(ms->ctx, head, m, m != NULL ? &s : NULL,
			ms->fail[head] == RDCN_FAIL_VERIFY ? RDCN_STEP_FAIL : 0);
	if (st != B_OK) {
		/* B8: after a failed commit DC's state is unknown; a request of the revert target (the
		 * previous mode) has no second try. P3.1a: head 0's OFF reverts by a verify of the lit
		 * mode; its failed ON is retried at native by rdcn_ms_dpms instead */
		bool moved = head == 0 && m != NULL && s.carve_offset != h->surf.carve_offset;
		if (!(flags & MS_DPMS) || m == NULL || head != 0)
			revert(ms, head, head == 0 && (m == NULL || !committed
				|| (same_timing(m, &h->mode) && !moved)), moved && same_timing(m, &h->mode));
		return st;
	}
	h->live = m != NULL;
	if (m != NULL) {
		h->mode = *m;
		h->surf = s;
		h->lost = false;	/* P3.2a: a mode run is one the sink takes */
	}
	if (head == 0 && m != NULL) {
		o->publish(ms->ctx, 0, m, &s);
		cursor(ms, 0, RDCN_CUR_REARM);
	}
	return B_OK;
}

status_t
rdcn_modeset(struct rdcn_ms* ms, int head, const dcn_mode* m, uint32 flags)
{
	if (head < 0 || head >= RDCN_HEADS)
		return B_BAD_INDEX;
	if (__atomic_exchange_n(&ms->busy, 1, __ATOMIC_ACQUIRE) != 0)
		return B_BUSY;
	/* wide: the heads change together (rdcn_ms_set) */
	status_t st = ms->wide && !(flags & RDCN_MS_DRY) ? B_NOT_ALLOWED : run(ms, head, m, flags);
	__atomic_store_n(&ms->busy, 0, __ATOMIC_RELEASE);
	return st;
}

/* head 1 is out of the wide desktop: nothing relights or wakes it */
static void
head1_forget(struct rdcn_ms* ms)
{
	ms->wide = false;
	ms->head[1].relight = ms->head[1].asleep = ms->head[1].lost = false;
}

static status_t
dpms(struct rdcn_ms* ms, int head, uint32 d, uint32 flags)
{
	struct rdcn_ms_head* h = &ms->head[head];
	if (d > DCN_DPMS_OFF)
		return B_BAD_VALUE;
	if (ms->state == RDCN_MS_DOWN)
		return B_NO_INIT;
	if (ms->state != RDCN_MS_UP || h->stuck)
		return B_NOT_ALLOWED;
	if (flags & RDCN_MS_DRY)	/* plan-dpms: OFF or ON of the remembered mode, nothing else */
		return d != DCN_DPMS_ON && d != DCN_DPMS_OFF ? B_BAD_VALUE : run(ms, head, d == DCN_DPMS_ON
			? &h->mode : NULL, RDCN_MS_DRY | RDCN_MS_FORCE | MS_DPMS);
	/* run()'s gates here, so a failed ON below is always a failed step */
	if (!(ms->real >> head & 1) || ms->planned || (head == 1 && ms->head[0].asleep))
		return B_NOT_ALLOWED;
	if (d != DCN_DPMS_ON) {
		/* standby = suspend = off: one state on a TMDS link (decision 3) */
		if (h->asleep || !h->live) {
			h->dpms = d;
			return B_OK;
		}
		/* P3.3c: a lit head 1 no longer refuses (19b lifted): DC's timing sync is off (faef180) */
		if (head == 0 && !(ms->real & RDCN_REAL_HEAD0_OFF))
			return B_NOT_ALLOWED;
		uint32 f = ms->fail_dpms == RDCN_FAIL_DPMS_OFF ? MS_FAIL : 0;
		if (f != 0)
			ms->fail_dpms = RDCN_FAIL_NONE;
		status_t st = run(ms, head, NULL, MS_DPMS | f);
		if (st == B_OK) {
			h->asleep = true;
			h->dpms = d;
		}
		return st;
	}
	if (!h->asleep || h->gone) {	/* on already (app_server's start, V Desktop.cpp:528), head 1
					 * dark, or (P3.2a) no sink: relit when it is back */
		h->dpms = DCN_DPMS_ON;
		return B_OK;
	}
	uint32 f = ms->fail_dpms == RDCN_FAIL_DPMS_ON ? MS_FAIL : 0;
	if (f != 0)
		ms->fail_dpms = RDCN_FAIL_NONE;
	dcn_mode m = h->mode;
	status_t st = run(ms, head, &m, RDCN_MS_FORCE | MS_DPMS | f);
	if (st == B_OK) {
		h->asleep = false;
		h->dpms = DCN_DPMS_ON;
		return B_OK;
	}
	if (head == 1) {	/* run()'s revert turned it off; decision 4 */
		h->stuck = true;
		h->asleep = false;
		ms->ops->log("dpms: head 1 ON failed (%s): head 1 stuck, no more head-1 calls\n",
			strerror(st));
		return st;
	}
	/* decision 4: one retry at native; the full path, not the front end of the failed timing */
	ms->ops->log("dpms: head 0 ON at %ux%u failed (%s): one retry at native %ux%u\n", m.hdisplay,
		m.vdisplay, strerror(st), ms->native.hdisplay, ms->native.vdisplay);
	memset(&h->dc_mode, 0, sizeof(h->dc_mode));
	if (ms->wide)	/* native on the GOP surface; head 1 is dark already */
		head1_forget(ms);
	m = ms->native;
	status_t r = run(ms, 0, &m, RDCN_MS_FORCE | MS_DPMS);
	if (r == B_OK) {
		h->asleep = false;
		h->dpms = DCN_DPMS_ON;
		h->stuck = true;
	} else {
		ms->state = RDCN_MS_DEAD;
		ms->head[1].stuck = true;
	}
	ms->ops->log("dpms: head 0 native retry %s\n", r == B_OK ? "done: head 0 at native, stuck"
		" (no second try this boot)" : "FAILED: DEAD, head 1 stuck, no more DC calls; reboot");
	return st;
}

/* wide: head 1's checks read head 0, so head 0 sleeps last and wakes first */
static status_t
dpms_wide(struct rdcn_ms* ms, uint32 d)
{
	const struct rdcn_ms_head* h0 = &ms->head[0];
	status_t st = B_OK, s1 = B_OK;
	if (d == DCN_DPMS_ON)
		st = dpms(ms, 0, d, 0);
	/* head 0 asleep: off already (a new word), or an ON without a sink (hotplug runs it) */
	if (st == B_OK && !h0->asleep)
		s1 = dpms(ms, 1, d, 0);
	if (d != DCN_DPMS_ON) {
		st = dpms(ms, 0, d, 0);
		if (st != B_OK && s1 == B_OK)	/* head 0 stays lit: head 1 beside it again */
			s1 = dpms(ms, 1, DCN_DPMS_ON, 0);
	}
	if (s1 != B_OK)
		ms->ops->log("dpms: wide: head 1 failed (%s); head 0's result stands\n", strerror(s1));
	return st;
}

status_t
rdcn_ms_dpms(struct rdcn_ms* ms, int head, uint32 d, uint32 flags)
{
	if (head < 0 || head >= RDCN_HEADS)
		return B_BAD_INDEX;
	if (__atomic_exchange_n(&ms->busy, 1, __ATOMIC_ACQUIRE) != 0)
		return B_BUSY;
	status_t st = !ms->wide || (flags & RDCN_MS_DRY) ? dpms(ms, head, d, flags)
		: head == 0 ? dpms_wide(ms, d) : B_NOT_ALLOWED;
	__atomic_store_n(&ms->busy, 0, __ATOMIC_RELEASE);
	return st;
}

status_t
rdcn_ms_list(struct rdcn_ms* ms, int head, dcn_mode* l, uint32* n, uint32 max)
{
	dcn_surface s;
	uint32 k = 0, j = ~0u;
	if (head < 0 || head >= RDCN_HEADS)
		return B_BAD_INDEX;
	if (__atomic_exchange_n(&ms->busy, 1, __ATOMIC_ACQUIRE) != 0)
		return B_BUSY;
	bool wide = ms->wide;
	ms->wide = false;	/* the head's own modes on its own surface */
	for (uint32 i = 0; i < *n; i++) {
		const dcn_mode* m = &l[i];
		bool nat = head == 0 && same_timing(m, &ms->native);
		/* run()'s gates for a real call of the head; native is lit already, never validated */
		if (!nat && !(ms->state == RDCN_MS_UP && !ms->head[head].stuck && (ms->real >> head & 1)
				&& !ms->planned && (head == 1 || (ms->real & RDCN_REAL_HEAD0_ANY)
					|| same_size(m, &ms->native))
				&& sane(m) && rdcn_slot_pick(ms, head, m, &s)
				&& ms->ops->validate(ms->ctx, head, m, &s) == B_OK))
			continue;
		if (nat)
			j = k;
		l[k++] = *m;
	}
	ms->wide = wide;
	__atomic_store_n(&ms->busy, 0, __ATOMIC_RELEASE);
	if (head == 1) {
		*n = k;
		return B_OK;
	}
	/* native first (app_server's fallbacks walk the list in order); inserted when the sink's
	 * list lacks it, the adopted mode is lit all the same */
	uint32 shift = j != ~0u ? j : k < max ? k : max - 1;
	memmove(l + 1, l, shift * sizeof(*l));
	l[0] = ms->native;
	*n = j != ~0u ? k : shift + 1;
	return B_OK;
}

const dcn_mode*
rdcn_wide_pair(const dcn_mode* l1, uint32 n1, const dcn_mode* m)
{
	const dcn_mode* p = NULL;
	for (uint32 i = 0; i < n1; i++) {
		const dcn_mode* e = &l1[i];
		if (same_timing(e, m))
			return e;
		if (p == NULL && same_size(e, m) && e->clock_khz == m->clock_khz && e->htotal == m->htotal
			&& e->vtotal == m->vtotal && ((e->flags ^ m->flags) & DCN_MODE_INTERLACE) == 0)
			p = e;
	}
	return p;
}

void
rdcn_wide_list(dcn_mode* l, uint32* n, uint32 max, const dcn_mode* l1, uint32 n1)
{
	dcn_surface s;
	for (uint32 i = 0, all = *n; i < all && *n < max; i++)
		if (rdcn_wide_pair(l1, n1, &l[i]) != NULL && wide_half(1, &l[i], &s)
			&& rdcn_wide_pair(l + all, *n - all, &l[i]) == NULL) {	/* one per pairing */
			l[*n] = l[i];
			l[(*n)++].flags |= DCN_MODE_WIDE;
		}
}

static status_t
set_wide(struct rdcn_ms* ms, const dcn_mode* m, const dcn_mode* m1)
{
	struct rdcn_ms_head *h0 = &ms->head[0], *h1 = &ms->head[1];
	const uint32 real = 3 | RDCN_REAL_HEAD0_ANY;
	bool was = ms->wide;
	dcn_surface s0, s1;
	if (ms->state == RDCN_MS_DOWN)
		return B_NO_INIT;
	/* run()'s gates for both heads, before head 1 is touched */
	if (ms->state != RDCN_MS_UP || h0->stuck || h1->stuck || ms->planned || (ms->real & real) != real
		|| h0->asleep || h1->asleep || h1->gone)
		return B_NOT_ALLOWED;
	ms->wide = true;
	if (was && h0->live && same_timing(m, &h0->mode))
		return B_OK;
	if (m1 == NULL || !sane(m) || !sane(m1) || !rdcn_slot_pick(ms, 0, m, &s0)
		|| !rdcn_slot_pick(ms, 1, m1, &s1)
		|| ms->ops->validate(ms->ctx, 0, m, &s0) != B_OK
		|| ms->ops->validate(ms->ctx, 1, m1, &s1) != B_OK) {
		ms->wide = was;
		return B_BAD_VALUE;	/* hardware untouched */
	}
	status_t st = run(ms, 1, NULL, 0);	/* lit-to-lit is a write the gate refuses (P3.3b) */
	s0.width *= 2;	/* both halves black; wide to wide: head 0 still scans them until its commit */
	if (st == B_OK && ms->ops->fill(ms->ctx, 0, m, &s0) != B_OK)
		st = B_IO_ERROR;
	if (st == B_OK)
		st = run(ms, 1, m1, 0);
	if (st == B_OK)
		st = run(ms, 0, m, 0);	/* its failure put head 0 back on its mode and surface */
	if (st != B_OK) {
		status_t off = run(ms, 1, NULL, 0);
		head1_forget(ms);
		ms->wide = was;
		ms->ops->log("wide: %ux%u failed (%s); head 1 off -> %s\n", m->hdisplay, m->vdisplay,
			strerror(st), strerror(off));
		return st;
	}
	h1->relight = false;
	return B_OK;
}

static status_t
leave_wide(struct rdcn_ms* ms, const dcn_mode* m)
{
	ms->wide = false;
	status_t st = run(ms, 0, m, 0);
	if (st != B_OK) {	/* head 0 is on its half still, head 1 untouched */
		ms->wide = true;
		return st;
	}
	status_t off = ms->head[1].live ? run(ms, 1, NULL, 0) : B_OK;
	head1_forget(ms);
	if (off != B_OK)
		ms->ops->log("wide: left, but head 1's stream-off failed (%s)\n", strerror(off));
	return B_OK;
}

status_t
rdcn_ms_set(struct rdcn_ms* ms, const struct rdcn_sink* k, const dcn_mode* l, uint32 n,
	const dcn_mode* m)
{
	if (n != 0 && (m = rdcn_list_match(l, n, m)) == NULL)
		return B_BAD_VALUE;
	if (!rdcn_mode_fits(k, m))
		return B_BAD_VALUE;
	dcn_mode t = *m;	/* the backend knows no wide mode */
	t.flags &= ~DCN_MODE_WIDE;
	if (__atomic_exchange_n(&ms->busy, 1, __ATOMIC_ACQUIRE) != 0)
		return B_BUSY;
	const dcn_mode* m1 = ms->n1 != 0 ? rdcn_wide_pair(ms->l1, ms->n1, &t) : &t;
	status_t st = m->flags & DCN_MODE_WIDE ? set_wide(ms, &t, m1) : ms->wide ? leave_wide(ms, &t)
		: run(ms, 0, &t, 0);
	__atomic_store_n(&ms->busy, 0, __ATOMIC_RELEASE);
	return st;
}

bool
rdcn_hpd_sample(struct rdcn_hpd* p, bool sense)
{
	p->run = sense != p->sample ? 1 : p->run < RDCN_HPD_SAMPLES ? p->run + 1 : p->run;
	p->sample = sense;
	if (p->run < RDCN_HPD_SAMPLES || p->stable == sense)
		return false;
	p->stable = sense;
	return true;
}

int
rdcn_hpd_due(const struct rdcn_hpd* p, bool asleep)
{
	/* R4: a sink may drop HPD while it sleeps; a drop is acted on only once the head is awake */
	return p->stable == p->acted || (asleep && !p->stable) ? -1 : p->stable;
}

uint32
rdcn_head1_pick(const uint32* kind, const bool* sink, uint32 n, uint32 head0)
{
	for (uint32 i = 0; i < n; i++)
		if (i != head0 && sink[i] && rdcn_tmds_link(kind[i]))
			return i;
	return ~0u;
}

uint32
rdcn_edid_hash(const uint8* e, size_t len)
{
	uint32 h = 2166136261u;	/* FNV-1a, the length folded in */
	for (size_t i = 0; i < len; i++)
		h = (h ^ e[i]) * 16777619u;
	return len == 0 ? 0 : (h ^ (uint32)len) | 1;
}

bool
rdcn_hp_listed(struct rdcn_ms* ms, int head, const uint8* e, size_t len, int policy)
{
	static dcn_mode l[RDCN_LIST_MAX];	/* 2.5 KiB off the kernel stack; callers hold the command lock */
	struct rdcn_sink k;
	uint32 n = rdcn_edid_list(e, len, policy, &k, l, RDCN_LIST_MAX);
	struct rdcn_ms_head* h = &ms->head[head];
	if (head == 0 || !ms->wide)
		return rdcn_list_match(l, n, &h->mode) != NULL;
	const dcn_mode* p = rdcn_wide_pair(l, n, &ms->head[0].mode);
	if (p != NULL && !h->live)
		h->mode = *p;	/* what the relight or the wake runs: this monitor's own sync */
	return p != NULL;
}

static status_t
hotplug(struct rdcn_ms* ms, int head, bool present, bool changed, bool listed)
{
	struct rdcn_ms_head* h = &ms->head[head];
	if (ms->state == RDCN_MS_DOWN)
		return B_NO_INIT;
	/* head 1's lit checks read head 0, so no head-1 call while head 0 sleeps (as run()) */
	bool wait = head == 1 && ms->head[0].asleep;
	if (!present) {
		if (head == 1 && h->live && wait)
			return B_BUSY;
		h->gone = true;
		if (head == 0 || !h->live)
			return B_OK;
		status_t st = run(ms, 1, NULL, 0);
		h->relight = st == B_OK;
		return st;
	}
	if (!h->gone && !changed)
		return B_OK;	/* the same sink back within a sleep (R4) or a repeated rescan */
	if (wait && listed && h->relight)
		return B_BUSY;
	h->gone = false;
	/* the detect made a new sink, so DC rebuilds the pipe even at the same timing: not the front end alone */
	memset(&h->dc_mode, 0, sizeof(h->dc_mode));
	h->lost = !listed && (head == 0 || h->live || h->relight);
	if (!listed)
		return B_OK;	/* no relight on a new geometry: app_server picks from the new list */
	if (h->asleep)	/* an ON while it was gone is due now; else it stays off */
		return h->dpms != DCN_DPMS_ON ? B_OK : head == 0 && ms->wide ? dpms_wide(ms, DCN_DPMS_ON)
			: dpms(ms, head, DCN_DPMS_ON, 0);
	if (head == 1) {
		if (!h->relight || h->dpms != DCN_DPMS_ON)
			return B_OK;
		dcn_mode m = h->mode;
		status_t st = run(ms, 1, &m, 0);
		h->relight = st != B_OK && !h->stuck;
		return st;
	}
	dcn_mode m = h->mode;
	return run(ms, 0, &m, RDCN_MS_FORCE);
}

status_t
rdcn_ms_hotplug(struct rdcn_ms* ms, int head, bool present, bool changed, bool listed)
{
	if (head < 0 || head >= RDCN_HEADS)
		return B_BAD_INDEX;
	if (__atomic_exchange_n(&ms->busy, 1, __ATOMIC_ACQUIRE) != 0)
		return B_BUSY;
	status_t st = hotplug(ms, head, present, changed, listed);
	__atomic_store_n(&ms->busy, 0, __ATOMIC_RELEASE);
	return st;
}

/*
 * selftest: fake steps record one letter per call (V validate, F fill, C commit,
 * c stream-off, D dry commit, Y verify, y verify off, E dry verify, R revert
 * commit, r revert verify, P publish) and fail the calls whose index is in a
 * mask (or that carry RDCN_STEP_FAIL); feMask: the commits that carried RDCN_STEP_FRONTEND;
 * who: each step's head; at: each head's last committed surface (its stream-off clears it).
 */
static struct {
	struct rdcn_ms* ms;
	char seq[32], who[32];
	dcn_surface at[RDCN_HEADS], filled;
	uint32 n, failMask, feMask;
	bool reenter, litHit;
	status_t inner;
	dcn_mode pub;	/* the last published mode */
	dcn_surface pubAt;
} sFake;

static status_t
fake(char c, int head, uint32 f)
{
	uint32 i = sFake.n;
	if (i < sizeof(sFake.seq) - 1) {
		sFake.who[i] = '0' + head;
		sFake.seq[sFake.n++] = c;
	}
	return (sFake.failMask >> i & 1) || (f & RDCN_STEP_FAIL) ? B_ERROR : B_OK;
}

static status_t
fake_validate(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	if (sFake.reenter) {
		sFake.reenter = false;
		sFake.inner = rdcn_modeset(sFake.ms, head, m, 0);
	}
	return fake('V', head, 0);
}

static status_t
fake_fill(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	sFake.filled = *s;
	return fake('F', head, 0);
}

static status_t
fake_commit(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f)
{
	if (head == 1 && sFake.litHit && !(f & RDCN_STEP_REVERT)) {	/* as host.c's lit check */
		sFake.ms->lit_changed = true;
		return fake('C', head, RDCN_STEP_FAIL);
	}
	sFake.feMask |= (f & RDCN_STEP_FRONTEND ? 1u : 0) << sFake.n;
	sFake.at[head] = m != NULL ? *s : (dcn_surface){ 0 };
	return fake(f & RDCN_STEP_REVERT ? 'R' : f & RDCN_STEP_DRY ? 'D' : m != NULL ? 'C' : 'c', head, f);
}

static status_t
fake_verify(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f)
{
	return fake(f & RDCN_STEP_REVERT ? 'r' : f & RDCN_STEP_DRY ? 'E' : m != NULL ? 'Y' : 'y', head, f);
}

static void
fake_publish(void* c, int head, const dcn_mode* m, const dcn_surface* s)
{
	sFake.pub = *m;
	sFake.pubAt = *s;
	fake('P', head, 0);
}

static void
quiet(const char* fmt, ...)
{
}

/* the cursor cases' log: counts the machine's rearm-failure lines */
static uint32 sRearmLogs;

static void
rearm_log(const char* fmt, ...)
{
	sRearmLogs += strstr(fmt, "cursor rearm failed") != NULL;
}

/* q quiesce, a rearm */
static status_t
fake_cursor(void* c, int head, uint32 how)
{
	return fake(how == RDCN_CUR_QUIESCE ? 'q' : 'a', head, 0);
}

static const struct rdcn_ms_ops kFake = { fake_validate, fake_fill, fake_commit, fake_verify,
	fake_publish, quiet };
static const struct rdcn_ms_ops kFakeCur = { fake_validate, fake_fill, fake_commit, fake_verify,
	fake_publish, rearm_log, fake_cursor };
static const dcn_mode kNative = { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 3 };
static const dcn_mode kX = { 74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, 3 };
static const dcn_mode kY = { 65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, 0 };
static const dcn_mode kP50 = { 148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, 3 };
static const dcn_mode kP30 = { 74250, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 3 };

static void
fake_reset(struct rdcn_ms* ms, bool real)
{
	memset(ms, 0, sizeof(*ms));
	ms->ops = &kFake;
	ms->state = RDCN_MS_UP;
	ms->real = real ? 3 | RDCN_REAL_HEAD0_ANY : 0;	/* the machine with every head-0 mode */
	ms->native = kNative;
	ms->gop = (dcn_surface){ 0, 7680, 1920, 1080, DCN_FMT_ARGB8888 };
	ms->head[0].live = true;
	ms->head[0].mode = kNative;
	ms->head[0].surf = ms->gop;
	ms->head[0].dc_mode = kNative;
}

/* one call: its result, the steps it ran, and the state after it */
static bool
fake_case(struct rdcn_ms* ms, int head, const dcn_mode* m, uint32 flags, uint32 mask,
	status_t want, const char* seq, int32 state)
{
	memset(sFake.seq, 0, sizeof(sFake.seq));
	sFake.ms = ms;
	sFake.n = 0;
	sFake.failMask = mask;
	sFake.feMask = 0;
	status_t st = rdcn_modeset(ms, head, m, flags);
	return st == want && strcmp(sFake.seq, seq) == 0 && ms->state == state && ms->busy == 0;
}

/* one DPMS call, as fake_case */
static bool
dpms_case(struct rdcn_ms* ms, int head, uint32 d, uint32 flags, uint32 mask, status_t want,
	const char* seq, int32 state)
{
	memset(sFake.seq, 0, sizeof(sFake.seq));
	sFake.ms = ms;
	sFake.n = 0;
	sFake.failMask = mask;
	sFake.feMask = 0;
	status_t st = rdcn_ms_dpms(ms, head, d, flags);
	return st == want && strcmp(sFake.seq, seq) == 0 && ms->state == state && ms->busy == 0;
}

/* one hotplug call, as fake_case */
static bool
hp_case(struct rdcn_ms* ms, int head, bool present, bool changed, bool listed, uint32 mask,
	status_t want, const char* seq)
{
	memset(sFake.seq, 0, sizeof(sFake.seq));
	sFake.ms = ms;
	sFake.n = 0;
	sFake.failMask = mask;
	sFake.feMask = 0;
	status_t st = rdcn_ms_hotplug(ms, head, present, changed, listed);
	return st == want && strcmp(sFake.seq, seq) == 0 && ms->busy == 0;
}

/* one SET (no list: m itself; a sink without limits), as fake_case; who: each step's head */
static bool
set_case(struct rdcn_ms* ms, const dcn_mode* m, bool wide, uint32 mask, status_t want,
	const char* seq, const char* who)
{
	static const struct rdcn_sink k;
	dcn_mode t = *m;
	t.flags |= wide ? DCN_MODE_WIDE : 0;
	memset(sFake.seq, 0, sizeof(sFake.seq));
	memset(sFake.who, 0, sizeof(sFake.who));
	sFake.ms = ms;
	sFake.n = 0;
	sFake.failMask = mask;
	sFake.feMask = 0;
	status_t st = rdcn_ms_set(ms, &k, NULL, 0, &t);
	return st == want && strcmp(sFake.seq, seq) == 0 && strcmp(sFake.who, who) == 0 && ms->busy == 0;
}

/* wide at m: published, head 0 on the left half, head 1 (lit) on the right one, one pitch */
static bool
wide_lit(const struct rdcn_ms* ms, const dcn_mode* m, bool head1)
{
	const dcn_surface *a = &sFake.at[0], *b = &sFake.at[1];
	uint32 pitch = (2 * m->hdisplay * 4 + 255) & ~255u;
	return ms->wide && ms->head[0].live && same_timing(&ms->head[0].mode, m)
		&& same_timing(&sFake.pub, m) && sFake.pubAt.carve_offset == RDCN_SLOT
		&& a->carve_offset == RDCN_SLOT && a->pitch_bytes == pitch && a->width == m->hdisplay
		&& a->format == DCN_FMT_ARGB8888 && ms->head[1].live == head1
		&& (head1 ? b->carve_offset == RDCN_SLOT + m->hdisplay * 4u && b->pitch_bytes == pitch
			&& b->width == m->hdisplay && same_timing(&ms->head[1].mode, m) : b->pitch_bytes == 0);
}

/* not wide at m, head 1 off */
static bool
single_lit(const struct rdcn_ms* ms, const dcn_mode* m)
{
	return !ms->wide && ms->head[0].live && same_timing(&ms->head[0].mode, m)
		&& same_timing(&sFake.pub, m) && sFake.pubAt.carve_offset == 0 && !ms->head[1].live
		&& !ms->head[1].relight && !ms->head[1].asleep;
}

/* the debounce: feed samples (a string of 0/1), the changes seen as a string of 0/1 */
static bool
hpd_feed(struct rdcn_hpd* p, const char* in, const char* want)
{
	char got[32] = "";
	size_t k = 0;
	for (; *in != '\0'; in++)
		if (rdcn_hpd_sample(p, *in == '1') && k < sizeof(got) - 1)
			got[k++] = '0' + p->stable;
	return strcmp(got, want) == 0;
}

/* head 0 on at m (published) on the GOP surface, not asleep, the word ON */
static bool
dpms_lit(const struct rdcn_ms* ms, const dcn_mode* m)
{
	const struct rdcn_ms_head* h = &ms->head[0];
	return h->live && !h->asleep && h->dpms == DCN_DPMS_ON && same_timing(&h->mode, m)
		&& same_timing(&sFake.pub, m) && h->surf.carve_offset == 0 && h->surf.width == m->hdisplay;
}

bool
rdcn_ms_selftest(void (*log)(const char* fmt, ...))
{
	struct rdcn_ms ms;
	uint32 n = 0, bad = 0;
	dcn_surface s;
	/* sane, but 4096 x 4 x 2200 bytes do not fit the 32 MiB slot */
	dcn_mode big = { 74250, 4096, 4096, 4100, 4200, 2200, 2200, 2205, 2225, 0 };
#define CASE(x)	(n++, bad += !(x))
	/* gates: down, degraded, dead, real refused (this build), bad modes, a second caller */
	fake_reset(&ms, false);
	ms.state = RDCN_MS_DOWN;
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_NO_INIT, "", RDCN_MS_DOWN));
	ms.state = RDCN_MS_DEGRADED;
	CASE(fake_case(&ms, 0, &kX, RDCN_MS_DRY, 0, B_NOT_ALLOWED, "", RDCN_MS_DEGRADED));
	ms.state = RDCN_MS_UP;
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 2, &kX, 0, 0, B_BAD_INDEX, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 1, &big, RDCN_MS_DRY, 0, B_BAD_VALUE, "", RDCN_MS_UP));
	dcn_mode slow = kX;
	slow.clock_khz = 24000;
	CASE(fake_case(&ms, 1, &slow, RDCN_MS_DRY, 0, B_BAD_VALUE, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, NULL, RDCN_MS_DRY, 0, B_BAD_VALUE, "", RDCN_MS_UP));
	sFake.reenter = true;
	CASE(fake_case(&ms, 1, &kX, RDCN_MS_DRY, 0, B_OK, "VFDE", RDCN_MS_UP) && ms.planned
		&& sFake.inner == B_BUSY);
	ms.real = 3 | RDCN_REAL_HEAD0_ANY;	/* a dry plan ran: real refused for the rest of the boot */
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	fake_reset(&ms, true);	/* head 1 only (0.1.0-9) */
	ms.real = 1u << 1;
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFCY", RDCN_MS_UP) && ms.head[1].live);
	/* P2b.6, this build (real 3): head 0 native only; FORCE or it is a no-op; the revert of a
	 * native request is a re-read (r), no rebuild (R); a failure leaves head 0 stuck */
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kX, RDCN_MS_FORCE, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, NULL, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kNative, 0, 0, B_OK, "V", RDCN_MS_UP));	/* without FORCE: no-op */
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& ms.head[0].live && ms.head[0].surf.carve_offset == 0 && !ms.head[0].stuck);
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 1u << 2, B_ERROR, "VFCrP", RDCN_MS_UP)
		&& ms.head[0].live && ms.head[0].stuck && same_timing(&ms.head[0].mode, &kNative));
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFCY", RDCN_MS_UP));	/* head 1 unaffected */
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 1u << 3, B_ERROR, "VFCYrP", RDCN_MS_UP)
		&& ms.head[0].stuck);
	fake_reset(&ms, true);
	ms.real = 3;
	ms.fail[0] = RDCN_FAIL_COMMIT;
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_ERROR, "VFCrP", RDCN_MS_UP));
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 1u << 3 | 1u << 4, B_ERROR, "VFCYr",
		RDCN_MS_DEAD));
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 1u << 2 | 1u << 3, B_ERROR, "VFCr",
		RDCN_MS_DEAD));
	fake_reset(&ms, true);
	ms.real = 3;	/* the lock is for real calls: a dry plan of another mode still runs */
	CASE(fake_case(&ms, 0, &kX, RDCN_MS_DRY, 0, B_OK, "VFDE", RDCN_MS_UP) && ms.planned);
	/*
	 * P2b.7, this build (real 3): head 0 the native geometry on the GOP surface (B1, B2); the
	 * commit is FRONTEND only for the timing DC has committed (B3, dry commits too); the return
	 * to native after 1080p50 is a full reprogram
	 */
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kY, RDCN_MS_FORCE, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP) && sFake.feMask == 0
		&& ms.head[0].surf.carve_offset == 0 && ms.head[0].surf.format == DCN_FMT_ARGB8888
		&& same_timing(&ms.head[0].dc_mode, &kP50) && same_timing(&ms.head[0].mode, &kP50));
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& sFake.feMask == 0 && same_timing(&ms.head[0].dc_mode, &kNative));
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& sFake.feMask == 1u << 2 && !ms.head[0].stuck);
	/* B8 at 1080p50: commit failed -> verify only; verify failed -> the native reprogram */
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_FORCE, 1u << 2, B_ERROR, "VFCrP", RDCN_MS_UP)
		&& ms.head[0].stuck && same_timing(&ms.head[0].dc_mode, &kNative)
		&& same_timing(&ms.head[0].mode, &kNative));
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_FORCE, 1u << 3, B_ERROR, "VFCYRrP", RDCN_MS_UP)
		&& sFake.feMask == 0 && ms.head[0].stuck && same_timing(&ms.head[0].dc_mode, &kNative));
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_FORCE, 1u << 3 | 1u << 4, B_ERROR, "VFCYR",
		RDCN_MS_DEAD));
	fake_reset(&ms, true);
	ms.real = 3;	/* the return's own failure: P2b.9 rebuilds the previous mode (was: verify only) */
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP));
	/* P2b.9 F2: the revert target is the previous mode (1080p50), a full reprogram back to it */
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 1u << 3, B_ERROR, "VFCYRrP", RDCN_MS_UP)
		&& sFake.feMask == 0 && ms.head[0].stuck && same_timing(&ms.head[0].mode, &kP50)
		&& same_timing(&ms.head[0].dc_mode, &kP50) && same_timing(&sFake.pub, &kP50));
	/* P2b.9 D5: RDCN_SET_MODE (flags 0): the live mode is a no-op, another one a reprogram; a
	 * failed SET from a non-native mode returns to it (commit failed: verify only) */
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kP50, 0, 0, B_OK, "VFCYP", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kP50, 0, 0, B_OK, "V", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kNative, 0, 1u << 2, B_ERROR, "VFCrP", RDCN_MS_UP) && ms.head[0].stuck
		&& same_timing(&ms.head[0].mode, &kP50) && same_timing(&sFake.pub, &kP50));
	CASE(fake_case(&ms, 0, &kP50, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));	/* stuck: decision 4 */
	/* P2b.8: 1080p30 (74.25 MHz, the native geometry) and back, both reprograms */
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kP30, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP) && sFake.feMask == 0
		&& same_timing(&ms.head[0].dc_mode, &kP30) && ms.head[0].surf.carve_offset == 0);
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& sFake.feMask == 0 && same_timing(&ms.head[0].dc_mode, &kNative) && !ms.head[0].stuck);
	/* P2b.8 T2/T3: fail_at modeset / modeset-verify on head 0 at 1080p50 */
	fake_reset(&ms, true);
	ms.real = 3;
	ms.fail[0] = RDCN_FAIL_COMMIT;
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_FORCE, 0, B_ERROR, "VFCrP", RDCN_MS_UP)
		&& ms.head[0].stuck && ms.head[0].live && same_timing(&ms.head[0].dc_mode, &kNative));
	fake_reset(&ms, true);
	ms.real = 3;
	ms.fail[0] = RDCN_FAIL_VERIFY;
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_FORCE, 0, B_ERROR, "VFCYRrP", RDCN_MS_UP)
		&& sFake.feMask == 0 && ms.head[0].stuck && same_timing(&ms.head[0].dc_mode, &kNative));
	/* the stacked dry plans of boot 2: the second (native) is a reprogram, as the real return */
	fake_reset(&ms, true);
	ms.real = 3;
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_DRY, 0, B_OK, "VFDE", RDCN_MS_UP) && sFake.feMask == 0
		&& same_timing(&ms.head[0].dc_mode, &kP50) && same_timing(&ms.head[0].mode, &kNative));
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_DRY | RDCN_MS_FORCE, 0, B_OK, "VFDE", RDCN_MS_UP)
		&& sFake.feMask == 0 && same_timing(&ms.head[0].dc_mode, &kNative));
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_DRY | RDCN_MS_FORCE, 0, B_OK, "VFDE", RDCN_MS_UP)
		&& sFake.feMask == 1u << 2);
	fake_reset(&ms, true);	/* a failed dry commit: DC's state as unknown as after a real one */
	CASE(fake_case(&ms, 0, &kP50, RDCN_MS_DRY, 1u << 2, B_ERROR, "VFDE", RDCN_MS_UP)
		&& same_timing(&ms.head[0].dc_mode, &kNative));
	/* the lit head disturbed by a head-1 commit: stream-off, then stuck */
	fake_reset(&ms, true);
	sFake.litHit = true;
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_ERROR, "VFCRr", RDCN_MS_UP) && !ms.head[1].live
		&& ms.head[1].stuck);
	sFake.litHit = false;
	CASE(fake_case(&ms, 1, NULL, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	/* real path, head 0 (any geometry: 9b): success on the GOP surface, failure injected at
	 * each step, double failures */
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& ms.head[0].surf.carve_offset == 0 && ms.head[0].surf.width == 1280
		&& same_timing(&ms.head[0].mode, &kX));
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "V", RDCN_MS_UP));	/* live already */
	CASE(fake_case(&ms, 0, &kX, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& ms.head[0].surf.carve_offset == 0);
	CASE(fake_case(&ms, 0, &kY, 0, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& ms.head[0].surf.carve_offset == 0 && ms.head[0].surf.pitch_bytes == 7680
		&& ms.head[0].surf.height == 768);
	CASE(fake_case(&ms, 0, &kNative, 0, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& ms.head[0].surf.carve_offset == 0 && ms.head[0].surf.format == DCN_FMT_ARGB8888);
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 0, B_BAD_VALUE, "V", RDCN_MS_UP)
		&& same_timing(&ms.head[0].mode, &kNative));
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 1, B_IO_ERROR, "VF", RDCN_MS_UP));
	/* B8: a failed commit gets a verify only (r), a failed verify the native rebuild (R r);
	 * head 0 is stuck after either */
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 2, B_ERROR, "VFCrP", RDCN_MS_UP)
		&& same_timing(&ms.head[0].mode, &kNative) && ms.head[0].surf.carve_offset == 0
		&& ms.head[0].stuck);
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 3, B_ERROR, "VFCYRrP", RDCN_MS_UP) && ms.head[0].stuck
		&& same_timing(&ms.head[0].dc_mode, &kNative));
	fake_reset(&ms, true);
	ms.fail[0] = RDCN_FAIL_COMMIT;
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_ERROR, "VFCrP", RDCN_MS_UP)
		&& same_timing(&ms.head[0].dc_mode, &kNative));
	fake_reset(&ms, true);
	ms.fail[0] = RDCN_FAIL_VERIFY;
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_ERROR, "VFCYRrP", RDCN_MS_UP));
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 2 | 1u << 3, B_ERROR, "VFCr", RDCN_MS_DEAD));
	CASE(fake_case(&ms, 0, &kNative, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_DEAD));
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_DEAD));
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 3 | 1u << 5, B_ERROR, "VFCYRr", RDCN_MS_DEAD));
	/* P2b.9 F2: from a non-native mode (720p) a failed verify of 768p rebuilds 720p, not native;
	 * a failed commit re-reads 720p; both stuck */
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "VFCYP", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kY, 0, 1u << 3, B_ERROR, "VFCYRrP", RDCN_MS_UP) && ms.head[0].stuck
		&& same_timing(&ms.head[0].mode, &kX) && same_timing(&ms.head[0].dc_mode, &kX)
		&& ms.head[0].surf.width == 1280 && same_timing(&sFake.pub, &kX));
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "VFCYP", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kY, 0, 1u << 2, B_ERROR, "VFCrP", RDCN_MS_UP) && ms.head[0].stuck
		&& same_timing(&ms.head[0].mode, &kX) && same_timing(&ms.head[0].dc_mode, &kX)
		&& same_timing(&sFake.pub, &kX));
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "VFCYP", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kY, 0, 1u << 3 | 1u << 5, B_ERROR, "VFCYRr", RDCN_MS_DEAD));
	/* head 1: slot, stream-off, revert = stream-off, stuck; head 0 unaffected */
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 1, NULL, 0, 0, B_OK, "", RDCN_MS_UP));	/* already off */
	CASE(fake_case(&ms, 1, &kNative, 0, 0, B_OK, "VFCY", RDCN_MS_UP) && ms.head[1].live
		&& ms.head[1].surf.carve_offset == RDCN_SLOT);
	CASE(fake_case(&ms, 1, NULL, 0, 0, B_OK, "cy", RDCN_MS_UP) && !ms.head[1].live);
	CASE(fake_case(&ms, 1, &kX, 0, 1u << 2, B_ERROR, "VFCRr", RDCN_MS_UP) && !ms.head[1].live
		&& !ms.head[1].stuck);
	ms.fail[1] = RDCN_FAIL_COMMIT;	/* fail_at modeset1: the commit fails, the revert runs */
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_ERROR, "VFCRr", RDCN_MS_UP) && !ms.head[1].live
		&& !ms.head[1].stuck);
	ms.fail[1] = RDCN_FAIL_VERIFY;
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_ERROR, "VFCYRr", RDCN_MS_UP));
	ms.fail[1] = RDCN_FAIL_NONE;
	CASE(fake_case(&ms, 1, &kX, 0, 1u << 2 | 1u << 3, B_ERROR, "VFCR", RDCN_MS_UP)
		&& ms.head[1].stuck);
	CASE(fake_case(&ms, 1, NULL, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "VFCYP", RDCN_MS_UP));
	/* P2b.5: the negatives "modeset 1" can name are refused at sane(), before any step */
	fake_reset(&ms, true);
	static const uint32 kNegName[][3] = { { 2560, 1440, 60 }, { 1920, 1080, 75 },
		{ 1920, 1080, 69 } };
	for (uint32 i = 0; i < sizeof(kNegName) / sizeof(kNegName[0]); i++) {
		const dcn_mode* g = rdcn_neg_find(kNegName[i][0], kNegName[i][1], kNegName[i][2]);
		CASE(g != NULL && fake_case(&ms, 1, g, 0, 0, B_BAD_VALUE, "", RDCN_MS_UP));
	}
	CASE(rdcn_neg_find(1920, 1200, 60) == NULL);	/* DC accepts it: no negative for modeset */
	/* slot allocator */
	fake_reset(&ms, true);
	CASE(rdcn_slot_pick(&ms, 0, &kNative, &s) && s.carve_offset == 0 && s.pitch_bytes == 7680);
	CASE(rdcn_slot_pick(&ms, 0, &kP50, &s) && s.carve_offset == 0 && s.pitch_bytes == 7680
		&& s.format == DCN_FMT_ARGB8888);
	CASE(rdcn_slot_pick(&ms, 1, &kP50, &s) && s.carve_offset == RDCN_SLOT);
	CASE(rdcn_slot_pick(&ms, 0, &kX, &s) && s.carve_offset == 0 && s.pitch_bytes == 7680
		&& s.width == 1280 && s.height == 720 && s.format == DCN_FMT_ARGB8888);
	CASE(rdcn_slot_pick(&ms, 1, &kX, &s) && s.carve_offset == RDCN_SLOT && s.pitch_bytes == 5120
		&& s.format == DCN_FMT_XRGB8888);
	CASE(rdcn_slot_pick(&ms, 1, &kNative, &s) && s.carve_offset == RDCN_SLOT
		&& s.carve_offset + (uint64)s.pitch_bytes * s.height <= RDCN_SLOT_RESERVE);
	CASE(!rdcn_slot_pick(&ms, 0, &big, &s));
	dcn_mode tall = kNative;	/* 1920 x 1200 does not fit the GOP surface's 1080 lines */
	tall.vdisplay = tall.vsync_start = 1200;
	tall.vsync_end = 1205;
	tall.vtotal = 1235;
	CASE(!rdcn_slot_pick(&ms, 0, &tall, &s));
	/* P2c 2.4: quiesce (q) before every commit, dry too; rearm (a) after head 0's publish and a
	 * clean revert's, none after DEAD or on head 1; a failed rearm leaves the result and state */
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	sRearmLogs = 0;
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_OK, "VFqCYPa", RDCN_MS_UP)
		&& sRearmLogs == 0);
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 6, B_OK, "VFqCYPa", RDCN_MS_UP) && ms.head[0].live
		&& !ms.head[0].stuck && same_timing(&ms.head[0].mode, &kX) && sRearmLogs == 1);
	CASE(fake_case(&ms, 0, &kY, 0, 1u << 4, B_ERROR, "VFqCYRrPa", RDCN_MS_UP) && ms.head[0].stuck
		&& same_timing(&ms.head[0].mode, &kX));
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 3, B_ERROR, "VFqCrPa", RDCN_MS_UP) && ms.head[0].stuck);
	/* the revert's rearm fails: the modeset's own error, the previous mode, UP, logged */
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	sRearmLogs = 0;
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 4 | 1u << 8, B_ERROR, "VFqCYRrPa", RDCN_MS_UP)
		&& ms.head[0].live && ms.head[0].stuck && same_timing(&ms.head[0].mode, &kNative)
		&& sRearmLogs == 1);
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	CASE(fake_case(&ms, 0, &kX, 0, 1u << 4 | 1u << 6, B_ERROR, "VFqCYRr", RDCN_MS_DEAD));
	CASE(fake_case(&ms, 0, &kNative, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_DEAD));
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFqCY", RDCN_MS_UP));
	CASE(fake_case(&ms, 1, NULL, 0, 0, B_OK, "qcy", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kX, RDCN_MS_DRY, 0, B_OK, "VFqDE", RDCN_MS_UP));
	/*
	 * P3.1a DPMS: OFF = q c y (no publish, no rearm), mode and surface kept, DC's mode cleared;
	 * standby = suspend = off, a word change only while asleep; ON = the full path of the kept mode
	 * (no front end) with publish and rearm; ON while on a no-op; a sleeping head takes no modeset,
	 * head 1 nothing while head 0 sleeps
	 */
	const uint32 kOff = 3 | RDCN_REAL_HEAD0_ANY | RDCN_REAL_HEAD0_OFF;
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "", RDCN_MS_UP) && ms.head[0].live
		&& !ms.head[0].asleep);	/* app_server's start: no call */
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "qcy", RDCN_MS_UP) && !ms.head[0].live
		&& ms.head[0].asleep && ms.head[0].dpms == DCN_DPMS_OFF && !ms.head[0].stuck
		&& same_timing(&ms.head[0].mode, &kNative) && ms.head[0].surf.pitch_bytes == 7680
		&& ms.head[0].dc_mode.clock_khz == 0);
	CASE(dpms_case(&ms, 0, DCN_DPMS_STANDBY, 0, 0, B_OK, "", RDCN_MS_UP)
		&& ms.head[0].dpms == DCN_DPMS_STANDBY && ms.head[0].asleep);
	CASE(dpms_case(&ms, 0, DCN_DPMS_SUSPEND, 0, 0, B_OK, "", RDCN_MS_UP)
		&& ms.head[0].dpms == DCN_DPMS_SUSPEND);
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 1, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "VFqCYPa", RDCN_MS_UP) && sFake.feMask == 0
		&& dpms_lit(&ms, &kNative) && !ms.head[0].stuck && same_timing(&ms.head[0].dc_mode, &kNative));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "", RDCN_MS_UP) && dpms_lit(&ms, &kNative));
	CASE(dpms_case(&ms, 0, DCN_DPMS_STANDBY, 0, 0, B_OK, "qcy", RDCN_MS_UP) && ms.head[0].asleep
		&& ms.head[0].dpms == DCN_DPMS_STANDBY);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "VFqCYPa", RDCN_MS_UP) && dpms_lit(&ms, &kNative));
	CASE(dpms_case(&ms, 0, DCN_DPMS_SUSPEND, 0, 0, B_OK, "qcy", RDCN_MS_UP) && ms.head[0].asleep);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "VFqCYPa", RDCN_MS_UP) && dpms_lit(&ms, &kNative));
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "VFqCYPa", RDCN_MS_UP));	/* awake: modesets again */
	/* a non-native mode is the one kept; head 1 lit beside, off and on by DPMS too; P3.3c: a
	 * head-0 off and on while head 1 is live, head 1 left lit */
	CASE(fake_case(&ms, 1, &kY, 0, 0, B_OK, "VFqCY", RDCN_MS_UP) && ms.head[1].live);
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "qcy", RDCN_MS_UP) && ms.head[0].asleep
		&& ms.head[1].live && !ms.head[1].asleep);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "VFqCYPa", RDCN_MS_UP) && dpms_lit(&ms, &kX)
		&& ms.head[1].live && same_timing(&ms.head[1].mode, &kY));
	CASE(dpms_case(&ms, 1, DCN_DPMS_OFF, 0, 0, B_OK, "qcy", RDCN_MS_UP) && !ms.head[1].live
		&& ms.head[1].asleep && same_timing(&ms.head[1].mode, &kY));
	CASE(fake_case(&ms, 1, &kY, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 1, NULL, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "qcy", RDCN_MS_UP) && ms.head[1].asleep);
	CASE(dpms_case(&ms, 1, DCN_DPMS_ON, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "VFqCYPa", RDCN_MS_UP) && dpms_lit(&ms, &kX));
	CASE(dpms_case(&ms, 1, DCN_DPMS_ON, 0, 0, B_OK, "VFqCY", RDCN_MS_UP) && ms.head[1].live
		&& !ms.head[1].asleep && ms.head[1].surf.carve_offset == RDCN_SLOT);
	/* head 1 dark: a word change only, both ways */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 1, DCN_DPMS_OFF, 0, 0, B_OK, "", RDCN_MS_UP) && !ms.head[1].asleep
		&& ms.head[1].dpms == DCN_DPMS_OFF);
	CASE(dpms_case(&ms, 1, DCN_DPMS_ON, 0, 0, B_OK, "", RDCN_MS_UP) && ms.head[1].dpms == DCN_DPMS_ON);
	/* gates, no step: head 0 OFF without RDCN_REAL_HEAD0_OFF, plain stream-off of
	 * head 0, a bad word or head, a dry standby, a second caller, down, degraded, stuck, planned */
	fake_reset(&ms, true);
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP) && ms.head[0].live
		&& !ms.head[0].asleep && ms.head[0].dpms == DCN_DPMS_ON);
	ms.real = kOff;
	CASE(fake_case(&ms, 0, NULL, 0, 0, B_BAD_VALUE, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, 4, 0, 0, B_BAD_VALUE, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 2, DCN_DPMS_OFF, 0, 0, B_BAD_INDEX, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_STANDBY, RDCN_MS_DRY, 0, B_BAD_VALUE, "", RDCN_MS_UP));
	ms.busy = 1;
	CASE(rdcn_ms_dpms(&ms, 0, DCN_DPMS_OFF, 0) == B_BUSY && ms.busy == 1 && ms.head[0].live);
	ms.busy = 0;
	ms.state = RDCN_MS_DOWN;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_NO_INIT, "", RDCN_MS_DOWN));
	ms.state = RDCN_MS_DEGRADED;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_DEGRADED));
	ms.state = RDCN_MS_UP;
	ms.head[0].stuck = true;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	fake_reset(&ms, true);
	ms.real = kOff;
	ms.planned = true;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 1, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	/* plan-dpms: dry off then dry on (the full path, DC's mode cleared by the dry off), the state
	 * kept, real calls refused after it; a dry plan needs no poweroff scope */
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, RDCN_MS_DRY, 0, B_OK, "qDE", RDCN_MS_UP) && ms.planned
		&& ms.head[0].live && !ms.head[0].asleep && ms.head[0].dc_mode.clock_khz == 0);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, RDCN_MS_DRY, 0, B_OK, "VFqDE", RDCN_MS_UP)
		&& sFake.feMask == 0 && same_timing(&ms.head[0].dc_mode, &kNative));
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	/*
	 * failed OFF, head 0 (decision 4 as P2b.6): commit or verify failed -> a verify of the lit mode
	 * (r), publish, stuck; that verify failing too -> DEAD. fail_at dpms-off once
	 */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 1u << 0, B_ERROR, "crP", RDCN_MS_UP) && ms.head[0].live
		&& ms.head[0].stuck && !ms.head[0].asleep && ms.head[0].dpms == DCN_DPMS_ON);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 1u << 1, B_ERROR, "cyrP", RDCN_MS_UP) && ms.head[0].stuck);
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 1u << 1 | 1u << 2, B_ERROR, "cyr", RDCN_MS_DEAD));
	CASE(dpms_case(&ms, 1, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_DEAD));
	fake_reset(&ms, true);
	ms.real = kOff;
	ms.fail_dpms = RDCN_FAIL_DPMS_OFF;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_ERROR, "crP", RDCN_MS_UP) && ms.head[0].stuck
		&& ms.fail_dpms == RDCN_FAIL_NONE);
	/*
	 * failed ON, head 0 (decision 4): no revert, one retry at native (full path), stuck after it;
	 * the retry failing too -> DEAD, head 1 stuck. fail_at dpms-on once, the retry clean
	 */
	fake_reset(&ms, true);
	ms.ops = &kFakeCur;
	ms.real = kOff;
	CASE(fake_case(&ms, 0, &kX, 0, 0, B_OK, "VFqCYPa", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "qcy", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 1u << 4, B_ERROR, "VFqCYVFqCYPa", RDCN_MS_UP)
		&& sFake.feMask == 0 && dpms_lit(&ms, &kNative) && ms.head[0].stuck && !ms.head[1].stuck);
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 1u << 2, B_ERROR, "VFCVFCYP", RDCN_MS_UP)
		&& dpms_lit(&ms, &kNative) && ms.head[0].stuck);
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 1u << 2 | 1u << 5, B_ERROR, "VFCVFC", RDCN_MS_DEAD)
		&& ms.head[1].stuck && !ms.head[0].live);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_DEAD));
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 1u << 3 | 1u << 7, B_ERROR, "VFCYVFCY", RDCN_MS_DEAD)
		&& sFake.feMask == 0);	/* the retry is the full path, not the front end */
	fake_reset(&ms, true);
	ms.real = kOff;
	ms.fail_dpms = RDCN_FAIL_DPMS_ON;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP)
		&& ms.fail_dpms == RDCN_FAIL_DPMS_ON);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_ERROR, "VFCVFCYP", RDCN_MS_UP)
		&& dpms_lit(&ms, &kNative) && ms.head[0].stuck && ms.fail_dpms == RDCN_FAIL_NONE);
	/* failed ON, head 1: the machine's stream-off revert, then stuck; head 0 untouched */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFCY", RDCN_MS_UP));
	CASE(dpms_case(&ms, 1, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP));
	CASE(dpms_case(&ms, 1, DCN_DPMS_ON, 0, 1u << 2, B_ERROR, "VFCRr", RDCN_MS_UP)
		&& ms.head[1].stuck && !ms.head[1].live && ms.head[0].live && !ms.head[0].stuck);
	CASE(dpms_case(&ms, 1, DCN_DPMS_ON, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP));
	/* P3.2a debounce (decision 5): 3 equal samples; flaps shorter than that are no event */
	struct rdcn_hpd p = { 1, RDCN_HPD_SAMPLES, 1, 1 };
	CASE(hpd_feed(&p, "00", "") && p.stable == 1 && hpd_feed(&p, "0", "0"));
	CASE(hpd_feed(&p, "1010101001100", "") && p.stable == 0);
	CASE(hpd_feed(&p, "111000111", "101") && p.stable == 1);
	/* R4: a drop while asleep is not due; awake it is; back up before the wake: nothing due */
	p = (struct rdcn_hpd){ 0, RDCN_HPD_SAMPLES, 0, 1 };
	CASE(rdcn_hpd_due(&p, true) == -1 && rdcn_hpd_due(&p, false) == 0);
	p.stable = 1;
	CASE(rdcn_hpd_due(&p, true) == -1 && rdcn_hpd_due(&p, false) == -1);
	p.acted = 0;	/* a rise while asleep is due (the list; the head stays off) */
	CASE(rdcn_hpd_due(&p, true) == 1);
	/* R17: head 1 only on an HDMI/DVI link; a DP sink (USB-C, links 2-3) never */
	{
		uint32 kind[5] = { DCN_CONN_HDMI, DCN_CONN_HDMI, DCN_CONN_DP, DCN_CONN_DP, DCN_CONN_DVI };
		bool sink[5] = { true, false, true, true, false };
		CASE(rdcn_head1_pick(kind, sink, 5, 0) == ~0u);
		sink[4] = true;
		CASE(rdcn_head1_pick(kind, sink, 5, 0) == 4);
		sink[1] = true;
		CASE(rdcn_head1_pick(kind, sink, 5, 0) == 1 && rdcn_head1_pick(kind, sink, 5, 1) == 0);
		CASE(rdcn_hpd_override(RDCN_HPD_STATUS / 4 + 8, 0x0, 2, 0) == 0x12
			&& rdcn_hpd_override(RDCN_HPD_STATUS / 4 + 8, 0x13, 0, 2) == 0x1
			&& rdcn_hpd_override(RDCN_HPD_STATUS / 4, 0x13, 0, 2) == 0x13
			&& rdcn_hpd_override(RDCN_HPD_STATUS / 4 + 9, 0x13, 0, 2) == 0x13
			&& rdcn_hpd_override(RDCN_HPD_STATUS / 4 + 48, 0, ~0u, 0) == 0);
		/* hotplug_links: link 0 masked (2) is never polled, link 1 is; 3 both; DP never */
		CASE(!rdcn_hpd_polled(DCN_CONN_HDMI, 2, 0) && rdcn_hpd_polled(DCN_CONN_HDMI, 2, 1)
			&& rdcn_hpd_polled(DCN_CONN_HDMI, 3, 0) && rdcn_hpd_polled(DCN_CONN_DVI, 3, 1)
			&& !rdcn_hpd_polled(DCN_CONN_HDMI, 1, 1) && !rdcn_hpd_polled(DCN_CONN_DP, 3, 1)
			&& !rdcn_hpd_polled(DCN_CONN_HDMI, 0, 0) && !rdcn_hpd_polled(DCN_CONN_HDMI, ~0u, 32));
	}
	CASE(rdcn_edid_hash(NULL, 0) == 0 && rdcn_edid_hash((const uint8*)"ab", 2) != 0
		&& rdcn_edid_hash((const uint8*)"ab", 2) != rdcn_edid_hash((const uint8*)"ba", 2));
	/* P3.2a policy (decision 6): head 1 gone -> stream-off, back listed -> the same mode relit */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFCY", RDCN_MS_UP));
	CASE(hp_case(&ms, 1, false, false, false, 0, B_OK, "cy") && !ms.head[1].live
		&& ms.head[1].gone && ms.head[1].relight);
	CASE(hp_case(&ms, 1, false, false, false, 0, B_OK, "") && ms.head[1].gone);	/* again: no-op */
	CASE(hp_case(&ms, 1, true, true, false, 0, B_OK, "") && ms.head[1].lost && !ms.head[1].live
		&& ms.head[1].relight);	/* a sink without the mode: no new geometry */
	CASE(hp_case(&ms, 1, false, false, false, 0, B_OK, "") && ms.head[1].relight);
	CASE(hp_case(&ms, 1, true, false, true, 0, B_OK, "VFCY") && ms.head[1].live
		&& same_timing(&ms.head[1].mode, &kX) && !ms.head[1].relight && !ms.head[1].gone
		&& !ms.head[1].lost);
	CASE(hp_case(&ms, 1, true, false, true, 0, B_OK, ""));	/* the same sink: nothing */
	/* a failed relight: the machine's revert, the relight kept for the next connect */
	CASE(hp_case(&ms, 1, false, false, false, 0, B_OK, "cy"));
	CASE(hp_case(&ms, 1, true, false, true, 1u << 2, B_ERROR, "VFCRr") && !ms.head[1].live
		&& !ms.head[1].stuck && ms.head[1].relight);
	/* head 1 while head 0 sleeps: retried (B_BUSY), nothing run; a second caller B_BUSY */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFCY", RDCN_MS_UP));
	ms.head[0].asleep = true;
	CASE(hp_case(&ms, 1, false, false, false, 0, B_BUSY, "") && ms.head[1].live
		&& !ms.head[1].gone);
	ms.head[0].asleep = false;
	ms.busy = 1;
	CASE(rdcn_ms_hotplug(&ms, 1, false, false, false) == B_BUSY && ms.head[1].live);
	ms.busy = 0;
	/* head 0 gone: hardware untouched; back listed: FORCE of the same mode (a new
	 * sink: the full path); back unlisted: lost, nothing run; P3.3c: relit while head 1 is live too */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(hp_case(&ms, 0, false, false, false, 0, B_OK, "") && ms.head[0].live && ms.head[0].gone);
	CASE(hp_case(&ms, 0, true, false, true, 0, B_OK, "VFCYP") && sFake.feMask == 0
		&& dpms_lit(&ms, &kNative) && !ms.head[0].gone);
	CASE(hp_case(&ms, 0, true, true, false, 0, B_OK, "") && ms.head[0].lost && ms.head[0].live);
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_OK, "VFCYP", RDCN_MS_UP)
		&& !ms.head[0].lost);	/* a mode run clears lost */
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFCY", RDCN_MS_UP));
	CASE(hp_case(&ms, 0, false, false, false, 0, B_OK, ""));
	CASE(hp_case(&ms, 0, true, true, true, 0, B_OK, "VFCYP") && sFake.feMask == 0
		&& ms.head[1].live && dpms_lit(&ms, &kNative) && !ms.head[0].gone);
	/* R4 and DPMS: the same sink back while asleep (no event acted while it slept): nothing; a
	 * rise while asleep updates the flags, the head stays off; an ON while gone writes nothing
	 * and the reconnect runs it */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP));
	CASE(hp_case(&ms, 0, true, false, true, 0, B_OK, "") && ms.head[0].asleep);
	CASE(hp_case(&ms, 0, true, true, true, 0, B_OK, "") && ms.head[0].asleep
		&& ms.head[0].dpms == DCN_DPMS_OFF);
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(hp_case(&ms, 0, false, false, false, 0, B_OK, ""));
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cy", RDCN_MS_UP) && ms.head[0].asleep);
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "", RDCN_MS_UP) && ms.head[0].asleep
		&& ms.head[0].dpms == DCN_DPMS_ON);
	CASE(hp_case(&ms, 0, true, false, true, 0, B_OK, "VFCYP") && dpms_lit(&ms, &kNative)
		&& sFake.feMask == 0);
	/*
	 * the wide desktop. SET from the same timing: both validated, the slot cleared (both halves),
	 * head 1 from dark, head 0 in the front end alone; the same mode again a no-op; wide to wide
	 * from head 1 off; back: head 0 to the GOP surface, then head 1 off
	 */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "VVFVCYVCYP", "0101110000")
		&& wide_lit(&ms, &kNative, true) && sFake.feMask == 1u << 7
		&& sFake.filled.carve_offset == RDCN_SLOT && sFake.filled.pitch_bytes == 15360
		&& sFake.filled.width == 3840 && sFake.filled.height == 1080);
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "", ""));
	/* the dev commands are refused, a dry plan is not */
	CASE(fake_case(&ms, 1, NULL, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(fake_case(&ms, 0, &kNative, RDCN_MS_FORCE, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	CASE(set_case(&ms, &kX, true, 0, B_OK, "VVcyFVCYVCYP", "011101110000")
		&& wide_lit(&ms, &kX, true) && sFake.feMask == 0);
	CASE(set_case(&ms, &kX, false, 0, B_OK, "VFCYPcy", "0000011") && single_lit(&ms, &kX)
		&& sFake.feMask == 1u << 2);
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "VVFVCYVCYP", "0101110000")
		&& wide_lit(&ms, &kNative, true) && sFake.feMask == 0);
	CASE(set_case(&ms, &kX, false, 0, B_OK, "VFCYPcy", "0000011") && single_lit(&ms, &kX));
	/* a dev head-1 mode is turned off first; 1680 is not a multiple of 64; gates, no step */
	CASE(fake_case(&ms, 1, &kY, 0, 0, B_OK, "VFCY", RDCN_MS_UP));
	CASE(set_case(&ms, &kX, true, 0, B_OK, "VVcyFVCYVCYP", "011101110000")
		&& wide_lit(&ms, &kX, true));
	dcn_mode w1680 = kNative;
	w1680.hdisplay = 1680;
	CASE(set_case(&ms, &w1680, true, 0, B_BAD_VALUE, "", "") && wide_lit(&ms, &kX, true));
	fake_reset(&ms, true);
	for (int i = 0; i < 6; i++) {
		bool* gate[] = { &ms.head[0].stuck, &ms.head[1].stuck, &ms.planned, &ms.head[0].asleep,
			&ms.head[1].asleep, &ms.head[1].gone };
		*gate[i] = true;
		CASE(set_case(&ms, &kNative, true, 0, B_NOT_ALLOWED, "", "") && !ms.wide);
		*gate[i] = false;
	}
	ms.real = rdcn_ms_real(3, 0);	/* the firmware lit both links */
	CASE(set_case(&ms, &kNative, true, 0, B_NOT_ALLOWED, "", "") && !ms.wide);
	/* a failure at every step: head 0 on its previous mode and surface, head 1 off, not wide */
	static const struct { uint32 mask; status_t st; const char *seq, *who; bool stuck; } kWide[] = {
		{ 1u << 0, B_BAD_VALUE, "V", "0", false },
		{ 1u << 1, B_BAD_VALUE, "VV", "01", false },
		{ 1u << 2, B_IO_ERROR, "VVF", "010", false },
		{ 1u << 4, B_ERROR, "VVFVCRr", "0101111", false },
		{ 1u << 5, B_ERROR, "VVFVCYRr", "01011111", false },
		{ 1u << 6, B_BAD_VALUE, "VVFVCYVcy", "010111011", false },
		/* head 0's commit: a verify of the old surface, and the rebuild when that fails */
		{ 1u << 7, B_ERROR, "VVFVCYVCrPcy", "010111000011", true },
		{ 1u << 7 | 1u << 8, B_ERROR, "VVFVCYVCrRrPcy", "01011100000011", true },
		/* head 0's verify: the surface moved, so no mere re-read: the rebuild on the old one */
		{ 1u << 8, B_ERROR, "VVFVCYVCYRrPcy", "01011100000011", true },
	};
	for (uint32 i = 0; i < sizeof(kWide) / sizeof(kWide[0]); i++) {
		fake_reset(&ms, true);
		ms.real = kOff;
		sFake.pub = kNative;
		sFake.pubAt = ms.gop;
		sFake.at[0] = ms.gop;
		CASE(set_case(&ms, &kNative, true, kWide[i].mask, kWide[i].st, kWide[i].seq, kWide[i].who)
			&& single_lit(&ms, &kNative) && ms.head[0].stuck == kWide[i].stuck
			&& ms.state == RDCN_MS_UP && ms.head[0].surf.carve_offset == 0);
		if (strchr(kWide[i].seq, 'R') != NULL && kWide[i].stuck)
			CASE(sFake.at[0].carve_offset == 0 && sFake.at[1].pitch_bytes == 0);
	}
	/* the old surface not back either: DEAD, head 1 takes no more calls */
	fake_reset(&ms, true);
	CASE(set_case(&ms, &kNative, true, 1u << 8 | 1u << 9, B_ERROR, "VVFVCYVCYR", "0101110000")
		&& ms.state == RDCN_MS_DEAD);
	/* wide to wide fails on head 1: still wide on the previous mode, head 1 dark; leaving works */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "VVFVCYVCYP", "0101110000"));
	CASE(set_case(&ms, &kX, true, 1u << 6, B_ERROR, "VVcyFVCRr", "011101111")
		&& ms.wide && !ms.head[1].live && ms.head[0].live && same_timing(&ms.head[0].mode, &kNative)
		&& ms.head[0].surf.carve_offset == RDCN_SLOT && !ms.head[0].stuck);
	CASE(set_case(&ms, &kNative, false, 0, B_OK, "VFCYP", "00000") && single_lit(&ms, &kNative));
	/* leaving fails on head 0: still wide, both heads lit */
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "VVFVCYVCYP", "0101110000"));
	CASE(set_case(&ms, &kNative, false, 1u << 3, B_ERROR, "VFCYRrP", "0000000")
		&& wide_lit(&ms, &kNative, true) && ms.head[0].stuck);
	/* DPMS: off head 1 then head 0, on head 0 then head 1, the picture kept (no fill); head 1 alone
	 * refused; the word changes while asleep run nothing */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "VVFVCYVCYP", "0101110000"));
	CASE(dpms_case(&ms, 1, DCN_DPMS_OFF, 0, 0, B_NOT_ALLOWED, "", RDCN_MS_UP));
	memset(sFake.who, 0, sizeof(sFake.who));
	CASE(dpms_case(&ms, 0, DCN_DPMS_STANDBY, 0, 0, B_OK, "cycy", RDCN_MS_UP)
		&& strcmp(sFake.who, "1100") == 0 && ms.head[0].asleep && ms.head[1].asleep && ms.wide);
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "", RDCN_MS_UP)
		&& ms.head[0].dpms == DCN_DPMS_OFF);
	CASE(set_case(&ms, &kX, false, 0, B_NOT_ALLOWED, "", "") && ms.wide);
	memset(sFake.who, 0, sizeof(sFake.who));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "VCYPVCY", RDCN_MS_UP)
		&& strcmp(sFake.who, "0000111") == 0 && wide_lit(&ms, &kNative, true)
		&& !ms.head[0].asleep && !ms.head[1].asleep);
	/* head 0's off fails: it stays lit (stuck), head 1 lit again */
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 1u << 2, B_ERROR, "cycrPVCY", RDCN_MS_UP)
		&& ms.wide && ms.head[0].live && ms.head[0].stuck && ms.head[1].live
		&& sFake.at[1].carve_offset == RDCN_SLOT + 7680);
	/* head 0's on fails: native on the GOP surface, not wide, head 1 dark */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(set_case(&ms, &kX, true, 0, B_OK, "VVFVCYVCYP", "0101110000"));
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cycy", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 1u << 1, B_ERROR, "VCVFCYP", RDCN_MS_UP)
		&& single_lit(&ms, &kNative) && ms.head[0].stuck);
	/* hotplug: head 1 out and back: its half relit, no fill, head 0 untouched; another sink without
	 * the mode: dark and lost, and leaving works */
	fake_reset(&ms, true);
	ms.real = kOff;
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "VVFVCYVCYP", "0101110000"));
	CASE(hp_case(&ms, 1, false, false, false, 0, B_OK, "cy") && wide_lit(&ms, &kNative, false));
	CASE(hp_case(&ms, 1, true, false, true, 0, B_OK, "VCY") && wide_lit(&ms, &kNative, true));
	CASE(hp_case(&ms, 1, false, false, false, 0, B_OK, "cy"));
	CASE(hp_case(&ms, 1, true, true, false, 0, B_OK, "") && wide_lit(&ms, &kNative, false)
		&& ms.head[1].lost);
	CASE(set_case(&ms, &kNative, false, 0, B_OK, "VFCYP", "00000") && single_lit(&ms, &kNative));
	/* head 0 out and back: relit on the wide surface; its ON while unplugged waits for the replug,
	 * which wakes both */
	CASE(set_case(&ms, &kNative, true, 0, B_OK, "VVFVCYVCYP", "0101110000"));
	CASE(hp_case(&ms, 0, false, false, false, 0, B_OK, "") && ms.head[0].live);
	CASE(hp_case(&ms, 0, true, false, true, 0, B_OK, "VCYP") && sFake.feMask == 0
		&& wide_lit(&ms, &kNative, true));
	CASE(hp_case(&ms, 0, false, false, false, 0, B_OK, ""));
	CASE(dpms_case(&ms, 0, DCN_DPMS_OFF, 0, 0, B_OK, "cycy", RDCN_MS_UP));
	CASE(dpms_case(&ms, 0, DCN_DPMS_ON, 0, 0, B_OK, "", RDCN_MS_UP) && ms.head[0].asleep);
	CASE(hp_case(&ms, 0, true, false, true, 0, B_OK, "VCYPVCY") && wide_lit(&ms, &kNative, true));
	/* the list while wide is the single-head one: 1680 wide fits the GOP surface, not a half */
	{
		dcn_mode l[3] = { kNative, kX, w1680 };
		uint32 k = 3;
		CASE(rdcn_ms_list(&ms, 0, l, &k, 3) == B_OK && k == 3 && ms.wide);
	}
	/* a plain head-0 SET leaves a dev head 1 lit, as before */
	fake_reset(&ms, true);
	CASE(fake_case(&ms, 1, &kX, 0, 0, B_OK, "VFCY", RDCN_MS_UP));
	CASE(set_case(&ms, &kY, false, 0, B_OK, "VFCYP", "00000") && ms.head[1].live);
	ms.busy = 1;
	sFake.n = 0;
	CASE(rdcn_ms_set(&ms, &(struct rdcn_sink){ 0 }, NULL, 0, &kX) == B_BUSY && sFake.n == 0);
	/* the machine DEAD: flags only, nothing run */
	fake_reset(&ms, true);
	ms.state = RDCN_MS_DEAD;
	CASE(hp_case(&ms, 0, false, false, false, 0, B_OK, "") && hp_case(&ms, 0, true, false, true, 0,
		B_NOT_ALLOWED, ""));
#undef CASE
	log("selftest: modeset machine (fake steps: gates, dry plan, success, a failure at every"
		" step, revert, DEAD, head-1 stuck, B_BUSY, fail_at, negatives, head 0 native geometry,"
		" frontend by DC's mode, revert rule, revert to the previous mode, SET no-op, cursor"
		" quiesce/rearm, DPMS off/on, failed ON retry at native, DEAD; P3.2a debounce, R4, R17,"
		" hpd force, hotplug policy; the wide desktop: set, leave, a failure at every step, DPMS,"
		" hotplug) and"
		" surfaces GOP/head 1/wide:"
		" %u cases, wrong %u: %s\n", n, bad, bad == 0 ? "PASS" : "FAIL");
	return bad == 0;
}
