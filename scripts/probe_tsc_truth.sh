#!/usr/bin/env bash
# WSL2 does not advertise constant_tsc/nonstop_tsc in /proc/cpuinfo even on
# hardware that has them, because the Hyper-V guest sees a synthesized CPUID
# view. Trusting the flag would make this project refuse to run on a CPU that
# is in fact perfectly timeable; ignoring the flag blindly would be worse.
# So: establish the truth from independent evidence.

echo "=== what clocksource does the kernel itself trust? ==="
cat /sys/devices/system/clocksource/clocksource0/current_clocksource 2>/dev/null
echo -n "available: "; cat /sys/devices/system/clocksource/clocksource0/available_clocksource 2>/dev/null

echo
echo "=== kernel's own verdict on the TSC ==="
dmesg 2>/dev/null | grep -i tsc | head -20 || echo "(dmesg unavailable)"

echo
echo "=== CPUID leaf 0x80000007 EDX bit 8 = Invariant TSC ==="
cat > /tmp/invtsc.c <<'CEOF'
#include <stdio.h>
#include <cpuid.h>
int main(void) {
    unsigned a, b, c, d;
    if (!__get_cpuid(0x80000007u, &a, &b, &c, &d)) {
        printf("leaf 0x80000007 not available\n");
        return 2;
    }
    printf("EDX = 0x%08x, invariant TSC bit(8) = %s\n", d, (d & (1u << 8)) ? "SET" : "clear");

    /* Leaf 0x15 gives the TSC/core-crystal ratio when the CPU reports it. */
    if (__get_cpuid(0x15u, &a, &b, &c, &d) && a && b) {
        printf("leaf 0x15: ratio %u/%u, crystal %u Hz\n", b, a, c);
    }
    return 0;
}
CEOF
if command -v gcc >/dev/null 2>&1; then
    gcc -O0 -o /tmp/invtsc /tmp/invtsc.c && /tmp/invtsc
else
    echo "(gcc not installed yet -- rerun after setup_env.sh)"
fi
