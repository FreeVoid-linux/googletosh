#!/bin/sh
# NVIDIA self-test, run inside the island (nvrun.sh ... nvtest). Each step has a time limit so a hang cannot stall the boot.
echo "== nvidia-smi"; timeout 60 nvidia-smi; echo "nvidia-smi rc=$?"
echo "== cuda_smoke"; timeout 60 cuda_smoke; echo "cuda_smoke rc=$?"
echo "== vulkaninfo --summary"; timeout 60 vulkaninfo --summary 2>&1 | sed -n '/^Devices:/,$p'; echo "vulkaninfo rc=$?"
echo "== /proc/driver/nvidia/version"; cat /proc/driver/nvidia/version
