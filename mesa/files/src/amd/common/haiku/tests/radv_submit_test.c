/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * radv_submit_test: stages B1 and B2 of docs/3D-MESA-BACKEND-PLAN.md section 6, through the
 * system Vulkan loader (ICD json in add-ons/vulkan/icd.d, or VK_DRIVER_FILES).
 *
 *   B1: list the physical devices (a vulkaninfo --summary stand-in), vkCreateDevice,
 *       vkGetDeviceQueue, vkDestroyDevice.
 *   B2: vkCmdFillBuffer + vkCmdCopyBuffer into host-visible buffers with a fence; a binary semaphore
 *       between two submits; a timeline semaphore; an empty (zero-IB) submit; vkQueueWaitIdle and
 *       vkDeviceWaitIdle. Every result is checked on the CPU.
 *
 *   radv_submit_test [device]     "device" stops after B1; exit 0 when every check passed
 *
 * radv_buffer_meta_path=-1 in the environment forces the CP DMA path for fill/copy; the default on
 * GFX11 is a compute shader (ac_clear_copy_should_use_compute).
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

#define SIZE      (64 * 1024)
#define TIMEOUT   (5ull * 1000 * 1000 * 1000)

static int failures;

#define CHECK(call)                                                                                \
   do {                                                                                            \
      VkResult r_ = (call);                                                                        \
      printf("%-60s %s (%d)\n", #call, r_ == VK_SUCCESS ? "ok" : "FAIL", r_);                      \
      fflush(stdout);                                                                              \
      if (r_ != VK_SUCCESS) {                                                                      \
         printf("FAIL\n");                                                                         \
         exit(1);                                                                                  \
      }                                                                                            \
   } while (0)

static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;

static void
verify(const char *what, const uint32_t *p, uint32_t expect)
{
   unsigned bad = 0, first = 0;
   for (unsigned i = 0; i < SIZE / 4; i++)
      if (p[i] != expect && bad++ == 0)
         first = i;
   if (bad)
      printf("  %s: FAIL %u of %u dwords wrong, first [%u] = 0x%08x, expected 0x%08x\n", what, bad, SIZE / 4,
             first, p[first], expect);
   else
      printf("  %s: ok, %u dwords = 0x%08x\n", what, SIZE / 4, expect);
   fflush(stdout);
   failures += bad != 0;
}

static VkCommandBuffer
begin(void)
{
   VkCommandBuffer cb;
   const VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
   CHECK(vkAllocateCommandBuffers(dev, &ai, &cb));
   const VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
   CHECK(vkBeginCommandBuffer(cb, &bi));
   return cb;
}

/* transfer writes visible to the following transfer and to the host */
static void
barrier(VkCommandBuffer cb)
{
   const VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                        0, 1, &mb, 0, NULL, 0, NULL);
}

static VkCommandBuffer
fill(VkBuffer b, uint32_t v)
{
   VkCommandBuffer cb = begin();
   vkCmdFillBuffer(cb, b, 0, VK_WHOLE_SIZE, v);
   barrier(cb);
   CHECK(vkEndCommandBuffer(cb));
   return cb;
}

static VkCommandBuffer
copy(VkBuffer src, VkBuffer dst)
{
   VkCommandBuffer cb = begin();
   const VkBufferCopy region = {0, 0, SIZE};
   vkCmdCopyBuffer(cb, src, dst, 1, &region);
   barrier(cb);
   CHECK(vkEndCommandBuffer(cb));
   return cb;
}

static void
summary(VkPhysicalDevice *pd, uint32_t n)
{
   printf("Devices (%u):\n", n);
   for (uint32_t i = 0; i < n; i++) {
      VkPhysicalDeviceDriverProperties drv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
      VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
      vkGetPhysicalDeviceProperties2(pd[i], &p2);
      const VkPhysicalDeviceProperties *p = &p2.properties;
      printf("GPU%u:\n  apiVersion = %u.%u.%u\n  driverVersion = 0x%x\n  vendorID = 0x%04x\n  deviceID = 0x%04x\n"
             "  deviceType = %d\n  deviceName = %s\n  driverID = %d\n  driverName = %s\n  driverInfo = %s\n"
             "  conformanceVersion = %u.%u.%u.%u\n",
             i, VK_API_VERSION_MAJOR(p->apiVersion), VK_API_VERSION_MINOR(p->apiVersion),
             VK_API_VERSION_PATCH(p->apiVersion), p->driverVersion, p->vendorID, p->deviceID, p->deviceType,
             p->deviceName, drv.driverID, drv.driverName, drv.driverInfo, drv.conformanceVersion.major,
             drv.conformanceVersion.minor, drv.conformanceVersion.subminor, drv.conformanceVersion.patch);
      VkQueueFamilyProperties qf[8];
      uint32_t nq = 8;
      vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &nq, qf);
      for (uint32_t q = 0; q < nq; q++)
         printf("  queueFamily[%u] flags 0x%x count %u\n", q, qf[q].queueFlags, qf[q].queueCount);
      VkPhysicalDeviceMemoryProperties mp;
      vkGetPhysicalDeviceMemoryProperties(pd[i], &mp);
      for (uint32_t h = 0; h < mp.memoryHeapCount; h++)
         printf("  heap[%u] %" PRIu64 " MiB flags 0x%x\n", h, mp.memoryHeaps[h].size >> 20, mp.memoryHeaps[h].flags);
      for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
         printf("  type[%u] heap %u flags 0x%x\n", t, mp.memoryTypes[t].heapIndex, mp.memoryTypes[t].propertyFlags);
   }
   fflush(stdout);
}

