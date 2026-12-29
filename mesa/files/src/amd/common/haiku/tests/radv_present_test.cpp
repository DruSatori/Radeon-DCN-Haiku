/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * radv_present_test: stage B4 of docs/3D-MESA-BACKEND-PLAN.md section 6. A BWindow with a plain BView,
 * a VK_RENKU_surface on it, a swapchain, and a rotating triangle: one vkQueuePresentKHR per frame.
 *
 *   radv_present_test [seconds [fifo|immediate|mailbox [path to libvulkan_radeon.so]]]
 *
 * Defaults: 60 seconds, FIFO, libvulkan_radeon.so. Prints fps, CPU per frame and the team's area count
 * every 10 s (the area count catches a user-space leak in a soak), and at the end the CPU time of
 * the team per frame, the mean wall time of vkQueuePresentKHR (the renku back end waits for the blit,
 * copies the frame into a BBitmap and hands it to app_server there), and the CPU read speed of the
 * memory type the WSI picks for its host buffer (the presentation copy reads from it). Exit 0 when
 * every call succeeded.
 *
 * The ICD is dlopen()ed as in radv_icd_smoke, not reached through the system loader: Haiku R1/beta6's
 * vulkan_loader does not know VK_RENKU_surface (it neither lists it nor returns vkCreateSurfaceRENKU),
 * RenkuOS's loader has it as a patch.
 *
 * By default RADV gives the WSI's image -> host buffer blit to a private SDMA queue (its IB at a high VA
 * needs radeon_dcn 0.3.0-17 or later, which sign-extends the SDMA INDIRECT base); RADV_DEBUG=nodma keeps
 * the blit on the graphics queue.
 *
 * The shaders, compiled with glslangValidator -V --vn <name> (glslang 1116.0.0):
 *
 * spin.vert:
 *   #version 450
 *   layout(push_constant) uniform P { float angle; } p;
 *   layout(location = 0) out vec3 c;
 *   const vec2 pos[3] = vec2[](vec2(0.0, -0.8), vec2(0.69, 0.4), vec2(-0.69, 0.4));
 *   const vec3 col[3] = vec3[](vec3(1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0), vec3(0.0, 0.0, 1.0));
 *   void main() {
 *      float s = sin(p.angle), k = cos(p.angle);
 *      vec2 v = pos[gl_VertexIndex];
 *      gl_Position = vec4(k * v.x - s * v.y, s * v.x + k * v.y, 0.0, 1.0);
 *      c = col[gl_VertexIndex];
 *   }
 *
 * spin.frag:
 *   #version 450
 *   layout(location = 0) in vec3 c;
 *   layout(location = 0) out vec4 color;
 *   void main() { color = vec4(c, 1.0); }
 */
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

