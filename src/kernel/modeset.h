/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * The per-head modeset orchestrator (docs/AMDGPU-P2B-PLAN.md 2.3) and the
 * scanout slot layout (2.2). Portable C on the backend types only, so the
 * same code runs in the kernel (host.c supplies the real steps) and in the
 * host tests (fake steps, tests/host_selftest.c).
 */
#ifndef RDCN_MODESET_H
#define RDCN_MODESET_H

#include "dcn_backend.h"

enum { RDCN_HEADS = 2 };

/* VRAM: the GOP surface at 0 (head 0, every mode: P2b.9 D1); slots [8, 56) MiB; reserve [56, 64)
 * (P2c cursor) */
#define RDCN_SLOT_A		(8ull << 20)	/* reserved (was head 0 ping) */
#define RDCN_SLOT_B		(24ull << 20)	/* reserved (was head 0 pong) */
#define RDCN_SLOT_HEAD1		(40ull << 20)
#define RDCN_SLOT_RESERVE	(56ull << 20)
#define RDCN_SLOT_BYTES		(16ull << 20)

enum { RDCN_MS_DOWN, RDCN_MS_UP, RDCN_MS_DEGRADED, RDCN_MS_DEAD };
/* rdcn_modeset flags */
enum {
	RDCN_MS_DRY = 1 << 0,	/* commit under GATE_PLAN: every write dropped and recorded */
	RDCN_MS_FORCE = 1 << 1,	/* a full modeset even when the head already runs the mode */
};
/* rdcn_ms.real: head 0 may run modes of any geometry, not only the native one's (P2b.8);
 * HEAD0_OFF: a real DPMS off of head 0 (P3.1a builds it, P3.1b sets it: the poweroff scope frozen) */
enum { RDCN_REAL_HEAD0_ANY = 1 << 2, RDCN_REAL_HEAD0_OFF = 1 << 3 };
/* step flags passed to commit / verify. FRONTEND (commit, head 0): the timing DC has committed
 * for the head (dc_mode) stays, so only the front end is rebuilt (P2b.6) */
enum { RDCN_STEP_DRY = 1 << 0, RDCN_STEP_FAIL = 1 << 1, RDCN_STEP_REVERT = 1 << 2,
	RDCN_STEP_FRONTEND = 1 << 3 };
/* the cursor step (docs/AMDGPU-P2C-PLAN.md 2.4): QUIESCE before every commit (enable 0, the shape
 * kept), REARM after head 0's publish (the clean revert's too) */
enum { RDCN_CUR_QUIESCE = 1, RDCN_CUR_REARM = 2 };
/* injected failures (settings fail_at modeset[1][-verify]; fail_at dpms-off|dpms-on: the first
 * real DPMS call of that direction, any head, its commit fails before DC) */
enum { RDCN_FAIL_NONE, RDCN_FAIL_COMMIT, RDCN_FAIL_VERIFY };
enum { RDCN_FAIL_DPMS_OFF = 1, RDCN_FAIL_DPMS_ON = 2 };

