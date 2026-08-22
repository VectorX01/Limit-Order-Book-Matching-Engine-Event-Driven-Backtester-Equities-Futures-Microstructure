#!/usr/bin/env bash
# Reproduce the strategy results, then render the figures.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build"
SEEDS="${1:-25}"
SECONDS_PER_RUN="${2:-300}"

[[ -x "${BUILD}/lob_backtest" ]] || "${ROOT}/scripts/build.sh" Release
mkdir -p "${ROOT}/results"

"${BUILD}/lob_backtest" --seeds "$SEEDS" --seconds "$SECONDS_PER_RUN" \
  --csv "${ROOT}/results/equity_curve.csv" | tee "${ROOT}/results/backtest.txt"

PY="${ROOT}/.venv/bin/python"
if [[ -x "$PY" ]] && compgen -G "${ROOT}/python/lobkit/_lobcore*.so" > /dev/null; then
  echo
  echo "==> adverse-selection sensitivity + figures"
  PYTHONPATH="${ROOT}/python" "$PY" "${ROOT}/scripts/make_figures.py"
fi
