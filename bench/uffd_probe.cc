// uzswap_uffd_probe: Modular C++17 micro-benchmark suite dissecting userfaultfd
// overhead across all 5 orthogonal experiments (Exp A1 - Exp A5).
//
// Exp A1: Registration/unregistration latency & resident hot-path tax (MISSING / WP_ASYNC)
// Exp A2: Single-page fault 4-stage breakdown (T_notify / T_resolve / T_resume / T_total)
//         across ZEROPAGE / COPY / MOVE / SIGBUS x blocking_poll / hybrid_spin / busy_poll_pinned
// Exp A3: Multi-page chunk recovery amortization (1..16 pages) +/- real high (4.74x) LZ4
// Exp A4: madvise(MADV_DONTNEED) batch + multi-core TLB shootdown & PAGEMAP_SCAN WP_ASYNC scan
// Exp A5: Multi-threaded concurrent fault scaling (1/2/4/8T) across 4 handler topologies

#include <lz4.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <memory>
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

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::Barrier;
using uzswap::bench::DataPattern;
using uzswap::bench::LatencyHistogram;
using uzswap::bench::StartGate;
using uzswap::uffd::UffdFd;
using uzswap::uffd::now_ns;

struct ProbeArgs {
  std::string exp = "a2";
  std::string mode = "copy";             // a2/a3/a5: zeropage|copy|move|sigbus_copy|sigbus_move
  std::string wait = "blocking_poll";    // a2/a3: blocking_poll|hybrid_spin|busy_poll_pinned
  std::string topology = "single_fd_1h"; // a5: single_fd_1h|single_fd_nh|sharded_fd|sigbus
  std::size_t working_set_mb = 512;
  std::size_t samples = 4096;
  std::size_t chunk_pages = 1;
  std::size_t threads = 1;
  std::size_t batch_pages = 1;
  std::size_t dirty_pct = 50;
  bool with_lz4 = false;
  uint64_t seed = 42;
};

ProbeArgs parse_args(int argc, char** argv) {
  ProbeArgs a;
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    auto val = [&](const char* f) -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + f);
      return argv[++i];
    };
    if (k == "--exp") a.exp = val("--exp");
    else if (k == "--mode") a.mode = val("--mode");
    else if (k == "--wait") a.wait = val("--wait");
    else if (k == "--topology") a.topology = val("--topology");
    else if (k == "--working-set-mb") a.working_set_mb = std::stoull(val("--working-set-mb"));
    else if (k == "--samples") a.samples = std::stoull(val("--samples"));
    else if (k == "--chunk-pages") a.chunk_pages = std::stoull(val("--chunk-pages"));
    else if (k == "--threads") a.threads = std::stoull(val("--threads"));
    else if (k == "--batch-pages") a.batch_pages = std::stoull(val("--batch-pages"));
    else if (k == "--dirty-pct") a.dirty_pct = std::stoull(val("--dirty-pct"));
    else if (k == "--with-lz4") a.with_lz4 = (std::stoull(val("--with-lz4")) != 0);
    else if (k == "--seed") a.seed = std::stoull(val("--seed"));
    else if (k == "-h" || k == "--help") {
      std::cerr << "Usage: " << argv[0] << " --exp a1|a2|a3|a4|a5 [options]\n";
      std::exit(0);
    } else {
      throw std::invalid_argument("Unknown flag: " + k);
    }
  }
  return a;
}

// ============================================================================
// SIGBUS signal-safe global state (used only by Exp A2 sigbus_* and Exp A5 sigbus)
// ============================================================================
struct SigbusContext {
  int uffd = -1;
  uint8_t* dst_base = nullptr;
  std::size_t dst_len = 0;
  uint8_t* src_base = nullptr;  // 1-to-1 mapped by page_idx from dst_base
  bool use_move = false;
  std::atomic<uint64_t> last_enter_ns{0};
  std::atomic<uint64_t> last_exit_ns{0};
  std::atomic<uint64_t> handled{0};
  std::atomic<uint64_t> errors{0};
};

static SigbusContext g_sigbus;

