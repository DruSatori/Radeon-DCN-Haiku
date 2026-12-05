/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * radv_draw_test: stage B3 of docs/3D-MESA-BACKEND-PLAN.md section 6, offscreen, no WSI, through the
 * system Vulkan loader (as radv_submit_test).
 *
 *   1. vkCmdClearColorImage on a 256x256 optimal-tiling R8G8B8A8_UNORM image, copy to a host-visible
 *      buffer, every pixel checked on the CPU.
 *   2. Dynamic rendering into the same image (loadOp CLEAR), one triangle from a hand-written vertex +
 *      fragment shader, copy to a host-visible buffer; every pixel more than 1 px from a triangle edge
 *      is checked: inside = the fragment colour, outside = the clear colour.
 *
 *   radv_draw_test [iterations [ppm]]    default 1 iteration, image of the first draw to radv_draw_test.ppm
 *
 * The clear colours change every iteration and the host buffers are zeroed before each, so a stale
 * result cannot pass. Exit 0 when every check of every iteration passed.
 *
 * The shaders, compiled with glslangValidator -V --vn <name> (glslang 1116.0.0):
 *
 * tri.vert:
 *   #version 450
 *   const vec2 pos[3] = vec2[](vec2(0.0, -0.75), vec2(0.75, 0.75), vec2(-0.75, 0.75));
 *   void main() { gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0); }
 *
 * tri.frag:
 *   #version 450
 *   layout(location = 0) out vec4 color;
 *   void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>

