// Controlled single-page resident-hit vs swap/zswap fault-in micro-probe.
// - Pre-touches all probe metadata buffers so the probe itself does not fault.
// - Verifies page residency via mincore() immediately before EVERY timed access
//   in BOTH the resident-hit probe and the fault-in probe.
// - Reports majflt for both phases and flags resident_probe.valid = (majflt == 0).
// - Note: fault-in latency includes verify_page() checksum and any synchronous
//   kernel reclaim triggered under the cgroup memory limit.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <vector>

#include "data_pattern.h"
#include "latency_histogram.h"
#include "uzswap/memory_region.h"

namespace {

using Clock = std::chrono::steady_clock;

struct ProbeConfig {
  std::size_t working_set_mb = 512;
  uzswap::bench::DataPattern pattern = uzswap::bench::DataPattern::kHigh;
  std::size_t samples = 4096;
  uint64_t seed = 42;
};

ProbeConfig parse_args(int argc, char** argv) {
  ProbeConfig cfg;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto need_val = [&](const char* flag) -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + flag);
      return argv[++i];
    };
    if (arg == "--working-set-mb") {
      cfg.working_set_mb = std::stoull(need_val("--working-set-mb"));
    } else if (arg == "--pattern") {
      cfg.pattern = uzswap::bench::parse_pattern(need_val("--pattern"));
    } else if (arg == "--samples") {
      cfg.samples = std::stoull(need_val("--samples"));
    } else if (arg == "--seed") {
      cfg.seed = std::stoull(need_val("--seed"));
    } else if (arg == "-h" || arg == "--help") {
      std::cerr << "Usage: " << argv[0]
                << " [--working-set-mb N] [--pattern high|medium|incompressible]"
                << " [--samples N] [--seed N]\n";
      std::exit(0);
    } else {
      throw std::invalid_argument("Unknown argument: " + arg);
    }
  }
  return cfg;
}

template <typename T>
void pretouch_buffer(T* ptr, std::size_t count) noexcept {
  volatile uint8_t* bytes = reinterpret_cast<volatile uint8_t*>(ptr);
  const std::size_t nbytes = count * sizeof(T);
  for (std::size_t off = 0; off < nbytes; off += uzswap::kPageSize) {
    bytes[off] = bytes[off];
  }
  if (nbytes > 0) {
    bytes[nbytes - 1] = bytes[nbytes - 1];
  }
}

}  // namespace