static const uint32_t spin_vert_spv[] = {
   0x07230203,0x00010000,0x0008000b,0x00000057,0x00000000,0x00020011,0x00000001,0x0006000b,
   0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
   0x0008000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x00000026,0x00000031,0x0000004b,
   0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00030005,
   0x00000008,0x00000073,0x00030005,0x00000009,0x00000050,0x00050006,0x00000009,0x00000000,
   0x6c676e61,0x00000065,0x00030005,0x0000000b,0x00000070,0x00030005,0x00000012,0x0000006b,
   0x00030005,0x00000018,0x00000076,0x00060005,0x00000026,0x565f6c67,0x65747265,0x646e4978,
   0x00007865,0x00050005,0x00000029,0x65646e69,0x6c626178,0x00000065,0x00060005,0x0000002f,
   0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x0000002f,0x00000000,0x505f6c67,
   0x7469736f,0x006e6f69,0x00070006,0x0000002f,0x00000001,0x505f6c67,0x746e696f,0x657a6953,
   0x00000000,0x00070006,0x0000002f,0x00000002,0x435f6c67,0x4470696c,0x61747369,0x0065636e,
   0x00070006,0x0000002f,0x00000003,0x435f6c67,0x446c6c75,0x61747369,0x0065636e,0x00030005,
   0x00000031,0x00000000,0x00030005,0x0000004b,0x00000063,0x00050005,0x00000053,0x65646e69,
   0x6c626178,0x00000065,0x00030047,0x00000009,0x00000002,0x00050048,0x00000009,0x00000000,
   0x00000023,0x00000000,0x00040047,0x00000026,0x0000000b,0x0000002a,0x00030047,0x0000002f,
   0x00000002,0x00050048,0x0000002f,0x00000000,0x0000000b,0x00000000,0x00050048,0x0000002f,
   0x00000001,0x0000000b,0x00000001,0x00050048,0x0000002f,0x00000002,0x0000000b,0x00000003,
   0x00050048,0x0000002f,0x00000003,0x0000000b,0x00000004,0x00040047,0x0000004b,0x0000001e,
   0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,
   0x00000020,0x00040020,0x00000007,0x00000007,0x00000006,0x0003001e,0x00000009,0x00000006,
   0x00040020,0x0000000a,0x00000009,0x00000009,0x0004003b,0x0000000a,0x0000000b,0x00000009,
   0x00040015,0x0000000c,0x00000020,0x00000001,0x0004002b,0x0000000c,0x0000000d,0x00000000,
   0x00040020,0x0000000e,0x00000009,0x00000006,0x00040017,0x00000016,0x00000006,0x00000002,
   0x00040020,0x00000017,0x00000007,0x00000016,0x00040015,0x00000019,0x00000020,0x00000000,
   0x0004002b,0x00000019,0x0000001a,0x00000003,0x0004001c,0x0000001b,0x00000016,0x0000001a,
   0x0004002b,0x00000006,0x0000001c,0x00000000,0x0004002b,0x00000006,0x0000001d,0xbf4ccccd,
   0x0005002c,0x00000016,0x0000001e,0x0000001c,0x0000001d,0x0004002b,0x00000006,0x0000001f,
   0x3f30a3d7,0x0004002b,0x00000006,0x00000020,0x3ecccccd,0x0005002c,0x00000016,0x00000021,
   0x0000001f,0x00000020,0x0004002b,0x00000006,0x00000022,0xbf30a3d7,0x0005002c,0x00000016,
   0x00000023,0x00000022,0x00000020,0x0006002c,0x0000001b,0x00000024,0x0000001e,0x00000021,
   0x00000023,0x00040020,0x00000025,0x00000001,0x0000000c,0x0004003b,0x00000025,0x00000026,
   0x00000001,0x00040020,0x00000028,0x00000007,0x0000001b,0x00040017,0x0000002c,0x00000006,
   0x00000004,0x0004002b,0x00000019,0x0000002d,0x00000001,0x0004001c,0x0000002e,0x00000006,
   0x0000002d,0x0006001e,0x0000002f,0x0000002c,0x00000006,0x0000002e,0x0000002e,0x00040020,
   0x00000030,0x00000003,0x0000002f,0x0004003b,0x00000030,0x00000031,0x00000003,0x0004002b,
   0x00000019,0x00000033,0x00000000,0x0004002b,0x00000006,0x00000045,0x3f800000,0x00040020,
   0x00000047,0x00000003,0x0000002c,0x00040017,0x00000049,0x00000006,0x00000003,0x00040020,
   0x0000004a,0x00000003,0x00000049,0x0004003b,0x0000004a,0x0000004b,0x00000003,0x0004001c,
   0x0000004c,0x00000049,0x0000001a,0x0006002c,0x00000049,0x0000004d,0x00000045,0x0000001c,
   0x0000001c,0x0006002c,0x00000049,0x0000004e,0x0000001c,0x00000045,0x0000001c,0x0006002c,
   0x00000049,0x0000004f,0x0000001c,0x0000001c,0x00000045,0x0006002c,0x0000004c,0x00000050,
   0x0000004d,0x0000004e,0x0000004f,0x00040020,0x00000052,0x00000007,0x0000004c,0x00040020,
   0x00000054,0x00000007,0x00000049,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,
   0x000200f8,0x00000005,0x0004003b,0x00000007,0x00000008,0x00000007,0x0004003b,0x00000007,
   0x00000012,0x00000007,0x0004003b,0x00000017,0x00000018,0x00000007,0x0004003b,0x00000028,
   0x00000029,0x00000007,0x0004003b,0x00000052,0x00000053,0x00000007,0x00050041,0x0000000e,
   0x0000000f,0x0000000b,0x0000000d,0x0004003d,0x00000006,0x00000010,0x0000000f,0x0006000c,
   0x00000006,0x00000011,0x00000001,0x0000000d,0x00000010,0x0003003e,0x00000008,0x00000011,
   0x00050041,0x0000000e,0x00000013,0x0000000b,0x0000000d,0x0004003d,0x00000006,0x00000014,
   0x00000013,0x0006000c,0x00000006,0x00000015,0x00000001,0x0000000e,0x00000014,0x0003003e,
   0x00000012,0x00000015,0x0004003d,0x0000000c,0x00000027,0x00000026,0x0003003e,0x00000029,
   0x00000024,0x00050041,0x00000017,0x0000002a,0x00000029,0x00000027,0x0004003d,0x00000016,
   0x0000002b,0x0000002a,0x0003003e,0x00000018,0x0000002b,0x0004003d,0x00000006,0x00000032,
   0x00000012,0x00050041,0x00000007,0x00000034,0x00000018,0x00000033,0x0004003d,0x00000006,
   0x00000035,0x00000034,0x00050085,0x00000006,0x00000036,0x00000032,0x00000035,0x0004003d,
   0x00000006,0x00000037,0x00000008,0x00050041,0x00000007,0x00000038,0x00000018,0x0000002d,
   0x0004003d,0x00000006,0x00000039,0x00000038,0x00050085,0x00000006,0x0000003a,0x00000037,
   0x00000039,0x00050083,0x00000006,0x0000003b,0x00000036,0x0000003a,0x0004003d,0x00000006,
   0x0000003c,0x00000008,0x00050041,0x00000007,0x0000003d,0x00000018,0x00000033,0x0004003d,
   0x00000006,0x0000003e,0x0000003d,0x00050085,0x00000006,0x0000003f,0x0000003c,0x0000003e,
   0x0004003d,0x00000006,0x00000040,0x00000012,0x00050041,0x00000007,0x00000041,0x00000018,
   0x0000002d,0x0004003d,0x00000006,0x00000042,0x00000041,0x00050085,0x00000006,0x00000043,
   0x00000040,0x00000042,0x00050081,0x00000006,0x00000044,0x0000003f,0x00000043,0x00070050,
   0x0000002c,0x00000046,0x0000003b,0x00000044,0x0000001c,0x00000045,0x00050041,0x00000047,
   0x00000048,0x00000031,0x0000000d,0x0003003e,0x00000048,0x00000046,0x0004003d,0x0000000c,
   0x00000051,0x00000026,0x0003003e,0x00000053,0x00000050,0x00050041,0x00000054,0x00000055,
   0x00000053,0x00000051,0x0004003d,0x00000049,0x00000056,0x00000055,0x0003003e,0x0000004b,
   0x00000056,0x000100fd,0x00010038
};
static const uint32_t spin_frag_spv[] = {
   0x07230203,0x00010000,0x0008000b,0x00000013,0x00000000,0x00020011,0x00000001,0x0006000b,
   0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
   0x0007000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x00000009,0x0000000c,0x00030010,
   0x00000004,0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
   0x00000000,0x00040005,0x00000009,0x6f6c6f63,0x00000072,0x00030005,0x0000000c,0x00000063,
   0x00040047,0x00000009,0x0000001e,0x00000000,0x00040047,0x0000000c,0x0000001e,0x00000000,
   0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,
   0x00040017,0x00000007,0x00000006,0x00000004,0x00040020,0x00000008,0x00000003,0x00000007,
   0x0004003b,0x00000008,0x00000009,0x00000003,0x00040017,0x0000000a,0x00000006,0x00000003,
   0x00040020,0x0000000b,0x00000001,0x0000000a,0x0004003b,0x0000000b,0x0000000c,0x00000001,
   0x0004002b,0x00000006,0x0000000e,0x3f800000,0x00050036,0x00000002,0x00000004,0x00000000,
   0x00000003,0x000200f8,0x00000005,0x0004003d,0x0000000a,0x0000000d,0x0000000c,0x00050051,
   0x00000006,0x0000000f,0x0000000d,0x00000000,0x00050051,0x00000006,0x00000010,0x0000000d,
   0x00000001,0x00050051,0x00000006,0x00000011,0x0000000d,0x00000002,0x00070050,0x00000007,
   0x00000012,0x0000000f,0x00000010,0x00000011,0x0000000e,0x0003003e,0x00000009,0x00000012,
   0x000100fd,0x00010038
};

