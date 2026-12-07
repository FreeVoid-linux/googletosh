#!/bin/sh
# gbOS86 NVIDIA: run a command inside the glibc island (Debian trixie + NVIDIA 620.73.04 userspace).
#   nvrun.sh ISLAND_IMG MOUNTPOINT CMD [ARGS...]   mount (once) and run, e.g.  nvrun.sh .../island.img /dev/nvisland nvidia-smi
#   nvrun.sh --umount MOUNTPOINT                    unmount the bind mounts (the island image itself stays mounted)
# BB = the busybox to use (stage0: /bin/busybox; Android: /postinstall/busybox).
# usb/nvidia.sh mounts the image at /dev/nvisland in stage0: Android's /dev has no /dev/loopN for busybox's mount -o loop, and
# inherits stage0's /dev with its mounts. Here only the bind mounts are added when missing.
BB=${BB:-busybox}
if [ "$1" = --umount ]; then
  for d in tmp sys proc dev; do $BB umount "$2/$d" 2>/dev/null; done
  exit 0
fi
IMG=$1 MNT=$2
shift 2
if ! $BB grep -q " $MNT " /proc/mounts; then
  $BB mkdir -p "$MNT"
  $BB mount -o loop,ro -t ext4 "$IMG" "$MNT" || { echo "nvrun: cannot mount $IMG"; exit 1; }
fi
if ! $BB grep -q " $MNT/dev " /proc/mounts; then
  for d in dev proc sys; do $BB mount --bind /$d "$MNT/$d" || { echo "nvrun: cannot bind /$d"; exit 1; }; done
  $BB mount -t tmpfs tmpfs "$MNT/tmp"
fi
# HOME on tmpfs: the read-only island has nowhere else for CUDA's JIT cache.
exec $BB chroot "$MNT" /usr/bin/env -i PATH=/usr/local/bin:/usr/bin:/bin HOME=/tmp "$@"
