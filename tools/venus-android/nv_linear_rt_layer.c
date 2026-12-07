// VK_LAYER_GBOS_nv_linear_rt: implicit Vulkan layer in the glibc island, under virgl_test_server (Venus renderer) and NVIDIA's driver.
//
// Android's buffers on gbOS86 are nvidia-drm dumb buffers (pitch-linear), so every AHardwareBuffer / swapchain image Venus imports is a
// DRM_FORMAT_MOD_LINEAR image, and ANGLE renders into them. NVIDIA's 3D engine faults when a pitch-linear color target is bound together
// with a depth/stencil target or with a block-linear color target (Xid 69 "Class Error", class c797, offset 0x26c/0x274 = DRAW_*,
// ErrorCode 0x9c resp. 0x80; RTX 3050, 620.73.04): the channel dies, fences never signal, SurfaceFlinger hangs (boot-20 2026-12-03,
// black screen with only the cursor). NVIDIA's own driver never renders to LINEAR (it does not list COLOR_ATTACHMENT for it); Mesa's NVK
// has the same rule (nvk_rendering_linear) and renders through a tiled shadow.
//
// This layer does that: for a render pass (VkRenderPass or dynamic rendering) that has a LINEAR color/resolve attachment *and* any other
// attachment, the LINEAR attachments are replaced by tiled (OPTIMAL) shadow images; the render area is copied into the shadow first when
// the attachment is loaded, and back into the LINEAR image after the pass when it is stored. Passes with only LINEAR color attachments
// (which the hardware handles) are left alone. Shadows are created on first use and live as long as the image.
//
// It also creates every device queue at normal priority. SurfaceFlinger asks for a REALTIME and SystemUI for a HIGH priority EGL
// context; ANGLE turns that into VkDeviceQueueGlobalPriorityCreateInfoKHR, and the island runs as root, so NVIDIA grants it. Two
// processes with realtime queues make nvidia-open lose its runlist (Xid 51 "BAD_TSG encountered on runlist: 0 with error code: 5" x715,
// then Xid 154 "PF FLR": no new channel until the GPU is reset, every app's EGL context fails; boot-22 2026-12-03, 74 s in; the same
// pair as github.com/ublue-os/bazzite/issues/6089 with two realtime gamescopes, whose workaround is also dropping the priority).
// GBOS_LINEAR_RT_DEBUG=1 logs to stderr. GBOS_DISABLE_LINEAR_RT_LAYER=1 disables the layer (manifest disable_environment).
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#define EXPORT __attribute__((visibility("default")))
#define MAXATT 16

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static int dbg = -1;
#define LOG(...) do { if (dbg) fprintf(stderr, "nv_linear_rt: " __VA_ARGS__); } while (0)
static int npass;   /* per-pass messages: the first 20 only (SurfaceFlinger composites at the panel's 144 Hz) */
#define LOG_PASS(...) do { if (dbg && npass < 20) { npass++; LOG(__VA_ARGS__); } } while (0)

/* ---- u64 -> pointer map (linear probing, backward-shift delete) ---- */
struct map { uint64_t *k; void **v; size_t cap, n; };
static size_t hsh(uint64_t k, size_t cap) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return k & (cap - 1); }
static void *map_get(struct map *m, uint64_t k) {
    if (!m->cap || !k) return NULL;
    for (size_t i = hsh(k, m->cap);; i = (i + 1) & (m->cap - 1)) {
        if (m->k[i] == k) return m->v[i];
        if (!m->k[i]) return NULL;
    }
}
static void map_put(struct map *m, uint64_t k, void *v);
static void map_grow(struct map *m) {
    struct map o = *m;
    m->cap = o.cap ? o.cap * 2 : 64; m->n = 0;
    m->k = calloc(m->cap, sizeof *m->k); m->v = calloc(m->cap, sizeof *m->v);
    for (size_t i = 0; i < o.cap; i++) if (o.k[i]) map_put(m, o.k[i], o.v[i]);
    free(o.k); free(o.v);
}
static void map_put(struct map *m, uint64_t k, void *v) {
    if ((m->n + 1) * 2 > m->cap) map_grow(m);
    size_t i = hsh(k, m->cap);
    while (m->k[i] && m->k[i] != k) i = (i + 1) & (m->cap - 1);
    if (!m->k[i]) m->n++;
    m->k[i] = k; m->v[i] = v;
}
static void *map_del(struct map *m, uint64_t k) {
    if (!m->cap || !k) return NULL;
    size_t i = hsh(k, m->cap);
    while (m->k[i] != k) { if (!m->k[i]) return NULL; i = (i + 1) & (m->cap - 1); }
    void *v = m->v[i];
    m->k[i] = 0; m->v[i] = NULL; m->n--;
    for (size_t j = (i + 1) & (m->cap - 1); m->k[j]; j = (j + 1) & (m->cap - 1)) {
        size_t h = hsh(m->k[j], m->cap);
        if ((j > i && (h <= i || h > j)) || (j < i && (h <= i && h > j))) {
            m->k[i] = m->k[j]; m->v[i] = m->v[j]; m->k[j] = 0; m->v[j] = NULL; i = j;
        }
    }
    return v;
}
#define H(x) ((uint64_t)(uintptr_t)(x))
static void *key(const void *dispatchable) { return *(void *const *)dispatchable; }

