#pragma once
//
// Time-stamp counter access and calibration.
//
// Every latency number this project publishes is derived from here, so the
// rules are strict: we refuse to measure on a CPU whose TSC is not invariant,
// we calibrate against CLOCK_MONOTONIC rather than trusting the nominal
// frequency, and we measure the cost of the measurement itself so it can be
// subtracted and reported.
//
#include <cstdint>
#include <ctime>
#include <string>

#if defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace lob::tsc {

// rdtscp serializes against earlier instructions and returns the core id in
// `aux`, which also lets us detect a migration between two reads. rdtsc alone
// can float across surrounding instructions; on a path this short that error
// is a meaningful fraction of the measurement.
[[gnu::always_inline]] inline std::uint64_t now() noexcept {
#if defined(__x86_64__)
  unsigned aux;
  return __builtin_ia32_rdtscp(&aux);
#else
#error "TSC timing requires x86-64; port this before benchmarking elsewhere."
#endif
}

// Same read, but reports which core produced it. A sample whose start and end
// come from different cores is discarded rather than trusted, even on an
// invariant-TSC machine, because we cannot prove the two are synchronized.
[[gnu::always_inline]] inline std::uint64_t now_on(unsigned& core) noexcept {
#if defined(__x86_64__)
  return __builtin_ia32_rdtscp(&core);
#endif
}

// Ordered read for delimiting a region: prevents later instructions from
// being hoisted above the timestamp.
[[gnu::always_inline]] inline std::uint64_t now_ordered() noexcept {
  const std::uint64_t t = now();
  _mm_lfence();
  return t;
}

struct Capabilities {
  // Advertised in /proc/cpuinfo. Under a hypervisor these are frequently
  // absent even on hardware that has the feature, because CPUID is
  // synthesized by the host.
  bool constant_tsc = false;  // TSC does not vary with P-state
  bool nonstop_tsc  = false;  // TSC does not halt in C-states
  bool rdtscp       = false;

  // Read from CPUID directly rather than via the kernel's flag list.
  // Leaf 0x80000007 EDX bit 8 is the architectural statement of invariance.
  bool invariant_tsc_cpuid = false;
  bool hypervisor_present  = false;  // leaf 0x1 ECX bit 31

  std::string cpu_model;
  std::string clocksource;  // what the kernel itself chose to trust

  // Whether rdtscp can be used at all. Note this is NOT a claim that the
  // counter is stable -- under WSL2 the kernel marks the TSC unstable and
  // switches to hyperv_clocksource_tsc_page, and no flag will ever tell us
  // whether raw deltas are trustworthy. That question is settled empirically
  // by measure_stability() below, not by inspection.
  bool can_read_tsc() const noexcept { return rdtscp; }

  // True when the platform attests to invariance by any route.
  bool attests_invariance() const noexcept {
    return (constant_tsc && nonstop_tsc) || invariant_tsc_cpuid;
  }
};

// Parsed from /proc/cpuinfo, CPUID, and /sys.
Capabilities probe_capabilities();

// Empirical verification that TSC ticks advance at a fixed rate relative to
// CLOCK_MONOTONIC.
//
// This exists because the platform will not tell us. The method: split a
// measurement interval into windows, compute ticks-per-nanosecond
// independently in each, and look at how far the windows disagree. A TSC that
// is rescaled by the hypervisor, halted in a C-state, or varying with
// frequency shows up as window-to-window divergence; a genuinely invariant
// one agrees to within measurement noise.
//
// Reported in parts per million so the number can be compared directly
// against the latencies being measured: at 1 GHz-ish tick rates, 100 ppm of
// drift over a 100 microsecond sample is 0.01 microseconds -- irrelevant --
// whereas 5% drift would swamp everything.
struct StabilityReport {
  double min_ticks_per_ns = 0.0;
  double max_ticks_per_ns = 0.0;
  double mean_ticks_per_ns = 0.0;
  double max_deviation_ppm = 0.0;  // worst window's deviation from the mean
  int windows = 0;

  // 1000 ppm (0.1%) is far tighter than any latency conclusion this project
  // draws, and far looser than the noise floor of the measurement itself.
  bool stable(double tolerance_ppm = 1000.0) const noexcept {
    return windows > 0 && max_deviation_ppm <= tolerance_ppm;
  }
};

StabilityReport measure_stability(int total_ms = 500, int windows = 10);

class Clock {
 public:
  // Calibrates TSC ticks against CLOCK_MONOTONIC over `calibration_ms`. Longer
  // is tighter; 200ms holds the residual well under the p50 we are resolving.
  static Clock calibrate(int calibration_ms = 200);

  double ticks_per_ns() const noexcept { return ticks_per_ns_; }

  double to_ns(std::uint64_t ticks) const noexcept {
    return static_cast<double>(ticks) / ticks_per_ns_;
  }
  std::uint64_t to_ticks(double ns) const noexcept {
    return static_cast<std::uint64_t>(ns * ticks_per_ns_);
  }

  // Median cost of a back-to-back now() pair, in ticks. Subtracted from raw
  // deltas and reported alongside results so a reader can judge whether the
  // measurement floor is close to the quantity being measured.
  std::uint64_t timer_overhead_ticks() const noexcept { return overhead_ticks_; }

 private:
  double ticks_per_ns_ = 0.0;
  std::uint64_t overhead_ticks_ = 0;
};

// SO_TIMESTAMPNS reports against CLOCK_REALTIME, not CLOCK_MONOTONIC. Mixing
// the two silently produces a "wire to book" latency that is really the offset
// between two unrelated epochs, so kernel timestamps must be differenced
// against this and nothing else.
inline std::uint64_t realtime_ns() noexcept {
  timespec ts{};
  ::clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

// Monotonic clock, used for pacing and calibration. Never affected by NTP
// steps, unlike realtime_ns().
inline std::uint64_t monotonic_ns() noexcept {
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

}  // namespace lob::tsc
