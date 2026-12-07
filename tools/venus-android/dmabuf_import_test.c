// dmabuf_import_test: the path Android's swapchain takes on gbOS86 with NVIDIA, without Android.
// A linear dumb buffer on nvidia-drm (what libminigbm_gralloc.nvidia.so allocates) is exported as a dma-buf, imported into Vulkan
// (VK_EXT_external_memory_dma_buf + VK_EXT_image_drm_format_modifier, LINEAR) on the first physical device (Venus over vtest when
// VK_DRIVER_FILES points at it), cleared on the GPU, then every pixel is read back through the dumb buffer's CPU mapping.
// Prints DMABUF_IMPORT_PASS and exits 0 when every pixel holds the clear colour.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <vulkan/vulkan.h>

#define W 1920
#define H 1080
#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s -> %d\n", #x, r_); return 1; } } while (0)

static int open_nvidia_drm(void) {
    char path[32], name[64];
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        struct drm_version v = { .name = name, .name_len = sizeof name - 1 };
        memset(name, 0, sizeof name);
        if (ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && strcmp(name, "nvidia-drm") == 0) {
            printf("dumb buffer on %s (%s)\n", path, name);
            return fd;
        }
        close(fd);
    }
    return -1;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(void) {
    int drm = open_nvidia_drm();
    if (drm < 0) { printf("FAIL no nvidia-drm card\n"); return 1; }
    struct drm_mode_create_dumb cd = { .width = W, .height = H, .bpp = 32 };
    if (ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { perror("FAIL CREATE_DUMB"); return 1; }
    struct drm_prime_handle ph = { .handle = cd.handle, .flags = DRM_CLOEXEC | DRM_RDWR };
    if (ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) { perror("FAIL PRIME_HANDLE_TO_FD"); return 1; }
    printf("dumb %ux%u pitch %u size %llu, dma-buf fd %d\n", W, H, cd.pitch, (unsigned long long)cd.size, ph.fd);

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1; VkPhysicalDevice pd;
    VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || n == 0) { printf("FAIL no physical device (%d)\n", er); return 1; }
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
    printf("device: %s\n", props.deviceName);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    const char *exts[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier" };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = 3, .ppEnabledExtensionNames = exts };
    VkDevice dev; CK(vkCreateDevice(pd, &dci, NULL, &dev));
    PFN_vkGetMemoryFdPropertiesKHR getFdProps = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");

    VkSubresourceLayout plane = { .offset = 0, .rowPitch = cd.pitch, .size = cd.size };
    VkImageDrmFormatModifierExplicitCreateInfoEXT mod = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .drmFormatModifier = 0 /* DRM_FORMAT_MOD_LINEAR */, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &plane };
    VkExternalMemoryImageCreateInfo emi = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = &mod,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkImageCreateInfo imci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &emi, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img; CK(vkCreateImage(dev, &imci, NULL, &img));

    VkMemoryFdPropertiesKHR fdp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
    CK(getFdProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, ph.fd, &fdp));
    VkMemoryRequirements req; vkGetImageMemoryRequirements(dev, img, &req);
    uint32_t bits = req.memoryTypeBits & fdp.memoryTypeBits;
    if (!bits) { printf("FAIL no memory type for the dma-buf (image %#x, fd %#x)\n", req.memoryTypeBits, fdp.memoryTypeBits); return 1; }
    VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = img };
    VkImportMemoryFdInfoKHR imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &ded,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = dup(ph.fd) };
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)__builtin_ctz(bits) };
    VkDeviceMemory mem; CK(vkAllocateMemory(dev, &mai, NULL, &mem));
    CK(vkBindImageMemory(dev, img, mem, 0));
    printf("dma-buf imported into Vulkan (memory type %u, %llu bytes)\n", mai.memoryTypeIndex, (unsigned long long)req.size);

    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
    VkCommandPool pool; CK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &cbai, &cb));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CK(vkBeginCommandBuffer(cb, &bi));
    VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageMemoryBarrier toDst = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = rng };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
    // B8G8R8A8: bytes B,G,R,A = 11 22 33 44 -> little-endian 0x44332211
    VkClearColorValue cc = { .float32 = { 0x33 / 255.0f, 0x22 / 255.0f, 0x11 / 255.0f, 0x44 / 255.0f } };
    vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
    // hand the image back to "external" users (the display / CPU) like a present does
    VkImageMemoryBarrier toExt = toDst;
    toExt.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; toExt.dstAccessMask = 0;
    toExt.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; toExt.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toExt.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL; toExt.srcQueueFamilyIndex = 0;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &toExt);
    CK(vkEndCommandBuffer(cb));
    VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence; CK(vkCreateFence(dev, &fci, NULL, &fence));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    double t = now();
    CK(vkQueueSubmit(q, 1, &si, fence));
    CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull));
    printf("GPU clear of %ux%u done in %.2f ms\n", W, H, (now() - t) * 1e3);

    struct drm_mode_map_dumb md = { .handle = cd.handle };
    if (ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &md)) { perror("FAIL MAP_DUMB"); return 1; }
    unsigned char *p = mmap(NULL, cd.size, PROT_READ, MAP_SHARED, drm, md.offset);
    if (p == MAP_FAILED) { perror("FAIL mmap dumb"); return 1; }
    unsigned long bad = 0; unsigned int first = 0;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            unsigned int v; memcpy(&v, p + (size_t)y * cd.pitch + x * 4, 4);
            if (v != 0x44332211u) { if (!bad) first = v; bad++; }
        }
    printf("pixels: %lu of %u wrong%s", bad, W * H, bad ? "" : "\n");
    if (bad) printf(" (first 0x%08x, expected 0x44332211)\n", first);
    if (bad) { printf("FAIL\n"); return 1; }
    printf("DMABUF_IMPORT_PASS\n");
    return 0;
}
