#!/usr/bin/env python3
"""Run from the Mesa source root by tools/venus-android/build.sh; idempotent. Venus patches for running on Android over vtest.

1. vtest is the transport without VN_DEBUG=vtest (Android apps cannot set environment variables) and its default socket is
   /dev/socket/vtest, where gbOS86 runs virgl_test_server --venus on NVIDIA's Vulkan driver (usb/nvidia.sh). There is no virtio-gpu
   here, so vn_renderer_create's virtgpu attempt fails first and falls back to vtest.
2. dma-buf import over vtest (protocol version 5, tools/venus-android/patch_virglrenderer.py adds the server side): the dma-buf is sent
   with SCM_RIGHTS and the server wraps it in a HOST3D blob resource. Android's swapchain (VK_ANDROID_native_buffer) and
   AHardwareBuffer imports need it; stock vtest has create_from_dma_buf = NULL and has_dma_buf_import = false. Only enabled when the
   server negotiated version 5, so a stock server still works for everything else.
"""
import sys

def edit(path, old, new, marker):
    s = open(path).read()
    if marker in s:
        return
    if s.count(old) != 1:
        sys.exit('%s: anchor not found exactly once: %r' % (path, old[:70]))
    open(path, 'w').write(s.replace(old, new))

P = 'src/virtio/vtest/vtest_protocol.h'
edit(P, '#define VTEST_DEFAULT_SOCKET_NAME "/tmp/.virgl_test"', '#define VTEST_DEFAULT_SOCKET_NAME "/dev/socket/vtest"', '/dev/socket/vtest')
edit(P, '#define VTEST_PROTOCOL_VERSION 4\n', '#define VTEST_PROTOCOL_VERSION 5\n', 'VTEST_PROTOCOL_VERSION 5')
edit(P, '#define VCMD_RESOURCE_EXPORT_FD 38\n',
     '#define VCMD_RESOURCE_EXPORT_FD 38\n\n/* since protocol version 5 (gbOS86): import a dma-buf (sent with SCM_RIGHTS) as a HOST3D blob resource */\n'
     '#define VCMD_RESOURCE_IMPORT_FD 39\n', 'VCMD_RESOURCE_IMPORT_FD 39')
edit(P, '#define VCMD_RESOURCE_EXPORT_FD_RES_HANDLE 0\n',
     '#define VCMD_RESOURCE_EXPORT_FD_RES_HANDLE 0\n\n/* VCMD_RESOURCE_IMPORT_FD: request = size, then the fd; response = res_id */\n'
     '#define VCMD_RES_IMPORT_FD_SIZE 2\n#define VCMD_RES_IMPORT_FD_SIZE_LO 0\n#define VCMD_RES_IMPORT_FD_SIZE_HI 1\n',
     'VCMD_RES_IMPORT_FD_SIZE 2')

V = 'src/virtio/vulkan/vn_renderer_vtest.c'
# 1. no VN_DEBUG=vtest needed for the default socket
edit(V, '''   /* disallow VTEST_DEFAULT_SOCKET_NAME on vtest fallback */
   if (!VN_DEBUG(VTEST) && !socket_name)
      return VK_ERROR_INITIALIZATION_FAILED;
''', '''   /* gbOS86: the vtest fallback uses VTEST_DEFAULT_SOCKET_NAME (/dev/socket/vtest); Android apps cannot set VN_DEBUG */
''', 'gbOS86: the vtest fallback uses VTEST_DEFAULT_SOCKET_NAME')

