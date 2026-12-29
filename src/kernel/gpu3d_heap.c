/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * Phase 3.4 step 5: the 3D heap page bitmap (gpu3d_heap.h).
 */
#include "gpu3d_heap.h"

#include <stdlib.h>

/* the first page in [i, end) whose bit equals used, else end */
static uint32
find(const struct gpu3d_heap* h, uint32 i, uint32 end, bool used)
{
	while (i < end) {
		uint64 w = h->bits[i / 64] ^ (used ? 0 : ~0ull);
		w &= ~0ull << (i % 64);
		if (w != 0) {
			uint32 j = (i & ~63u) + (uint32)__builtin_ctzll(w);
			return j < end ? j : end;
		}
		i = (i & ~63u) + 64;
	}
	return end;
}

static void
mark(struct gpu3d_heap* h, uint32 i, uint32 n, bool used)
{
	for (uint32 k = i; k < i + n; k++)
		h->bits[k / 64] = used ? h->bits[k / 64] | 1ull << (k % 64) : h->bits[k / 64] & ~(1ull << (k % 64));
}

bool
gpu3d_heap_init(struct gpu3d_heap* h, uint32 pages)
{
	h->bits = calloc((pages + 63) / 64, sizeof(uint64));
	h->pages = h->bits != NULL ? pages : 0;
	h->used = 0;
	return h->bits != NULL;
}

void
gpu3d_heap_fini(struct gpu3d_heap* h)
{
	free(h->bits);
	h->bits = NULL;
	h->pages = h->used = 0;
}

int64
gpu3d_heap_alloc(struct gpu3d_heap* h, uint32 n, uint32 align)
{
	if (n == 0 || n > h->pages || align == 0 || (align & (align - 1)) != 0)
		return -1;
	uint32 i = 0;
	for (;;) {
		i = find(h, i, h->pages, false);
		i = (uint32)(((uint64)i + align - 1) & ~(uint64)(align - 1));
		if ((uint64)i + n > h->pages)
			return -1;
		uint32 u = find(h, i, i + n, true);
		if (u == i + n) {
			mark(h, i, n, true);
			h->used += n;
			return i;
		}
		i = u;	/* past the used page that broke the run */
	}
}

bool
gpu3d_heap_free(struct gpu3d_heap* h, uint32 first, uint32 n)
{
	if (n == 0 || (uint64)first + n > h->pages || find(h, first, first + n, false) != first + n)
		return false;
	mark(h, first, n, false);
	h->used -= n;
	return true;
}

bool
g3_charge_get(struct g3_charge** list, const void* owner, uint64 size, uint64* used, uint64 cap)
{
	struct g3_charge* k = *list;
	while (k != NULL && k->owner != owner)
		k = k->next;
	if (k == NULL) {
		if (*used + size < *used || *used + size > cap || (k = malloc(sizeof(*k))) == NULL)
			return false;
		*k = (struct g3_charge){ *list, owner, 0 };
		*list = k;
		*used += size;
	}
	k->n++;
	return true;
}

void
g3_charge_put(struct g3_charge** list, const void* owner, uint64 size, uint64* used)
{
	struct g3_charge** p = list;
	while (*p != NULL && (*p)->owner != owner)
		p = &(*p)->next;
	if (*p == NULL)
		return;
	if (--(*p)->n == 0) {
		struct g3_charge* k = *p;
		*p = k->next;
		free(k);
		*used -= size;
	}
}

bool
g3_fits(uint64 used, uint64 size, uint64 cap)
{
	return used <= cap && size <= cap - used;
}

int64
g3_pool_get(struct gpu3d_heap* h, int32* own, int32 owner, uint32 max)
{
	uint32 n = 0;
	for (uint32 i = 0; i < h->pages; i++)
		n += own[i] == owner;
	int64 p = n < max ? gpu3d_heap_alloc(h, 1, 1) : -1;
	if (p >= 0)
		own[p] = owner;
	return p;
}

void
g3_pool_put(struct gpu3d_heap* h, int32* own, uint32 page)
{
	own[page] = 0;
	gpu3d_heap_free(h, page, 1);
}

int32
g3_slot_get(struct g3_slots* s)
{
	if (s->full == ~0ull)
		return -1;
	uint32 w = (uint32)__builtin_ctzll(~s->full), b = (uint32)__builtin_ctzll(~s->used[w]);
	s->used[w] |= 1ull << b;
	if (s->used[w] == ~0ull)
		s->full |= 1ull << w;
	return (int32)(w * 64 + b);
}

void
g3_slot_put(struct g3_slots* s, uint32 i)
{
	s->used[i / 64] &= ~(1ull << (i % 64));
	s->full &= ~(1ull << (i / 64));
}
