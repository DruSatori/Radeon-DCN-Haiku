/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 4: the gpu3d fence object (gpu3d_fence.h). Reference rules: a handle, a registered
 * node and a pending sp each hold a fence reference; the timeline queue and the binary payload slot
 * each hold an sp reference. A completed sp drops its fence reference, so no cycle outlives the
 * last pending signal.
 */
#include "gpu3d_fence.h"

#include <stdlib.h>

int32 g3_live, g3_orphans;
void (*g3_fence_freed)(struct g3_fence* f);
uint64 g3_visits;
/* ready waiters whose callback has not run, in order. A callback that completes an sp (a transfer) only adds to it, the
 * outermost g3_sp_complete drains it: a chain of transfers must not recurse on the 16 KiB kernel stack */
static struct g3_list sDue;
static bool sDraining;

/* n off its list, if any */
static void
node_unlink(struct g3_node* n)
{
	struct g3_list* l = n->list;
	if (l == NULL)
		return;
	*(n->prev != NULL ? &n->prev->next : &l->head) = n->next;
	*(n->next != NULL ? &n->next->prev : &l->tail) = n->prev;
	n->list = NULL;
}

/* n, on no list, onto l behind p (NULL: first) */
static void
node_link(struct g3_node* n, struct g3_list* l, struct g3_node* p)
{
	g3_visits++;
	n->list = l;
	n->prev = p;
	n->next = p != NULL ? p->next : l->head;
	*(p != NULL ? &p->next : &l->head) = n;
	*(n->next != NULL ? &n->next->prev : &l->tail) = n;
}

static void
node_due(struct g3_node* n)
{
	node_unlink(n);
	n->ready = true;
	node_link(n, &sDue, sDue.tail);
}

/* n captures the binary payload sp */
static void
node_capture(struct g3_node* n, struct g3_sp* sp)
{
	n->cap = sp;
	sp->ref++;
	n->ready = sp->done;
	if (!n->ready)
		node_link(n, &sp->nodes, sp->nodes.tail);
}

struct g3_fence*
g3_fence_new(bool timeline, bool signaled, uint64 initial)
{
	struct g3_fence* f = calloc(1, sizeof(*f));
	if (f == NULL)
		return NULL;
	f->ref = 1;
	f->timeline = timeline;
	f->signaled = f->last_queued = timeline ? initial : 0;
	if (!timeline && signaled) {
		f->payload = calloc(1, sizeof(*f->payload));
		if (f->payload == NULL) {
			free(f);
			return NULL;
		}
		f->payload->ref = 1;
		f->payload->done = true;
		g3_live++;
	}
	g3_live++;
	return f;
}

void
g3_fence_get(struct g3_fence* f)
{
	f->ref++;
}

void
g3_fence_put(struct g3_fence* f)
{
	if (--f->ref > 0)
		return;
	/* no node and no pending sp is left (each holds a reference), so the queue is empty and the
	 * payload, if any, is done */
	if (f->share_id != 0 && g3_fence_freed != NULL)
		g3_fence_freed(f);
	if (f->payload != NULL)
		g3_sp_put(f->payload);
	free(f);
	g3_live--;
}

status_t
g3_sp_queue(struct g3_fence* f, uint64 point, struct g3_sp** out)
{
	if (f->timeline && point <= f->last_queued)
		return B_BAD_VALUE;
	struct g3_sp* sp = calloc(1, sizeof(*sp));
	if (sp == NULL)
		return B_NO_MEMORY;
	g3_live++;
	sp->ref = 2;	/* the queue or payload slot, and the caller */
	sp->point = f->timeline ? point : 0;
	sp->f = f;
	f->ref++;
	*out = sp;
	if (f->timeline) {
		if (f->tail != NULL)
			f->tail->next = sp;
		else
			f->head = sp;
		f->tail = sp;
		f->last_queued = point;
		return B_OK;
	}
	struct g3_sp* old = f->payload;
	f->payload = sp;
	if (old != NULL)
		g3_sp_put(old);
	for (struct g3_node* n; (n = f->nodes.head) != NULL; ) {	/* WAIT_FOR_SUBMIT nodes capture it */
		node_unlink(n);
		node_capture(n, sp);
	}
	return B_OK;
}

void
g3_sp_complete(struct g3_sp* sp)
{
	if (sp->done)
		return;
	struct g3_fence* f = sp->f;
	sp->done = true;
	sp->f = NULL;
	while (f->timeline && f->head != NULL && f->head->done) {
		struct g3_sp* h = f->head;
		f->head = h->next;
		if (f->head == NULL)
			f->tail = NULL;
		f->signaled = h->point;
		g3_sp_put(h);
	}
	struct g3_node* n;
	while ((n = sp->nodes.head) != NULL)
		node_due(n);
	while (f->timeline && (n = f->nodes.head) != NULL && n->point <= f->signaled)
		node_due(n);
	g3_fence_put(f);
	if (sDraining)
		return;
	sDraining = true;
	while ((n = sDue.head) != NULL) {	/* a callback may unregister any node, one still due too */
		node_unlink(n);
		if (n->fn != NULL)
			n->fn(n);
	}
	sDraining = false;
}

