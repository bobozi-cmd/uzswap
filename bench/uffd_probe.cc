// uzswap_uffd_probe: Modular C++17 micro-benchmark suite dissecting userfaultfd
// overhead across all 5 orthogonal experiments (Exp A1 - Exp A5).
//
// Round-2 calibrated (uffd-v5):
// - P0-1: Added sigbus_copy_lz4 for direct apples-to-apples comparison with kernel zswap_lz4
// - P0-4: Added --fault-gap-us & handler CPU/poll accounting in Exp A2;
//         added --wait (blocking_poll|hybrid_spin|busy_poll), --access-pattern (disjoint|shared_random),
//         and --mode copy + --with-lz4 in Exp A5
// - P1-2: Added /proc/interrupts TLB shootdown counter, physical-core pinning, & --noise-mode sleeping
// - P1-3/P1-4: Added populated MODE_WP register + writeprotect arming cost in Exp A1 and
//              MISSING + WP_ASYNC (UFFDIO_COPY_MODE_WP vs plain COPY vs MOVE) verification in Exp A4
// - P2: Save/restore errno in sigbus_handler, assert handled+=1 per SIGBUS fault,
//       bounded EAGAIN retries, handler address bounds checks, and EEXIST counting in Exp A5

#include <lz4.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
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

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::Barrier;
using uzswap::bench::DataPattern;
using uzswap::bench::LatencyHistogram;
using uzswap::bench::StartGate;
using uzswap::uffd::UffdFd;
using uzswap::uffd::now_ns;

double timeval_to_ms(const timeval& tv) noexcept {
  return static_cast<double>(tv.tv_sec) * 1000.0 + static_cast<double>(tv.tv_usec) / 1000.0;
}

struct ProbeArgs {
  std::string exp = "a2";
  std::string mode = "copy";             // a2: zeropage|copy|move|sigbus_copy|sigbus_move|sigbus_copy_lz4
  std::string wait = "blocking_poll";    // a2/a3/a5: blocking_poll|hybrid_spin|busy_poll_pinned|busy_poll
  std::string topology = "single_fd_1h"; // a5: single_fd_1h|single_fd_nh|sharded_fd|sigbus
  std::string access_pattern = "disjoint"; // a5: disjoint|shared_random
  std::string noise_mode = "active";     // a4: active|sleeping
  std::size_t working_set_mb = 512;
  std::size_t a3_total_mb = 64;
  std::size_t samples = 4096;
  std::size_t chunk_pages = 1;
  std::size_t threads = 1;
  std::size_t batch_pages = 1;
  std::size_t dirty_pct = 50;
  std::size_t fault_gap_us = 0;          // a2: inter-fault busy-wait gap in us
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
    else if (k == "--access-pattern") a.access_pattern = val("--access-pattern");
    else if (k == "--noise-mode") a.noise_mode = val("--noise-mode");
    else if (k == "--working-set-mb") a.working_set_mb = std::stoull(val("--working-set-mb"));
    else if (k == "--a3-total-mb") a.a3_total_mb = std::stoull(val("--a3-total-mb"));
    else if (k == "--samples") a.samples = std::stoull(val("--samples"));
    else if (k == "--chunk-pages") a.chunk_pages = std::stoull(val("--chunk-pages"));
    else if (k == "--threads") a.threads = std::stoull(val("--threads"));
    else if (k == "--batch-pages") a.batch_pages = std::stoull(val("--batch-pages"));
    else if (k == "--dirty-pct") a.dirty_pct = std::stoull(val("--dirty-pct"));
    else if (k == "--fault-gap-us") a.fault_gap_us = std::stoull(val("--fault-gap-us"));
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
// SIGBUS signal handler state (Linux-specific experimental probe; ioctl is not
// POSIX async-signal-safe; saves/restores errno; fails fast on invalid addr/err).
// ============================================================================
struct SigbusContext {
  int uffd = -1;
  uint8_t* dst_base = nullptr;
  std::size_t dst_len = 0;
  uint8_t* src_base = nullptr;
  const std::vector<std::vector<char>>* compressed_pages = nullptr;
  uint8_t* decomp_buf = nullptr;  // Single-thread pre-allocated resident staging buffer
  bool use_move = false;
  bool use_lz4 = false;
  std::atomic<uint64_t> last_enter_ns{0};
  std::atomic<uint64_t> last_exit_ns{0};
  std::atomic<uint64_t> handled{0};
  std::atomic<uint64_t> eexist{0};
  std::atomic<uint64_t> errors{0};
  std::atomic<int> last_errno{0};
};

static SigbusContext g_sigbus;

void sigbus_fail_fast(int err) noexcept {
  g_sigbus.last_errno.store(err, std::memory_order_relaxed);
  g_sigbus.errors.fetch_add(1, std::memory_order_relaxed);
  struct sigaction dfl{};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  ::sigaction(SIGBUS, &dfl, nullptr);
  ::raise(SIGBUS);
  ::_exit(128 + SIGBUS);
}

void sigbus_handler(int /*sig*/, siginfo_t* si, void* /*ucontext*/) {
  const int saved_errno = errno;
  const uint64_t t_enter = now_ns();
  g_sigbus.last_enter_ns.store(t_enter, std::memory_order_relaxed);

  auto addr = reinterpret_cast<uintptr_t>(si->si_addr);
  auto base = reinterpret_cast<uintptr_t>(g_sigbus.dst_base);
  if (addr < base || addr >= base + g_sigbus.dst_len) {
    sigbus_fail_fast(EFAULT);
  }
  const std::size_t page_idx = (addr - base) / kPageSize;
  void* dst_page = g_sigbus.dst_base + page_idx * kPageSize;
  void* src_page = g_sigbus.src_base + page_idx * kPageSize;

  if (g_sigbus.use_lz4 && g_sigbus.compressed_pages != nullptr && g_sigbus.decomp_buf != nullptr) {
    const auto& cbuf = (*g_sigbus.compressed_pages)[page_idx];
    int n = LZ4_decompress_safe(cbuf.data(), reinterpret_cast<char*>(g_sigbus.decomp_buf),
                                static_cast<int>(cbuf.size()), static_cast<int>(kPageSize));
    if (n != static_cast<int>(kPageSize)) {
      sigbus_fail_fast(EIO);
    }
    src_page = g_sigbus.decomp_buf;
  }

  std::size_t done = 0;
  int eagain_retries = 0;
  while (done < kPageSize) {
    int rc = 0;
    if (g_sigbus.use_move) {
      uffdio_move m{};
      m.dst = reinterpret_cast<uint64_t>(static_cast<uint8_t*>(dst_page) + done);
      m.src = reinterpret_cast<uint64_t>(static_cast<uint8_t*>(src_page) + done);
      m.len = kPageSize - done;
      rc = ::ioctl(g_sigbus.uffd, UFFDIO_MOVE, &m);
      if (m.move > 0) {
        done += static_cast<std::size_t>(m.move);
        eagain_retries = 0;
      }
    } else {
      uffdio_copy c{};
      c.dst = reinterpret_cast<uint64_t>(static_cast<uint8_t*>(dst_page) + done);
      c.src = reinterpret_cast<uint64_t>(static_cast<uint8_t*>(src_page) + done);
      c.len = kPageSize - done;
      rc = ::ioctl(g_sigbus.uffd, UFFDIO_COPY, &c);
      if (c.copy > 0) {
        done += static_cast<std::size_t>(c.copy);
        eagain_retries = 0;
      }
    }
    if (rc == 0) continue;
    if (errno == EAGAIN && ++eagain_retries <= UffdFd::kMaxEagainRetries) continue;
    if (errno == EEXIST) {
      g_sigbus.eexist.fetch_add(1, std::memory_order_relaxed);
      break;
    }
    sigbus_fail_fast(errno);
  }

  g_sigbus.handled.fetch_add(1, std::memory_order_relaxed);
  g_sigbus.last_exit_ns.store(now_ns(), std::memory_order_relaxed);
  errno = saved_errno;
}

// ============================================================================
// Exp A1: Registration/Unregistration, WP Arming, & Resident Hot-Path Tax
// ============================================================================
int run_exp_a1(const ProbeArgs& args) {
  const std::size_t total_bytes = args.working_set_mb * 1024ULL * 1024ULL;
  const std::size_t num_pages = total_bytes / kPageSize;

  double single_reg_us = 0.0, single_unreg_us = 0.0;
  double multi_reg_us = 0.0, multi_unreg_us = 0.0;
  double populated_wp_reg_us = 0.0, populated_wp_arm_us = 0.0;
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

    // Populated region + MODE_WP + UFFDIO_WRITEPROTECT arming cost (P1-3 / P2)
    for (std::size_t p = 0; p < num_pages; ++p) reg_mem.page_ptr(p)[0] = 1;
    UffdFd uffd_wp(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_WP_ASYNC);
    uint64_t w0 = now_ns();
    uffd_wp.register_range(reg_mem.data(), total_bytes,
                           UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP);
    uint64_t w1 = now_ns();
    uffd_wp.writeprotect(reg_mem.data(), total_bytes, true);
    uint64_t w2 = now_ns();
    populated_wp_reg_us = static_cast<double>(w1 - w0) / 1000.0;
    populated_wp_arm_us = static_cast<double>(w2 - w1) / 1000.0;
  }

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

