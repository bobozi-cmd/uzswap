// uzswap_a6_bench: Exp A6 — Same-trace, same-total-RAM-budget (resident + compressed pool)
// comparison between kernel zswap_lz4 (via cgroup v2 memory.max) and userspace uffd
// (UFFDIO_COPY + LZ4 + madvise eviction) across chunk sizes (4KB..64KB) and access patterns
// (seq_scan, block_16k, rand_zipf).

#include <lz4.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "data_pattern.h"
#include "latency_histogram.h"
#include "sync_barrier.h"
#include "uffd_utils.h"
#include "uzswap/memory_region.h"
#include "zipf.h"

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::Barrier;
using uzswap::bench::DataPattern;
using uzswap::bench::LatencyHistogram;
using uzswap::bench::ZipfGenerator;
using uzswap::uffd::UffdFd;
using uzswap::uffd::now_ns;

struct A6Args {
  std::string backend = "uffd";       // kernel | uffd
  std::string workload = "seq_scan";  // seq_scan | block_16k | rand_zipf
  std::string wait = "blocking_poll"; // blocking_poll | busy_poll_pinned
  std::size_t working_set_mb = 256;
  std::size_t budget_mb = 160;        // total RAM budget (resident + compressed pool)
  std::size_t chunk_pages = 1;        // 1, 2, 4, 8, 16 (4KB..64KB)
  std::size_t warmup_ops = 65536;
  std::size_t ops = 131072;
  double write_ratio = 0.2;
  uint64_t seed = 43;
};

A6Args parse_args(int argc, char** argv) {
  A6Args a;
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    auto val = [&](const char* f) -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + f);
      return argv[++i];
    };
    if (k == "--backend") a.backend = val("--backend");
    else if (k == "--workload") a.workload = val("--workload");
    else if (k == "--wait") a.wait = val("--wait");
    else if (k == "--working-set-mb") a.working_set_mb = std::stoull(val("--working-set-mb"));
    else if (k == "--budget-mb") a.budget_mb = std::stoull(val("--budget-mb"));
    else if (k == "--chunk-pages") a.chunk_pages = std::stoull(val("--chunk-pages"));
    else if (k == "--warmup-ops") a.warmup_ops = std::stoull(val("--warmup-ops"));
    else if (k == "--ops") a.ops = std::stoull(val("--ops"));
    else if (k == "--write-ratio") a.write_ratio = std::stod(val("--write-ratio"));
    else if (k == "--seed") a.seed = std::stoull(val("--seed"));
    else if (k == "-h" || k == "--help") {
      std::cerr << "Usage: " << argv[0] << " --backend kernel|uffd --workload seq_scan|block_16k|rand_zipf [options]\n";
      std::exit(0);
    } else {
      throw std::invalid_argument("Unknown flag: " + k);
    }
  }
  return a;
}

struct TraceOp {
  uint32_t page_id;
  uint8_t is_write;
};

std::vector<TraceOp> build_trace(const A6Args& args, std::size_t num_pages, std::size_t total_ops) {
  std::vector<TraceOp> trace;
  trace.reserve(total_ops);

  std::mt19937_64 rw_rng(uzswap::bench::derive_seed(args.seed, 1, 2));
  std::uniform_real_distribution<double> prob(0.0, 1.0);

  if (args.workload == "seq_scan") {
    for (std::size_t i = 0; i < total_ops; ++i) {
      trace.push_back({static_cast<uint32_t>(i % num_pages),
                       static_cast<uint8_t>(prob(rw_rng) < args.write_ratio ? 1 : 0)});
    }
  } else if (args.workload == "block_16k") {
    // Random 16 KiB-aligned blocks (4 consecutive pages per block)
    constexpr std::size_t kBlockPages = 4;
    const std::size_t num_blocks = num_pages / kBlockPages;
    std::mt19937_64 blk_rng(uzswap::bench::derive_seed(args.seed, 2, 5));
    std::uniform_int_distribution<std::size_t> blk_dist(0, num_blocks - 1);
    std::size_t cur_blk = blk_dist(blk_rng);
    std::size_t off = 0;
    for (std::size_t i = 0; i < total_ops; ++i) {
      const std::size_t p = cur_blk * kBlockPages + off;
      trace.push_back({static_cast<uint32_t>(p),
                       static_cast<uint8_t>(prob(rw_rng) < args.write_ratio ? 1 : 0)});
      if (++off == kBlockPages) {
        off = 0;
        cur_blk = blk_dist(blk_rng);
      }
    }
  } else if (args.workload == "rand_zipf") {
    const uint64_t perm_seed = uzswap::bench::derive_seed(args.seed, 0, 4);
    ZipfGenerator zipf(num_pages, 0.99, uzswap::bench::derive_seed(args.seed, 1, 3), perm_seed);
    for (std::size_t i = 0; i < total_ops; ++i) {
      trace.push_back({static_cast<uint32_t>(zipf.next()),
                       static_cast<uint8_t>(prob(rw_rng) < args.write_ratio ? 1 : 0)});
    }
  } else {
    throw std::invalid_argument("Unknown workload: " + args.workload);
  }
  return trace;
}