void
g3_sp_put(struct g3_sp* sp)
{
	if (--sp->ref > 0)
		return;
	if (!sp->done) {	/* a dropped signal source still signals (spec 3.3 "Submit") */
		sp->ref = 1;
		g3_sp_complete(sp);
		if (--sp->ref > 0)
			return;
	}
	if (sp->acct != NULL && --sp->acct->n == 0 && sp->acct->closed) {
		free(sp->acct);
		g3_orphans--;
	}
	free(sp);
	g3_live--;
}

bool
g3_room(const struct g3_acct* a, uint32 k)
{
	return a == NULL || k <= (uint32)(G3_CLIENT_POINTS - a->n);
}

void
g3_sp_charge(struct g3_sp* sp, struct g3_acct* a)
{
	sp->acct = a;
	if (a != NULL)
		a->n++;
}

void
g3_acct_close(struct g3_acct* a)
{
	if (a->n == 0) {
		free(a);
		return;
	}
	a->closed = true;
	g3_orphans++;
}

status_t
g3_signal_all(struct g3_acct* a, struct g3_fence* const* f, const uint64* point, uint32 n)
{
	for (uint32 i = 0; i < n; i++) {
		if (f[i]->timeline && point[i] <= f[i]->last_queued)
			return B_BAD_VALUE;
		for (uint32 j = 0; j < i; j++)
			if (f[j] == f[i])
				return B_BAD_VALUE;
	}
	if (!g3_room(a, n))
		return B_NO_MEMORY;
	for (uint32 i = 0; i < n; i++) {
		struct g3_sp* sp;
		status_t st = g3_sp_queue(f[i], point[i], &sp);
		if (st != B_OK)
			return st;	/* B_NO_MEMORY only */
		g3_sp_charge(sp, a);
		g3_sp_complete(sp);
		g3_sp_put(sp);
	}
	return B_OK;
}

status_t
g3_signal(struct g3_fence* f, uint64 point)
{
	return g3_signal_all(NULL, &f, &point, 1);
}

status_t
g3_reset(struct g3_fence* f)
{
	if (f->timeline)
		return B_BAD_VALUE;
	if (f->payload != NULL)
		g3_sp_put(f->payload);
	f->payload = NULL;
	return B_OK;
}

uint64
g3_query(const struct g3_fence* f, bool last_queued)
{
	if (f->timeline)
		return last_queued ? f->last_queued : f->signaled;
	return f->payload != NULL && (last_queued || f->payload->done);
}

status_t
g3_node_add(struct g3_node* n, struct g3_fence* f, uint64 point, bool wait_submit, g3_fn fn, void* arg)
{
	if (f->timeline ? point > f->last_queued && !wait_submit
			: point != 0 || (f->payload == NULL && !wait_submit))
		return B_BAD_VALUE;
	n->f = f;
	n->point = point;
	n->cap = NULL;
	n->fn = fn;
	n->arg = arg;
	n->list = NULL;
	f->ref++;
	if (f->payload != NULL) {
		node_capture(n, f->payload);
		return B_OK;
	}
	n->ready = f->timeline && f->signaled >= point;
	if (!n->ready) {
		struct g3_node* p = f->nodes.tail;
		for (; p != NULL && p->point > point; p = p->prev)	/* binary: every point is 0 */
			g3_visits++;
		node_link(n, &f->nodes, p);
	}
	return B_OK;
}

void
g3_node_del(struct g3_node* n)
{
	struct g3_fence* f = n->f;
	node_unlink(n);
	if (n->cap != NULL)
		g3_sp_put(n->cap);
	n->f = NULL;
	g3_fence_put(f);
}

static void
xfer_fn(struct g3_node* n)
{
	struct g3_sp* sp = n->arg;
	g3_node_del(n);
	free(n);
	g3_live--;
	g3_sp_complete(sp);
	g3_sp_put(sp);
}

status_t
g3_transfer(struct g3_acct* a, struct g3_fence* dst, uint64 dst_point, struct g3_fence* src, uint64 src_point)
{
	if (dst->timeline ? dst_point <= dst->last_queued : dst_point != 0)
		return B_BAD_VALUE;
	if (!g3_room(a, 1))
		return B_NO_MEMORY;
	struct g3_node* n = calloc(1, sizeof(*n));
	if (n == NULL)
		return B_NO_MEMORY;
	g3_live++;
	/* the source first: with dst == src (binary) the transfer must wait for the old payload, not
	 * for the one it is about to queue; no callback until dst's sp exists */
	status_t st = g3_node_add(n, src, src_point, false, NULL, NULL);
	struct g3_sp* sp = NULL;
	if (st == B_OK && (st = g3_sp_queue(dst, dst_point, &sp)) != B_OK)
		g3_node_del(n);
	if (st != B_OK) {
		free(n);
		g3_live--;
		return st;
	}
	g3_sp_charge(sp, a);
	n->fn = xfer_fn;
	n->arg = sp;
	if (n->ready)
		xfer_fn(n);
	return B_OK;
}