void sigbus_handler(int /*sig*/, siginfo_t* si, void* /*ucontext*/) {
  const uint64_t t_enter = now_ns();
  g_sigbus.last_enter_ns.store(t_enter, std::memory_order_relaxed);

  auto addr = reinterpret_cast<uintptr_t>(si->si_addr);
  auto base = reinterpret_cast<uintptr_t>(g_sigbus.dst_base);
  if (addr < base || addr >= base + g_sigbus.dst_len) {
    g_sigbus.errors.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const std::size_t page_idx = (addr - base) / kPageSize;
  void* dst_page = g_sigbus.dst_base + page_idx * kPageSize;
  void* src_page = g_sigbus.src_base + page_idx * kPageSize;

  int rc = 0;
  if (g_sigbus.use_move) {
    uffdio_move m{};
    m.dst = reinterpret_cast<uint64_t>(dst_page);
    m.src = reinterpret_cast<uint64_t>(src_page);
    m.len = kPageSize;
    rc = ::ioctl(g_sigbus.uffd, UFFDIO_MOVE, &m);
  } else {
    uffdio_copy c{};
    c.dst = reinterpret_cast<uint64_t>(dst_page);
    c.src = reinterpret_cast<uint64_t>(src_page);
    c.len = kPageSize;
    rc = ::ioctl(g_sigbus.uffd, UFFDIO_COPY, &c);
  }
  if (rc != 0 && errno != EEXIST) {
    g_sigbus.errors.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_sigbus.handled.fetch_add(1, std::memory_order_relaxed);
  }
  g_sigbus.last_exit_ns.store(now_ns(), std::memory_order_relaxed);
}

// ============================================================================
// Exp A1: Registration/Unregistration & Resident Hot-Path Tax
// ============================================================================
int run_exp_a1(const ProbeArgs& args) {
  const std::size_t total_bytes = args.working_set_mb * 1024ULL * 1024ULL;
  const std::size_t num_pages = total_bytes / kPageSize;

  // 1. Registration / Unregistration cost: 1 x 512 MiB vs 128 x 4 MiB
  double single_reg_us = 0.0, single_unreg_us = 0.0;
  double multi_reg_us = 0.0, multi_unreg_us = 0.0;
  {
    MmapRegion reg_mem(total_bytes);
    UffdFd uffd(O_CLOEXEC | O_NONBLOCK, 0);
    uint64_t t0 = now_ns();
    uffd.register_range(reg_mem.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);
    uint64_t t1 = now_ns();
    uffd.unregister_range(reg_mem.data(), total_bytes);
    uint64_t t2 = now_ns();
    single_reg_us = static_cast<double>(t1 - t0) / 1000.0;
    single_unreg_us = static_cast<double>(t2 - t1) / 1000.0;

    constexpr std::size_t kSegments = 128;
    const std::size_t seg_bytes = total_bytes / kSegments;
    uint64_t m0 = now_ns();
    for (std::size_t i = 0; i < kSegments; ++i) {
      uffd.register_range(static_cast<uint8_t*>(reg_mem.data()) + i * seg_bytes, seg_bytes,
                          UFFDIO_REGISTER_MODE_MISSING);
    }
    uint64_t m1 = now_ns();
    for (std::size_t i = 0; i < kSegments; ++i) {
      uffd.unregister_range(static_cast<uint8_t*>(reg_mem.data()) + i * seg_bytes, seg_bytes);
    }
    uint64_t m2 = now_ns();
    multi_reg_us = static_cast<double>(m1 - m0) / 1000.0;
    multi_unreg_us = static_cast<double>(m2 - m1) / 1000.0;
  }

  // 2. Resident hot-path read/write comparison (plain mmap vs uffd MISSING vs uffd WP_ASYNC)
  struct HotPathResult {
    std::string variant;
    double read_ops_s = 0.0;
    double read_p50_us = 0.0;
    double read_p99_us = 0.0;
    double first_write_ops_s = 0.0;
    double first_write_p50_us = 0.0;
    double first_write_p99_us = 0.0;
    double steady_write_ops_s = 0.0;
    double steady_write_p50_us = 0.0;
    double steady_write_p99_us = 0.0;
    long majflt = 0;
    uint64_t errors = 0;
  };

  auto bench_hotpath = [&](const std::string& variant) -> HotPathResult {
    MmapRegion region(total_bytes);
    for (std::size_t p = 0; p < num_pages; ++p) {
      uzswap::bench::fill_page(region.page_ptr(p), p, DataPattern::kHigh, args.seed);
    }

    std::unique_ptr<UffdFd> uffd;
    if (variant == "uffd_missing") {
      uffd = std::make_unique<UffdFd>(O_CLOEXEC | O_NONBLOCK, 0);
      uffd->register_range(region.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);
    } else if (variant == "uffd_wp_async") {
      uffd = std::make_unique<UffdFd>(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_WP_ASYNC);
      uffd->register_range(region.data(), total_bytes,
                           UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP);
      uffd->writeprotect(region.data(), total_bytes, true);
    }

    const std::size_t resident = uzswap::uffd::count_resident_pages(region.data(), total_bytes);
    if (resident != num_pages) {
      throw std::runtime_error("Exp A1 requires 100% resident pages");
    }

    HotPathResult res;
    res.variant = variant;

    rusage ru_b{}, ru_a{};
    getrusage(RUSAGE_SELF, &ru_b);

    // Pure resident read pass
    LatencyHistogram read_h;
    const uint64_t r0 = now_ns();
    for (std::size_t p = 0; p < num_pages; ++p) {
      const uint64_t t0 = now_ns();
      if (!uzswap::bench::verify_page(region.page_ptr(p), p)) ++res.errors;
      read_h.record_ns(now_ns() - t0);
    }
    const uint64_t r1 = now_ns();
    res.read_ops_s = static_cast<double>(num_pages) / (static_cast<double>(r1 - r0) / 1e9);
    res.read_p50_us = read_h.percentile_us(0.50);
    res.read_p99_us = read_h.percentile_us(0.99);

    // First write pass (triggers WP_ASYNC fault-clear on uffd_wp_async)
    LatencyHistogram fw_h;
    const uint64_t fw0 = now_ns();
    for (std::size_t p = 0; p < num_pages; ++p) {
      const uint64_t t0 = now_ns();
      uzswap::bench::mutate_page(region.page_ptr(p), p);
      fw_h.record_ns(now_ns() - t0);
    }
    const uint64_t fw1 = now_ns();
    res.first_write_ops_s =
        static_cast<double>(num_pages) / (static_cast<double>(fw1 - fw0) / 1e9);
    res.first_write_p50_us = fw_h.percentile_us(0.50);
    res.first_write_p99_us = fw_h.percentile_us(0.99);

    // Second (steady-state) write pass (WP already cleared)
    LatencyHistogram sw_h;
    const uint64_t sw0 = now_ns();
    for (std::size_t p = 0; p < num_pages; ++p) {
      const uint64_t t0 = now_ns();
      uzswap::bench::mutate_page(region.page_ptr(p), p);
      sw_h.record_ns(now_ns() - t0);
    }
    const uint64_t sw1 = now_ns();
    res.steady_write_ops_s =
        static_cast<double>(num_pages) / (static_cast<double>(sw1 - sw0) / 1e9);
    res.steady_write_p50_us = sw_h.percentile_us(0.50);
    res.steady_write_p99_us = sw_h.percentile_us(0.99);

    getrusage(RUSAGE_SELF, &ru_a);
    res.majflt = ru_a.ru_majflt - ru_b.ru_majflt;
    return res;
  };

  auto r_plain = bench_hotpath("mmap_plain");
  auto r_miss = bench_hotpath("uffd_missing");
  auto r_wp = bench_hotpath("uffd_wp_async");

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a1\",\n"
            << "  \"working_set_mb\": " << args.working_set_mb << ",\n"
            << "  \"num_pages\": " << num_pages << ",\n"
            << "  \"registration_us\": {\n"
            << "    \"single_512m_register\": " << single_reg_us << ",\n"
            << "    \"single_512m_unregister\": " << single_unreg_us << ",\n"
            << "    \"multi_128x4m_register\": " << multi_reg_us << ",\n"
            << "    \"multi_128x4m_unregister\": " << multi_unreg_us << "\n"
            << "  },\n"
            << "  \"hot_path\": [\n";
  const HotPathResult* arr[3] = {&r_plain, &r_miss, &r_wp};
  for (int i = 0; i < 3; ++i) {
    const auto& x = *arr[i];
    std::cout << "    {\"variant\": \"" << x.variant << "\", "
              << "\"read_ops_s\": " << x.read_ops_s << ", "
              << "\"read_p50_us\": " << x.read_p50_us << ", "
              << "\"read_p99_us\": " << x.read_p99_us << ", "
              << "\"first_write_ops_s\": " << x.first_write_ops_s << ", "
              << "\"first_write_p50_us\": " << x.first_write_p50_us << ", "
              << "\"first_write_p99_us\": " << x.first_write_p99_us << ", "
              << "\"steady_write_ops_s\": " << x.steady_write_ops_s << ", "
              << "\"steady_write_p50_us\": " << x.steady_write_p50_us << ", "
              << "\"steady_write_p99_us\": " << x.steady_write_p99_us << ", "
              << "\"majflt\": " << x.majflt << ", "
              << "\"checksum_errors\": " << x.errors << "}"
              << (i < 2 ? "," : "") << "\n";
  }
  std::cout << "  ]\n}\n";
  return (r_plain.errors + r_miss.errors + r_wp.errors) == 0 ? 0 : 1;
}

// ============================================================================
// Exp A2: Single-Page Fault 4-Stage Breakdown (T_notify / T_resolve / T_resume)
// ============================================================================
int run_exp_a2(const ProbeArgs& args) {
  const std::size_t samples = args.samples;
  const std::size_t region_bytes = samples * kPageSize;
  const bool is_sigbus = (args.mode == "sigbus_copy" || args.mode == "sigbus_move");
  const bool use_move = (args.mode == "move" || args.mode == "sigbus_move");
  const bool use_zero = (args.mode == "zeropage");

  MmapRegion dst(region_bytes);
  MmapRegion src(region_bytes);
  // Pre-populate source pages so UFFDIO_MOVE has real anonymous pages with valid checksums
  for (std::size_t i = 0; i < samples; ++i) {
    uzswap::bench::fill_page(src.page_ptr(i), i, DataPattern::kHigh, args.seed);
  }
  // Ensure dst is completely non-resident
  if (::madvise(dst.data(), region_bytes, MADV_DONTNEED) != 0) {
    throw std::runtime_error("madvise(MADV_DONTNEED) failed");
  }
  if (uzswap::uffd::count_resident_pages(dst.data(), region_bytes) != 0) {
    throw std::runtime_error("dst region not fully evicted before Exp A2");
  }

  LatencyHistogram h_total, h_notify, h_resolve, h_resume;
  uint64_t checksum_errors = 0;

  if (is_sigbus) {
    uint64_t feats = UFFD_FEATURE_SIGBUS | (use_move ? UFFD_FEATURE_MOVE : 0);
    UffdFd uffd(O_CLOEXEC | O_NONBLOCK, feats);
    uffd.register_range(dst.data(), region_bytes, UFFDIO_REGISTER_MODE_MISSING);

    g_sigbus.uffd = uffd.fd();
    g_sigbus.dst_base = static_cast<uint8_t*>(dst.data());
    g_sigbus.dst_len = region_bytes;
    g_sigbus.src_base = static_cast<uint8_t*>(src.data());
    g_sigbus.use_move = use_move;
    g_sigbus.handled.store(0);
    g_sigbus.errors.store(0);

    struct sigaction sa{}, old_sa{};
    sa.sa_sigaction = sigbus_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (::sigaction(SIGBUS, &sa, &old_sa) != 0) {
      throw std::runtime_error("sigaction(SIGBUS) failed");
    }

    uzswap::uffd::pin_current_thread_to_cpu(0);

    for (std::size_t i = 0; i < samples; ++i) {
      uint8_t* ptr = dst.page_ptr(i);
      const uint64_t t0 = now_ns();
      volatile uint8_t first_byte = ptr[0];  // Triggers SIGBUS
      (void)first_byte;
      const uint64_t t3 = now_ns();

      const uint64_t t1 = g_sigbus.last_enter_ns.load(std::memory_order_relaxed);
      const uint64_t t2 = g_sigbus.last_exit_ns.load(std::memory_order_relaxed);

      h_total.record_ns(t3 - t0);
      if (t1 >= t0) h_notify.record_ns(t1 - t0);
      if (t2 >= t1) h_resolve.record_ns(t2 - t1);
      if (t3 >= t2) h_resume.record_ns(t3 - t2);

      if (!uzswap::bench::verify_page(ptr, i)) ++checksum_errors;
    }

    ::sigaction(SIGBUS, &old_sa, nullptr);
    checksum_errors += g_sigbus.errors.load();
  } else {
    uint64_t feats = use_move ? UFFD_FEATURE_MOVE : 0;
    // Always open userfaultfd with O_NONBLOCK: Linux userfaultfd_poll() returns
    // EPOLLERR when O_NONBLOCK is not set!
    UffdFd uffd(O_CLOEXEC | O_NONBLOCK, feats);
    uffd.register_range(dst.data(), region_bytes, UFFDIO_REGISTER_MODE_MISSING);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> last_t1{0};
    std::atomic<uint64_t> last_t2{0};
    std::atomic<uint64_t> last_seq{0};
    std::atomic<uint64_t> handler_errors{0};
    Barrier ready_barrier(2);

    std::thread handler([&] {
      if (args.wait == "busy_poll_pinned") {
        uzswap::uffd::pin_current_thread_to_cpu(1);
      }
      ready_barrier.arrive_and_wait();

      uffd_msg msg{};
      uint64_t seq = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        ssize_t n = -1;
        if (args.wait == "blocking_poll") {
          pollfd pfd{uffd.fd(), POLLIN, 0};
          int pr = ::poll(&pfd, 1, 50);
          if (pr <= 0) continue;
          n = ::read(uffd.fd(), &msg, sizeof(msg));
        } else if (args.wait == "hybrid_spin") {
          const uint64_t spin_deadline = now_ns() + 100'000ULL;  // 100 us spin
          while (!stop.load(std::memory_order_relaxed)) {
            n = ::read(uffd.fd(), &msg, sizeof(msg));
            if (n > 0) break;
            if (now_ns() >= spin_deadline) {
              pollfd pfd{uffd.fd(), POLLIN, 0};
              int pr = ::poll(&pfd, 1, 50);
              if (pr > 0) n = ::read(uffd.fd(), &msg, sizeof(msg));
              break;
            }
          }
        } else {
          // busy_poll_pinned
          n = ::read(uffd.fd(), &msg, sizeof(msg));
          if (n <= 0) continue;
        }

        if (n != static_cast<ssize_t>(sizeof(msg))) continue;
        const uint64_t t1 = now_ns();
        const uintptr_t addr = msg.arg.pagefault.address & ~(kPageSize - 1);
        const std::size_t idx =
            (addr - reinterpret_cast<uintptr_t>(dst.data())) / kPageSize;
        int rc = 0;
        if (use_zero) {
          rc = uffd.zeropage_raw(reinterpret_cast<void*>(addr), kPageSize);
        } else if (use_move) {
          rc = uffd.move_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize);
        } else {
          rc = uffd.copy_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize);
        }
        const uint64_t t2 = now_ns();
        last_t1.store(t1, std::memory_order_relaxed);
        last_t2.store(t2, std::memory_order_relaxed);
        last_seq.store(++seq, std::memory_order_release);
        if (rc != 0) handler_errors.fetch_add(1, std::memory_order_relaxed);
      }
    });

    if (args.wait == "busy_poll_pinned") {
      uzswap::uffd::pin_current_thread_to_cpu(0);
    }
    ready_barrier.arrive_and_wait();

    for (std::size_t i = 0; i < samples; ++i) {
      uint8_t* ptr = dst.page_ptr(i);
      const uint64_t t0 = now_ns();
      volatile uint8_t b = ptr[0];
      (void)b;
      const uint64_t t3 = now_ns();

      // Wait for handler to publish t1/t2 for this fault (strictly after t3 is captured).
      while (last_seq.load(std::memory_order_acquire) < i + 1) {
      }
      const uint64_t t1 = last_t1.load(std::memory_order_relaxed);
      const uint64_t t2 = last_t2.load(std::memory_order_relaxed);

      h_total.record_ns(t3 - t0);
      h_notify.record_ns(t1 > t0 ? (t1 - t0) : 0);
      h_resolve.record_ns(t2 > t1 ? (t2 - t1) : 0);
      h_resume.record_ns(t3 > t2 ? (t3 - t2) : 0);

      if (!use_zero && !uzswap::bench::verify_page(ptr, i)) {
        ++checksum_errors;
      }
    }

    stop.store(true, std::memory_order_relaxed);
    handler.join();
    checksum_errors += handler_errors.load();
  }

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a2\",\n"
            << "  \"mode\": \"" << args.mode << "\",\n"
            << "  \"wait\": \"" << (is_sigbus ? "sigbus_inline" : args.wait) << "\",\n"
            << "  \"samples\": " << samples << ",\n"
            << "  \"checksum_errors\": " << checksum_errors << ",\n"
            << "  \"t_total_us\": {\"mean\": " << h_total.mean_us()
            << ", \"p50\": " << h_total.percentile_us(0.50)
            << ", \"p90\": " << h_total.percentile_us(0.90)
            << ", \"p99\": " << h_total.percentile_us(0.99) << "},\n"
            << "  \"t_notify_us\": {\"mean\": " << h_notify.mean_us()
            << ", \"p50\": " << h_notify.percentile_us(0.50)
            << ", \"p99\": " << h_notify.percentile_us(0.99) << "},\n"
            << "  \"t_resolve_us\": {\"mean\": " << h_resolve.mean_us()
            << ", \"p50\": " << h_resolve.percentile_us(0.50)
            << ", \"p99\": " << h_resolve.percentile_us(0.99) << "},\n"
            << "  \"t_resume_us\": {\"mean\": " << h_resume.mean_us()
            << ", \"p50\": " << h_resume.percentile_us(0.50)
            << ", \"p99\": " << h_resume.percentile_us(0.99) << "}\n"
            << "}\n";
  return checksum_errors == 0 ? 0 : 1;
}

