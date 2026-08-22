#!/usr/bin/env bash
# Reproduce every performance number in the README.
#
# Runs the harness twice and reports both, because the first pass on a laptop
# warms caches and wakes the CPU out of a low-power state -- quoting only the
# best run is how benchmark numbers stop being reproducible.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build"
N="${1:-2000000}"

[[ -x "${BUILD}/lob_bench_throughput" ]] || "${ROOT}/scripts/build.sh" Release
mkdir -p "${ROOT}/results"

echo "############ machine ############"
if [[ "$(uname)" == "Darwin" ]]; then
  sysctl -n machdep.cpu.brand_string 2>/dev/null || true
  echo "cores: $(sysctl -n hw.ncpu)  ram: $(( $(sysctl -n hw.memsize) / 1024 / 1024 / 1024 ))GB"
  sw_vers | tr '\n' ' '; echo
else
  grep -m1 'model name' /proc/cpuinfo 2>/dev/null || true
  echo "cores: $(nproc)"
fi
"$(command -v c++ || command -v clang++)" --version | head -1
echo

echo "############ pass 1 (warm-up) ############"
"${BUILD}/lob_bench_throughput" -n "$N" -o "${ROOT}/results/throughput_pass1.json"
echo
echo "############ pass 2 (reported) ############"
"${BUILD}/lob_bench_throughput" -n "$N" -o "${ROOT}/results/throughput.json"

echo
echo "############ google benchmark micro-benchmarks ############"
if [[ -x "${BUILD}/lob_gbench" ]]; then
  "${BUILD}/lob_gbench" --benchmark_min_time=0.5s \
    --benchmark_out="${ROOT}/results/gbench.json" --benchmark_out_format=json
fi
echo
echo "wrote results/throughput.json and results/gbench.json"