# 2. dma-buf import: the vcmd, an fd sender, the bo op, and enabling it for protocol >= 5
IMPORT = r'''
/* gbOS86: VCMD_RESOURCE_IMPORT_FD (protocol 5) */
static void
vtest_send_fd(struct vtest *vtest, int fd)
{
   char c = 0;
   struct iovec iov = { .iov_base = &c, .iov_len = 1 };
   char control[CMSG_SPACE(sizeof(int))];
   struct msghdr msg = {
      .msg_iov = &iov,
      .msg_iovlen = 1,
      .msg_control = control,
      .msg_controllen = sizeof(control),
   };
   memset(control, 0, sizeof(control));
   struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
   cmsg->cmsg_level = SOL_SOCKET;
   cmsg->cmsg_type = SCM_RIGHTS;
   cmsg->cmsg_len = CMSG_LEN(sizeof(int));
   memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
   ssize_t ret;
   do {
      ret = sendmsg(vtest->sock_fd, &msg, 0);
   } while (ret < 0 && errno == EINTR);
   if (ret != 1) {
      vn_log(vtest->instance, "lost connection to rendering server on sendmsg %zi %d", ret, errno);
      abort();
   }
}

static uint32_t
vtest_vcmd_resource_import_fd(struct vtest *vtest, VkDeviceSize size, int fd)
{
   uint32_t vtest_hdr[VTEST_HDR_SIZE];
   uint32_t vcmd_import[VCMD_RES_IMPORT_FD_SIZE];

   vtest_hdr[VTEST_CMD_LEN] = VCMD_RES_IMPORT_FD_SIZE;
   vtest_hdr[VTEST_CMD_ID] = VCMD_RESOURCE_IMPORT_FD;
   vcmd_import[VCMD_RES_IMPORT_FD_SIZE_LO] = (uint32_t)size;
   vcmd_import[VCMD_RES_IMPORT_FD_SIZE_HI] = (uint32_t)(size >> 32);

   vtest_write(vtest, vtest_hdr, sizeof(vtest_hdr));
   vtest_write(vtest, vcmd_import, sizeof(vcmd_import));
   vtest_send_fd(vtest, fd);

   vtest_read(vtest, vtest_hdr, sizeof(vtest_hdr));
   assert(vtest_hdr[VTEST_CMD_LEN] == 1);
   assert(vtest_hdr[VTEST_CMD_ID] == VCMD_RESOURCE_IMPORT_FD);

   uint32_t res_id;
   vtest_read(vtest, &res_id, sizeof(res_id));
   return res_id;
}

static VkResult
vtest_bo_create_from_dma_buf(struct vn_renderer *renderer,
                             VkDeviceSize size,
                             int fd,
                             VkMemoryPropertyFlags flags,
                             struct vn_renderer_bo **out_bo)
{
   struct vtest *vtest = (struct vtest *)renderer;

   /* the whole dma-buf is imported; size may be a sub-range of it. A size above the dma-buf's is left to the renderer's import
    * (like virtgpu_bo_create_from_dma_buf, which only drops the mapping then), and logged. */
   const off_t real_size = lseek(fd, 0, SEEK_END);
   if (real_size <= 0) {
      vn_log(vtest->instance, "dma-buf import: lseek failed (%s)", strerror(errno));
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }
   if ((VkDeviceSize)real_size < size)
      vn_log(vtest->instance, "dma-buf import: allocation %llu > dma-buf %llu", (unsigned long long)size, (unsigned long long)real_size);

   /* kept for vtest_bo_map / vtest_bo_export_dma_buf */
   const int res_fd = os_dupfd_cloexec(fd);
   if (res_fd < 0)
      return VK_ERROR_TOO_MANY_OBJECTS;

   mtx_lock(&vtest->sock_mutex);
   const uint32_t res_id = vtest_vcmd_resource_import_fd(vtest, real_size, fd);
   mtx_unlock(&vtest->sock_mutex);
   if (!res_id) {
      close(res_fd);
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   }

   uint32_t blob_flags = VCMD_BLOB_FLAG_SHAREABLE;
   if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
      blob_flags |= VCMD_BLOB_FLAG_MAPPABLE;

   struct vtest_bo *bo = util_sparse_array_get(&vtest->bo_array, res_id);
   *bo = (struct vtest_bo){
      .base = {
         .refcount = VN_REFCOUNT_INIT(1),
         .res_id = res_id,
         .mmap_size = real_size,
      },
      .res_fd = res_fd,
      .blob_flags = blob_flags,
   };

   *out_bo = &bo->base;
   return VK_SUCCESS;
}
'''
s = open(V).read()
if 'vtest_bo_create_from_dma_buf' not in s:
    anchor = '\nstatic bool\nvtest_bo_destroy(struct vn_renderer *renderer, struct vn_renderer_bo *_bo)\n'
    if s.count(anchor) != 1:
        sys.exit('%s: vtest_bo_destroy anchor not found exactly once' % V)
    s = s.replace(anchor, IMPORT + anchor)
    open(V, 'w').write(s)