/* the steps; m == NULL means stream-off of the head (commit) or "head is off" (verify) */
struct rdcn_ms_ops {
	status_t (*validate)(void* c, int head, const dcn_mode* m, const dcn_surface* s);
	status_t (*fill)(void* c, int head, const dcn_mode* m, const dcn_surface* s);
	status_t (*commit)(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f);
	status_t (*verify)(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f);
	void (*publish)(void* c, int head, const dcn_mode* m, const dcn_surface* s);
	void (*log)(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
	/* RDCN_CUR_*; may be NULL. Never part of the verdict: a failure is logged only */
	status_t (*cursor)(void* c, int head, uint32 how);
};

struct rdcn_ms_head {
	bool live, stuck;	/* stuck: head 1's revert failed, or a head-0 call failed; no more calls */
	dcn_mode mode;
	dcn_surface surf;
	dcn_mode dc_mode;	/* the mode of DC's last committed stream (dry commits too: DC's state
				 * is then ahead of the hardware); head 0 only; zero after a stream-off */
	uint32 dpms;		/* DCN_DPMS_*: the last request, what B_DPMS_MODE reports (P3.1a) */
	bool asleep;		/* a DPMS off turned the lit head off: mode and surf kept for the ON */
};

struct rdcn_ms {
	const struct rdcn_ms_ops* ops;
	void* ctx;
	int32 busy;
	int32 state;		/* RDCN_MS_*: DEGRADED = decision 15, DEAD = head 0 revert failed */
	uint32 real;		/* bit n: real (non-dry) modesets of head n allowed (GATE_MODESET);
				 * head 0 the native geometry only unless RDCN_REAL_HEAD0_ANY */
	bool planned;		/* a dry commit ran: DC's state and DMUB pointer are ahead of the hardware */
	bool lit_changed;	/* set by the steps: a head-1 call disturbed the lit head; stuck */
	uint32 fail[RDCN_HEADS];	/* RDCN_FAIL_* */
	uint32 fail_dpms;	/* RDCN_FAIL_DPMS_*, once */
	dcn_mode native;	/* head 0's adopted mode, scanned from the GOP surface */
	dcn_surface gop;
	struct rdcn_ms_head head[RDCN_HEADS];
};

/* the surface for m on head (2.2): head 0 -> the GOP surface at the GOP pitch with m's size
 * (P2b.9 D1); head 1 -> its slot. false: m does not fit */
bool rdcn_slot_pick(const struct rdcn_ms* ms, int head, const dcn_mode* m, dcn_surface* s);
/* 2.3 steps 1-9; m NULL: stream-off (head 1 only). B_BUSY for a second caller */
status_t rdcn_modeset(struct rdcn_ms* ms, int head, const dcn_mode* m, uint32 flags);
/* P2b.9 the accelerant's head-0 list: l[0..*n) (the sink's) cut to the modes a real head-0 call
 * may run now (the geometry lock, sane, a surface, DC validate), native first (inserted if
 * missing; capacity max). B_BUSY for a second caller */
status_t rdcn_ms_list(struct rdcn_ms* ms, dcn_mode* l, uint32* n, uint32 max);
/*
 * P3.1a DPMS (docs/AMDGPU-P3-PLAN.md 2.1): dpms DCN_DPMS_*. OFF, STANDBY and SUSPEND are one
 * hardware state, the machine's stream-off with the mode and surface kept (head 0 only with
 * RDCN_REAL_HEAD0_OFF, and not while head 1 is live: P3.3c); ON is a FORCE modeset of the remembered mode; ON while on, or a request
 * for a head that is off already, changes only the word. A failed ON: head 1 stream-off and stuck;
 * head 0 one retry at native, stuck after it, DEAD (head 1 stuck) if it fails too. While head 0
 * sleeps head 1 takes no real call; a sleeping head no modeset. RDCN_MS_DRY: the step's dry
 * plan (OFF or ON only), the state unchanged. B_BUSY for a second caller
 */
status_t rdcn_ms_dpms(struct rdcn_ms* ms, int head, uint32 dpms, uint32 flags);
struct rdcn_sink;
/* RDCN_SET_MODE (P2b.9 D2, D5, 9a LIST-MATCH): m not in l[0..n) (n 0: no list, m itself) or
 * outside the sink's range B_BAD_VALUE (no step, head not stuck), else rdcn_modeset(head 0, the
 * listed entry, 0): the live mode is a no-op */
status_t rdcn_ms_set(struct rdcn_ms* ms, const struct rdcn_sink* k, const dcn_mode* l, uint32 n,
	const dcn_mode* m);
/* P2b.9b fix B: the bring-up's head-0 surface for the GOP's scanout gop (offset, pitch, format
 * read from HUBP0, size from the timing m) and Haiku's boot frame buffer fbw x fbh at fbpitch.
 * ADOPT: plane on gop as before (*out = *gop). REBUILD: the GOP buffer is smaller than the
 * timing (the loader's mode, scaled): adopt the stream without a plane, then the native
 * front-end rebuild onto *out (VRAM 0, the native size, pitch w x 4 aligned to 256). FAIL:
 * any other shape (offset not 0, not 32 bit, a buffer larger than the timing) */
enum { RDCN_GOP_ADOPT, RDCN_GOP_REBUILD, RDCN_GOP_FAIL };
int rdcn_gop_plan(const dcn_mode* m, const dcn_surface* gop, uint32 fbw, uint32 fbh,
	uint32 fbpitch, dcn_surface* out);
/* the machine with fake steps and the slot allocator (no GPU access); true: pass */
bool rdcn_ms_selftest(void (*log)(const char* fmt, ...));

#endif	/* RDCN_MODESET_H */
