# NVIDIA on gbOS86: how the proprietary driver was made to work (report, 2026-12-04)

Machine: ASUS TUF Gaming F15 FX507ZC4 (i5-12500H, RTX 3050 Laptop GPU 4 GB, 1920x1080 144 Hz panel, MUX in dGPU mode).
Driver: NVIDIA open kernel modules + proprietary userspace 620.73.04.
Result: Android (gbOS86) boots to the desktop and renders on the RTX 3050. Apps, Wi-Fi, brightness, Play Store, video, Chrome and a clean
shutdown work, and it is installed on the NVMe next to CachyOS. Roblox (Blox Fruits) runs at 60 fps with the panel in its 60 Hz mode.

Details for every step are in `HANDOFF.md` (dated lines 2026-12-03 and 2026-12-04) and in the files named below.

---

## 1. The problem

NVIDIA ships its OpenGL/Vulkan userspace driver only for glibc Linux. Android apps and SurfaceFlinger link against bionic and load a
vendor Vulkan HAL, so NVIDIA's `libnvidia-*.so` cannot be loaded into an Android process. nouveau/NVK was not an option for full
performance. The approach is the same idea macOS ports use: run the vendor driver somewhere it works, and forward the API to it.

## 2. Architecture

```
Android app (Roblox, Chrome, ...)            SurfaceFlinger (RenderEngine SkiaGL)
        |  GLES                                       |  GLES
      ANGLE (GLES on Vulkan)                        ANGLE
        |  Vulkan                                     |  Vulkan
   vulkan.venus.so  (Mesa Venus, built with the NDK, patched to speak vtest)
        |  Venus command stream over the unix socket /dev/socket/vtest (+ dma-bufs via SCM_RIGHTS)
   virgl_test_server --venus --multi-clients  ->  virgl_render_server workers
        |  inside the "island": a Debian glibc root (island.img, loop-mounted at /dev/nvisland, entered with nvrun.sh)
   NVIDIA Vulkan userspace driver (glibc)  ->  nvidia.ko / nvidia-drm.ko (same kernel as Android)

Display: drm_hwcomposer on nvidia-drm (KMS), gralloc = minigbm patched for nvidia-drm (LINEAR dumb buffers).
```

Pieces:

| Piece | What it does | Files |
|---|---|---|
| Kernel modules + GSP firmware | `insmod` of nvidia, nvidia-modeset, nvidia-drm (modeset) at boot; nvidia-drm gives `/dev/dri` for KMS | `usb/nvidia.sh` (`gbos_nvidia_load`), `gbos/nvidia/` |
| Island | Debian glibc image with NVIDIA's userspace, `nvidia-smi`, virglrenderer, test tools; mounted on loop63 at `/dev/nvisland` | `usb/nvidia.sh`, `nvrun.sh` |
| vtest server | `virgl_test_server --venus --multi-clients` started as the `gbos_vtest` service, socket `/dev/socket/vtest` | `usb/nvidia.sh` (`gbos_nvidia_rc`) |
| Server patches | vtest protocol 5: import a dma-buf sent with SCM_RIGHTS as a HOST3D blob resource | `tools/venus-android/patch_virglrenderer.py` |
| Android Venus HAL | Mesa (pinned b888682c) built with NDK r30 as `vulkan.venus.so` | `tools/venus-android/build.sh`, `patch_mesa.py` |
| Island Venus + tests | Linux Venus in `/opt/venus`, `dmabuf_import_test`, the layer below, `lrt2`, `synctest` | `tools/venus-android/build_island_parts.sh` |
| NVIDIA workaround layer | Implicit Vulkan layer `VK_LAYER_GBOS_nv_linear_rt` in the island | `tools/venus-android/nv_linear_rt_layer.c/.json` |
| Boot integration | props, services, SurfaceFlinger settings, Venus as the Vulkan HAL | `usb/hook.sh` |

## 3. What broke and how it was fixed (in order)

