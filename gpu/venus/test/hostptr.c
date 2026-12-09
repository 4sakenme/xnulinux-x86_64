// SPDX-License-Identifier: GPL-2.0-only
// VK_EXT_external_memory_host through the driver: memory of this process imported as a buffer's, and as a linear
// image's. The CPU writes it with no Vulkan call in between, and each time the GPU must read what was written.
// VT_ICD=path of the driver (the hosted macOS has no loader), else the loader. Prints PASS or FAIL.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FUNCS(F) \
  F(vkEnumeratePhysicalDevices) F(vkGetPhysicalDeviceProperties) F(vkGetPhysicalDeviceProperties2) \
  F(vkEnumerateDeviceExtensionProperties) F(vkGetPhysicalDeviceMemoryProperties) \
  F(vkGetPhysicalDeviceExternalBufferProperties) F(vkGetPhysicalDeviceImageFormatProperties2) F(vkCreateDevice) \
  F(vkGetDeviceQueue) F(vkCreateCommandPool) F(vkAllocateCommandBuffers) F(vkFreeCommandBuffers) \
  F(vkBeginCommandBuffer) F(vkEndCommandBuffer) F(vkQueueSubmit) F(vkQueueWaitIdle) F(vkCmdPipelineBarrier) \
  F(vkCreateBuffer) F(vkGetBufferMemoryRequirements) F(vkBindBufferMemory) F(vkCreateImage) \
  F(vkGetImageMemoryRequirements) F(vkBindImageMemory) F(vkGetImageSubresourceLayout) F(vkAllocateMemory) \
  F(vkFreeMemory) F(vkMapMemory) F(vkCmdCopyBufferToImage) F(vkCmdCopyImageToBuffer) F(vkDestroyBuffer) \
  F(vkDestroyImage) F(vkGetMemoryHostPointerPropertiesEXT)
#define DECL(f) static PFN_##f f;
FUNCS(DECL)
static PFN_vkCreateInstance vkCreateInstance;

#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s: %d\n", #x, r_); exit(1); } } while (0)
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue q;
static VkCommandPool pool;

static uint32_t memtype(uint32_t bits, VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  printf("FAIL no memory type in %#x with %#x\n", bits, want);
  exit(1);
}
static VkCommandBuffer begin(void) {
  VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
  VkCommandBuffer cb;
  CK(vkAllocateCommandBuffers(dev, &ai, &cb));
  VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
  CK(vkBeginCommandBuffer(cb, &bi));
  return cb;
}
static void run(VkCommandBuffer cb) {
  CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
  CK(vkQueueSubmit(q, 1, &si, 0));
  CK(vkQueueWaitIdle(q));
  vkFreeCommandBuffers(dev, pool, 1, &cb);
}
static void to_general(VkImage im) {
  VkImageMemoryBarrier br = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
  VkCommandBuffer cb = begin();
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &br);
  run(cb);
}
// `size` bytes at `ptr` as device memory, for what needs `types`
static VkDeviceMemory import(void *ptr, VkDeviceSize size, uint32_t types) {
  VkMemoryHostPointerPropertiesEXT hp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
  CK(vkGetMemoryHostPointerPropertiesEXT(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp));
  VkImportMemoryHostPointerInfoEXT ih = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr };
  VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ih, size, memtype(hp.memoryTypeBits & types, 0) };
  VkDeviceMemory m;
  CK(vkAllocateMemory(dev, &mai, 0, &m));
  return m;
}

