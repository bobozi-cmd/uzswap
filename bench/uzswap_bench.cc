#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <vector>

#include "data_pattern.h"
#include "latency_histogram.h"
#include "uzswap/memory_region.h"
#include "zipf.h"

namespace {

using Clock = std::chrono::steady_clock;

// Simple reusable C++17 barrier (std::barrier is C++20).
class Barrier {
 public:
  explicit Barrier(std::size_t count) : threshold_(count), count_(count) {}

  void arrive_and_wait() {
    std::unique_lock<std::mutex> lk(mu_);
    const std::size_t gen = generation_;
    if (--count_ == 0) {
      ++generation_;
      count_ = threshold_;
      cv_.notify_all();
    } else {
      cv_.wait(lk, [&] { return gen != generation_; });
    }
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::size_t threshold_;
  std::size_t count_;
  std::size_t generation_ = 0;
};

enum class Workload {
  kSeqRead,
  kSeqRw,
  kRandUniform,
  kRandZipf,
  kMtZipf,
};

Workload parse_workload(const std::string& s) {
  if (s == "seq_read") return Workload::kSeqRead;
  if (s == "seq_rw") return Workload::kSeqRw;
  if (s == "rand_uniform") return Workload::kRandUniform;
  if (s == "rand_zipf") return Workload::kRandZipf;
  if (s == "mt_zipf") return Workload::kMtZipf;
  throw std::invalid_argument("Unknown workload: " + s);
}

const char* workload_name(Workload w) noexcept {
  switch (w) {
    case Workload::kSeqRead: return "seq_read";
    case Workload::kSeqRw: return "seq_rw";
    case Workload::kRandUniform: return "rand_uniform";
    case Workload::kRandZipf: return "rand_zipf";
    case Workload::kMtZipf: return "mt_zipf";
  }
  return "unknown";
}

struct BenchConfig {
  std::size_t working_set_mb = 512;
  Workload workload = Workload::kRandZipf;
  uzswap::bench::DataPattern pattern = uzswap::bench::DataPattern::kHigh;
  std::size_t threads = 1;
  std::size_t warmup_ops = 0;  // 0 => default to num_pages for steady-state warmup
  bool warmup_ops_set = false;
  std::size_t ops = 262144;
  double zipf_alpha = 0.99;
  double write_ratio = 0.2;
  uint64_t seed = 42;
  bool verify = true;
};

double timeval_to_ms(const timeval& tv) noexcept {
  return static_cast<double>(tv.tv_sec) * 1000.0 + static_cast<double>(tv.tv_usec) / 1000.0;
}

void print_usage(const char* prog) {
  std::cerr
      << "Usage: " << prog << " [options]\n"
      << "  --working-set-mb <N>    Working set size in MiB (default: 512)\n"
      << "  --workload <name>       seq_read | seq_rw | rand_uniform | rand_zipf | mt_zipf\n"
      << "  --pattern <name>        high | medium | incompressible (default: high)\n"
      << "  --threads <N>           Worker threads (default: 1)\n"
      << "  --warmup-ops <N>        Total untimed warmup ops before measurement (default: num_pages)\n"
      << "  --ops <N>               Total timed page operations (default: 262144)\n"
      << "  --zipf-alpha <F>        Zipfian skew parameter (default: 0.99)\n"
      << "  --write-ratio <F>       Write probability in [0, 1] (default: 0.2; 0 for seq_read)\n"
      << "  --seed <N>              PRNG seed (default: 42)\n"
      << "  --no-verify             Skip checksum verification on read\n";
}

BenchConfig parse_args(int argc, char** argv) {
  BenchConfig cfg;
  bool write_ratio_set = false;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto need_val = [&](const char* flag) -> std::string {
      if (i + 1 >= argc) {
        throw std::invalid_argument(std::string("Missing value for ") + flag);
      }
      return argv[++i];
    };
    if (arg == "--working-set-mb") {
      cfg.working_set_mb = std::stoull(need_val("--working-set-mb"));
    } else if (arg == "--workload") {
      cfg.workload = parse_workload(need_val("--workload"));
    } else if (arg == "--pattern") {
      cfg.pattern = uzswap::bench::parse_pattern(need_val("--pattern"));
    } else if (arg == "--threads") {
      cfg.threads = std::stoull(need_val("--threads"));
    } else if (arg == "--warmup-ops") {
      cfg.warmup_ops = std::stoull(need_val("--warmup-ops"));
      cfg.warmup_ops_set = true;
    } else if (arg == "--ops") {
      cfg.ops = std::stoull(need_val("--ops"));
    } else if (arg == "--zipf-alpha") {
      cfg.zipf_alpha = std::stod(need_val("--zipf-alpha"));
    } else if (arg == "--write-ratio") {
      cfg.write_ratio = std::stod(need_val("--write-ratio"));
      write_ratio_set = true;
    } else if (arg == "--seed") {
      cfg.seed = std::stoull(need_val("--seed"));
    } else if (arg == "--no-verify") {
      cfg.verify = false;
    } else if (arg == "-h" || arg == "--help") {
      print_usage(argv[0]);
      std::exit(0);
    } else {
      throw std::invalid_argument("Unknown argument: " + arg);
    }
  }
  if (!write_ratio_set && cfg.workload == Workload::kSeqRead) {
    cfg.write_ratio = 0.0;
  }
  if (cfg.threads == 0) cfg.threads = 1;
  return cfg;
}

constexpr std::size_t kStripeLocks = 1024;
constexpr uint64_t kStreamPageRng = 1;
constexpr uint64_t kStreamRwRng = 2;
constexpr uint64_t kStreamZipfRng = 3;
constexpr uint64_t kStreamPermSeed = 4;

}  // namespace

