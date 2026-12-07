# gbOS86: NVIDIA driver 620.73.04 (open kernel modules + proprietary userspace and GSP firmware, see kernel/build_nvidia.sh). Sourced by hook.sh in stage0 (log, $G, $L, $N, $FWP set).
#
#   gbos_nvidia_load     load nvidia, nvidia-uvm, nvidia-modeset and nvidia-drm (modeset=1 fbdev=1) from gbos/nvidia/, create
#                        /dev/nvidia* (Android inherits stage0's /dev) and run the self-test (logs/boot-N/nvidia.txt). Runs before
#                        hook.sh's gbos_drm_setup, so the panel's connector on nvidia-drm makes it Android's display (/dev/dri/card0).
#   gbos_nvidia_rc RCDIR write RCDIR/gbos_nvidia.rc: the self-test again inside running Android at boot_completed
#                        (logs/boot-N/nvidia-android.txt).
#
# NVIDIA userspace is glibc-only, so it lives in gbos/nvidia/island.img (Debian trixie + the 620.73.04 libraries, nvidia-smi,
# vulkaninfo, cuda_smoke); gbos/nvidia/nvrun.sh mounts it and runs a command in it with chroot.
# gbos.cfg: NVIDIA=auto|0 (auto = when a PCI display device of vendor 0x10de is present), NVIDIA_TEST=1|0,
# NVIDIA_DISPLAY=1|0 (0 = compute only: no nvidia-modeset/nvidia-drm).
gbos_nvidia_load() {
  _nv_ok=
  [ "${NVIDIA:-auto}" = 0 ] && { log "nvidia: off (NVIDIA=0)"; return 0; }
  _nv=$G/nvidia _nv_gpu=
  for _d in /sys/bus/pci/devices/*; do
    [ "$(cat $_d/vendor 2>/dev/null)" = 0x10de ] || continue
    case "$(cat $_d/class 2>/dev/null)" in 0x03*) _nv_gpu=${_d##*/} ;; esac
  done
  [ -n "$_nv_gpu" ] || { log "nvidia: no NVIDIA GPU"; return 0; }
  [ -f $_nv/nvidia.ko ] || { log "nvidia: GPU $_nv_gpu but $_nv/nvidia.ko is missing"; return 0; }

  # This kernel translates every device's DMA (INTEL_IOMMU_DEFAULT_ON); with that, GSP rejects the first channel (GspRmAlloc
  # hClass 0xc56f status 0x1f, "RmInitNvDevice: Cannot load state into the device", boot 2026-12-02). Desktop Linux without
  # intel_iommu=on gives internal devices an identity domain, and there the driver works: do the same for the GPU's IOMMU group.
  # The switch needs every device of the group unbound (the GPU's HDMI audio is), so they are unbound and probed again after it.
  _grp=$(readlink -f /sys/bus/pci/devices/$_nv_gpu/iommu_group)
  if [ -f "$_grp/type" ] && [ "$(cat $_grp/type)" != identity ]; then
    _bound=
    for _d in $_grp/devices/*; do
      [ -e $_d/driver ] && _bound="$_bound ${_d##*/}" && echo ${_d##*/} > $_d/driver/unbind
    done
    echo identity > $_grp/type 2>/dev/null
    log "nvidia: IOMMU group ${_grp##*/}: $(cat $_grp/type) (unbound for the switch:${_bound:- none})"
    for _d in $_bound; do [ $_d = $_nv_gpu ] || echo $_d > /sys/bus/pci/drivers_probe; done
  fi

  # nvidia probes the GPU in insmod and loads the GSP firmware then: hwdetect already pointed the loader at Android's view
  # (/postinstall/...), which does not exist yet, so point it at the stick as stage0 sees it until the self-test is done.
  _fwp=$(cat $FWP 2>/dev/null)
  echo -n $G/firmware > $FWP
  # nvidia.ko parameters from gbos.cfg NVIDIA_PARAMS (space-separated, NVreg_ prefix added). No rmmod after a failed init: it
  # loops in RM teardown and hangs the boot.
  _args=
  for _w in ${NVIDIA_PARAMS:-}; do _args="$_args NVreg_$_w"; done
  # shellcheck disable=SC2086
  if ! insmod $_nv/nvidia.ko $_args >> $L/nvidia.txt 2>&1 || ! insmod $_nv/nvidia-uvm.ko >> $L/nvidia.txt 2>&1; then
    log "nvidia: insmod FAILED with [${NVIDIA_PARAMS:-}]"; echo -n "$_fwp" > $FWP; return 0
  fi
  # The proprietary driver registers character devices without a device class, so nothing creates the nodes (nvidia-modprobe
  # does on desktop Linux). 0666 like desktop Linux: Android apps will need them too.
  _uvm=$(awk '$2 == "nvidia-uvm" {print $1}' /proc/devices)
  mknod -m 666 /dev/nvidiactl c 195 255
  mknod -m 666 /dev/nvidia0 c 195 0
  [ -n "$_uvm" ] && mknod -m 666 /dev/nvidia-uvm c $_uvm 0 && mknod -m 666 /dev/nvidia-uvm-tools c $_uvm 1
  # Display: the RM cores are built with kCFI type hashes (kernel/build_nvidia.sh), so nvidia-modeset can call into them.
  if [ "${NVIDIA_DISPLAY:-1}" = 1 ] && [ -e /sys/bus/pci/devices/$_nv_gpu/driver ]; then
    if insmod $_nv/nvidia-modeset.ko >> $L/nvidia.txt 2>&1; then
      mknod -m 666 /dev/nvidia-modeset c 195 254
      insmod $_nv/nvidia-drm.ko modeset=1 fbdev=1 >> $L/nvidia.txt 2>&1 || log "nvidia: insmod nvidia-drm FAILED"
    else
      log "nvidia: insmod nvidia-modeset FAILED"
    fi
    log "nvidia: display: $(for c in /sys/class/drm/card*-*; do [ -f $c/status ] && echo "${c##*/}=$(cat $c/status)"; done | tr '\n' ' ')"
  fi
  log "nvidia: loaded with [${NVIDIA_PARAMS:-}], nodes $(ls /dev/nvidia* | tr '\n' ' ')"
  # The island (NVIDIA userspace) mounted here, where loop devices work: Android's /dev has no /dev/loopN for busybox's mount -o loop
  # and inherits this /dev with its mounts, so the vtest renderer and the self-tests find it at /dev/nvisland (boot-14 2026-12-03).
  if [ -f $_nv/island.img ]; then
    # loop63, not the first free one: stage0/hook.sh use fixed loop devices (0-5 and 7 super.img, 6 the fake boot disk, 8-12), and a
    # plain mount -o loop here took loop6 (boot-15: "can't open /sys/class/block/loop6p1/dev"). The node is created on open
    # (CONFIG_BLOCK_LEGACY_AUTOLOAD).
    mkdir -p /dev/nvisland
    [ -b /dev/loop63 ] || mknod /dev/loop63 b 7 63
    if losetup -r /dev/loop63 $_nv/island.img && mount -t ext4 -o ro /dev/loop63 /dev/nvisland; then
      log "nvidia: island mounted at /dev/nvisland (loop63)"
    else
      log "nvidia: island mount FAILED"
    fi
  fi
  # NVIDIA_CLOCKS (gbos.cfg): max (default) | off | MIN,MAX in MHz. Through Venus a game's GPU work comes in bursts with idle gaps (every
  # frame waits on the CPU and the vtest server), so NVIDIA's governor kept the RTX 3050 at its idle clocks during Roblox: P8/P5,
  # 210-570 MHz graphics, 405-810 MHz memory, 30-45% busy, throttle reason 0x1 "GPU idle" (perf.txt of boot-25 2026-12-03), and the
  # game below 30 fps. max locks the graphics clock to 70-100% of the GPU's maximum and asks for the maximum memory clock (laptops
  # may refuse that one; logged). Costs idle power: off for battery life.
  if [ "${NVIDIA_CLOCKS:-max}" != off ] && [ -f $_nv/island.img ]; then
    { echo "======== clocks: NVIDIA_CLOCKS=${NVIDIA_CLOCKS:-max}"
      BB=/bin/busybox timeout 60 sh $_nv/nvrun.sh $_nv/island.img /dev/nvisland sh -c '
        M=$(nvidia-smi --query-gpu=clocks.max.graphics --format=csv,noheader,nounits | head -n 1)
        MM=$(nvidia-smi --query-gpu=clocks.max.memory --format=csv,noheader,nounits | head -n 1)
        C='"${NVIDIA_CLOCKS:-max}"'
        [ "$C" = max ] && C="$((M * 7 / 10)),$M"
        nvidia-smi -pm 1
        nvidia-smi -lgc "$C"
        [ -n "$MM" ] && nvidia-smi -lmc "$MM,$MM"
        nvidia-smi --query-gpu=pstate,clocks.gr,clocks.mem,power.draw --format=csv,noheader'
      sh $_nv/nvrun.sh --umount /dev/nvisland; } >> $L/nvidia.txt 2>&1
    log "nvidia: clocks ${NVIDIA_CLOCKS:-max}: $(tail -n 1 $L/nvidia.txt)"
  fi
  if [ "${NVIDIA_TEST:-1}" = 1 ] && [ -f $_nv/island.img ]; then
    { echo "======== [${NVIDIA_PARAMS:-}] boot $N, $(date)"; BB=/bin/busybox timeout 150 sh $_nv/nvrun.sh $_nv/island.img /dev/nvisland nvtest
      echo "rc=$?"; sh $_nv/nvrun.sh --umount /dev/nvisland; echo "---- kernel messages"
      dmesg | grep -iE 'NVRM|GSP|nvidia|firmware' | cut -c1-300 | tail -150; } >> $L/nvidia.txt 2>&1
    log "nvidia: self-test $(grep -q CUDA_SMOKE_PASS $L/nvidia.txt && echo PASSED || echo FAILED), see logs/boot-$N/nvidia.txt"
  fi
  echo -n "$_fwp" > $FWP
  sync
}