/* glslangValidator -V --vn tri_vert_spv tri.vert; glslangValidator -V --vn tri_frag_spv tri.frag */
static const uint32_t tri_vert_spv[] = {
   0x07230203,0x00010000,0x0008000b,0x00000028,0x00000000,0x00020011,0x00000001,0x0006000b,
   0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
   0x0007000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000d,0x0000001b,0x00030003,
   0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00060005,0x0000000b,
   0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x0000000b,0x00000000,0x505f6c67,
   0x7469736f,0x006e6f69,0x00070006,0x0000000b,0x00000001,0x505f6c67,0x746e696f,0x657a6953,
   0x00000000,0x00070006,0x0000000b,0x00000002,0x435f6c67,0x4470696c,0x61747369,0x0065636e,
   0x00070006,0x0000000b,0x00000003,0x435f6c67,0x446c6c75,0x61747369,0x0065636e,0x00030005,
   0x0000000d,0x00000000,0x00060005,0x0000001b,0x565f6c67,0x65747265,0x646e4978,0x00007865,
   0x00050005,0x0000001e,0x65646e69,0x6c626178,0x00000065,0x00030047,0x0000000b,0x00000002,
   0x00050048,0x0000000b,0x00000000,0x0000000b,0x00000000,0x00050048,0x0000000b,0x00000001,
   0x0000000b,0x00000001,0x00050048,0x0000000b,0x00000002,0x0000000b,0x00000003,0x00050048,
   0x0000000b,0x00000003,0x0000000b,0x00000004,0x00040047,0x0000001b,0x0000000b,0x0000002a,
   0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,
   0x00040017,0x00000007,0x00000006,0x00000004,0x00040015,0x00000008,0x00000020,0x00000000,
   0x0004002b,0x00000008,0x00000009,0x00000001,0x0004001c,0x0000000a,0x00000006,0x00000009,
   0x0006001e,0x0000000b,0x00000007,0x00000006,0x0000000a,0x0000000a,0x00040020,0x0000000c,
   0x00000003,0x0000000b,0x0004003b,0x0000000c,0x0000000d,0x00000003,0x00040015,0x0000000e,
   0x00000020,0x00000001,0x0004002b,0x0000000e,0x0000000f,0x00000000,0x00040017,0x00000010,
   0x00000006,0x00000002,0x0004002b,0x00000008,0x00000011,0x00000003,0x0004001c,0x00000012,
   0x00000010,0x00000011,0x0004002b,0x00000006,0x00000013,0x00000000,0x0004002b,0x00000006,
   0x00000014,0xbf400000,0x0005002c,0x00000010,0x00000015,0x00000013,0x00000014,0x0004002b,
   0x00000006,0x00000016,0x3f400000,0x0005002c,0x00000010,0x00000017,0x00000016,0x00000016,
   0x0005002c,0x00000010,0x00000018,0x00000014,0x00000016,0x0006002c,0x00000012,0x00000019,
   0x00000015,0x00000017,0x00000018,0x00040020,0x0000001a,0x00000001,0x0000000e,0x0004003b,
   0x0000001a,0x0000001b,0x00000001,0x00040020,0x0000001d,0x00000007,0x00000012,0x00040020,
   0x0000001f,0x00000007,0x00000010,0x0004002b,0x00000006,0x00000022,0x3f800000,0x00040020,
   0x00000026,0x00000003,0x00000007,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,
   0x000200f8,0x00000005,0x0004003b,0x0000001d,0x0000001e,0x00000007,0x0004003d,0x0000000e,
   0x0000001c,0x0000001b,0x0003003e,0x0000001e,0x00000019,0x00050041,0x0000001f,0x00000020,
   0x0000001e,0x0000001c,0x0004003d,0x00000010,0x00000021,0x00000020,0x00050051,0x00000006,
   0x00000023,0x00000021,0x00000000,0x00050051,0x00000006,0x00000024,0x00000021,0x00000001,
   0x00070050,0x00000007,0x00000025,0x00000023,0x00000024,0x00000013,0x00000022,0x00050041,
   0x00000026,0x00000027,0x0000000d,0x0000000f,0x0003003e,0x00000027,0x00000025,0x000100fd,
   0x00010038
};
static const uint32_t tri_frag_spv[] = {
   0x07230203,0x00010000,0x0008000b,0x0000000d,0x00000000,0x00020011,0x00000001,0x0006000b,
   0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
   0x0006000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x00000009,0x00030010,0x00000004,
   0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,
   0x00040005,0x00000009,0x6f6c6f63,0x00000072,0x00040047,0x00000009,0x0000001e,0x00000000,
   0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,
   0x00040017,0x00000007,0x00000006,0x00000004,0x00040020,0x00000008,0x00000003,0x00000007,
   0x0004003b,0x00000008,0x00000009,0x00000003,0x0004002b,0x00000006,0x0000000a,0x00000000,
   0x0004002b,0x00000006,0x0000000b,0x3f800000,0x0007002c,0x00000007,0x0000000c,0x0000000a,
   0x0000000b,0x0000000a,0x0000000b,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,
   0x000200f8,0x00000005,0x0003003e,0x00000009,0x0000000c,0x000100fd,0x00010038
};

#define W        256
#define H        256
#define SIZE     (W * H * 4)
#define TIMEOUT  (5ull * 1000 * 1000 * 1000)
#define TRI_RGBA 0xff00ff00u /* vec4(0, 1, 0, 1) as R8G8B8A8_UNORM read as a little-endian dword */

#define CHECK(call)                                                                                \
   do {                                                                                            \
      VkResult r_ = (call);                                                                        \
      if (verbose || r_ != VK_SUCCESS)                                                             \
         printf("%-60s %s (%d)\n", #call, r_ == VK_SUCCESS ? "ok" : "FAIL", r_);                   \
      fflush(stdout);                                                                              \
      if (r_ != VK_SUCCESS) {                                                                      \
         printf("FAIL\n");                                                                         \
         exit(1);                                                                                  \
      }                                                                                            \
   } while (0)

static int verbose = 1;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static VkFence fence;
static VkPhysicalDeviceMemoryProperties mp;

static uint32_t
memory_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want)
         return t;
   printf("FAIL no memory type 0x%x in 0x%x\n", want, bits);
   exit(1);
}