/* ---- layer objects ---- */
struct inst {
    VkInstance inst;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
};
struct dev {
    VkDevice dev;
    VkPhysicalDeviceMemoryProperties mp;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkDestroyImageView DestroyImageView;
    PFN_vkCreateRenderPass CreateRenderPass;
    PFN_vkCreateRenderPass2 CreateRenderPass2;
    PFN_vkDestroyRenderPass DestroyRenderPass;
    PFN_vkCreateFramebuffer CreateFramebuffer;
    PFN_vkDestroyFramebuffer DestroyFramebuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
    PFN_vkCmdBeginRenderPass2 CmdBeginRenderPass2;
    PFN_vkCmdEndRenderPass CmdEndRenderPass;
    PFN_vkCmdEndRenderPass2 CmdEndRenderPass2;
    PFN_vkCmdBeginRendering CmdBeginRendering;
    PFN_vkCmdEndRendering CmdEndRendering;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdCopyImage CmdCopyImage;
};
struct img {                     /* a LINEAR image that may be a color attachment */
    struct dev *d;
    VkImage img;
    VkImageCreateInfo ci;        /* pNext = NULL */
    VkFormat *fmts; uint32_t nfmts;  /* VkImageFormatListCreateInfo, kept for the shadow */
    VkImage sh; VkDeviceMemory mem;
};
struct view {
    struct img *im;
    VkImageView v;
    VkImageViewCreateInfo ci;    /* pNext = &usage when has_usage */
    VkImageViewUsageCreateInfo usage; int has_usage;
    VkImageView sh;
};
struct rp { uint32_t n; VkAttachmentLoadOp load[MAXATT]; VkAttachmentStoreOp store[MAXATT]; VkImageLayout init[MAXATT], fin[MAXATT]; };
struct fb { VkFramebufferCreateInfo ci; VkImageView views[MAXATT]; int imageless; VkFramebuffer sh; };
struct pend {                    /* one shadowed attachment of the active pass */
    struct view *vw; VkImageLayout init, fin; int load, store;
};
struct cbs { int active, dyn_suspending; VkRect2D area; uint32_t n; struct pend p[MAXATT]; };

static struct map insts, devs, imgs, views, rps, fbs, cbss;

static struct dev *dev_of(const void *h) { pthread_mutex_lock(&lk); struct dev *d = map_get(&devs, H(key(h))); pthread_mutex_unlock(&lk); return d; }

static int is_linear_rt(const VkImageCreateInfo *ci) {
    if (!(ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || ci->samples != VK_SAMPLE_COUNT_1_BIT) return 0;
    if (ci->tiling == VK_IMAGE_TILING_LINEAR) return 1;
    if (ci->tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) return 0;
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT)
            return ((const VkImageDrmFormatModifierExplicitCreateInfoEXT *)s)->drmFormatModifier == 0;
        if (s->sType == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT) {
            const VkImageDrmFormatModifierListCreateInfoEXT *l = (const void *)s;
            for (uint32_t i = 0; i < l->drmFormatModifierCount; i++) if (l->pDrmFormatModifiers[i] != 0) return 0;
            return 1;
        }
    }
    return 0;
}