| # | Symptom on hardware | Cause | Fix |
|---|---|---|---|
| 1 | Venus could not find a renderer | No virtio-gpu on bare metal; Android apps cannot set `VN_DEBUG=vtest` | `patch_mesa.py` 1: vtest is the fallback transport, default socket `/dev/socket/vtest` |
| 2 | Swapchain/AHardwareBuffer images could not be shared | Stock vtest has no dma-buf import | Protocol 5: `patch_mesa.py` 2 (client) + `patch_virglrenderer.py` (server) |
| 3 | Crash in Venus reporting | NULL pointer in `emit_report` | `patch_mesa.py` 3: NULL guard |
| 4 | LINEAR buffers not usable as render targets | Features not advertised for LINEAR | `patch_mesa.py` 4 |
| 5 | Black screen with a cursor / flicker, `EGL_BAD_PARAMETER` (boots 18-20) | NVIDIA refuses `INPUT_ATTACHMENT` on LINEAR images; ANGLE asks for it on every AHB, so every `eglCreateImageKHR` failed | `patch_mesa.py` 5: strip `INPUT_ATTACHMENT` for LINEAR AHB/ANB images |
| 6 | SurfaceFlinger SIGSEGV | `export_syncobj` was NULL in the vtest renderer | `patch_mesa.py` 6: wait for the sync, return -1 (= already signalled) |
| 7 | `Xid 69` (ErrorCode 0x9c), GPU fault | NVIDIA cannot render a pitch-linear colour target together with depth/stencil (0x80 with linear + tiled colour) | `nv_linear_rt` layer: tiled shadow images for LINEAR attachments in mixed passes, copy in on LOAD and out on STORE |
| 8 | First UI (boot-22), then after 74 s `Xid 51 BAD_TSG` x715 + `Xid 154 PF FLR`: GPU dead until reset | Two realtime global-priority queues (same as Bazzite issue #6089) | The layer forces queue global priority to MEDIUM in `vkCreateDevice` |
| 9 | Play Store video restarted the whole UI | YV12 1280x720 import: Vulkan allocation size larger than the dma-buf | `patch_mesa.py` 7: clamp the import size to the dma-buf size |
| 10 | Chrome needed external sync | No external semaphore/fence fd over vtest | `patch_mesa.py` 8: `has_external_sync = true` (export via 6.) |
| 11 | Test harness hung | Linux `vn_wsi_sync_wait(-1)` polled forever | `patch_mesa.py` 9: return on fd < 0 (Linux only) |
| 12 | Roblox: "videoMemory = 67108864" (64 MB), low settings forced | Heap size read as 0 | `patch_mesa.py` 10: `VK_EXT_memory_budget` |
| 13 | GPU stayed at idle clocks (P8/P5, 210-570 MHz) during Roblox | Light, bursty load never raised the clocks | `NVIDIA_CLOCKS=max` (default): `nvidia-smi -pm 1`, `-lgc` 70-100 % of max, `-lmc` max at boot |
| 14 | Uncached host-visible memory: 665 MB/s writes over vtest | Venus used the uncached type | `patch_mesa.py` 11: hide it when a cached coherent type shares the heap (no fps gain) |

## 4. Installing to the NVMe

- `usb/install.sh` copies `nvidia.sh`, `shizuku.sh` and the `nvidia/` directory; the installed `gbos.cfg` gets `DATA_TMPFS=0`, so `/data` is on disk instead of RAM.
- The FreeVoid partition was deleted, and Dual-Boot install used the free space: `GBOSSYS` (nvme0n1p3) and `GBOS_DATA` (nvme0n1p6), plus UEFI and GRUB entries.
- The stick showed no installer menu because its FAT was labelled `GBOSSYS`. Stage 0 shows the menu only when it finds `LABEL=GBOS`, so the stick was relabelled (`GBOS`, `STICK_META`, `STICK_DATA`).
- Shizuku starts at every boot as the shell user (service `gbos_shizuku`, `usb/shizuku.sh`), the same way `adb shell` would start it.

## 5. Frame rate and the 48 fps cap

- **Panel:** the panel runs at 144 Hz, and its 60 Hz mode sits in a different drm_hwcomposer mode group.
- **Why 48:** Roblox asks Android for 60 fps. Android cannot switch groups without being told to, so it keeps 144 Hz and renders at a divisor of it: 144/3 = 48. The log shows `frameRateOverrides=[{uid=<com.roblox.client> frameRateHz=48}]`. While Roblox runs, the whole display renders at 48.
- **Didn't work:**
  - "Match content frame rate" set to always: Roblox's vote only allows seamless switches.
  - `peak_refresh_rate=60`: Android 15+ turns it into a render-rate cap, so the panel stayed at 144 Hz and everything rendered at 48 (boot-7).
  - `ro.surface_flinger.enable_frame_rate_override=false` on its own: uneven pacing.
- **Works:** `DISPLAY_HZ=60` in `gbos.cfg`. `optimize.sh` sets the user-preferred display mode (`cmd display set-user-preferred-display-mode 1920 1080 60.003536`). The panel then really runs at 60 Hz, and Roblox gets 60 fps.
- **Experimental:** `FRAME_RATE_OVERRIDE=0` in `gbos.cfg` sets `enable_frame_rate_override=false`, for use together with an app FPS unlock.
- **Roblox's own 60 cap:** Roblox enforces an FFlag allowlist (since 2025-09-29), so `DFIntTaskSchedulerTargetFps` in `ClientAppSettings.json` is very likely ignored on Android. The FPS menu shows up under Sober, which runs the same Android build but reports itself as a Linux PC.

Current NVMe `gbos.cfg` state at the time of writing: `FRAME_RATE_OVERRIDE=0`, no `DISPLAY_HZ` (panel at 144 Hz). For a steady 60 in Roblox, put back `DISPLAY_HZ=60` and remove `FRAME_RATE_OVERRIDE=0`.

## 6. Where performance stands and what limits it

- **Measured:**
  - With clocks locked, the GPU is only 4-15 % busy.
  - No CPU thread is saturated: Roblox's busiest thread was at 34 %, `virgl_render_server` at 16 %.
  - Pipeline costs: Venus overhead about 2.3 ms per frame, sync export wait about 1.4 ms.
- **Cause:** the pipeline is limited by latency, not by compute. There are two reasons:
  1. **Every sync_file export blocks until the GPU finishes** (`patch_mesa.py` 6), so the CPU and GPU take turns instead of overlapping.
  2. **drm_hwcomposer cannot scan out the buffers** (`could not create drm fb -22`). Every layer is composited again by SurfaceFlinger on the GPU (CLIENT composition).
- **Planned fix (not started, plan in `HANDOFF.md` 2026-12-04):**
  - The render server exports a real sync_file for each Venus fence. `vkr_queue.c` already creates its fences exportable.
  - The proxy registers that fd with `virgl_fence_set_fd`.
  - Mesa requests `VCMD_SUBMIT_CMD2_FLAG_OUT_FENCE_FD` and hands that fd out instead of waiting.
  - Benchmark it first on the CachyOS host with `build/lrt/frameloop.c` (`SYNC=export` vs `SYNC=pipelined`).

## 7. Tools and diagnostics

- Logs: `gbos/logs/boot-N/` on the stick or GBOSSYS. Main files: `kmsg.log`, `logcat-boot.txt*`, `display.txt`, `perf.txt`.
- `PERF_DIAG=1`: `usb/nvidia/perfdiag.sh` logs top threads, nvidia-smi, HWC layers, CPU clocks and wait channels every 20 s.
- `VENUS_DEBUG=1`: Venus and virglrenderer debug logging.
- Host test programs in `build/lrt/`:
  - `lrt2.c`: LINEAR render modes, plus `PRIO=1` for the realtime-queue Xid.
  - `synctest.c`: SYNC_FD export/import.
  - `frameloop.c`: per-frame overhead.
  - `memspeed.c`: host-visible bandwidth.
- `gbos.cfg` options used here: `NVIDIA=auto`, `NVIDIA_CLOCKS=max|off|<min,max>`, `VENUS_DEBUG`, `PERF_DIAG`, `DATA_TMPFS`, `DISPLAY_HZ`, `FRAME_RATE_OVERRIDE`.
