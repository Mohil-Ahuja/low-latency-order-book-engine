#include "lob/tsc.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cpuid.h>
#include <array>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace lob::tsc {
namespace {

// A flag is present only as a whole word in the space-separated flags line;
// substring matching would report "tsc" as "nonstop_tsc" and quietly bless a
// machine we cannot trust.
bool has_flag(const std::string& flags_line, const std::string& flag) {
  std::istringstream is(flags_line);
  std::string tok;
  while (is >> tok) {
    if (tok == flag) return true;
  }
  return false;
}

}  // namespace

Capabilities probe_capabilities() {
  Capabilities caps;
  std::ifstream f("/proc/cpuinfo");
  if (!f) return caps;

  std::string line;
  std::string flags;
  while (std::getline(f, line)) {
    const auto colon = line.find(':');
    if (colon == std::string::npos) continue;
    std::string key = line.substr(0, colon);
    std::string val = line.substr(colon + 1);
    // Trim trailing whitespace from the key and leading from the value.
    while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());

    if (key == "flags" && flags.empty()) flags = val;
    if (key == "model name" && caps.cpu_model.empty()) caps.cpu_model = val;
    // One core's flags are enough; they are uniform across a package.
    if (!flags.empty() && !caps.cpu_model.empty()) break;
  }

  caps.constant_tsc = has_flag(flags, "constant_tsc");
  caps.nonstop_tsc = has_flag(flags, "nonstop_tsc");
  caps.rdtscp = has_flag(flags, "rdtscp");

  // Ask the hardware directly. Under Hyper-V the kernel's flag list omits
  // constant_tsc/nonstop_tsc because CPUID is synthesized, but leaf
  // 0x80000007 may still carry the architectural invariance bit -- and if it
  // does, that is a stronger statement than the absent flags are a denial.
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (__get_cpuid(0x80000007u, &a, &b, &c, &d)) {
    caps.invariant_tsc_cpuid = (d & (1u << 8)) != 0;
  }
  if (__get_cpuid(0x1u, &a, &b, &c, &d)) {
    caps.hypervisor_present = (c & (1u << 31)) != 0;
  }

  std::ifstream cs("/sys/devices/system/clocksource/clocksource0/current_clocksource");
  if (cs) {
    std::getline(cs, caps.clocksource);
    while (!caps.clocksource.empty() && std::isspace(static_cast<unsigned char>(caps.clocksource.back())))
      caps.clocksource.pop_back();
  }

  return caps;
}

StabilityReport measure_stability(int total_ms, int windows) {
  StabilityReport rep;
  if (windows < 2 || total_ms <= 0) return rep;

  const int window_ms = total_ms / windows;
  if (window_ms <= 0) return rep;

  std::vector<double> ratios;
  ratios.reserve(static_cast<std::size_t>(windows));

  for (int w = 0; w < windows; ++w) {
    const std::uint64_t wall0 = monotonic_ns();
    const std::uint64_t tsc0 = now_ordered();
    const std::uint64_t target =
        wall0 + static_cast<std::uint64_t>(window_ms) * 1'000'000ull;
    while (monotonic_ns() < target) {
    }
    const std::uint64_t tsc1 = now_ordered();
    const std::uint64_t wall1 = monotonic_ns();

    const double ns = static_cast<double>(wall1 - wall0);
    if (ns <= 0.0) continue;
    ratios.push_back(static_cast<double>(tsc1 - tsc0) / ns);
  }

  if (ratios.empty()) return rep;

  double sum = 0.0;
  for (const double r : ratios) sum += r;
  rep.mean_ticks_per_ns = sum / static_cast<double>(ratios.size());
  rep.min_ticks_per_ns = *std::min_element(ratios.begin(), ratios.end());
  rep.max_ticks_per_ns = *std::max_element(ratios.begin(), ratios.end());
  rep.windows = static_cast<int>(ratios.size());

  for (const double r : ratios) {
    const double ppm =
        std::fabs(r - rep.mean_ticks_per_ns) / rep.mean_ticks_per_ns * 1e6;
    rep.max_deviation_ppm = std::max(rep.max_deviation_ppm, ppm);
  }
  return rep;
}

Clock Clock::calibrate(int calibration_ms) {
  Clock c;

  // Interleave the two clock reads tightly at both ends so the unknown offset
  // between "read the TSC" and "read CLOCK_MONOTONIC" largely cancels.
  const std::uint64_t wall0 = monotonic_ns();
  const std::uint64_t tsc0 = now_ordered();

  const std::uint64_t target = wall0 + static_cast<std::uint64_t>(calibration_ms) * 1'000'000ull;
  // Busy-wait rather than sleep: a sleep returns via the scheduler, adding a
  // wakeup delay of unknown size to the interval we are trying to measure.
  while (monotonic_ns() < target) {
  }

  const std::uint64_t tsc1 = now_ordered();
  const std::uint64_t wall1 = monotonic_ns();

  const double elapsed_ns = static_cast<double>(wall1 - wall0);
  const double elapsed_ticks = static_cast<double>(tsc1 - tsc0);
  c.ticks_per_ns_ = elapsed_ticks / elapsed_ns;

  // Timer self-cost: the median of many back-to-back reads. The median, not
  // the mean, because an interrupt landing between two reads produces an
  // outlier that would otherwise inflate the figure we subtract from every
  // sample.
  constexpr int kSamples = 4096;
  std::vector<std::uint64_t> deltas;
  deltas.reserve(kSamples);
  for (int i = 0; i < kSamples; ++i) {
    const std::uint64_t a = now();
    const std::uint64_t b = now();
    deltas.push_back(b - a);
  }
  std::nth_element(deltas.begin(), deltas.begin() + kSamples / 2, deltas.end());
  c.overhead_ticks_ = deltas[kSamples / 2];

  return c;
}

}  // namespace lob::tsc
