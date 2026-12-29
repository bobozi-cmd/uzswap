#include <gtest/gtest.h>
#include <lz4.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <random>
#include <thread>
#include <unordered_set>
#include <vector>

#include "data_pattern.h"
#include "latency_histogram.h"
#include "sync_barrier.h"
#include "uzswap/memory_region.h"
#include "zipf.h"

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::BijectivePermuter;
using uzswap::bench::DataPattern;
using uzswap::bench::LatencyHistogram;
using uzswap::bench::ZipfGenerator;

bool is_same_filled(const uint8_t* page) {
  uint64_t first = 0;
  std::memcpy(&first, page, sizeof(first));
  for (std::size_t off = sizeof(first); off < kPageSize; off += sizeof(first)) {
    uint64_t cur = 0;
    std::memcpy(&cur, page + off, sizeof(cur));
    if (cur != first) return false;
  }
  return true;
}

double aggregate_lz4_ratio(DataPattern pattern, std::size_t num_pages) {
  alignas(64) std::array<uint8_t, kPageSize> page{};
  const int bound = LZ4_compressBound(static_cast<int>(kPageSize));
  std::vector<char> dst(static_cast<std::size_t>(bound));

  std::size_t total_raw = 0;
  std::size_t total_comp = 0;
  for (std::size_t p = 0; p < num_pages; ++p) {
    uzswap::bench::fill_page(page.data(), p, pattern, 42);
    EXPECT_FALSE(is_same_filled(page.data()));
    EXPECT_TRUE(uzswap::bench::verify_page(page.data(), p));
    const int c = LZ4_compress_default(reinterpret_cast<const char*>(page.data()), dst.data(),
                                       static_cast<int>(kPageSize), bound);
    EXPECT_GT(c, 0);
    total_raw += kPageSize;
    total_comp += static_cast<std::size_t>(c);
  }
  return static_cast<double>(total_raw) / static_cast<double>(total_comp);
}

TEST(DataPatternTest, MultiPageCompressibilityBoundsAndNonSameFilled) {
  constexpr std::size_t kPages = 256;

  const double high_ratio = aggregate_lz4_ratio(DataPattern::kHigh, kPages);
  EXPECT_GE(high_ratio, 4.0) << "high ratio=" << high_ratio;
  EXPECT_LE(high_ratio, 6.0) << "high ratio=" << high_ratio;

  const double med_ratio = aggregate_lz4_ratio(DataPattern::kMedium, kPages);
  EXPECT_GE(med_ratio, 1.8) << "medium ratio=" << med_ratio;
  EXPECT_LE(med_ratio, 2.3) << "medium ratio=" << med_ratio;

  const double inc_ratio = aggregate_lz4_ratio(DataPattern::kIncompressible, kPages);
  EXPECT_GE(inc_ratio, 0.95) << "incompressible ratio=" << inc_ratio;
  EXPECT_LE(inc_ratio, 1.05) << "incompressible ratio=" << inc_ratio;
}

TEST(DataPatternTest, MutatePreservesIntegrity) {
  MmapRegion region(4 * kPageSize);
  for (std::size_t i = 0; i < region.num_pages(); ++i) {
    uzswap::bench::fill_page(region.page_ptr(i), i, DataPattern::kMedium);
    EXPECT_TRUE(uzswap::bench::verify_page(region.page_ptr(i), i));
    EXPECT_FALSE(uzswap::bench::verify_page(region.page_ptr(i), i + 1));
    uzswap::bench::mutate_page(region.page_ptr(i), i);
    EXPECT_TRUE(uzswap::bench::verify_page(region.page_ptr(i), i));
  }
}

TEST(DataPatternTest, CrossPageRandomTailIndependence) {
  // Regression test for PR #3 P0-1:
  // Adjacent pages must NOT share overlapping SplitMix64 random-tail sequences,
  // and 64 KiB (16-page) LZ4 ratio for DataPattern::kHigh must remain stable (~5.9x)
  // across distinct seeds rather than inflating to ~9x via cross-page duplication.
  constexpr std::size_t kChunkPages = 16;
  constexpr std::size_t kChunkBytes = kChunkPages * kPageSize;
  const int bound = LZ4_compressBound(static_cast<int>(kChunkBytes));
  std::vector<uint8_t> chunk(kChunkBytes);
  std::vector<char> comp(static_cast<std::size_t>(bound));

  for (uint64_t seed = 43; seed <= 47; ++seed) {
    std::unordered_set<uint64_t> tail_words;
    std::size_t total_tail_words = 0;

    for (std::size_t p = 0; p < kChunkPages; ++p) {
      uint8_t* page = chunk.data() + p * kPageSize;
      uzswap::bench::fill_page(page, p, DataPattern::kHigh, seed);
      // In DataPattern::kHigh, bytes [3456, 4096) are the 640-byte random tail (80 uint64 words).
      for (std::size_t off = 3456; off + sizeof(uint64_t) <= kPageSize; off += sizeof(uint64_t)) {
        uint64_t w = 0;
        std::memcpy(&w, page + off, sizeof(w));
        tail_words.insert(w);
        ++total_tail_words;
      }
    }

    // Zero cross-page duplication in random tail words
    EXPECT_EQ(tail_words.size(), total_tail_words) << "seed=" << seed;

    const int c = LZ4_compress_default(reinterpret_cast<const char*>(chunk.data()), comp.data(),
                                       static_cast<int>(kChunkBytes), bound);
    ASSERT_GT(c, 0);
    const double ratio = static_cast<double>(kChunkBytes) / static_cast<double>(c);
    EXPECT_GE(ratio, 5.2) << "seed=" << seed << " ratio=" << ratio;
    EXPECT_LE(ratio, 6.4) << "seed=" << seed << " ratio=" << ratio;
  }
}

