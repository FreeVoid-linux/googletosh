#!/bin/sh
# Boot a gbOS86 image in QEMU/KVM on the real CPU with the real RTX 3050 passed through (VFIO), then print the NVIDIA logs.
#   sudo sh vm_test.sh IMAGE [SECONDS]      default 420 s, then the VM is stopped
# Needs: the GPU (01:00.0 + 01:00.1) not used by the host (boot the "VFIO" GRUB entry, which keeps nvidia from loading).
# Works on a sparse copy of IMAGE, so the image you flash stays untouched.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
IMG=$1 SECS=${2:-420}
GPU=0000:01:00.0 AUD=0000:01:00.1
W=$HERE/run; mkdir -p "$W"

for d in $GPU $AUD; do
  drv=$(basename "$(readlink -f /sys/bus/pci/devices/$d/driver 2>/dev/null)" 2>/dev/null || true)
  case "$drv" in
    vfio-pci) ;;
    ""|driver) modprobe vfio-pci; echo vfio-pci > /sys/bus/pci/devices/$d/driver_override; echo $d > /sys/bus/pci/drivers_probe ;;
    *) echo "$d is used by the host driver '$drv': boot the VFIO GRUB entry first" >&2; exit 1 ;;
  esac
done
echo "GPU on vfio-pci: $(basename "$(readlink -f /sys/bus/pci/devices/$GPU/driver)")"

cp --sparse=always "$IMG" "$W/disk.img"
cp /usr/share/edk2/x64/OVMF_VARS.4m.fd "$W/vars.fd"
rm -f "$W/serial.log"
timeout "$SECS" qemu-system-x86_64 -name gbos-nvidia-test -machine q35,accel=kvm -cpu host -smp 8 -m 6G \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/edk2/x64/OVMF_CODE.4m.fd \
  -drive if=pflash,format=raw,file="$W/vars.fd" \
  -device qemu-xhci,id=xhci -drive id=stick,if=none,format=raw,file="$W/disk.img" -device usb-storage,bus=xhci.0,drive=stick,removable=on \
  -device pcie-root-port,id=rp1,chassis=1,slot=1 \
  -device vfio-pci,host=$GPU,bus=rp1,addr=00.0,multifunction=on,romfile="$HERE/vbios.rom",x-pci-sub-vendor-id=0x1043,x-pci-sub-device-id=0x1673 \
  -device vfio-pci,host=$AUD,bus=rp1,addr=00.1 \
  -vga std -display gtk -serial file:"$W/serial.log" || true
echo "VM stopped after ${SECS}s (or shut down)"

# Read the logs from the copy's GBOSSYS partition.
L=$(losetup -rfP --show "$W/disk.img"); M=$W/mnt; mkdir -p "$M"
mount -o ro "${L}p2" "$M"
B=$(ls -d "$M"/gbos/logs/boot-* | sort -t- -k2 -n | tail -1)
echo "== $(basename "$B")"
grep -a 'nvidia\|NVRM\|cfi\|CFI' "$B/kmsg.log" | cut -d';' -f2- | head -40
for f in nvidia.txt nvidia-android.txt; do echo "===== $f"; cat "$B/$f" 2>/dev/null || echo "(none)"; done
umount "$M"; losetup -d "$L"