#define W       512
#define H       512
#define TIMEOUT (5ull * 1000 * 1000 * 1000)

#define CHECK(call)                                                                                \
   do {                                                                                            \
      VkResult r_ = (call);                                                                        \
      if (r_ != VK_SUCCESS) {                                                                      \
         printf("FAIL %s = %d\n", #call, r_);                                                      \
         exit(1);                                                                                  \
      }                                                                                            \
   } while (0)

#define VK_FUNCS(X)                                                                                \
   X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)            \
   X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties)             \
   X(vkCreateSurfaceRENKU) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR)          \
   X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkCreateDevice) X(vkDestroyDevice)              \
   X(vkGetDeviceQueue) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
   X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkCreateImageView) X(vkDestroyImageView)        \
   X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout)                     \
   X(vkDestroyPipelineLayout) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline)                   \
   X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers)                     \
   X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdPipelineBarrier)   \
   X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdPushConstants)         \
   X(vkCmdDraw) X(vkQueueSubmit) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences)            \
   X(vkResetFences) X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkDeviceWaitIdle)                \
   X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory)    \
   X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory)

#define DECLARE(n) static PFN_##n n;
VK_FUNCS(DECLARE)

static double seconds = 60;
static VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
static const char *icd = "libvulkan_radeon.so";
static BView *view;