gbos_nvidia_rc() {
  [ "${NVIDIA:-auto}" = 0 ] || [ ! -e /dev/nvidiactl ] && return 0
  # Android's Vulkan on NVIDIA: Venus (gbos/patched/vulkan.venus.so, bound by hook.sh) talks over /dev/socket/vtest to
  # virgl_test_server --venus in the island, which renders with NVIDIA's Vulkan driver. Started at post-fs-data, and init waits for
  # the socket, so it is there before SurfaceFlinger. umask 000: every app connects to the socket.
  # VIRGL_LOG_LEVEL through env: nvrun.sh starts the command with a clean environment. Output to logs/boot-N/vtest.log: the server
  # printf()s to a pipe, so stdio_to_kmsg showed nothing (block-buffered, boot-17).
  _vtest= _vlog=error _vdbg=
  # VENUS_DEBUG=1 (gbos.cfg): the server logs at debug level and the island's nv_linear_rt layer (tools/venus-android/nv_linear_rt_layer.c)
  # logs the images and passes it shadows (GBOS_LINEAR_RT_DEBUG)
  [ "${VENUS_DEBUG:-0}" = 1 ] && _vlog=debug && _vdbg=GBOS_LINEAR_RT_DEBUG=1
  [ -f $G/patched/vulkan.venus.so ] && _vtest="
service gbos_vtest /system/bin/sh -c \"umask 000; BB=/postinstall/busybox exec /postinstall/busybox sh /postinstall/gbos/nvidia/nvrun.sh /postinstall/gbos/nvidia/island.img /dev/nvisland env VIRGL_LOG_LEVEL=$_vlog $_vdbg virgl_test_server --venus --no-virgl --multi-clients --socket-path /dev/socket/vtest >> /postinstall/gbos/logs/boot-$N/vtest.log 2>&1\"
    user root
    group root
    seclabel u:r:shell:s0
    stdio_to_kmsg

on post-fs-data
    start gbos_vtest
    wait /dev/socket/vtest 20
"
  # PERF_DIAG=1 (gbos.cfg): every 20 s, per-process CPU (top), GPU load and clocks (nvidia-smi), and SurfaceFlinger's per-layer
  # composition into logs/boot-N/perf.txt (nvidia/perfdiag.sh). The script holds the loop: '$' in an .rc line is a property.
  _perf=
  [ "${PERF_DIAG:-0}" = 1 ] && [ -f $G/nvidia/perfdiag.sh ] && _perf="    start gbos_perfdiag
service gbos_perfdiag /system/bin/sh /postinstall/gbos/nvidia/perfdiag.sh /postinstall/gbos/logs/boot-$N
    user root
    group root
    seclabel u:r:shell:s0
    oneshot
    disabled"
  cat > $1/gbos_nvidia.rc <<RC
service gbos_nvidia_test /system/bin/sh -c "BB=/postinstall/busybox /postinstall/busybox sh /postinstall/gbos/nvidia/nvrun.sh /postinstall/gbos/nvidia/island.img /dev/nvisland nvtest > /postinstall/gbos/logs/boot-$N/nvidia-android.txt 2>&1"
    user root
    group root
    seclabel u:r:shell:s0
    oneshot
    disabled

on property:sys.boot_completed=1
    start gbos_nvidia_test
$_perf
$_vtest
RC
}