edit(V, '   info->has_dma_buf_import = false;\n', '   info->has_dma_buf_import = vtest->protocol_version >= 5;\n', 'has_dma_buf_import = vtest->protocol_version >= 5')
edit(V, '   vtest->base.bo_ops.create_from_dma_buf = NULL;\n',
     '   vtest->base.bo_ops.create_from_dma_buf =\n      vtest->protocol_version >= 5 ? vtest_bo_create_from_dma_buf : NULL;\n',
     'protocol_version >= 5 ? vtest_bo_create_from_dma_buf')
s = open(V).read()
for inc in ('#include <sys/socket.h>', '#include <unistd.h>'):
    if inc not in s:
        sys.exit('%s: expected %s to be included already' % (V, inc))
# 3. vn_device_memory_emit_report reads mem->base_bo->res_id for any import/export, also when the import failed and base_bo is NULL:
#    SurfaceFlinger's RenderEngine crashed there (SIGSEGV fault addr 0x4 in vn_AllocateMemory, boot-16 2026-12-03) instead of getting
#    the error back.
edit('src/virtio/vulkan/vn_device_memory.c',
     '      (mem_vk->import_handle_type | mem_vk->export_handle_types)\n         ? mem->base_bo->res_id\n',
     '      ((mem_vk->import_handle_type | mem_vk->export_handle_types) && mem->base_bo)\n         ? mem->base_bo->res_id\n',
     '&& mem->base_bo)\n         ? mem->base_bo->res_id')
# 4. NVIDIA lists DRM_FORMAT_MOD_LINEAR without COLOR_ATTACHMENT (sampled only), yet renders correctly into LINEAR images (render-pass
#    clear + draw, verified on an RTX 3050: build/lrt/linear_render_test.c) and accepts them in vkGetPhysicalDeviceImageFormatProperties2
#    and vkCreateImage. gralloc on nvidia-drm only has linear dumb buffers, so ANGLE refused every writeable AHardwareBuffer
#    (eglCreateImageKHR EGL_BAD_PARAMETER, SurfaceFlinger "Failed to create a valid texture", boot-17 2026-12-03). Report LINEAR with
#    the render-target features the format has in optimal tiling. (Boot-18 still failed: the cause was 5. below.)
LINEAR_FIX = """   vn_sanitize_format_properties(format, props, props3);

   /* gbOS86: NVIDIA renders into LINEAR images but does not list COLOR_ATTACHMENT for DRM_FORMAT_MOD_LINEAR (tools/venus-android/patch_mesa.py) */
   {
      const VkFormatFeatureFlags rt = props->optimalTilingFeatures &
         (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT);
      vk_foreach_struct(stype, s, pFormatProperties->pNext) {
         if (stype == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT) {
            VkDrmFormatModifierPropertiesListEXT *l = (VkDrmFormatModifierPropertiesListEXT *)s;
            for (uint32_t i = 0; l->pDrmFormatModifierProperties && i < l->drmFormatModifierCount; i++) {
               if (l->pDrmFormatModifierProperties[i].drmFormatModifier == 0 /* DRM_FORMAT_MOD_LINEAR */)
                  l->pDrmFormatModifierProperties[i].drmFormatModifierTilingFeatures |= rt;
            }
         } else if (stype == VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT) {
            VkDrmFormatModifierPropertiesList2EXT *l = (VkDrmFormatModifierPropertiesList2EXT *)s;
            for (uint32_t i = 0; l->pDrmFormatModifierProperties && i < l->drmFormatModifierCount; i++) {
               if (l->pDrmFormatModifierProperties[i].drmFormatModifier == 0 /* DRM_FORMAT_MOD_LINEAR */)
                  l->pDrmFormatModifierProperties[i].drmFormatModifierTilingFeatures |= (VkFormatFeatureFlags2)rt;
            }
         }
      }
   }
"""
edit('src/virtio/vulkan/vn_physical_device.c', '   vn_sanitize_format_properties(format, props, props3);\n', LINEAR_FIX,
     'gbOS86: NVIDIA renders into LINEAR images')
