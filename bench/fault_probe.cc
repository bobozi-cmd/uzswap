// Controlled single-page resident-hit vs swap/zswap fault-in micro-probe.
// Uses mincore() to separate verified resident pages from verified non-resident
// (swapped-out) pages before timing, so fault-in latency is measured directly
// without mixing resident hits and page faults in the same histogram.

#include <algorithm>
#include <chrono>
#include <cstdint>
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

  // Inspect residency via mincore() to split verified resident vs non-resident pages.
  std::vector<unsigned char> vec(num_pages, 0);
  if (::mincore(region.data(), region.size_bytes(), vec.data()) != 0) {
    std::perror("mincore");
    return 1;
  }

  std::vector<std::size_t> resident_pages;
  std::vector<std::size_t> swapped_pages;
  resident_pages.reserve(num_pages);
  swapped_pages.reserve(num_pages);
  for (std::size_t p = 0; p < num_pages; ++p) {
    if (vec[p] & 1U) {
      resident_pages.push_back(p);
    } else {
      swapped_pages.push_back(p);
    }
  }

  // Stride-sample swapped pages (spacing >= 16 pages apart) so kernel swap readahead
  // does not pre-fault subsequent probe targets before we time them.
  std::vector<std::size_t> probe_swapped;
  for (std::size_t i = 0; i < swapped_pages.size() && probe_swapped.size() < cfg.samples; i += 16) {
    probe_swapped.push_back(swapped_pages[i]);
  }
  std::mt19937_64 rng(cfg.seed ^ 0xabcdef0123456789ULL);
  std::shuffle(probe_swapped.begin(), probe_swapped.end(), rng);

  // Sample resident pages (from the tail of resident_pages, most recently touched).
  std::vector<std::size_t> probe_resident;
  const std::size_t res_n = std::min(cfg.samples, resident_pages.size());
  for (std::size_t i = 0; i < res_n; ++i) {
    probe_resident.push_back(resident_pages[resident_pages.size() - 1 - i]);
  }

  uint64_t checksum_errors = 0;

  // 1. Measure verified resident-hit latency.
  uzswap::bench::LatencyHistogram resident_hist;
  rusage ru_res_b{}, ru_res_a{};
  getrusage(RUSAGE_SELF, &ru_res_b);
  for (std::size_t p : probe_resident) {
    const auto t0 = Clock::now();
    if (!uzswap::bench::verify_page(region.page_ptr(p), p)) ++checksum_errors;
    const auto t1 = Clock::now();
    resident_hist.record_ns(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
  }
  getrusage(RUSAGE_SELF, &ru_res_a);

  // 2. Measure verified non-resident single-page fault-in latency.
  // Check mincore(page, 4096) immediately before each access to confirm it is still non-resident.
  uzswap::bench::LatencyHistogram fault_hist;
  std::size_t verified_fault_targets = 0;
  rusage ru_flt_b{}, ru_flt_a{};
  getrusage(RUSAGE_SELF, &ru_flt_b);
  for (std::size_t p : probe_swapped) {
    unsigned char present = 0;
    uint8_t* ptr = region.page_ptr(p);
    if (::mincore(ptr, uzswap::kPageSize, &present) != 0 || (present & 1U) != 0) {
      continue;  // Skip if readahead already brought it in
    }
    ++verified_fault_targets;
    const auto t0 = Clock::now();
    if (!uzswap::bench::verify_page(ptr, p)) ++checksum_errors;
    const auto t1 = Clock::now();
    fault_hist.record_ns(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
  }
  getrusage(RUSAGE_SELF, &ru_flt_a);

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"working_set_mb\": " << cfg.working_set_mb << ",\n"
            << "  \"pattern\": \"" << uzswap::bench::pattern_name(cfg.pattern) << "\",\n"
            << "  \"resident_pages_total\": " << resident_pages.size() << ",\n"
            << "  \"swapped_pages_total\": " << swapped_pages.size() << ",\n"
            << "  \"checksum_errors\": " << checksum_errors << ",\n"
            << "  \"resident_probe\": {\n"
            << "    \"samples\": " << resident_hist.count() << ",\n"
            << "    \"majflt\": " << (ru_res_a.ru_majflt - ru_res_b.ru_majflt) << ",\n"
            << "    \"mean_us\": " << resident_hist.mean_us() << ",\n"
            << "    \"p50_us\": " << resident_hist.percentile_us(0.50) << ",\n"
            << "    \"p90_us\": " << resident_hist.percentile_us(0.90) << ",\n"
            << "    \"p99_us\": " << resident_hist.percentile_us(0.99) << ",\n"
            << "    \"p999_us\": " << resident_hist.percentile_us(0.999) << "\n"
            << "  },\n"
            << "  \"fault_in_probe\": {\n"
            << "    \"verified_targets\": " << verified_fault_targets << ",\n"
            << "    \"samples\": " << fault_hist.count() << ",\n"
            << "    \"majflt\": " << (ru_flt_a.ru_majflt - ru_flt_b.ru_majflt) << ",\n"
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
