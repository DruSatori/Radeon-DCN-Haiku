/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 * Copyright Advanced Micro Devices, Inc. (PTE layout and VM geometry follow Linux's gmc_v11_0.c and amdgpu_vm.h)
 *
 * Phase 3.4 step 6 (docs/3D-KERNEL-INTERFACE.md 4.1 VA_OP, 6.3, D3, D12): the per-client GPU VM,
 * portable C (gpu3d_dev.c under the client's bo_lock; the host self-test). Linux's GC 11 geometry
 * (amdgpu_vm_adjust_size(256 TiB, 9, 3, 48), gmc_v11_0.c:795): 48-bit VA, three directory levels
 * (PDB2, PDB1, PDB0) and the page-table level, 512 entries of 8 bytes per 4 KiB table. The PTE/PDE
 * encoder, the table walk (set and a decoding walker), the VA mapping list with Linux's map / unmap /
 * clear / replace rules (amdgpu_vm.c:1829-2100), the VA range check of amdgpu_gem_va_ioctl
 * (amdgpu_gem.c:864-910) and the VMID manager. Table memory, BO pages and BO references are the
 * caller's (gpu3d_vm_ops).
 */
#ifndef RDCN_GPU3D_VM_H
#define RDCN_GPU3D_VM_H

#include "dcn_backend.h"

#define GPU3D_VM_MAX_PFN	(1ull << 36)		/* 48-bit VA in 4 KiB pages */
#define GPU3D_VM_BOTTOM		0x10000ull		/* AMDGPU_VA_RESERVED_BOTTOM */
/* AMDGPU_VA_RESERVED_TOP (trap 64 KiB + seq64 2 MiB + CSA 2 MiB, amdgpu_vm.h:171-184) */
#define GPU3D_VM_TOP		((GPU3D_VM_MAX_PFN << 12) - 0x410000ull)	/* end of the usable range */
/* step 7: the kernel's VMID-restore IB page (gpu3d_ring.h gpu3d_vmid_restore_ib), the first page of the
 * reserved top (AMDGPU_VA_RESERVED_TOP's trap area), which gpu3d_va_check refuses to every VA_OP */
#define GPU3D_RESTORE_VA	GPU3D_VM_TOP
#define GPU3D_VM_HOLE_START	0x0000800000000000ull	/* AMDGPU_GMC_HOLE_START/END for 4 levels */
#define GPU3D_VM_HOLE_END	0xffff800000000000ull

/* PTE (gmc_v11_0.c:418-447, amdgpu_vm.h:57-84): 0 valid, 1 system, 2 snooped, 4 exec, 5 read,
 * 6 write, 47:12 address, 50:48 MTYPE, 51 PRT, 55 LOG, 58 NOALLOC. PDE: 0 valid, 47:6 address. */
#define GPU3D_PTE_VALID		(1ull << 0)
#define GPU3D_PTE_SYSTEM	(1ull << 1)
#define GPU3D_PTE_SNOOPED	(1ull << 2)
#define GPU3D_PTE_EXEC		(1ull << 4)
#define GPU3D_PTE_READ		(1ull << 5)
#define GPU3D_PTE_WRITE		(1ull << 6)
#define GPU3D_PTE_ADDR		0x0000fffffffff000ull
#define GPU3D_PTE_PRT		(1ull << 51)
#define GPU3D_PTE_LOG		(1ull << 55)
#define GPU3D_PTE_NOALLOC	(1ull << 58)
#define GPU3D_PDE_ADDR		0x0000ffffffffffc0ull
#define GPU3D_MTYPE_NC		0ull	/* soc21_enum.h */
#define GPU3D_MTYPE_WC		1ull
#define GPU3D_MTYPE_CC		2ull
#define GPU3D_MTYPE_UC		3ull

/* the PTE of the page at physical address pa (device pages: the FB_OFFSET alias, amdgpu_vm.c:1362)
 * for VA_OP flags (GPU3D_AMDGPU_VM_PAGE_*, as gmc_v11_0_get_vm_pte), system: SYSTEM | SNOOPED
 * (cached pages, amdgpu_ttm.c), coherent: MTYPE UC whatever was asked */
uint64 gpu3d_pte(uint64 pa, uint32 flags, bool system, bool coherent);
/* a PRT page: invalid, SYSTEM | SNOOPED | PRT | LOG (gmc_v11_0.c:490-497) */
uint64 gpu3d_pte_prt(void);
/* a directory entry for the table at physical address pa: VRAM tables are not SYSTEM (L2) */
uint64 gpu3d_pde(uint64 pa);

/* VA_OP's range rules: va, size page aligned, size > 0; a canonical va outside the hole, masked to
 * 48 bits in *va48 (B_BAD_VALUE otherwise); [va48, va48 + size) inside [BOTTOM, TOP) (B_NOT_ALLOWED,
 * spec 6.3 "reserved VAs") */
status_t gpu3d_va_check(uint64 va, uint64 size, uint64* va48);

struct gpu3d_vm_ops {
	uint64* (*table)(void* ctx, uint64 pa);	/* the CPU view of the table at pa */
	uint64 (*alloc)(void* ctx);		/* a zeroed table's physical address, 0: none */
	void (*free)(void* ctx, uint64 pa);
	uint64 (*pte)(void* ctx, void* bo, uint64 off, uint32 flags);	/* bo's page at off; bo NULL: PRT */
	void (*bo_ref)(void* ctx, void* bo, int delta);	/* one reference per mapping piece */
	void* ctx;
};

struct gpu3d_map {
	uint64 va, size, off;	/* 48-bit va, bytes, offset in the BO */
	void* bo;		/* NULL: PRT */
	uint32 flags;
};

struct gpu3d_vm {
	uint64 root;		/* PDB2 table, 0: none yet */
	struct gpu3d_map* map;	/* shortcut: an unsorted array (linear lookups); an interval tree when
				 * clients keep thousands of mappings */
	uint32 n, cap, max;	/* max: mapping pieces allowed */
	uint32 tables;		/* tables held (root included) */
	uint64 tlb_seq;		/* bumped by every PTE change */
	uint32 vmid;		/* the caller's last VMID (gpu3d_vmid_get) */
};

/* MAP (replace false: B_BAD_VALUE if the range overlaps a mapping) or REPLACE (the range is cleared
 * first): bo's [off, off + size) at va48 (already gpu3d_va_check'ed); off page aligned, off + size <=
 * bo_size. Nothing changes on failure (B_NO_MEMORY: tables or mapping slots); new tables stay. */
status_t gpu3d_vm_map(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, void* bo, uint64 bo_size,
	uint64 va48, uint64 off, uint64 size, uint32 flags, bool replace);
/* UNMAP: the mapping of bo that starts at va48; B_BAD_VALUE if there is none */
status_t gpu3d_vm_unmap(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, void* bo, uint64 va48);
/* CLEAR: every mapping piece inside [va48, va48 + size); partly covered mappings are cut (a middle
 * cut splits one in two). B_NO_MEMORY only when a split finds no slot (nothing changed). */
status_t gpu3d_vm_clear(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm, uint64 va48, uint64 size);
/* the mapping covering va48, or NULL */
const struct gpu3d_map* gpu3d_vm_find(const struct gpu3d_vm* vm, uint64 va48);
/* every mapping and every table */
void gpu3d_vm_fini(const struct gpu3d_vm_ops* o, struct gpu3d_vm* vm);
/* the hardware's walk from root (PDE valid bits, then the PTE): true and *pa when the PTE is valid;
 * *pte the final entry (0: a directory entry was invalid) */
bool gpu3d_pt_walk(const struct gpu3d_vm_ops* o, uint64 root, uint64 va48, uint64* pte, uint64* pa);

/* VMIDs 1-15 (D12: all to graphics; VMID 0 is the kernel's). get: owner's VMID for its next job, cur
 * if it still holds it, else a free one, else the least recently used one (taken from its owner);
 * *bind: newly bound (the job writes the PT base and flushes first). Step 7: a VMID in stuck (bit n)
 * belongs to a job that timed out and may still run: it is never handed out, stolen or put; get
 * returns 0 when every other VMID is stuck. */
struct gpu3d_vmids {
	void* owner[16];
	uint64 used[16];
	uint64 clock;
	uint32 stuck;
};
uint32 gpu3d_vmid_get(struct gpu3d_vmids* m, void* owner, uint32 cur, bool* bind);
void gpu3d_vmid_put(struct gpu3d_vmids* m, void* owner, uint32 cur);

#endif	/* RDCN_GPU3D_VM_H */
