#pragma once
//
// Fixed-size log-linear latency histogram (HdrHistogram layout).
//
// The hot path must never allocate, never lock, and never grow a sample
// vector -- storing raw samples is what turns a latency benchmark into a
// throughput benchmark of memcpy. record() is a leading-zero count, two
// shifts and an increment into a ~30KB table that stays resident in L2.
//
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

namespace lob {

// Sub-bucket resolution. 6 bits => 64 buckets per power of two => at most
// ~1.6% relative error on any recorded value, which is well below the
// run-to-run variance we can achieve on a thermally throttled laptop. Raising
// it costs cache footprint for precision the measurement floor cannot support.
inline constexpr int kHistPrecisionBits = 6;

class Histogram {
 public:
  static constexpr int kP = kHistPrecisionBits;
  static constexpr std::uint64_t kSubBucketCount = 1ull << kP;
  static constexpr std::size_t kBucketCount = ((63 - kP + 1) << kP) + kSubBucketCount;

  Histogram() : counts_(kBucketCount, 0) {}

  // O(1), allocation-free, no branches on the common path beyond the small
  // linear region test. Safe to call from a pinned hot thread.
  [[gnu::always_inline]] inline void record(std::uint64_t value) noexcept {
    counts_[index_of(value)]++;
    ++total_;
    if (value < min_) min_ = value;
    if (value > max_) max_ = value;
  }

  void record_n(std::uint64_t value, std::uint64_t n) noexcept {
    counts_[index_of(value)] += n;
    total_ += n;
    if (value < min_) min_ = value;
    if (value > max_) max_ = value;
  }

  // Combining per-thread histograms off the hot path avoids any shared
  // counter, and therefore any false sharing, during measurement.
  void merge(const Histogram& other) {
    for (std::size_t i = 0; i < kBucketCount; ++i) counts_[i] += other.counts_[i];
    total_ += other.total_;
    min_ = std::min(min_, other.min_);
    max_ = std::max(max_, other.max_);
  }

  void reset() noexcept {
    std::fill(counts_.begin(), counts_.end(), 0);
    total_ = 0;
    min_ = UINT64_MAX;
    max_ = 0;
  }

  std::uint64_t count() const noexcept { return total_; }
  // min/max are tracked exactly rather than read back from a bucket, because
  // the tail is exactly where bucket quantization is least welcome.
  std::uint64_t min() const noexcept { return total_ ? min_ : 0; }
  std::uint64_t max() const noexcept { return max_; }

  // Value at the given quantile (0.0 - 1.0), rounded up to the bucket's upper
  // bound so the result is never optimistic.
  std::uint64_t quantile(double q) const noexcept;

  double mean() const noexcept;

  // Percentile table plus the full bucket contents, for docs/results/.
  void write_summary(std::FILE* out, const char* label, double ticks_per_ns) const;
  void write_csv(std::FILE* out, double ticks_per_ns) const;

  static std::size_t index_of(std::uint64_t v) noexcept {
    if (v < kSubBucketCount) return static_cast<std::size_t>(v);
    const int k = 63 - std::countl_zero(v);      // floor(log2 v), always >= kP
    const int shift = k - kP;
    return (static_cast<std::size_t>(shift + 1) << kP) +
           static_cast<std::size_t>((v >> shift) & (kSubBucketCount - 1));
  }

  // Inclusive lower bound of the values that land in `i`.
  static std::uint64_t value_at(std::size_t i) noexcept {
    if (i < kSubBucketCount) return i;
    const std::uint64_t shift = (i >> kP) - 1;
    const std::uint64_t sub = i & (kSubBucketCount - 1);
    return (kSubBucketCount | sub) << shift;
  }

  static std::uint64_t bucket_width(std::size_t i) noexcept {
    return i < kSubBucketCount ? 1ull : (1ull << ((i >> kP) - 1));
  }

 private:
  std::vector<std::uint64_t> counts_;
  std::uint64_t total_ = 0;
  std::uint64_t min_ = UINT64_MAX;
  std::uint64_t max_ = 0;
};

// The percentiles actually reported. Anything coarser than p99.9 hides the
// behaviour this project exists to measure; the mean is deliberately absent
// from the headline and shown only for contrast.
inline constexpr double kReportedQuantiles[] = {
    0.50, 0.90, 0.99, 0.999, 0.9999, 1.0};

}  // namespace lob
