/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (PTE layout and mapping rules follow Linux's gmc_v11_0.c, amdgpu_vm.h, amdgpu_vm.c and amdgpu_gem.c)
 *
 * Phase 3.4 step 6: the per-client GPU VM (gpu3d_vm.h). Bit layouts from Linux gmc_v11_0.c and
 * amdgpu_vm.h, the mapping rules from amdgpu_vm.c / amdgpu_gem.c (65e4fd94, MIT), re-expressed.
 */
#include "gpu3d_vm.h"

#include <stdlib.h>
#include <string.h>

#include "gpu3d_amdgpu.h"

#define PAGE	4096ull

uint64
gpu3d_pte(uint64 pa, uint32 flags, bool system, bool coherent)
{
	uint64 pte = (pa & GPU3D_PTE_ADDR) | GPU3D_PTE_VALID;
	uint64 mtype = GPU3D_MTYPE_NC;	/* DEFAULT, NC, RW and anything else (gmc_v11_0_get_vm_pte) */
	switch (flags & GPU3D_AMDGPU_VM_MTYPE_MASK) {
		case GPU3D_AMDGPU_VM_MTYPE_WC:	mtype = GPU3D_MTYPE_WC; break;
		case GPU3D_AMDGPU_VM_MTYPE_CC:	mtype = GPU3D_MTYPE_CC; break;
		case GPU3D_AMDGPU_VM_MTYPE_UC:	mtype = GPU3D_MTYPE_UC; break;
	}
	if (system)
		pte |= GPU3D_PTE_SYSTEM | GPU3D_PTE_SNOOPED;
	if (flags & GPU3D_AMDGPU_VM_PAGE_READABLE)
		pte |= GPU3D_PTE_READ;
	if (flags & GPU3D_AMDGPU_VM_PAGE_WRITEABLE)
		pte |= GPU3D_PTE_WRITE;
	if (flags & GPU3D_AMDGPU_VM_PAGE_EXECUTABLE)
		pte |= GPU3D_PTE_EXEC;
	if (flags & GPU3D_AMDGPU_VM_PAGE_NOALLOC)
		pte |= GPU3D_PTE_NOALLOC;
	return pte | (coherent ? GPU3D_MTYPE_UC : mtype) << 48;
}

uint64
gpu3d_pte_prt(void)
{
	return GPU3D_PTE_PRT | GPU3D_PTE_LOG | GPU3D_PTE_SYSTEM | GPU3D_PTE_SNOOPED;
}

uint64
gpu3d_pde(uint64 pa)
{
	return (pa & GPU3D_PDE_ADDR) | GPU3D_PTE_VALID;
}

status_t
gpu3d_va_check(uint64 va, uint64 size, uint64* va48)
{
	if (va % PAGE != 0 || size % PAGE != 0 || size == 0 || (va >= GPU3D_VM_HOLE_START && va < GPU3D_VM_HOLE_END))
		return B_BAD_VALUE;
	*va48 = va & 0x0000ffffffffffffull;
	return *va48 < GPU3D_VM_BOTTOM || size > GPU3D_VM_TOP || *va48 > GPU3D_VM_TOP - size ? B_NOT_ALLOWED : B_OK;
}

static uint32
idx(uint64 va, int level)	/* level 3 = PDB2 (root) .. 0 = PTB */
{
	return (uint32)(va >> (12 + 9 * level)) & 511;
}

/* the PTE slot of va; missing tables are allocated (alloc) or the answer is NULL */
static uint64*
slot(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, uint64 va, bool alloc)
{
	if (vm->root == 0) {
		if (!alloc || (vm->root = o->alloc(o->ctx)) == 0)
			return NULL;
		vm->tables++;
	}
	uint64 pa = vm->root;
	for (int l = 3; l > 0; l--) {
		volatile uint64* e = &o->table(o->ctx, pa)[idx(va, l)];
		if ((*e & GPU3D_PTE_VALID) == 0) {
			uint64 t = alloc ? o->alloc(o->ctx) : 0;
			if (t == 0)
				return NULL;
			vm->tables++;
			*e = gpu3d_pde(t);	/* after the zero fill of t (alloc) */
		}
		pa = *e & GPU3D_PDE_ADDR;
	}
	return &o->table(o->ctx, pa)[idx(va, 0)];
}

/* the PTEs of a piece's pages [from, to) (bytes inside it): its pages, or 0 */
static void
put_ptes(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, const struct gpu3d_map* m, uint64 from,
	uint64 to, bool set)
{
	for (uint64 a = from; a < to; a += PAGE) {
		volatile uint64* e = slot(o, vm, m->va + a, false);
		if (e != NULL)	/* set: gpu3d_vm_map made every table first */
			*e = set ? (m->bo != NULL ? o->pte(o->ctx, m->bo, m->off + a, m->flags) : gpu3d_pte_prt()) : 0;
	}
	vm->tlb_seq++;
}

static void
ref(const struct gpu3d_vm_ops* o, void* bo, int d)
{
	if (bo != NULL)
		o->bo_ref(o->ctx, bo, d);
}

static bool
room(struct gpu3d_vm* vm, uint32 more)
{
	if (vm->n + more > vm->max)
		return false;
	if (vm->n + more <= vm->cap)
		return true;
	uint32 c = vm->cap == 0 ? 16 : vm->cap * 2;
	while (c < vm->n + more)
		c *= 2;
	struct gpu3d_map* g = realloc(vm->map, c * sizeof(*g));
	if (g == NULL)
		return false;
	vm->map = g;
	vm->cap = c;
	return true;
}

static void
drop(struct gpu3d_vm* vm, uint32 i)
{
	vm->map[i] = vm->map[--vm->n];
}

/* the pieces that [va, end) cuts, before anything changes: one more slot if a mapping is split */
static uint32
splits(const struct gpu3d_vm* vm, uint64 va, uint64 end)
{
	for (uint32 i = 0; i < vm->n; i++)
		if (vm->map[i].va < va && vm->map[i].va + vm->map[i].size > end)
			return 1;
	return 0;
}

static void
clear(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, uint64 va, uint64 end)
{
	for (uint32 i = 0; i < vm->n; ) {
		struct gpu3d_map* m = &vm->map[i];
		uint64 me = m->va + m->size;
		if (me <= va || m->va >= end) {
			i++;
			continue;
		}
		uint64 lo = m->va > va ? m->va : va, hi = me < end ? me : end;
		put_ptes(o, vm, m, lo - m->va, hi - m->va, false);
		if (lo == m->va && hi == me) {	/* wholly inside */
			ref(o, m->bo, -1);
			drop(vm, i);
			continue;
		}
		if (lo > m->va && hi < me) {	/* a hole in the middle: the tail becomes a new piece */
			struct gpu3d_map t = { hi, me - hi, m->off + (hi - m->va), m->bo, m->flags };
			vm->map[vm->n++] = t;	/* room() made the slot */
			ref(o, m->bo, 1);
			m = &vm->map[i];
		}
		if (lo == m->va) {		/* the head went */
			m->off += hi - m->va;
			m->size = me - hi;
			m->va = hi;
		} else
			m->size = lo - m->va;	/* the tail (or the middle and tail) went */
		i++;
	}
}

status_t
gpu3d_vm_map(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, void* bo, uint64 bo_size, uint64 va48,
	uint64 off, uint64 size, uint32 flags, bool replace)
{
	uint64 end = va48 + size;
	if (off % PAGE != 0 || off + size < off || off + size > bo_size)
		return B_BAD_VALUE;
	for (uint32 i = 0; !replace && i < vm->n; i++)
		if (vm->map[i].va < end && vm->map[i].va + vm->map[i].size > va48)
			return B_BAD_VALUE;	/* amdgpu_vm_bo_map: "conflict" */
	if (!room(vm, 1 + (replace ? splits(vm, va48, end) : 0)))
		return B_NO_MEMORY;
	/* every table of the range before any change, so the PTE writes cannot fail */
	for (uint64 a = va48; a < end; a = (a | 0x1fffffull) + 1)
		if (slot(o, vm, a, true) == NULL)
			return B_NO_MEMORY;
	if (replace)
		clear(o, vm, va48, end);
	struct gpu3d_map m = { va48, size, off, bo, flags };
	vm->map[vm->n++] = m;
	ref(o, bo, 1);
	put_ptes(o, vm, &m, 0, size, true);
	return B_OK;
}

status_t
gpu3d_vm_unmap(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, void* bo, uint64 va48)
{
	for (uint32 i = 0; i < vm->n; i++)
		if (vm->map[i].va == va48 && vm->map[i].bo == bo) {
			clear(o, vm, va48, va48 + vm->map[i].size);
			return B_OK;
		}
	return B_BAD_VALUE;
}

status_t
gpu3d_vm_clear(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, uint64 va48, uint64 size)
{
	if (!room(vm, splits(vm, va48, va48 + size)))
		return B_NO_MEMORY;
	clear(o, vm, va48, va48 + size);
	return B_OK;
}

const struct gpu3d_map*
gpu3d_vm_find(const struct gpu3d_vm* vm, uint64 va48)
{
	for (uint32 i = 0; i < vm->n; i++)
		if (va48 >= vm->map[i].va && va48 - vm->map[i].va < vm->map[i].size)
			return &vm->map[i];
	return NULL;
}

static void
free_tables(const struct gpu3d_vm_ops* o, uint64 pa, int level)
{
	if (level > 0)
		for (uint32 i = 0; i < 512; i++) {
			uint64 e = o->table(o->ctx, pa)[i];
			if (e & GPU3D_PTE_VALID)
				free_tables(o, e & GPU3D_PDE_ADDR, level - 1);
		}
	o->free(o->ctx, pa);
}

void
gpu3d_vm_fini(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm)
{
	for (uint32 i = 0; i < vm->n; i++)
		ref(o, vm->map[i].bo, -1);
	if (vm->root != 0)
		free_tables(o, vm->root, 3);
	free(vm->map);
	vm->map = NULL;
	vm->n = vm->cap = vm->tables = 0;
	vm->root = 0;
}

bool
gpu3d_pt_walk(const struct gpu3d_vm_ops* o, uint64 root, uint64 va48, uint64* pte, uint64* pa)
{
	uint64 t = root;
	*pte = 0;
	for (int l = 3; l >= 0 && t != 0; l--) {
		uint64 e = o->table(o->ctx, t)[idx(va48, l)];
		if ((e & GPU3D_PTE_VALID) == 0) {
			*pte = l == 0 ? e : 0;
			return false;
		}
		if (l == 0) {
			*pte = e;
			*pa = (e & GPU3D_PTE_ADDR) | (va48 & (PAGE - 1));
			return true;
		}
		t = e & GPU3D_PDE_ADDR;
	}
	return false;
}

uint32
gpu3d_vmid_get(struct gpu3d_vmids* m, void* owner, uint32 cur, bool* bind)
{
	uint32 v = cur;
	*bind = v == 0 || v > 15 || m->owner[v] != owner;
	if (*bind) {
		v = 0;
		for (uint32 i = 1; i < 16 && v == 0; i++)
			if (m->owner[i] == NULL && (m->stuck & 1u << i) == 0)
				v = i;
		bool none_free = v == 0;
		for (uint32 i = 1; i < 16 && none_free; i++)	/* all bound: the least recently used one */
			if ((m->stuck & 1u << i) == 0 && (v == 0 || m->used[i] < m->used[v]))
				v = i;
		if (v == 0)
			return 0;
		m->owner[v] = owner;
	}
	m->used[v] = ++m->clock;
	return v;
}

void
gpu3d_vmid_put(struct gpu3d_vmids* m, void* owner, uint32 cur)
{
	if (cur >= 1 && cur <= 15 && m->owner[cur] == owner && (m->stuck & 1u << cur) == 0)
		m->owner[cur] = NULL;
}
