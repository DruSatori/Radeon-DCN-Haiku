/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 4 (docs/3D-KERNEL-INTERFACE.md 3.3 "Fences", 6.4, 8): the fence object of the
 * gpu3d FENCE_* ioctls, portable C (the kernel runs it under the gpu3d lock in gpu3d_dev.c; the host
 * self-test runs the same code). No locking, no sleeping: every function is called with the
 * caller's lock held, and a waiter node's callback runs inside it.
 *
 * A signal source (a queued job, a CPU signal, a transfer) is a sync point (g3_sp): pending until
 * g3_sp_complete. Timeline: points are queued strictly ascending; the signaled value is the highest
 * queued point whose every queued predecessor completed (so out-of-order completion exposes only the
 * contiguous prefix); a wait on point p is ready when signaled >= p. Binary: the payload slot holds
 * the last queued sp; a wait captures the payload present when it is registered (or, with
 * WAIT_FOR_SUBMIT and no payload, the next one queued) and is ready when that sp completes, even if
 * the slot was replaced or reset meanwhile.
 */
#ifndef RDCN_GPU3D_FENCE_H
#define RDCN_GPU3D_FENCE_H

#include "dcn_backend.h"

struct g3_fence;
struct g3_node;
struct g3_list {
	struct g3_node *head, *tail;
};

/*
 * A client's sync points alive, pending or done (a done one stays behind a pending predecessor of its timeline, or
 * as a binary payload). Charged when the client creates one (SUBMIT, FENCE_SIGNAL, FENCE_TRANSFER), released when it
 * is freed; the account outlives the client until then. Kernel jobs' points have none, nor the payload of a
 * SIGNALED fence (the handle limit bounds those).
 * The limit: at most 64 unfinished jobs x (256 signals + the queue timeline's) = 16448, and per handle (4096) a
 * binary payload and a pending transfer = 8192: 24640 (checked in gpu3d_dev.c). Only points done behind a pending one
 * could pass that, and Vulkan forbids signalling a timeline out of order. With a transfer node each: about 4 MiB.
 */
#define G3_CLIENT_POINTS	32768
struct g3_acct {	/* zeroed: a new client's */
	int32 n;
	bool closed;
};

struct g3_sp {
	int32 ref;
	bool done;
	struct g3_acct* acct;	/* NULL: not charged */
	uint64 point;
	struct g3_fence* f;	/* while pending: the fence it signals (a reference) */
	struct g3_sp* next;	/* timeline: the next queued point */
	struct g3_list nodes;	/* binary, while pending: the waiters that captured it */
};

typedef void (*g3_fn)(struct g3_node* n);
struct g3_node {
	struct g3_node *prev, *next;
	struct g3_list* list;	/* the one it is on; NULL: ready, nothing left to call */
	struct g3_fence* f;	/* a reference while registered */
	uint64 point;		/* timeline */
	struct g3_sp* cap;	/* binary: the captured payload (a reference); NULL until one is queued */
	bool ready;
	g3_fn fn;		/* called once, when ready becomes true after registration (may unregister) */
	void* arg;
};

struct g3_fence {
	int32 ref;
	bool timeline;
	uint64 signaled, last_queued;	/* timeline */
	struct g3_sp *head, *tail;	/* timeline: queued points not yet in signaled, ascending */
	struct g3_sp* payload;		/* binary: NULL = none */
	struct g3_list nodes;		/* not ready: timeline: ascending by point; binary: no payload captured yet */
	uint64 share_id;		/* 0: never exported */
};

/* objects alive (fences, sps, transfer nodes): the leak check */
extern int32 g3_live;
/* accounts of closed clients whose points are not all freed yet */
extern int32 g3_orphans;
/* waiter nodes moved or looked at since boot: what the self-test bounds the work under the lock with */
extern uint64 g3_visits;
/* called (lock held) right before an exported fence (share_id != 0) is freed: the token dies with it */
extern void (*g3_fence_freed)(struct g3_fence* f);

/* flags as GPU3D_FENCE_*: TIMELINE (initial point), else binary (SIGNALED: a completed payload);
 * NULL: no memory. One reference. */
struct g3_fence* g3_fence_new(bool timeline, bool signaled, uint64 initial);
void g3_fence_get(struct g3_fence* f);
void g3_fence_put(struct g3_fence* f);

/* a pending signal of f at point (timeline: > last_queued, else B_BAD_VALUE; binary: the new payload),
 * one reference to the caller; B_NO_MEMORY */
status_t g3_sp_queue(struct g3_fence* f, uint64 point, struct g3_sp** out);
/* completes a pending sp (no-op when done) and wakes the waiters it satisfies, through any chain of transfers, before
 * it returns; called from a waiter's callback: before the outermost call returns. The stack depth is constant, the time
 * linear in the points completed and the waiters woken */
void g3_sp_complete(struct g3_sp* sp);
/* drops a reference (a pending sp is completed first: a dropped job still signals) */
void g3_sp_put(struct g3_sp* sp);
/* k more points fit in a (NULL: no limit); charge: sp, just queued, is a's (NULL: nobody's); close: the client is gone,
 * a (malloc'd) is freed with its last point */
bool g3_room(const struct g3_acct* a, uint32 k);
void g3_sp_charge(struct g3_sp* sp, struct g3_acct* a);
void g3_acct_close(struct g3_acct* a);
/* FENCE_SIGNAL: queue + complete. All or nothing: a timeline point not above last_queued or a fence listed twice is
 * B_BAD_VALUE, no room in a B_NO_MEMORY, both before any signal */
status_t g3_signal_all(struct g3_acct* a, struct g3_fence* const* f, const uint64* point, uint32 n);
/* one fence, uncharged */
status_t g3_signal(struct g3_fence* f, uint64 point);
/* FENCE_RESET: binary only (timeline: B_BAD_VALUE) */
status_t g3_reset(struct g3_fence* f);
/* FENCE_QUERY: timeline: signaled (or last_queued); binary: 1 if signaled (or a payload exists) */
uint64 g3_query(const struct g3_fence* f, bool last_queued);
/* a waiter node on f at point (binary: point 0); wait_submit as GPU3D_WAIT_FOR_SUBMIT; B_BAD_VALUE
 * for a point not queued yet (or a binary without payload) without it. n->ready says whether it is
 * already satisfied (fn is not called for that).
 * shortcut: a timeline node walks past the waiters on later points, use a tree if clients wait out of order a lot */
status_t g3_node_add(struct g3_node* n, struct g3_fence* f, uint64 point, bool wait_submit, g3_fn fn,
	void* arg);
void g3_node_del(struct g3_node* n);
/* FENCE_TRANSFER: dst at dst_point takes the payload src at src_point has now (pending until it
 * completes), charged to a; B_BAD_VALUE as g3_sp_queue / g3_node_add without WAIT_FOR_SUBMIT; B_NO_MEMORY */
status_t g3_transfer(struct g3_acct* a, struct g3_fence* dst, uint64 dst_point, struct g3_fence* src, uint64 src_point);

#endif	/* RDCN_GPU3D_FENCE_H */
