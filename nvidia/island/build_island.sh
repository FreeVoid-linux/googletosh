#!/bin/sh
# Build island.img: Debian trixie (glibc) + NVIDIA 620.73.04 userspace (nvidia-smi, CUDA, Vulkan ICD) + cuda_smoke + nvtest,
# as an ext4 image that gbOS86 loop-mounts and chroots into (usb/nvidia/nvrun.sh).
#   sh build_island.sh DRIVER_DIR OUT_IMG [PARTS_DIR]     DRIVER_DIR = the extracted NVIDIA-Linux-x86_64-620.73.04.run
# PARTS_DIR (optional) = a root tree copied in as is: gbos86/src/tools/venus-android/build_island_parts.sh makes one with the
# patched virgl_test_server that renders Android's Vulkan (Venus over vtest) on NVIDIA.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
DRV=$(cd "$1" && pwd)
OUT=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
PARTS=${3:+$(cd "$3" && pwd)}; PARTS=${PARTS:-$HERE/no-parts}; mkdir -p "$PARTS"
V=620.73.04
docker rm -f nv-island >/dev/null 2>&1 || true
docker run --name nv-island -v "$DRV":/drv:ro -v "$HERE":/src:ro -v "$PARTS":/parts:ro debian:trixie sh -ec "
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -q >/dev/null
  apt-get install -y -q --no-install-recommends libvulkan1 vulkan-tools libx11-6 libxext6 libegl1 libepoxy0 libdrm2 libgbm1 gcc libc6-dev >/dev/null
  gcc -O2 -Wall -o /usr/local/bin/cuda_smoke /src/cuda_smoke.c -ldl
  apt-get purge -y -q gcc libc6-dev >/dev/null && apt-get autoremove -y -q --purge >/dev/null
  rm -rf /var/lib/apt/lists/* /var/cache/apt/* /usr/share/doc /usr/share/man /usr/share/locale
  L=/usr/lib/x86_64-linux-gnu
  for f in libcuda libnvidia-ml libnvidia-ptxjitcompiler libGLX_nvidia libnvidia-glcore libnvidia-glsi libnvidia-tls \
           libnvidia-gpucomp libnvidia-glvkspirv libEGL_nvidia libnvidia-eglcore; do
    install -m755 /drv/\$f.so.$V \$L/
  done
  ln -sf libcuda.so.$V \$L/libcuda.so.1 && ln -sf libcuda.so.1 \$L/libcuda.so
  ln -sf libnvidia-ml.so.$V \$L/libnvidia-ml.so.1
  ln -sf libnvidia-ptxjitcompiler.so.$V \$L/libnvidia-ptxjitcompiler.so.1
  ln -sf libGLX_nvidia.so.$V \$L/libGLX_nvidia.so.0
  ln -sf libEGL_nvidia.so.$V \$L/libEGL_nvidia.so.0
  install -Dm644 /drv/10_nvidia.json /usr/share/glvnd/egl_vendor.d/10_nvidia.json
  install -m755 /drv/nvidia-smi /usr/bin/nvidia-smi
  install -Dm644 /drv/nvidia_icd.json /usr/share/vulkan/icd.d/nvidia_icd.json
  install -m755 /src/nvtest.sh /usr/local/bin/nvtest
  cp -a /parts/. /
  echo /usr/local/lib64 > /etc/ld.so.conf.d/local-lib64.conf
  ldconfig
  if [ -x /usr/local/bin/virgl_test_server ] && ldd /usr/local/bin/virgl_test_server /usr/local/bin/dmabuf_import_test | grep 'not found'; then
    echo 'missing libraries for the venus parts (above)'; exit 1
  fi
  if ldd /usr/bin/nvidia-smi \$L/libGLX_nvidia.so.0 \$L/libcuda.so.1 /usr/local/bin/cuda_smoke /usr/bin/vulkaninfo | grep 'not found'; then
    echo 'missing libraries (above)'; exit 1
  fi
"
docker export nv-island > "$OUT.tar"
docker rm nv-island >/dev/null
# Size: the root plus 64 MB headroom, in a fresh container (root) so ownership and modes survive.
docker run --rm -v "$(dirname "$OUT")":/w debian:trixie sh -ec "
  apt-get update -q >/dev/null && apt-get install -y -q e2fsprogs >/dev/null
  mkdir /r && tar -xpf /w/$(basename "$OUT").tar -C /r && rm -f /r/.dockerenv
  MB=\$(( \$(du -sm /r | cut -f1) * 115 / 100 + 64 ))
  rm -f /w/$(basename "$OUT")
  mke2fs -q -t ext4 -L NV_ISLAND -d /r /w/$(basename "$OUT") \${MB}M
  e2fsck -fn /w/$(basename "$OUT") | tail -1
  chown $(id -u):$(id -g) /w/$(basename "$OUT")
"
rm -f "$OUT.tar"
ls -l "$OUT"
