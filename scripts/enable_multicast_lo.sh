#!/usr/bin/env bash
# The loopback interface does not carry the MULTICAST flag by default, so a
# multicast socket bound to 127.0.0.1 joins a group that never receives
# anything -- silently, with no error from any syscall. This turns it on.
#
# Needs root. Does not persist across a WSL restart, so it is invoked by
# run_experiments.sh rather than being a one-time setup step.
set -euo pipefail

if ip link show lo | head -1 | grep -q MULTICAST; then
    echo "lo already has MULTICAST"
else
    echo "enabling MULTICAST on lo"
    ip link set lo multicast on
fi

# Without a route for 239/8 the kernel picks the default route (eth0 under
# WSL2) and the datagram leaves on the wrong interface.
if ip route show | grep -q '^239.0.0.0/8'; then
    echo "239/8 route already present"
else
    echo "adding 239/8 route via lo"
    ip route add 239.0.0.0/8 dev lo || true
fi

ip link show lo | head -1
ip route show | grep 239 || true