// ============================================================================
// Exp A3: Multi-Page Chunk Batch Recovery & LZ4 Amortization Inflection Point
// ============================================================================
int run_exp_a3(const ProbeArgs& args) {
  const std::size_t chunk_pages = args.chunk_pages;
  const std::size_t chunk_bytes = chunk_pages * kPageSize;
  const std::size_t num_chunks = args.samples;
  const std::size_t total_pages = num_chunks * chunk_pages;
  const std::size_t total_bytes = total_pages * kPageSize;
  const bool use_move = (args.mode == "move");

  MmapRegion dst(total_bytes);
  MmapRegion src(total_bytes);
  for (std::size_t p = 0; p < total_pages; ++p) {
    uzswap::bench::fill_page(src.page_ptr(p), p, DataPattern::kHigh, args.seed);
  }

  // Optionally pre-compress each chunk with LZ4 to measure real chunk ratio & decompression cost.
  std::vector<std::vector<char>> compressed_chunks;
  double chunk_lz4_ratio = 1.0;
  if (args.with_lz4) {
    compressed_chunks.resize(num_chunks);
    const int bound = LZ4_compressBound(static_cast<int>(chunk_bytes));
    std::size_t total_comp = 0;
    for (std::size_t c = 0; c < num_chunks; ++c) {
      compressed_chunks[c].resize(static_cast<std::size_t>(bound));
      int n = LZ4_compress_default(
          reinterpret_cast<const char*>(src.page_ptr(c * chunk_pages)),
          compressed_chunks[c].data(), static_cast<int>(chunk_bytes), bound);
      if (n <= 0) throw std::runtime_error("LZ4_compress_default failed");
      compressed_chunks[c].resize(static_cast<std::size_t>(n));
      total_comp += static_cast<std::size_t>(n);
    }
    chunk_lz4_ratio = static_cast<double>(total_bytes) / static_cast<double>(total_comp);
  }

  if (::madvise(dst.data(), total_bytes, MADV_DONTNEED) != 0) {
    throw std::runtime_error("madvise failed in Exp A3");
  }

  // Staging buffer for LZ4 decompression (page-aligned anonymous memory for COPY/MOVE)
  MmapRegion decomp_buf(chunk_bytes);

  UffdFd uffd(O_CLOEXEC | O_NONBLOCK, use_move ? UFFD_FEATURE_MOVE : 0);
  uffd.register_range(dst.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);

  std::atomic<bool> stop{false};
  std::atomic<uint64_t> handler_errors{0};
  Barrier ready_barrier(2);

  std::thread handler([&] {
    if (args.wait == "busy_poll_pinned") {
      uzswap::uffd::pin_current_thread_to_cpu(1);
    }
    ready_barrier.arrive_and_wait();

    uffd_msg msg{};
    while (!stop.load(std::memory_order_relaxed)) {
      ssize_t n = ::read(uffd.fd(), &msg, sizeof(msg));
      if (n != static_cast<ssize_t>(sizeof(msg))) {
        if (args.wait != "busy_poll_pinned") {
          pollfd pfd{uffd.fd(), POLLIN, 0};
          ::poll(&pfd, 1, 10);
        }
        continue;
      }
      const uintptr_t fault_addr = msg.arg.pagefault.address;
      const std::size_t offset = fault_addr - reinterpret_cast<uintptr_t>(dst.data());
      const std::size_t chunk_idx = offset / chunk_bytes;
      void* chunk_dst = static_cast<uint8_t*>(dst.data()) + chunk_idx * chunk_bytes;
      void* chunk_src = static_cast<uint8_t*>(src.data()) + chunk_idx * chunk_bytes;

      if (args.with_lz4) {
        const auto& cbuf = compressed_chunks[chunk_idx];
        int out_n = LZ4_decompress_safe(
            cbuf.data(), static_cast<char*>(decomp_buf.data()),
            static_cast<int>(cbuf.size()), static_cast<int>(chunk_bytes));
        if (out_n != static_cast<int>(chunk_bytes)) {
          handler_errors.fetch_add(1, std::memory_order_relaxed);
        }
        chunk_src = decomp_buf.data();
      }

      int rc = use_move ? uffd.move_raw(chunk_dst, chunk_src, chunk_bytes)
                        : uffd.copy_raw(chunk_dst, chunk_src, chunk_bytes);
      if (rc != 0) handler_errors.fetch_add(1, std::memory_order_relaxed);
    }
  });

  if (args.wait == "busy_poll_pinned") {
    uzswap::uffd::pin_current_thread_to_cpu(0);
  }
  ready_barrier.arrive_and_wait();

  LatencyHistogram chunk_hist;
  uint64_t checksum_errors = 0;
  const uint64_t run_t0 = now_ns();
  for (std::size_t c = 0; c < num_chunks; ++c) {
    const uint64_t t0 = now_ns();
    // Touch first page of chunk -> triggers single uffd fault that restores all chunk_pages
    volatile uint8_t b = dst.page_ptr(c * chunk_pages)[0];
    (void)b;
    const uint64_t t1 = now_ns();
    chunk_hist.record_ns(t1 - t0);

    // Verify all pages in the restored chunk (untimed, or verify integrity)
    for (std::size_t k = 0; k < chunk_pages; ++k) {
      const std::size_t p = c * chunk_pages + k;
      if (!uzswap::bench::verify_page(dst.page_ptr(p), p)) ++checksum_errors;
    }
  }
  const uint64_t run_t1 = now_ns();

  stop.store(true, std::memory_order_relaxed);
  handler.join();
  checksum_errors += handler_errors.load();

  const double chunk_p50_us = chunk_hist.percentile_us(0.50);
  const double chunk_p99_us = chunk_hist.percentile_us(0.99);
  const double chunk_mean_us = chunk_hist.mean_us();
  const double per_page_p50_us = chunk_p50_us / static_cast<double>(chunk_pages);
  const double per_page_mean_us = chunk_mean_us / static_cast<double>(chunk_pages);
  const double bw_mb_s = (per_page_mean_us > 0.0)
                             ? ((static_cast<double>(kPageSize) / (per_page_mean_us * 1e-6)) /
                                (1024.0 * 1024.0))
                             : 0.0;

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a3\",\n"
            << "  \"mode\": \"" << args.mode << "\",\n"
            << "  \"wait\": \"" << args.wait << "\",\n"
            << "  \"chunk_pages\": " << chunk_pages << ",\n"
            << "  \"chunk_kb\": " << (chunk_bytes / 1024) << ",\n"
            << "  \"with_lz4\": " << (args.with_lz4 ? "true" : "false") << ",\n"
            << "  \"chunk_lz4_ratio\": " << chunk_lz4_ratio << ",\n"
            << "  \"num_chunks\": " << num_chunks << ",\n"
            << "  \"elapsed_ms\": " << (static_cast<double>(run_t1 - run_t0) / 1e6) << ",\n"
            << "  \"chunk_p50_us\": " << chunk_p50_us << ",\n"
            << "  \"chunk_p99_us\": " << chunk_p99_us << ",\n"
            << "  \"chunk_mean_us\": " << chunk_mean_us << ",\n"
            << "  \"per_page_p50_us\": " << per_page_p50_us << ",\n"
            << "  \"per_page_mean_us\": " << per_page_mean_us << ",\n"
            << "  \"effective_bw_mb_s\": " << bw_mb_s << ",\n"
            << "  \"checksum_errors\": " << checksum_errors << "\n"
            << "}\n";
  return checksum_errors == 0 ? 0 : 1;
}