double timeval_to_ms(const timeval& tv) noexcept {
  return static_cast<double>(tv.tv_sec) * 1000.0 + static_cast<double>(tv.tv_usec) / 1000.0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const A6Args args = parse_args(argc, argv);
    const std::size_t ws_bytes = args.working_set_mb * 1024ULL * 1024ULL;
    const std::size_t num_pages = ws_bytes / kPageSize;
    if (num_pages % args.chunk_pages != 0) {
      throw std::invalid_argument("num_pages must be divisible by chunk_pages");
    }

    const std::size_t total_trace_ops = args.warmup_ops + args.ops;
    const std::vector<TraceOp> trace = build_trace(args, num_pages, total_trace_ops);

    MmapRegion region(ws_bytes);
    for (std::size_t p = 0; p < num_pages; ++p) {
      uzswap::bench::fill_page(region.page_ptr(p), p, DataPattern::kHigh, args.seed);
    }

    std::atomic<bool> stop_handler{false};
    std::atomic<bool> in_measure{false};
    std::atomic<uint64_t> faults_in{0};
    std::atomic<uint64_t> evicts_out{0};
    std::atomic<uint64_t> used_pages_on_evict{0};
    std::atomic<uint64_t> total_pages_evicted{0};
    std::atomic<uint64_t> final_resident_bytes{0};
    std::atomic<uint64_t> final_pool_bytes{0};
    std::atomic<uint64_t> final_raw_compressed_bytes{0};
    std::atomic<uint64_t> handler_errors{0};

    std::vector<std::atomic<uint8_t>> page_touched(num_pages);
    for (std::size_t p = 0; p < num_pages; ++p) page_touched[p].store(0, std::memory_order_relaxed);

    std::unique_ptr<UffdFd> uffd;
    std::thread handler;

    if (args.backend == "uffd") {
      const std::size_t chunk_pages = args.chunk_pages;
      const std::size_t chunk_bytes = chunk_pages * kPageSize;
      const std::size_t num_chunks = num_pages / chunk_pages;
      const std::size_t budget_bytes = args.budget_mb * 1024ULL * 1024ULL;
      const int comp_bound = LZ4_compressBound(static_cast<int>(chunk_bytes));

      std::vector<std::vector<char>> pool(num_chunks);
      std::vector<uint8_t> resident(num_chunks, 1);
      std::deque<std::size_t> fifo;
      std::size_t res_bytes = ws_bytes;
      std::size_t pool_bytes = 0;
      std::size_t raw_comp_bytes = 0;

      // Initial eviction down to budget_bytes before registering/running
      for (std::size_t c = 0; c < num_chunks; ++c) fifo.push_back(c);
      while (res_bytes + pool_bytes > budget_bytes && !fifo.empty()) {
        std::size_t v = fifo.front();
        fifo.pop_front();
        pool[v].resize(static_cast<std::size_t>(comp_bound));
        int n = LZ4_compress_default(
            reinterpret_cast<const char*>(region.page_ptr(v * chunk_pages)),
            pool[v].data(), static_cast<int>(chunk_bytes), comp_bound);
        if (n <= 0) throw std::runtime_error("Initial LZ4_compress_default failed");
        pool[v].resize(static_cast<std::size_t>(n));
        if (::madvise(region.page_ptr(v * chunk_pages), chunk_bytes, MADV_DONTNEED) != 0) {
          throw std::runtime_error("Initial madvise failed");
        }
        resident[v] = 0;
        res_bytes -= chunk_bytes;
        pool_bytes += static_cast<std::size_t>(n);
        raw_comp_bytes += chunk_bytes;
      }

      uffd = std::make_unique<UffdFd>(O_CLOEXEC | O_NONBLOCK, 0);
      uffd->register_range(region.data(), ws_bytes, UFFDIO_REGISTER_MODE_MISSING);

      const auto dst_base = reinterpret_cast<uintptr_t>(region.data());
      const auto dst_end = dst_base + ws_bytes;
      Barrier ready(2);

      handler = std::thread([&, chunk_pages, chunk_bytes, budget_bytes, comp_bound,
                             pool = std::move(pool), resident = std::move(resident),
                             fifo = std::move(fifo), res_bytes, pool_bytes, raw_comp_bytes]() mutable {
        if (args.wait == "busy_poll_pinned") {
          uzswap::uffd::pin_current_thread_to_cpu(1);
        }
        MmapRegion decomp_buf(chunk_bytes);
        for (std::size_t p = 0; p < chunk_pages; ++p) decomp_buf.page_ptr(p)[0] = 0;

        ready.arrive_and_wait();

        uffd_msg msg{};
        while (!stop_handler.load(std::memory_order_relaxed)) {
          ssize_t n = ::read(uffd->fd(), &msg, sizeof(msg));
          if (n != static_cast<ssize_t>(sizeof(msg))) {
            if (args.wait != "busy_poll_pinned") {
              pollfd pfd{uffd->fd(), POLLIN, 0};
              ::poll(&pfd, 1, 10);
            }
            continue;
          }

          const uintptr_t fault_addr = msg.arg.pagefault.address;
          if (fault_addr < dst_base || fault_addr >= dst_end) {
            handler_errors.fetch_add(1, std::memory_order_relaxed);
            std::abort();
          }
          const std::size_t chunk_idx = (fault_addr - dst_base) / chunk_bytes;

          // 1. Decompress target chunk into resident staging buffer
          const auto& cbuf = pool[chunk_idx];
          int out_n = LZ4_decompress_safe(
              cbuf.data(), static_cast<char*>(decomp_buf.data()),
              static_cast<int>(cbuf.size()), static_cast<int>(chunk_bytes));
          if (out_n != static_cast<int>(chunk_bytes)) {
            handler_errors.fetch_add(1, std::memory_order_relaxed);
            std::abort();
          }

          const std::size_t freed_pool = cbuf.size();
          pool[chunk_idx].clear();
          pool_bytes -= freed_pool;
          raw_comp_bytes -= chunk_bytes;

          // 2. Race-free synchronous eviction BEFORE waking the faulting app thread
          const bool measuring = in_measure.load(std::memory_order_relaxed);
          while (res_bytes + chunk_bytes + pool_bytes > budget_bytes && !fifo.empty()) {
            std::size_t v = fifo.front();
            fifo.pop_front();
            if (v == chunk_idx || !resident[v]) continue;

            if (measuring) {
              uint64_t used = 0;
              for (std::size_t k = 0; k < chunk_pages; ++k) {
                if (page_touched[v * chunk_pages + k].load(std::memory_order_relaxed) != 0) {
                  ++used;
                }
              }
              used_pages_on_evict.fetch_add(used, std::memory_order_relaxed);
              total_pages_evicted.fetch_add(chunk_pages, std::memory_order_relaxed);
              evicts_out.fetch_add(1, std::memory_order_relaxed);
            }

            pool[v].resize(static_cast<std::size_t>(comp_bound));
            int cn = LZ4_compress_default(
                reinterpret_cast<const char*>(region.page_ptr(v * chunk_pages)),
                pool[v].data(), static_cast<int>(chunk_bytes), comp_bound);
            if (cn <= 0) {
              handler_errors.fetch_add(1, std::memory_order_relaxed);
              std::abort();
            }
            pool[v].resize(static_cast<std::size_t>(cn));
            if (::madvise(region.page_ptr(v * chunk_pages), chunk_bytes, MADV_DONTNEED) != 0) {
              handler_errors.fetch_add(1, std::memory_order_relaxed);
              std::abort();
            }
            resident[v] = 0;
            res_bytes -= chunk_bytes;
            pool_bytes += static_cast<std::size_t>(cn);
            raw_comp_bytes += chunk_bytes;
          }

          // Clear touched bitmap for newly restored chunk before waking app thread
          for (std::size_t k = 0; k < chunk_pages; ++k) {
            page_touched[chunk_idx * chunk_pages + k].store(0, std::memory_order_relaxed);
          }

          // 3. Resolve missing chunk via UFFDIO_COPY (wakes app thread)
          void* chunk_dst = region.page_ptr(chunk_idx * chunk_pages);
          auto r = uffd->copy_range(chunk_dst, decomp_buf.data(), chunk_bytes);
          if (r.rc != 0) {
            handler_errors.fetch_add(1, std::memory_order_relaxed);
            std::abort();
          }
          resident[chunk_idx] = 1;
          res_bytes += chunk_bytes;
          fifo.push_back(chunk_idx);
          if (measuring) {
            faults_in.fetch_add(1, std::memory_order_relaxed);
          }
        }

        final_resident_bytes.store(res_bytes, std::memory_order_relaxed);
        final_pool_bytes.store(pool_bytes, std::memory_order_relaxed);
        final_raw_compressed_bytes.store(raw_comp_bytes, std::memory_order_relaxed);
      });

      if (args.wait == "busy_poll_pinned") {
        uzswap::uffd::pin_current_thread_to_cpu(0);
      }
      ready.arrive_and_wait();
    }

    uint64_t checksum_errors = 0;

    // Warmup phase (saturates budget / cgroup)
    for (std::size_t i = 0; i < args.warmup_ops; ++i) {
      const auto& op = trace[i];
      uint8_t* ptr = region.page_ptr(op.page_id);
      if (op.is_write) {
        uzswap::bench::mutate_page(ptr, op.page_id);
      } else {
        if (!uzswap::bench::verify_page(ptr, op.page_id)) ++checksum_errors;
      }
      page_touched[op.page_id].store(1, std::memory_order_relaxed);
    }

    // Measurement phase
    in_measure.store(true, std::memory_order_release);
    LatencyHistogram hist;
    rusage ru_b{}, ru_a{};
    getrusage(RUSAGE_SELF, &ru_b);
    const uint64_t t0 = now_ns();

    for (std::size_t i = args.warmup_ops; i < total_trace_ops; ++i) {
      const auto& op = trace[i];
      uint8_t* ptr = region.page_ptr(op.page_id);
      const uint64_t op_t0 = now_ns();
      if (op.is_write) {
        uzswap::bench::mutate_page(ptr, op.page_id);
      } else {
        if (!uzswap::bench::verify_page(ptr, op.page_id)) ++checksum_errors;
      }
      const uint64_t op_t1 = now_ns();
      hist.record_ns(op_t1 - op_t0);
      page_touched[op.page_id].store(1, std::memory_order_relaxed);
    }

    const uint64_t t1 = now_ns();
    getrusage(RUSAGE_SELF, &ru_a);
    in_measure.store(false, std::memory_order_release);

    if (args.backend == "uffd") {
      stop_handler.store(true, std::memory_order_relaxed);
      handler.join();
      checksum_errors += handler_errors.load();
    }

    const double elapsed_ms = static_cast<double>(t1 - t0) / 1e6;
    const double ops_per_sec =
        elapsed_ms > 0.0 ? (static_cast<double>(args.ops) / (elapsed_ms / 1000.0)) : 0.0;
    const double user_ms = timeval_to_ms(ru_a.ru_utime) - timeval_to_ms(ru_b.ru_utime);
    const double sys_ms = timeval_to_ms(ru_a.ru_stime) - timeval_to_ms(ru_b.ru_stime);
    const long majflt = ru_a.ru_majflt - ru_b.ru_majflt;
    const long minflt = ru_a.ru_minflt - ru_b.ru_minflt;

    const uint64_t ev_pages = total_pages_evicted.load();
    const uint64_t used_pages = used_pages_on_evict.load();
    const double chunk_util =
        ev_pages > 0 ? (static_cast<double>(used_pages) / static_cast<double>(ev_pages)) : 0.0;
    const uint64_t p_bytes = final_pool_bytes.load();
    const uint64_t raw_c_bytes = final_raw_compressed_bytes.load();
    const double pool_ratio =
        p_bytes > 0 ? (static_cast<double>(raw_c_bytes) / static_cast<double>(p_bytes)) : 0.0;

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "{\n"
              << "  \"exp\": \"a6\",\n"
              << "  \"backend\": \"" << args.backend << "\",\n"
              << "  \"workload\": \"" << args.workload << "\",\n"
              << "  \"wait\": \"" << (args.backend == "uffd" ? args.wait : "kernel") << "\",\n"
              << "  \"working_set_mb\": " << args.working_set_mb << ",\n"
              << "  \"budget_mb\": " << args.budget_mb << ",\n"
              << "  \"chunk_pages\": " << args.chunk_pages << ",\n"
              << "  \"warmup_ops\": " << args.warmup_ops << ",\n"
              << "  \"ops\": " << args.ops << ",\n"
              << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
              << "  \"ops_per_sec\": " << ops_per_sec << ",\n"
              << "  \"latency_us\": {\"p50\": " << hist.percentile_us(0.50)
              << ", \"p90\": " << hist.percentile_us(0.90)
              << ", \"p99\": " << hist.percentile_us(0.99)
              << ", \"mean\": " << hist.mean_us() << "},\n"
              << "  \"user_ms\": " << user_ms << ",\n"
              << "  \"sys_ms\": " << sys_ms << ",\n"
              << "  \"majflt\": " << majflt << ",\n"
              << "  \"minflt\": " << minflt << ",\n"
              << "  \"faults_in\": " << faults_in.load() << ",\n"
              << "  \"evicts_out\": " << evicts_out.load() << ",\n"
              << "  \"chunk_utilization\": " << chunk_util << ",\n"
              << "  \"final_resident_mb\": " << (static_cast<double>(final_resident_bytes.load()) / (1024.0 * 1024.0)) << ",\n"
              << "  \"final_pool_mb\": " << (static_cast<double>(p_bytes) / (1024.0 * 1024.0)) << ",\n"
              << "  \"pool_ratio\": " << pool_ratio << ",\n"
              << "  \"checksum_errors\": " << checksum_errors << "\n"
              << "}\n";
    return checksum_errors == 0 ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
