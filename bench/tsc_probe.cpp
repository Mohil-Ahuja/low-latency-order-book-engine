//
// Reports whether this machine can produce trustworthy latency measurements,
// and what the measurement floor is.
//
// The interesting case is a virtualized one. Under WSL2 the kernel prints
// "Marking TSC unstable due to running on Hyper-V" and switches to
// hyperv_clocksource_tsc_page, and /proc/cpuinfo omits constant_tsc and
// nonstop_tsc -- not because the silicon lacks them, but because CPUID is
// synthesized by the host. A tool that trusted the flags would refuse to run
// on a perfectly timeable CPU; one that ignored them would publish numbers it
// could not defend. So this probe does neither: it measures.
//
#include <cstdio>
#include <cstdlib>

#include "lob/histogram.h"
#include "lob/tsc.h"

int main() {
  const auto caps = lob::tsc::probe_capabilities();

  std::printf("CPU                  : %s\n", caps.cpu_model.c_str());
  std::printf("clocksource (kernel) : %s\n", caps.clocksource.c_str());
  std::printf("hypervisor present   : %s\n", caps.hypervisor_present ? "yes" : "no");
  std::printf("constant_tsc flag    : %s\n", caps.constant_tsc ? "yes" : "no");
  std::printf("nonstop_tsc flag     : %s\n", caps.nonstop_tsc ? "yes" : "no");
  std::printf("rdtscp               : %s\n", caps.rdtscp ? "yes" : "NO");
  std::printf("CPUID invariant TSC  : %s\n", caps.invariant_tsc_cpuid ? "yes" : "no");

  if (!caps.can_read_tsc()) {
    std::fprintf(stderr, "\nrdtscp is unavailable; this harness cannot time anything.\n");
    return 1;
  }

  if (!caps.attests_invariance()) {
    std::printf(
        "\nNOTE: the platform does not attest to an invariant TSC.\n"
        "      %s\n"
        "      Stability will be established by measurement instead.\n",
        caps.hypervisor_present
            ? "This is expected under a hypervisor, which synthesizes CPUID."
            : "This is unexpected on bare metal and worth investigating.");
  }

  std::printf("\nMeasuring TSC stability against CLOCK_MONOTONIC...\n");
  const auto stab = lob::tsc::measure_stability(500, 10);
  std::printf("  windows            : %d\n", stab.windows);
  std::printf("  ticks/ns min..max  : %.6f .. %.6f\n", stab.min_ticks_per_ns,
              stab.max_ticks_per_ns);
  std::printf("  mean               : %.6f (%.4f GHz)\n", stab.mean_ticks_per_ns,
              stab.mean_ticks_per_ns);
  std::printf("  worst deviation    : %.1f ppm\n", stab.max_deviation_ppm);
  std::printf("  verdict            : %s\n",
              stab.stable() ? "STABLE - deltas are trustworthy"
                            : "UNSTABLE - do not publish percentiles from this machine");

  if (!stab.stable()) {
    std::fprintf(stderr,
                 "\nThe tick rate moved by more than 0.1%% between windows.\n"
                 "Latency percentiles measured here would partly reflect the\n"
                 "clock rather than the code under test.\n");
    return 1;
  }

  const auto clock = lob::tsc::Clock::calibrate(200);
  const double tpns = clock.ticks_per_ns();
  std::printf("\ncalibrated           : %.6f ticks/ns\n", tpns);
  std::printf("timer overhead       : %llu ticks (%.1f ns)\n",
              static_cast<unsigned long long>(clock.timer_overhead_ticks()),
              clock.to_ns(clock.timer_overhead_ticks()));

  // Characterize the measurement floor: back-to-back timestamp pairs with
  // nothing in between. Any latency reported later is only meaningful well
  // above the tail of this distribution.
  lob::Histogram floor;
  constexpr int kSamples = 200'000;
  for (int i = 0; i < kSamples; ++i) {
    const std::uint64_t a = lob::tsc::now();
    const std::uint64_t b = lob::tsc::now();
    floor.record(b - a);
  }
  floor.write_summary(stdout, "measurement floor (empty interval)", tpns);

  std::printf(
      "\nA measured p99.9 close to the floor's p99.9 is a measurement of the\n"
      "timer, not of the code. Interpret results accordingly.\n");
  return 0;
}