    if (uzswap::uffd::count_resident_pages(region.data(), total_bytes) != num_pages) {
      throw std::runtime_error("Exp A1 requires 100% resident pages");
    }

    HotPathResult res;
    res.variant = variant;

    rusage ru_b{}, ru_a{};
    getrusage(RUSAGE_SELF, &ru_b);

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
            << "    \"multi_128x4m_unregister\": " << multi_unreg_us << ",\n"
            << "    \"populated_512m_wp_register\": " << populated_wp_reg_us << ",\n"
            << "    \"populated_512m_writeprotect\": " << populated_wp_arm_us << "\n"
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
// Exp A2: Single-Page Fault 4-Stage Breakdown + sigbus_copy_lz4 + gap sweep
// ============================================================================
int run_exp_a2(const ProbeArgs& args) {
  const std::size_t samples = args.samples;
  const std::size_t region_bytes = samples * kPageSize;
  const bool is_sigbus_lz4 = (args.mode == "sigbus_copy_lz4");
  const bool is_sigbus =
      (args.mode == "sigbus_copy" || args.mode == "sigbus_move" || is_sigbus_lz4);
  const bool use_move = (args.mode == "move" || args.mode == "sigbus_move");
  const bool use_zero = (args.mode == "zeropage");

  MmapRegion dst(region_bytes);
  MmapRegion src(region_bytes);
  for (std::size_t i = 0; i < samples; ++i) {
    uzswap::bench::fill_page(src.page_ptr(i), i, DataPattern::kHigh, args.seed);
  }
  if (::madvise(dst.data(), region_bytes, MADV_DONTNEED) != 0) {
    throw std::runtime_error("madvise(MADV_DONTNEED) failed");
  }
  if (uzswap::uffd::count_resident_pages(dst.data(), region_bytes) != 0) {
    throw std::runtime_error("dst region not fully evicted before Exp A2");
  }

  std::vector<std::vector<char>> compressed_pages;
  std::unique_ptr<MmapRegion> sigbus_decomp_buf;
  if (is_sigbus_lz4) {
    compressed_pages.resize(samples);
    const int bound = LZ4_compressBound(static_cast<int>(kPageSize));
    for (std::size_t i = 0; i < samples; ++i) {
      compressed_pages[i].resize(static_cast<std::size_t>(bound));
      int n = LZ4_compress_default(reinterpret_cast<const char*>(src.page_ptr(i)),
                                   compressed_pages[i].data(), static_cast<int>(kPageSize), bound);
      if (n <= 0) throw std::runtime_error("LZ4_compress_default failed in Exp A2");
      compressed_pages[i].resize(static_cast<std::size_t>(n));
    }
    sigbus_decomp_buf = std::make_unique<MmapRegion>(kPageSize);
    sigbus_decomp_buf->page_ptr(0)[0] = 0;  // Pre-touch resident staging page
  }

  LatencyHistogram h_total, h_with_verify, h_notify, h_resolve, h_resume;
  uint64_t overlap_t3_before_t2 = 0;
  uint64_t checksum_errors = 0;
  double handler_cpu_ms = 0.0;
  uint64_t handler_polls = 0;

  auto wait_gap = [&](std::size_t gap_us) {
    if (gap_us == 0) return;
    const uint64_t end = now_ns() + gap_us * 1000ULL;
    while (now_ns() < end) {
    }
  };

  if (is_sigbus) {
    uint64_t feats = UFFD_FEATURE_SIGBUS | (use_move ? UFFD_FEATURE_MOVE : 0);
    UffdFd uffd(O_CLOEXEC | O_NONBLOCK, feats);
    uffd.register_range(dst.data(), region_bytes, UFFDIO_REGISTER_MODE_MISSING);

    g_sigbus.uffd = uffd.fd();
    g_sigbus.dst_base = static_cast<uint8_t*>(dst.data());
    g_sigbus.dst_len = region_bytes;
    g_sigbus.src_base = static_cast<uint8_t*>(src.data());
    g_sigbus.compressed_pages = is_sigbus_lz4 ? &compressed_pages : nullptr;
    g_sigbus.decomp_buf = is_sigbus_lz4 ? static_cast<uint8_t*>(sigbus_decomp_buf->data()) : nullptr;
    g_sigbus.use_move = use_move;
    g_sigbus.use_lz4 = is_sigbus_lz4;
    g_sigbus.handled.store(0);
    g_sigbus.eexist.store(0);
    g_sigbus.errors.store(0);
    g_sigbus.last_errno.store(0);

    struct sigaction sa{}, old_sa{};
    sa.sa_sigaction = sigbus_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (::sigaction(SIGBUS, &sa, &old_sa) != 0) {
      throw std::runtime_error("sigaction(SIGBUS) failed");
    }

    uzswap::uffd::pin_current_thread_to_cpu(0);

    for (std::size_t i = 0; i < samples; ++i) {
      wait_gap(args.fault_gap_us);
      uint8_t* ptr = dst.page_ptr(i);
      const uint64_t before_handled = g_sigbus.handled.load(std::memory_order_relaxed);
      const uint64_t t0 = now_ns();
      volatile uint8_t first_byte = ptr[0];
      (void)first_byte;
      const uint64_t t3 = now_ns();
      const bool ok = uzswap::bench::verify_page(ptr, i);
      const uint64_t t4 = now_ns();
      if (!ok) ++checksum_errors;

      const uint64_t after_handled = g_sigbus.handled.load(std::memory_order_relaxed);
      if (after_handled != before_handled + 1) {
        ++checksum_errors;
        continue;
      }

      const uint64_t t1 = g_sigbus.last_enter_ns.load(std::memory_order_relaxed);
      const uint64_t t2 = g_sigbus.last_exit_ns.load(std::memory_order_relaxed);

      h_total.record_ns(t3 - t0);
      h_with_verify.record_ns(t4 - t0);
      h_notify.record_ns(t1 > t0 ? (t1 - t0) : 0);
      h_resolve.record_ns(t2 > t1 ? (t2 - t1) : 0);
      if (t3 < t2) {
        ++overlap_t3_before_t2;
        h_resume.record_ns(0);
      } else {
        h_resume.record_ns(t3 - t2);
      }
    }

    ::sigaction(SIGBUS, &old_sa, nullptr);
    g_sigbus.compressed_pages = nullptr;
    g_sigbus.decomp_buf = nullptr;
    checksum_errors += g_sigbus.errors.load();
  } else {
    uint64_t feats = use_move ? UFFD_FEATURE_MOVE : 0;
    UffdFd uffd(O_CLOEXEC | O_NONBLOCK, feats);
    uffd.register_range(dst.data(), region_bytes, UFFDIO_REGISTER_MODE_MISSING);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> last_t1{0};
    std::atomic<uint64_t> last_t2{0};
    std::atomic<uint64_t> last_seq{0};
    std::atomic<uint64_t> handler_errors{0};
    Barrier ready_barrier(2);

    const auto dst_base = reinterpret_cast<uintptr_t>(dst.data());
    const auto dst_end = dst_base + region_bytes;

    std::thread handler([&] {
      if (args.wait == "busy_poll_pinned") {
        uzswap::uffd::pin_current_thread_to_cpu(1);
      }
      ready_barrier.arrive_and_wait();

      rusage ru_b{}, ru_a{};
      getrusage(RUSAGE_THREAD, &ru_b);

      uffd_msg msg{};
      uint64_t seq = 0;
      uint64_t local_polls = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        ssize_t n = -1;
        if (args.wait == "blocking_poll") {
          pollfd pfd{uffd.fd(), POLLIN, 0};
          ++local_polls;
          int pr = ::poll(&pfd, 1, 50);
          if (pr <= 0) continue;
          n = ::read(uffd.fd(), &msg, sizeof(msg));
        } else if (args.wait == "hybrid_spin") {
          const uint64_t spin_deadline = now_ns() + 100'000ULL;
          while (!stop.load(std::memory_order_relaxed)) {
            n = ::read(uffd.fd(), &msg, sizeof(msg));
            if (n > 0) break;
            if (now_ns() >= spin_deadline) {
              pollfd pfd{uffd.fd(), POLLIN, 0};
              ++local_polls;
              int pr = ::poll(&pfd, 1, 50);
              if (pr > 0) n = ::read(uffd.fd(), &msg, sizeof(msg));
              break;
            }
          }
        } else {
          n = ::read(uffd.fd(), &msg, sizeof(msg));
          if (n <= 0) continue;
        }

        if (n != static_cast<ssize_t>(sizeof(msg))) continue;
        const uint64_t t1 = now_ns();
        const uintptr_t addr = msg.arg.pagefault.address & ~(kPageSize - 1);
        if (addr < dst_base || addr >= dst_end) {
          handler_errors.fetch_add(1, std::memory_order_relaxed);
          std::abort();
        }
        const std::size_t idx = (addr - dst_base) / kPageSize;
        UffdFd::ResolveResult r{};
        if (use_zero) {
          r = uffd.zeropage_range(reinterpret_cast<void*>(addr), kPageSize);
        } else if (use_move) {
          r = uffd.move_range(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize);
        } else {
          r = uffd.copy_range(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize);
        }
        const uint64_t t2 = now_ns();
        last_t1.store(t1, std::memory_order_relaxed);
        last_t2.store(t2, std::memory_order_relaxed);
        last_seq.store(++seq, std::memory_order_release);
        if (r.rc != 0) {
          handler_errors.fetch_add(1, std::memory_order_relaxed);
          std::fprintf(stderr, "Exp A2 resolve failed: errno=%d done=%zu\n", r.err, r.done);
          std::abort();
        }
      }

      getrusage(RUSAGE_THREAD, &ru_a);
      handler_cpu_ms = (timeval_to_ms(ru_a.ru_utime) - timeval_to_ms(ru_b.ru_utime)) +
                       (timeval_to_ms(ru_a.ru_stime) - timeval_to_ms(ru_b.ru_stime));
      handler_polls = local_polls;
    });

    if (args.wait == "busy_poll_pinned") {
      uzswap::uffd::pin_current_thread_to_cpu(0);
    }
    ready_barrier.arrive_and_wait();

    for (std::size_t i = 0; i < samples; ++i) {
      wait_gap(args.fault_gap_us);
      uint8_t* ptr = dst.page_ptr(i);
      const uint64_t t0 = now_ns();
      volatile uint8_t b = ptr[0];
      (void)b;
      const uint64_t t3 = now_ns();
      const bool ok = use_zero ? true : uzswap::bench::verify_page(ptr, i);
      const uint64_t t4 = now_ns();

      while (last_seq.load(std::memory_order_acquire) < i + 1) {
      }
      const uint64_t t1 = last_t1.load(std::memory_order_relaxed);
      const uint64_t t2 = last_t2.load(std::memory_order_relaxed);

      h_total.record_ns(t3 - t0);
      h_with_verify.record_ns(t4 - t0);
      h_notify.record_ns(t1 > t0 ? (t1 - t0) : 0);
      h_resolve.record_ns(t2 > t1 ? (t2 - t1) : 0);
      if (t3 < t2) {
        ++overlap_t3_before_t2;
        h_resume.record_ns(0);
      } else {
        h_resume.record_ns(t3 - t2);
      }
      if (!ok) ++checksum_errors;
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
            << "  \"fault_gap_us\": " << args.fault_gap_us << ",\n"
            << "  \"samples\": " << samples << ",\n"
            << "  \"overlap_t3_before_t2\": " << overlap_t3_before_t2 << ",\n"
            << "  \"handler_cpu_ms\": " << handler_cpu_ms << ",\n"
            << "  \"handler_polls\": " << handler_polls << ",\n"
            << "  \"checksum_errors\": " << checksum_errors << ",\n"
            << "  \"t_total_us\": {\"mean\": " << h_total.mean_us()
            << ", \"p50\": " << h_total.percentile_us(0.50)
            << ", \"p90\": " << h_total.percentile_us(0.90)
            << ", \"p99\": " << h_total.percentile_us(0.99) << "},\n"
            << "  \"t_with_verify_us\": {\"p50\": " << h_with_verify.percentile_us(0.50)
            << ", \"p99\": " << h_with_verify.percentile_us(0.99) << "},\n"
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
// Exp A3: Fixed-Working-Set Multi-Page Chunk Recovery & LZ4 Analysis
// ============================================================================
int run_exp_a3(const ProbeArgs& args) {
  const std::size_t chunk_pages = args.chunk_pages;
  const std::size_t chunk_bytes = chunk_pages * kPageSize;
  const std::size_t total_bytes = args.a3_total_mb * 1024ULL * 1024ULL;
  const std::size_t total_pages = total_bytes / kPageSize;
  const std::size_t num_chunks = total_pages / chunk_pages;
  const bool use_move = (args.mode == "move");

  MmapRegion dst(total_bytes);
  MmapRegion src(total_bytes);
  for (std::size_t p = 0; p < total_pages; ++p) {
    uzswap::bench::fill_page(src.page_ptr(p), p, DataPattern::kHigh, args.seed);
  }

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

  MmapRegion decomp_buf(chunk_bytes);
  for (std::size_t p = 0; p < chunk_pages; ++p) decomp_buf.page_ptr(p)[0] = 0;

  UffdFd uffd(O_CLOEXEC | O_NONBLOCK, use_move ? UFFD_FEATURE_MOVE : 0);
  uffd.register_range(dst.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);

  std::atomic<bool> stop{false};
  std::atomic<uint64_t> handler_errors{0};
  LatencyHistogram h_decomp, h_ioctl;
  long handler_minflt = 0;
  double handler_cpu_ms = 0.0;
  Barrier ready_barrier(2);

  const auto dst_base = reinterpret_cast<uintptr_t>(dst.data());
  const auto dst_end = dst_base + total_bytes;

  std::thread handler([&] {
    if (args.wait == "busy_poll_pinned") {
      uzswap::uffd::pin_current_thread_to_cpu(1);
    }
    ready_barrier.arrive_and_wait();

    rusage ru_b{}, ru_a{};
    getrusage(RUSAGE_THREAD, &ru_b);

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
      if (fault_addr < dst_base || fault_addr >= dst_end) {
        handler_errors.fetch_add(1, std::memory_order_relaxed);
        std::abort();
      }
      const std::size_t offset = fault_addr - dst_base;
      const std::size_t chunk_idx = offset / chunk_bytes;
      void* chunk_dst = static_cast<uint8_t*>(dst.data()) + chunk_idx * chunk_bytes;
      void* chunk_src = static_cast<uint8_t*>(src.data()) + chunk_idx * chunk_bytes;

      if (args.with_lz4) {
        const auto& cbuf = compressed_chunks[chunk_idx];
        const uint64_t d0 = now_ns();
        int out_n = LZ4_decompress_safe(
            cbuf.data(), static_cast<char*>(decomp_buf.data()),
            static_cast<int>(cbuf.size()), static_cast<int>(chunk_bytes));
        const uint64_t d1 = now_ns();
        h_decomp.record_ns(d1 - d0);
        if (out_n != static_cast<int>(chunk_bytes)) {
          handler_errors.fetch_add(1, std::memory_order_relaxed);
        }
        chunk_src = decomp_buf.data();
      }

      const uint64_t i0 = now_ns();
      auto r = use_move ? uffd.move_range(chunk_dst, chunk_src, chunk_bytes)
                        : uffd.copy_range(chunk_dst, chunk_src, chunk_bytes);
      const uint64_t i1 = now_ns();
      h_ioctl.record_ns(i1 - i0);
      if (r.rc != 0) {
        handler_errors.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "Exp A3 resolve failed: errno=%d done=%zu\n", r.err, r.done);
        std::abort();
      }
    }

    getrusage(RUSAGE_THREAD, &ru_a);
    handler_minflt = ru_a.ru_minflt - ru_b.ru_minflt;
    handler_cpu_ms = (timeval_to_ms(ru_a.ru_utime) - timeval_to_ms(ru_b.ru_utime)) +
                     (timeval_to_ms(ru_a.ru_stime) - timeval_to_ms(ru_b.ru_stime));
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
    volatile uint8_t b = dst.page_ptr(c * chunk_pages)[0];
    (void)b;
    const uint64_t t1 = now_ns();
    chunk_hist.record_ns(t1 - t0);

    for (std::size_t k = 0; k < chunk_pages; ++k) {
      const std::size_t p = c * chunk_pages + k;
      if (!uzswap::bench::verify_page(dst.page_ptr(p), p)) ++checksum_errors;
    }
  }
  const uint64_t run_t1 = now_ns();

  stop.store(true, std::memory_order_relaxed);
  handler.join();
  checksum_errors += handler_errors.load();

  const double elapsed_ms = static_cast<double>(run_t1 - run_t0) / 1e6;
  const double end_to_end_bw_mb_s =
      elapsed_ms > 0.0 ? (static_cast<double>(args.a3_total_mb) / (elapsed_ms / 1000.0)) : 0.0;
  const double first_byte_p50_us = chunk_hist.percentile_us(0.50);
  const double first_byte_p99_us = chunk_hist.percentile_us(0.99);
  const double first_byte_mean_us = chunk_hist.mean_us();
  const double per_page_full_util_p50_us = first_byte_p50_us / static_cast<double>(chunk_pages);
  const double per_page_full_util_mean_us = first_byte_mean_us / static_cast<double>(chunk_pages);

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a3\",\n"
            << "  \"mode\": \"" << args.mode << "\",\n"
            << "  \"wait\": \"" << args.wait << "\",\n"
            << "  \"a3_total_mb\": " << args.a3_total_mb << ",\n"
            << "  \"chunk_pages\": " << chunk_pages << ",\n"
            << "  \"chunk_kb\": " << (chunk_bytes / 1024) << ",\n"
            << "  \"with_lz4\": " << (args.with_lz4 ? "true" : "false") << ",\n"
            << "  \"chunk_lz4_ratio\": " << chunk_lz4_ratio << ",\n"
            << "  \"num_chunks\": " << num_chunks << ",\n"
            << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
            << "  \"end_to_end_bw_mb_s\": " << end_to_end_bw_mb_s << ",\n"
            << "  \"first_byte_p50_us\": " << first_byte_p50_us << ",\n"
            << "  \"first_byte_p99_us\": " << first_byte_p99_us << ",\n"
            << "  \"first_byte_mean_us\": " << first_byte_mean_us << ",\n"
            << "  \"per_page_full_util_p50_us\": " << per_page_full_util_p50_us << ",\n"
            << "  \"per_page_full_util_mean_us\": " << per_page_full_util_mean_us << ",\n"
            << "  \"handler_decomp_p50_us\": " << h_decomp.percentile_us(0.50) << ",\n"
            << "  \"handler_ioctl_p50_us\": " << h_ioctl.percentile_us(0.50) << ",\n"
            << "  \"handler_minflt\": " << handler_minflt << ",\n"
            << "  \"handler_cpu_ms\": " << handler_cpu_ms << ",\n"
            << "  \"checksum_errors\": " << checksum_errors << "\n"
            << "}\n";
  return checksum_errors == 0 ? 0 : 1;
}

// ============================================================================
// Exp A4: Race-Free madvise(MADV_DONTNEED) with TLB IPI Counter + Dirty Scan
//         + MISSING|WP_ASYNC Interaction Verification
// ============================================================================
int run_exp_a4(const ProbeArgs& args) {
  const std::size_t evict_pages = 16384;  // 64 MiB evictable region
  const std::size_t evict_bytes = evict_pages * kPageSize;
  const std::size_t batch_pages = args.batch_pages;
  const std::size_t batch_bytes = batch_pages * kPageSize;
  const std::size_t num_batches = evict_pages / batch_pages;

  MmapRegion region(evict_bytes);
  for (std::size_t p = 0; p < evict_pages; ++p) {
    region.page_ptr(p)[0] = static_cast<uint8_t>(p & 0xff);
  }

  uzswap::uffd::pin_current_thread_to_cpu(0);

  constexpr std::size_t kSlicePagesPerThread = 128;
  const std::size_t bg_threads = (args.threads > 1) ? (args.threads - 1) : 0;
  std::unique_ptr<MmapRegion> noise_buf;
  if (bg_threads > 0) {
    noise_buf = std::make_unique<MmapRegion>(bg_threads * kSlicePagesPerThread * kPageSize);
    for (std::size_t p = 0; p < noise_buf->num_pages(); ++p) {
      noise_buf->page_ptr(p)[0] = 1;
    }
  }

  std::atomic<bool> stop_noise{false};
  std::mutex sleep_mu;
  std::condition_variable sleep_cv;
  std::vector<std::thread> noise_threads;
  std::unique_ptr<Barrier> noise_ready;
  StartGate noise_start;
  const bool sleeping_mode = (args.noise_mode == "sleeping");

  if (bg_threads > 0) {
    noise_ready = std::make_unique<Barrier>(bg_threads + 1);
    for (std::size_t t = 0; t < bg_threads; ++t) {
      noise_threads.emplace_back([&, t] {
        // Pin to distinct physical cores first (1, 2, 3), then HT siblings (4, 5, 6, 7)
        uzswap::uffd::pin_current_thread_to_cpu(static_cast<int>(t + 1));
        const std::size_t slice_base = t * kSlicePagesPerThread;
        // Touch slice on this CPU so this CPU is active in mm_cpumask
        noise_buf->page_ptr(slice_base)[0] = 2;
        noise_ready->arrive_and_wait();
        noise_start.wait();
        if (sleeping_mode) {
          std::unique_lock<std::mutex> lk(sleep_mu);
          sleep_cv.wait(lk, [&] { return stop_noise.load(std::memory_order_acquire); });
        } else {
          std::size_t offset = 0;
          while (!stop_noise.load(std::memory_order_relaxed)) {
            uint8_t* p = noise_buf->page_ptr(slice_base + offset);
            p[0] = static_cast<uint8_t>(p[0] + 1);
            offset = (offset + 1 == kSlicePagesPerThread) ? 0 : (offset + 1);
          }
        }
      });
    }
    noise_ready->arrive_and_wait();
    noise_start.release();
    if (sleeping_mode) {
      // Give sleeping threads a brief moment to enter futex wait
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  LatencyHistogram madv_hist;
  const uint64_t tlb_before = uzswap::uffd::read_tlb_shootdowns();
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
  const uint64_t tlb_after = uzswap::uffd::read_tlb_shootdowns();
  const uint64_t tlb_shootdowns = (tlb_after >= tlb_before) ? (tlb_after - tlb_before) : 0;

  {
    std::lock_guard<std::mutex> lk(sleep_mu);
    stop_noise.store(true, std::memory_order_release);
  }
  sleep_cv.notify_all();
  for (auto& th : noise_threads) th.join();

  const double madv_total_us = static_cast<double>(m1 - m0) / 1000.0;
  const double madv_per_page_us = madv_total_us / static_cast<double>(evict_pages);

  // Part 2: UFFD_FEATURE_WP_ASYNC + PAGEMAP_SCAN dirty-page (write) tracking
  const std::size_t scan_bytes = args.working_set_mb * 1024ULL * 1024ULL;
  const std::size_t scan_pages = scan_bytes / kPageSize;
  MmapRegion scan_reg(scan_bytes);
  for (std::size_t p = 0; p < scan_pages; ++p) scan_reg.page_ptr(p)[0] = 1;

  UffdFd uffd(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_WP_ASYNC);
  uffd.register_range(scan_reg.data(), scan_bytes,
                      UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP);
  uffd.writeprotect(scan_reg.data(), scan_bytes, true);

  std::vector<uint8_t> expected_written_bitmap(scan_pages, 0);
  std::size_t expected_dirty = 0;
  std::size_t read_hot_pages = 0;
  std::size_t cold_pages = 0;
  uint64_t read_sink = 0;
  const std::size_t read_hot_end = std::min<std::size_t>(100, args.dirty_pct + 20);

  for (std::size_t p = 0; p < scan_pages; ++p) {
    const std::size_t mod = p % 100;
    if (mod < args.dirty_pct) {
      scan_reg.page_ptr(p)[0] = 2;
      expected_written_bitmap[p] = 1;
      ++expected_dirty;
    } else if (mod < read_hot_end) {
      for (int r = 0; r < 4; ++r) {
        read_sink += static_cast<volatile uint8_t*>(scan_reg.page_ptr(p))[0];
      }
      ++read_hot_pages;
    } else {
      ++cold_pages;
    }
  }
  (void)read_sink;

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
  if (regions_found < 0) {
    ::close(pm_fd);
    throw std::runtime_error(std::string("PAGEMAP_SCAN failed: ") + std::strerror(errno));
  }

  std::vector<uint8_t> found_bitmap(scan_pages, 0);
  std::size_t written_pages_found = 0;
  const uint64_t base_addr = reinterpret_cast<uint64_t>(scan_reg.data());
  for (long i = 0; i < regions_found; ++i) {
    const std::size_t p_start = (out_vec[i].start - base_addr) / kPageSize;
    const std::size_t p_end = (out_vec[i].end - base_addr) / kPageSize;
    for (std::size_t p = p_start; p < p_end; ++p) {
      found_bitmap[p] = 1;
      ++written_pages_found;
    }
  }
  const bool exact_set_match = (found_bitmap == expected_written_bitmap);

  scan_arg.walk_end = 0;
  long rescan_regions = ::ioctl(pm_fd, PAGEMAP_SCAN, &scan_arg);
  ::close(pm_fd);
  std::size_t rescan_dirty_found = 0;
  if (rescan_regions > 0) {
    for (long i = 0; i < rescan_regions; ++i) {
      rescan_dirty_found += (out_vec[i].end - out_vec[i].start) / kPageSize;
    }
  }

  // Part 3: MISSING + WP_ASYNC interaction verification (P1-4)
  std::size_t wp_plain_copy_dirty = 0;
  std::size_t wp_mode_wp_copy_before = 0;
  std::size_t wp_mode_wp_copy_after = 0;
  std::size_t wp_move_before = 0;
  {
    constexpr std::size_t kTestPages = 4;
    MmapRegion wp_dst(kTestPages * kPageSize);
    MmapRegion wp_src(kTestPages * kPageSize);
    for (std::size_t i = 0; i < kTestPages; ++i) wp_src.page_ptr(i)[0] = 7;
    if (::madvise(wp_dst.data(), kTestPages * kPageSize, MADV_DONTNEED) != 0) {
      throw std::runtime_error("madvise failed in wp_interaction");
    }
    UffdFd u2(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_MOVE);
    u2.register_range(wp_dst.data(), kTestPages * kPageSize,
                      UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP);

    // Page 0: plain UFFDIO_COPY (no MODE_WP)
    u2.copy_range(wp_dst.page_ptr(0), wp_src.page_ptr(0), kPageSize, 0);
    wp_plain_copy_dirty = uzswap::uffd::scan_pagemap_written(wp_dst.page_ptr(0), kPageSize, false);

    // Page 1: UFFDIO_COPY with UFFDIO_COPY_MODE_WP
    u2.copy_range(wp_dst.page_ptr(1), wp_src.page_ptr(1), kPageSize, UFFDIO_COPY_MODE_WP);
    wp_mode_wp_copy_before =
        uzswap::uffd::scan_pagemap_written(wp_dst.page_ptr(1), kPageSize, false);
    wp_dst.page_ptr(1)[0] = 9;
    wp_mode_wp_copy_after =
        uzswap::uffd::scan_pagemap_written(wp_dst.page_ptr(1), kPageSize, true);

    // Page 2: UFFDIO_MOVE
    u2.move_range(wp_dst.page_ptr(2), wp_src.page_ptr(2), kPageSize, 0);
    wp_move_before = uzswap::uffd::scan_pagemap_written(wp_dst.page_ptr(2), kPageSize, false);
  }

  const double scan_ms = static_cast<double>(s1 - s0) / 1e6;
  const double scan_us_per_kpage = (static_cast<double>(s1 - s0) / 1000.0) /
                                   (static_cast<double>(scan_pages) / 1000.0);

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a4\",\n"
            << "  \"threads\": " << args.threads << ",\n"
            << "  \"batch_pages\": " << batch_pages << ",\n"
            << "  \"noise_mode\": \"" << args.noise_mode << "\",\n"
            << "  \"madvise\": {\n"
            << "    \"evict_pages\": " << evict_pages << ",\n"
            << "    \"total_us\": " << madv_total_us << ",\n"
            << "    \"per_page_us\": " << madv_per_page_us << ",\n"
            << "    \"batch_p50_us\": " << madv_hist.percentile_us(0.50) << ",\n"
            << "    \"batch_p99_us\": " << madv_hist.percentile_us(0.99) << ",\n"
            << "    \"tlb_shootdowns\": " << tlb_shootdowns << "\n"
            << "  },\n"
            << "  \"dirty_tracking\": {\n"
            << "    \"working_set_mb\": " << args.working_set_mb << ",\n"
            << "    \"dirty_pct\": " << args.dirty_pct << ",\n"
            << "    \"expected_dirty\": " << expected_dirty << ",\n"
            << "    \"read_hot_pages\": " << read_hot_pages << ",\n"
            << "    \"cold_pages\": " << cold_pages << ",\n"
            << "    \"written_pages_found\": " << written_pages_found << ",\n"
            << "    \"exact_set_match\": " << (exact_set_match ? "true" : "false") << ",\n"
            << "    \"rescan_dirty_found\": " << rescan_dirty_found << ",\n"
            << "    \"scan_ms\": " << scan_ms << ",\n"
            << "    \"us_per_1k_pages\": " << scan_us_per_kpage << "\n"
            << "  },\n"
            << "  \"wp_interaction\": {\n"
            << "    \"plain_copy_dirty\": " << wp_plain_copy_dirty << ",\n"
            << "    \"mode_wp_copy_before_write\": " << wp_mode_wp_copy_before << ",\n"
            << "    \"mode_wp_copy_after_write\": " << wp_mode_wp_copy_after << ",\n"
            << "    \"move_before_write\": " << wp_move_before << "\n"
            << "  }\n"
            << "}\n";
  return (exact_set_match && rescan_dirty_found == 0) ? 0 : 1;
}

// ============================================================================
// Exp A5: Multi-Threaded Concurrent Fault Scaling (COPY/MOVE, Wait, Shared/Disjoint)
// ============================================================================
int run_exp_a5(const ProbeArgs& args) {
  const std::size_t threads = args.threads;
  const std::size_t faults_per_thread = args.samples;
  const std::size_t total_pages = threads * faults_per_thread;
  const std::size_t total_bytes = total_pages * kPageSize;
  const bool use_move = (args.mode == "move");
  const bool shared_random = (args.access_pattern == "shared_random");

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
  std::atomic<uint64_t> eexist_count{0};

  Barrier workers_ready(threads + 1);
  StartGate start_gate;
  Barrier workers_done(threads + 1);

  std::atomic<bool> stop_handlers{false};
  std::vector<UffdFd> uffds;
  std::vector<std::thread> handlers;

  const auto dst_base = reinterpret_cast<uintptr_t>(dst.data());
  const auto dst_end = dst_base + total_bytes;

  struct sigaction old_sa{};
  bool installed_sigbus = false;

  auto run_handler_loop = [&](UffdFd& ufd) {
    uffd_msg msg{};
    while (!stop_handlers.load(std::memory_order_relaxed)) {
      ssize_t n = -1;
      if (args.wait == "busy_poll" || args.wait == "busy_poll_pinned") {
        n = ::read(ufd.fd(), &msg, sizeof(msg));
        if (n <= 0) continue;
      } else if (args.wait == "hybrid_spin") {
        const uint64_t spin_deadline = now_ns() + 100'000ULL;
        while (!stop_handlers.load(std::memory_order_relaxed)) {
          n = ::read(ufd.fd(), &msg, sizeof(msg));
          if (n > 0) break;
          if (now_ns() >= spin_deadline) {
            pollfd pfd{ufd.fd(), POLLIN, 0};
            int pr = ::poll(&pfd, 1, 10);
            if (pr > 0) n = ::read(ufd.fd(), &msg, sizeof(msg));
            break;
          }
        }
      } else {
        // blocking_poll
        n = ::read(ufd.fd(), &msg, sizeof(msg));
        if (n != static_cast<ssize_t>(sizeof(msg))) {
          pollfd pfd{ufd.fd(), POLLIN, 0};
          ::poll(&pfd, 1, 10);
          continue;
        }
      }
      if (n != static_cast<ssize_t>(sizeof(msg))) continue;
      const uintptr_t addr = msg.arg.pagefault.address & ~(kPageSize - 1);
      if (addr < dst_base || addr >= dst_end) {
        handler_errors.fetch_add(1, std::memory_order_relaxed);
        std::abort();
      }
      const std::size_t idx = (addr - dst_base) / kPageSize;
      auto r = use_move
                   ? ufd.move_range(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize)
                   : ufd.copy_range(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize);
      if (r.rc != 0) {
        if (r.err == EEXIST) {
          eexist_count.fetch_add(1, std::memory_order_relaxed);
        } else {
          handler_errors.fetch_add(1, std::memory_order_relaxed);
          std::abort();
        }
      }
    }
  };

  if (args.topology == "sigbus") {
    uint64_t feats = UFFD_FEATURE_SIGBUS | (use_move ? UFFD_FEATURE_MOVE : 0);
    uffds.emplace_back(O_CLOEXEC | O_NONBLOCK, feats);
    uffds[0].register_range(dst.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);

    g_sigbus.uffd = uffds[0].fd();
    g_sigbus.dst_base = static_cast<uint8_t*>(dst.data());
    g_sigbus.dst_len = total_bytes;
    g_sigbus.src_base = static_cast<uint8_t*>(src.data());
    g_sigbus.compressed_pages = nullptr;
    g_sigbus.decomp_buf = nullptr;
    g_sigbus.use_move = use_move;
    g_sigbus.use_lz4 = false;
    g_sigbus.handled.store(0);
    g_sigbus.eexist.store(0);
    g_sigbus.errors.store(0);
    g_sigbus.last_errno.store(0);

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
      handlers.emplace_back([&, s] { run_handler_loop(uffds[s]); });
    }
  } else {
    const std::size_t num_handlers = (args.topology == "single_fd_nh") ? threads : 1;
    uffds.emplace_back(O_CLOEXEC | O_NONBLOCK, use_move ? UFFD_FEATURE_MOVE : 0);
    uffds[0].register_range(dst.data(), total_bytes, UFFDIO_REGISTER_MODE_MISSING);
    for (std::size_t h = 0; h < num_handlers; ++h) {
      handlers.emplace_back([&] { run_handler_loop(uffds[0]); });
    }
  }

  const std::size_t total_threads = threads + handlers.size();

  // Pre-build per-worker page index lists for shared_random mode (zero RNG overhead in timed loop)
  std::vector<std::vector<std::size_t>> worker_pages(threads);
  if (shared_random) {
    // Disjoint partition of a global random permutation so every page is faulted once,
    // while every worker hits pages randomly across ALL shards (breaking 1:1 thread-to-shard affinity!)
    std::vector<std::size_t> perm(total_pages);
    for (std::size_t p = 0; p < total_pages; ++p) perm[p] = p;
    std::mt19937_64 rng(args.seed);
    std::shuffle(perm.begin(), perm.end(), rng);
    for (std::size_t t = 0; t < threads; ++t) {
      worker_pages[t].assign(perm.begin() + static_cast<std::ptrdiff_t>(t * faults_per_thread),
                             perm.begin() + static_cast<std::ptrdiff_t>((t + 1) * faults_per_thread));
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
        const std::size_t p = shared_random ? worker_pages[t][i] : (base_p + i);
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
  rusage ru_b{}, ru_a{};
  getrusage(RUSAGE_SELF, &ru_b);
  const uint64_t t0 = now_ns();
  start_gate.release();
  workers_done.arrive_and_wait();
  const uint64_t t1 = now_ns();
  getrusage(RUSAGE_SELF, &ru_a);

  for (auto& w : workers) w.join();
  stop_handlers.store(true, std::memory_order_relaxed);
  for (auto& h : handlers) h.join();
  if (installed_sigbus) {
    ::sigaction(SIGBUS, &old_sa, nullptr);
    checksum_errors.fetch_add(g_sigbus.errors.load());
    eexist_count.fetch_add(g_sigbus.eexist.load());
  }
  checksum_errors.fetch_add(handler_errors.load());

  LatencyHistogram merged;
  for (const auto& h : hists) merged.merge(h);

  const double elapsed_ms = static_cast<double>(t1 - t0) / 1e6;
  const double faults_per_sec =
      elapsed_ms > 0.0 ? (static_cast<double>(total_pages) / (elapsed_ms / 1000.0)) : 0.0;
  const double user_ms = timeval_to_ms(ru_a.ru_utime) - timeval_to_ms(ru_b.ru_utime);
  const double sys_ms = timeval_to_ms(ru_a.ru_stime) - timeval_to_ms(ru_b.ru_stime);
  const double cpu_s = (user_ms + sys_ms) / 1000.0;
  const double faults_per_cpu_s = cpu_s > 0.0 ? (static_cast<double>(total_pages) / cpu_s) : 0.0;
  const long nvcsw = ru_a.ru_nvcsw - ru_b.ru_nvcsw;
  const long nivcsw = ru_a.ru_nivcsw - ru_b.ru_nivcsw;

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"a5\",\n"
            << "  \"topology\": \"" << args.topology << "\",\n"
            << "  \"mode\": \"" << args.mode << "\",\n"
            << "  \"wait\": \"" << (args.topology == "sigbus" ? "sigbus_inline" : args.wait) << "\",\n"
            << "  \"access_pattern\": \"" << args.access_pattern << "\",\n"
            << "  \"threads\": " << threads << ",\n"
            << "  \"total_threads\": " << total_threads << ",\n"
            << "  \"total_faults\": " << total_pages << ",\n"
            << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
            << "  \"faults_per_sec\": " << faults_per_sec << ",\n"
            << "  \"faults_per_cpu_s\": " << faults_per_cpu_s << ",\n"
            << "  \"user_ms\": " << user_ms << ",\n"
            << "  \"sys_ms\": " << sys_ms << ",\n"
            << "  \"nvcsw\": " << nvcsw << ",\n"
            << "  \"nivcsw\": " << nivcsw << ",\n"
            << "  \"eexist_count\": " << eexist_count.load() << ",\n"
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
