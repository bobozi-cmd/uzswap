#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace uzswap::bench {

// Fixed-memory multi-range latency histogram (nanoseconds).
// Uses ~20 KB of RAM regardless of op count so latency recording itself never
// inflates RSS or triggers swap under tight cgroup memory limits.
class LatencyHistogram {
 public:
  // Band 0: [0, 10 us)        in 100 ns steps  -> 100 buckets
  // Band 1: [10 us, 1 ms)     in 1 us steps    -> 990 buckets
  // Band 2: [1 ms, 100 ms)    in 100 us steps  -> 990 buckets
  // Band 3: [100 ms, 10 s)    in 10 ms steps   -> 990 buckets
  // Overflow: >= 10 s                          -> 1 bucket
  static constexpr std::size_t kBand0Count = 100;
  static constexpr std::size_t kBand1Count = 990;
  static constexpr std::size_t kBand2Count = 990;
  static constexpr std::size_t kBand3Count = 990;
  static constexpr std::size_t kTotalBuckets =
      kBand0Count + kBand1Count + kBand2Count + kBand3Count + 1;

  void record_ns(uint64_t ns) noexcept {
    count_ += 1;
    sum_ns_ += ns;
    if (ns > max_ns_) max_ns_ = ns;
    buckets_[bucket_for(ns)] += 1;
  }

  void merge(const LatencyHistogram& other) noexcept {
    count_ += other.count_;
    sum_ns_ += other.sum_ns_;
    if (other.max_ns_ > max_ns_) max_ns_ = other.max_ns_;
    for (std::size_t i = 0; i < kTotalBuckets; ++i) {
      buckets_[i] += other.buckets_[i];
    }
  }

  uint64_t count() const noexcept { return count_; }
  double mean_us() const noexcept {
    return count_ == 0 ? 0.0 : (static_cast<double>(sum_ns_) / static_cast<double>(count_)) / 1000.0;
  }
  double max_us() const noexcept { return static_cast<double>(max_ns_) / 1000.0; }

  double percentile_us(double q) const noexcept {
    if (count_ == 0) return 0.0;
    const uint64_t target =
        std::max<uint64_t>(1, static_cast<uint64_t>(std::ceil(q * static_cast<double>(count_))));
    uint64_t acc = 0;
    for (std::size_t i = 0; i < kTotalBuckets; ++i) {
      acc += buckets_[i];
      if (acc >= target) {
        return static_cast<double>(upper_bound_ns(i)) / 1000.0;
      }
    }
    return max_us();
  }

 private:
  static std::size_t bucket_for(uint64_t ns) noexcept {
    if (ns < 10'000ULL) {
      return static_cast<std::size_t>(ns / 100ULL);
    }
    if (ns < 1'000'000ULL) {
      return kBand0Count + static_cast<std::size_t>((ns - 10'000ULL) / 1'000ULL);
    }
    if (ns < 100'000'000ULL) {
      return kBand0Count + kBand1Count +
             static_cast<std::size_t>((ns - 1'000'000ULL) / 100'000ULL);
    }
    if (ns < 10'000'000'000ULL) {
      return kBand0Count + kBand1Count + kBand2Count +
             static_cast<std::size_t>((ns - 100'000'000ULL) / 10'000'000ULL);
    }
    return kTotalBuckets - 1;
  }

  static uint64_t upper_bound_ns(std::size_t idx) noexcept {
    if (idx < kBand0Count) {
      return (idx + 1) * 100ULL;
    }
    idx -= kBand0Count;
    if (idx < kBand1Count) {
      return 10'000ULL + (idx + 1) * 1'000ULL;
    }
    idx -= kBand1Count;
    if (idx < kBand2Count) {
      return 1'000'000ULL + (idx + 1) * 100'000ULL;
    }
    idx -= kBand2Count;
    if (idx < kBand3Count) {
      return 100'000'000ULL + (idx + 1) * 10'000'000ULL;
    }
    return 10'000'000'000ULL;
  }

  std::array<uint64_t, kTotalBuckets> buckets_{};
  uint64_t count_ = 0;
  uint64_t sum_ns_ = 0;
  uint64_t max_ns_ = 0;
};

}  // namespace uzswap::bench
