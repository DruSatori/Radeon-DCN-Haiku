# 3D project

## Status

Phase 3.0 is done, and phases 3.2 and part of 3.3 and 3.4 are implemented behind the driver setting `gfx_bringup` (off by default). With it off no 3D code touches the hardware: no GFX firmware is read, no 3D window or heap is mapped, no SMU message is added to the display bring-up, no 3D interrupt handler is installed and no 3D node is published. What still differs from a 2D-only build: the add-on is larger and imports more kernel symbols (`devfs_rescan_driver`, `vm_change_clones_to_null_areas`, `vm_delete_area`, `lock_memory_etc`, `install_io_interrupt_handler`, `secure_random_value` and about ten others), so a kernel that lacks one of them cannot load the driver at all, 2D included; the 3D settings are read at load; and `/dev/misc/radeon_dcn` knows the 3D commands, which then report or fail without touching the hardware. The sections below are the original plan and are kept as written; where hardware or the later documents changed a statement, it is marked with the commit that established the fact.

* **Phase 3.0 (decisions and scaffolding): done.** Hosting option 3 of section 4 was chosen by the user: a Haiku-native core (memory manager, rings, scheduler) written natively (none of the 14 MIT Linux IP files that option 3 allowed to vendor was needed; the only 3D file taken from Linux is the MIT header `amdgpu_drm.h`, with register offsets and sequences re-expressed from the MIT sources) (`180f3cb`, [docs/3D-SHIM-MEASUREMENT.md](docs/3D-SHIM-MEASUREMENT.md)). The target OS base is RenkuOS (github.com/RenkuOS/Source), and virtio-gpu 3D extends the RenkuOS native virtio-gpu driver (`fcaeaaf`, `180f3cb`, [docs/3D-PRIOR-ART.md](docs/3D-PRIOR-ART.md)). The read-only `gfx_survey` tool and the haiku780 fixtures exist (`8a9c98e`). The bring-up order is in [docs/3D-BRINGUP-SEQUENCE.md](docs/3D-BRINGUP-SEQUENCE.md) (`957883b`); the shared userland ABI and kernel model are in [docs/3D-KERNEL-INTERFACE.md](docs/3D-KERNEL-INTERFACE.md) (`49208a4`).
* **Bring-up stages S0-S9 pass** on haiku780 under `gfx_bringup`: GFX firmware autoload through the PSP, `EnableGfxImu`, RLC bootload, GFXHUB, golden registers, a register-path CP gfx ring and an SDMA0 ring, ring and IB tests, with GCVM fault status 0 (`468e6d6`, `c767c9f`, `46f8f53`).
* **Phase 3.2 (interrupts): working for the 3D engines.** IH 6.0.1 ring 0 with one MSI vector (haiku780: vector 62), CP EOP and SDMA trap interrupts decoded, 0 interrupts/s idle (`46f8f53`). The 2D side still polls.
* **Phase 3.4 (kernel interface): steps 1-12 of the build order done, and step 13 C0-C6 (compute queue)** ([docs/3D-KERNEL-INTERFACE.md](docs/3D-KERNEL-INTERFACE.md) section 8; each implemented deviation from the spec text is recorded there, marked "[implemented: commit]"). Steps 1-3: headers `include/gpu3d.h` and `gpu3d_amdgpu.h`, the `/dev/gpu/radeon_dcn_<bdf>` node with per-open clients, `GET_INFO` and `CLIENT_INIT`, and live gfx and SDMA rings with job frames and 64-bit sequence fences (`d54d7ee`; 10000 open/init/close cycles and 8 x 100000 jobs during modesets clean).
  * **Step 4, fence objects (`ce04f46`):** timeline and binary fences, all `FENCE_*` ioctls, export/import by token, kernel jobs retired on the CP EOP interrupt with a 1 ms poll fallback.
  * **Step 5, BO manager (`ce04f46`):** the 3D heap `[256 MiB, VRAM - 128 MiB)`, device BOs (physically contiguous) and wired system BOs, `BO_CREATE/CLOSE/MAP/UNMAP/QUERY/CPU_ACCESS/IMPORT_AREA/EXPORT/IMPORT`, zero fill, dead BOs' mappings become null areas.
  * **Step 6, per-client GPU VM (`9a8911e`):** 4-level GMC v11 page tables, VMIDs 1-15 with LRU steal, `GPU3D_AMDGPU_VA_OP`, ring-emitted bind and TLB flush, VM faults attributed to the client; two clients isolated at the same VA.
  * **Step 7, `GPU3D_SUBMIT` (`fc0385f`):** validator for every row of spec 7.4, per-client in-order queues on gfx ring 0 with one scheduler thread, wait/signal points, user fence, 2 s job timeout with quarantine (no engine reset yet); 100000 jobs through the ioctl at 20 us/job; milestone part 1 (userland BO + `WRITE_DATA` IB through `SUBMIT` + fence wait) passes on haiku780.
  * **Step 8, contexts, `BO_WAIT_IDLE`, caps (`da5bd82`):** up to 16 contexts per client with their own queues, timelines and state (`CONTEXT_CREATE/DESTROY/QUERY_STATE/GET_FENCE`; priority recorded, not scheduled), `BO_WAIT_IDLE`, and K2 fixed (caps count every BO a client keeps alive). Ring stays 8 KiB. Soak on haiku780: 8 clients x depth 8 for 3601 s during 237 modeset cycles, 158.6M jobs, errors 0, no GCVM fault, no leak. Open findings: the scheduler thread uses about one core under load; `FENCE_WAIT`/`SUBMIT` occasionally return `B_INTERRUPTED` (cause unknown, userland retries).
  * **Step 9, hang recovery (`5760c99`):** a job that times out (2 s) no longer quarantines the ring until reboot: L1 CP soft reset (`GRBM_SOFT_RESET` 0x000f0001, S7 ring bring-up again) marks the hung context `LOST|GUILTY|RESET` and the others with a job in flight `LOST|INNOCENT|RESET`, L3 `DEAD` if it fails, and `AMDGPU_INFO_GPUVM_FAULT` is answered; haiku780: hang matrix 50/50, reset ~103 ms, 600 s soak with an injected hang 27.2M jobs, 0 errors. The 11 privileged-write hostile cases now recover without a reboot. L2, SDMA, compute and a second hang during a reset are untested.
  * **Step 10, SDMA in the `SUBMIT` model (`adbaa18`):** SDMA0 queue 0 with per-ring state, per-(context, engine) queues and timelines, one VMID per client shared by both rings, SDMA L1 reset (about 0.5 ms; a failed one makes only DMA dead), 256-byte DMA IB alignment. **U1 for SDMA:** a user IB's `POLL_REGMEM` `VM_INVALIDATION` executes with a client-chosen engine and VMID mask (including VMID 0), D15, decided 2026-12-05: the exposure is accepted as on Linux and `gpu3d_user_dma` defaults true (`620ed6c`); false turns user DMA off. Open: steady-state scheduler CPU about 96% of a core, and an unexplained growth of 13 kernel areas in one 180 s mixed GFX+DMA soak.
  * **Step 11, kernel half (`af2ab75`):** `GPU3D_AMDGPU_INFO` (`gpu3d_info.c`): `DEV_INFO`, `MEMORY`, `VRAM_GTT`, usage, `HW_IP_*`, `FW_VERSION`, `READ_MMR_REG` (18-register allow-list), `TIMESTAMP`, `MAX_IBS`, from the IP discovery binary, the GC config registers, the VBIOS and the firmware headers; `amdgpu_drm.h` vendored; compared with Mesa's recorded Phoenix answer.
  * **Step 11, Mesa stage A (`8bcc119`) and `DEV_INFO` follow-up (`bbfccec`):** the Haiku `ac_drm_*` backend under `mesa/`; `ac_info_probe` passes on haiku780; `libvulkan_radeon.so` compiles except three stage B objects. `DEV_INFO` clocks now come from the PMFW DPM table and `vram_type`/`vram_bit_width` from the VBIOS.
  * **U1 (hostile IBs), gfx half:** privileged writes (GCVM, MMHUB, RLC, CP ring, GDS, SPI debug, display registers) from a user IB are refused by the CP (the job hangs, the register keeps its value; inferred, as the CP privilege interrupts are not enabled), while `SH_MEM_CONFIG`/`SH_MEM_BASES` and the RLC SPM registers are accepted into the job's own VMID and are neutralised by a per-job restore IB and `RLC_SPM_MC_CNTL` write; SDMA user IBs were tested in step 10 (`gpu3d_test dma-hostile`) and compute IBs in step 13 (`cmp-hostile`); privileged accesses from inside shaders are still untested.
  * **Open issue (Haiku/RenkuOS, filed as RenkuOS/Source #979):** `fork()` with a mapped BO fails on Haiku hrev60072 and older RenkuOS; on current RenkuOS `main` it succeeds but the child's copy of the device mapping is unmapped and reads zeros. The userland library must unmap BOs before `fork` until #979 is fixed.
  * **Step 12, Mesa stage B (`297ddec`..`614e4d6`):** RADV on the 780M through the gpu3d interface. `libvulkan_radeon.so` links and finds the 780M (B0); `vkCmdFillBuffer`/`vkCmdCopyBuffer` and semaphores through the Vulkan loader, the first real (ACO compute) shaders on this GPU (B1, B2); a pixel-exact triangle, 150,000 iterations (B3); a rotating triangle in a BWindow through `VK_RENKU_surface`, 60.0 fps at 2% of a core (B4); 10-minute FIFO and IMMEDIATE soaks with 181 concurrent draw runs, no timeouts, resets or VM faults (B5). SDMA fix (`0a89989`): the SDMA INDIRECT IB address is sign-extended from bit 47 (SDMA 6.0 stalls inside the IB otherwise), so `RADV_DEBUG=nodma` is no longer needed. Details and open items: [docs/3D-KERNEL-INTERFACE.md](docs/3D-KERNEL-INTERFACE.md) section 8, [mesa/README.md](mesa/README.md).
  * **Step 13, compute queue (C0-C6, `ee84c0d`..`122594b`):** `GPU3D_ENGINE_COMPUTE` on a kernel-managed MEC ME1 pipe 0 queue 0 ring (register-loaded HQD, CPU wptr kick, no doorbell, no MES), one CP reset group with gfx, RADV queue family 1 (`radv_compute_test`, Mesa patches 0009 and 0010), a kernel IB check for user compute (a nested IB on the MEC runs with PRIV / VMID 0), and two recovery fixes (stopped compute HQD, SDMA0 joining a CP reset). **User compute is off by default** (`gpu3d_user_compute`, user decision 2026-12-05); jobs over 64 Ki dwords are refused. haiku780 0.3.0-23: regressions, `cmp-hostile`, soak and a 10-minute async compute soak beside the present test PASS. Plan, results and decisions D16-D22: [docs/3D-STEP13-PLAN.md](docs/3D-STEP13-PLAN.md).
* **Not started:** MES and doorbells (step 13 C7, not planned), presentation steps 2-3 and the rest of Mesa (3.5). No GART exists: system BOs are reached through the per-client page tables, not a GART range (3.1).

This document collects what the retired scoping and phase plans (tag `v0.3.0-1`, `docs/AMDGPU-PORT-SCOPE.md` section 4 phase P4 and sections 5 and 6) say about 3D, and turns it into a phased outline that another developer can pick up. Statements marked (scope) come from those documents; statements marked (guess) are this document's own proposals and have not been checked against code or hardware. Treat sizes as order-of-magnitude estimates. The existing 2D driver is described in [DEVELOPER.md](DEVELOPER.md).

## 1. What exists today, and what 3D needs on top

The 2D driver uses only the display engine (DCN), the DMUB firmware, a PSP command ring (just enough to load the DMUB firmware), and a fixed VRAM carve-out as scanout memory. It deliberately skips everything a 3D driver needs: the graphics engine (GFX / GC 11.0.1), the compute and copy engines (SDMA 6.0.1), the MES scheduler, the interrupt handler (IH), the memory controller setup (GMC, GART, VM page tables) and power management beyond display clocks. (scope) The scope document records the 780M's blocks from the IP discovery table: GC 11.0.1 (gfx1103; 1 SE x 2 SA x 3 WGP = 12 CUs), SDMA0 6.0.1 (no SDMA1), MES 11, VCN 4.0.2, NBIO 7.7.0, IH 6.0.1, MMHUB 3.0.1, HDP 5.2.1, PSP 13.0.4, SMU 13.0.4.

Things that were explicitly left for later and are on the path to 3D (scope): interrupts (the 2D driver polls vblank and flip state; "P1e: IH + MSI" was planned but the driver still polls), page flipping (not implemented), a real GPU memory manager (the 2D driver has a carve-out allocator only), and the Haiku-side question of AMD-Vi (IOMMU).

The scope document puts 3D at "roughly 2-3x" the effort of the 2D port and lists it as optional and much later. Its P4 exit criterion is "a Vulkan triangle through RADV".

## 2. Goals and non-goals

Goal (guess, from the scope's P4): an accelerated OpenGL and/or Vulkan path on the Radeon 780M for Haiku, through Mesa, with the existing 2D driver continuing to own the display.

Non-goals for a first milestone (guess): other GPUs, video decode (VCN), compute APIs, power management beyond what is needed to keep the GPU stable, multi-GPU.

## 3. Phases

Each phase should end with something demonstrable on hardware. Early phases are kernel-only and should not change the display behaviour of the shipping package; keep 3D behind a setting (as the hardware cursor is) until it is solid, and keep the existing fail-safe paths (boot menu fail-safe video mode and a `disabled` setting).

### Phase 3.0: decisions and scaffolding

* Decide the kernel interface style (section 4) and where the code lives: same add-on as the display driver or a separate one. The 2D driver is a single kernel add-on with a strict "host / backend" split (`include/dcn_backend.h`). A GPU command path is a different kind of object and probably wants its own interface (guess).
* Decide the build model for the new vendored Linux files: the display port uses an unmodified vendored subset plus a clean-room shim. The GFX, SDMA, MES and VM code in Linux is much more entangled with DRM core, TTM, `dma_fence`, `drm_sched` and GEM than DC is. (scope) The scope document measured the options: a full linuxkpi-style port (as FreeBSD's drm-kmod does) was judged heavier than needed for display only but "prefer it for the 3D phase or if Haiku wants other DRM drivers"; its BSD-2 pieces can seed the shim (idr, xarray, workqueue, `ww_mutex`, firmware). Re-evaluate that choice here with fresh measurements, since the answer was only an estimate then.
* Take over the licence rules (section 8) before writing code.

### Phase 3.1: GMC, GART, and the memory manager

* Bring up the memory controller blocks the 2D driver reads but does not program: GMC v11 with MMHUB 3.0.1 (and GFXHUB 3.0 which is enabled by the GFX block on GC 11, not by GMC) (scope). Scope's estimate for GART on this APU: "a bounded 600-line port" (guess in the scope, marked I) for `gmc_v11_0_gart_init` plus `mmhub_v3_0_1_gart_enable` plus TLB flush.
* A buffer-object layer: allocation in VRAM (the 4 GiB carve-out on this APU; the 2D driver sub-allocates it with `carve.c`) and in system memory mapped through the GART, with CPU mapping, cache attributes (write-combining) and eviction or at least a fixed policy. The scope proposes an `amdgpu_bo` substitute of about 1.5 to 2.5k lines backed by contiguous Haiku areas plus GART mapping, without TTM (7.6k lines), and a "simpler VM allocator" as an alternative to TTM for the 3D phase. Pick one.
* Per-process GPU virtual address spaces (page tables, VMIDs). Needed before untrusted processes may submit work. Skipping it (kernel-managed physical addressing) is only acceptable for bring-up.
* Open: the DMA path on Haiku assumes bus address equals physical address and has no IOMMU support. (scope) The ACPI IVRS table exists on the test box, so the firmware describes an AMD-Vi; if it is enabled with a device table entry for the GPU, DMA could be remapped or blocked. This must be checked on the target machines first (the scope planned a read of the IOMMU control register via the IVRS base). **Checked on haiku780 (`8a9c98e`): the AMD-Vi is present but disabled (`IommuEn=0`).** Still to check on other machines.
* Exit (guess): a kernel test that allocates a buffer in GTT and in VRAM, writes through the CPU, reads back through the GPU (via SDMA, after phase 3.3) and survives teardown without leaking.

### Phase 3.2: interrupts

* IH v6 ring in system memory, MSI vectors, top half and a deferred bottom half (DPC) on Haiku. The scope sketches this ("P1e") including the registers (`IH_RB_BASE/CNTL/RPTR/WPTR`, `IH_CHICKEN`, storm and flood control), notes that the box allocates single MSI vectors, and that the GPU's MSI capability still had to be verified.
* This also lets the 2D side replace its polling thread: vblank and flip-complete events, and HPD, can be interrupt driven. That is the prerequisite for page flipping and hotplug.
* Exit (guess): vblank interrupts counted with the 2D driver running, no interrupt storms, clean unload paths.

### Phase 3.3: firmware, rings, and command submission

* The firmware set for 3D (scope, from the IP discovery and linux-firmware names): `gc_11_0_1_{pfp,me,mec,rlc,imu,mes,mes_2,mes1}` and `sdma_6_0_1`, loaded through the PSP (the 2D driver already has a minimal PSP ring: `src/kernel/psp.c` creates the ring and sends `LOAD_IP_FW` for the DMUB; GFX firmware loading on 13.0.4 uses autoload with a TOC, so the TOC and TMR paths that the 2D driver skips come into play (scope, the P1 plan discussed them)). These blobs go into `radeon_dcn_firmware` under AMD's redistribution licence, with their hashes in `tools/fetch_firmware.sh`.
* Bring up RLC, IMU, then the GFX command processor (CP: PFP, ME, MEC) and SDMA; then MES (the scheduler firmware used on GC 11 to map queues). Scope estimates: about 19k lines of IP code plus about 25k lines of core (vm, cs, ib, ring, fence, ctx, job, sync, gem) for the 3D phase.
* Rings and fences: a kernel ring buffer per engine, indirect buffers (IBs), a fence mechanism. Scope notes that Linux's `dma-fence` and `dma-buf` are GPL-only and must be re-implemented clean-room; `dma-resv`, TTM, `drm_sched`, `drm_syncobj` and `drm_buddy` are MIT-compatible.
* Scheduling: Linux uses `drm_sched` (about 3k lines, MIT-compatible per scope). A first version can be a single in-order queue with a kernel mutex; a scheduler can come later (guess).
* Hang detection and recovery (GPU reset): needed before this is safe to ship; no design exists (guess). Define what a hang does to the display. The 2D driver's fail-safe design keeps display and render separate where possible; keep it that way.
* Power: the 2D driver never touches the power management (SMU swsmu, 17k lines in Linux) because display clocks go through the DC clock manager's mailbox. GFX likely needs gating and clock control to be stable and efficient (scope marks "GC power" as inference). Unknown how much of swsmu is needed (guess).
* Exit (guess): a kernel self-test that submits a trivial IB (for example a `WRITE_DATA` packet and a fence) on GFX and SDMA and sees the write.

### Phase 3.4: the userland kernel interface

* Define the driver ioctl set: create and map buffer objects, create a context/VM, submit command buffers with buffer lists and fences, wait on fences, query info (GPU id, memory, engine info), and import and export of buffers for compositing. Haiku drivers use devfs ioctls (`B_DEVICE_OP_CODES_END + n`) and have no driver mmap hook; mapping into a user process is done by returning an area id (scope, from the nvidia-haiku pattern: `vm_map_physical_memory` or `vm_clone_area` and the cloneable area approach). The 2D driver's ioctl layer and shared-area pattern in `src/kernel/host.c` and `include/rdcn_ioctl.h` is the local example.
* Security model: a process must not be able to read or write memory it does not own. This needs the per-process VM from phase 3.1 and command stream validation or the VM's protection. Decide early.
* A fence object that can be waited on from userspace with timeout, using Haiku semaphores or ports.

### Phase 3.5: userland graphics stack

* Mesa: the scope's plan is "libdrm_amdgpu ABI or a native winsys, and a RADV winsys". (scope) Precedent: NVK (the NVIDIA Vulkan driver in Mesa) added a new backend (`nvkmd/nvrm`) instead of emulating DRM, and RADV's `radv_amdgpu_winsys` uses libdrm_amdgpu; a Haiku-specific winsys is the analogous move. The sizes of libdrm_amdgpu and the winsys were not measured in the scope ("guesses").
* OpenGL: radeonsi (Gallium) over a Haiku winsys. Vulkan: RADV. Both need `amdgpu_winsys`-style buffer and submission APIs implemented over the phase 3.4 interface. Which comes first is open: radeonsi for the Haiku OpenGL kit (Haiku ships Mesa-based OpenGL with software rasterisers; check the current state of the Haiku Mesa port and its `HGL` Gallium winsys, this document has not verified it), or RADV for Vulkan. Prior art to study before choosing: the nvidia-haiku project (an NVIDIA open kernel module port for Haiku with an NVK path, referred to throughout the scope document), and the community "RadeonGfx" project by the Haiku developer known as X547 (name only; its design and status have not been examined here, verify before relying on it).
* Presentation: how a rendered buffer reaches the screen. The first version can copy the rendered buffer into the framebuffer; a proper path needs page flipping and vblank-synchronised presentation in the 2D driver (the `set_surface` and `flip_status` ops already exist in `include/dcn_backend.h`; the accelerant does not yet expose page flipping to app_server) and an agreement with Haiku's app_server and compositor. Open: how app_server and the Haiku OpenGL kit negotiate buffers and which API a Vulkan WSI (the scope mentions a "VideoStreamsWsi" project, with no licence file at the time) would use.
* Exit (scope P4): a Vulkan triangle through RADV. Intermediate (guess): `glxgears`-class demo through radeonsi, then GLInfo (the Haiku demo) and a real application.

### Phase 3.6: productisation

* Packaging: either extend `radeon_dcn` or add a second package for the 3D parts (Mesa driver libraries). The driver package must keep working without 3D.
* Settings and fail-safe: a `3d` driver setting (off by default at first), and a path that falls back to software rendering when the GPU is hung or unsupported.
* Testing: a conformance subset (dEQP or similar, guess), long soaks like the 2D driver's, and a hang matrix.

## 4. Kernel interface: options

Three options appear in the scope document for how the Linux driver code is hosted; for 3D the question is open again:

1. Keep growing the clean-room shim and compile an unmodified vendored subset of Linux `amdgpu` (what the 2D port did for DC). Cheap per file, but the GFX and VM code pulls in DRM core, TTM, GEM, `dma_fence`, `drm_sched`, `drm_mm` and the ww-mutex family; the shim stops being "small".
2. A full linuxkpi layer (FreeBSD's drm-kmod model). Heavier, and it drags in GPL-licensed interfaces (`dma-buf`, `dma-fence`); the scope says to prefer this for the 3D phase "or if Haiku wants other DRM drivers", with the BSD-2 licensed parts of FreeBSD's linuxkpi as a seed.
3. A Haiku-native driver: write the memory manager, ring and scheduler natively and port only the register-level IP code (GC, SDMA, MES, GMC) as the scope's earlier "rewrite natively" alternative did for display, which the scope rejected for display. For 3D, the amount of IP bring-up code is large, so reuse of Linux's IP files is still likely.

Pick on measurements: count what the GFX, SDMA, MES, GMC and VM files reference, as was done for DC (the retired `DC-SHIM-MEASUREMENT.md` shows the method: compile the closure with the shim headers and count undefined symbols).

## 5. Entry points in the existing code

* `src/kernel/psp.c`: the existing PSP ring and `LOAD_IP_FW` command sequence. Extend it for the GFX/SDMA/MES firmware, TOC and TMR (scope said the 13.0.4 path skips the TMR command; that is wrong: `boot_time_tmr` is false for 13.0.4, `amdgpu_psp.c:272-274`, so Linux sends `LOAD_TOC` and `SETUP_TMR`, and `psp.c` does the same, `957883b`, `468e6d6`).
* `src/kernel/carve.c`, `src/kernel/scanout.c`, `src/kernel/modeset.c`: VRAM policy today (the carve-out, fixed slots). The 3D memory manager has to coexist with these (guess: reserve a region for 2D scanout and the cursor and give the rest to the memory manager).
* `src/kernel/host.c`: PCI/BAR mapping, the driver hooks, the ioctl layer and shared-area pattern, the `find_area`-based reload guard (the driver is not designed to be unloaded after bring-up).
* `src/kernel/trace.c` and the gates: all register writes of the display code pass a gate. A 3D driver needs a different regime (the GPU writes registers on its own, and rings are written by the CPU into memory); decide which parts of the gate stay on the display register ranges, and keep display writes refused from the 3D code paths.
* `tools/ipdisc` and `tools/dcn_survey`: the discovery and survey tools. `ipdisc` produces the IP table with all block base addresses (GC, SDMA, MES, IH, ...), which is the start of every register address computation.
* `include/dcn_backend.h`: the display boundary; leave it alone. The 3D driver should not need display-backend changes except `set_surface` and flip events.

## 6. Open questions

* Which kernel hosting model (section 4)? Does Haiku want other DRM drivers, which would argue for a reusable linuxkpi-style layer?
* What does the Haiku side need for GPU buffers: a shared allocator, fences visible to app_server, cross-process buffer sharing (the DRM prime/dma-buf equivalent)?
* IOMMU: is AMD-Vi enabled by the firmware on target machines? (haiku780: present, disabled, `8a9c98e`; other machines unchecked.) What does Haiku do with it (scope: Haiku has no AMD-Vi driver)?
* Can the GFX block be brought up with only the PSP autoload path on a 780M? (scope: untested; `ip_block_mask` skipping of GFX was never tested the other way round.)
* Power and clocks: how much SMU control is needed for stable GFX clocks, and what is the thermal behaviour on small-form-factor machines?
* Does Haiku's graphics stack (app_server, OpenGL kit, `HGL`) accept an accelerated Gallium winsys, and what is the cheapest presentation path?
* Support for other machines: the 2D port is validated on one machine. 3D multiplies the hardware matrix (GC 11.0.1 versus other GC 11 parts) and is likely to need testers.
* Resource estimates in the scope document for libdrm_amdgpu and the RADV winsys were guesses; measure them.

## 7. How to start

1. Read [DEVELOPER.md](DEVELOPER.md), build the 2D driver, and run `tools/ipdisc` on your machine.
2. Read the retired plans at tag `v0.3.0-1` (`git show v0.3.0-1:docs/AMDGPU-PORT-SCOPE.md`, then `AMDGPU-P1-PLAN.md` sections 1 to 5 for the Linux init order, PSP and GMC details). They hold the evidence for the 780M's bring-up and the memory layout (carve-out at physical `0x760000000` on the test box, MC address `0x80_00000000`).
3. Open an issue describing which phase you want to take and with which hardware, before large changes. The first useful, small and low-risk contributions: a survey tool for the GC/SDMA/MES/IH blocks (read-only), a measurement of the Linux GFX/GMC/VM closure against the shim, and an IOMMU check.

## 8. Licence considerations

* Our code is MIT. The 2D port is entirely MIT or MIT-compatible (an automated gate fails the build on any compiled file without an MIT grant; see DEVELOPER.md). Keep that gate for 3D code.
* (scope) GPL-only files to avoid copying: `dma-fence.c` and its headers, `dma-buf.c` and `dma-buf.h`, `drm_managed.c`, `drm_gem_ttm_helper.c`, and the Linux core headers a shim would otherwise copy. Write the equivalents clean-room, as FreeBSD and OpenBSD did for `dma-fence` (OpenBSD's `dma-fence.h` is public domain per the scope).
* (scope) Most of the amdgpu core, the IP files, `pm` and `dm` are MIT or `GPL-2.0 OR MIT`. Check each file before vendoring: two core files (`amdgpu_wb.c`, `amdgpu_vm_pt.c`) are `GPL-2.0 OR MIT`, which the gate accepts as MIT. For the 3D closure (`amdgpu_fence`, `amdgpu_sync`, `amdgpu_ctx`, `amdgpu_cs`) the scope says they hit `dma-fence` and `dma-buf`.
* Mesa is largely MIT. RADV and radeonsi are MIT; some Mesa components carry other permissive licences. Check the files you rely on (guess, not verified here).
* Firmware: AMD's `LICENSE.amdgpu` permits redistribution in binary form only, with no reverse engineering, decompilation or disassembly, and requires the notices to be reproduced. It is not MIT, so keep it in the separate firmware package. Adding GFX, SDMA and MES blobs to `radeon_dcn_firmware` should be covered by the same licence but check the current file before shipping (the scope notes this is a reading, not legal advice).
* The scope's delivery decision stands: the driver is shipped as a package from this repository, outside the Haiku tree, and any merge into Haiku is a separate later decision. Keeping every new file MIT keeps that option open; adding GPL-only code would close it.
