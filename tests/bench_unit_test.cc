#include <gtest/gtest.h>
#include <lz4.h>

#include <array>
#include <cstdint>
#include <vector>

#include "data_pattern.h"
#include "latency_histogram.h"
#include "uzswap/memory_region.h"
#include "zipf.h"

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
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

double lz4_compression_ratio(const uint8_t* page) {
  const int bound = LZ4_compressBound(static_cast<int>(kPageSize));
  std::vector<char> dst(static_cast<std::size_t>(bound));
  const int compressed = LZ4_compress_default(reinterpret_cast<const char*>(page), dst.data(),
                                              static_cast<int>(kPageSize), bound);
  EXPECT_GT(compressed, 0);
  return static_cast<double>(kPageSize) / static_cast<double>(compressed);
}

TEST(DataPatternTest, CompressibilityAndNonSameFilled) {
  alignas(64) std::array<uint8_t, kPageSize> page{};

  uzswap::bench::fill_page(page.data(), 7, DataPattern::kHigh);
  EXPECT_FALSE(is_same_filled(page.data()));
  EXPECT_TRUE(uzswap::bench::verify_page(page.data(), 7));
  EXPECT_FALSE(uzswap::bench::verify_page(page.data(), 8));
  const double high_ratio = lz4_compression_ratio(page.data());
  EXPECT_GT(high_ratio, 4.0);

  uzswap::bench::fill_page(page.data(), 7, DataPattern::kMedium);
  EXPECT_FALSE(is_same_filled(page.data()));
  EXPECT_TRUE(uzswap::bench::verify_page(page.data(), 7));
  const double med_ratio = lz4_compression_ratio(page.data());
  EXPECT_GT(med_ratio, 1.5);
  EXPECT_LT(med_ratio, 3.0);

  uzswap::bench::fill_page(page.data(), 7, DataPattern::kIncompressible);
  EXPECT_FALSE(is_same_filled(page.data()));
  EXPECT_TRUE(uzswap::bench::verify_page(page.data(), 7));
  const double inc_ratio = lz4_compression_ratio(page.data());
  EXPECT_LT(inc_ratio, 1.1);
}

TEST(DataPatternTest, MutatePreservesIntegrity) {
  MmapRegion region(4 * kPageSize);
  for (std::size_t i = 0; i < region.num_pages(); ++i) {
    uzswap::bench::fill_page(region.page_ptr(i), i, DataPattern::kMedium);
    EXPECT_TRUE(uzswap::bench::verify_page(region.page_ptr(i), i));
    uzswap::bench::mutate_page(region.page_ptr(i), i);
    EXPECT_TRUE(uzswap::bench::verify_page(region.page_ptr(i), i));
  }
}

TEST(ZipfGeneratorTest, SkewDistribution) {
  constexpr std::size_t kN = 10000;
  constexpr std::size_t kSamples = 50000;
  ZipfGenerator gen(kN, 0.99, 12345);
  std::size_t top_20pct = 0;
  for (std::size_t i = 0; i < kSamples; ++i) {
    std::size_t r = gen.next_unscrambled();
    ASSERT_LT(r, kN);
    if (r < kN / 5) ++top_20pct;
  }
  const double frac = static_cast<double>(top_20pct) / static_cast<double>(kSamples);
  // Zipf(0.99) over 10k items puts >75% of accesses in top 20%
  EXPECT_GT(frac, 0.70);
}

TEST(LatencyHistogramTest, PercentilesAndMerge) {
  LatencyHistogram h1;
  LatencyHistogram h2;
  for (uint64_t i = 1; i <= 50; ++i) h1.record_ns(i * 1000ULL);        // 1..50 us
  for (uint64_t i = 51; i <= 100; ++i) h2.record_ns(i * 1000ULL);      // 51..100 us
  h1.merge(h2);
  EXPECT_EQ(h1.count(), 100ULL);
  EXPECT_NEAR(h1.percentile_us(0.50), 50.0, 2.0);
  EXPECT_NEAR(h1.percentile_us(0.90), 90.0, 2.0);
  EXPECT_NEAR(h1.percentile_us(0.99), 99.0, 2.0);
  EXPECT_NEAR(h1.max_us(), 100.0, 0.1);
}

}  // namespace
