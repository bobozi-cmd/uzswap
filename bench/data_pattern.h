#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#include "uzswap/memory_region.h"

namespace uzswap::bench {

enum class DataPattern {
  kHigh,            // ~4x-8x compressible structured template + unique page salt
  kMedium,          // ~2x compressible (50% structured + 50% pseudo-random)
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

// Fast 64-bit checksum over sampled words + header fields so reads catch corruption
// without dominating pure RAM benchmark CPU time.
inline uint64_t compute_page_checksum(const uint8_t* page, uint64_t page_id,
                                      uint64_t version) noexcept {
  uint64_t h = kPageMagic ^ (page_id * 0x9e3779b97f4a7c15ULL) ^ (version * 0xbf58476d1ce4e5b9ULL);
  // Sample 8 cacheline-spaced 64-bit words across the 4KB page
  for (std::size_t off = sizeof(PageHeader); off < kPageSize; off += 512) {
    uint64_t w = 0;
    std::memcpy(&w, page + off, sizeof(w));
    h ^= w + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  }
  return h;
}

// Fill a 4KB page with the requested compressibility pattern.
// Guarantees non-same-filled content so Linux zswap cannot bypass compression
// via its same_filled_pages shortcut.
inline void fill_page(uint8_t* page, uint64_t page_id, DataPattern pattern,
                      uint64_t seed = 0x123456789abcdef0ULL) noexcept {
  static constexpr char kTemplate[] =
      "{\"service\":\"uzswap-bench\",\"env\":\"ub26-y7000\",\"region\":\"anon\","
      "\"status\":\"active\",\"metrics\":{\"latency_us\":12.5,\"ratio\":3.42},"
      "\"tags\":[\"memory\",\"zswap\",\"compression\",\"linux7\",\"cpp17\"]}";
  constexpr std::size_t kTplLen = sizeof(kTemplate) - 1;

  uint64_t rng = seed ^ (page_id * 0x9e3779b97f4a7c15ULL + 0x517cc1b727220a95ULL);

  const std::size_t payload_start = sizeof(PageHeader);
  const std::size_t payload_len = kPageSize - payload_start;

  if (pattern == DataPattern::kHigh) {
    // Repeat structured JSON template; inject small per-page variation every 512B
    // so pages aren't identical while preserving ~4x-8x LZ4 compressibility.
    std::size_t pos = payload_start;
    while (pos < kPageSize) {
      std::size_t n = std::min(kTplLen, kPageSize - pos);
      std::memcpy(page + pos, kTemplate, n);
      pos += n;
    }
    uint64_t salt = splitmix64(rng);
    std::memcpy(page + payload_start + 64, &salt, sizeof(salt));
  } else if (pattern == DataPattern::kMedium) {
    // First half structured template (~highly compressible), second half pseudo-random (~1.0x)
    // => overall ~2x compression ratio.
    const std::size_t split = payload_start + payload_len / 2;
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
  } else {
    // Fully incompressible pseudo-random bytes
    for (std::size_t off = payload_start; off + sizeof(uint64_t) <= kPageSize;
         off += sizeof(uint64_t)) {
      uint64_t v = splitmix64(rng);
      std::memcpy(page + off, &v, sizeof(v));
    }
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
  // Touch one payload word (keep compressibility intact)
  uint64_t word = 0;
  std::memcpy(&word, page + sizeof(PageHeader), sizeof(word));
  word ^= 0x0101010101010101ULL;
  std::memcpy(page + sizeof(PageHeader), &word, sizeof(word));
  hdr.checksum = compute_page_checksum(page, expected_page_id, hdr.version);
  std::memcpy(page, &hdr, sizeof(hdr));
}

}  // namespace uzswap::bench