static VkDeviceMemory
allocate(VkMemoryRequirements req, VkMemoryPropertyFlags want)
{
   const VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
                                     memory_type(req.memoryTypeBits, want)};
   VkDeviceMemory m;
   CHECK(vkAllocateMemory(dev, &mai, NULL, &m));
   return m;
}

static VkShaderModule
shader(const uint32_t *code, size_t size)
{
   const VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, size, code};
   VkShaderModule m;
   CHECK(vkCreateShaderModule(dev, &ci, NULL, &m));
   return m;
}

static void
layout(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags src_stage,
       VkAccessFlags src, VkPipelineStageFlags dst_stage, VkAccessFlags dst)
{
   const VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, src, dst, from, to,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

/* image (TRANSFER_SRC_OPTIMAL) -> host buffer, then the host may read it */
static void
readback(VkCommandBuffer cb, VkImage img, VkBuffer buf)
{
   const VkBufferImageCopy r = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
   vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &r);
   const VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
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

static void
submit(VkCommandBuffer cb)
{
   CHECK(vkEndCommandBuffer(cb));
   const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   CHECK(vkResetFences(dev, 1, &fence));
   CHECK(vkQueueSubmit(queue, 1, &si, fence));
   CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, TIMEOUT));
   vkFreeCommandBuffers(dev, pool, 1, &cb);
}

/* exactly representable in UNORM8: k / 255 */
static VkClearColorValue
clear_value(unsigned it, unsigned salt, uint32_t *rgba)
{
   const unsigned r = (it * 37 + salt) & 0xff, g = (it * 11 + salt * 3) % 200, b = (it * 101 + salt * 7) & 0xff;
   *rgba = 0xff000000u | b << 16 | g << 8 | r;
   return (VkClearColorValue){{r / 255.0f, g / 255.0f, b / 255.0f, 1.0f}};
}

static int
check_clear(const uint32_t *p, uint32_t expect)
{
   unsigned bad = 0, first = 0;
   for (unsigned i = 0; i < W * H; i++)
      if (p[i] != expect && bad++ == 0)
         first = i;
   if (bad || verbose)
      printf("  clear: %s, %u of %u pixels wrong (expected 0x%08x)", bad ? "FAIL" : "ok", bad, W * H, expect);
   if (bad)
      printf(", first (%u,%u) = 0x%08x", first % W, first / W, p[first]);
   if (bad || verbose)
      printf("\n");
   return bad != 0;
}

/* the triangle in pixels: NDC (0,-0.75) (0.75,0.75) (-0.75,0.75) on a 256x256 viewport */
static const float tri[3][2] = {{128, 32}, {224, 224}, {32, 224}};

/* signed distance in pixels from edge a->b, positive inside (the triangle is clockwise in y-down) */
static float
edge(int a, int b, float x, float y)
{
   const float ex = tri[b][0] - tri[a][0], ey = tri[b][1] - tri[a][1];
   return (ex * (y - tri[a][1]) - ey * (x - tri[a][0])) / sqrtf(ex * ex + ey * ey);
}

static int
check_draw(const uint32_t *p, uint32_t background)
{
   unsigned in = 0, out = 0, skipped = 0, bad = 0, first = 0;
   for (unsigned y = 0; y < H; y++)
      for (unsigned x = 0; x < W; x++) {
         const float cx = x + 0.5f, cy = y + 0.5f;
         const float d = fminf(edge(0, 1, cx, cy), fminf(edge(1, 2, cx, cy), edge(2, 0, cx, cy)));
         uint32_t expect;
         if (d > 1.0f)
            expect = TRI_RGBA, in++;
         else if (d < -1.0f)
            expect = background, out++;
         else {
            skipped++; /* within 1 px of an edge: either colour, the rasterisation rules decide */
            if (p[y * W + x] == TRI_RGBA || p[y * W + x] == background)
               continue;
            expect = TRI_RGBA;
         }
         if (p[y * W + x] != expect && bad++ == 0)
            first = y * W + x;
      }
   if (bad || verbose)
      printf("  draw: %s, %u wrong; %u inside (0x%08x), %u outside (0x%08x), %u on edges\n", bad ? "FAIL" : "ok",
             bad, in, TRI_RGBA, out, background, skipped);
   if (bad)
      printf("  draw: first wrong (%u,%u) = 0x%08x\n", first % W, first / W, p[first]);
   if (verbose) {
      static const unsigned probe[][2] = {{128, 128}, {128, 60}, {60, 210}, {196, 210}, {5, 5}, {250, 5}, {128, 240}, {40, 100}};
      for (unsigned i = 0; i < sizeof(probe) / sizeof(probe[0]); i++)
         printf("    (%3u,%3u) = 0x%08x\n", probe[i][0], probe[i][1], p[probe[i][1] * W + probe[i][0]]);
   }
   return bad != 0;
}

