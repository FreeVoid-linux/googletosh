// cuda_smoke: proves the NVIDIA proprietary driver can run real GPU work.
// Talks to libcuda.so.1 directly (no CUDA toolkit needed): device info, a PTX vector-add kernel
// JIT-compiled by the driver and checked on the CPU, and pinned host<->device copy bandwidth.
// Exit code 0 = every check passed.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext, *CUmodule, *CUfunction, *CUstream;
typedef unsigned long long CUdeviceptr;

static const char ptx[] =
    ".version 7.0\n.target sm_52\n.address_size 64\n"
    ".visible .entry vadd(.param .u64 a, .param .u64 b, .param .u64 c, .param .u32 n)\n{\n"
    " .reg .pred p;\n .reg .b32 r<6>;\n .reg .f32 f<4>;\n .reg .b64 rd<11>;\n"
    " ld.param.u64 rd1, [a];\n ld.param.u64 rd2, [b];\n ld.param.u64 rd3, [c];\n ld.param.u32 r1, [n];\n"
    " mov.u32 r2, %ctaid.x;\n mov.u32 r3, %ntid.x;\n mov.u32 r4, %tid.x;\n mad.lo.s32 r5, r2, r3, r4;\n"
    " setp.ge.u32 p, r5, r1;\n @p bra DONE;\n"
    " cvta.to.global.u64 rd4, rd1;\n cvta.to.global.u64 rd5, rd2;\n cvta.to.global.u64 rd6, rd3;\n"
    " mul.wide.u32 rd7, r5, 4;\n add.s64 rd8, rd4, rd7;\n add.s64 rd9, rd5, rd7;\n add.s64 rd10, rd6, rd7;\n"
    " ld.global.f32 f1, [rd8];\n ld.global.f32 f2, [rd9];\n add.f32 f3, f1, f2;\n st.global.f32 [rd10], f3;\n"
    "DONE:\n ret;\n}\n";

static void *lib;
#define SYM(name) name##_t name = (name##_t)dlsym(lib, #name)
#define CK(call) do { CUresult _r = (call); if (_r) { const char *s = "?"; if (cuGetErrorString) cuGetErrorString(_r, &s); \
    printf("FAIL %s -> %d %s\n", #call, _r, s); return 1; } } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(void) {
    lib = dlopen("libcuda.so.1", RTLD_NOW);
    if (!lib) { printf("FAIL dlopen libcuda.so.1: %s\n", dlerror()); return 1; }
    typedef CUresult (*cuGetErrorString_t)(CUresult, const char **);
    typedef CUresult (*cuInit_t)(unsigned);
    typedef CUresult (*cuDriverGetVersion_t)(int *);
    typedef CUresult (*cuDeviceGet_t)(CUdevice *, int);
    typedef CUresult (*cuDeviceGetName_t)(char *, int, CUdevice);
    typedef CUresult (*cuDeviceTotalMem_v2_t)(size_t *, CUdevice);
    typedef CUresult (*cuDevicePrimaryCtxRetain_t)(CUcontext *, CUdevice);
    typedef CUresult (*cuCtxSetCurrent_t)(CUcontext);
    typedef CUresult (*cuMemAlloc_v2_t)(CUdeviceptr *, size_t);
    typedef CUresult (*cuMemAllocHost_v2_t)(void **, size_t);
    typedef CUresult (*cuMemcpyHtoD_v2_t)(CUdeviceptr, const void *, size_t);
    typedef CUresult (*cuMemcpyDtoH_v2_t)(void *, CUdeviceptr, size_t);
    typedef CUresult (*cuModuleLoadData_t)(CUmodule *, const void *);
    typedef CUresult (*cuModuleGetFunction_t)(CUfunction *, CUmodule, const char *);
    typedef CUresult (*cuLaunchKernel_t)(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                                         unsigned, CUstream, void **, void **);
    typedef CUresult (*cuCtxSynchronize_t)(void);
    SYM(cuGetErrorString); SYM(cuInit); SYM(cuDriverGetVersion); SYM(cuDeviceGet); SYM(cuDeviceGetName);
    SYM(cuDeviceTotalMem_v2); SYM(cuDevicePrimaryCtxRetain); SYM(cuCtxSetCurrent); SYM(cuMemAlloc_v2);
    SYM(cuMemAllocHost_v2); SYM(cuMemcpyHtoD_v2); SYM(cuMemcpyDtoH_v2); SYM(cuModuleLoadData);
    SYM(cuModuleGetFunction); SYM(cuLaunchKernel); SYM(cuCtxSynchronize);
    if (!cuInit || !cuLaunchKernel || !cuDevicePrimaryCtxRetain) { printf("FAIL missing libcuda symbols\n"); return 1; }

    int ver; char name[128]; size_t mem; CUdevice dev; CUcontext ctx;
    CK(cuInit(0));
    CK(cuDriverGetVersion(&ver));
    CK(cuDeviceGet(&dev, 0));
    CK(cuDeviceGetName(name, sizeof name, dev));
    CK(cuDeviceTotalMem_v2(&mem, dev));
    printf("device: %s, %zu MiB, CUDA driver API %d.%d\n", name, mem >> 20, ver / 1000, ver % 1000 / 10);
    CK(cuDevicePrimaryCtxRetain(&ctx, dev));
    CK(cuCtxSetCurrent(ctx));

    // Vector add on the GPU, checked element by element on the CPU.
    unsigned n = 1 << 22;
    size_t bytes = (size_t)n * 4;
    float *a = malloc(bytes), *b = malloc(bytes), *c = malloc(bytes);
    for (unsigned i = 0; i < n; i++) { a[i] = (float)i; b[i] = 2.0f * i; }
    CUdeviceptr da, db, dc; CUmodule mod; CUfunction fn;
    CK(cuMemAlloc_v2(&da, bytes)); CK(cuMemAlloc_v2(&db, bytes)); CK(cuMemAlloc_v2(&dc, bytes));
    CK(cuMemcpyHtoD_v2(da, a, bytes)); CK(cuMemcpyHtoD_v2(db, b, bytes));
    CK(cuModuleLoadData(&mod, ptx));
    CK(cuModuleGetFunction(&fn, mod, "vadd"));
    void *args[] = { &da, &db, &dc, &n };
    CK(cuLaunchKernel(fn, (n + 255) / 256, 1, 1, 256, 1, 1, 0, NULL, args, NULL));
    CK(cuCtxSynchronize());
    CK(cuMemcpyDtoH_v2(c, dc, bytes));
    unsigned bad = 0;
    for (unsigned i = 0; i < n; i++) if (c[i] != 3.0f * i) bad++;
    printf("vadd: %u elements, %u wrong -> %s\n", n, bad, bad ? "FAIL" : "PASS");
    if (bad) return 1;

    // Pinned copy bandwidth, 256 MiB x 8 each way.
    size_t big = 256u << 20; void *h; CUdeviceptr d;
    CK(cuMemAllocHost_v2(&h, big)); CK(cuMemAlloc_v2(&d, big));
    CK(cuMemcpyHtoD_v2(d, h, big));  // warm-up
    double t = now();
    for (int i = 0; i < 8; i++) CK(cuMemcpyHtoD_v2(d, h, big));
    double htod = 8.0 * big / (now() - t) / 1e9;
    t = now();
    for (int i = 0; i < 8; i++) CK(cuMemcpyDtoH_v2(h, d, big));
    double dtoh = 8.0 * big / (now() - t) / 1e9;
    printf("bandwidth: HtoD %.2f GB/s, DtoH %.2f GB/s\n", htod, dtoh);
    printf("CUDA_SMOKE_PASS\n");
    return 0;
}
