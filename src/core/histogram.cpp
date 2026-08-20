#include "lob/histogram.h"

namespace lob {

std::uint64_t Histogram::quantile(double q) const noexcept {
  if (total_ == 0) return 0;
  if (q <= 0.0) return min();
  if (q >= 1.0) return max_;

  // Round the target rank up: with a rank of 0.5 on two samples we want the
  // upper of the two, not an interpolation between buckets whose boundaries
  // are already approximate.
  const auto target = static_cast<std::uint64_t>(
      static_cast<double>(total_) * q + 0.5);

  std::uint64_t cumulative = 0;
  for (std::size_t i = 0; i < kBucketCount; ++i) {
    cumulative += counts_[i];
    if (cumulative >= target) {
      // Report the bucket's upper bound. Quantization should never make a
      // latency look better than it might have been.
      const std::uint64_t upper = value_at(i) + bucket_width(i) - 1;
      return std::min(upper, max_);
    }
  }
  return max_;
}

double Histogram::mean() const noexcept {
  if (total_ == 0) return 0.0;
  double sum = 0.0;
  for (std::size_t i = 0; i < kBucketCount; ++i) {
    if (counts_[i] == 0) continue;
    // Midpoint of the bucket is the least-biased single estimate available
    // once the individual samples are gone.
    const double midpoint =
        static_cast<double>(value_at(i)) + static_cast<double>(bucket_width(i) - 1) / 2.0;
    sum += midpoint * static_cast<double>(counts_[i]);
  }
  return sum / static_cast<double>(total_);
}

void Histogram::write_summary(std::FILE* out, const char* label,
                              double ticks_per_ns) const {
  std::fprintf(out, "\n=== %s ===\n", label);
  std::fprintf(out, "samples : %llu\n", static_cast<unsigned long long>(total_));
  if (total_ == 0) {
    std::fprintf(out, "(no samples)\n");
    return;
  }

  const auto ns = [&](std::uint64_t ticks) {
    return static_cast<double>(ticks) / ticks_per_ns;
  };

  std::fprintf(out, "%-10s %12s %12s\n", "quantile", "ns", "ticks");
  for (const double q : kReportedQuantiles) {
    const std::uint64_t v = quantile(q);
    char name[16];
    if (q >= 1.0) {
      std::snprintf(name, sizeof name, "max");
    } else {
      std::snprintf(name, sizeof name, "p%g", q * 100.0);
    }
    std::fprintf(out, "%-10s %12.1f %12llu\n", name, ns(v),
                 static_cast<unsigned long long>(v));
  }
  std::fprintf(out, "%-10s %12.1f %12llu\n", "min", ns(min()),
               static_cast<unsigned long long>(min()));
  // The mean is printed last and deliberately unemphasized: it is the number
  // that hides exactly the behaviour this project exists to expose.
  std::fprintf(out, "%-10s %12.1f\n", "mean", mean() / ticks_per_ns);
}

void Histogram::write_csv(std::FILE* out, double ticks_per_ns) const {
  std::fprintf(out, "bucket_lower_ticks,bucket_width_ticks,lower_ns,count\n");
  for (std::size_t i = 0; i < kBucketCount; ++i) {
    if (counts_[i] == 0) continue;  // the table is mostly empty; skip the zeros
    const std::uint64_t lower = value_at(i);
    std::fprintf(out, "%llu,%llu,%.3f,%llu\n",
                 static_cast<unsigned long long>(lower),
                 static_cast<unsigned long long>(bucket_width(i)),
                 static_cast<double>(lower) / ticks_per_ns,
                 static_cast<unsigned long long>(counts_[i]));
  }
}

}  // namespace lob
