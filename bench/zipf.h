#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>

namespace uzswap::bench {

// True bijective permutation on [0, n - 1] via a 4-round cycle-walking Feistel network.
// Guarantees 1-to-1 mapping (0 collisions) for any n >= 1 with O(1) memory and ~10 ns/call.
class BijectivePermuter {
 public:
  explicit BijectivePermuter(std::size_t n, uint64_t seed = 0x9e3779b97f4a7c15ULL) : n_(n) {
    if (n_ <= 1) {
      half_bits_ = 0;
      half_mask_ = 0;
      return;
    }
    unsigned total_bits = 0;
    std::size_t v = n_ - 1;
    while (v > 0) {
      ++total_bits;
      v >>= 1;
    }
    if (total_bits < 2) total_bits = 2;
    if (total_bits % 2 != 0) ++total_bits;
    half_bits_ = total_bits / 2;
    half_mask_ = (1ULL << half_bits_) - 1ULL;

    uint64_t s = seed;
    for (int i = 0; i < 4; ++i) {
      keys_[i] = mix64(s += 0x9e3779b97f4a7c15ULL);
    }
  }

  std::size_t permute(std::size_t rank) const noexcept {
    if (n_ <= 1) return 0;
    uint64_t x = static_cast<uint64_t>(rank);
    do {
      x = feistel(x);
    } while (x >= static_cast<uint64_t>(n_));
    return static_cast<std::size_t>(x);
  }

 private:
  static uint64_t mix64(uint64_t z) noexcept {
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  uint64_t feistel(uint64_t x) const noexcept {
    uint64_t l = (x >> half_bits_) & half_mask_;
    uint64_t r = x & half_mask_;
    for (int i = 0; i < 4; ++i) {
      uint64_t f = mix64(r ^ keys_[i]) & half_mask_;
      uint64_t next_l = r;
      uint64_t next_r = l ^ f;
      l = next_l;
      r = next_r;
    }
    return (l << half_bits_) | r;
  }

  std::size_t n_ = 0;
  unsigned half_bits_ = 0;
  uint64_t half_mask_ = 0;
  uint64_t keys_[4]{};
};

// Classic Gray et al. fast approximate Zipfian generator in [0, n - 1],
// paired with a true 1-to-1 BijectivePermuter so hot ranks spread across the
// virtual address space without any collisions.
class ZipfGenerator {
 public:
  ZipfGenerator(std::size_t n, double alpha, uint64_t rng_seed,
                uint64_t perm_seed = 0x517cc1b727220a95ULL)
      : n_(n), alpha_(alpha), permuter_(n, perm_seed), rng_(rng_seed) {
    if (n_ <= 1) return;
    zeta_n_ = zeta(n_, alpha_);
    zeta_2_ = zeta(2, alpha_);
    eta_ = (1.0 - std::pow(2.0 / static_cast<double>(n_), 1.0 - alpha_)) /
           (1.0 - zeta_2_ / zeta_n_);
  }

  std::size_t next() noexcept {
    return permuter_.permute(next_unscrambled());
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

  std::size_t map_rank(std::size_t rank) const noexcept {
    return permuter_.permute(rank);
  }

 private:
  static double zeta(std::size_t n, double alpha) noexcept {
    double sum = 0.0;
    for (std::size_t i = 1; i <= n; ++i) {
      sum += 1.0 / std::pow(static_cast<double>(i), alpha);
    }
    return sum;
  }

  std::size_t n_ = 0;
  double alpha_ = 0.99;
  double zeta_n_ = 0.0;
  double zeta_2_ = 0.0;
  double eta_ = 0.0;
  BijectivePermuter permuter_;
  std::mt19937_64 rng_;
  std::uniform_real_distribution<double> dist_{0.0, 1.0};
};

}  // namespace uzswap::bench