# 5. Venus imports every AHardwareBuffer / swapchain buffer with the gralloc buffer's DRM modifier (LINEAR: nvidia-drm dumb buffers),
#    and ANGLE asks for VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT on every AHB image (with GPU_SAMPLED_IMAGE usage). NVIDIA refuses
#    INPUT_ATTACHMENT on LINEAR (vkCreateImage and vkGetPhysicalDeviceImageFormatProperties2 -> VK_ERROR_FORMAT_NOT_SUPPORTED, RTX 3050
#    620.73.04; the same image without that bit imports and renders), so every eglCreateImageKHR of SurfaceFlinger's buffers failed
#    with EGL_BAD_PARAMETER (boot-18 2026-12-03). Drop the bit for LINEAR images: ANGLE only uses it for framebuffer-fetch emulation.
STRIP = """   if (result != VK_SUCCESS)
      return result;

   /* gbOS86: NVIDIA refuses INPUT_ATTACHMENT on LINEAR images (tools/venus-android/patch_mesa.py 5.) */
   if (mod_info.drmFormatModifier == 0 /* DRM_FORMAT_MOD_LINEAR */)
      create_info->usage &= ~VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
"""
A = 'src/virtio/vulkan/vn_android.c'
if 'patch_mesa.py 5.' not in open(A).read():
    edit(A, """   VkResult result = vk_android_get_anb_layout(create_info, &mod_info,
                                               layouts, VN_MAX_PLANES);
   if (result != VK_SUCCESS)
      return result;
""", """   VkResult result = vk_android_get_anb_layout(create_info, &mod_info,
                                               layouts, VN_MAX_PLANES);
""" + STRIP, 'never-present-marker-anb')
    edit(A, """   result = vk_android_get_ahb_layout(ahb, &mod_info, layouts, VN_MAX_PLANES);
   if (result != VK_SUCCESS)
      return result;
""", """   result = vk_android_get_ahb_layout(ahb, &mod_info, layouts, VN_MAX_PLANES);
""" + STRIP, 'never-present-marker-ahb')
# 6. vtest has no way to export a sync_file (sync_ops.export_syncobj = NULL, has_external_sync = false), but HWUI (every app's
#    RenderThread) and bootanimation create SYNC_FD-exportable semaphores anyway and call vkGetSemaphoreFdKHR after each frame:
#    Venus called the NULL op (SIGSEGV pc 0 from vn_GetSemaphoreFdKHR, boot-19 2026-12-03: black screen with only the cursor).
#    Export by waiting for the sync on the CPU and returning -1, the SYNC_FD value for "already signaled", which Android accepts.
#    shortcut: the CPU waits for each frame's GPU work, so CPU and GPU do not overlap; a real sync_file needs server-side export.
EXPORT = """static VkResult
vtest_wait(struct vn_renderer *renderer, const struct vn_renderer_wait *wait);

/* gbOS86: no sync_file over vtest; wait and hand out -1 = signaled (tools/venus-android/patch_mesa.py 6.) */
static int
vtest_sync_export_syncobj(struct vn_renderer *renderer,
                          struct vn_renderer_sync *sync,
                          bool sync_file)
{
   const uint64_t val = 1;
   const struct vn_renderer_wait wait = {
      .timeout = UINT64_MAX,
      .syncs = &sync,
      .sync_values = &val,
      .sync_count = 1,
   };
   vtest_wait(renderer, &wait);
   return -1;
}

static VkResult
vtest_wait(struct vn_renderer *renderer, const struct vn_renderer_wait *wait)
{
"""
edit(V, """static VkResult
vtest_wait(struct vn_renderer *renderer, const struct vn_renderer_wait *wait)
{
""", EXPORT, 'patch_mesa.py 6.')
edit(V, '   vtest->base.sync_ops.export_syncobj = NULL;\n', '   vtest->base.sync_ops.export_syncobj = vtest_sync_export_syncobj;\n',
     'export_syncobj = vtest_sync_export_syncobj;')