int main(void) {
  const uint32_t W = 1024, H = 512;
  const char *icd = getenv("VT_ICD");
  void *lib = dlopen(icd ? icd : "libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) { printf("FAIL dlopen %s: %s\n", icd ? icd : "libvulkan.so.1", dlerror()); return 1; }
  PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, icd ? "vk_icdGetInstanceProcAddr" : "vkGetInstanceProcAddr");
  if (!gipa) { printf("FAIL no GetInstanceProcAddr\n"); return 1; }
  vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
  VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
  VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
  VkInstance inst;
  CK(vkCreateInstance(&ici, 0, &inst));
#define LOAD(f) f = (PFN_##f)gipa(inst, #f); if (!f) { printf("FAIL no %s\n", #f); return 1; }
  FUNCS(LOAD)
  uint32_t n = 1;
  vkEnumeratePhysicalDevices(inst, &n, &pd);
  if (!n) { printf("FAIL no device\n"); return 1; }
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(pd, &props);
  printf("device: %s\n", props.deviceName);
  uint32_t ne = 0;
  vkEnumerateDeviceExtensionProperties(pd, 0, &ne, 0);
  VkExtensionProperties *ex = calloc(ne, sizeof(*ex));
  vkEnumerateDeviceExtensionProperties(pd, 0, &ne, ex);
  int has = 0;
  for (uint32_t i = 0; i < ne; i++) has |= !strcmp(ex[i].extensionName, "VK_EXT_external_memory_host");
  if (!has) { printf("FAIL the device has no VK_EXT_external_memory_host\n"); return 1; }
  VkPhysicalDeviceExternalMemoryHostPropertiesEXT hprops = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
  VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hprops };
  vkGetPhysicalDeviceProperties2(pd, &p2);
  const VkDeviceSize align = hprops.minImportedHostPointerAlignment;
  printf("host pointers are imported at multiples of %llu\n", (unsigned long long)align);
  if (!align || (align & (align - 1))) { printf("FAIL that alignment\n"); return 1; }

  float pr = 1;
  VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &pr };
  const char *exts[] = { "VK_EXT_external_memory_host" };
  VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
    .enabledExtensionCount = 1, .ppEnabledExtensionNames = exts };
  CK(vkCreateDevice(pd, &dci, 0, &dev));
  vkGetDeviceQueue(dev, 0, 0, &q);
  VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
  CK(vkCreateCommandPool(dev, &pci, 0, &pool));

  const size_t N = ((size_t)W * H * 4 + align - 1) & ~(size_t)(align - 1);
  const uint32_t col[3] = { 0xff112233, 0xff445566, 0xff778899 };
  int failed = 0;
  VkMemoryRequirements mr;

  // A readback buffer and an ordinary image
  VkBufferCreateInfo rci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, N, VK_BUFFER_USAGE_TRANSFER_DST_BIT };
  VkBuffer rb;
  CK(vkCreateBuffer(dev, &rci, 0, &rb));
  vkGetBufferMemoryRequirements(dev, rb, &mr);
  VkMemoryAllocateInfo ra = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
  VkDeviceMemory rm;
  CK(vkAllocateMemory(dev, &ra, 0, &rm));
  CK(vkBindBufferMemory(dev, rb, rm, 0));
  uint32_t *back;
  CK(vkMapMemory(dev, rm, 0, N, 0, (void **)&back));
  VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = { W, H, 1 },
    .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
  VkImage im;
  CK(vkCreateImage(dev, &ii, 0, &im));
  vkGetImageMemoryRequirements(dev, im, &mr);
  VkMemoryAllocateInfo ia = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
  VkDeviceMemory imm;
  CK(vkAllocateMemory(dev, &ia, 0, &imm));
  CK(vkBindImageMemory(dev, im, imm, 0));
  to_general(im);
  VkBufferImageCopy reg = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { W, H, 1 } };

  // 1. A buffer on this process's memory
  VkPhysicalDeviceExternalBufferInfo xbi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, 0, 0, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
  VkExternalBufferProperties xbp = { VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES };
  vkGetPhysicalDeviceExternalBufferProperties(pd, &xbi, &xbp);
  if (!(xbp.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) { printf("FAIL a buffer on host memory is not importable\n"); return 1; }
  uint32_t *mem;
  if (posix_memalign((void **)&mem, align < (VkDeviceSize)getpagesize() ? (size_t)getpagesize() : align, N)) return 1;
  memset(mem, 0, N);
  VkExternalMemoryBufferCreateInfo xb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
  VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &xb, 0, N, VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
  VkBuffer sb;
  CK(vkCreateBuffer(dev, &bci, 0, &sb));
  vkGetBufferMemoryRequirements(dev, sb, &mr);
  VkDeviceMemory sm = import(mem, N, mr.memoryTypeBits);
  CK(vkBindBufferMemory(dev, sb, sm, 0));
  void *mapped = 0;
  CK(vkMapMemory(dev, sm, 0, N, 0, &mapped));
  if (mapped != mem) { printf("FAIL the imported memory maps at %p, not at its own %p\n", mapped, (void *)mem); failed = 1; }
  for (int k = 0; k < 3; k++) {
    for (size_t i = 0; i < (size_t)W * H; i++) mem[i] = col[k];
    VkCommandBuffer cb = begin();
    vkCmdCopyBufferToImage(cb, sb, im, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
    vkCmdCopyImageToBuffer(cb, im, VK_IMAGE_LAYOUT_GENERAL, rb, 1, &reg);
    run(cb);
    int ok = back[0] == col[k] && back[(size_t)W * H - 1] == col[k];
    printf("buffer on host memory: the CPU wrote %08x, the GPU read %08x ... %08x%s\n", col[k], back[0], back[(size_t)W * H - 1], ok ? "" : "  WRONG");
    failed |= !ok;
  }
  vkDestroyBuffer(dev, sb, 0);
  vkFreeMemory(dev, sm, 0);

  // 2. A linear image on this process's memory, where the device takes one
  VkPhysicalDeviceExternalImageFormatInfo xif = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
  VkPhysicalDeviceImageFormatInfo2 fi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &xif, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_TYPE_2D,
    VK_IMAGE_TILING_LINEAR, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0 };
  VkExternalImageFormatProperties xip = { VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
  VkImageFormatProperties2 fp = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &xip };
  VkResult fr = vkGetPhysicalDeviceImageFormatProperties2(pd, &fi, &fp);
  if (fr || !(xip.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
    printf("linear image on host memory: not taken by this device (result %d, features %#x)\n", fr, xip.externalMemoryProperties.externalMemoryFeatures);
  } else {
    VkExternalMemoryImageCreateInfo xi = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkImageCreateInfo li = ii;
    li.pNext = &xi;
    li.tiling = VK_IMAGE_TILING_LINEAR;
    li.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage lim;
    CK(vkCreateImage(dev, &li, 0, &lim));
    vkGetImageMemoryRequirements(dev, lim, &mr);
    VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
    VkSubresourceLayout lay;
    vkGetImageSubresourceLayout(dev, lim, &sub, &lay);
    const size_t LN = (mr.size + align - 1) & ~(size_t)(align - 1);
    uint8_t *lmem;
    if (posix_memalign((void **)&lmem, align < (VkDeviceSize)getpagesize() ? (size_t)getpagesize() : align, LN)) return 1;
    memset(lmem, 0, LN);
    VkDeviceMemory lm = import(lmem, LN, mr.memoryTypeBits);
    CK(vkBindImageMemory(dev, lim, lm, 0));
    to_general(lim);
    for (int k = 0; k < 3; k++) {
      for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) memcpy(lmem + lay.offset + y * lay.rowPitch + x * 4, &col[k], 4);
      VkCommandBuffer cb = begin();
      vkCmdCopyImageToBuffer(cb, lim, VK_IMAGE_LAYOUT_GENERAL, rb, 1, &reg);
      run(cb);
      int ok = back[0] == col[k] && back[(size_t)W * H - 1] == col[k];
      printf("linear image on host memory (row pitch %llu): the CPU wrote %08x, the GPU read %08x ... %08x%s\n", (unsigned long long)lay.rowPitch, col[k], back[0], back[(size_t)W * H - 1], ok ? "" : "  WRONG");
      failed |= !ok;
    }
    vkDestroyImage(dev, lim, 0);
    vkFreeMemory(dev, lm, 0);
  }
  printf(failed ? "FAIL\n" : "PASS\n");
  return failed;
}