// ============================================================================
// Exp A4: madvise(MADV_DONTNEED) TLB Shootdown & PAGEMAP_SCAN WP_ASYNC Tax
// ============================================================================
int run_exp_a4(const ProbeArgs& args) {
  // Part 1: madvise(MADV_DONTNEED) batch size vs active threads (TLB shootdown)
  const std::size_t evict_pages = 16384;  // 64 MiB evictable region
  const std::size_t evict_bytes = evict_pages * kPageSize;
  const std::size_t batch_pages = args.batch_pages;
  const std::size_t batch_bytes = batch_pages * kPageSize;
  const std::size_t num_batches = evict_pages / batch_pages;

  MmapRegion region(evict_bytes);
  for (std::size_t p = 0; p < evict_pages; ++p) {
    region.page_ptr(p)[0] = static_cast<uint8_t>(p & 0xff);
  }

  // Background threads touching a separate shared buffer in the same mm to force TLB shootdown IPIs
  MmapRegion noise_buf(4 * 1024 * 1024);
  std::atomic<bool> stop_noise{false};
  std::vector<std::thread> noise_threads;
  std::unique_ptr<Barrier> noise_ready;
  if (args.threads > 1) {
    noise_ready = std::make_unique<Barrier>(args.threads);
    for (std::size_t t = 1; t < args.threads; ++t) {
      noise_threads.emplace_back([&, t] {
        noise_ready->arrive_and_wait();
        std::size_t idx = t * 17;
        while (!stop_noise.load(std::memory_order_relaxed)) {
          volatile uint8_t* p = noise_buf.page_ptr(idx % noise_buf.num_pages());
          *p = static_cast<uint8_t>(*p + 1);
          idx += 1;
        }
      });
    }
    noise_ready->arrive_and_wait();
  }

  LatencyHistogram madv_hist;
  const uint64_t m0 = now_ns();
  for (std::size_t b = 0; b < num_batches; ++b) {
    void* ptr = region.page_ptr(b * batch_pages);
    const uint64_t t0 = now_ns();
    if (::madvise(ptr, batch_bytes, MADV_DONTNEED) != 0) {
      throw std::runtime_error("madvise(MADV_DONTNEED) failed");
    }
    madv_hist.record_ns(now_ns() - t0);
  }
  const uint64_t m1 = now_ns();
  stop_noise.store(true, std::memory_order_relaxed);
  for (auto& th : noise_threads) th.join();

  const double madv_total_us = static_cast<double>(m1 - m0) / 1000.0;
  const double madv_per_page_us = madv_total_us / static_cast<double>(evict_pages);

  // Part 2: UFFD_FEATURE_WP_ASYNC + PAGEMAP_SCAN over 512 MiB
  const std::size_t scan_bytes = args.working_set_mb * 1024ULL * 1024ULL;
  const std::size_t scan_pages = scan_bytes / kPageSize;
  MmapRegion scan_reg(scan_bytes);
  for (std::size_t p = 0; p < scan_pages; ++p) {
    scan_reg.page_ptr(p)[0] = 1;
  }

  UffdFd uffd(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_WP_ASYNC);
  uffd.register_range(scan_reg.data(), scan_bytes,
                      UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP);
  uffd.writeprotect(scan_reg.data(), scan_bytes, true);

  // Dirty requested percentage of pages (strided)
  std::size_t expected_dirty = 0;
  for (std::size_t p = 0; p < scan_pages; ++p) {
    if ((p % 100) < args.dirty_pct) {
      scan_reg.page_ptr(p)[0] = 2;
      ++expected_dirty;
    }
  }

  int pm_fd = ::open("/proc/self/pagemap", O_RDONLY);
  if (pm_fd < 0) throw std::runtime_error("open(/proc/self/pagemap) failed");

  std::vector<page_region> out_vec(scan_pages);
  pm_scan_arg scan_arg{};
  scan_arg.size = sizeof(scan_arg);
  scan_arg.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
  scan_arg.start = reinterpret_cast<uint64_t>(scan_reg.data());
  scan_arg.end = scan_arg.start + scan_bytes;
  scan_arg.vec = reinterpret_cast<uint64_t>(out_vec.data());
  scan_arg.vec_len = out_vec.size();
  scan_arg.category_mask = PAGE_IS_WRITTEN;
  scan_arg.return_mask = PAGE_IS_WRITTEN;

  const uint64_t s0 = now_ns();
  long regions_found = ::ioctl(pm_fd, PAGEMAP_SCAN, &scan_arg);
  const uint64_t s1 = now_ns();
  ::close(pm_fd);

  if (regions_found < 0) {
    throw std::runtime_error(std::string("PAGEMAP_SCAN failed: ") + std::strerror(errno));
  }
  std::size_t written_pages_found = 0;
  for (long i = 0; i < regions_found; ++i) {
    written_pages_found += (out_vec[i].end - out_vec[i].start) / kPageSize;
  }

  const double scan_ms = static_cast<double>(s1 - s0) / 1e6;
  const double scan_us_per_kpage = (static_cast<double>(s1 - s0) / 1000.0) /
                                   (static_cast<double>(scan_pages) / 1000.0);

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a4\",\n"
            << "  \"threads\": " << args.threads << ",\n"
            << "  \"batch_pages\": " << batch_pages << ",\n"
            << "  \"madvise\": {\n"
            << "    \"evict_pages\": " << evict_pages << ",\n"
            << "    \"total_us\": " << madv_total_us << ",\n"
            << "    \"per_page_us\": " << madv_per_page_us << ",\n"
            << "    \"batch_p50_us\": " << madv_hist.percentile_us(0.50) << ",\n"
            << "    \"batch_p99_us\": " << madv_hist.percentile_us(0.99) << "\n"
            << "  },\n"
            << "  \"pagemap_scan\": {\n"
            << "    \"working_set_mb\": " << args.working_set_mb << ",\n"
            << "    \"dirty_pct\": " << args.dirty_pct << ",\n"
            << "    \"expected_dirty\": " << expected_dirty << ",\n"
            << "    \"written_pages_found\": " << written_pages_found << ",\n"
            << "    \"scan_ms\": " << scan_ms << ",\n"
            << "    \"us_per_1k_pages\": " << scan_us_per_kpage << "\n"
            << "  }\n"
            << "}\n";
  return (written_pages_found == expected_dirty) ? 0 : 1;
}

