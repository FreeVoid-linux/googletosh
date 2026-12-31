// lrt2 (MODE=plain|blend|srgb|two|msaa|depth|dyndepth|copy): linear_render_test with the attachment setups ANGLE/Skia use; depth, two and
// dyndepth fault NVIDIA (Xid 69) without tools/venus-android/nv_linear_rt_layer.c.
// linear_render_test: can this GPU *render* (render pass clear + draw) into a LINEAR dma-buf image, although NVIDIA reports no
// COLOR_ATTACHMENT feature for DRM_FORMAT_MOD_LINEAR? Buffer as Android's gralloc on nvidia-drm makes it (dumb, linear), format R8G8B8A8.
// Left half: drawn solid 0x44332211-style colour by a fragment shader; right half: render-pass clear colour. Prints LINEAR_RENDER_PASS.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <vulkan/vulkan.h>
#include "vert.h"
#include "frag.h"
#define W 1920
#define H 1080
#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s -> %d\n", #x, r_); return 1; } } while (0)

static VkImage mkimg(VkDevice dev, VkPhysicalDevice pd, VkFormat f, VkImageUsageFlags u, VkSampleCountFlagBits smp, VkDeviceMemory *mo) {
    VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f, .extent = { W, H, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = smp, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = u };
    VkImage im; if (vkCreateImage(dev, &ci, NULL, &im)) { printf("FAIL aux image\n"); exit(1); }
    VkMemoryRequirements r; vkGetImageMemoryRequirements(dev, im, &r);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t t = 0; for (; t < mp.memoryTypeCount; t++) if ((r.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & 1)) break;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = t };
    vkAllocateMemory(dev, &ai, NULL, mo); vkBindImageMemory(dev, im, *mo, 0); return im;
}
static VkImageView mkview(VkDevice dev, VkImage im, VkFormat f, VkImageAspectFlags a) {
    VkImageViewCreateInfo c = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f, .subresourceRange = { a, 0, 1, 0, 1 } };
    VkImageView v; vkCreateImageView(dev, &c, NULL, &v); return v;
}
int main(void) {
    const char *mode = getenv("MODE") ? getenv("MODE") : "plain"; printf("mode %s\n", mode);
    int m_dyn = !strcmp(mode, "dyndepth"); int m_depth = !strcmp(mode, "depth") || m_dyn, m_srgb = !strcmp(mode, "srgb"), m_blend = !strcmp(mode, "blend"), m_two = !strcmp(mode, "two"), m_msaa = !strcmp(mode, "msaa"), m_copy = !strcmp(mode, "copy");
    VkFormat cf = m_srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    int drm = -1; char path[32], name[64];
    for (int i = 0; i < 8 && drm < 0; i++) {
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC); if (fd < 0) continue;
        struct drm_version v = { .name = name, .name_len = sizeof name - 1 }; memset(name, 0, sizeof name);
        if (ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && !strcmp(name, "nvidia-drm")) drm = fd; else close(fd);
    }
    if (drm < 0) { printf("FAIL no nvidia-drm\n"); return 1; }
    struct drm_mode_create_dumb cd = { .width = W, .height = H, .bpp = 32 };
    if (ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { perror("CREATE_DUMB"); return 1; }
    struct drm_prime_handle ph = { .handle = cd.handle, .flags = DRM_CLOEXEC | DRM_RDWR };
    if (ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) { perror("PRIME"); return 1; }

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1; VkPhysicalDevice pd; vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(pd, &pr); printf("device: %s\n", pr.deviceName);
    float prio = 1; VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio };
    const char *ex[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier", "VK_EXT_global_priority" };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = 1 };
    /* PRIO=1: a REALTIME queue, as ANGLE asks for SurfaceFlinger (the nv_linear_rt layer lowers it to MEDIUM) */
    VkDeviceQueueGlobalPriorityCreateInfoKHR gpri = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR, .globalPriority = VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR };
    if (getenv("PRIO")) q.pNext = &gpri;
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .enabledExtensionCount = getenv("PRIO") ? 4 : 3, .ppEnabledExtensionNames = ex };
    VkDevice dev; CK(vkCreateDevice(pd, &dci, NULL, &dev));
    PFN_vkGetMemoryFdPropertiesKHR gfp = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");

    VkSubresourceLayout pl = { .rowPitch = cd.pitch, .size = cd.size };
    VkImageDrmFormatModifierExplicitCreateInfoEXT mod = { .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, .drmFormatModifier = 0, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &pl };
    VkExternalMemoryImageCreateInfo emi = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = &mod, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkImageCreateInfo imci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &emi, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .flags = m_srgb ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0 };
    VkImage img; CK(vkCreateImage(dev, &imci, NULL, &img));
    VkMemoryFdPropertiesKHR fp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR }; CK(gfp(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, ph.fd, &fp));
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(dev, img, &rq);
    VkMemoryDedicatedAllocateInfo ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = img };
    VkImportMemoryFdInfoKHR imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &ded, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = dup(ph.fd) };
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = rq.size, .memoryTypeIndex = (uint32_t)__builtin_ctz(rq.memoryTypeBits & fp.memoryTypeBits) };
    VkDeviceMemory mem; CK(vkAllocateMemory(dev, &mai, NULL, &mem)); CK(vkBindImageMemory(dev, img, mem, 0));

    VkImageViewCreateInfo ivci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = cf,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkImageView view; CK(vkCreateImageView(dev, &ivci, NULL, &view));
    VkAttachmentDescription atts[3] = {
        { .format = cf, .samples = 1, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { 0 }, { 0 } };
    VkImageView views[3] = { view }; VkImage dimg = VK_NULL_HANDLE; uint32_t natt = 1; VkDeviceMemory auxm[2];
    VkAttachmentReference ar[2] = { { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, { 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } };
    VkAttachmentReference dr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkAttachmentReference msr = { 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, rsr = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = ar };
    VkSampleCountFlagBits psamples = 1;
    if (m_depth) {
        VkFormat df = VK_FORMAT_D24_UNORM_S8_UINT;
        dimg = mkimg(dev, pd, df, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 1, &auxm[0]);
        views[1] = mkview(dev, dimg, df, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT); natt = 2;
        atts[1] = (VkAttachmentDescription){ .format = df, .samples = 1, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        sp.pDepthStencilAttachment = &dr;
    } else if (m_two) {
        VkImage ci2 = mkimg(dev, pd, cf, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 1, &auxm[0]);
        views[1] = mkview(dev, ci2, cf, VK_IMAGE_ASPECT_COLOR_BIT); natt = 2; atts[1] = atts[0]; atts[1].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        sp.colorAttachmentCount = 2;
    } else if (m_msaa) {
        VkImage mi = mkimg(dev, pd, cf, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 4, &auxm[0]);
        views[1] = mkview(dev, mi, cf, VK_IMAGE_ASPECT_COLOR_BIT); natt = 2; atts[1] = atts[0]; atts[1].samples = 4; atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        sp.pColorAttachments = &msr; sp.pResolveAttachments = &rsr; psamples = 4;
    }
    VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = natt, .pAttachments = atts, .subpassCount = 1, .pSubpasses = &sp };
    VkRenderPass rp; CK(vkCreateRenderPass(dev, &rpci, NULL, &rp));
    VkFramebufferCreateInfo fbci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = natt, .pAttachments = views, .width = W, .height = H, .layers = 1 };
    VkFramebuffer fb; CK(vkCreateFramebuffer(dev, &fbci, NULL, &fb));
    VkShaderModuleCreateInfo vs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof vert_spv, .pCode = vert_spv };
    VkShaderModuleCreateInfo fs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof frag_spv, .pCode = frag_spv };
    VkShaderModule vm, fm; CK(vkCreateShaderModule(dev, &vs, NULL, &vm)); CK(vkCreateShaderModule(dev, &fs, NULL, &fm));
    VkPipelineShaderStageCreateInfo st[2] = { { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vm, .pName = "main" },
                                              { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fm, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, W / 2, H, 0, 1 }; VkRect2D sc = { { 0, 0 }, { W / 2, H } };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = psamples };
    VkPipelineColorBlendAttachmentState cbas[2] = { { .colorWriteMask = 0xf, .blendEnable = m_blend, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO, .colorBlendOp = VK_BLEND_OP_ADD, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .alphaBlendOp = VK_BLEND_OP_ADD }, { .colorWriteMask = 0xf } };
    VkPipelineDepthStencilStateCreateInfo dss = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = 1, .depthWriteEnable = 1, .depthCompareOp = VK_COMPARE_OP_ALWAYS, .stencilTestEnable = 1,
        .front = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xff, 0xff, 1 }, .back = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xff, 0xff, 1 } };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = m_two ? 2 : 1, .pAttachments = cbas };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkPipelineLayout lay; CK(vkCreatePipelineLayout(dev, &plci, NULL, &lay));
    VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb, .pDepthStencilState = m_depth ? &dss : NULL, .layout = lay, .renderPass = rp };
    VkFormat dfmt = VK_FORMAT_D24_UNORM_S8_UINT; VkPipelineRenderingCreateInfo prci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf, .depthAttachmentFormat = dfmt, .stencilAttachmentFormat = dfmt };
    if (m_dyn) { gp.renderPass = VK_NULL_HANDLE; gp.pNext = &prci; }
    VkPipeline pipe; CK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));

    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandPool pool; CK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1 };
    VkCommandBuffer c; CK(vkAllocateCommandBuffers(dev, &cbai, &c));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; CK(vkBeginCommandBuffer(c, &bi));
    VkClearValue clrs[3] = { { .color.float32 = { 0x77 / 255.0f, 0x66 / 255.0f, 0x55 / 255.0f, 1.0f } } };
    clrs[1] = m_depth ? (VkClearValue){ .depthStencil = { 1.0f, 0 } } : clrs[0];   // RGBA bytes 77 66 55 ff -> LE 0xff556677
    VkRenderPassBeginInfo rpbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { W, H } }, .clearValueCount = natt, .pClearValues = clrs };
    if (m_copy) {
        /* the nv_linear_rt layer's copy path alone: LINEAR <-> tiled copies, no rendering. Left half ends up "drawn", right half "cleared". */
        VkImage aux = mkimg(dev, pd, cf, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 1, &auxm[1]);
        VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u, .subresourceRange = rg };
