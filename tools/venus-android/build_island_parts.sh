#!/bin/sh
# Build the glibc-island side of NVIDIA rendering for Android, in Debian trixie (the island's base), into build/venus-island/ (a root
# tree that ../nvidia/island/build_island.sh copies into island.img):
#   /usr/local/bin/virgl_test_server + libvirglrenderer   virglrenderer 1.3.0 with Venus and vtest dma-buf import (patch_virglrenderer.py);
#                                                         runs on NVIDIA's Vulkan driver and serves Android's Venus (vulkan.venus.so)
#   /opt/venus/                                           a Linux build of the same patched Venus, only for testing in the island
#   /usr/local/bin/dmabuf_import_test                     nvidia-drm dumb buffer -> dma-buf -> Vulkan import -> clear -> check
#   /usr/local/lib/libgbos_nv_linear_rt.so + /etc/vulkan/implicit_layer.d/gbos_nv_linear_rt.json
#                                                         implicit layer: LINEAR render targets through tiled shadows (nv_linear_rt_layer.c)
#   sh tools/venus-android/build_island_parts.sh VIRGLRENDERER_SRC
# Mesa comes from the docker volume gbos-swsr that tools/venus-android/build.sh fills (same commit as vulkan.venus.so).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
VSRC=$(cd "$1" && pwd)
OUT=$HERE/../../build/venus-island; mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
docker run --rm -v gbos-swsr:/w:ro -v "$VSRC":/vsrc:ro -v "$HERE":/t:ro -v "$HERE/../../build/lrt":/lrt:ro -v "$OUT":/out debian:trixie sh -ec "
  export DEBIAN_FRONTEND=noninteractive
  # cleared and handed back here (root): files from a failed run are root's
  trap 'chown -R $(id -u):$(id -g) /out' EXIT
  rm -rf /out/* /out/.[!.]* 2>/dev/null || true
  apt-get update -q >/dev/null
  apt-get install -y -q --no-install-recommends meson ninja-build pkg-config gcc g++ libc6-dev python3 python3-yaml python3-mako \
    python3-packaging python3-ply glslang-tools bison flex libepoxy-dev libdrm-dev libvulkan-dev libexpat1-dev zlib1g-dev libgbm-dev \
    >/dev/null 2>&1
  # virglrenderer with the vtest import command
  cp -a /vsrc /b-virgl && cd /b-virgl && python3 /t/patch_virglrenderer.py
  meson setup o -Dvenus=true -Dvideo=false -Dtests=false -Dbuildtype=release -Dprefix=/usr/local >/tmp/v-setup.log 2>&1 || { tail -20 /tmp/v-setup.log; exit 1; }
  ninja -C o >/tmp/v-build.log 2>&1 || { tail -30 /tmp/v-build.log; exit 1; }
  DESTDIR=/out ninja -C o install >/dev/null
  # Venus for Linux (test client)
  cp -a /w/mesa /b-mesa && cd /b-mesa && git checkout -q -- . 2>/dev/null || true; python3 /t/patch_mesa.py
  meson setup o -Dprefix=/opt/venus -Dbuildtype=release -Dvulkan-drivers=virtio -Dgallium-drivers= -Dplatforms= -Dllvm=disabled -Dopengl=false \
    -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dglvnd=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
    -Dlmsensors=disabled -Dbuild-tests=false -Dvulkan-layers= -Dvideo-codecs= -Dgallium-va=disabled -Dxlib-lease=disabled -Dzstd=disabled \
    -Dperfetto=false -Dmicrosoft-clc=disabled -Dintel-rt=disabled -Dteflon=false -Dgallium-rusticl=false -Dtools= >/tmp/m-setup.log 2>&1 || { tail -40 /tmp/m-setup.log; exit 1; }
  ninja -C o >/tmp/m-build.log 2>&1 || { tail -40 /tmp/m-build.log; exit 1; }
  DESTDIR=/out ninja -C o install >/dev/null
  # test program
  mkdir -p /out/usr/local/bin
  gcc -O2 -Wall -o /out/usr/local/bin/dmabuf_import_test /t/dmabuf_import_test.c -lvulkan
  # implicit layer: LINEAR attachments through tiled shadows (NVIDIA faults on LINEAR + depth/stencil, nv_linear_rt_layer.c)
  mkdir -p /out/usr/local/lib /out/etc/vulkan/implicit_layer.d
  gcc -O2 -Wall -fPIC -shared -fvisibility=hidden -o /out/usr/local/lib/libgbos_nv_linear_rt.so /t/nv_linear_rt_layer.c -lpthread
  cp /t/nv_linear_rt_layer.json /out/etc/vulkan/implicit_layer.d/gbos_nv_linear_rt.json
  # LINEAR render-target test (usb/nvidia.sh NVIDIA_LRT_TEST)
  gcc -O2 -Wall -Wno-missing-braces -I/lrt -o /out/usr/local/bin/lrt2 /lrt/lrt2.c -lvulkan
  gcc -O2 -Wall -o /out/usr/local/bin/synctest /lrt/synctest.c -lvulkan
  chown -R $(id -u):$(id -g) /out
"
find "$OUT" -type f \( -name 'virgl_test_server' -o -name 'libvirglrenderer.so*' -o -name 'libvulkan_virtio.so' -o -name '*virtio*json' -o -name dmabuf_import_test -o -name 'libgbos_nv_linear_rt.so' -o -name 'gbos_nv_linear_rt.json' -o -name lrt2 -o -name synctest \) | sed "s|$OUT||"
