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

/* VRAM: the GOP surface at 0 (native, head 0); slots [8, 56) MiB; reserve [56, 64) (P2c cursor) */
#define RDCN_SLOT_A		(8ull << 20)	/* head 0 ping */
#define RDCN_SLOT_B		(24ull << 20)	/* head 0 pong */
#define RDCN_SLOT_HEAD1		(40ull << 20)
#define RDCN_SLOT_RESERVE	(56ull << 20)
#define RDCN_SLOT_BYTES		(16ull << 20)

enum { RDCN_MS_DOWN, RDCN_MS_UP, RDCN_MS_DEGRADED, RDCN_MS_DEAD };
/* rdcn_modeset flags */
enum {
	RDCN_MS_DRY = 1 << 0,	/* commit under GATE_PLAN: every write dropped and recorded */
	RDCN_MS_FORCE = 1 << 1,	/* a full modeset even when the head already runs the mode */
};
/* rdcn_ms.real: head 0 may run modes of any geometry, not only the native one's (P2b.8) */
enum { RDCN_REAL_HEAD0_ANY = 1 << 2 };
/* step flags passed to commit / verify. FRONTEND (commit, head 0): the timing DC has committed
 * for the head (dc_mode) stays, so only the front end is rebuilt (P2b.6) */
enum { RDCN_STEP_DRY = 1 << 0, RDCN_STEP_FAIL = 1 << 1, RDCN_STEP_REVERT = 1 << 2,
	RDCN_STEP_FRONTEND = 1 << 3 };
/* injected failures (settings fail_at modeset[1][-verify]) */
enum { RDCN_FAIL_NONE, RDCN_FAIL_COMMIT, RDCN_FAIL_VERIFY };

/* the steps; m == NULL means stream-off of the head (commit) or "head is off" (verify) */
struct rdcn_ms_ops {
	status_t (*validate)(void* c, int head, const dcn_mode* m, const dcn_surface* s);
	status_t (*fill)(void* c, int head, const dcn_mode* m, const dcn_surface* s);
	status_t (*commit)(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f);
	status_t (*verify)(void* c, int head, const dcn_mode* m, const dcn_surface* s, uint32 f);
	void (*publish)(void* c, int head, const dcn_mode* m, const dcn_surface* s);
	void (*log)(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
};

struct rdcn_ms_head {
	bool live, stuck;	/* stuck: head 1's revert failed, or a head-0 call failed; no more calls */
	dcn_mode mode;
	dcn_surface surf;
	dcn_mode dc_mode;	/* the mode of DC's last committed stream (dry commits too: DC's state
				 * is then ahead of the hardware); head 0 only */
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
	dcn_mode native;	/* head 0's adopted mode, scanned from the GOP surface */
	dcn_surface gop;
	struct rdcn_ms_head head[RDCN_HEADS];
};

/* the surface for m on head (2.2): head 0 at the native geometry -> the GOP surface (P2b.7),
 * else the slot head 0 is not scanning (ping-pong A/B); head 1 -> its slot. false: m does not
 * fit a slot */
bool rdcn_slot_pick(const struct rdcn_ms* ms, int head, const dcn_mode* m, dcn_surface* s);
/* 2.3 steps 1-9; m NULL: stream-off (head 1 only). B_BUSY for a second caller */
status_t rdcn_modeset(struct rdcn_ms* ms, int head, const dcn_mode* m, uint32 flags);
/* the machine with fake steps and the slot allocator (no GPU access); true: pass */
bool rdcn_ms_selftest(void (*log)(const char* fmt, ...));

#endif	/* RDCN_MODESET_H */