static double
now(void)
{
   return system_time() / 1e6;
}

static double
team_cpu(void)
{
   team_usage_info u;
   get_team_usage_info(B_CURRENT_TEAM, RUSAGE_SELF, &u);
   return (u.user_time + u.kernel_time) / 1e6;
}

/* the team's areas, to catch a user-space leak (RADV, the backend, the WSI) over a long run */
static void
team_areas(int *count, size_t *bytes)
{
   area_info ai;
   ssize_t cookie = 0;
   *count = 0;
   *bytes = 0;
   while (get_next_area_info(B_CURRENT_TEAM, &cookie, &ai) == B_OK) {
      (*count)++;
      *bytes += ai.size;
   }
}

/* CPU read speed of a memory type: the renku back end memcpy()s each frame out of the WSI's host buffer */
static void
read_speed(VkDevice dev, const VkPhysicalDeviceMemoryProperties &mp, uint32_t type, const char *what)
{
   const VkDeviceSize size = W * H * 4;
   const VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
   VkBuffer buf;
   CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, buf, &req);
   const VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, type};
   VkDeviceMemory mem;
   CHECK(vkAllocateMemory(dev, &mai, NULL, &mem));
   CHECK(vkBindBufferMemory(dev, buf, mem, 0));
   void *src;
   CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &src));
   void *dst = malloc(size);
   memset(dst, 1, size);
   const int n = 20;
   const double t0 = now();
   for (int i = 0; i < n; i++) {
      memcpy(dst, src, size);
      asm volatile("" : : "r"(dst) : "memory"); /* keep the copy: dst is never read */
   }
   const double dt = (now() - t0) / n;
   printf("read %-22s type %u (flags 0x%x): %.2f ms per %ux%u frame, %.0f MB/s\n", what, type,
          mp.memoryTypes[type].propertyFlags, dt * 1e3, W, H, size / dt / 1e6);
   free(dst);
   vkDestroyBuffer(dev, buf, NULL);
   vkFreeMemory(dev, mem, NULL);
}

