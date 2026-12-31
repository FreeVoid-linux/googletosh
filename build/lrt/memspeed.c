// memspeed: CPU write and read bandwidth of every HOST_VISIBLE Vulkan memory type (16 MiB buffer, mapped): what a game's per-frame
// uploads (vertex/uniform data) cost. Through Venus the mapping is the server's memory shared over vtest.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#define SZ (16u << 20)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; if (vkCreateInstance(&ici, NULL, &inst)) return 1;
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp); printf("%s\n", pp.deviceName);
    float prio = 1; VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q };
    VkDevice dev; if (vkCreateDevice(pd, &dci, NULL, &dev)) return 1;
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    /* memoryTypeBits of typical game resources: types 3 and 4 must both be allowed for the patch_mesa.py 11. type hiding to be safe */
    VkBufferUsageFlags bu[] = { 0x1ff, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
    for (unsigned i = 0; i < sizeof bu / sizeof *bu; i++) {
        VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536, .usage = bu[i] };
        VkBuffer b; vkCreateBuffer(dev, &bci, NULL, &b); VkMemoryRequirements r; vkGetBufferMemoryRequirements(dev, b, &r);
        printf("buffer usage %#x: memoryTypeBits %#x\n", bu[i], r.memoryTypeBits); vkDestroyBuffer(dev, b, NULL);
    }
    VkImageTiling tl[] = { VK_IMAGE_TILING_LINEAR, VK_IMAGE_TILING_OPTIMAL };
    for (unsigned i = 0; i < 2; i++) {
        VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = { 256, 256, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = tl[i], .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
        VkImage im; vkCreateImage(dev, &ci, NULL, &im); VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, im, &r);
        printf("image %s: memoryTypeBits %#x\n", i ? "optimal" : "linear", r.memoryTypeBits); vkDestroyImage(dev, im, NULL);
    }
    for (uint32_t t = 0; t < mp.memoryTypeCount; t++) printf("type %u heap %u flags %#x\n", t, mp.memoryTypes[t].heapIndex, mp.memoryTypes[t].propertyFlags);
    char *src = malloc(SZ), *dst = malloc(SZ); memset(src, 1, SZ);
    for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
        VkMemoryPropertyFlags f = mp.memoryTypes[t].propertyFlags;
        if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = SZ, .memoryTypeIndex = t };
        VkDeviceMemory mem; if (vkAllocateMemory(dev, &mai, NULL, &mem)) { printf("type %u: alloc failed\n", t); continue; }
        void *p; if (vkMapMemory(dev, mem, 0, SZ, 0, &p)) { printf("type %u: map failed\n", t); continue; }
        double t0 = now(); for (int i = 0; i < 8; i++) memcpy(p, src, SZ); double w = now() - t0;
        t0 = now(); for (int i = 0; i < 2; i++) memcpy(dst, p, SZ); double r = now() - t0;
        printf("type %u heap %u flags %#x%s%s%s: write %.0f MB/s, read %.0f MB/s\n", t, mp.memoryTypes[t].heapIndex, f,
               f & 1 ? " DEVICE_LOCAL" : "", f & 4 ? " COHERENT" : "", f & 8 ? " CACHED" : "", 8 * 16 / w, 2 * 16 / r);
        vkUnmapMemory(dev, mem); vkFreeMemory(dev, mem, NULL);
    }
    return 0;
}