int
main(int argc, char **argv)
{
   const int b1_only = argc > 1 && !strcmp(argv[1], "device");
   const VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "radv_submit_test", 1, NULL, 0,
                                  VK_API_VERSION_1_3};
   const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance inst;
   CHECK(vkCreateInstance(&ici, NULL, &inst));

   VkPhysicalDevice pds[8];
   uint32_t n = 8;
   CHECK(vkEnumeratePhysicalDevices(inst, &n, pds));
   summary(pds, n);
   VkPhysicalDevice pd = VK_NULL_HANDLE;
   for (uint32_t i = 0; i < n && !pd; i++) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(pds[i], &p);
      if (p.vendorID == 0x1002)
         pd = pds[i];
   }
   if (!pd) {
      printf("FAIL no AMD device\n");
      return 1;
   }

   VkQueueFamilyProperties qf[8];
   uint32_t nq = 8, family = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
   while (family < nq && !(qf[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
      family++;

   /* B1 */
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &prio};
   VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                           .timelineSemaphore = VK_TRUE};
   const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12,
                                   .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
   vkGetDeviceQueue(dev, family, 0, &queue);
   printf("vkGetDeviceQueue(family %u) %s\n", family, queue ? "ok" : "FAIL");
   if (!queue)
      return 1;
   if (b1_only) {
      vkDestroyDevice(dev, NULL);
      vkDestroyInstance(inst, NULL);
      printf("PASS (B1)\n");
      return 0;
   }

   /* B2: two host-visible coherent buffers */
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   VkBuffer buf[2];
   VkDeviceMemory mem[2];
   uint32_t *ptr[2];
   for (int i = 0; i < 2; i++) {
      const VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, SIZE,
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
      CHECK(vkCreateBuffer(dev, &bci, NULL, &buf[i]));
      VkMemoryRequirements req;
      vkGetBufferMemoryRequirements(dev, buf[i], &req);
      const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      uint32_t t = 0;
      while (t < mp.memoryTypeCount &&
             (!(req.memoryTypeBits & (1u << t)) || (mp.memoryTypes[t].propertyFlags & want) != want))
         t++;
      printf("buffer %d: memory type %u (flags 0x%x)\n", i, t, t < mp.memoryTypeCount ? mp.memoryTypes[t].propertyFlags : 0);
      const VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, t};
      CHECK(vkAllocateMemory(dev, &mai, NULL, &mem[i]));
      CHECK(vkBindBufferMemory(dev, buf[i], mem[i], 0));
      CHECK(vkMapMemory(dev, mem[i], 0, VK_WHOLE_SIZE, 0, (void **)&ptr[i]));
      memset(ptr[i], 0, SIZE);
   }

   const VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, family};
   CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
   const VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(dev, &fci, NULL, &fence));

   /* 1. fill then copy in one command buffer, fence */
   printf("-- 1: fill + copy, one submit, fence\n");
   VkCommandBuffer cb = begin();
   vkCmdFillBuffer(cb, buf[0], 0, VK_WHOLE_SIZE, 0xa5a5a5a5);
   barrier(cb);
   const VkBufferCopy region = {0, 0, SIZE};
   vkCmdCopyBuffer(cb, buf[0], buf[1], 1, &region);
   barrier(cb);
   CHECK(vkEndCommandBuffer(cb));
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   CHECK(vkQueueSubmit(queue, 1, &si, fence));
   CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, TIMEOUT));
   verify("fill src", ptr[0], 0xa5a5a5a5);
   verify("copy dst", ptr[1], 0xa5a5a5a5);

   /* 2. binary semaphore: fill (signal) -> copy (wait), fence on the second */
   printf("-- 2: binary semaphore between two submits\n");
   const VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   VkSemaphore bsem;
   CHECK(vkCreateSemaphore(dev, &sci, NULL, &bsem));
   CHECK(vkResetFences(dev, 1, &fence));
   VkCommandBuffer cb_fill = fill(buf[0], 0x11111111), cb_copy = copy(buf[0], buf[1]);
   const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
   VkSubmitInfo s1 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb_fill,
                      .signalSemaphoreCount = 1, .pSignalSemaphores = &bsem};
   VkSubmitInfo s2 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &bsem,
                      .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &cb_copy};
   CHECK(vkQueueSubmit(queue, 1, &s1, VK_NULL_HANDLE));
   CHECK(vkQueueSubmit(queue, 1, &s2, fence));
   CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, TIMEOUT));
   verify("copy dst", ptr[1], 0x11111111);

   /* 3. timeline semaphore: fill signals 1, copy waits 1 and signals 2, host waits 2 */
   printf("-- 3: timeline semaphore\n");
   const VkSemaphoreTypeCreateInfo tci = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, NULL,
                                          VK_SEMAPHORE_TYPE_TIMELINE, 0};
   const VkSemaphoreCreateInfo tsci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci};
   VkSemaphore tsem;
   CHECK(vkCreateSemaphore(dev, &tsci, NULL, &tsem));
   cb_fill = fill(buf[0], 0x22222222);
   cb_copy = copy(buf[0], buf[1]);
   const uint64_t one = 1, two = 2;
   VkTimelineSemaphoreSubmitInfo t1 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 0, NULL, 1, &one};
   VkTimelineSemaphoreSubmitInfo t2 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 1, &one, 1, &two};
   s1 = (VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &t1, .commandBufferCount = 1,
                       .pCommandBuffers = &cb_fill, .signalSemaphoreCount = 1, .pSignalSemaphores = &tsem};
   s2 = (VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &t2, .waitSemaphoreCount = 1,
                       .pWaitSemaphores = &tsem, .pWaitDstStageMask = &stage, .commandBufferCount = 1,
                       .pCommandBuffers = &cb_copy, .signalSemaphoreCount = 1, .pSignalSemaphores = &tsem};
   CHECK(vkQueueSubmit(queue, 1, &s1, VK_NULL_HANDLE));
   CHECK(vkQueueSubmit(queue, 1, &s2, VK_NULL_HANDLE));
   const VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &tsem, &two};
   CHECK(vkWaitSemaphores(dev, &wi, TIMEOUT));
   uint64_t value = 0;
   CHECK(vkGetSemaphoreCounterValue(dev, tsem, &value));
   printf("  timeline value %" PRIu64 " %s\n", value, value == 2 ? "ok" : "FAIL");
   failures += value != 2;
   verify("copy dst", ptr[1], 0x22222222);

   /* 4. empty submit (no command buffers): waits on a binary semaphore, signals the timeline and a
    * fence; RADV sends it as a zero-IB dependency job */
   printf("-- 4: empty submit (zero-IB dependency job)\n");
   CHECK(vkResetFences(dev, 1, &fence));
   cb_fill = fill(buf[1], 0x33333333);
   s1 = (VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb_fill,
                       .signalSemaphoreCount = 1, .pSignalSemaphores = &bsem};
   const uint64_t three = 3, zero = 0;
   VkTimelineSemaphoreSubmitInfo t3 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 1, &zero, 1, &three};
   s2 = (VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &t3, .waitSemaphoreCount = 1,
                       .pWaitSemaphores = &bsem, .pWaitDstStageMask = &stage, .signalSemaphoreCount = 1,
                       .pSignalSemaphores = &tsem};
   CHECK(vkQueueSubmit(queue, 1, &s1, VK_NULL_HANDLE));
   CHECK(vkQueueSubmit(queue, 1, &s2, fence));
   CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, TIMEOUT));
   CHECK(vkGetSemaphoreCounterValue(dev, tsem, &value));
   printf("  timeline value %" PRIu64 " %s\n", value, value == 3 ? "ok" : "FAIL");
   failures += value != 3;
   verify("fill dst", ptr[1], 0x33333333);

   /* 5. idle waits */
   printf("-- 5: vkQueueWaitIdle / vkDeviceWaitIdle\n");
   cb_fill = fill(buf[0], 0x44444444);
   si = (VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb_fill};
   CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(queue));
   verify("fill src", ptr[0], 0x44444444);
   cb_copy = copy(buf[0], buf[1]);
   si.pCommandBuffers = &cb_copy;
   CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   CHECK(vkDeviceWaitIdle(dev));
   verify("copy dst", ptr[1], 0x44444444);

   vkDestroySemaphore(dev, tsem, NULL);
   vkDestroySemaphore(dev, bsem, NULL);
   vkDestroyFence(dev, fence, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   for (int i = 0; i < 2; i++) {
      vkUnmapMemory(dev, mem[i]);
      vkDestroyBuffer(dev, buf[i], NULL);
      vkFreeMemory(dev, mem[i], NULL);
   }
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("%s\n", failures ? "FAIL" : "PASS");
   return failures != 0;
}
