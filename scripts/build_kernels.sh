#!/usr/bin/env bash
#
# build_kernels.sh — builds the ocl_<kernel> hosts (tests/ocl_<kernel>/main.cc,
# protocol in tests/common/fi_harness.h) and puts them, with their kernel
# (kernel_<kernel>.cl), next to ocl_test in build/tests/opencl/ocl_test, like
# build_sentinel.sh, so every campaign script runs them through BINARY_CMD:
#   BINARY_CMD='./ocl_conv3 -n32' ./scripts/run_campaign.sh random 94634 100
#
# Only host code and OpenCL kernels: rtlsim is not rebuilt, the ruler is untouched.
#
# Usage (repo root, inside the container):
#   ./scripts/build_kernels.sh [kernel ...]     (default: conv3 psum psort saxpy)
#
# Golden files (one per command line, in build/tests/opencl/ocl_test):
#   cd build/tests/opencl/ocl_test
#   FI_WRITE_GOLDEN=1 FAULT_TIMESTAMP=100000000000000 FAULT_BIT_INDEX=0 <env> ./ocl_conv3 -n32
# Env: POCL_PATH (default /root/tools/pocl), LLVM_PREFIX (default
#      /root/tools/llvm-vortex), CXX (default g++)

set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$(dirname "$SCRIPT_DIR")"

POCL_PATH="${POCL_PATH:-/root/tools/pocl}"
LLVM_PREFIX="${LLVM_PREFIX:-/root/tools/llvm-vortex}"
DST=build/tests/opencl/ocl_test
[ -d "$DST" ] || { echo "$DST missing: build ocl_test first" >&2; exit 1; }

INC="-I$POCL_PATH/include"
[ -f "$POCL_PATH/include/CL/opencl.h" ] || {
  h=$(find /root/tools /workspace/vortex -path '*/CL/opencl.h' 2>/dev/null | head -1)
  [ -n "$h" ] || { echo "CL/opencl.h not found" >&2; exit 1; }
  INC="-I$(dirname "$(dirname "$h")")"
}

KERNELS=("$@")
[ ${#KERNELS[@]} -gt 0 ] || KERNELS=(conv3 psum psort saxpy)

for k in "${KERNELS[@]}"; do
  SRC=tests/ocl_$k
  [ -f "$SRC/main.cc" ] || { echo "$SRC/main.cc missing" >&2; exit 1; }
  ${CXX:-g++} -std=c++17 -O2 -Wall -Wno-deprecated-declarations $INC -Itests/common "$SRC/main.cc" \
    -L"$POCL_PATH/lib" -Wl,-rpath-link,"$POCL_PATH/lib" -Wl,-rpath-link,"$LLVM_PREFIX/lib" \
    -lOpenCL -o "$DST/ocl_$k"
  # kernel_<k>.cl plus variants (kernel_<k>_*.cl, e.g. kernel_bfs_shadow.cl)
  for cl in "$SRC"/kernel_"$k".cl "$SRC"/kernel_"$k"_*.cl; do
    if [ -f "$cl" ]; then cp "$cl" "$DST/"; fi
  done
  echo "built $DST/ocl_$k (+ $(cd "$SRC" && ls kernel_"$k"*.cl | tr '\n' ' '))"
done
