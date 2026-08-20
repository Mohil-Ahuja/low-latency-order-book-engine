#!/usr/bin/env bash
# Reports whether this machine can support the measurements this project
# claims to make. Run once per machine, and re-read it before trusting results.
echo "=== TSC capability (decides whether latency numbers mean anything) ==="
for f in constant_tsc nonstop_tsc rdtscp tsc_reliable tsc_known_freq; do
    if grep -qw "$f" /proc/cpuinfo; then echo "  $f: PRESENT"; else echo "  $f: MISSING"; fi
done

echo
echo "=== CPU ==="
grep -m1 'model name' /proc/cpuinfo
echo "cores visible: $(nproc)"

echo
echo "=== huge pages (experiment 9) ==="
grep -E 'HugePages_Total|Hugepagesize' /proc/meminfo
echo -n "THP: "; cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo "n/a"

echo
echo "=== io_uring (experiment 5) ==="
if [ -e /proc/sys/kernel/io_uring_disabled ]; then
    echo "io_uring_disabled=$(cat /proc/sys/kernel/io_uring_disabled)"
else
    echo "io_uring_disabled knob absent (io_uring likely permitted)"
fi

echo
echo "=== network interfaces (AF_XDP prospects) ==="
ls /sys/class/net/
for i in /sys/class/net/*/; do
    n=$(basename "$i")
    echo "  $n: driver=$(basename "$(readlink -f "$i/device/driver" 2>/dev/null)" 2>/dev/null || echo virtual)"
done

echo
echo "=== scheduling ==="
echo "cmdline: $(cat /proc/cmdline)"
echo -n "SCHED_FIFO available to this user: "
if chrt -f 1 true 2>/dev/null; then echo "yes"; else echo "NO (needs CAP_SYS_NICE)"; fi

echo
echo "=== multicast loopback ==="
ip link show lo 2>/dev/null | head -2 || echo "ip not installed"