static int32
render(void *)
{
   void *lib = dlopen(icd, RTLD_NOW | RTLD_LOCAL);
   if (lib == NULL) {
      printf("FAIL dlopen %s: %s\n", icd, dlerror());
      exit(1);
   }
   PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
   typedef VkResult(VKAPI_PTR * PFN_negotiate)(uint32_t *);
   PFN_negotiate negotiate = (PFN_negotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   if (gipa == NULL || negotiate == NULL) {
      printf("FAIL missing ICD entry points\n");
      exit(1);
   }
   uint32_t icd_version = 5;
   CHECK(negotiate(&icd_version));

   PFN_vkEnumerateInstanceExtensionProperties enum_ext =
      (PFN_vkEnumerateInstanceExtensionProperties)gipa(NULL, "vkEnumerateInstanceExtensionProperties");
   VkExtensionProperties ext[64];
   uint32_t n_ext = 64;
   enum_ext(NULL, &n_ext, ext);
   bool renku = false;
   for (uint32_t i = 0; i < n_ext; i++)
      renku |= !strcmp(ext[i].extensionName, VK_RENKU_SURFACE_EXTENSION_NAME);
   printf("ICD lists %s: %s\n", VK_RENKU_SURFACE_EXTENSION_NAME, renku ? "yes" : "no");

   const char *inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_RENKU_SURFACE_EXTENSION_NAME};
   const VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "radv_present_test", 1, NULL, 0,
                                  VK_API_VERSION_1_3};
   const VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 2, inst_ext};
   VkInstance inst;
   CHECK(((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst));
#define LOAD(n)                                                                                    \
   if ((n = (PFN_##n)gipa(inst, #n)) == NULL) {                                                    \
      printf("FAIL no %s\n", #n);                                                                  \
      exit(1);                                                                                     \
   }
   VK_FUNCS(LOAD)

   VkPhysicalDevice pd;
   uint32_t n = 1;
   vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (n == 0) {
      printf("FAIL no physical device\n");
      exit(1);
   }
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pd, &props);
   printf("device: %s\n", props.deviceName);
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);

   VkSurfaceCreateInfoRENKU sci = {VK_STRUCTURE_TYPE_SURFACE_CREATE_INFO_RENKU, NULL, 0, view};
   VkSurfaceKHR surface;
   CHECK(vkCreateSurfaceRENKU(inst, &sci, NULL, &surface));

   VkQueueFamilyProperties qf[8];
   uint32_t nq = 8, family = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
   while (family < nq && !(qf[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
      family++;
   VkBool32 supported = VK_FALSE;
   CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(pd, family, surface, &supported));
   if (!supported) {
      printf("FAIL queue family %u cannot present\n", family);
      exit(1);
   }

   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, family, 1, &prio};
   VkPhysicalDeviceVulkan13Features f13 = {};
   f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
   f13.dynamicRendering = VK_TRUE;
   const char *dev_ext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   const VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13, 0, 1, &qci, 0, NULL, 1, dev_ext, NULL};
   VkDevice dev;
   CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
   VkQueue queue;
   vkGetDeviceQueue(dev, family, 0, &queue);

   /* the WSI's rule for a GPU (not sw) device: the first HOST_COHERENT type the buffer allows */
   uint32_t wsi_type = UINT32_MAX, cached_type = UINT32_MAX;
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
      const VkMemoryPropertyFlags f = mp.memoryTypes[t].propertyFlags;
      if (wsi_type == UINT32_MAX && (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
         wsi_type = t;
      if (cached_type == UINT32_MAX && (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
         cached_type = t;
   }
   read_speed(dev, mp, wsi_type, "(the WSI's choice)");
   if (cached_type != UINT32_MAX && cached_type != wsi_type)
      read_speed(dev, mp, cached_type, "(HOST_CACHED)");

   VkSurfaceCapabilitiesKHR caps;
   CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &caps));
   VkExtent2D extent = caps.currentExtent;
   if (extent.width == UINT32_MAX)
      extent = {W, H};
   printf("surface %ux%u, images %u..%u\n", extent.width, extent.height, caps.minImageCount, caps.maxImageCount);

   const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
   const VkSwapchainCreateInfoKHR swci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, NULL, 0, surface,
                                          caps.minImageCount + 1, fmt, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, extent, 1,
                                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                                          VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                          VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, mode, VK_TRUE, VK_NULL_HANDLE};
   VkSwapchainKHR sc;
   CHECK(vkCreateSwapchainKHR(dev, &swci, NULL, &sc));
   VkImage images[8];
   uint32_t n_img = 8;
   CHECK(vkGetSwapchainImagesKHR(dev, sc, &n_img, images));
   VkImageView views[8];
   VkSemaphore done[8];
   const VkSemaphoreCreateInfo semci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   for (uint32_t i = 0; i < n_img; i++) {
      const VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, images[i],
                                         VK_IMAGE_VIEW_TYPE_2D, fmt, {},
                                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      CHECK(vkCreateImageView(dev, &vci, NULL, &views[i]));
      CHECK(vkCreateSemaphore(dev, &semci, NULL, &done[i]));
   }
   VkSemaphore acquired;
   CHECK(vkCreateSemaphore(dev, &semci, NULL, &acquired));

   /* the pipeline: no vertex input, the angle as a push constant, dynamic rendering into fmt */
   const VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float)};
   const VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
   VkShaderModule vs, fs;
   const VkShaderModuleCreateInfo vsci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                          sizeof(spin_vert_spv), spin_vert_spv};
   const VkShaderModuleCreateInfo fsci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                          sizeof(spin_frag_spv), spin_frag_spv};
   CHECK(vkCreateShaderModule(dev, &vsci, NULL, &vs));
   CHECK(vkCreateShaderModule(dev, &fsci, NULL, &fs));
   const VkPipelineShaderStageCreateInfo stages[2] = {
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL},
      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL},
   };
   const VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   const VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                      NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
   const VkViewport viewport = {0, 0, (float)extent.width, (float)extent.height, 0, 1};
   const VkRect2D scissor = {{0, 0}, extent};
   const VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0,
                                                  1, &viewport, 1, &scissor};
   VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
   rs.polygonMode = VK_POLYGON_MODE_FILL;
   rs.cullMode = VK_CULL_MODE_NONE;
   rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   VkPipelineColorBlendAttachmentState cba = {};
   cba.colorWriteMask = 0xf;
   const VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                    NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba, {}};
   const VkPipelineRenderingCreateInfo prci = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &fmt,
                                               VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
   VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prci};
   gpci.stageCount = 2;
   gpci.pStages = stages;
   gpci.pVertexInputState = &vi;
   gpci.pInputAssemblyState = &ia;
   gpci.pViewportState = &vps;
   gpci.pRasterizationState = &rs;
   gpci.pMultisampleState = &ms;
   gpci.pColorBlendState = &cbs;
   gpci.layout = pl;
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

   const VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
   const VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                             VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
   VkCommandBuffer cb;
   CHECK(vkAllocateCommandBuffers(dev, &cbai, &cb));
   const VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
   VkFence fence;
   CHECK(vkCreateFence(dev, &fci, NULL, &fence));

   /* one frame in flight: the fence guards the command buffer and the acquire semaphore */
   const double start = now(), cpu_start = team_cpu();
   double report = start + 10, present_time = 0;
   unsigned frames = 0, last_frames = 0, suboptimal = 0;
   double last = start, last_cpu = cpu_start;
   int areas;
   size_t area_bytes;
   team_areas(&areas, &area_bytes);
   printf("  0.0 s: team areas %d (%zu KiB)\n", areas, area_bytes / 1024);
   for (double t = start; t - start < seconds; t = now()) {
      CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, TIMEOUT));
      CHECK(vkResetFences(dev, 1, &fence));
      uint32_t idx;
      VkResult r = vkAcquireNextImageKHR(dev, sc, TIMEOUT, acquired, VK_NULL_HANDLE, &idx);
      if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
         printf("FAIL vkAcquireNextImageKHR = %d at frame %u\n", r, frames);
         exit(1);
      }

      CHECK(vkResetCommandBuffer(cb, 0));
      const VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                           VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
      CHECK(vkBeginCommandBuffer(cb, &bi));
      VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0,
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                VK_QUEUE_FAMILY_IGNORED, images[idx], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
      VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      att.imageView = views[idx];
      att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att.clearValue.color = {{0.1f, 0.1f, 0.15f, 1.0f}};
      VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
      ri.renderArea = scissor;
      ri.layerCount = 1;
      ri.colorAttachmentCount = 1;
      ri.pColorAttachments = &att;
      vkCmdBeginRendering(cb, &ri);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      const float angle = (float)((t - start) * M_PI / 2); /* one turn in 4 s */
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(angle), &angle);
      vkCmdDraw(cb, 3, 1, 0, 0);
      vkCmdEndRendering(cb);
      b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      b.dstAccessMask = 0;
      b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                           0, 0, NULL, 0, NULL, 1, &b);
      CHECK(vkEndCommandBuffer(cb));

      const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      const VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 1, &acquired, &wait_stage, 1, &cb, 1, &done[idx]};
      CHECK(vkQueueSubmit(queue, 1, &si, fence));

      const VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &done[idx], 1, &sc, &idx, NULL};
      const double p0 = now();
      r = vkQueuePresentKHR(queue, &pi);
      present_time += now() - p0;
      if (r == VK_SUBOPTIMAL_KHR)
         suboptimal++;
      else if (r != VK_SUCCESS) {
         printf("FAIL vkQueuePresentKHR = %d at frame %u\n", r, frames);
         exit(1);
      }
      frames++;

      if (t >= report) {
         const double c = team_cpu();
         team_areas(&areas, &area_bytes);
         printf("%5.1f s: %u frames, %.1f fps, team CPU %.2f ms per frame, team areas %d (%zu KiB)\n", t - start,
                frames, (frames - last_frames) / (t - last), (c - last_cpu) / (frames - last_frames) * 1e3, areas,
                area_bytes / 1024);
         fflush(stdout);
         last_frames = frames;
         last = t;
         last_cpu = c;
         report += 10;
      }
   }
   CHECK(vkDeviceWaitIdle(dev));
   const double wall = now() - start, cpu = team_cpu() - cpu_start;
   printf("%u frames, one present each (%u suboptimal), in %.1f s: %.1f fps, %s\n", frames, suboptimal, wall,
          frames / wall, mode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : mode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX" : "IMMEDIATE");
   printf("vkQueuePresentKHR: %.2f ms mean wall time per present\n", present_time / frames * 1e3);
   printf("team CPU: %.2f ms per frame, %.0f%% of one core\n", cpu / frames * 1e3, cpu / wall * 100);

   vkDestroyFence(dev, fence, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyShaderModule(dev, vs, NULL);
   vkDestroyShaderModule(dev, fs, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroySemaphore(dev, acquired, NULL);
   for (uint32_t i = 0; i < n_img; i++) {
      vkDestroySemaphore(dev, done[i], NULL);
      vkDestroyImageView(dev, views[i], NULL);
   }
   vkDestroySwapchainKHR(dev, sc, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroySurfaceKHR(inst, surface, NULL);
   vkDestroyInstance(inst, NULL);
   printf("PASS\n");
   fflush(stdout);
   be_app->PostMessage(B_QUIT_REQUESTED);
   return 0;
}

class App : public BApplication {
 public:
   App() : BApplication("application/x-vnd.radeon-dcn-radv-present-test") {}

   void ReadyToRun()
   {
      BWindow *win = new BWindow(BRect(100, 100, 100 + W - 1, 100 + H - 1), "radv_present_test", B_TITLED_WINDOW,
                                 B_NOT_RESIZABLE | B_NOT_ZOOMABLE);
      view = new BView(win->Bounds(), "vulkan", B_FOLLOW_ALL, 0);
      win->AddChild(view);
      win->Show();
      resume_thread(spawn_thread(render, "render", B_NORMAL_PRIORITY, NULL));
   }
};

int
main(int argc, char **argv)
{
   if (argc > 1)
      seconds = atof(argv[1]);
   if (argc > 2)
      mode = !strcmp(argv[2], "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR
             : !strcmp(argv[2], "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                                           : VK_PRESENT_MODE_FIFO_KHR;
   if (argc > 3)
      icd = argv[3];
   App app;
   app.Run();
   return 0;
}
