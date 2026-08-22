#!/usr/bin/env bash
# Configure and build everything. Usage: scripts/build.sh [Release|Debug|asan]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="${1:-Release}"

PY="${ROOT}/.venv/bin/python"
[[ -x "$PY" ]] || PY="$(command -v python3)"

case "$MODE" in
  asan)
    BUILD="${ROOT}/build-asan"
    ARGS=(-DCMAKE_BUILD_TYPE=RelWithDebInfo -DLOB_ASAN=ON -DLOB_BUILD_BENCH=OFF
          -DLOB_BUILD_PYTHON=OFF -DLOB_NATIVE_ARCH=OFF)
    ;;
  *)
    BUILD="${ROOT}/build"
    ARGS=(-DCMAKE_BUILD_TYPE="${MODE}")
    ;;
esac

echo "==> configuring ${MODE} in ${BUILD}"
cmake -S "$ROOT" -B "$BUILD" "${ARGS[@]}" -DPython3_EXECUTABLE="$PY"
echo "==> building"
cmake --build "$BUILD" -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu)"
echo "==> done: ${BUILD}"