int main(int argc, char** argv) {
  ProbeConfig cfg;
  try {
    cfg = parse_args(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 2;
  }

  const std::size_t total_bytes = cfg.working_set_mb * 1024ULL * 1024ULL;
  uzswap::MmapRegion region(total_bytes);
  const std::size_t num_pages = region.num_pages();

  // Populate entire working set sequentially so cold pages are evicted under cgroup limit.
  for (std::size_t p = 0; p < num_pages; ++p) {
    uzswap::bench::fill_page(region.page_ptr(p), p, cfg.pattern, cfg.seed);
  }

  // Inspect residency via mincore() to split resident vs non-resident candidates.
  std::size_t resident_pages_total = 0;
  std::size_t swapped_pages_total = 0;
  std::vector<std::size_t> probe_resident;
  std::vector<std::size_t> probe_swapped;

  {
    std::vector<unsigned char> vec(num_pages, 0);
    if (::mincore(region.data(), region.size_bytes(), vec.data()) != 0) {
      std::perror("mincore");
      return 1;
    }

    std::vector<std::size_t> resident_candidates;
    std::vector<std::size_t> swapped_candidates;
    resident_candidates.reserve(num_pages);
    swapped_candidates.reserve(num_pages);
    for (std::size_t p = 0; p < num_pages; ++p) {
      if (vec[p] & 1U) {
        resident_candidates.push_back(p);
      } else {
        swapped_candidates.push_back(p);
      }
    }
    resident_pages_total = resident_candidates.size();
    swapped_pages_total = swapped_candidates.size();

    // Stride-sample swapped pages (spacing >= 16 pages apart) to avoid kernel readahead
    // pre-faulting subsequent probe targets.
    probe_swapped.reserve(cfg.samples);
    for (std::size_t i = 0; i < swapped_candidates.size() && probe_swapped.size() < cfg.samples;
         i += 16) {
      probe_swapped.push_back(swapped_candidates[i]);
    }
    std::mt19937_64 rng(cfg.seed ^ 0xabcdef0123456789ULL);
    std::shuffle(probe_swapped.begin(), probe_swapped.end(), rng);

    // Pick most recently touched resident pages from the tail.
    const std::size_t res_n = std::min(cfg.samples, resident_candidates.size());
    probe_resident.reserve(res_n);
    for (std::size_t i = 0; i < res_n; ++i) {
      probe_resident.push_back(resident_candidates[resident_candidates.size() - 1 - i]);
    }
  }  // Temporary candidate vectors freed here before probing!

  // Pre-touch histograms and probe index arrays, and warm the exact resident-probe
  // code/stack/vDSO path (including mincore, Clock::now, verify_page, and record_ns)
  // BEFORE taking ru_res_b so file-backed code pages evicted during the 512 MiB fill
  // do not show up as major faults during the resident measurement.
  uzswap::bench::LatencyHistogram resident_hist;
  uzswap::bench::LatencyHistogram fault_hist;
  uzswap::bench::LatencyHistogram warmup_hist;
  pretouch_buffer(&resident_hist, 1);
  pretouch_buffer(&fault_hist, 1);
  pretouch_buffer(&warmup_hist, 1);
  if (!probe_resident.empty()) pretouch_buffer(probe_resident.data(), probe_resident.size());
  if (!probe_swapped.empty()) pretouch_buffer(probe_swapped.data(), probe_swapped.size());

  uint64_t checksum_errors = 0;

  // Warm the resident code path on up to 32 pages (untimed).
  const std::size_t warm_n = std::min<std::size_t>(32, probe_resident.size());
  for (std::size_t i = 0; i < warm_n; ++i) {
    unsigned char present = 0;
    uint8_t* ptr = region.page_ptr(probe_resident[i]);
    if (::mincore(ptr, uzswap::kPageSize, &present) == 0 && (present & 1U) != 0) {
      const auto t0 = Clock::now();
      if (!uzswap::bench::verify_page(ptr, probe_resident[i])) ++checksum_errors;
      const auto t1 = Clock::now();
      warmup_hist.record_ns(static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    }
  }

  // 1. Measure verified resident-hit latency.
  // Re-verify mincore() immediately before every timed access so evicted pages are skipped.
  std::size_t resident_skipped = 0;
  rusage ru_res_b{}, ru_res_a{};
  getrusage(RUSAGE_SELF, &ru_res_b);
  for (std::size_t p : probe_resident) {
    unsigned char present = 0;
    uint8_t* ptr = region.page_ptr(p);
    if (::mincore(ptr, uzswap::kPageSize, &present) != 0 || (present & 1U) == 0) {
      ++resident_skipped;
      continue;
    }
    const auto t0 = Clock::now();
    if (!uzswap::bench::verify_page(ptr, p)) ++checksum_errors;
    const auto t1 = Clock::now();
    resident_hist.record_ns(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
  }
  getrusage(RUSAGE_SELF, &ru_res_a);
  const long res_majflt = ru_res_a.ru_majflt - ru_res_b.ru_majflt;
  const bool res_valid = (res_majflt == 0 && resident_hist.count() > 0);

  // 2. Measure verified non-resident single-page fault-in latency.
  std::size_t verified_fault_targets = 0;
  std::size_t fault_skipped = 0;
  rusage ru_flt_b{}, ru_flt_a{};
  getrusage(RUSAGE_SELF, &ru_flt_b);
  for (std::size_t p : probe_swapped) {
    unsigned char present = 0;
    uint8_t* ptr = region.page_ptr(p);
    if (::mincore(ptr, uzswap::kPageSize, &present) != 0 || (present & 1U) != 0) {
      ++fault_skipped;
      continue;
    }
    ++verified_fault_targets;
    const auto t0 = Clock::now();
    if (!uzswap::bench::verify_page(ptr, p)) ++checksum_errors;
    const auto t1 = Clock::now();
    fault_hist.record_ns(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
  }
  getrusage(RUSAGE_SELF, &ru_flt_a);
  const long flt_majflt = ru_flt_a.ru_majflt - ru_flt_b.ru_majflt;

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"working_set_mb\": " << cfg.working_set_mb << ",\n"
            << "  \"pattern\": \"" << uzswap::bench::pattern_name(cfg.pattern) << "\",\n"
            << "  \"resident_pages_total\": " << resident_pages_total << ",\n"
            << "  \"swapped_pages_total\": " << swapped_pages_total << ",\n"
            << "  \"checksum_errors\": " << checksum_errors << ",\n"
            << "  \"resident_probe\": {\n"
            << "    \"valid\": " << (res_valid ? "true" : "false") << ",\n"
            << "    \"samples\": " << resident_hist.count() << ",\n"
            << "    \"skipped\": " << resident_skipped << ",\n"
            << "    \"majflt\": " << res_majflt << ",\n"
            << "    \"mean_us\": " << resident_hist.mean_us() << ",\n"
            << "    \"p50_us\": " << resident_hist.percentile_us(0.50) << ",\n"
            << "    \"p90_us\": " << resident_hist.percentile_us(0.90) << ",\n"
            << "    \"p99_us\": " << resident_hist.percentile_us(0.99) << ",\n"
            << "    \"p999_us\": " << resident_hist.percentile_us(0.999) << "\n"
            << "  },\n"
            << "  \"fault_in_probe\": {\n"
            << "    \"verified_targets\": " << verified_fault_targets << ",\n"
            << "    \"samples\": " << fault_hist.count() << ",\n"
            << "    \"skipped\": " << fault_skipped << ",\n"
            << "    \"majflt\": " << flt_majflt << ",\n"
            << "    \"mean_us\": " << fault_hist.mean_us() << ",\n"
            << "    \"p50_us\": " << fault_hist.percentile_us(0.50) << ",\n"
            << "    \"p90_us\": " << fault_hist.percentile_us(0.90) << ",\n"
            << "    \"p99_us\": " << fault_hist.percentile_us(0.99) << ",\n"
            << "    \"p999_us\": " << fault_hist.percentile_us(0.999) << ",\n"
            << "    \"max_us\": " << fault_hist.max_us() << "\n"
            << "  }\n"
            << "}\n";

  return checksum_errors == 0 ? 0 : 1;
}
