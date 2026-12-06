/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * ac_info_probe: the stage A exit test of docs/3D-MESA-BACKEND-PLAN.md section 5, through Mesa's own
 * ac_drm_* seam and ac_gpu_info.c on the Haiku backend, against the radeon_dcn driver on the box.
 *   1-3  ac_drm_device_initialize (DRM 3.59), ac_query_gpu_info, ac_print_gpu_info, the radeon_info
 *        assertions against GET_INFO, the kernel's answers and the firmware files
 *   4    the seam smoke: BO, VA, a WRITE_DATA IB with a user fence and a timeline signal, fence status,
 *        timeline waits, a zero-IB dependency submit, a wait-before-submit, the stubs
 *   5    negatives and 10,000 initialize/deinitialize cycles with the area and semaphore counts stable
 * Usage: ac_info_probe [/dev/gpu/radeon_dcn_N] [cycles]. Exit status 0: every check passed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include "gpu3d_client.h"
#include "ac_gpu_info.h"
#include "amd_family.h"
#include "drm-uapi/drm.h"
#include "util/u_math.h"

static int sBad;

static void
check(bool ok, const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   printf("%s ", ok ? "ok  " : "FAIL");
   vprintf(fmt, ap);
   printf("\n");
   va_end(ap);
   sBad += !ok;
}

static const char *
err(int r)
{
   static char buf[8][64];	/* several err() in one printf */
   static unsigned n;
   char *b = buf[n++ % 8];
   snprintf(b, sizeof(buf[0]), "%d (%s)", r, r ? strerror(-r) : "ok");
   return b;
}

static int64_t
abs_in(int64_t ns)
{
   return system_time() * 1000 + ns;
}

/* the firmware file's ucode_version / ucode_feature_version (psp.c's search order) */
static bool
fw_header(const char *name, uint32_t *ver, uint32_t *feat)
{
   static const char *const kDir[] = { "/boot/system/non-packaged/data/firmware/amdgpu/",
                                       "/boot/system/data/firmware/amdgpu/" };
   for (int i = 0; i < 2; i++) {
      char path[256];
      uint8_t h[36];
      snprintf(path, sizeof(path), "%s%s", kDir[i], name);
      FILE *f = fopen(path, "rb");
      if (f == NULL)
         continue;
      bool ok = fread(h, 1, sizeof(h), f) == sizeof(h);
      fclose(f);
      *ver = h[16] | h[17] << 8 | h[18] << 16 | (uint32_t)h[19] << 24;
      *feat = h[32] | h[33] << 8 | h[34] << 16 | (uint32_t)h[35] << 24;
      return ok;
   }
   return false;
}

/* areas and semaphores: the kernel's (without thread stacks and the file cache, as gpu3d_test) and ours */
struct counts {
   long kareas, ksems, areas;
};

static struct counts
count_now(void)
{
   struct counts c = {0};
   ssize_t cookie = 0;
   int32 sc = 0;
   area_info ai;
   sem_info si;
   while (get_next_area_info(B_SYSTEM_TEAM, &cookie, &ai) == B_OK)
      c.kareas += strstr(ai.name, "_kstack") == NULL && strcmp(ai.name, "cached") != 0;
   while (get_next_sem_info(B_SYSTEM_TEAM, &sc, &si) == B_OK)
      c.ksems++;
   cookie = 0;
   while (get_next_area_info(0, &cookie, &ai) == B_OK)
      c.areas++;
   return c;
}

/* PM4 type 3 (sid.h's PKT3 without its generated register headers) */
#define PM4_PKT3(op, count) (0xc0000000u | ((uint32_t)(count) & 0x3fff) << 16 | ((uint32_t)(op) & 0xff) << 8)
#define PM4_WRITE_DATA 0x37
#define PKT3_NOP_PAD 0xffff1000u
#define VA48(v) ((v) & 0x0000ffffffffffffull)

/* WRITE_DATA (ME, DST_SEL 5 memory, WR_CONFIRM) of n dwords to va, padded with NOPs to 8 dwords */
static uint32_t
ib_write(uint32_t *ib, uint64_t va, const uint32_t *v, uint32_t n)
{
   uint32_t k = 0;
   ib[k++] = PM4_PKT3(PM4_WRITE_DATA, 2 + n);
   ib[k++] = 5u << 8 | 1u << 20;
   ib[k++] = (uint32_t)VA48(va);
   ib[k++] = (uint32_t)(VA48(va) >> 32);
   for (uint32_t i = 0; i < n; i++)
      ib[k++] = v[i];
   while (k % 8)
      ib[k++] = PKT3_NOP_PAD;
   return k;
}

