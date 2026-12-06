# Step 13 plan: a user compute queue on GC 11.0.1 (Phoenix 780M)

Status: **C0-C6 done** on haiku780 (`ee84c0d`, `436099f`, `c9881a6`, `a06188f`, `de7bdba`, `122594b`; package 0.3.0-23); C7 (MES) is not planned. Option (a) was built: a kernel-managed compute ring on MEC ME1 pipe 0 queue 0, register-loaded HQD, CPU wptr kick, no doorbell, no MES. User compute is behind the driver setting `gpu3d_user_compute`, **off by default** (user decision 2026-12-05). Sections 0-5 are the plan as written, before the results; where the results contradict them, section 6.1 says so. Branch `3d-phase-3.0`, written after step 12 B5 (`614e4d6`).

Tags: **[F]** fact read in code or doc (citation given), **[I]** inference from facts, **[?]** unknown, needs the box.
Linux citations are in the pinned tree (`~/m3d/linux/drivers/gpu/drm/amd/...`, paths below are relative to `amdgpu/` unless
they start with `amdkfd/` or `include/`). Repo citations are `file:line` at HEAD. Mesa 26.3.1 sources are **not** in this
checkout or in `~/m3d`, so the RADV statements in section 2 come from memory of Mesa and are marked [I] until checked
against the extracted tarball. (`amdgpu_kms.c` lines in this tree are about 30 higher than the ones `gpu3d_info.c`
cites; the content is the same.)

## 0. Summary

* Linux has **no** non-MES path for gfx11 compute. `amdgpu_discovery.c:3321-3345` sets `enable_mes` and `enable_mes_kiq`
  for GC 11.0.1 unconditionally; there is no module parameter that clears them (`amdgpu_drv.c` only has `uni_mes`, which is
  gfx12-only). [F] Compute queues (KCQ) are never programmed by registers in gfx11: `gfx_v11_0_kcq_init_queue`
  (`gfx_v11_0.c:4676-4703`) only fills the MQD, and the HQD is then loaded by MES `ADD_QUEUE` with `map_legacy_kq=1`
  (`amdgpu_gfx.c:698-735`, `mes_v11_0.c:812-835`), or by KIQ `MAP_QUEUES` on older MES firmware (`amdgpu_gfx.c:737-799`). [F]
