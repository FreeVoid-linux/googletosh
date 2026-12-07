#!/usr/bin/env python3
"""Run from the virglrenderer (1.3.0) source root; idempotent.

vtest gains VCMD_RESOURCE_IMPORT_FD (protocol version 5): the client sends a dma-buf over the socket (SCM_RIGHTS, like the DRM sync
commands do) and the server wraps it in a HOST3D blob resource attached to the client's context, so the Venus renderer can import it
(vkAllocateMemory with the resource -> VK_EXT_external_memory_dma_buf on the host driver). Android's swapchain and AHardwareBuffers
are gralloc dma-bufs; without this a vtest client cannot render into them. Clients that only know version 4 negotiate 4 and never send it.
"""
import sys

def edit(path, old, new, marker):
    s = open(path).read()
    if marker in s:
        return
    if s.count(old) != 1:
        sys.exit('%s: anchor not found exactly once: %r' % (path, old[:60]))
    open(path, 'w').write(s.replace(old, new))

edit('vtest/vtest_protocol.h', '#define VTEST_PROTOCOL_VERSION 4\n', '#define VTEST_PROTOCOL_VERSION 5\n', 'VTEST_PROTOCOL_VERSION 5')
edit('vtest/vtest_protocol.h', '#define VCMD_RESOURCE_EXPORT_FD 38\n',
     '#define VCMD_RESOURCE_EXPORT_FD 38\n\n/* since protocol version 5 (gbOS86): import a dma-buf (sent with SCM_RIGHTS) as a HOST3D blob resource */\n'
     '#define VCMD_RESOURCE_IMPORT_FD 39\n', 'VCMD_RESOURCE_IMPORT_FD 39')
edit('vtest/vtest_protocol.h', '#define VCMD_RESOURCE_EXPORT_FD_RES_HANDLE 0\n',
     '#define VCMD_RESOURCE_EXPORT_FD_RES_HANDLE 0\n\n/* VCMD_RESOURCE_IMPORT_FD: request = size, then the fd; response = res_id */\n'
     '#define VCMD_RES_IMPORT_FD_SIZE 2\n#define VCMD_RES_IMPORT_FD_SIZE_LO 0\n#define VCMD_RES_IMPORT_FD_SIZE_HI 1\n',
     'VCMD_RES_IMPORT_FD_SIZE 2')
edit('vtest/vtest.h', 'int vtest_resource_export_fd(uint32_t length_dw);\n',
     'int vtest_resource_export_fd(uint32_t length_dw);\nint vtest_resource_import_fd(uint32_t length_dw);\n', 'vtest_resource_import_fd')

IMPL = r'''
int vtest_resource_import_fd(UNUSED uint32_t length_dw)
{
   struct vtest_context *ctx = vtest_get_current_context();
   uint32_t import_buf[VCMD_RES_IMPORT_FD_SIZE];
   uint32_t resp_buf[VTEST_HDR_SIZE + 1];
   struct virgl_renderer_resource_import_blob_args args;
   struct vtest_resource *res;
   int fd;
   int ret;

   ret = ctx->input->read(ctx->input, import_buf, sizeof(import_buf));
   if (ret != sizeof(import_buf))
      return -1;

   fd = vtest_receive_fd(ctx->input->data.fd);
   if (fd < 0)
      return report_failed_call("vtest_receive_fd", fd);

   res = vtest_new_resource(0);
   if (!res) {
      close(fd);
      return -ENOMEM;
   }

   memset(&args, 0, sizeof(args));
   args.res_handle = res->res_id;
   args.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
   args.fd_type = VIRGL_RENDERER_BLOB_FD_TYPE_DMABUF;
   args.fd = fd;
   args.size = import_buf[VCMD_RES_IMPORT_FD_SIZE_LO];
   args.size |= (uint64_t)import_buf[VCMD_RES_IMPORT_FD_SIZE_HI] << 32;

   /* on success the resource owns fd */
   ret = virgl_renderer_resource_import_blob(&args);
   if (ret) {
      close(fd);
      vtest_unref_resource(res);
      return report_failed_call("virgl_renderer_resource_import_blob", ret);
   }

   virgl_renderer_ctx_attach_resource(ctx->ctx_id, res->res_id);

   resp_buf[VTEST_CMD_LEN] = 1;
   resp_buf[VTEST_CMD_ID] = VCMD_RESOURCE_IMPORT_FD;
   resp_buf[VTEST_CMD_DATA_START] = res->res_id;
   ret = vtest_block_write(ctx->out_fd, resp_buf, sizeof(resp_buf));
   if (ret < 0) {
      vtest_unref_resource(res);
      return ret;
   }

   util_hash_table_set(ctx->resource_table, intptr_to_pointer(res->res_id), res);
   return 0;
}
'''
s = open('vtest/vtest_renderer.c').read()
if 'int vtest_resource_import_fd(' not in s:
    open('vtest/vtest_renderer.c', 'w').write(s.rstrip('\n') + '\n' + IMPL)

s = open('vtest/vtest_server.c').read()
if 'RESOURCE_IMPORT_FD' not in s:
    i = s.index('HANDLER(RESOURCE_EXPORT_FD')
    j = s.index('\n', i) + 1
    s = s[:j] + '   /* since protocol version 5 (gbOS86) */\n   HANDLER(RESOURCE_IMPORT_FD,          resource_import_fd,        true   ),\n' + s[j:]
    open('vtest/vtest_server.c', 'w').write(s)
print('virglrenderer: vtest VCMD_RESOURCE_IMPORT_FD (protocol 5)')
