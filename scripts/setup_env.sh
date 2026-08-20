#!/usr/bin/env bash
# Installs the toolchain this project needs. Run once, inside WSL2 Ubuntu.
set -euo pipefail

echo "==> Toolchain and build system"
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
    build-essential g++-13 clang-18 cmake ninja-build pkg-config git curl ca-certificates

echo "==> Benchmarking and profiling"
# linux-tools under WSL2 is a special case: the generic package targets the
# distro kernel, but WSL2 runs a Microsoft kernel, so `perf` usually has to be
# built from the WSL2 kernel source. Install what we can and report honestly.
sudo apt-get install -y --no-install-recommends linux-tools-common || true
if ! command -v perf >/dev/null 2>&1; then
    echo "    NOTE: perf is not available from apt under WSL2's Microsoft kernel."
    echo "    Build it from https://github.com/microsoft/WSL2-Linux-Kernel (tools/perf)"
    echo "    before running the cache-miss experiments."
fi

echo "==> Receive-backend dependencies (experiment 5)"
sudo apt-get install -y --no-install-recommends \
    liburing-dev libbpf-dev libxdp-dev libelf-dev zlib1g-dev || true

echo "==> Test framework"
sudo apt-get install -y --no-install-recommends libgtest-dev

echo "==> Environment report"
echo "--- compiler ---"; g++ --version | head -1
echo "--- cmake ---";    cmake --version | head -1
echo "--- cpu flags relevant to timing ---"
for f in constant_tsc nonstop_tsc rdtscp tsc_reliable; do
    if grep -qw "$f" /proc/cpuinfo; then echo "  $f: present"; else echo "  $f: MISSING"; fi
done
echo "--- cores ---"; nproc
echo "--- huge pages (experiment 9) ---"
grep -E 'HugePages_Total|Hugepagesize' /proc/meminfo || true
echo
echo "If constant_tsc or nonstop_tsc is MISSING, the latency numbers this"
echo "project publishes are not trustworthy and the harness will refuse to run."
