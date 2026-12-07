#!/bin/sh
# Build NVIDIA's kernel modules against the gbOS86 kernel that kernel/build_kernel.sh left in the gbos-ksrc
# volume (/build/out), with the same clang, signed with that build's module key. Output: usb/nvidia/{nvidia,nvidia-modeset,
# nvidia-uvm,nvidia-drm}.ko and the GSP firmware in usb/firmware/nvidia/<version>/.
#   sh kernel/build_nvidia.sh DRIVER_DIR      DRIVER_DIR = NVIDIA-Linux-x86_64-<version>.run extracted with --extract-only, or
#                                             a github.com/NVIDIA/open-gpu-kernel-modules checkout of the same version
# From a checkout, the RM core (src/nvidia, src/nvidia-modeset) is compiled here with this kernel's clang instead of linking the
# .run's GCC-built nv-kernel.o_binary: with that binary GSP rejects every channel (GspRmAlloc hClass 0xc56f status 0x1f,
# boots 2026-12-02), while distributions that build it from source with clang (CachyOS) work. Firmware comes only from a .run.
# NVKERNEL=kernel-open (default) is NVIDIA's open kernel module, the one that links here: this kernel exports kernel_read,
# kernel_write and clear_page_* (inlined by x86 headers) GPL-only, so the closed variant (NVKERNEL=kernel) fails in modpost.
# The userspace (libcuda, Vulkan, nvidia-smi) and the GSP firmware the open module loads are NVIDIA's proprietary code either way.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
DRV=$(cd "$1" && pwd)
VOL=${GBOS_KERNEL_VOLUME:-gbos-ksrc}
NVKERNEL=${NVKERNEL:-kernel-open}
C=${CLANG_DIR:-/build/inputs/clang-r584948b}
if [ -f "$DRV/src/nvidia/Makefile" ]; then
  SRC=1 NVKERNEL=kernel-open V=$(sed -n 's/^ *NVIDIA_VERSION *= *//p' "$DRV/version.mk")
else
  SRC=0 V=$(sed -n 's/^.*NVIDIA-Linux-x86_64-\([0-9.]*\).*$/\1/p' "$DRV/.manifest" | head -1)
  [ -n "$V" ] || V=$(ls "$DRV"/libcuda.so.* | sed -n 's/.*libcuda\.so\.\([0-9][0-9.]*\)$/\1/p' | head -1)
fi
[ -f "$DRV/$NVKERNEL/Kbuild" ] || { echo "no $NVKERNEL in $DRV" >&2; exit 1; }
mkdir -p "$ROOT/usb/nvidia" "$ROOT/usb/firmware/nvidia/$V"
docker run --rm -i --platform linux/amd64 -v "$VOL":/build -v "$DRV":/drv:ro -v "$ROOT":/host gbos-kbuild bash -s <<EOF
set -e
export PATH=$C/bin:\$PATH LD_LIBRARY_PATH=$C/lib:\$LD_LIBRARY_PATH
[ -f /build/out/Module.symvers ] || { echo "no /build/out/Module.symvers: run kernel/build_kernel.sh first" >&2; exit 1; }
rm -rf /build/nvidia /build/nvsrc
if [ $SRC = 1 ]; then cp -a /drv /build/nvsrc && ln -s /build/nvsrc/kernel-open /build/nvidia; else cp -a /drv/$NVKERNEL /build/nvidia; fi
# Android's kernel exports filp_open and close_fd only in a GKI namespace; nvidia and nvidia-modeset use them, so they import it.
for f in nvidia/nv.c nvidia-modeset/nvidia-modeset-linux.c; do
  echo 'MODULE_IMPORT_NS("ANDROID_GKI_VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");' >> /build/nvidia/\$f