* The register primitives for a direct HQD load do exist in Linux and are used by KFD's no-HWS mode:
  `hqd_load_v11` (`amdgpu_amdkfd_gfx_v11.c:165-257`; `amdkfd/kfd_device_queue_manager.c:3422-3458` keeps
  `KFD_SCHED_POLICY_NO_HWS` selectable by `sched_policy` for every asic but Hawaii/Tonga's forced use). Linux does not run
  this combination on 11.0.1 (MES owns the HQDs there). [F for the code, ? for the behaviour on Phoenix]
* Our CP is already half-way there: the gfx ring runs with MES halted, and the MEC (ME1) is already unhalted
  (`gfx.c:1086-1091`, `CP_MEC_CNTL` bit 30 cleared). [F]
* **Recommendation:** option (a), a kernel-managed compute ring on MEC ME1 pipe 0 queue 0 by direct HQD programming, wptr
  by CPU register write (or wptr polling), no doorbell, no MES. It reuses the whole v1 model (per-client VM, kernel
  scheduler, `SUBMIT`, fences, L1 recovery). MES (option b) is a separate, much larger step that only buys user-mode queues,
  which are out of scope. Gate the work behind a one-hour experiment (C1) because the one unknown that can kill (a) is
  whether the F32 MEC firmware runs an HQD that no MES/KIQ mapped. [I]
* Be honest about the value: RADV meta shaders and apps already dispatch compute on gfx ring 0 (`docs/3D-MESA-BACKEND-PLAN.md`
  B2/B5). A compute queue adds the async-compute queue family and nothing else. D16 asks whether to do it now.

## 1. Options on the kernel side

### 1.1 Option (a): kernel-managed compute ring, register path

What Linux gives us to copy (all [F]):

| Piece | Linux |
|---|---|
| Topology for 11.0.1: 1 MEC, 4 pipes, 4 queues per pipe; gfx 2 pipes x 2 queues (F32) | `gfx_v11_0.c:1660-1681` |
| Ring index to (me, pipe, queue): `me = mec + 1`, so compute is **ME 1** | `gfx_v11_0.c:1234-1262` (`gfx_v11_0_compute_ring_init`) |
| MQD fill (`v11_compute_mqd`: header `0xC0310800`, EOP base/size, PQ base/control, rptr-report and wptr-poll addresses, `CP_HQD_VMID` 0, persistent state, quantum); kernel queue sets `PRIV_STATE` and `KMD_QUEUE` in `CP_HQD_PQ_CONTROL`; `use_doorbell` false clears `DOORBELL_EN` | `gfx_v11_0.c:4382-4525` |
| EOP buffer 2048 bytes per queue (`GFX11_MEC_HPD_SIZE`) | `gfx_v11_0.c:55` |
| Register load of an MQD into the selected HQD (GRBM select me/pipe/queue, write `CP_MQD_BASE_ADDR` .. `CP_HQD_PQ_WPTR_HI`, doorbell control, one-shot wptr poll via `CP_HQD_PQ_WPTR_POLL_ADDR` + `CP_PQ_WPTR_POLL_CNTL1` queue mask, `CP_HQD_EOP_RPTR.INIT_FETCHER`, `CP_HQD_ACTIVE`=1) | `amdgpu_amdkfd_gfx_v11.c:165-257` (KFD); `gfx_v11_0_kiq_init_register` `gfx_v11_0.c:4527-4600` (KIQ when `!enable_mes_kiq`, a path 11.0.1 never takes) |
| `CP_MEC_CNTL` unhalt: `MEC_ME1_HALT`=0; `MEC_ME2_HALT` only when not MES-KIQ; 50 us | `gfx_v11_0.c:3935-3978` (F32 branch; the repo says the 11.0.1 MEC image is F32/v1.0, `3D-BRINGUP-SEQUENCE.md` finding 4) |
| Compute IB packet: `INDIRECT_BUFFER` with `VMID << 24` in the control word, as gfx | `gfx_v11_0.c:6077-6105` |
| Ring funcs: no PFP; `emit_vm_flush`, `emit_fence` (RELEASE_MEM), `emit_mem_sync` (ACQUIRE_MEM), `emit_hdp_flush`, no CE/`CONTEXT_CONTROL` | `gfx_v11_0.c:7183-7222` |
| Register-only reset of one MEC pipe (`CP_MEC_CNTL.MEC_ME1_PIPEn_RESET` pulse, `CP_HQD_ACTIVE`=0 and `CP_HQD_DEQUEUE_REQUEST`=0 for each queue of the pipe, under RLC safe mode) | `mes_v11_0.c:552-690` (called from the MES reset path, but pure MMIO) |

What Linux does **not** give us: a compute `set_wptr` without a doorbell. `gfx_v11_0_ring_set_wptr_compute`
(`gfx_v11_0.c:6012-6023`) only writes the doorbell and warns "requires doorbell" otherwise. [F] So the kick needs one of:

1. **CPU write of `CP_HQD_PQ_WPTR_LO/HI` with the queue selected** (`GRBM_GFX_CNTL` me/pipe/queue). Register values for the
   byte offsets: `CP_HQD_PQ_WPTR_LO` dword 0x1fdf = BAR5 0xc8fc (D from `gc_11_0_0_offset.h:4712`; BASE_IDX 0 base 0x4980 as for
   `CP_HQD_ACTIVE` 0x1fab = 0xc82c in `gfx_ring.h:154`). [I that the MEC takes a CPU wptr write with doorbell disabled;
   older gens did, no gfx11 evidence]
2. **wptr polling** from write-back memory: `CP_PQ_WPTR_POLL_CNTL` (dword 0x1e23, BAR5 0xc20c, D) fields PERIOD [7:0],
   POLL_ACTIVE, EN [31], and `CP_PQ_WPTR_POLL_CNTL1.QUEUE_MASK` (0x1e24; `gc_11_0_0_sh_mask.h:15743-15753`), with
   `CP_HQD_PQ_WPTR_POLL_ADDR` in the MQD (`gfx_v11_0.c:4455-4457`, "only used if CP_PQ_WPTR_POLL_CNTL.EN=1"). Linux always
   clears EN (`gfx_v11_0.c:4540`) and only fires the one-shot poll in KFD. [I; periodic polling on gfx11 MEC is untested by Linux]
3. **Doorbell** (section 3): the only path Linux exercises. Needs the doorbell BAR.

Does Phoenix firmware allow it? **[?]** Unknown and decisive. Evidence for: MEC ME1 already runs here; the gfx ring runs with
MES halted (the same "the firmware does not require MES for registers-programmed queues" property for the gfx half, step 7, the
only caveat being the MQD base address that `gfx.c:1032-1050` had to set); KFD keeps the code. Evidence against: Linux never
runs 11.0.1 without MES; MES may be the component that gives the MEC its "queue is mapped" state (e.g. `RLC_CP_SCHEDULERS`,
`CP_PQ_STATUS`, which `kiq_init_register` writes at `gfx_v11_0.c:4590`, `4598`). Mitigation: experiment first (step C1).

Fallback inside (a), **(a2)**: program one KIQ queue by registers (Linux's own non-MES KIQ code, `gfx_v11_0_kiq_init_queue`
`4637-4674`, with `RLC_CP_SCHEDULERS` `gfx_v11_0.c` kiq_setting and a doorbell), then `SET_RESOURCES` + `MAP_QUEUES` on it
(`amdgpu_gfx.c:737-799`, `gfx11_kiq_map_queues` `gfx_v11_0.c:389-424`). Costs the doorbell BAR and a second ring. Only if C1
shows the raw HQD does not run.

### 1.2 Option (b): MES-managed queues

What it takes, all [F] unless noted (`mes_v11_0.c`, `amdgpu_mes.c`, `3D-BRINGUP-SEQUENCE.md` 9.7):

* Firmware: `gc_11_0_1_mes_2.bin` (sched pipe), `gc_11_0_1_mes1.bin` (KIQ pipe) are already loaded by PSP autoload
  (`3D-BRINGUP-SEQUENCE.md:211-236`). The driver starts them: `mes_v11_0_enable` (`mes_v11_0.c:1393-1455`: `CP_MES_CNTL` reset
  then active, `CP_MES_PRGRM_CNTR_START` per pipe with `GRBM_GFX_CNTL` me=3), `RLC_CP_SCHEDULERS`, KIQ MQD and HQD registers
  (`1554-1718`), `MAP_QUEUES` of the scheduler on the KIQ ring, ring test (`2016-2069`).
* **Doorbells are mandatory**: the MES rings have no register wptr (`mes_v11_0.c:80-92` warns "requires doorbell").
* Then `SET_HW_RSRC` (`1073-1146`: per-pipe `gfx_hqd_mask`, `compute_hqd_mask`, `sdma_hqd_mask`, VMID masks, `gc_base`,
  `mmhub_base`, `osssys_base` 5 dwords each, the sched-context and query fence write-back addresses), `SET_HW_RSRC_1` if
  version >= 0x52, `QUERY_SCHEDULER_STATUS`; each API packet polled for up to 2100 ms (`176-324`). Legacy queue map needs
  scheduler firmware >= 0x47 (`2053-2056`); the installed version is **[?]**, read it from `CP_MES_GP3_LO` (`1367-1390`).
* Queue add: `ADD_QUEUE` (`326-384`) carries `process_id`, `page_table_base_addr` (the VM's root PD, as in
  `mes_userqueue.c:146`), `process_va_start/end`, `process_context_addr`, `gang_context_addr`, quanta, priority, doorbell
  offset, `mqd_addr`, `wptr_addr`, and `vm_context_cntl` (the GFXHUB `GCVM_CONTEXTn_CNTL` value). Process and gang context
  pages (`amdgpu_mes.c:1058-1147`, `mes_userqueue.c:313-358`). `REMOVE_QUEUE` `386-411`; suspend/resume gang `875-915`.
* **VMIDs.** MES hands out VMIDs itself from `vmid_mask_gfxhub`, the pool at or above `first_kfd_vmid`
  (`amdgpu_ids.c:650-663`); Linux sets `first_kfd_vmid = 8` (`gmc_v11_0.c:857`), so kernel gfx jobs get VMIDs 1-7 and MES
  queues 8-15. D12 (all 15 VMIDs to graphics, `3D-KERNEL-INTERFACE.md` section 9) would have to be revised, the 16-entry owner
  tables in `gpu3d_dev.c` split, and **we must stop writing `GCVM_CONTEXT8..15`** (MES programs the base and CNTL per
  scheduled queue [I from the `vm_context_cntl` field in ADD_QUEUE]).
* Coexistence with our gfx ring 0 [?]: MES believes it owns the gfx HQDs not masked off; Linux masks the kernel gfx queues it
  mapped itself (`amdgpu_mes.c:92-102`, `111-120`). Ours is mapped by nobody, so `gfx_hqd_mask` must exclude pipe 0/1 queue 0
  and we must hope MES never preempts/unmaps the gfx pipe. Untested; this is the main correctness risk of (b).
* Recovery: MES per-queue reset (`mes_v11_0_reset_hw_queue` `1169`, `amdgpu_mes_reset_legacy_queue` `amdgpu_mes.c:429-461`,
  `detect_and_reset_hung_queues` `1214`) or the MMIO pipe reset above.
* Run-time register gate: `CP_MES_*`, `RLC_CP_SCHEDULERS`, KIQ HQD set, `CP_*_DOORBELL_RANGE`, NBIO doorbell and SMN ranges.

### 1.3 Comparison

| | (a) register compute ring | (b) MES |
|---|---|---|
| New firmware start | none (MEC ME1 already unhalted) | MES sched + KIQ pipes (new bring-up, 3 firmware-visible stages) |
| Doorbell BAR | not needed if wptr by CPU or poll | required |
| New register classes | `GRBM_GFX_CNTL` me/pipe/queue select, `CP_MQD_*`, `CP_HQD_*`, `CP_PQ_WPTR_POLL_*`, VM invalidate engine 2 | all of (a) plus MES, RLC scheduler, doorbell ranges, NBIO |
| Interaction with gfx ring 0 | shares the CP; one bank-select lock needed; reset scope is a design choice | MES arbitrates gfx pipe and owns VMIDs 8-15 [?] |
| VMID handling | same as gfx: the kernel binds PT base in the ring frame, IB carries `VMID << 24` ([I], Linux KCQ does exactly this) | MES binds per `page_table_base_addr`; D12 changes |
| Hang recovery | CP soft reset (already includes CPC, `gfx.c:1796-1801`) or MEC pipe reset (`mes_v11_0.c:565-690`) | MES queue reset; MES itself can hang (2100 ms timeouts) |
| User queues (out of scope) | no | yes, the only way |
| Size, rough | 600-900 lines kernel, small Mesa change | several thousand lines plus a state machine for MES API, process/gang contexts |
| Risk | one binary unknown (does MEC run an unmapped HQD) | many unknowns, none cheap to test in isolation |

## 2. What RADV needs

**[I from Mesa 26.3.1, to verify in the tarball before C5.]**

1. `ac_query_gpu_info` sets `info->ip[AMD_IP_COMPUTE].num_queues` from the popcount of `available_rings` of
   `AMDGPU_INFO_HW_IP_INFO(AMDGPU_HW_IP_COMPUTE)` (the Linux answer counts ready, user-submittable compute rings:
   `amdgpu_kms.c:470-475`; ib alignments 32, `:482-483`). Today `gpu3d_info.c:327` answers `available_rings = (ip == GFX)`,
   so COMPUTE is 0 and `mesa/.../tests/ac_info_probe.c:283` asserts exactly that. [F]
2. RADV adds queue family 1 (`VK_QUEUE_COMPUTE_BIT | TRANSFER`) when `num_queues > 0` and `RADV_DEBUG=nocompute` is not set
   (`radv_physical_device.c`, the queue-family table). With 0 it exposes only the graphics family (which has compute) plus
   transfer if SDMA is enabled. Nothing is broken today. [I]
3. `ac_haiku_cs.c` needs **no ring mapping change**: it takes `ib->ip_type` and `ib->ring` from the chunk and passes them as
   `s.engine`/`s.ring` unchanged (`ac_haiku_cs.c:211-217`), and `AMDGPU_HW_IP_COMPUTE` = 1 = `GPU3D_ENGINE_COMPUTE`
   (`gpu3d.h:60`). The queue timeline cache and `CONTEXT_GET_FENCE` are already keyed by `(ctx, ip, ring)`
   (`ac_haiku_cs.c:73-110`). [F]
4. Kernel interface: **already reserved, nothing new in the ABI.** `GPU3D_ENGINE_COMPUTE` exists; the IB chunk is engine-generic
   (`gpu3d_amdgpu.h:78`). The places that refuse it today, to flip: `gpu3d_submit.c:19-20` (B_UNSUPPORTED), `gpu3d_dev.c:2186-2190`
   (`CONTEXT_GET_FENCE`), `gpu3d_dev.c:277` `eng_of()` (**would map COMPUTE to gfx**, must become a real third engine,
   `E_N` and `kEngName` at `:238-239`), `gpu3d_dev.c:2761` `engine_mask`, `gpu3d_info.c:327` `available_rings`. IB alignment 32
   (`G3S_IB_ALIGN`, check it equals 32). `GPU3D_AMDGPU_API_VERSION` and `gpu3d_info.engine_mask` are the feature signal; if the mask
   change is not enough for old userland, a `GPU3D_FEAT_` bit is optional (D18).
5. `AMDGPU_INFO_HW_IP_COUNT` for COMPUTE already answers 1 (`gpu3d_info.c:338-345`). `DEV_INFO` has nothing compute-specific
   (`userq_ip_mask` stays 0).
6. Packet differences RADV already handles per queue (its compute queue builds its own preambles with `SET_SH_REG` and no
   `CONTEXT_CONTROL`); the kernel frame must not emit gfx-only packets on the MEC ring: no `PFP_SYNC_ME`, no `CONTEXT_CONTROL`;
   `ACQUIRE_MEM`, `WAIT_REG_MEM`, `WRITE_DATA`, `RELEASE_MEM` exist on the MEC (Linux compute ring emits them,
   `gfx_v11_0.c:7183-7222`). The v1 frame builder `gpu3d_gfx_vmjob` (`gpu3d_ring.c:105-141`) needs a compute variant. [I]

## 3. Doorbells

* **Needed for (a)?** No, if the kick is a CPU wptr write or wptr polling (section 1.1). Needed for (a2) and (b). [F for
  Linux's dependence, I for (a)]
* Linux: the doorbell BAR is PCI **BAR 2** (`amdgpu_doorbell_mgr.c:204-215`, `amdgpu_doorbell_init`); size min(BAR, `max_assignment`+1),
  plus 0x400 dwords for Vega and later (`:226-227`). Indices for soc21 (`soc21.c:484-516`): KIQ, MEC rings, user queues,
  GFX ring 0 `0x8b`, MES ring 0/1 `0xb`/`0xc`, SDMA 0x100, IH 0x178 (`3D-BRINGUP-SEQUENCE.md:100`), values stored `<< 1`.
* NBIO: `nbio_v7_7_enable_doorbell_aperture` sets `RCC_DEV0_EPF0_0_RCC_DOORBELL_APER_EN.BIF_DOORBELL_APER_EN` (`nbio_v7_7.c:107-117`),
  called from `soc21_common_hw_init` (`soc21.c:982`); the self-ring aperture `nbio_v7_7.c:119-143` from `late_init` (`soc21.c:952`);
  per-engine ranges (`nbio_v7_7_sdma_doorbell_range`, `ih_doorbell_range`); CP ranges `CP_RB_DOORBELL_RANGE_*`,
  `CP_MEC_DOORBELL_RANGE_*` (`gfx_v11_0_cp_set_doorbell_range` `gfx_v11_0.c:4175-4188`; **we already write both at S7**,
  `gfx.c:1008-1013`, with the MEC range 0 .. `0x8a * 2 << 2`). [F]
* Repo state: the bring-up survey lists BAR5 only; whether the doorbell BAR exists and can be mapped on Haiku is open
  (`3D-BRINGUP-SEQUENCE.md:426`, "Is the doorbell BAR (usually BAR2) present and mappable"). There is no doorbell code in
  `src/kernel` besides the IH/SDMA register-path "off" writes. [F] Step C0 closes this question regardless of the chosen option.
* Kernel interface: **nothing is exposed to userland in v1.** Doorbell pages are kernel-only (section 7.2 item 1 of
  `3D-KERNEL-INTERFACE.md` already lists "the doorbell BAR" among never-mappable memory). A future user-queue interface would
  need a per-queue doorbell page mapping, a new ABI, and (b). Not planned.

## 4. Privilege: what a user compute IB or shader can touch (the U1 question again)

* Same model as gfx: the client IB runs on the kernel queue (`PRIV_STATE`/`KMD_QUEUE` set, as Linux KCQ,
  `gfx_v11_0.c:4455-4465`) with the client's VMID in the IB control word. Whether the **MEC F32 microcode** refuses privileged
  register writes from a non-kernel IB like the PFP/ME did is **[?]**; U1's gfx result (`3D-KERNEL-INTERFACE.md:1016-1020`: 11 cases
  refused, `SH_MEM_*`/`RLC_SPM_*` accepted into the job's own VMID) does not carry over automatically. The MEC has its own
  packet filter.
* Therefore a **compute hostile suite is a gate** (like `gpu3d_test hostile`, `dma-hostile`): the same 23 cases through
  `GPU3D_ENGINE_COMPUTE`, plus `SET_SH_REG` into `COMPUTE_*`/`SPI_*` that gfx never exposed, `DISPATCH_*` with an out-of-range
  user-data pointer, an infinite `WAIT_REG_MEM`, a shader `s_sendmsg`/`s_trap` loop. Stop rule as before: if a privileged write
  takes effect, the engine stays off (`gpu3d_user_compute` default false, analogous to `gpu3d_user_dma`, D15).
* Per-job neutralisation: `SH_MEM_CONFIG`/`SH_MEM_BASES` are per VMID bank, not per queue, so the restore-IB and `RLC_SPM_MC_CNTL`
  parts of the v1 frame (`gpu3d_ring.c`, 6.3) must be emitted on the compute ring too. [I]
* Shader accesses are the still-open half of U1/U2 (no shader memory-isolation test exists for gfx either, section 10). Compute
  makes it easier to run arbitrary shaders on VMID > 0 and should be the occasion to write that test (a wave reading the FB
  aperture, VMID 0, and another client's VA must fault).

## 5. Integration with the existing code (what the work touches)

* `gfx_ring.h` layout (`GFX_SLOT_*`, `gfx_ring.h:259-268`): add compute ring (8 KiB), MQD (4 KiB), EOP (2 KiB), write-back
  slots (rptr, wptr-poll, 64-bit fence); `GFX_WIN_USED` (0x24e000) and the carve window size need re-checking.
* Write gates: `GRBM_GFX_CNTL` currently allows only a VMID select (`gfx_bank_runtime_allows`, `gfx_ring.c`, `v & ~0xf0 == 0`,
  `gfx_ring.h:241`); an me/pipe/queue select needs a new class and **one bank-select lock shared with every VMID-bank writer**
  (`host.h:104`, the restore and `gpu3d-banks` readers) or a compute kick can land in another client's VMID bank. New list:
  `CP_MQD_BASE_ADDR(_HI)`, `CP_MQD_CONTROL`, `CP_HQD_*` (VMID, ACTIVE, PQ_BASE/HI, PQ_CONTROL, PQ_RPTR_REPORT_ADDR/HI,
  PQ_WPTR_POLL_ADDR/HI, PQ_DOORBELL_CONTROL, PQ_WPTR_LO/HI, PERSISTENT_STATE, EOP_*, IB_CONTROL, QUANTUM, DEQUEUE_REQUEST),
  `CP_PQ_WPTR_POLL_CNTL(1)`, `CP_PQ_STATUS`, `GCVM_INVALIDATE_ENG2_*` (a third invalidate engine: gfx uses 0, SDMA 1, Linux gives
  every ring its own, `amdgpu_gmc_allocate_vm_inv_eng`; the list ends at `ENG1` today, `gfx_ring.c:30`). `GRBM_GFX_CNTL`
  reads back 0 whatever is selected (`gfx.c:1060`), so a bank select is verified only through a read of the selected register.
* Scheduler (`gpu3d_dev.c:238-290`): a third `struct eng`, per-ring `gen[16]` VM-bind tracking exists; **cross-ring VMID binds**
  (two rings writing `GCVM_CONTEXTn_PAGE_TABLE_BASE`) need the bind generation `sVmGen` to be honoured by both, and the
  pipeline-sync (`WAIT_REG_MEM` on the previous fence) is per ring. [I; re-read `vm_prep`]
* Recovery: today `gfx_reset()` resets the whole CP including CPC (`GRBM_SOFT_RESET` `0x000f0001`, `gfx.c:1796-1801`) and the
  comment (`gfx.c:1752-1756`) already records "the compute HQD dequeue (no compute queue mapped)" as left out. A compute hang
  with the existing reset would also kill gfx ring 0's jobs (innocent). Two choices: (i) reuse `gfx_reset()` and re-run the
  compute bring-up after S7 (simple, collateral on gfx) or (ii) MEC pipe reset per `mes_v11_0.c:565-690` (precise, new, untested).
  The gfx hang found that HQD dequeue requests make the hung CP save state to MC address 0 (`gfx.c:1752-1754`); the compute HQD
  has a `CP_HQD_CTX_SAVE_BASE_ADDR` too, so **never** issue `CP_HQD_DEQUEUE_REQUEST` without an MQD context-save area. [I]
* Interrupts: compute EOP needs `CP_INT_CNTL_RING` equivalents for MEC1 pipe 0 (`CP_ME1_PIPE0_INT_CNTL`, IH source for MEC1
  pipe 0 EOP `GFX_11_0_0__SRCID__CP_EOP`, `gfx_v11_0.c:1253-1262` `irq_type`), the IH handler must route it by `ring_id`/pipe
  (`3D-BRINGUP-SEQUENCE.md:184`, entry dword0 `ring_id`). Fallback is the existing 1 ms poll. [I]
* Per-client: `CONTEXT_CREATE` default context already has one queue timeline per engine; add compute. Caps unchanged.

## 6. Recommended path and ordered steps

Everything runs on the box (haiku780, 192.168.68.44) under the same rules as steps 7-12: scratch boot for the first hang tests,
`gfx_bringup` still the gate, `gpu3d_user_compute` off until C6.

| Step | Work | Exit test (on the box) |
|---|---|---|
| **C0** (done, `ee84c0d`) | Read-only survey: BAR list (is BAR2 a 2 MiB doorbell BAR), MEC firmware version (`CP_MEC_FW_VERSION`/header), MES scheduler version (`CP_MES_GP3_LO`, bank me=3, read only), `CP_MEC_CNTL`, `CP_HQD_ACTIVE` for all 16 HQDs of ME1 (bank selects, reads only), `RLC_CP_SCHEDULERS`, `CP_PQ_STATUS`, `CP_PQ_WPTR_POLL_CNTL`. Extend `gfx_survey`. | Report lists numbers; closes `3D-BRINGUP-SEQUENCE.md:426`; display and gfx jobs unaffected; 0 writes. |
| **C1** (done, `ee84c0d`) | **The kill experiment.** Dev command `cmp-ring` (no SUBMIT): MQD in the GFX window for ME1 pipe 0 queue 0 (`gfx_v11_0_compute_mqd_init` values, `PRIV_STATE|KMD_QUEUE`, doorbell off, EOP buffer), load it with the `hqd_load_v11` sequence under a bank-select lock, kick by CPU `CP_HQD_PQ_WPTR` write, ring packet `WRITE_DATA` of a pattern then `RELEASE_MEM` of a 64-bit seq. Try the three kicks in order: CPU wptr write, one-shot poll, periodic poll. Bounded waits, no dequeue request. | The pattern lands and the seq advances, 1000 times, with gfx ring 0 jobs running concurrently (`gpu3d_test soak` at 4 clients), no GCVM fault, no `CP_STAT` stuck. **If no kick works, stop and take decision D17 (go to a2 or b, or drop step 13).** |
| **C2** (done, `436099f`) | Productise the kernel ring: slots, gates (sections 5), `gfx_compute()` bring-up after S7 and again in `gfx_reset()`, `gpu3d_cmp_job`/`gpu3d_cmp_vmjob` frames (no PFP sync, ACQUIRE_MEM, RELEASE_MEM64, VM bind with invalidate engine 2), self-test of the frame builders in `tests/host_selftest.c`. | Host self-test passes the frame sizes and packet vectors; box: kernel job loop of 100000 `WRITE_DATA` jobs on compute at the 20 us/job order of the gfx ring (`3D-KERNEL-INTERFACE.md` step 7 figure). |
| **C3** (done, `436099f`) | Interrupt and fence: MEC1 EOP into the IH route, fence write-back, `eng_of`/`E_COMPUTE`, scheduler as a third ring, hang timer per ring. Still no `SUBMIT`. | `gpu3d` dev counters: EOP counted for compute, 0 polling fallbacks over 1 min idle, no interrupt storm (like step 0). |
| **C4** (done, `436099f`, `c9881a6`) | `SUBMIT`/`CONTEXT_GET_FENCE` on `GPU3D_ENGINE_COMPUTE`, `engine_mask` bit behind `gpu3d_user_compute` (default false), `HW_IP_INFO` compute `available_rings = 1` when up. Update `ac_info_probe.c:283-286` to expect COMPUTE 1 when the engine is on. | `gpu3d_test submit`, `submit-neg`, `fence` variants with `--engine compute`; 8 clients x 8 contexts across gfx, DMA and compute for 10 minutes (the step 8/D15 soak, mixed), 0 errors, driver counters back to baseline. |
| **C5** (done, `c9881a6`, `a06188f`, `de7bdba`) | Compute hostile suite (section 4) and the **compute hang matrix**: infinite `WAIT_REG_MEM`, faulting access, `kill -9` mid-job, hang on compute while gfx jobs run (innocent accounting), hang on gfx while compute jobs run. Chosen reset (5): first (i), then (ii) if gfx collateral is unacceptable. | Hang within 2 s gives `LOST|GUILTY`, the engine runs again, the other client's later jobs complete; 50 repeats; the privileged-write cases must fail and stop, or the engine stays off (decision D19). |
| **C6** (done, `122594b`) | RADV: flip `gpu3d_user_compute` default true only after C5. `vulkaninfo` shows queue family 1; a compute-only Vulkan test (`radv_submit_test` extension: fill buffer by compute shader on the compute queue and on the graphics queue, compare); `vkcube` still presents; the 10-minute RADV soaks of B5 repeated with a concurrent compute-queue loop. | `ac_info_probe` PASS with COMPUTE 1; the new test PASS on both queues; soaks 0 errors, 0 resets. |
| **C7** (not planned) | MES bring-up as section 1.2 and a new ABI. Not planned; needs its own plan after C1-C6 results (VMID split, doorbell pages, process contexts). | n/a |

### 6.1 Results (haiku780, 2026-12-05) and corrections to the plan

* **C0 (`ee84c0d`, `cmp-survey`, read only).** BAR2 is the 2 MiB doorbell BAR and the doorbell aperture is off. MES is halted and was **never started by the PSP autoload** (the section 8 question). MEC ME1 runs (F32). All 16 ME1 HQDs are at reset defaults.
* **C1 (`ee84c0d`, `cmp-ring`).** The kill experiment passed. An HQD on ME1 pipe 0 queue 0, loaded as `hqd_load_v11` with the MQD values of `gfx_v11_0_compute_mqd_init`, `DOORBELL_EN` 0, kicked by a CPU `CP_HQD_PQ_WPTR` write (wptr polling also works): 100,000 of 100,000 `WRITE_DATA` + `RELEASE_MEM` jobs with the 4-client gfx soak running, 0 GCVM faults. It is deactivated with `CP_HQD_ACTIVE` 0, never a dequeue request. `cmp-reset`: L1 brings gfx back and the HQD loads again. New run-time class `RUN_HQD` (`gfx_hqd_runtime_allows`) and `host_run_hqd` (bank select, ops, deselect under `sRunLock` and the emit lock). Decision D17 became (a), see section 7.
* **C2-C3 (`436099f`).** `E_CMP` is a third engine in the job model: compute frames (VM flush on invalidate engine 2, IB with VMID, `RELEASE_MEM` fence + EOP interrupt), brought up after S8 and reloaded by L1. ME1 EOP interrupt vectors are routed by `ring_id`, with the 1 ms poll as fallback.
* **C4 (`436099f`).** `SUBMIT`, `CONTEXT_GET_FENCE` and `AMDGPU_INFO` COMPUTE behind `gpu3d_user_compute`. Gfx and compute are **one CP reset group** (D20): GUILTY / INNOCENT across both rings; a compute ring that does not return is dead alone. Box, compute on, 0.3.0-20: `gpu3d-cmp 100000`, `cmp`, `cmp-xeng 1000`, `cmp-hang` 5/5, soak 300 with DMA + COMPUTE (12.2M jobs, 0 errors), regressions and RADV tests PASS; RADV exposes a compute family.
* **C5 (`c9881a6`).** Compute IB VAs are sign-extended (as SDMA), compute frames run the per-VMID restore IB (`cmp-bank-carry`), and the hostile suite (`cmp-hostile`, 47 cases, STOP rule), `cmp-hang-kill`, `cmp-inject`, `hang-kill3` and `hang-kill-gd` exist. The hostile result is the D19 finding: a nested `INDIRECT_BUFFER` in a user compute IB runs with the packet's PRIV bit and VMID 0 (case 40 wrote `GCVM_CONTEXT15_PAGE_TABLE_BASE`; case 12 wrote the FB at VMID 0). By the stop rule `gpu3d_user_compute` stays off.
* **D19 check (`a06188f`).** Kernel IB check before user compute may be on: see section 7 and `3D-KERNEL-INTERFACE.md` section 8.
* **Two bug fixes (`de7bdba`).** A stopped compute HQD is recovered at once and its job blamed; a CP reset with an SDMA0 job in flight resets SDMA0 with it.
* **C6 (`122594b`).** `radv_compute_test` runs real compute shaders on queue family 1 (dispatch by gid, prefix sum and reduction, copy + transform, push constants with four bindings, 64 dispatches with barriers, indirect dispatch host- and GPU-written, a timeline semaphore between graphics and compute both ways, fill/copy/update on the compute queue), all checked on the CPU. RADV's compute traffic passes the D19 check unrefused except jobs over 64 Ki dwords (about 2,840 dispatch + barrier pairs). D19 check cost: about +20 us per submit at 256 dispatches, about +110 us at 2048. Mesa patch 0010 turns off task shaders and DGC with compute. haiku780 (0.3.0-23, compute on): PASS; a 10-minute async compute soak beside the 60 fps present test, 0 errors, faults or resets. `gpu3d_user_compute` was **not** flipped to true: the plan's C6 wording ("flip default true only after C5") is superseded by the user decision of 2026-12-05 (section 7).

Corrections to sections 1-5:

* **The C4 finding "the MEC refuses the restore IB" was a misdiagnosis.** `CP_HQD_ERROR` 0x10 is `SUA_ERROR`, from the restore IB address with bit 47 set and not sign-extended; the MEC, like SDMA 6.0, needs the canonical form. Compute frames run the restore IB again since C5 (`c9881a6`); the "skipped" state existed only in `436099f`.
* Section 3 and 8: the doorbell BAR is **BAR2, 2 MiB, aperture off**; the plan's open question is closed. MES was never started by the PSP, so section 1.2's "firmware already loaded" is loaded but not running. No doorbell is used (D22: survey only).
* Section 4 (U1 for the MEC): the MEC filter is **weaker** than the gfx CP's for nested IBs: they run with PRIV / VMID 0 on the MEC, while the gfx PFP/ME refuses PRIV (cmp-hostile-gfx cases 12, 40, 45). It also did not need `CP_HQD_DEQUEUE_REQUEST`, in keeping with the section 5 warning.
* Section 5: the "reset choice" was (i), the whole-CP reset (D20); the MEC pipe reset (ii) was not built.

Risks (hardware) as planned:

1. C1 may hang the CP or the MEC. A hung MEC hangs the whole CP (the gfx ring shares the CP), so the first runs are on a
   scratch boot with the L1 reset and a reboot ready; there is no MEC-only reset proven yet (`mes_v11_0.c:565-690` is untried).
2. A HQD loaded without the MES/KIQ mapping may start but silently ignore wptr writes, or read its MQD/EOP/rptr addresses as
   0 and fault as the gfx PFP did before `CP_GFX_MQD_BASE_ADDR` was set (`gfx.c:1032-1043`). Expect a CPC read fault at MC
   address 0 and have the fault decode ready (`gfx_vm_fault_poll`).
3. `GRBM_GFX_CNTL` banking races with the VMID-bank writers; a missed lock corrupts another client's `SH_MEM_*`. The shared
   lock is part of C2, not an afterthought.
4. The unexplained spontaneous resets of haiku780 (`3D-KERNEL-INTERFACE.md` D15 note) make any hang result ambiguous; run the
   compute hang tests with a serial/syslog tail and log the CPC/GRBM status before and after.
5. GFXOFF/CGCG state: the MEC runs only when the CP is not power-gated; v1 never allows GFXOFF, keep it that way [I].
6. Compute-only waves may use scratch/ring memory registers (`COMPUTE_TMPRING_SIZE`) that gfx also programs through `SET_CONTEXT_REG`/`SET_SH_REG`; RADV sets them per dispatch, but the `SH_MEM_*` bank-carry fix must be verified on the compute ring too (add `bank-carry` for compute).

## 7. Decisions that need the user (numbering continues after D15)

| # | Decision | Recommendation |
|---|---|---|
| D16 | Do step 13 now at all? Compute already runs on gfx ring 0; the queue only adds RADV's async-compute family. Alternatives: defer, or fund it for Vulkan conformance/perf reasons. | **Do the cheap gate (C0 and C1, about two sessions) and decide after the result.** If C1 fails, drop step 13 and keep one RADV queue family; do not start MES for this. |
| D17 | Which path if C1 works: (a) register ring with CPU/poll kick (no doorbell), (a2) KIQ + doorbell, or (b) MES. | (a). Take (a2) only if C1 shows the raw HQD needs a mapped state; (b) only if user-mode queues become a goal. |
| D18 | Expose compute through `engine_mask` only (no new `GPU3D_FEAT_*`, no header change) or add a feature bit. | `engine_mask` only; `GPU3D_ENGINE_COMPUTE` is already in the ABI and `GPU3D_AMDGPU_API_VERSION` stays 1. |
| D19 | Compute privilege policy: if the MEC filter turns out to be weaker than the gfx CP (U1), ship it on (as D15 did for SDMA, accepting Linux's exposure) or keep `gpu3d_user_compute` off until IB parsing. | Decide on the C5 result; default off until C5 passes; if a privileged register write takes effect, keep off (the same stop rule as step 7). |
| D20 | Hang recovery scope for compute: reuse the whole-CP reset (collateral on gfx) or build the MEC pipe reset. | Start with the whole-CP reset (already proven, `gfx.c:1796-1801`); build the pipe reset only if soaks show collateral resets in practice. |
| D21 | Number of compute queues exposed: 1 (ME1 pipe 0 queue 0, `ring` must be 0 like now) or several (RADV and Linux use up to 8). | 1 in v1; the `ring` field and `HW_IP_INFO.available_rings` already allow growth later. |
| D22 | Doorbell BAR: map and enable the aperture now (C0 survey, no use) or only when (a2)/(b) is chosen. | Survey now (read-only); enable only when needed. |

### Decided (2026-12-05 unless noted)

| # | Decision |
|---|---|
| D16 | **The cheap experiment first (decided):** C0 and C1 were run, passed, and step 13 continued to C6. |
| D17 | **(a) register path** (decided by the C1 result): CPU wptr kick, no doorbell. (a2) and (b) were not needed. |
| D18 | Accepted as recommended: `engine_mask` only, no `GPU3D_FEAT_*`, `GPU3D_AMDGPU_API_VERSION` stays 1. |
| D19 | **Kernel IB check before user compute can be on** (decided, implemented `a06188f`), and **user compute stays OFF by default** (`gpu3d_user_compute` false; user decision 2026-12-05). The C5 hostile suite showed nested IBs escape (case 40, case 12), so the plan's "ship it on" branch is not taken. |
| D20 | Accepted as recommended: whole-CP reset, gfx and compute one reset group; the MEC pipe reset is not built. |
| D21 | Accepted as recommended: one compute queue (ME1 pipe 0 queue 0). |
| D22 | Accepted as recommended: the doorbell BAR was surveyed read-only (C0) and is not enabled. |
| Cap | **The 64 Ki-dword (256 KiB) per-job compute IB cap is kept and documented** (user decision 2026-12-05): the kernel's check copies and flattens at most that much per job; a larger job is refused. RADV hits it at about 2,840 dispatch + barrier pairs in one command buffer. |

## 8. Not checked (as of the plan; C0-C6 answered the MEC, MES and doorbell items)

* Mesa sources (section 2 is from memory), the MES scheduler firmware version, the MEC firmware version, and any MEC behaviour
  on real hardware: all [?] until C0/C1.
* The size of the GFX carve window for the new slots and `G3S_IB_ALIGN`'s value (assumed 32).
* Whether the PSP autoload starts the MES pipes before the driver does (no repo evidence either way; the gfx ring works, so
  nothing the MES does has been in the way).