/* ---- shadow creation (lk held) ---- */
static int ensure_img_shadow(struct img *im) {
    if (im->sh) return 1;
    struct dev *d = im->d;
    VkImageFormatListCreateInfo fl = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = im->nfmts, .pViewFormats = im->fmts };
    VkImageCreateInfo ci = im->ci;
    ci.pNext = im->nfmts ? &fl : NULL;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d->CreateImage(d->dev, &ci, NULL, &im->sh) != VK_SUCCESS) { im->sh = VK_NULL_HANDLE; LOG("shadow vkCreateImage failed\n"); return 0; }
    VkMemoryRequirements r; d->GetImageMemoryRequirements(d->dev, im->sh, &r);
    uint32_t t = UINT32_MAX;
    for (uint32_t i = 0; i < d->mp.memoryTypeCount && t == UINT32_MAX; i++)
        if ((r.memoryTypeBits & (1u << i)) && (d->mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) t = i;
    for (uint32_t i = 0; i < d->mp.memoryTypeCount && t == UINT32_MAX; i++) if (r.memoryTypeBits & (1u << i)) t = i;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = r.size, .memoryTypeIndex = t };
    if (t == UINT32_MAX || d->AllocateMemory(d->dev, &ai, NULL, &im->mem) != VK_SUCCESS ||
        d->BindImageMemory(d->dev, im->sh, im->mem, 0) != VK_SUCCESS) {
        LOG("shadow memory failed\n");
        d->DestroyImage(d->dev, im->sh, NULL); im->sh = VK_NULL_HANDLE;
        if (im->mem) d->FreeMemory(d->dev, im->mem, NULL);
        im->mem = VK_NULL_HANDLE;
        return 0;
    }
    LOG("shadow for image %#llx (%ux%u fmt %d)\n", (unsigned long long)H(im->img), ci.extent.width, ci.extent.height, ci.format);
    return 1;
}
static int ensure_view_shadow(struct view *vw) {
    if (vw->sh) return 1;
    if (!ensure_img_shadow(vw->im)) return 0;
    VkImageViewCreateInfo ci = vw->ci;
    ci.pNext = vw->has_usage ? &vw->usage : NULL;
    ci.image = vw->im->sh;
    if (vw->im->d->CreateImageView(vw->im->d->dev, &ci, NULL, &vw->sh) != VK_SUCCESS) { vw->sh = VK_NULL_HANDLE; LOG("shadow view failed\n"); return 0; }
    return 1;
}

/* ---- recording helpers ---- */
static VkImageSubresourceRange view_range(const struct view *vw) {
    VkImageSubresourceRange r = vw->ci.subresourceRange;
    r.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    if (r.levelCount == VK_REMAINING_MIP_LEVELS) r.levelCount = vw->im->ci.mipLevels - r.baseMipLevel;
    if (r.layerCount == VK_REMAINING_ARRAY_LAYERS) r.layerCount = vw->im->ci.arrayLayers - r.baseArrayLayer;
    r.levelCount = 1;
    return r;
}
static void barrier(struct dev *d, VkCommandBuffer cb, VkImage im, VkImageSubresourceRange rg, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = im, .subresourceRange = rg };
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static void copy(struct dev *d, VkCommandBuffer cb, VkImage src, VkImage dst, VkImageSubresourceRange rg, VkRect2D area, const struct img *im) {
    uint32_t w = im->ci.extent.width >> rg.baseMipLevel, h = im->ci.extent.height >> rg.baseMipLevel;
    if (!w) w = 1;
    if (!h) h = 1;
    int32_t x0 = area.offset.x < 0 ? 0 : area.offset.x, y0 = area.offset.y < 0 ? 0 : area.offset.y;
    if ((uint32_t)x0 >= w || (uint32_t)y0 >= h) return;
    uint32_t cw = area.extent.width, ch = area.extent.height;
    if (x0 + cw > w) cw = w - x0;
    if (y0 + ch > h) ch = h - y0;
    if (!cw || !ch) return;
    VkImageSubresourceLayers l = { VK_IMAGE_ASPECT_COLOR_BIT, rg.baseMipLevel, rg.baseArrayLayer, rg.layerCount };
    VkImageCopy c = { .srcSubresource = l, .srcOffset = { x0, y0, 0 }, .dstSubresource = l, .dstOffset = { x0, y0, 0 }, .extent = { cw, ch, 1 } };
    d->CmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}
