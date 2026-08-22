#!/usr/bin/env bash
# Full correctness pass: C++ unit + property tests, then the Python smoke tests.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build"

[[ -d "$BUILD" ]] || "${ROOT}/scripts/build.sh" Release

echo "==> C++ test suite"
( cd "$BUILD" && ctest --output-on-failure -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)" )

if [[ -f "${ROOT}/python/lobkit/_lobcore"*.so ]] 2>/dev/null || \
   compgen -G "${ROOT}/python/lobkit/_lobcore*.so" > /dev/null; then
  echo
  echo "==> Python test suite"
  PY="${ROOT}/.venv/bin/python"
  [[ -x "$PY" ]] || PY="$(command -v python3)"
  ( cd "$ROOT" && PYTHONPATH="${ROOT}/python" "$PY" -m pytest python/tests -q )
else
  echo "(python module not built; skipping Python tests)"
fi
