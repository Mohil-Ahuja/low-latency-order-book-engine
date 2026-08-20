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
  bool constant_tsc = false;  // TSC does not vary with P-state
  bool nonstop_tsc  = false;  // TSC does not halt in C-states
  bool rdtscp       = false;
  std::string cpu_model;

  // The only combination under which published percentiles are meaningful.
  bool usable() const noexcept { return constant_tsc && nonstop_tsc && rdtscp; }
};

// Parsed from /proc/cpuinfo flags.
Capabilities probe_capabilities();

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

// Wall clock, for correlating with kernel SO_TIMESTAMPNS values.
inline std::uint64_t monotonic_ns() noexcept {
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

}  // namespace lob::tsc