// ============================================================================
// Exp A5: Multi-Threaded Concurrent Fault Scaling across 4 Topologies
// ============================================================================
int run_exp_a5(const ProbeArgs& args) {
  const std::size_t threads = args.threads;
  const std::size_t faults_per_thread = args.samples;
  const std::size_t total_pages = threads * faults_per_thread;
  const std::size_t total_bytes = total_pages * kPageSize;
  const bool use_move = (args.mode == "move");

  MmapRegion dst(total_bytes);
  MmapRegion src(total_bytes);
  for (std::size_t p = 0; p < total_pages; ++p) {
    uzswap::bench::fill_page(src.page_ptr(p), p, DataPattern::kHigh, args.seed);
  }
  if (::madvise(dst.data(), total_bytes, MADV_DONTNEED) != 0) {
    throw std::runtime_error("madvise failed in Exp A5");
  }

  std::vector<LatencyHistogram> hists(threads);
  std::atomic<uint64_t> checksum_errors{0};
  std::atomic<uint64_t> handler_errors{0};

  Barrier workers_ready(threads + 1);
  StartGate start_gate;
  Barrier workers_done(threads + 1);

  std::atomic<bool> stop_handlers{false};
  std::vector<UffdFd> uffds;
  std::vector<std::thread> handlers;

  struct sigaction old_sa{};
  bool installed_sigbus = false;

  if (args.topology == "sigbus") {
    uint64_t feats = UFFD_FEATURE_SIGBUS | (use_move ? UFFD_FEATURE_MOVE : 0);
    uffds.emplace_back(O_CLOEXEC | O_NONBLOCK, feats);
    uffds[0].register_range(dst.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);

    g_sigbus.uffd = uffds[0].fd();
    g_sigbus.dst_base = static_cast<uint8_t*>(dst.data());
    g_sigbus.dst_len = total_bytes;
    g_sigbus.src_base = static_cast<uint8_t*>(src.data());
    g_sigbus.use_move = use_move;
    g_sigbus.handled.store(0);
    g_sigbus.errors.store(0);

    struct sigaction sa{};
    sa.sa_sigaction = sigbus_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (::sigaction(SIGBUS, &sa, &old_sa) != 0) {
      throw std::runtime_error("sigaction(SIGBUS) failed");
    }
    installed_sigbus = true;
  } else if (args.topology == "sharded_fd") {
    const std::size_t shard_bytes = faults_per_thread * kPageSize;
    uffds.reserve(threads);
    for (std::size_t s = 0; s < threads; ++s) {
      uffds.emplace_back(O_CLOEXEC | O_NONBLOCK, use_move ? UFFD_FEATURE_MOVE : 0);
      uffds[s].register_range(dst.page_ptr(s * faults_per_thread), shard_bytes,
                              UFFDIO_REGISTER_MODE_MISSING);
    }
    for (std::size_t s = 0; s < threads; ++s) {
      handlers.emplace_back([&, s] {
        uffd_msg msg{};
        while (!stop_handlers.load(std::memory_order_relaxed)) {
          ssize_t n = ::read(uffds[s].fd(), &msg, sizeof(msg));
          if (n != static_cast<ssize_t>(sizeof(msg))) {
            pollfd pfd{uffds[s].fd(), POLLIN, 0};
            ::poll(&pfd, 1, 10);
            continue;
          }
          const uintptr_t addr = msg.arg.pagefault.address & ~(kPageSize - 1);
          const std::size_t idx =
              (addr - reinterpret_cast<uintptr_t>(dst.data())) / kPageSize;
          int rc = use_move
                       ? uffds[s].move_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx),
                                           kPageSize)
                       : uffds[s].copy_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx),
                                           kPageSize);
          if (rc != 0) handler_errors.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
  } else {
    // single_fd_1h or single_fd_nh
    const std::size_t num_handlers = (args.topology == "single_fd_nh") ? threads : 1;
    uffds.emplace_back(O_CLOEXEC | O_NONBLOCK, use_move ? UFFD_FEATURE_MOVE : 0);
    uffds[0].register_range(dst.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);

    for (std::size_t h = 0; h < num_handlers; ++h) {
      handlers.emplace_back([&] {
        uffd_msg msg{};
        while (!stop_handlers.load(std::memory_order_relaxed)) {
          ssize_t n = ::read(uffds[0].fd(), &msg, sizeof(msg));
          if (n != static_cast<ssize_t>(sizeof(msg))) {
            pollfd pfd{uffds[0].fd(), POLLIN, 0};
            ::poll(&pfd, 1, 10);
            continue;
          }
          const uintptr_t addr = msg.arg.pagefault.address & ~(kPageSize - 1);
          const std::size_t idx =
              (addr - reinterpret_cast<uintptr_t>(dst.data())) / kPageSize;
          int rc = use_move
                       ? uffds[0].move_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx),
                                           kPageSize)
                       : uffds[0].copy_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx),
                                           kPageSize);
          if (rc != 0 && errno != EEXIST) handler_errors.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
  }

  std::vector<std::thread> workers;
  workers.reserve(threads);
  for (std::size_t t = 0; t < threads; ++t) {
    workers.emplace_back([&, t] {
      const std::size_t base_p = t * faults_per_thread;
      auto& hist = hists[t];
      uint64_t loc_err = 0;

      workers_ready.arrive_and_wait();
      start_gate.wait();

      for (std::size_t i = 0; i < faults_per_thread; ++i) {
        const std::size_t p = base_p + i;
        uint8_t* ptr = dst.page_ptr(p);
        const uint64_t t0 = now_ns();
        volatile uint8_t b = ptr[0];
        (void)b;
        const uint64_t t1 = now_ns();
        hist.record_ns(t1 - t0);
        if (!uzswap::bench::verify_page(ptr, p)) ++loc_err;
      }

      checksum_errors.fetch_add(loc_err, std::memory_order_relaxed);
      workers_done.arrive_and_wait();
    });
  }

  workers_ready.arrive_and_wait();
  const uint64_t t0 = now_ns();
  start_gate.release();
  workers_done.arrive_and_wait();
  const uint64_t t1 = now_ns();

  for (auto& w : workers) w.join();
  stop_handlers.store(true, std::memory_order_relaxed);
  for (auto& h : handlers) h.join();
  if (installed_sigbus) {
    ::sigaction(SIGBUS, &old_sa, nullptr);
    checksum_errors.fetch_add(g_sigbus.errors.load());
  }
  checksum_errors.fetch_add(handler_errors.load());

  LatencyHistogram merged;
  for (const auto& h : hists) merged.merge(h);

  const double elapsed_ms = static_cast<double>(t1 - t0) / 1e6;
  const double faults_per_sec =
      elapsed_ms > 0.0 ? (static_cast<double>(total_pages) / (elapsed_ms / 1000.0)) : 0.0;

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a5\",\n"
            << "  \"topology\": \"" << args.topology << "\",\n"
            << "  \"mode\": \"" << args.mode << "\",\n"
            << "  \"threads\": " << threads << ",\n"
            << "  \"total_faults\": " << total_pages << ",\n"
            << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
            << "  \"faults_per_sec\": " << faults_per_sec << ",\n"
            << "  \"p50_us\": " << merged.percentile_us(0.50) << ",\n"
            << "  \"p99_us\": " << merged.percentile_us(0.99) << ",\n"
            << "  \"p999_us\": " << merged.percentile_us(0.999) << ",\n"
            << "  \"checksum_errors\": " << checksum_errors.load() << "\n"
            << "}\n";
  return checksum_errors.load() == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    ProbeArgs args = parse_args(argc, argv);
    if (args.exp == "a1") return run_exp_a1(args);
    if (args.exp == "a2") return run_exp_a2(args);
    if (args.exp == "a3") return run_exp_a3(args);
    if (args.exp == "a4") return run_exp_a4(args);
    if (args.exp == "a5") return run_exp_a5(args);
    std::cerr << "Unknown exp: " << args.exp << "\n";
    return 2;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