#define BAR(im, from, to) do { b.image = (im); b.oldLayout = (from); b.newLayout = (to); vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b); } while (0)
        VkClearColorValue drawn = { .float32 = { 0x33 / 255.0f, 0x22 / 255.0f, 0x11 / 255.0f, 0x44 / 255.0f } };
        BAR(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &drawn, 1, &rg);
        BAR(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        BAR(aux, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy cp = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .extent = { W, H, 1 } };
        vkCmdCopyImage(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aux, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        BAR(aux, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        BAR(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clrs[0].color, 1, &rg);
        BAR(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        cp.extent.width = W / 2;
        vkCmdCopyImage(c, aux, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        BAR(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
#undef BAR
    } else if (!m_dyn) {
    vkCmdBeginRenderPass(c, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdDraw(c, 3, 1, 0, 0);
    vkCmdEndRenderPass(c);
    } else {
        VkImageMemoryBarrier b[2] = { { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u, .image = img, .subresourceRange = { 1, 0, 1, 0, 1 } } };
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, b);
        VkRenderingAttachmentInfo ca = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = clrs[0] };
        VkRenderingAttachmentInfo da = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = views[1], .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .clearValue = clrs[1] };
        VkImageMemoryBarrier db = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u, .image = dimg, .subresourceRange = { 6, 0, 1, 0, 1 } };
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &db);
        VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { W, H } }, .layerCount = 1, .colorAttachmentCount = 1,
            .pColorAttachments = &ca, .pDepthAttachment = &da, .pStencilAttachment = &da };
        vkCmdBeginRendering(c, &ri);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdDraw(c, 3, 1, 0, 0);
        vkCmdEndRendering(c);
        b[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; b[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        b[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; b[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, b);
    }
    CK(vkEndCommandBuffer(c));
    VkQueue qq; vkGetDeviceQueue(dev, 0, 0, &qq);
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; VkFence f; CK(vkCreateFence(dev, &fci, NULL, &f));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c };
    CK(vkQueueSubmit(qq, 1, &si, f)); CK(vkWaitForFences(dev, 1, &f, 1, 5000000000ull));

    struct drm_mode_map_dumb md = { .handle = cd.handle }; ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &md);
    unsigned char *p = mmap(NULL, cd.size, PROT_READ, MAP_SHARED, drm, md.offset);
    unsigned long badL = 0, badR = 0; unsigned fl = 0, fr = 0;
    for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
        unsigned v; memcpy(&v, p + (size_t)y * cd.pitch + x * 4, 4);
        if (x < W / 2) { if (v != 0x44112233u) { if (!badL) fl = v; badL++; } }   // drawn: RGBA 33 22 11 44 -> LE 0x44112233
        else { if (v != 0xff556677u) { if (!badR) fr = v; badR++; } }           // cleared
    }
    printf("drawn half: %lu wrong (first 0x%08x)  cleared half: %lu wrong (first 0x%08x)\n", badL, fl, badR, fr);
    if (badL || badR) { printf("FAIL\n"); return 1; }
    printf("LINEAR_RENDER_PASS\n");
    return 0;
}