# 7. NVIDIA's memory requirement for a LINEAR multi-planar image rounds every plane's height up to 64 rows (YV12 1280x720:
#    1536*768 + 2*768*384 = 1769472) and ignores the explicit plane offsets, so it can exceed the gralloc dma-buf (1536 x 1088 rows =
#    1671168). Importing the dma-buf with the larger allocationSize fails on the host (VK_ERROR_OUT_OF_DEVICE_MEMORY), but Venus allocates
#    asynchronously, so the bind then names memory the renderer never created ("failed to look up object", "vkBindImageMemory2 resulted
#    in CS error"), the ring goes fatal and SurfaceFlinger aborts: the whole UI restarts as soon as a video plays (Play Store search,
#    boot-23 2026-12-03). The same import at the dma-buf's real size succeeds and binds (RTX 3050, 620.73.04; the planes lie inside it).
DMABUF_CLAMP = """   const VkMemoryType *mem_type =
      &dev->physical_device->memory_properties
          .memoryTypes[alloc_info->memoryTypeIndex];

   /* gbOS86: never import more than the dma-buf holds (tools/venus-android/patch_mesa.py 7.) */
   VkMemoryAllocateInfo clamped_info = *alloc_info;
   const off_t dma_buf_size = lseek(fd, 0, SEEK_END);
   if (dma_buf_size > 0 && clamped_info.allocationSize > (VkDeviceSize)dma_buf_size) {
      vn_log(dev->instance, "dma-buf import: allocationSize %" PRIu64 " clamped to the dma-buf's %" PRIu64,
             (uint64_t)clamped_info.allocationSize, (uint64_t)dma_buf_size);
      clamped_info.allocationSize = dma_buf_size;
      mem->base.vk.size = dma_buf_size;
   }
   alloc_info = &clamped_info;
"""
edit('src/virtio/vulkan/vn_device_memory.c', """   const VkMemoryType *mem_type =
      &dev->physical_device->memory_properties
          .memoryTypes[alloc_info->memoryTypeIndex];

   struct vn_renderer_bo *bo;
   VkResult result = vn_renderer_bo_create_from_dma_buf(""", DMABUF_CLAMP + """
   struct vn_renderer_bo *bo;
   VkResult result = vn_renderer_bo_create_from_dma_buf(""", 'patch_mesa.py 7.')
# 8. Advertise SYNC_FD fences and semaphores (VK_KHR_external_fence_fd / VK_KHR_external_semaphore_fd) over vtest too. Android apps
#    take them for granted (Android's Vulkan requirements include them): Chrome's GPU process died on a NULL call 4 s after every
#    start (boot-23 2026-12-03, 192 tombstones), the suspected missing entry point. Export is 6. (CPU wait, -1 = signaled); imported
#    sync fds were always handled on the driver side (VN_SYNC_TYPE_IMPORTED_SYNC_FD, waited on the CPU); has_external_sync gates
#    nothing else on Android (vn_wsi.c's use is Linux WSI only).
edit(V, '   info->has_external_sync = false;\n',
     '   info->has_external_sync = true; /* gbOS86: tools/venus-android/patch_mesa.py 8. */\n', 'patch_mesa.py 8.')
