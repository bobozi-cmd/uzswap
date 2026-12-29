#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#include "uzswap/memory_region.h"

namespace uzswap::bench {

enum class DataPattern {
  kHigh,            // Calibrated ~4.5x-5.5x (within 4x-6x target) LZ4 ratio
  kMedium,          // Calibrated ~2.0x (within 1.8x-2.3x target) LZ4 ratio
  kIncompressible,  // ~1.0x pseudo-random bytes
};

inline DataPattern parse_pattern(const std::string& s) {
  if (s == "high") return DataPattern::kHigh;
  if (s == "medium") return DataPattern::kMedium;
  if (s == "incompressible") return DataPattern::kIncompressible;
  throw std::invalid_argument("Unknown data pattern: " + s);
}

inline const char* pattern_name(DataPattern p) noexcept {
  switch (p) {
    case DataPattern::kHigh: return "high";
    case DataPattern::kMedium: return "medium";
    case DataPattern::kIncompressible: return "incompressible";
  }
  return "unknown";
}

struct PageHeader {
  uint64_t magic;
  uint64_t page_id;
  uint64_t version;
  uint64_t checksum;
};

static_assert(sizeof(PageHeader) == 32, "PageHeader must be 32 bytes");

constexpr uint64_t kPageMagic = 0x555A535741505631ULL;  // "UZSWAPV1"

inline uint64_t splitmix64(uint64_t& x) noexcept {
  uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

// Derive independent 64-bit stream seeds from (base_seed, thread_id, stream_tag).
inline uint64_t derive_seed(uint64_t base_seed, uint64_t thread_id, uint64_t stream_tag) noexcept {
  uint64_t x = base_seed ^ (thread_id * 0x9e3779b97f4a7c15ULL) ^
               (stream_tag * 0xbf58476d1ce4e5b9ULL);
  return splitmix64(x);
}

// Fast 64-bit checksum over sampled words + header fields so reads catch corruption
// without dominating pure RAM benchmark CPU time.
inline uint64_t compute_page_checksum(const uint8_t* page, uint64_t page_id,
                                      uint64_t version) noexcept {
  uint64_t h = kPageMagic ^ (page_id * 0x9e3779b97f4a7c15ULL) ^ (version * 0xbf58476d1ce4e5b9ULL);
  for (std::size_t off = sizeof(PageHeader); off < kPageSize; off += 512) {
    uint64_t w = 0;
    std::memcpy(&w, page + off, sizeof(w));
    h ^= w + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  }
  return h;
}

// Fill a 4KB page with the requested calibrated compressibility pattern.
// Guarantees non-same-filled content so Linux zswap cannot bypass compression
// via its same_filled_pages shortcut.
inline void fill_page(uint8_t* page, uint64_t page_id, DataPattern pattern,
                      uint64_t seed = 0x123456789abcdef0ULL) noexcept {
  static constexpr char kTemplate[] =
      "{\"service\":\"uzswap-bench\",\"env\":\"ub26-y7000\",\"region\":\"anon\","
      "\"status\":\"active\",\"metrics\":{\"latency_us\":12.5,\"ratio\":3.42},"
      "\"tags\":[\"memory\",\"zswap\",\"compression\",\"linux7\",\"cpp17\"]}";
  constexpr std::size_t kTplLen = sizeof(kTemplate) - 1;

  // Independently derive per-page RNG seed via SplitMix64 so adjacent pages never
  // share overlapping pseudo-random tails when compressed together in multi-page chunks.
  uint64_t rng = derive_seed(seed, page_id, 9ULL);

  const std::size_t payload_start = sizeof(PageHeader);
  const std::size_t payload_len = kPageSize - payload_start;

  // Calibrated incompressible tail bytes (8-byte aligned) to hit target LZ4 ratios:
  // - kHigh:   ~640 B random + ~3424 B JSON template => ~820 B compressed => ~5.0x (4.0x-6.0x)
  // - kMedium: ~1800 B random + ~2264 B JSON template => ~2000 B compressed => ~2.05x (1.8x-2.3x)
  // - kIncompressible: 100% pseudo-random => ~1.00x
  std::size_t random_bytes = payload_len;
  if (pattern == DataPattern::kHigh) {
    random_bytes = 640;
  } else if (pattern == DataPattern::kMedium) {
    random_bytes = 1800;
  }

  const std::size_t split = kPageSize - random_bytes;
  std::size_t pos = payload_start;
  while (pos < split) {
    std::size_t n = std::min(kTplLen, split - pos);
    std::memcpy(page + pos, kTemplate, n);
    pos += n;
  }
  for (std::size_t off = split; off + sizeof(uint64_t) <= kPageSize; off += sizeof(uint64_t)) {
    uint64_t v = splitmix64(rng);
    std::memcpy(page + off, &v, sizeof(v));
  }

  PageHeader hdr{};
  hdr.magic = kPageMagic;
  hdr.page_id = page_id;
  hdr.version = 1;
  hdr.checksum = compute_page_checksum(page, page_id, hdr.version);
  std::memcpy(page, &hdr, sizeof(hdr));
}

inline bool verify_page(const uint8_t* page, uint64_t expected_page_id) noexcept {
  PageHeader hdr{};
  std::memcpy(&hdr, page, sizeof(hdr));
  if (hdr.magic != kPageMagic || hdr.page_id != expected_page_id) {
    return false;
  }
  const uint64_t expected = compute_page_checksum(page, hdr.page_id, hdr.version);
  return hdr.checksum == expected;
}

// Perform a lightweight in-place mutation on a page (dirtying it while preserving
// its compressibility class and updating its version/checksum).
inline void mutate_page(uint8_t* page, uint64_t expected_page_id) noexcept {
  PageHeader hdr{};
  std::memcpy(&hdr, page, sizeof(hdr));
  hdr.version += 1;
  uint64_t word = 0;
  std::memcpy(&word, page + sizeof(PageHeader), sizeof(word));
  word ^= 0x0101010101010101ULL;
  std::memcpy(page + sizeof(PageHeader), &word, sizeof(word));
  hdr.checksum = compute_page_checksum(page, expected_page_id, hdr.version);
  std::memcpy(page, &hdr, sizeof(hdr));
}

}  // namespace uzswap::bench