/* before the pass: shadow ends up in `init`, holding the LINEAR contents of the render area when loaded */
static void pre(struct dev *d, VkCommandBuffer cb, const struct pend *p, VkRect2D area) {
    struct view *vw = p->vw; VkImageSubresourceRange rg = view_range(vw);
    if (p->load && p->init != VK_IMAGE_LAYOUT_UNDEFINED) {
        barrier(d, cb, vw->im->img, rg, p->init, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(d, cb, vw->im->sh, rg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        copy(d, cb, vw->im->img, vw->im->sh, rg, area, vw->im);
        barrier(d, cb, vw->im->img, rg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p->init);
        barrier(d, cb, vw->im->sh, rg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, p->init);
    } else if (p->init != VK_IMAGE_LAYOUT_UNDEFINED) {
        barrier(d, cb, vw->im->sh, rg, VK_IMAGE_LAYOUT_UNDEFINED, p->init);
    }
}
/* after the pass: shadow is in `fin`; LINEAR goes from `init` to `fin`, with the render area copied back when stored */
static void post(struct dev *d, VkCommandBuffer cb, const struct pend *p, VkRect2D area) {
    struct view *vw = p->vw; VkImageSubresourceRange rg = view_range(vw);
    if (p->store) {
        barrier(d, cb, vw->im->sh, rg, p->fin, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        barrier(d, cb, vw->im->img, rg, p->init, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        copy(d, cb, vw->im->sh, vw->im->img, rg, area, vw->im);
        barrier(d, cb, vw->im->img, rg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, p->fin);
    } else if (p->init != p->fin) {
        barrier(d, cb, vw->im->img, rg, p->init, p->fin);
    }
}

/* ---- instance ---- */
static VKAPI_ATTR VkResult VKAPI_CALL l_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *pi) {
    if (dbg < 0) dbg = getenv("GBOS_LINEAR_RT_DEBUG") != NULL;
    VkLayerInstanceCreateInfo *li = (VkLayerInstanceCreateInfo *)ci->pNext;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerInstanceCreateInfo *)li->pNext;
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkResult r = create(ci, a, pi);
    if (r != VK_SUCCESS) return r;
    struct inst *in = calloc(1, sizeof *in);
    in->inst = *pi; in->gipa = gipa;
    in->DestroyInstance = (PFN_vkDestroyInstance)gipa(*pi, "vkDestroyInstance");
    in->GetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(*pi, "vkGetPhysicalDeviceMemoryProperties");
    pthread_mutex_lock(&lk); map_put(&insts, H(key(*pi)), in); pthread_mutex_unlock(&lk);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL l_DestroyInstance(VkInstance i, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&lk); struct inst *in = map_del(&insts, H(key(i))); pthread_mutex_unlock(&lk);
    if (!in) return;
    in->DestroyInstance(i, a);
    free(in);
}

/* ---- device ---- */
static VKAPI_ATTR VkResult VKAPI_CALL l_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *pdev) {
    VkLayerDeviceCreateInfo *li = (VkLayerDeviceCreateInfo *)ci->pNext;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerDeviceCreateInfo *)li->pNext;
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = li->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    pthread_mutex_lock(&lk); struct inst *in = map_get(&insts, H(key(pd))); pthread_mutex_unlock(&lk);
    if (!in) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(in->inst, "vkCreateDevice");
    /* queue global priority -> MEDIUM for the call (in place, restored after: the structs belong to the caller) */
    VkDeviceQueueGlobalPriorityCreateInfoKHR *prio[64]; VkQueueGlobalPriorityKHR old[64]; uint32_t np = 0;
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++)
        for (const VkBaseInStructure *s = ci->pQueueCreateInfos[i].pNext; s && np < 64; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR) {
                prio[np] = (VkDeviceQueueGlobalPriorityCreateInfoKHR *)s; old[np] = prio[np]->globalPriority;
                if (old[np] > VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR) LOG("queue global priority %d -> MEDIUM\n", old[np]);
                prio[np++]->globalPriority = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR;
            }
    VkResult r = create(pd, ci, a, pdev);
    while (np--) prio[np]->globalPriority = old[np];
    if (r != VK_SUCCESS) return r;
    struct dev *d = calloc(1, sizeof *d);
    d->dev = *pdev; d->gdpa = gdpa;
    in->GetPhysicalDeviceMemoryProperties(pd, &d->mp);
#define G(f) (PFN_vk##f)gdpa(*pdev, "vk" #f)
#define G2(f) (G(f) ? G(f) : (PFN_vk##f)gdpa(*pdev, "vk" #f "KHR"))
    d->DestroyDevice = G(DestroyDevice); d->CreateImage = G(CreateImage); d->DestroyImage = G(DestroyImage);
    d->GetImageMemoryRequirements = G(GetImageMemoryRequirements); d->AllocateMemory = G(AllocateMemory); d->FreeMemory = G(FreeMemory);
    d->BindImageMemory = G(BindImageMemory); d->CreateImageView = G(CreateImageView); d->DestroyImageView = G(DestroyImageView);
    d->CreateRenderPass = G(CreateRenderPass); d->CreateRenderPass2 = G2(CreateRenderPass2); d->DestroyRenderPass = G(DestroyRenderPass);
    d->CreateFramebuffer = G(CreateFramebuffer); d->DestroyFramebuffer = G(DestroyFramebuffer); d->BeginCommandBuffer = G(BeginCommandBuffer);
    d->CmdBeginRenderPass = G(CmdBeginRenderPass); d->CmdBeginRenderPass2 = G2(CmdBeginRenderPass2);
    d->CmdEndRenderPass = G(CmdEndRenderPass); d->CmdEndRenderPass2 = G2(CmdEndRenderPass2);
    d->CmdBeginRendering = G2(CmdBeginRendering); d->CmdEndRendering = G2(CmdEndRendering);
    d->CmdPipelineBarrier = G(CmdPipelineBarrier); d->CmdCopyImage = G(CmdCopyImage);
#undef G
#undef G2
    pthread_mutex_lock(&lk); map_put(&devs, H(key(*pdev)), d); pthread_mutex_unlock(&lk);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL l_DestroyDevice(VkDevice dv, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&lk); struct dev *d = map_del(&devs, H(key(dv))); pthread_mutex_unlock(&lk);
    if (!d) return;
    d->DestroyDevice(dv, a);   /* shortcut: layer objects of a destroyed device are leaked, not freed (one device per render server) */
    free(d);
}

