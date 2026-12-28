#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>

namespace uzswap::bench {

// Classic Gray et al. fast approximate Zipfian generator in [0, n - 1],
// paired with a bijective hash scramble so hot pages are distributed uniformly
// across the virtual address space rather than clustered at page 0..k.
class ZipfGenerator {
 public:
  ZipfGenerator(std::size_t n, double alpha, uint64_t seed)
      : n_(n), alpha_(alpha), rng_(seed) {
    if (n_ <= 1) return;
    zeta_n_ = zeta(n_, alpha_);
    zeta_2_ = zeta(2, alpha_);
    eta_ = (1.0 - std::pow(2.0 / static_cast<double>(n_), 1.0 - alpha_)) /
           (1.0 - zeta_2_ / zeta_n_);
  }

  std::size_t next() noexcept {
    if (n_ <= 1) return 0;
    const double u = dist_(rng_);
    const double uz = u * zeta_n_;
    std::size_t rank = 0;
    if (uz < 1.0) {
      rank = 0;
    } else if (uz < 1.0 + std::pow(0.5, alpha_)) {
      rank = 1;
    } else {
      rank = static_cast<std::size_t>(
          static_cast<double>(n_) * std::pow(eta_ * u - eta_ + 1.0, 1.0 / (1.0 - alpha_)));
      if (rank >= n_) rank = n_ - 1;
    }
    return scramble(rank);
  }

  std::size_t next_unscrambled() noexcept {
    if (n_ <= 1) return 0;
    const double u = dist_(rng_);
    const double uz = u * zeta_n_;
    if (uz < 1.0) return 0;
    if (uz < 1.0 + std::pow(0.5, alpha_)) return 1;
    auto rank = static_cast<std::size_t>(
        static_cast<double>(n_) * std::pow(eta_ * u - eta_ + 1.0, 1.0 / (1.0 - alpha_)));
    return rank >= n_ ? n_ - 1 : rank;
  }

 private:
  static double zeta(std::size_t n, double alpha) noexcept {
    double sum = 0.0;
    for (std::size_t i = 1; i <= n; ++i) {
      sum += 1.0 / std::pow(static_cast<double>(i), alpha);
    }
    return sum;
  }

  // Bijection-like deterministic scramble modulo n_ using a coprime multiplier
  // (Fibonacci hashing + modulo). Exact uniqueness isn't required for large n,
  // and hot ranks stay consistently mapped to the same page IDs across threads.
  std::size_t scramble(std::size_t rank) const noexcept {
    uint64_t x = static_cast<uint64_t>(rank) * 0x9e3779b97f4a7c15ULL;
    x ^= (x >> 30);
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= (x >> 27);
    return static_cast<std::size_t>(x % n_);
  }

  std::size_t n_ = 0;
  double alpha_ = 0.99;
  double zeta_n_ = 0.0;
  double zeta_2_ = 0.0;
  double eta_ = 0.0;
  std::mt19937_64 rng_;
  std::uniform_real_distribution<double> dist_{0.0, 1.0};
};

}  // namespace uzswap::bench