static void
write_ppm(const char *path, const uint32_t *p)
{
   FILE *f = fopen(path, "wb");
   if (!f) {
      perror(path);
      return;
   }
   fprintf(f, "P6\n%d %d\n255\n", W, H);
   for (unsigned i = 0; i < W * H; i++) {
      const unsigned char rgb[3] = {p[i] & 0xff, p[i] >> 8 & 0xff, p[i] >> 16 & 0xff};
      fwrite(rgb, 1, 3, f);
   }
   fclose(f);
   printf("  wrote %s\n", path);
}

int
main(int argc, char **argv)
{
   const unsigned iterations = argc > 1 ? strtoul(argv[1], NULL, 0) : 1;
   const char *ppm = argc > 2 ? argv[2] : "radv_draw_test.ppm";
   const VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "radv_draw_test", 1, NULL, 0,
                                  VK_API_VERSION_1_3};
   const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance inst;
   CHECK(vkCreateInstance(&ici, NULL, &inst));

   VkPhysicalDevice pds[8], pd = VK_NULL_HANDLE;
   uint32_t n = 8;
   CHECK(vkEnumeratePhysicalDevices(inst, &n, pds));
   for (uint32_t i = 0; i < n && !pd; i++) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(pds[i], &p);
      if (p.vendorID == 0x1002) {
         pd = pds[i];
         printf("device: %s\n", p.deviceName);
      }
   }
   if (!pd) {
      printf("FAIL no AMD device\n");
      return 1;
   }
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);

   VkQueueFamilyProperties qf[8];
   uint32_t nq = 8, family = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
   while (family < nq && !(qf[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
      family++;
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &prio};
   VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                           .dynamicRendering = VK_TRUE};
   const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13,
                                   .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
   vkGetDeviceQueue(dev, family, 0, &queue);

   /* the colour image, device-local, optimal tiling */
   const VkImageCreateInfo ici2 = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D,
                                   VK_FORMAT_R8G8B8A8_UNORM, {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                   VK_IMAGE_TILING_OPTIMAL,
                                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
   VkImage img;
   CHECK(vkCreateImage(dev, &ici2, NULL, &img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, img, &req);
   VkDeviceMemory img_mem = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   CHECK(vkBindImageMemory(dev, img, img_mem, 0));
   const VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D,
                                      VK_FORMAT_R8G8B8A8_UNORM, {0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   VkImageView view;
   CHECK(vkCreateImageView(dev, &vci, NULL, &view));

   /* two host-visible readback buffers: [0] for the clear, [1] for the draw */
   VkBuffer buf[2];
   VkDeviceMemory buf_mem[2];
   uint32_t *ptr[2];
   for (int i = 0; i < 2; i++) {
      const VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, SIZE,
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
      CHECK(vkCreateBuffer(dev, &bci, NULL, &buf[i]));
      vkGetBufferMemoryRequirements(dev, buf[i], &req);
      buf_mem[i] = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      CHECK(vkBindBufferMemory(dev, buf[i], buf_mem[i], 0));
      CHECK(vkMapMemory(dev, buf_mem[i], 0, VK_WHOLE_SIZE, 0, (void **)&ptr[i]));
   }

   /* the pipeline: no vertex input, no descriptors, dynamic rendering into R8G8B8A8_UNORM */
   const VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
   VkShaderModule vs = shader(tri_vert_spv, sizeof(tri_vert_spv)), fs = shader(tri_frag_spv, sizeof(tri_frag_spv));
   const VkPipelineShaderStageCreateInfo stages[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL},
   };
   const VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   const VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                      NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
   const VkViewport viewport = {0, 0, W, H, 0, 1};
   const VkRect2D scissor = {{0, 0}, {W, H}};
   const VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0,
                                                  1, &viewport, 1, &scissor};
   const VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
   const VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   const VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
   const VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                    .attachmentCount = 1, .pAttachments = &cba};
   const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
   const VkPipelineRenderingCreateInfo prci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                               .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
   const VkGraphicsPipelineCreateInfo gpci = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                              .pNext = &prci, .stageCount = 2, .pStages = stages,
                                              .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                              .pViewportState = &vps, .pRasterizationState = &rs,
                                              .pMultisampleState = &ms, .pColorBlendState = &cbs, .layout = pl};
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

   const VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, family};
   CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
   const VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(vkCreateFence(dev, &fci, NULL, &fence));

   unsigned failed = 0;
   for (unsigned it = 0; it < iterations; it++) {
      if (verbose)
         printf("-- iteration %u\n", it);
      memset(ptr[0], 0, SIZE);
      memset(ptr[1], 0, SIZE);

      /* 1. vkCmdClearColorImage -> readback */
      uint32_t rgba_clear, rgba_bg;
      const VkClearColorValue c1 = clear_value(it, 0, &rgba_clear), c2 = clear_value(it, 1, &rgba_bg);
      VkCommandBuffer cb = begin();
      layout(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
             0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
      const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c1, 1, &range);
      layout(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
             VK_ACCESS_TRANSFER_READ_BIT);
      readback(cb, img, buf[0]);
      submit(cb);
      int bad = check_clear(ptr[0], rgba_clear);

      /* 2. dynamic rendering, loadOp CLEAR, one triangle -> readback */
      cb = begin();
      layout(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
      const VkRenderingAttachmentInfo att = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
                                             .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                             .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                             .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue.color = c2};
      const VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = scissor, .layerCount = 1,
                                  .colorAttachmentCount = 1, .pColorAttachments = &att};
      vkCmdBeginRendering(cb, &ri);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      vkCmdDraw(cb, 3, 1, 0, 0);
      vkCmdEndRendering(cb);
      layout(cb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      readback(cb, img, buf[1]);
      submit(cb);
      bad |= check_draw(ptr[1], rgba_bg);
      if (it == 0)
         write_ppm(ppm, ptr[1]);

      if (bad) {
         failed++;
         printf("  iteration %u FAIL\n", it);
      }
      if (verbose && iterations > 1)
         printf("  (quiet from now on; failures are still printed)\n");
      verbose = 0;
      if (iterations > 1 && (it + 1) % 100 == 0) {
         printf("-- %u iterations, %u failed\n", it + 1, failed);
         fflush(stdout);
      }
   }
   verbose = 1;

   vkDestroyFence(dev, fence, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyShaderModule(dev, vs, NULL);
   vkDestroyShaderModule(dev, fs, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   for (int i = 0; i < 2; i++) {
      vkUnmapMemory(dev, buf_mem[i]);
      vkDestroyBuffer(dev, buf[i], NULL);
      vkFreeMemory(dev, buf_mem[i], NULL);
   }
   vkDestroyImageView(dev, view, NULL);
   vkDestroyImage(dev, img, NULL);
   vkFreeMemory(dev, img_mem, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("%u iterations, %u failed\n%s\n", iterations, failed, failed ? "FAIL" : "PASS");
   return failed != 0;
}