TEST(ZipfGeneratorTest, FullBijectionUniqueness) {
  // Power-of-2 working set (512 MiB = 131,072 pages)
  constexpr std::size_t kN = 131072;
  BijectivePermuter perm(kN, 0x517cc1b727220a95ULL);
  std::vector<uint8_t> seen(kN, 0);
  std::size_t unique_count = 0;
  for (std::size_t r = 0; r < kN; ++r) {
    const std::size_t mapped = perm.permute(r);
    ASSERT_LT(mapped, kN);
    if (seen[mapped] == 0) {
      seen[mapped] = 1;
      ++unique_count;
    }
  }
  EXPECT_EQ(unique_count, kN);

  // Non-power-of-2 working set
  constexpr std::size_t kOddN = 10000;
  BijectivePermuter perm_odd(kOddN, 12345ULL);
  std::vector<uint8_t> seen_odd(kOddN, 0);
  std::size_t unique_odd = 0;
  for (std::size_t r = 0; r < kOddN; ++r) {
    const std::size_t mapped = perm_odd.permute(r);
    ASSERT_LT(mapped, kOddN);
    if (seen_odd[mapped] == 0) {
      seen_odd[mapped] = 1;
      ++unique_odd;
    }
  }
  EXPECT_EQ(unique_odd, kOddN);
}

TEST(ZipfGeneratorTest, ActualNextPathAndIndependentWriteDistribution) {
  constexpr std::size_t kN = 131072;
  constexpr std::size_t kOps = 100000;
  constexpr double kWriteRatio = 0.2;

  const uint64_t seed = 42;
  const uint64_t perm_seed = uzswap::bench::derive_seed(seed, 0, 4);
  ZipfGenerator zipf(kN, 0.99, uzswap::bench::derive_seed(seed, 1, 3), perm_seed);
  std::mt19937_64 rw_rng(uzswap::bench::derive_seed(seed, 1, 2));
  std::uniform_real_distribution<double> prob(0.0, 1.0);

  // Build inverse map from page_id -> rank to verify write ratio across hot/warm/cold bands
  std::vector<std::size_t> page_to_rank(kN);
  for (std::size_t r = 0; r < kN; ++r) {
    page_to_rank[zipf.map_rank(r)] = r;
  }

  std::unordered_set<std::size_t> written_pages;
  std::size_t band_total[3] = {0, 0, 0};   // [0, 100), [100, 10000), [10000, kN)
  std::size_t band_writes[3] = {0, 0, 0};

  for (std::size_t i = 0; i < kOps; ++i) {
    const std::size_t page = zipf.next();
    ASSERT_LT(page, kN);
    const std::size_t rank = page_to_rank[page];
    const int b = (rank < 100) ? 0 : (rank < 10000 ? 1 : 2);
    ++band_total[b];
    if (prob(rw_rng) < kWriteRatio) {
      ++band_writes[b];
      written_pages.insert(page);
    }
  }

  // Writes must spread across thousands of distinct pages (not collapse to 7 pages!)
  EXPECT_GT(written_pages.size(), 5000U);

  // Every hotness band must independently observe ~20% write ratio
  for (int b = 0; b < 3; ++b) {
    ASSERT_GT(band_total[b], 5000U);
    const double wr = static_cast<double>(band_writes[b]) / static_cast<double>(band_total[b]);
    EXPECT_NEAR(wr, kWriteRatio, 0.02) << "band=" << b;
  }
}

TEST(LatencyHistogramTest, PercentilesAndMerge) {
  LatencyHistogram h1;
  LatencyHistogram h2;
  for (uint64_t i = 1; i <= 50; ++i) h1.record_ns(i * 1000ULL);
  for (uint64_t i = 51; i <= 100; ++i) h2.record_ns(i * 1000ULL);
  h1.merge(h2);
  EXPECT_EQ(h1.count(), 100ULL);
  EXPECT_NEAR(h1.percentile_us(0.50), 50.0, 2.0);
  EXPECT_NEAR(h1.percentile_us(0.90), 90.0, 2.0);
  EXPECT_NEAR(h1.percentile_us(0.99), 99.0, 2.0);
  EXPECT_NEAR(h1.max_us(), 100.0, 0.1);
}

TEST(SyncBarrierTest, ZeroOpsCompletedBeforeStartTimestamp) {
  using uzswap::bench::Barrier;
  using uzswap::bench::StartGate;

  for (std::size_t threads : {1U, 4U, 8U}) {
    for (int trial = 0; trial < 10; ++trial) {
      Barrier warmup_done(threads + 1);
      StartGate start_gate;
      Barrier measure_end(threads + 1);
      std::atomic<uint64_t> completed_ops{0};

      std::vector<std::thread> pool;
      pool.reserve(threads);
      for (std::size_t t = 0; t < threads; ++t) {
        pool.emplace_back([&] {
          warmup_done.arrive_and_wait();
          start_gate.wait();
          for (int i = 0; i < 500; ++i) {
            completed_ops.fetch_add(1, std::memory_order_relaxed);
          }
          measure_end.arrive_and_wait();
        });
      }

      warmup_done.arrive_and_wait();
      // Even if the coordinator sleeps briefly before recording t0 & releasing,
      // strictly zero measurement ops may have executed.
      std::this_thread::sleep_for(std::chrono::microseconds(200));
      EXPECT_EQ(completed_ops.load(std::memory_order_seq_cst), 0ULL)
          << "threads=" << threads << " trial=" << trial;

      start_gate.release();
      measure_end.arrive_and_wait();
      for (auto& th : pool) th.join();
      EXPECT_EQ(completed_ops.load(std::memory_order_seq_cst), threads * 500ULL);
    }
  }
}

}  // namespace
