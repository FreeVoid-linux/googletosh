#!/system/bin/sh
# gbOS86 performance sampler (usb/nvidia.sh, PERF_DIAG=1 in gbos.cfg), started at boot_completed by gbos_nvidia.rc:
#   perfdiag.sh LOGDIR    every 20 s: the busiest processes and threads (top), NVIDIA load/clocks/power (nvidia-smi in the island),
#                         and SurfaceFlinger's per-layer composition (CLIENT = GPU composition by SurfaceFlinger, DEVICE = a display plane)
# appended to LOGDIR/perf.txt. For finding what limits a game's framerate: one core at 100% in the game, in surfaceflinger or in
# virgl_render_server (the GPU server) means that process is the bottleneck; low GPU-Util with a low framerate means it is not the GPU.
OUT=$1/perf.txt
BB=/postinstall/busybox
G=/postinstall/gbos
# wchan_hist PID: what each thread of PID waits on, 50 samples ~20 ms apart: "count thread wait-channel" (0 = running). Many samples of
# one thread in a kernel wait (futex = locks/condvars, unix stream / poll = the vtest socket, hrtimer_nanosleep = Venus' polling
# sleeps, dma_fence / sync_file = GPU fences) name what holds the frame back. Shell builtins only: no process per thread.
wchan_hist() {
  [ -d /proc/$1 ] || return 0
  _i=0
  while [ $_i -lt 50 ]; do
    for _t in /proc/$1/task/*; do
      _c=; _w=
      read -r _c < $_t/comm 2>/dev/null
      read -r _w < $_t/wchan 2>/dev/null
      echo "$_c ${_w:-?}"
    done
    _i=$((_i + 1))
    sleep 0.02
  done | sort | uniq -c | sort -rn | head -n 25
}
sleep 30
_n=0
while true; do
  _n=$((_n + 1))
  {
    echo "==== $(date '+%H:%M:%S') uptime $(cut -d' ' -f1 /proc/uptime)"
    # two frames 1 s apart (the first has no CPU deltas), sorted by the 3rd column (%CPU; custom -o columns lose the default sort)
    top -b -n 2 -d 1 -m 14 -s 3 -o PID,TID,%CPU,S,NAME,CMDLINE -H 2>/dev/null | $BB awk '/^Threads/{f++} f==2' | head -n 20
    BB=$BB $BB sh $G/nvidia/nvrun.sh $G/nvidia/island.img /dev/nvisland nvidia-smi \
      --query-gpu=pstate,utilization.gpu,utilization.memory,clocks.gr,clocks.mem,power.draw,temperature.gpu,clocks_throttle_reasons.active \
      --format=csv 2>&1 | tail -n 2
    dumpsys SurfaceFlinger 2>/dev/null | $BB sed -n '/HWC layers/,/^$/p' | head -n 25
    echo "-- cpu MHz: $(for c in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do echo -n "$(($(cat $c/scaling_cur_freq) / 1000)) "; done)" \
      "governor $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor) epp $(cat /sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference 2>/dev/null)" \
      "e-core governor $(cat /sys/devices/system/cpu/cpu11/cpufreq/scaling_governor 2>/dev/null)"
    _g=$(pidof com.roblox.client)
    [ -n "$_g" ] && echo "-- waits of com.roblox.client ($_g):" && wchan_hist $_g
    echo "-- waits of surfaceflinger:"; wchan_hist $(pidof surfaceflinger)
    # once, 3 s of KMS + driver debug: the kernel log says why drm_hwcomposer's framebuffers fail (-22) and every layer is GPU-composited
    if [ $_n = 4 ]; then
      echo 0x06 > /sys/module/drm/parameters/debug; sleep 3; echo 0 > /sys/module/drm/parameters/debug
      echo "-- drm debug window done (kmsg.log)"
    fi
  } >> "$OUT" 2>&1
  sleep 20
done