struct buf {
   ac_drm_bo bo;
   uint32_t handle;
   uint64_t va, size;
   amdgpu_va_handle vah;
   uint32_t *cpu;
};

#define RWX (AMDGPU_VM_PAGE_READABLE | AMDGPU_VM_PAGE_WRITEABLE | AMDGPU_VM_PAGE_EXECUTABLE)

static bool
buf_new(ac_drm_device *dev, struct buf *b, uint64_t size, uint32_t heap, uint32_t vm_syncobj, uint64_t vm_point)
{
   struct amdgpu_bo_alloc_request req = { .alloc_size = size, .phys_alignment = 4096, .preferred_heap = heap };
   memset(b, 0, sizeof(*b));
   b->size = size;
   int r = ac_drm_bo_alloc(dev, &req, &b->bo);
   if (!r)
      r = ac_drm_bo_export(dev, b->bo, amdgpu_bo_handle_type_kms, &b->handle);
   if (!r)
      r = ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, size, 4096, 0, &b->va, &b->vah,
                                AMDGPU_VA_RANGE_HIGH);
   if (!r)
      r = vm_syncobj ? ac_drm_bo_va_op_raw2(dev, b->handle, 0, size, b->va, RWX, AMDGPU_VA_OP_MAP, vm_syncobj,
                                            vm_point, 0, 0)
                     : ac_drm_bo_va_op_raw(dev, b->handle, 0, size, b->va, RWX, AMDGPU_VA_OP_MAP);
   void *cpu = NULL;
   if (!r)
      r = ac_drm_bo_cpu_map(dev, b->bo, &cpu);
   b->cpu = cpu;
   check(!r && b->handle > 0 && b->va >= 0xffff800000000000ull && cpu != NULL,
         "BO %llu KiB heap 0x%x: alloc, kms handle %u, VA 0x%llx (high range), %s MAP, cpu_map %p: %s",
         (unsigned long long)size / 1024, heap, b->handle, (unsigned long long)b->va,
         vm_syncobj ? "va_op_raw2" : "va_op_raw", cpu, err(r));
   return !r;
}

static void
buf_free(ac_drm_device *dev, struct buf *b)
{
   int r1 = ac_drm_bo_cpu_unmap(dev, b->bo);
   int r2 = ac_drm_bo_va_op_raw(dev, b->handle, 0, b->size, b->va, RWX, AMDGPU_VA_OP_UNMAP);
   int r3 = ac_drm_va_range_free(b->vah);
   int r4 = ac_drm_bo_free(dev, b->bo);
   check(!r1 && !r2 && !r3 && !r4, "BO %u: cpu_unmap, VA UNMAP, va_range_free, bo_free: %d %d %d %d", b->handle,
         r1, r2, r3, r4);
}

static struct drm_amdgpu_cs_chunk
chunk(uint32_t id, const void *data, size_t size)
{
   return (struct drm_amdgpu_cs_chunk){ id, (uint32_t)(size / 4), (uintptr_t)data };
}

static int
open_node(const char *arg, char *path, size_t len)
{
   if (arg != NULL)
      snprintf(path, len, "%s", arg);
   else {
      DIR *d = opendir("/dev/gpu");
      struct dirent *e;
      path[0] = 0;
      while (d != NULL && (e = readdir(d)) != NULL) {
         if (strncmp(e->d_name, "radeon_dcn_", 11) == 0) {
            snprintf(path, len, "/dev/gpu/%s", e->d_name);
            break;
         }
      }
      if (d != NULL)
         closedir(d);
   }
   return path[0] ? open(path, O_RDWR) : -1;
}

