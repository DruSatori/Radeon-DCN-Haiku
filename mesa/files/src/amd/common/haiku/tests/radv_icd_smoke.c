/*
 * Copyright 2026 Druware
 * SPDX-License-Identifier: MIT
 *
 * radv_icd_smoke: the stage B0 check of docs/3D-MESA-BACKEND-PLAN.md section 6. Loads
 * libvulkan_radeon.so as the Vulkan loader would (no loader needed), negotiates the ICD interface,
 * creates an instance and lists the physical devices with their names. No device, no submit.
 *
 *   radv_icd_smoke [path to libvulkan_radeon.so]     exit 0 when at least one device is listed
 */
#include <dlfcn.h>
#include <stdio.h>

#include <vulkan/vulkan.h>

typedef VkResult (VKAPI_PTR *PFN_negotiate)(uint32_t *version);

int
main(int argc, char **argv)
{
   const char *path = argc > 1 ? argv[1] : "libvulkan_radeon.so";
   void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
   if (lib == NULL) {
      printf("FAIL dlopen %s: %s\n", path, dlerror());
      return 1;
   }

   PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
   PFN_negotiate negotiate = (PFN_negotiate)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   if (gipa == NULL || negotiate == NULL) {
      printf("FAIL missing ICD entry points (gipa %p, negotiate %p)\n", (void *)gipa, (void *)negotiate);
      return 1;
   }
   uint32_t icd_version = 5;
   VkResult r = negotiate(&icd_version);
   printf("ICD interface version %u (%d)\n", icd_version, r);

   PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   if (create == NULL) {
      printf("FAIL no vkCreateInstance\n");
      return 1;
   }
   const VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "radv_icd_smoke",
      .apiVersion = VK_API_VERSION_1_3,
   };
   const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   r = create(&ci, NULL, &instance);
   if (r != VK_SUCCESS) {
      printf("FAIL vkCreateInstance %d\n", r);
      return 1;
   }

   PFN_vkEnumeratePhysicalDevices enumerate =
      (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
   PFN_vkGetPhysicalDeviceProperties props =
      (PFN_vkGetPhysicalDeviceProperties)gipa(instance, "vkGetPhysicalDeviceProperties");
   PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
   VkPhysicalDevice pdevs[8];
   uint32_t count = 8;
   r = enumerate(instance, &count, pdevs);
   printf("vkEnumeratePhysicalDevices %d, %u device(s)\n", r, count);
   for (uint32_t i = 0; r >= 0 && i < count; i++) {
      VkPhysicalDeviceProperties p;
      props(pdevs[i], &p);
      printf("  [%u] %s  vendor 0x%04x device 0x%04x  api %u.%u.%u  driver 0x%x\n", i, p.deviceName, p.vendorID,
             p.deviceID, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
             VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion);
   }
   destroy(instance, NULL);

   int ok = r == VK_SUCCESS && count > 0;
   printf("%s\n", ok ? "PASS" : "FAIL");
   return ok ? 0 : 1;
}
