# Measurement baseline: can this machine be timed?

Recorded on the development machine before any latency claim was made.

```
CPU                  : Intel(R) Core(TM) i7-9750HF CPU @ 2.60GHz
clocksource (kernel) : hyperv_clocksource_tsc_page
hypervisor present   : yes
constant_tsc flag    : no
nonstop_tsc flag     : no
rdtscp               : yes
CPUID invariant TSC  : no

Measuring TSC stability against CLOCK_MONOTONIC...
  windows            : 10
  ticks/ns min..max  : 2.759518 .. 2.759523
  mean               : 2.759521 (2.7595 GHz)
  worst deviation    : 0.9 ppm
  verdict            : STABLE - deltas are trustworthy

calibrated           : 2.759521 ticks/ns
timer overhead       : 22 ticks (8.0 ns)

=== measurement floor (empty interval) ===
samples : 200000
quantile             ns        ticks
p50                 8.0           22
p90                 8.7           24
p99                 8.7           24
p99.9               9.4           26
p99.99              9.4           26
max             27868.6        76904
min                 7.2           20
mean                8.5
```

## What this says

**The platform's self-report is useless here, and measuring was the right
call.** Every flag that conventionally gates a latency harness — `constant_tsc`,
`nonstop_tsc`, CPUID leaf `0x80000007` EDX[8] — reads negative, and the kernel
itself printed `Marking TSC unstable due to running on Hyper-V`. An
implementation that trusted those flags would have refused to run. One that
ignored them would have been guessing.

Direct measurement settles it: across ten independent windows the tick rate
varied by **0.9 parts per million**. The counter is, in practice, invariant.

**Calibration is not optional.** The measured rate is 2.7595 GHz, but the
kernel reports the processor as 2592.028 MHz and the part is nominally 2.6 GHz.
The guest TSC is scaled by the hypervisor. Deriving nanoseconds from the
nominal frequency instead of the measured one would have introduced a **6.5%
systematic error into every latency in this project** — an error that would
have been invisible, self-consistent, and wrong.

**The measurement floor is ~8 ns with a p99.9 of 9.4 ns.** Anything reported
above roughly 100 ns is signal. Order book updates are expected in the hundreds
of nanoseconds, leaving about two orders of magnitude of headroom.

**The max is 27.9 microseconds — three thousand times the p99.9.** Nothing
happened between those two timestamps except a scheduler preemption or an
interrupt. This single number is the entire argument for reporting percentiles
rather than averages or maxima, and it sets expectations honestly: the tail of
every subsequent measurement on this machine will contain events like this,
caused by the operating system rather than by the code under test. Thread
pinning reduces their frequency. Nothing available in a WSL2 guest eliminates
them, and the writeup will not pretend otherwise.