int
main(int argc, char **argv)
{
   char path[256];
   long cycles = argc > 2 ? atol(argv[2]) : 10000;
   int fd = open_node(argc > 1 ? argv[1] : NULL, path, sizeof(path));
   if (fd < 0) {
      fprintf(stderr, "no /dev/gpu/radeon_dcn_* node\n");
      return 2;
   }
   struct gpu3d_info gi;
   memset(&gi, 0, sizeof(gi));
   check(gpu3d_ioctl(fd, GPU3D_GET_INFO, &gi, sizeof(gi)) == 0, "%s: GET_INFO on the caller's fd", path);

   /* ---- 1. device_initialize ---- */
   printf("== 1. ac_drm_device_initialize\n");
   uint32_t major = 0, minor = 0;
   ac_drm_device *dev = NULL;
   int r = ac_drm_device_initialize(fd, false, &major, &minor, &dev);
   check(!r && major == 3 && minor >= 59, "device_initialize: %s, DRM %u.%u (want 3.59 for driver_version %u)",
         err(r), major, minor, gi.driver_version);
   if (r)
      return 1;
   ac_drm_device *dev2 = NULL;
   r = ac_drm_device_initialize(fd, false, &major, &minor, &dev2);
   check(!r && dev2 == dev && ac_drm_device_get_cookie(dev) == ac_drm_device_get_cookie(dev2) &&
         ac_drm_device_get_fd(dev) != fd,
         "a second initialize on the fd shares the device (as libdrm); its fd %d is its own, not the caller's %d",
         ac_drm_device_get_fd(dev), fd);
   ac_drm_device_deinitialize(dev2);
   struct util_sync_provider *p = ac_drm_device_get_sync_provider(dev);

   /* ---- 2. ac_query_gpu_info, ac_print_gpu_info ---- */
   printf("== 2. ac_query_gpu_info\n");
   static struct radeon_info info;
   info.drm_major = major;
   info.drm_minor = minor;
   bool qok = ac_query_gpu_info(fd, dev, &info, true, true);
   check(qok, "ac_query_gpu_info(require_pci_bus_info)");
   if (!qok)
      return 1;
   fflush(stdout);
   ac_print_gpu_info(stdout, &info, fd);
   fflush(stdout);

   /* ---- 3. assertions ---- */
   printf("== 3. radeon_info against the kernel and the firmware files\n");
   check(info.family == CHIP_PHOENIX && info.gfx_level == GFX11, "family %s (%d), gfx_level %d: CHIP_PHOENIX, GFX11",
         ac_get_family_name(info.family), info.family, info.gfx_level);
   check(info.num_cu == 12, "num_cu %u == 12", info.num_cu);
   uint32_t gb = 0;
   r = ac_drm_read_mm_registers(dev, 0x263e, 1, 0xffffffff, 0, &gb);
   check(!r && info.gb_addr_config == 0x242 && gb == info.gb_addr_config,
         "gb_addr_config 0x%x == 0x242 == read_mm_registers(GB_ADDR_CONFIG) 0x%x", info.gb_addr_config, gb);
   struct drm_amdgpu_memory_info mem = {0};
   r = ac_drm_query_info(dev, AMDGPU_INFO_MEMORY, sizeof(mem), &mem);
   uint64_t vram = gi.domain_size[1], gtt = gi.domain_size[0];
   ac_haiku_heap_caps(&vram, &gtt);	/* what one process can map */
   uint64_t vram_kb = DIV_ROUND_UP(align64(vram, 256ull << 20), 1024);	/* fix_vram_size */
   uint64_t gtt_kb = DIV_ROUND_UP(gtt, 1024);
   check(!r && mem.vram.total_heap_size == vram && mem.gtt.total_heap_size == gtt &&
         info.vram_size_kb == vram_kb && info.gart_size_kb == gtt_kb,
         "vram_size_kb %u (GET_INFO domain_size[1] %llu, capped, 256 MiB aligned as fix_vram_size) gart_size_kb %u "
         "(domain_size[0] %llu, capped); AMDGPU_INFO_MEMORY totals equal GET_INFO capped by ac_haiku_heap_caps",
         info.vram_size_kb, (unsigned long long)gi.domain_size[1], info.gart_size_kb,
         (unsigned long long)gi.domain_size[0]);

   static const struct { const char *what, *file; uint32_t type, *ver; } kFw[] = {
      { "ME", "gc_11_0_1_me.bin", AMDGPU_INFO_FW_GFX_ME, &info.me_fw_version },
      { "PFP", "gc_11_0_1_pfp.bin", AMDGPU_INFO_FW_GFX_PFP, &info.pfp_fw_version },
      { "MEC", "gc_11_0_1_mec.bin", AMDGPU_INFO_FW_GFX_MEC, &info.mec_fw_version },
   };
   for (unsigned i = 0; i < 3; i++) {
      uint32_t kv = 0, kf = 0, fv = 0, ff = 0;
      r = ac_drm_query_firmware_version(dev, kFw[i].type, 0, 0, &kv, &kf);
      bool have = fw_header(kFw[i].file, &fv, &ff);
      check(!r && have && *kFw[i].ver == kv && kv == fv,
            "%s fw: radeon_info %u, FW_VERSION %u (feature %u), %s header %u (feature %u)", kFw[i].what,
            *kFw[i].ver, kv, kf, kFw[i].file, fv, ff);
   }
   /* SDMA follows GET_INFO engine_mask: 1 by default (D15), 0 with gpu3d_user_dma false; COMPUTE too (step 13:
    * 1 with gpu3d_user_compute true, 0 by default, D19) */
   unsigned want_sdma = (gi.engine_mask >> GPU3D_ENGINE_DMA) & 1;
   unsigned want_cmp = (gi.engine_mask >> GPU3D_ENGINE_COMPUTE) & 1;
   check(info.ip[AMD_IP_GFX].num_queues == 1 && info.ip[AMD_IP_SDMA].num_queues == want_sdma &&
         info.ip[AMD_IP_COMPUTE].num_queues == want_cmp,
         "queues: GFX %u (want 1), SDMA %u (want %u), COMPUTE %u (want %u; GET_INFO engine_mask 0x%x)",
         info.ip[AMD_IP_GFX].num_queues, info.ip[AMD_IP_SDMA].num_queues, want_sdma,
         info.ip[AMD_IP_COMPUTE].num_queues, want_cmp, gi.engine_mask);
   check(info.has_syncobj && info.has_timeline_syncobj && info.userq_ip_mask == 0,
         "has_syncobj %d, has_timeline_syncobj %d, userq_ip_mask 0x%x", info.has_syncobj,
         info.has_timeline_syncobj, info.userq_ip_mask);
   check(strstr(info.marketing_name, "780M") != NULL, "marketing_name \"%s\" (pci %04x:%04x rev %02x)",
         info.marketing_name, gi.pci_device, gi.pci_device, gi.pci_revision);
   check(info.pci.valid && info.pci.domain == 0 && info.pci.bus == (gi.pci_location >> 16 & 0xff) &&
         info.pci.dev == (gi.pci_location >> 8 & 0x1f) && info.pci.func == (gi.pci_location & 7),
         "pci %04x:%02x:%02x.%x valid %d == GET_INFO pci_location 0x%06x", info.pci.domain, info.pci.bus,
         info.pci.dev, info.pci.func, info.pci.valid, gi.pci_location);
   check(!info.kernel_has_modifiers && info.has_vm_always_valid, "kernel_has_modifiers %d (want 0), "
         "has_vm_always_valid %d", info.kernel_has_modifiers, info.has_vm_always_valid);
   uint32_t a32 = 0, prt = 0;
   int r1 = ac_drm_query_sw_info(dev, amdgpu_sw_info_address32_hi, &a32);
   int r2 = ac_drm_query_sw_info(dev, amdgpu_sw_info_address_prt_wa_control_bit, &prt);
   check(!r1 && !r2 && info.address32_hi == a32 && a32 == 0xffff8000u && prt == 46,
         "address32_hi 0x%x (high 32-bit range), prt_wa_control_bit %u (libdrm: last bit of high_va_offset ^ "
         "high_va_max, minus 1)", a32, prt);

   /* ---- 4. the seam smoke ---- */
   printf("== 4. seam smoke through ac_drm_*\n");
   uint32_t vm_tl = 0, tl = 0, tlb = 0, bin = 0;
   r = ac_drm_cs_create_syncobj2(dev, 0, &vm_tl);
   r |= ac_drm_cs_create_syncobj2(dev, 0, &tl);
   r |= ac_drm_cs_create_syncobj2(dev, 0, &tlb);
   check(!r && vm_tl && tl && tlb, "cs_create_syncobj2 x3: %u %u %u", vm_tl, tl, tlb);
   struct buf data, ib, fence;
   bool bok = buf_new(dev, &data, 64 * 1024, AMDGPU_GEM_DOMAIN_GTT, vm_tl, 1) &&
              buf_new(dev, &ib, 4096, AMDGPU_GEM_DOMAIN_GTT, 0, 0) &&
              buf_new(dev, &fence, 4096, AMDGPU_GEM_DOMAIN_VRAM, 0, 0);
   uint64_t one = 1;
   r = ac_drm_cs_syncobj_timeline_wait(dev, &vm_tl, &one, 1, abs_in(1000000000), 0, NULL);
   check(!r, "va_op_raw2 signalled the vm timeline at point 1: timeline_wait %s", err(r));
   if (!bok)
      return 1;

   uint32_t ctx = 0;
   r = ac_drm_cs_ctx_create2(dev, AMDGPU_CTX_PRIORITY_NORMAL, &ctx);
   check(!r && ctx != 0, "cs_ctx_create2(NORMAL): ctx %u, %s", ctx, err(r));
   uint32_t hctx = 0;
   r = ac_drm_cs_ctx_create2(dev, AMDGPU_CTX_PRIORITY_HIGH, &hctx);
   check(r == -EACCES, "cs_ctx_create2(HIGH): %s (want -EACCES, RADV's not-permitted probe)", err(r));

   /* the IB: three dwords of pattern into data */
   const uint32_t pat[3] = { 0xcafe0001, 0xcafe0002, 0xcafe0003 };
   uint32_t ndw = ib_write(ib.cpu, data.va, pat, 3);
   struct drm_amdgpu_cs_chunk_data ibd = { .ib_data = { .va_start = ib.va, .ib_bytes = ndw * 4,
                                                        .ip_type = AMDGPU_HW_IP_GFX } };
   struct drm_amdgpu_cs_chunk_data fdat;
   ac_drm_cs_chunk_fence_info_to_data(fence.handle, 0, &fdat);
   struct drm_amdgpu_cs_chunk_syncobj sig1 = { .handle = tl, .point = 1 };
   struct drm_amdgpu_bo_list_entry ents[3] = { { data.handle, 0 }, { ib.handle, 0 }, { fence.handle, 0 } };
   struct drm_amdgpu_bo_list_in bl = { .operation = ~0u, .list_handle = ~0u, .bo_number = 3,
                                       .bo_info_size = sizeof(ents[0]), .bo_info_ptr = (uintptr_t)ents };
   struct drm_amdgpu_cs_chunk ch[4] = {
      chunk(AMDGPU_CHUNK_ID_IB, &ibd, sizeof(struct drm_amdgpu_cs_chunk_ib)),
      chunk(AMDGPU_CHUNK_ID_FENCE, &fdat, sizeof(struct drm_amdgpu_cs_chunk_fence)),
      chunk(AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, &sig1, sizeof(sig1)),
      chunk(AMDGPU_CHUNK_ID_BO_HANDLES, &bl, sizeof(bl)),
   };
   uint64_t seq = 0;
   r = ac_drm_cs_submit_raw2(dev, ctx, 0, 4, ch, &seq);
   check(!r && seq != 0, "cs_submit_raw2: IB (%u dwords) + user fence + timeline signal %u@1 + 3 BOs: seq %llu, %s",
         ndw, tl, (unsigned long long)seq, err(r));
   uint32_t expired = 0;
   r = ac_drm_cs_query_fence_status(dev, ctx, AMDGPU_HW_IP_GFX, 0, 0, seq, 1000000000ull, 0, &expired);
   check(!r && expired, "cs_query_fence_status(seq %llu, 1 s): expired %u, %s", (unsigned long long)seq, expired,
         err(r));
   r = ac_drm_cs_syncobj_timeline_wait(dev, &tl, &one, 1, abs_in(1000000000), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
   check(!r, "cs_syncobj_timeline_wait(%u@1): %s", tl, err(r));
   volatile uint32_t *d = data.cpu;
   volatile uint64_t *uf = (volatile uint64_t *)fence.cpu;
   check(d[0] == pat[0] && d[1] == pat[1] && d[2] == pat[2] && d[3] == 0,
         "the pattern: %08x %08x %08x (then %08x)", d[0], d[1], d[2], d[3]);
   check(*uf == seq, "user fence (VRAM BO, offset 0) = %llu == seq", (unsigned long long)*uf);
   uint64_t qv = 0;
   r = ac_drm_cs_syncobj_query2(dev, &tl, &qv, 1, 0);
   check(!r && qv == 1, "cs_syncobj_query2(%u): %llu", tl, (unsigned long long)qv);
   bool busy = true;
   r = ac_drm_bo_wait_for_idle(dev, data.bo, 1000000000ull, &busy);
   check(!r && !busy, "bo_wait_for_idle(data): busy %d, %s", busy, err(r));

   /* a zero-IB dependency submit: waits tl@1, signals tl@2 */
   struct drm_amdgpu_cs_chunk_data zib = { .ib_data = { .ib_bytes = 0, .ip_type = AMDGPU_HW_IP_GFX } };
   struct drm_amdgpu_cs_chunk_syncobj w1 = { .handle = tl, .point = 1 }, s2 = { .handle = tl, .point = 2 };
   struct drm_amdgpu_cs_chunk zch[3] = {
      chunk(AMDGPU_CHUNK_ID_IB, &zib, sizeof(struct drm_amdgpu_cs_chunk_ib)),
      chunk(AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT, &w1, sizeof(w1)),
      chunk(AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, &s2, sizeof(s2)),
   };
   uint64_t seq2 = 0;
   r = ac_drm_cs_submit_raw2(dev, ctx, 0, 3, zch, &seq2);
   uint64_t two = 2;
   int rw = ac_drm_cs_syncobj_timeline_wait(dev, &tl, &two, 1, abs_in(1000000000), 0, NULL);
   expired = 0;
   int rq = ac_drm_cs_query_fence_status(dev, ctx, AMDGPU_HW_IP_GFX, 0, 0, seq2, 1000000000ull, 0, &expired);
   check(!r && seq2 > seq && !rw && !rq && expired, "zero-IB dependency submit (an empty IB chunk names GFX ring 0;"
         " waits %u@1, signals %u@2): seq %llu, %s; tl@2 wait %s; fence status expired %u", tl, tl,
         (unsigned long long)seq2, err(r), err(rw), expired);

   /* wait-before-submit: a job waiting on tlb@1 (WAIT_FOR_SUBMIT, nothing queued yet) holds; a CPU signal
    * of tlb@1 releases it */
   const uint32_t pat2[2] = { 0xbeef0001, 0xbeef0002 };
   ndw = ib_write(ib.cpu + 64, data.va + 64, pat2, 2);
   struct drm_amdgpu_cs_chunk_data ibd3 = { .ib_data = { .va_start = ib.va + 256, .ib_bytes = ndw * 4,
                                                         .ip_type = AMDGPU_HW_IP_GFX } };
   struct drm_amdgpu_cs_chunk_syncobj wb = { .handle = tlb, .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
                                             .point = 1 };
   struct drm_amdgpu_cs_chunk_syncobj s3 = { .handle = tl, .point = 3 };
   struct drm_amdgpu_cs_chunk wch[4] = {
      chunk(AMDGPU_CHUNK_ID_IB, &ibd3, sizeof(struct drm_amdgpu_cs_chunk_ib)),
      chunk(AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT, &wb, sizeof(wb)),
      chunk(AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, &s3, sizeof(s3)),
      chunk(AMDGPU_CHUNK_ID_BO_HANDLES, &bl, sizeof(bl)),
   };
   uint64_t seq3 = 0;
   r = ac_drm_cs_submit_raw2(dev, ctx, 0, 4, wch, &seq3);
   snooze(100000);
   expired = 1;
   rq = ac_drm_cs_query_fence_status(dev, ctx, AMDGPU_HW_IP_GFX, 0, 0, seq3, 0, 0, &expired);
   bool held = !rq && !expired && d[16] == 0;
   uint64_t three = 3;
   int rt = ac_drm_cs_syncobj_timeline_wait(dev, &tl, &three, 1, abs_in(10000000), 0, NULL);
   check(!r && held && rt == -ETIME, "wait-before-submit: submit %s (seq %llu); after 100 ms not run (fence "
         "status %s, expired %u, data[16] %08x), tl@3 wait 10 ms: %s (want -ETIME)", err(r),
         (unsigned long long)seq3, err(rq), expired, d[16], err(rt));
   r = p->timeline_signal(p, &tlb, &one, 1);
   rw = ac_drm_cs_syncobj_timeline_wait(dev, &tl, &three, 1, abs_in(1000000000), 0, NULL);
   check(!r && !rw && d[16] == pat2[0] && d[17] == pat2[1], "CPU timeline_signal %u@1 (%s) released it: tl@3 %s, "
         "data[16..17] %08x %08x", tlb, err(r), err(rw), d[16], d[17]);

   /* CPU waits on unqueued points */
   uint64_t nine = 9;
   r = ac_drm_cs_syncobj_timeline_wait(dev, &tl, &nine, 1, abs_in(10000000), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
                                       NULL);
   int e9 = errno;	/* before the next calls overwrite it */
   rw = ac_drm_cs_syncobj_timeline_wait(dev, &tl, &nine, 1, abs_in(10000000), 0, NULL);
   int ra = ac_drm_cs_syncobj_timeline_wait(dev, &tl, &three, 1, abs_in(10000000),
                                            DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL);
   check(r == -ETIME && e9 == ETIME && rw == -EINVAL && !ra, "tl@9 unqueued: WAIT_FOR_SUBMIT %s (errno ETIME), "
         "plain %s (want -EINVAL), WAIT_AVAILABLE of the queued tl@3 %s", err(r), err(rw), err(ra));

   /* binary syncobjs, created signalled and by use; the type is fixed by the first use */
   r = ac_drm_cs_create_syncobj2(dev, DRM_SYNCOBJ_CREATE_SIGNALED, &bin);
   rw = ac_drm_cs_syncobj_wait(dev, &bin, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
   int rr = p->reset(p, &bin, 1);
   int rw2 = ac_drm_cs_syncobj_wait(dev, &bin, 1, 0, 0, NULL);
   int rs = p->signal(p, &bin, 1);
   int rw3 = ac_drm_cs_syncobj_wait(dev, &bin, 1, abs_in(1000000), 0, NULL);
   int rp = ac_drm_cs_syncobj_timeline_wait(dev, &bin, &three, 1, 0, 0, NULL);
   check(!r && !rw && !rr && rw2 == -EINVAL && !rs && !rw3 && rp == -EINVAL, "binary syncobj created SIGNALED: wait"
         " %s, reset %s, wait %s (no payload: -EINVAL), signal %s, wait %s; as a timeline (point 3): %s",
         err(rw), err(rr), err(rw2), err(rs), err(rw3), err(rp));
   uint32_t tr = 0;
   r = ac_drm_cs_create_syncobj2(dev, 0, &tr);
   rw = ac_drm_cs_syncobj_transfer(dev, tr, 0, tl, 3, 0);
   rw2 = ac_drm_cs_syncobj_wait(dev, &tr, 1, abs_in(1000000), 0, NULL);
   check(!r && !rw && !rw2, "cs_syncobj_transfer(binary %u <- %u@3) %s; wait %s", tr, tl, err(rw), err(rw2));
   uint32_t bogus = 4000;
   r = ac_drm_cs_syncobj_wait(dev, &bogus, 1, 0, 0, NULL);
   check(r == -EINVAL, "wait on an unknown syncobj handle: %s", err(r));

   /* metadata: GPU3D_AMDGPU_BO_METADATA is not answered by the kernel yet */
   struct amdgpu_bo_metadata md = { .flags = 1, .tiling_info = 0x1234, .size_metadata = 4, .umd_metadata = { 7 } };
   struct amdgpu_bo_info bi;
   r = ac_drm_bo_set_metadata(dev, data.handle, &md);
   rq = ac_drm_bo_query_info(dev, data.handle, &bi);
   printf("GAP  bo_set_metadata %s, bo_query_info %s: the kernel's GPU3D_AMDGPU_BO_METADATA is B_UNSUPPORTED "
          "(gpu3d_dev.c, \"step 11\"), not checked\n", err(r), err(rq));

   /* the stubs */
   int stubs[20], ns = 0;
   uint32_t u32;
   uint64_t u64a, u64b;
   int ifd;
   ac_drm_bo nb;
   struct ac_drm_bo_import_result ir;
   stubs[ns++] = ac_drm_bo_export(dev, data.bo, amdgpu_bo_handle_type_dma_buf_fd, &u32);
   stubs[ns++] = ac_drm_bo_import(dev, amdgpu_bo_handle_type_dma_buf_fd, 3, &ir);
   stubs[ns++] = ac_drm_create_bo_from_user_mem(dev, path, 4096, &nb);
   stubs[ns++] = ac_drm_bo_va_op(dev, data.handle, 0, 4096, data.va, 0, AMDGPU_VA_OP_MAP);
   stubs[ns++] = ac_drm_va_range_query(dev, amdgpu_gpu_va_range_general, &u64a, &u64b);
   stubs[ns++] = ac_drm_cs_ctx_stable_pstate(dev, ctx, 0, 0, &u32);
   stubs[ns++] = ac_drm_cs_import_syncobj(dev, 3, &u32);
   stubs[ns++] = ac_drm_cs_syncobj_export_sync_file(dev, tl, &ifd);
   stubs[ns++] = ac_drm_cs_syncobj_import_sync_file(dev, tl, 3);
   stubs[ns++] = ac_drm_cs_syncobj_export_sync_file2(dev, tl, 1, 0, &ifd);
   stubs[ns++] = ac_drm_query_sensor_info(dev, 0, 4, &u32);
   stubs[ns++] = ac_drm_query_video_caps_info(dev, 0, 4, &u32);
   stubs[ns++] = ac_drm_query_gpuvm_fault_info(dev, 4, &u32);
   stubs[ns++] = ac_drm_vm_reserve_vmid(dev, 0);
   stubs[ns++] = ac_drm_vm_unreserve_vmid(dev, 0);
   stubs[ns++] = ac_drm_query_uq_fw_area_info(dev, AMDGPU_HW_IP_GFX, 0, NULL);
   stubs[ns++] = ac_drm_create_userqueue(dev, AMDGPU_HW_IP_GFX, 0, 0, 0, 0, 0, 0, NULL, 0, &u32);
   stubs[ns++] = ac_drm_free_userqueue(dev, 1);
   stubs[ns++] = ac_drm_userq_signal(dev, NULL);
   stubs[ns++] = ac_drm_userq_wait(dev, NULL);
   int nok = 0;
   for (int i = 0; i < ns; i++)
      nok += stubs[i] == -ENOSYS;
   check(nok == ns, "%d stubs (bo_export of a dma-buf fd and the 19 of ac_haiku_stubs.c) return -ENOSYS: %d do",
         ns, nok);
   check(p->handle_to_fd == NULL && p->fd_to_handle == NULL && p->import_sync_file == NULL &&
         p->export_sync_file == NULL && p->timeline_wait != NULL, "sync provider: no fd / sync_file ops, a "
         "timeline_wait");

   /* the provider clone keeps the client; the device survives a clone's finalize */
   struct util_sync_provider *pc = p->clone(p);
   uint32_t cs = 0;
   r = pc->create(pc, DRM_SYNCOBJ_CREATE_SIGNALED, &cs);
   rw = pc->wait(pc, &cs, 1, 0, 0, NULL);
   rr = pc->destroy(pc, cs);
   pc->finalize(pc);
   rq = ac_drm_cs_syncobj_query2(dev, &tl, &qv, 1, 0);
   check(!r && !rw && !rr && !rq && qv == 3, "provider clone: create/wait/destroy, finalize; the device still "
         "answers (tl = %llu)", (unsigned long long)qv);

   /* ---- 5. negatives ---- */
   printf("== 5. negatives\n");
   r = gpu3d_ioctl(ac_drm_device_get_fd(dev), GPU3D_OP_BASE + 0xff, &u32, sizeof(u32));
   check(r == -ENOSYS, "unknown opcode (ENOTTY from fd.cpp): %s (want -ENOSYS)", err(r));
   struct drm_amdgpu_cs_chunk nob[1] = { chunk(AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL, &s3, sizeof(s3)) };
   r = ac_drm_cs_submit_raw2(dev, ctx, 0, 1, nob, &seq);
   rw = ac_drm_cs_submit_raw2(dev, ctx, 7, 4, ch, &seq);
   rq = ac_drm_cs_query_fence_status(dev, ctx, AMDGPU_HW_IP_GFX, 1, 0, seq, 0, 0, &expired);
   check(r == -EINVAL && rw == -EINVAL && rq == -EINVAL, "submit without an IB chunk %s, with a bo_list_handle %s; "
         "fence status of ip_instance 1 %s", err(r), err(rw), err(rq));
   int nfd = open("/dev/null", O_RDWR);
   ac_drm_device *nd = NULL;
   r = ac_drm_device_initialize(nfd, false, &major, &minor, &nd);
   check(r == -ENODEV && nd == NULL, "device_initialize on /dev/null: %s", err(r));
   close(nfd);

   /* the 65th client: the caller's fd and the backend's are 2 of the driver's 64; fill the rest */
   ac_drm_cs_ctx_free(dev, ctx);
   buf_free(dev, &data);
   buf_free(dev, &ib);
   buf_free(dev, &fence);
   ac_drm_cs_destroy_syncobj(dev, vm_tl);
   ac_drm_cs_destroy_syncobj(dev, tl);
   ac_drm_cs_destroy_syncobj(dev, tlb);
   ac_drm_cs_destroy_syncobj(dev, bin);
   ac_drm_cs_destroy_syncobj(dev, tr);
   ac_drm_device_deinitialize(dev);
   int fds[64], nf = 0;
   while (nf < 64 && (fds[nf] = open(path, O_RDWR)) >= 0)
      nf++;
   r = ac_drm_device_initialize(fd, false, &major, &minor, &nd);
   check(r == -ENOMEM && nf == 63, "%d more files open (64 with the caller's): device_initialize %s (want "
         "-ENOMEM, the 65th open)", nf, err(r));
   close(fds[--nf]);
   r = ac_drm_device_initialize(fd, false, &major, &minor, &nd);
   check(!r, "one closed: device_initialize %s", err(r));
   if (!r)
      ac_drm_device_deinitialize(nd);
   while (nf > 0)
      close(fds[--nf]);

   /* initialize/deinitialize cycles: each one a new client (open, CLIENT_INIT, close) */
   for (int i = 0; i < 100; i++) {
      if (!ac_drm_device_initialize(fd, false, &major, &minor, &nd))
         ac_drm_device_deinitialize(nd);
   }
   struct counts c0 = count_now();
   long bad = 0;
   bigtime_t t0 = system_time();
   for (long i = 0; i < cycles; i++) {
      r = ac_drm_device_initialize(fd, false, &major, &minor, &nd);
      if (r || major != 3 || minor != 59) {
         if (bad++ < 5)
            printf("     cycle %ld: %s %u.%u\n", i, err(r), major, minor);
         continue;
      }
      ac_drm_device_deinitialize(nd);
   }
   bigtime_t t1 = system_time();
   struct counts c1 = count_now();
   check(bad == 0 && c1.kareas == c0.kareas && c1.ksems == c0.ksems && c1.areas == c0.areas,
         "%ld initialize/deinitialize cycles in %.1f s, %ld failed; kernel areas %ld -> %ld, kernel sems %ld -> %ld, "
         "team areas %ld -> %ld", cycles, (t1 - t0) / 1e6, bad, c0.kareas, c1.kareas, c0.ksems, c1.ksems, c0.areas,
         c1.areas);

   close(fd);
   printf("ac_info_probe: %s (%d failed)\n", sBad ? "FAIL" : "PASS", sBad);
   return sBad != 0;
}