done
TOOLS="LLVM=$C/bin/ CC=$C/bin/clang-22 CXX=$C/bin/clang++ LD=$C/bin/ld.lld AR=$C/bin/llvm-ar OBJCOPY=$C/bin/llvm-objcopy NM=$C/bin/llvm-nm"
# The RM cores need the 16 bytes before every function to be a kCFI preamble or padding: when this kernel seals a function's ENDBR it also poisons
# the kCFI preamble it expects at function-16 (poison_cfi: a 0xb8 there gets its next 4 bytes zeroed). Without padding that is
# the end of the previous function; the .run's GCC-built nv-kernel.o_binary lost code in 414+ places that way, and GSP then
# rejected every channel (boots 2026-12-02). EXTRA_CFLAGS goes only to these two makes: kbuild would apply it to the glue too.
# Same kCFI flags as the kernel (Makefile CC_FLAGS_CFI for CFI_ICALL_NORMALIZE_INTEGERS + FINEIBT_BHI) and its 11 bytes of
# padding: the 5-byte kCFI preamble + 11 = the 16 bytes the kernel expects. With type hashes the RM cores can be called through
# function pointers from kCFI code: nvidia-modeset -> rm_kernel_rmapi_op panicked without them (CFI failure, boot 2026-12-02).
RM_CFLAGS="-fsanitize=kcfi -fsanitize-cfi-icall-experimental-normalize-integers -fsanitize-kcfi-arity -fsanitize-ignorelist=/host/kernel/nvidia-kcfi-nocheck.txt -fpatchable-function-entry=11,11 -falign-functions=16"
if [ $SRC = 1 ]; then
  # No Colorspace/HDR_OUTPUT_METADATA on the internal panel (eDP): Android's drm_hwcomposer sets them (BT.2020 + HDR infoframe)
  # and nvidia-drm then rejects every atomic commit on the laptop panel with EINVAL (boot 2026-12-02). External DP/HDMI keep them.
  f=/build/nvsrc/kernel-open/nvidia-drm/nvidia-drm-connector.c
  sed -i 's/^    } else if (nv_connector->type == NVKMS_CONNECTOR_TYPE_DP) {$/    } else if (nv_connector->type == NVKMS_CONNECTOR_TYPE_DP \&\& nv_connector->base.connector_type != DRM_MODE_CONNECTOR_eDP) {/' \$f
  grep -q 'NVKMS_CONNECTOR_TYPE_DP && nv_connector->base.connector_type != DRM_MODE_CONNECTOR_eDP) {' \$f || { echo "eDP colorspace patch did not apply" >&2; exit 1; }
  for d in src/nvidia src/nvidia-modeset; do
    make -C /build/nvsrc/\$d TARGET_ARCH=x86_64 \$TOOLS EXTRA_CFLAGS="\$RM_CFLAGS" -j\$(nproc)
  done
fi
# From a checkout the top-level make links the RM cores built above into kernel-open.
make -C \$( [ $SRC = 1 ] && echo /build/nvsrc || echo /build/nvidia ) SYSSRC=/build/src SYSOUT=/build/out ARCH=x86_64 TARGET_ARCH=x86_64 \
  \$TOOLS IGNORE_CC_MISMATCH=1 -j\$(nproc) modules
rel=\$(cat /build/out/include/config/kernel.release)
for m in nvidia nvidia-modeset nvidia-uvm nvidia-drm; do
  $C/bin/llvm-strip --strip-debug /build/nvidia/\$m.ko
  /build/out/scripts/sign-file sha1 /build/out/certs/signing_key.pem /build/out/certs/signing_key.x509 /build/nvidia/\$m.ko
  vm=\$(modinfo -F vermagic /build/nvidia/\$m.ko)
  case "\$vm" in "\$rel "*) ;; *) echo "\$m.ko vermagic '\$vm' is not for \$rel" >&2; exit 1 ;; esac
  cp /build/nvidia/\$m.ko /host/usb/nvidia/
done
[ $SRC = 1 ] || cp /drv/firmware/*.bin /host/usb/firmware/nvidia/$V/
chown -R $(id -u):$(id -g) /host/usb/nvidia /host/usb/firmware/nvidia
echo "NVIDIA $V modules for \$rel: \$(ls /host/usb/nvidia/*.ko | wc -l) built and signed"
EOF
ls -l "$ROOT/usb/nvidia" "$ROOT/usb/firmware/nvidia/$V"
