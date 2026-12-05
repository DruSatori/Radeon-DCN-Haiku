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

struct g3_sp {
	int32 ref;
	bool done;
	uint64 point;
	struct g3_fence* f;	/* while pending: the fence it signals (a reference) */
	struct g3_sp* next;	/* timeline: the next queued point */
};

struct g3_node;
typedef void (*g3_fn)(struct g3_node* n);
struct g3_node {
	struct g3_node *prev, *next;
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
	struct g3_node* nodes;
	uint64 share_id;		/* 0: never exported */
};

/* objects alive (fences, sps, transfer nodes): the leak check */
extern int32 g3_live;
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
/* completes a pending sp (no-op when done) and wakes the waiters it satisfies */
void g3_sp_complete(struct g3_sp* sp);
/* drops a reference (a pending sp is completed first: a dropped job still signals) */
void g3_sp_put(struct g3_sp* sp);
/* FENCE_SIGNAL of one fence: queue + complete */
status_t g3_signal(struct g3_fence* f, uint64 point);
/* FENCE_RESET: binary only (timeline: B_BAD_VALUE) */
status_t g3_reset(struct g3_fence* f);
/* FENCE_QUERY: timeline: signaled (or last_queued); binary: 1 if signaled (or a payload exists) */
uint64 g3_query(const struct g3_fence* f, bool last_queued);
/* a waiter node on f at point (binary: point 0); wait_submit as GPU3D_WAIT_FOR_SUBMIT; B_BAD_VALUE
 * for a point not queued yet (or a binary without payload) without it. n->ready says whether it is
 * already satisfied (fn is not called for that). */
status_t g3_node_add(struct g3_node* n, struct g3_fence* f, uint64 point, bool wait_submit, g3_fn fn,
	void* arg);
void g3_node_del(struct g3_node* n);
/* FENCE_TRANSFER: dst at dst_point takes the payload src at src_point has now (pending until it
 * completes); B_BAD_VALUE as g3_sp_queue / g3_node_add without WAIT_FOR_SUBMIT; B_NO_MEMORY */
status_t g3_transfer(struct g3_fence* dst, uint64 dst_point, struct g3_fence* src, uint64 src_point);

#endif	/* RDCN_GPU3D_FENCE_H */
