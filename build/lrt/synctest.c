// synctest: SYNC_FD fences and semaphores as Android apps use them (VK_KHR_external_semaphore_fd / VK_KHR_external_fence_fd):
// submit signalling an exportable semaphore + fence, export both as sync fds, import the semaphore fd into another semaphore, wait on it
// in a second submit, wait the fence. Over Venus/vtest the exports are tools/venus-android/patch_mesa.py 6. + 8. Prints SYNC_FD_PASS.
// Env: STEP=1 traces each call, NOFENCE=1 submits without the fence, SUBMIT2=1 uses vkQueueSubmit2, WAITFIRST=1 waits the fence first.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#define CK(x) do { if (getenv("STEP")) printf("step: %s\n", #x); VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s -> %d\n", #x, r_); return 1; } } while (0)
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(pd, &pr); printf("device: %s\n", pr.deviceName);
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties ep[512]; if (ne > 512) ne = 512; vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
    int has_sem = 0, has_fence = 0;
    for (uint32_t i = 0; i < ne; i++) { has_sem |= !strcmp(ep[i].extensionName, "VK_KHR_external_semaphore_fd"); has_fence |= !strcmp(ep[i].extensionName, "VK_KHR_external_fence_fd"); }
    printf("VK_KHR_external_semaphore_fd %d, VK_KHR_external_fence_fd %d\n", has_sem, has_fence);
    if (!has_sem || !has_fence) { printf("FAIL extensions missing\n"); return 1; }
    VkPhysicalDeviceExternalSemaphoreInfo si = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT };
    VkExternalSemaphoreProperties sp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES };
    vkGetPhysicalDeviceExternalSemaphoreProperties(pd, &si, &sp);
    printf("semaphore SYNC_FD features %#x\n", sp.externalSemaphoreFeatures);
    float prio = 1; VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio };
    const char *ex[] = { "VK_KHR_external_semaphore_fd", "VK_KHR_external_fence_fd" };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .synchronization2 = 1 };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .enabledExtensionCount = 2, .ppEnabledExtensionNames = ex };
    VkDevice dev; CK(vkCreateDevice(pd, &dci, NULL, &dev));
    PFN_vkGetSemaphoreFdKHR getSemFd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(dev, "vkGetSemaphoreFdKHR");
    PFN_vkImportSemaphoreFdKHR impSemFd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(dev, "vkImportSemaphoreFdKHR");
    PFN_vkGetFenceFdKHR getFenceFd = (PFN_vkGetFenceFdKHR)vkGetDeviceProcAddr(dev, "vkGetFenceFdKHR");
    if (!getSemFd || !impSemFd || !getFenceFd) { printf("FAIL entry points missing\n"); return 1; }
    VkQueue qu; vkGetDeviceQueue(dev, 0, 0, &qu);
    VkExportSemaphoreCreateInfo xs = { .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT };
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &xs };
    VkSemaphore s1, s2; CK(vkCreateSemaphore(dev, &sci, NULL, &s1)); CK(vkCreateSemaphore(dev, &sci, NULL, &s2));
    VkExportFenceCreateInfo xf = { .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO, .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = &xf };
    VkFence f1, f2; CK(vkCreateFence(dev, &fci, NULL, &f1)); fci.pNext = NULL; CK(vkCreateFence(dev, &fci, NULL, &f2));
    for (int round = 0; round < 3; round++) {
        VkSubmitInfo s = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .signalSemaphoreCount = 1, .pSignalSemaphores = &s1 };
        if (getenv("SUBMIT2")) {
            VkSemaphoreSubmitInfo ss = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = s1, .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT };
            VkSubmitInfo2 s2i = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &ss };
            CK(vkQueueSubmit2(qu, 1, &s2i, getenv("NOFENCE") ? VK_NULL_HANDLE : f1));
        } else
        CK(vkQueueSubmit(qu, 1, &s, getenv("NOFENCE") ? VK_NULL_HANDLE : f1));
        if (getenv("WAITFIRST") && !getenv("NOFENCE")) CK(vkWaitForFences(dev, 1, &f1, VK_TRUE, 3000000000ull));
        int sfd = -2, ffd = -2;
        VkSemaphoreGetFdInfoKHR sg = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = s1, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT };
        CK(getSemFd(dev, &sg, &sfd));
        VkFenceGetFdInfoKHR fg = { .sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR, .fence = f1, .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT };
        if (!getenv("NOFENCE")) CK(getFenceFd(dev, &fg, &ffd));
        printf("round %d: semaphore fd %d, fence fd %d\n", round, sfd, ffd);
        VkImportSemaphoreFdInfoKHR im = { .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR, .semaphore = s2, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, .fd = sfd };
        CK(impSemFd(dev, &im));
        VkPipelineStageFlags st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo w = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &s2, .pWaitDstStageMask = &st };
        CK(vkQueueSubmit(qu, 1, &w, f2));
        CK(vkWaitForFences(dev, 1, &f2, VK_TRUE, 5000000000ull));
        CK(vkResetFences(dev, 1, &f2));
        if (ffd >= 0) close(ffd);
    }
    printf("SYNC_FD_PASS\n");
    return 0;
}