/* ---- images, views ---- */
static VKAPI_ATTR VkResult VKAPI_CALL l_CreateImage(VkDevice dv, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *pim) {
    struct dev *d = dev_of(dv);
    if (!is_linear_rt(ci)) return d->CreateImage(dv, ci, a, pim);
    VkImageCreateInfo c = *ci;
    c.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;   /* for the shadow copies */
    VkResult r = d->CreateImage(dv, &c, a, pim);
    if (r != VK_SUCCESS) return r;
    struct img *im = calloc(1, sizeof *im);
    im->d = d; im->img = *pim; im->ci = c; im->ci.pNext = NULL; im->ci.pQueueFamilyIndices = NULL;
    im->ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            const VkImageFormatListCreateInfo *f = (const void *)s;
            im->nfmts = f->viewFormatCount;
            im->fmts = malloc(sizeof(VkFormat) * (f->viewFormatCount ? f->viewFormatCount : 1));
            memcpy(im->fmts, f->pViewFormats, sizeof(VkFormat) * f->viewFormatCount);
        }
    pthread_mutex_lock(&lk); map_put(&imgs, H(*pim), im); pthread_mutex_unlock(&lk);
    LOG("tracking LINEAR color image %#llx %ux%u fmt %d usage %#x\n", (unsigned long long)H(*pim), c.extent.width, c.extent.height, c.format, c.usage);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL l_DestroyImage(VkDevice dv, VkImage i, const VkAllocationCallbacks *a) {
    struct dev *d = dev_of(dv);
    pthread_mutex_lock(&lk); struct img *im = map_del(&imgs, H(i)); pthread_mutex_unlock(&lk);
    if (im) {
        if (im->sh) d->DestroyImage(dv, im->sh, NULL);
        if (im->mem) d->FreeMemory(dv, im->mem, NULL);
        free(im->fmts); free(im);
    }
    d->DestroyImage(dv, i, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_CreateImageView(VkDevice dv, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *pv) {
    struct dev *d = dev_of(dv);
    VkResult r = d->CreateImageView(dv, ci, a, pv);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&lk);
    struct img *im = map_get(&imgs, H(ci->image));
    if (im) {
        struct view *vw = calloc(1, sizeof *vw);
        vw->im = im; vw->v = *pv; vw->ci = *ci; vw->ci.pNext = NULL;
        for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO) { vw->usage = *(const VkImageViewUsageCreateInfo *)s; vw->usage.pNext = NULL; vw->has_usage = 1; }
        map_put(&views, H(*pv), vw);
    }
    pthread_mutex_unlock(&lk);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL l_DestroyImageView(VkDevice dv, VkImageView v, const VkAllocationCallbacks *a) {
    struct dev *d = dev_of(dv);
    pthread_mutex_lock(&lk); struct view *vw = map_del(&views, H(v)); pthread_mutex_unlock(&lk);
    if (vw) { if (vw->sh) d->DestroyImageView(dv, vw->sh, NULL); free(vw); }
    d->DestroyImageView(dv, v, a);
}

/* ---- render passes, framebuffers ---- */
static VKAPI_ATTR VkResult VKAPI_CALL l_CreateRenderPass(VkDevice dv, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a, VkRenderPass *prp) {
    struct dev *d = dev_of(dv);
    VkResult r = d->CreateRenderPass(dv, ci, a, prp);
    if (r != VK_SUCCESS || ci->attachmentCount > MAXATT) return r;
    struct rp *p = calloc(1, sizeof *p);
    p->n = ci->attachmentCount;
    for (uint32_t i = 0; i < p->n; i++) {
        p->load[i] = ci->pAttachments[i].loadOp; p->store[i] = ci->pAttachments[i].storeOp;
        p->init[i] = ci->pAttachments[i].initialLayout; p->fin[i] = ci->pAttachments[i].finalLayout;
    }
    pthread_mutex_lock(&lk); map_put(&rps, H(*prp), p); pthread_mutex_unlock(&lk);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL l_CreateRenderPass2(VkDevice dv, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a, VkRenderPass *prp) {
    struct dev *d = dev_of(dv);
    VkResult r = d->CreateRenderPass2(dv, ci, a, prp);
    if (r != VK_SUCCESS || ci->attachmentCount > MAXATT) return r;
    struct rp *p = calloc(1, sizeof *p);
    p->n = ci->attachmentCount;
    for (uint32_t i = 0; i < p->n; i++) {
        p->load[i] = ci->pAttachments[i].loadOp; p->store[i] = ci->pAttachments[i].storeOp;
        p->init[i] = ci->pAttachments[i].initialLayout; p->fin[i] = ci->pAttachments[i].finalLayout;
    }
    pthread_mutex_lock(&lk); map_put(&rps, H(*prp), p); pthread_mutex_unlock(&lk);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL l_DestroyRenderPass(VkDevice dv, VkRenderPass rp, const VkAllocationCallbacks *a) {
    struct dev *d = dev_of(dv);
    pthread_mutex_lock(&lk); free(map_del(&rps, H(rp))); pthread_mutex_unlock(&lk);
    d->DestroyRenderPass(dv, rp, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL l_CreateFramebuffer(VkDevice dv, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *a, VkFramebuffer *pfb) {
    struct dev *d = dev_of(dv);
    VkResult r = d->CreateFramebuffer(dv, ci, a, pfb);
    if (r != VK_SUCCESS || ci->attachmentCount > MAXATT) return r;
    struct fb *f = calloc(1, sizeof *f);
    f->ci = *ci; f->ci.pNext = NULL; f->ci.pAttachments = NULL;
    f->imageless = (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0;
    if (!f->imageless) memcpy(f->views, ci->pAttachments, sizeof(VkImageView) * ci->attachmentCount);
    pthread_mutex_lock(&lk); map_put(&fbs, H(*pfb), f); pthread_mutex_unlock(&lk);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL l_DestroyFramebuffer(VkDevice dv, VkFramebuffer fb, const VkAllocationCallbacks *a) {
    struct dev *d = dev_of(dv);
    pthread_mutex_lock(&lk); struct fb *f = map_del(&fbs, H(fb)); pthread_mutex_unlock(&lk);
    if (f) { if (f->sh) d->DestroyFramebuffer(dv, f->sh, NULL); free(f); }
    d->DestroyFramebuffer(dv, fb, a);
}

/* ---- command buffers ---- */
static struct cbs *cb_state(VkCommandBuffer cb) {   /* lk held */
    struct cbs *s = map_get(&cbss, H(cb));
    if (!s) { s = calloc(1, sizeof *s); map_put(&cbss, H(cb), s); }
    return s;
}
static VKAPI_ATTR VkResult VKAPI_CALL l_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    struct dev *d = dev_of(cb);
    pthread_mutex_lock(&lk);
    struct cbs *s = map_get(&cbss, H(cb));
    if (s) memset(s, 0, sizeof *s);
    /* a secondary inheriting a framebuffer that may get a shadow: the framebuffer is only a hint, NULL is always valid */
    VkCommandBufferInheritanceInfo inh;
    VkCommandBufferBeginInfo b = *bi;
    if (bi->pInheritanceInfo && bi->pInheritanceInfo->framebuffer) {
        struct fb *f = map_get(&fbs, H(bi->pInheritanceInfo->framebuffer));
        int tracked = 0;
        for (uint32_t i = 0; f && !f->imageless && i < f->ci.attachmentCount; i++) tracked |= map_get(&views, H(f->views[i])) != NULL;
        if (tracked || (f && f->imageless)) { inh = *bi->pInheritanceInfo; inh.framebuffer = VK_NULL_HANDLE; b.pInheritanceInfo = &inh; }
    }
    pthread_mutex_unlock(&lk);
    return d->BeginCommandBuffer(cb, &b);
}

/* Render pass begin: returns the framebuffer to use; fills the pass state and records the pre copies. For an imageless framebuffer the
 * caller's VkRenderPassAttachmentBeginInfo gets the shadow views in place for the duration of the call: *swap_ab, restored by the caller. */
static VkFramebuffer begin_rp(struct dev *d, VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkImageView *local,
                              VkRenderPassAttachmentBeginInfo **swap_ab, const VkImageView **swap_orig) {
    *swap_ab = NULL;
    pthread_mutex_lock(&lk);
    struct cbs *s = cb_state(cb);
    memset(s, 0, sizeof *s);
    struct rp *p = map_get(&rps, H(bi->renderPass));
    struct fb *f = map_get(&fbs, H(bi->framebuffer));
    VkFramebuffer out = bi->framebuffer;
    if (!p || !f) goto done;
    const VkImageView *av = f->views;
    VkRenderPassAttachmentBeginInfo *ab = NULL;
    if (f->imageless) {
        for (const VkBaseInStructure *x = bi->pNext; x; x = x->pNext)
            if (x->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) ab = (VkRenderPassAttachmentBeginInfo *)x;
        if (!ab) goto done;
        av = ab->pAttachments;
    }
    uint32_t n = p->n < f->ci.attachmentCount ? p->n : f->ci.attachmentCount;
    struct view *tv[MAXATT] = { 0 }; int ntracked = 0, nother = 0;
    for (uint32_t i = 0; i < n; i++) { tv[i] = map_get(&views, H(av[i])); if (tv[i]) ntracked++; else nother++; }
    if (!ntracked || !nother) goto done;     /* nothing LINEAR, or LINEAR only: the hardware handles it */
    for (uint32_t i = 0; i < n; i++) {
        local[i] = av[i];
        if (!tv[i]) continue;
        if (!ensure_view_shadow(tv[i])) goto done;
        local[i] = tv[i]->sh;
    }
    if (f->imageless) {
        *swap_ab = ab; *swap_orig = ab->pAttachments;
        ab->pAttachments = local;
    } else {
        if (!f->sh) {
            VkFramebufferCreateInfo ci = f->ci; ci.pAttachments = local;
            if (d->CreateFramebuffer(d->dev, &ci, NULL, &f->sh) != VK_SUCCESS) { f->sh = VK_NULL_HANDLE; goto done; }
        }
        out = f->sh;
    }
    s->active = 1; s->area = bi->renderArea;
    for (uint32_t i = 0; i < n; i++) {
        if (!tv[i]) continue;
        struct pend *q = &s->p[s->n++];
        q->vw = tv[i]; q->init = p->init[i]; q->fin = p->fin[i];
        q->load = p->load[i] == VK_ATTACHMENT_LOAD_OP_LOAD; q->store = p->store[i] == VK_ATTACHMENT_STORE_OP_STORE;
        pre(d, cb, q, s->area);
    }
    LOG_PASS("render pass with %d LINEAR attachment(s) + %d other: shadowed\n", ntracked, nother);
done:
    pthread_mutex_unlock(&lk);
    return out;
}
static void end_rp(struct dev *d, VkCommandBuffer cb) {
    pthread_mutex_lock(&lk);
    struct cbs *s = map_get(&cbss, H(cb));
    if (s && s->active) {
        for (uint32_t i = 0; i < s->n; i++) post(d, cb, &s->p[i], s->area);
        s->active = 0; s->n = 0;
    }
    pthread_mutex_unlock(&lk);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c) {
    struct dev *d = dev_of(cb);
    VkImageView local[MAXATT]; VkRenderPassAttachmentBeginInfo *ab; const VkImageView *orig;
    VkRenderPassBeginInfo b = *bi;
    b.framebuffer = begin_rp(d, cb, bi, local, &ab, &orig);
    d->CmdBeginRenderPass(cb, &b, c);
    if (ab) ab->pAttachments = orig;
}
static VKAPI_ATTR void VKAPI_CALL l_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, const VkSubpassBeginInfo *sbi) {
    struct dev *d = dev_of(cb);
    VkImageView local[MAXATT]; VkRenderPassAttachmentBeginInfo *ab; const VkImageView *orig;
    VkRenderPassBeginInfo b = *bi;
    b.framebuffer = begin_rp(d, cb, bi, local, &ab, &orig);
    d->CmdBeginRenderPass2(cb, &b, sbi);
    if (ab) ab->pAttachments = orig;
}
static VKAPI_ATTR void VKAPI_CALL l_CmdEndRenderPass(VkCommandBuffer cb) {
    struct dev *d = dev_of(cb);
    d->CmdEndRenderPass(cb);
    end_rp(d, cb);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo *ei) {
    struct dev *d = dev_of(cb);
    d->CmdEndRenderPass2(cb, ei);
    end_rp(d, cb);
}

/* ---- dynamic rendering ---- */
static VKAPI_ATTR void VKAPI_CALL l_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    struct dev *d = dev_of(cb);
    VkRenderingInfo r = *ri;
    VkRenderingAttachmentInfo ca[MAXATT];
    pthread_mutex_lock(&lk);
    struct cbs *s = cb_state(cb);
    int resuming = (ri->flags & VK_RENDERING_RESUMING_BIT) != 0;
    if (!resuming) memset(s, 0, sizeof *s);
    s->dyn_suspending = (ri->flags & VK_RENDERING_SUSPENDING_BIT) != 0;
    uint32_t n = ri->colorAttachmentCount;
    struct view *tv[MAXATT] = { 0 }, *tr[MAXATT] = { 0 }; int ntracked = 0, nother = 0;
    if (n <= MAXATT) {
        for (uint32_t i = 0; i < n; i++) {
            const VkRenderingAttachmentInfo *a = &ri->pColorAttachments[i];
            if (!a->imageView) continue;
            if ((tv[i] = map_get(&views, H(a->imageView)))) ntracked++; else nother++;
            if (a->resolveMode != VK_RESOLVE_MODE_NONE && a->resolveImageView && (tr[i] = map_get(&views, H(a->resolveImageView)))) ntracked++;
        }
        if ((ri->pDepthAttachment && ri->pDepthAttachment->imageView) || (ri->pStencilAttachment && ri->pStencilAttachment->imageView)) nother++;
    }
    if (ntracked && nother) {
        int ok = 1;
        for (uint32_t i = 0; i < n && ok; i++) {
            ca[i] = ri->pColorAttachments[i];
            if (tv[i]) { ok = ensure_view_shadow(tv[i]); ca[i].imageView = tv[i]->sh; }
            if (tr[i] && ok) { ok = ensure_view_shadow(tr[i]); ca[i].resolveImageView = tr[i]->sh; }
        }
        if (ok) {
            r.pColorAttachments = ca;
            if (!resuming) {
                s->active = 1; s->area = ri->renderArea; s->n = 0;
                for (uint32_t i = 0; i < n; i++) {
                    const VkRenderingAttachmentInfo *a = &ri->pColorAttachments[i];
                    if (tv[i]) {
                        struct pend *q = &s->p[s->n++];
                        q->vw = tv[i]; q->init = q->fin = a->imageLayout;
                        q->load = a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD; q->store = a->storeOp == VK_ATTACHMENT_STORE_OP_STORE;
                        pre(d, cb, q, s->area);
                    }
                    if (tr[i] && s->n < MAXATT) {
                        struct pend *q = &s->p[s->n++];
                        q->vw = tr[i]; q->init = q->fin = a->resolveImageLayout; q->load = 0; q->store = 1;
                        pre(d, cb, q, s->area);
                    }
                }
                LOG_PASS("dynamic rendering with %d LINEAR attachment(s) + %d other: shadowed\n", ntracked, nother);
            }
        }
    }
    pthread_mutex_unlock(&lk);
    d->CmdBeginRendering(cb, &r);
}
static VKAPI_ATTR void VKAPI_CALL l_CmdEndRendering(VkCommandBuffer cb) {
    struct dev *d = dev_of(cb);
    d->CmdEndRendering(cb);
    pthread_mutex_lock(&lk);
    struct cbs *s = map_get(&cbss, H(cb));
    int suspending = s && s->dyn_suspending;
    pthread_mutex_unlock(&lk);
    if (!suspending) end_rp(d, cb);   /* shortcut: a pass suspended in one command buffer and resumed in another is not copied back */
}

/* ---- dispatch ---- */
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL l_GetDeviceProcAddr(VkDevice dv, const char *name);
static PFN_vkVoidFunction dev_intercept(const char *n) {
#define I(f, fn) if (!strcmp(n, "vk" #f)) return (PFN_vkVoidFunction)fn
    I(GetDeviceProcAddr, l_GetDeviceProcAddr); I(DestroyDevice, l_DestroyDevice);
    I(CreateImage, l_CreateImage); I(DestroyImage, l_DestroyImage); I(CreateImageView, l_CreateImageView); I(DestroyImageView, l_DestroyImageView);
    I(CreateRenderPass, l_CreateRenderPass); I(CreateRenderPass2, l_CreateRenderPass2); I(CreateRenderPass2KHR, l_CreateRenderPass2);
    I(DestroyRenderPass, l_DestroyRenderPass); I(CreateFramebuffer, l_CreateFramebuffer); I(DestroyFramebuffer, l_DestroyFramebuffer);
    I(BeginCommandBuffer, l_BeginCommandBuffer);
    I(CmdBeginRenderPass, l_CmdBeginRenderPass); I(CmdBeginRenderPass2, l_CmdBeginRenderPass2); I(CmdBeginRenderPass2KHR, l_CmdBeginRenderPass2);
    I(CmdEndRenderPass, l_CmdEndRenderPass); I(CmdEndRenderPass2, l_CmdEndRenderPass2); I(CmdEndRenderPass2KHR, l_CmdEndRenderPass2);
    I(CmdBeginRendering, l_CmdBeginRendering); I(CmdBeginRenderingKHR, l_CmdBeginRendering);
    I(CmdEndRendering, l_CmdEndRendering); I(CmdEndRenderingKHR, l_CmdEndRendering);
#undef I
    return NULL;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL l_GetDeviceProcAddr(VkDevice dv, const char *name) {
    struct dev *d = dev_of(dv);
    PFN_vkVoidFunction next = d->gdpa(dv, name);
    PFN_vkVoidFunction mine = dev_intercept(name);
    return mine && next ? mine : next;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL l_GetInstanceProcAddr(VkInstance i, const char *name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)l_GetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)l_CreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)l_DestroyInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)l_CreateDevice;
    if (!i) return NULL;
    pthread_mutex_lock(&lk); struct inst *in = map_get(&insts, H(key(i))); pthread_mutex_unlock(&lk);
    if (!in) return NULL;
    PFN_vkVoidFunction next = in->gipa(i, name);
    PFN_vkVoidFunction mine = dev_intercept(name);
    return mine && next ? mine : next;
}
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *p) {
    if (p->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (p->loaderLayerInterfaceVersion > 2) p->loaderLayerInterfaceVersion = 2;
    p->pfnGetInstanceProcAddr = l_GetInstanceProcAddr;
    p->pfnGetDeviceProcAddr = l_GetDeviceProcAddr;
    p->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance i, const char *n) { return l_GetInstanceProcAddr(i, n); }
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice d, const char *n) { return l_GetDeviceProcAddr(d, n); }