int main(int argc, char** argv) {
  BenchConfig cfg;
  try {
    cfg = parse_args(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    print_usage(argv[0]);
    return 2;
  }

  const std::size_t total_bytes = cfg.working_set_mb * 1024ULL * 1024ULL;
  std::unique_ptr<uzswap::IMemoryRegion> region = std::make_unique<uzswap::MmapRegion>(total_bytes);
  const std::size_t num_pages = region->num_pages();
  if (!cfg.warmup_ops_set) {
    cfg.warmup_ops = num_pages;  // Default: 1 full pass to enter steady state
  }

  // Phase 1: Sequentially populate all pages so physical allocation & initial eviction occur.
  const auto init_t0 = Clock::now();
  for (std::size_t p = 0; p < num_pages; ++p) {
    uzswap::bench::fill_page(region->page_ptr(p), p, cfg.pattern, cfg.seed);
  }
  const auto init_t1 = Clock::now();
  const double init_ms = std::chrono::duration<double, std::milli>(init_t1 - init_t0).count();

  // Phase 2 (Warmup) + Phase 3 (Synchronized Steady-State Measurement).
  // Thread creation, Zipf zeta precomputation, and warmup are strictly excluded from timing.
  const bool need_locks = (cfg.threads > 1 && cfg.write_ratio > 0.0);
  std::vector<std::mutex> stripe_locks(need_locks ? kStripeLocks : 0);
  std::vector<uzswap::bench::LatencyHistogram> hists(cfg.threads);
  std::atomic<uint64_t> checksum_errors{0};
  std::atomic<uint64_t> reads_done{0};
  std::atomic<uint64_t> writes_done{0};

  // Shared permuter seed across all threads so hot Zipf ranks map to the same hot pages.
  const uint64_t shared_perm_seed = uzswap::bench::derive_seed(cfg.seed, 0, kStreamPermSeed);

  Barrier init_barrier(cfg.threads + 1);
  Barrier measure_start_barrier(cfg.threads + 1);
  Barrier measure_end_barrier(cfg.threads + 1);

  auto worker_fn = [&](std::size_t tid) {
    const std::size_t my_warmup =
        (cfg.warmup_ops / cfg.threads) + (tid < (cfg.warmup_ops % cfg.threads) ? 1 : 0);
    const std::size_t my_ops =
        (cfg.ops / cfg.threads) + (tid < (cfg.ops % cfg.threads) ? 1 : 0);

    // Strictly independent PRNG streams for page selection vs read/write decision.
    std::mt19937_64 page_rng(uzswap::bench::derive_seed(cfg.seed, tid + 1, kStreamPageRng));
    std::mt19937_64 rw_rng(uzswap::bench::derive_seed(cfg.seed, tid + 1, kStreamRwRng));
    std::uniform_int_distribution<std::size_t> uniform_page(0, num_pages - 1);
    std::uniform_real_distribution<double> prob_dist(0.0, 1.0);

    std::unique_ptr<uzswap::bench::ZipfGenerator> zipf;
    if (cfg.workload == Workload::kRandZipf || cfg.workload == Workload::kMtZipf) {
      zipf = std::make_unique<uzswap::bench::ZipfGenerator>(
          num_pages, cfg.zipf_alpha,
          uzswap::bench::derive_seed(cfg.seed, tid + 1, kStreamZipfRng), shared_perm_seed);
    }

    std::size_t seq_cursor = (tid * (num_pages / cfg.threads)) % num_pages;

    auto next_page = [&]() -> std::size_t {
      switch (cfg.workload) {
        case Workload::kSeqRead:
        case Workload::kSeqRw: {
          std::size_t p = seq_cursor;
          seq_cursor = (seq_cursor + 1 == num_pages) ? 0 : (seq_cursor + 1);
          return p;
        }
        case Workload::kRandUniform:
          return uniform_page(page_rng);
        case Workload::kRandZipf:
        case Workload::kMtZipf:
          return zipf->next();
      }
      return 0;
    };

    auto run_one_op = [&](bool record_stats, uzswap::bench::LatencyHistogram* hist,
                          uint64_t& loc_reads, uint64_t& loc_writes, uint64_t& loc_errors) {
      const std::size_t page_id = next_page();
      const bool is_write =
          (cfg.write_ratio > 0.0) &&
          (cfg.write_ratio >= 1.0 || prob_dist(rw_rng) < cfg.write_ratio);

      const auto op_t0 = record_stats ? Clock::now() : Clock::time_point{};
      std::unique_lock<std::mutex> lk;
      if (need_locks) {
        lk = std::unique_lock<std::mutex>(stripe_locks[page_id & (kStripeLocks - 1)]);
      }

      uint8_t* ptr = region->page_ptr(page_id);
      if (cfg.verify) {
        if (!uzswap::bench::verify_page(ptr, page_id)) {
          ++loc_errors;
        }
      } else {
        volatile uint8_t sink = ptr[0];
        (void)sink;
      }

      if (is_write) {
        uzswap::bench::mutate_page(ptr, page_id);
        if (record_stats) ++loc_writes;
      } else {
        if (record_stats) ++loc_reads;
      }

      if (lk.owns_lock()) lk.unlock();
      if (record_stats) {
        const auto op_t1 = Clock::now();
        const uint64_t ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(op_t1 - op_t0).count());
        hist->record_ns(ns);
      }
    };

    // Signal ready after thread & Zipf initialization.
    init_barrier.arrive_and_wait();

    // Untimed warmup phase to reach steady-state page residency & LRU ordering.
    uint64_t dummy_r = 0, dummy_w = 0, warmup_err = 0;
    for (std::size_t i = 0; i < my_warmup; ++i) {
      run_one_op(false, nullptr, dummy_r, dummy_w, warmup_err);
    }
    checksum_errors.fetch_add(warmup_err, std::memory_order_relaxed);

    // Wait for all threads to finish warmup before starting timed measurement.
    measure_start_barrier.arrive_and_wait();

    auto& hist = hists[tid];
    uint64_t local_reads = 0;
    uint64_t local_writes = 0;
    uint64_t local_errors = 0;
    for (std::size_t i = 0; i < my_ops; ++i) {
      run_one_op(true, &hist, local_reads, local_writes, local_errors);
    }

    reads_done.fetch_add(local_reads, std::memory_order_relaxed);
    writes_done.fetch_add(local_writes, std::memory_order_relaxed);
    checksum_errors.fetch_add(local_errors, std::memory_order_relaxed);

    measure_end_barrier.arrive_and_wait();
  };

  std::vector<std::thread> pool;
  pool.reserve(cfg.threads);
  for (std::size_t t = 0; t < cfg.threads; ++t) {
    pool.emplace_back(worker_fn, t);
  }

  // Wait for all threads to finish RNG/Zipf setup.
  init_barrier.arrive_and_wait();
  const auto warmup_t0 = Clock::now();

  // Wait for all threads to finish warmup, then start steady-state timing.
  measure_start_barrier.arrive_and_wait();
  const auto warmup_t1 = Clock::now();
  const double warmup_ms =
      std::chrono::duration<double, std::milli>(warmup_t1 - warmup_t0).count();

  rusage ru_before{}, ru_after{};
  getrusage(RUSAGE_SELF, &ru_before);
  const auto t0 = Clock::now();

  measure_end_barrier.arrive_and_wait();
  const auto t1 = Clock::now();
  getrusage(RUSAGE_SELF, &ru_after);

  for (auto& th : pool) th.join();

  uzswap::bench::LatencyHistogram merged;
  for (const auto& h : hists) merged.merge(h);

  const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  const double elapsed_s = elapsed_ms / 1000.0;
  const double ops_per_sec = elapsed_s > 0.0 ? static_cast<double>(cfg.ops) / elapsed_s : 0.0;
  const double bandwidth_mb_s =
      (ops_per_sec * static_cast<double>(uzswap::kPageSize)) / (1024.0 * 1024.0);

  const long majflt = ru_after.ru_majflt - ru_before.ru_majflt;
  const long minflt = ru_after.ru_minflt - ru_before.ru_minflt;
  const double user_ms = timeval_to_ms(ru_after.ru_utime) - timeval_to_ms(ru_before.ru_utime);
  const double sys_ms = timeval_to_ms(ru_after.ru_stime) - timeval_to_ms(ru_before.ru_stime);

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"backend\": \"" << region->backend_name() << "\",\n"
            << "  \"working_set_mb\": " << cfg.working_set_mb << ",\n"
            << "  \"num_pages\": " << num_pages << ",\n"
            << "  \"workload\": \"" << workload_name(cfg.workload) << "\",\n"
            << "  \"pattern\": \"" << uzswap::bench::pattern_name(cfg.pattern) << "\",\n"
            << "  \"threads\": " << cfg.threads << ",\n"
            << "  \"warmup_ops\": " << cfg.warmup_ops << ",\n"
            << "  \"ops\": " << cfg.ops << ",\n"
            << "  \"reads\": " << reads_done.load() << ",\n"
            << "  \"writes\": " << writes_done.load() << ",\n"
            << "  \"write_ratio\": " << cfg.write_ratio << ",\n"
            << "  \"zipf_alpha\": " << cfg.zipf_alpha << ",\n"
            << "  \"seed\": " << cfg.seed << ",\n"
            << "  \"checksum_errors\": " << checksum_errors.load() << ",\n"
            << "  \"init_ms\": " << init_ms << ",\n"
            << "  \"warmup_ms\": " << warmup_ms << ",\n"
            << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
            << "  \"ops_per_sec\": " << ops_per_sec << ",\n"
            << "  \"bandwidth_mb_s\": " << bandwidth_mb_s << ",\n"
            << "  \"app_op_latency_us\": {\n"
            << "    \"mean\": " << merged.mean_us() << ",\n"
            << "    \"p50\": " << merged.percentile_us(0.50) << ",\n"
            << "    \"p90\": " << merged.percentile_us(0.90) << ",\n"
            << "    \"p99\": " << merged.percentile_us(0.99) << ",\n"
            << "    \"p999\": " << merged.percentile_us(0.999) << ",\n"
            << "    \"max\": " << merged.max_us() << "\n"
            << "  },\n"
            << "  \"rusage\": {\n"
            << "    \"majflt\": " << majflt << ",\n"
            << "    \"minflt\": " << minflt << ",\n"
            << "    \"user_ms\": " << user_ms << ",\n"
            << "    \"sys_ms\": " << sys_ms << ",\n"
            << "    \"maxrss_kb\": " << ru_after.ru_maxrss << "\n"
            << "  }\n"
            << "}\n";

  return checksum_errors.load() == 0 ? 0 : 1;
}
