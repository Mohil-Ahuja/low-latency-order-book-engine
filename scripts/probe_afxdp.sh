#!/usr/bin/env bash
# Does AF_XDP actually work on this machine?
#
# The README previously claimed it was impractical under WSL2 without testing.
# This settles it by asking the kernel rather than reasoning about it.
echo "=== kernel + interfaces ==="
uname -r
for i in /sys/class/net/*/; do
    n=$(basename "$i")
    drv=$(basename "$(readlink -f "$i/device/driver" 2>/dev/null)" 2>/dev/null || echo virtual)
    echo "  $n  driver=$drv"
done

echo
echo "=== AF_XDP socket creation (does the address family exist at all?) ==="
cat > /tmp/afxdp_probe.c <<'CEOF'
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#ifndef AF_XDP
#define AF_XDP 44
#endif
int main(void) {
    int fd = socket(AF_XDP, SOCK_RAW, 0);
    if (fd < 0) {
        printf("  socket(AF_XDP) FAILED: %s\n", strerror(errno));
        return 1;
    }
    printf("  socket(AF_XDP) succeeded (fd=%d)\n", fd);
    close(fd);
    return 0;
}
CEOF
gcc -O0 -o /tmp/afxdp_probe /tmp/afxdp_probe.c 2>/dev/null && /tmp/afxdp_probe
AFXDP_SOCK=$?

echo
echo "=== XDP program attach capability ==="
if command -v ip >/dev/null && ip link set dev lo xdpgeneric off 2>/dev/null; then
    echo "  ip link supports xdpgeneric on lo"
else
    echo "  cannot toggle xdpgeneric on lo (may need a loaded program to test properly)"
fi

echo
echo "=== BPF syscall availability ==="
if [ -e /proc/sys/kernel/unprivileged_bpf_disabled ]; then
    echo "  unprivileged_bpf_disabled=$(cat /proc/sys/kernel/unprivileged_bpf_disabled)"
fi
ls /sys/fs/bpf >/dev/null 2>&1 && echo "  bpffs mounted at /sys/fs/bpf" || echo "  bpffs not mounted"

echo
echo "=== verdict ==="
if [ "$AFXDP_SOCK" -eq 0 ]; then
    echo "  AF_XDP sockets can be created. A real implementation is worth attempting;"
    echo "  the remaining questions are driver zero-copy support and XDP attach on the"
    echo "  interface actually carrying the multicast traffic."
else
    echo "  AF_XDP sockets cannot be created on this kernel/config. Documenting it as"
    echo "  unavailable is now a tested statement rather than an assumption."
fi