# 9. Linux build only (the island's /opt/venus, for host tests): Linux WSI's vn_wsi_sync_wait polls the exported fd, and 6. hands out
#    -1, which poll() ignores, so it waited forever (build/lrt/synctest hung in vkGetSemaphoreFdKHR). Android has a no-op stub there.
edit('src/virtio/vulkan/vn_wsi.c', """vn_wsi_sync_wait(struct vn_device *dev, int fd)
{
""", """vn_wsi_sync_wait(struct vn_device *dev, int fd)
{
   if (fd < 0) /* gbOS86: -1 = already signaled (tools/venus-android/patch_mesa.py 9.) */
      return;
""", 'patch_mesa.py 9.) */')
# 10. VK_EXT_memory_budget is only advertised with VN_DEBUG=mem_budget (each budget query is a renderer roundtrip). Roblox sizes its
#     video memory from the budget and without it assumed 64 MB on the 4 GB RTX 3050 ("VULKAN heapIndex = 0 ... heapSize = 0",
#     "setting caps.videoMemory = 67108864", boot-24 2026-12-03): texture streaming at a fraction of the card, framerate below 30.
edit('src/virtio/vulkan/vn_physical_device.c', '      .EXT_memory_budget = VN_DEBUG(MEM_BUDGET),\n',
     '      .EXT_memory_budget = true, /* gbOS86: tools/venus-android/patch_mesa.py 10. */\n', 'patch_mesa.py 10.')
# 11. Over vtest the server's HOST_VISIBLE|HOST_COHERENT (uncached, write-combined on the host) system memory is mapped uncached in the
#     app: CPU writes 665 MB/s instead of 22 GB/s natively (build/lrt/memspeed, RTX 3050, NVIDIA type 3); the cached coherent type
#     writes 16 GB/s through Venus. Engines upload per-frame data into the first HOST_VISIBLE|HOST_COHERENT type, so Roblox spent its
#     frame storing to uncached memory: one core busy, the GPU 4-15% busy at full clocks, 30-40 fps (boot-27 2026-12-04). Such a type
#     stops being host-visible when a cached coherent type exists in the same heap; every buffer and linear image allows both
#     (memoryTypeBits 0x3b), so allocations move to the cached one.
UNCACHED = """   if (!has_coherent_cached) {
      props->memoryTypes[first_coherent].propertyFlags |=
         VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
   }

   /* gbOS86: uncached coherent system memory is mapped uncached over vtest (tools/venus-android/patch_mesa.py 11.) */
   const VkMemoryPropertyFlags hv_coh = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
      VkMemoryPropertyFlags *flags = &props->memoryTypes[i].propertyFlags;
      if ((*flags & (hv_coh | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) != hv_coh)
         continue;
      for (uint32_t j = 0; j < props->memoryTypeCount; j++) {
         const VkMemoryType *other = &props->memoryTypes[j];
         if (j != i && other->heapIndex == props->memoryTypes[i].heapIndex &&
             (other->propertyFlags & (hv_coh | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
                (hv_coh | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
            *flags &= ~hv_coh;
            break;
         }
      }
   }
"""
edit('src/virtio/vulkan/vn_physical_device.c', """   if (!has_coherent_cached) {
      props->memoryTypes[first_coherent].propertyFlags |=
         VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
   }
""", UNCACHED, 'patch_mesa.py 11.')
print('venus: vtest default socket /dev/socket/vtest without VN_DEBUG; dma-buf import over vtest (protocol 5); emit_report NULL bo guard; LINEAR render-target features; no INPUT_ATTACHMENT on LINEAR AHB/ANB images; sync_file export as CPU wait + -1; dma-buf imports clamped to the dma-buf size; SYNC_FD fences/semaphores over vtest; Linux WSI skips fd -1; VK_EXT_memory_budget; no uncached host-visible type')
