// uzswap_mprotect_probe: Direction B (mprotect(PROT_NONE) + SIGSEGV) overhead & scaling anatomy
// Exp B1: Single-page SIGSEGV + mprotect(RW) (+ optional LZ4) 3-stage breakdown
// Exp B2: VMA splitting tax & /proc/self/maps count explosion (1..25,000 VMAs)
// Exp B3: Multi-threaded concurrent fault scaling (1/2/4/8T, mmap_write_lock contention)
// Exp B4: Fixed-64MiB multi-page chunk (4KB..64KB) + LZ4 recovery

#include <lz4.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "data_pattern.h"
#include "latency_histogram.h"
#include "sync_barrier.h"
#include "uzswap/memory_region.h"

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::Barrier;
using uzswap::bench::DataPattern;
using uzswap::bench::LatencyHistogram;
using uzswap::bench::StartGate;

inline uint64_t now_ns() noexcept {
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

inline void pin_to_cpu(int cpu_id) noexcept {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu_id, &set);
  ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set);
}

double timeval_to_ms(const timeval& tv) noexcept {
  return static_cast<double>(tv.tv_sec) * 1000.0 + static_cast<double>(tv.tv_usec) / 1000.0;
}

std::size_t count_process_vmas() {
  std::ifstream in("/proc/self/maps");
  std::size_t lines = 0;
  std::string s;
  while (std::getline(in, s)) ++lines;
  return lines;
}

struct Args {
  std::string exp = "b1";       // b1 | b2 | b3 | b4
  std::string mode = "memcpy";  // memcpy | lz4
  std::size_t samples = 4096;
  std::size_t target_vmas = 1;  // b2: number of split PROT_NONE VMAs
  std::size_t threads = 1;      // b3: 1, 2, 4, 8
  std::size_t chunk_pages = 1;  // b4: 1, 2, 4, 8, 16
  std::size_t total_mb = 64;    // b4: fixed working set
  uint64_t seed = 43;
};

Args parse_args(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    auto val = [&](const char* f) -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + f);
      return argv[++i];
    };
    if (k == "--exp") a.exp = val("--exp");
    else if (k == "--mode") a.mode = val("--mode");
    else if (k == "--samples") a.samples = std::stoull(val("--samples"));
    else if (k == "--target-vmas") a.target_vmas = std::stoull(val("--target-vmas"));
    else if (k == "--threads") a.threads = std::stoull(val("--threads"));
    else if (k == "--chunk-pages") a.chunk_pages = std::stoull(val("--chunk-pages"));
    else if (k == "--total-mb") a.total_mb = std::stoull(val("--total-mb"));
    else if (k == "--seed") a.seed = std::stoull(val("--seed"));
    else throw std::invalid_argument("Unknown flag: " + k);
  }
  return a;
}

// ============================================================================
// SIGSEGV handler (saves/restores errno; fails fast on out-of-range/error)
// ============================================================================
struct SegvCtx {
  uint8_t* dst_base = nullptr;
  std::size_t dst_len = 0;
  uint8_t* src_base = nullptr;
  const std::vector<std::vector<char>>* compressed = nullptr;
  std::size_t chunk_bytes = kPageSize;
  bool use_lz4 = false;
  std::atomic<uint64_t> last_enter_ns{0};
  std::atomic<uint64_t> last_exit_ns{0};
  std::atomic<uint64_t> handled{0};
  std::atomic<uint64_t> errors{0};
};

static SegvCtx g_segv;

void segv_fail_fast() noexcept {
  g_segv.errors.fetch_add(1, std::memory_order_relaxed);
  struct sigaction dfl{};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  ::sigaction(SIGSEGV, &dfl, nullptr);
  ::raise(SIGSEGV);
  ::_exit(128 + SIGSEGV);
}

void segv_handler(int /*sig*/, siginfo_t* si, void* /*ucontext*/) {
  const int saved_errno = errno;
  const uint64_t t_enter = now_ns();
  g_segv.last_enter_ns.store(t_enter, std::memory_order_relaxed);

  const auto addr = reinterpret_cast<uintptr_t>(si->si_addr);
  const auto base = reinterpret_cast<uintptr_t>(g_segv.dst_base);
  if (addr < base || addr >= base + g_segv.dst_len) {
    segv_fail_fast();
  }

  const std::size_t chunk_bytes = g_segv.chunk_bytes;
  const std::size_t chunk_idx = (addr - base) / chunk_bytes;
  uint8_t* dst_chunk = g_segv.dst_base + chunk_idx * chunk_bytes;

  if (::mprotect(dst_chunk, chunk_bytes, PROT_READ | PROT_WRITE) != 0) {
    segv_fail_fast();
  }

  if (g_segv.use_lz4 && g_segv.compressed != nullptr) {
    const auto& cbuf = (*g_segv.compressed)[chunk_idx];
    int n = LZ4_decompress_safe(cbuf.data(), reinterpret_cast<char*>(dst_chunk),
                                static_cast<int>(cbuf.size()), static_cast<int>(chunk_bytes));
    if (n != static_cast<int>(chunk_bytes)) {
      segv_fail_fast();
    }
  } else if (g_segv.src_base != nullptr) {
    std::memcpy(dst_chunk, g_segv.src_base + chunk_idx * chunk_bytes, chunk_bytes);
  }

  g_segv.handled.fetch_add(1, std::memory_order_relaxed);
  g_segv.last_exit_ns.store(now_ns(), std::memory_order_relaxed);
  errno = saved_errno;
}

// ============================================================================
// Exp B1: Single-page SIGSEGV + mprotect(RW) (+ optional LZ4) 3-stage breakdown
// ============================================================================
int run_exp_b1(const Args& args) {
  const std::size_t samples = args.samples;
  const std::size_t region_bytes = samples * kPageSize;
  const bool use_lz4 = (args.mode == "lz4");

  MmapRegion dst(region_bytes);
  MmapRegion src(region_bytes);
  for (std::size_t i = 0; i < samples; ++i) {
    uzswap::bench::fill_page(src.page_ptr(i), i, DataPattern::kHigh,
                             uzswap::bench::derive_seed(args.seed, i, 9ULL));
  }

  std::vector<std::vector<char>> comp;
  if (use_lz4) {
    comp.resize(samples);
    const int bound = LZ4_compressBound(static_cast<int>(kPageSize));
    for (std::size_t i = 0; i < samples; ++i) {
      comp[i].resize(static_cast<std::size_t>(bound));
      int n = LZ4_compress_default(reinterpret_cast<const char*>(src.page_ptr(i)), comp[i].data(),
                                   static_cast<int>(kPageSize), bound);
      if (n <= 0) throw std::runtime_error("LZ4_compress_default failed");
      comp[i].resize(static_cast<std::size_t>(n));
    }
  }

  if (::madvise(dst.data(), region_bytes, MADV_DONTNEED) != 0 ||
      ::mprotect(dst.data(), region_bytes, PROT_NONE) != 0) {
    throw std::runtime_error("Initial madvise/mprotect failed");
  }

  g_segv.dst_base = static_cast<uint8_t*>(dst.data());
  g_segv.dst_len = region_bytes;
  g_segv.src_base = static_cast<uint8_t*>(src.data());
  g_segv.compressed = use_lz4 ? &comp : nullptr;
  g_segv.chunk_bytes = kPageSize;
  g_segv.use_lz4 = use_lz4;
  g_segv.handled.store(0);
  g_segv.errors.store(0);

  struct sigaction sa{}, old_sa{};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  if (::sigaction(SIGSEGV, &sa, &old_sa) != 0) throw std::runtime_error("sigaction failed");

  pin_to_cpu(0);

  LatencyHistogram h_total, h_with_verify, h_notify, h_resolve, h_resume;
  uint64_t checksum_errors = 0;

  for (std::size_t i = 0; i < samples; ++i) {
    uint8_t* ptr = dst.page_ptr(i);
    const uint64_t before = g_segv.handled.load(std::memory_order_relaxed);
    const uint64_t t0 = now_ns();
    volatile uint8_t b = ptr[0];
    (void)b;
    const uint64_t t3 = now_ns();
    const bool ok = uzswap::bench::verify_page(ptr, i);
    const uint64_t t4 = now_ns();
    if (!ok) ++checksum_errors;

    if (g_segv.handled.load(std::memory_order_relaxed) != before + 1) {
      ++checksum_errors;
      continue;
    }
    const uint64_t t1 = g_segv.last_enter_ns.load(std::memory_order_relaxed);
    const uint64_t t2 = g_segv.last_exit_ns.load(std::memory_order_relaxed);

    h_total.record_ns(t3 - t0);
    h_with_verify.record_ns(t4 - t0);
    h_notify.record_ns(t1 > t0 ? (t1 - t0) : 0);
    h_resolve.record_ns(t2 > t1 ? (t2 - t1) : 0);
    h_resume.record_ns(t3 > t2 ? (t3 - t2) : 0);
  }

  ::sigaction(SIGSEGV, &old_sa, nullptr);
  checksum_errors += g_segv.errors.load();

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"b1\",\n"
            << "  \"mode\": \"" << args.mode << "\",\n"
            << "  \"samples\": " << samples << ",\n"
            << "  \"checksum_errors\": " << checksum_errors << ",\n"
            << "  \"t_total_us\": {\"p50\": " << h_total.percentile_us(0.50)
            << ", \"p99\": " << h_total.percentile_us(0.99) << "},\n"
            << "  \"t_with_verify_us\": {\"p50\": " << h_with_verify.percentile_us(0.50)
            << ", \"p99\": " << h_with_verify.percentile_us(0.99) << "},\n"
            << "  \"t_notify_us\": {\"p50\": " << h_notify.percentile_us(0.50) << "},\n"
            << "  \"t_resolve_us\": {\"p50\": " << h_resolve.percentile_us(0.50) << "},\n"
            << "  \"t_resume_us\": {\"p50\": " << h_resume.percentile_us(0.50) << "}\n"
            << "}\n";
  return checksum_errors == 0 ? 0 : 1;
}

// ============================================================================
// Exp B2: VMA Splitting Wall & /proc/self/maps Explosion
// ============================================================================
int run_exp_b2(const Args& args) {
  // Allocate 2 * target_vmas + 2048 pages; alternate PROT_NONE and PROT_RW to force VMA splits
  const std::size_t split_vmas = args.target_vmas;
  const std::size_t probe_pages = 1024;
  const std::size_t total_pages = (split_vmas + probe_pages) * 2 + 16;
  const std::size_t total_bytes = total_pages * kPageSize;

  MmapRegion reg(total_bytes);
  MmapRegion src(total_bytes);
  for (std::size_t p = 0; p < total_pages; ++p) {
    reg.page_ptr(p)[0] = 1;
    uzswap::bench::fill_page(src.page_ptr(p), p, DataPattern::kHigh,
                             uzswap::bench::derive_seed(args.seed, p, 9ULL));
  }

  pin_to_cpu(0);

  // Create split_vmas non-mergeable PROT_NONE VMAs on even pages [0, 2, 4, ...]
  LatencyHistogram h_evict;
  for (std::size_t i = 0; i < split_vmas; ++i) {
    void* ptr = reg.page_ptr(i * 2);
    const uint64_t t0 = now_ns();
    if (::madvise(ptr, kPageSize, MADV_DONTNEED) != 0 ||
        ::mprotect(ptr, kPageSize, PROT_NONE) != 0) {
      throw std::runtime_error(std::string("mprotect split failed at VMA ") + std::to_string(i) +
                               ": " + std::strerror(errno));
    }
    h_evict.record_ns(now_ns() - t0);
  }

  // Also protect probe_pages alternating pages at the tail so we can measure fault latency under VMA load
  const std::size_t probe_base = split_vmas * 2 + 4;
  for (std::size_t i = 0; i < probe_pages; ++i) {
    void* ptr = reg.page_ptr(probe_base + i * 2);
    const uint64_t t0 = now_ns();
    if (::madvise(ptr, kPageSize, MADV_DONTNEED) != 0 ||
        ::mprotect(ptr, kPageSize, PROT_NONE) != 0) {
      throw std::runtime_error(std::string("mprotect probe failed: ") + std::strerror(errno));
    }
    h_evict.record_ns(now_ns() - t0);
  }

  const std::size_t actual_vmas = count_process_vmas();

  g_segv.dst_base = static_cast<uint8_t*>(reg.data());
  g_segv.dst_len = total_bytes;
  g_segv.src_base = static_cast<uint8_t*>(src.data());
  g_segv.compressed = nullptr;
  g_segv.chunk_bytes = kPageSize;
  g_segv.use_lz4 = false;
  g_segv.handled.store(0);
  g_segv.errors.store(0);

  struct sigaction sa{}, old_sa{};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  if (::sigaction(SIGSEGV, &sa, &old_sa) != 0) throw std::runtime_error("sigaction failed");

  LatencyHistogram h_fault;
  uint64_t errors = 0;
  for (std::size_t i = 0; i < probe_pages; ++i) {
    const std::size_t p = probe_base + i * 2;
    uint8_t* ptr = reg.page_ptr(p);
    const uint64_t t0 = now_ns();
    volatile uint8_t b = ptr[0];
    (void)b;
    h_fault.record_ns(now_ns() - t0);
    if (!uzswap::bench::verify_page(ptr, p)) ++errors;
  }

  ::sigaction(SIGSEGV, &old_sa, nullptr);
  errors += g_segv.errors.load();

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"b2\",\n"
            << "  \"target_vmas\": " << split_vmas << ",\n"
            << "  \"actual_process_vmas\": " << actual_vmas << ",\n"
            << "  \"evict_mprotect_p50_us\": " << h_evict.percentile_us(0.50) << ",\n"
            << "  \"evict_mprotect_p99_us\": " << h_evict.percentile_us(0.99) << ",\n"
            << "  \"fault_sigsegv_p50_us\": " << h_fault.percentile_us(0.50) << ",\n"
            << "  \"fault_sigsegv_p99_us\": " << h_fault.percentile_us(0.99) << ",\n"
            << "  \"checksum_errors\": " << errors << "\n"
            << "}\n";
  return errors == 0 ? 0 : 1;
}

// ============================================================================
// Exp B3: Multi-Threaded Concurrent Fault Scaling (mmap_write_lock contention)
// ============================================================================
int run_exp_b3(const Args& args) {
  const std::size_t threads = args.threads;
  const std::size_t faults_per_thread = args.samples;
  const std::size_t total_pages = threads * faults_per_thread;
  const std::size_t total_bytes = total_pages * kPageSize;

  MmapRegion dst(total_bytes);
  MmapRegion src(total_bytes);
  for (std::size_t p = 0; p < total_pages; ++p) {
    uzswap::bench::fill_page(src.page_ptr(p), p, DataPattern::kHigh,
                             uzswap::bench::derive_seed(args.seed, p, 9ULL));
  }
  if (::madvise(dst.data(), total_bytes, MADV_DONTNEED) != 0 ||
      ::mprotect(dst.data(), total_bytes, PROT_NONE) != 0) {
    throw std::runtime_error("Initial madvise/mprotect failed in Exp B3");
  }

  g_segv.dst_base = static_cast<uint8_t*>(dst.data());
  g_segv.dst_len = total_bytes;
  g_segv.src_base = static_cast<uint8_t*>(src.data());
  g_segv.compressed = nullptr;
  g_segv.chunk_bytes = kPageSize;
  g_segv.use_lz4 = false;
  g_segv.handled.store(0);
  g_segv.errors.store(0);

  struct sigaction sa{}, old_sa{};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  if (::sigaction(SIGSEGV, &sa, &old_sa) != 0) throw std::runtime_error("sigaction failed");

  std::vector<LatencyHistogram> hists(threads);
  std::atomic<uint64_t> checksum_errors{0};
  Barrier ready(threads + 1);
  StartGate gate;
  Barrier done(threads + 1);

  std::vector<std::thread> workers;
  workers.reserve(threads);
  for (std::size_t t = 0; t < threads; ++t) {
    workers.emplace_back([&, t] {
      const std::size_t base_p = t * faults_per_thread;
      auto& hist = hists[t];
      uint64_t loc_err = 0;
      ready.arrive_and_wait();
      gate.wait();
      for (std::size_t i = 0; i < faults_per_thread; ++i) {
        const std::size_t p = base_p + i;
        uint8_t* ptr = dst.page_ptr(p);
        const uint64_t t0 = now_ns();
        volatile uint8_t b = ptr[0];
        (void)b;
        hist.record_ns(now_ns() - t0);
        if (!uzswap::bench::verify_page(ptr, p)) ++loc_err;
      }
      checksum_errors.fetch_add(loc_err, std::memory_order_relaxed);
      done.arrive_and_wait();
    });
  }

  ready.arrive_and_wait();
  rusage ru_b{}, ru_a{};
  getrusage(RUSAGE_SELF, &ru_b);
  const uint64_t t0 = now_ns();
  gate.release();
  done.arrive_and_wait();
  const uint64_t t1 = now_ns();
  getrusage(RUSAGE_SELF, &ru_a);

  for (auto& w : workers) w.join();
  ::sigaction(SIGSEGV, &old_sa, nullptr);
  checksum_errors.fetch_add(g_segv.errors.load());

  LatencyHistogram merged;
  for (const auto& h : hists) merged.merge(h);

  const double elapsed_ms = static_cast<double>(t1 - t0) / 1e6;
  const double faults_per_sec =
      elapsed_ms > 0.0 ? (static_cast<double>(total_pages) / (elapsed_ms / 1000.0)) : 0.0;
  const double user_ms = timeval_to_ms(ru_a.ru_utime) - timeval_to_ms(ru_b.ru_utime);
  const double sys_ms = timeval_to_ms(ru_a.ru_stime) - timeval_to_ms(ru_b.ru_stime);
  const double cpu_s = (user_ms + sys_ms) / 1000.0;
  const double faults_per_cpu_s = cpu_s > 0.0 ? (static_cast<double>(total_pages) / cpu_s) : 0.0;

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"b3\",\n"
            << "  \"threads\": " << threads << ",\n"
            << "  \"total_faults\": " << total_pages << ",\n"
            << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
            << "  \"faults_per_sec\": " << faults_per_sec << ",\n"
            << "  \"faults_per_cpu_s\": " << faults_per_cpu_s << ",\n"
            << "  \"user_ms\": " << user_ms << ",\n"
            << "  \"sys_ms\": " << sys_ms << ",\n"
            << "  \"nvcsw\": " << (ru_a.ru_nvcsw - ru_b.ru_nvcsw) << ",\n"
            << "  \"nivcsw\": " << (ru_a.ru_nivcsw - ru_b.ru_nivcsw) << ",\n"
            << "  \"p50_us\": " << merged.percentile_us(0.50) << ",\n"
            << "  \"p99_us\": " << merged.percentile_us(0.99) << ",\n"
            << "  \"checksum_errors\": " << checksum_errors.load() << "\n"
            << "}\n";
  return checksum_errors.load() == 0 ? 0 : 1;
}

// ============================================================================
// Exp B4: Fixed-64MiB Multi-Page Chunk (4KB..64KB) + LZ4 Recovery
// ============================================================================
int run_exp_b4(const Args& args) {
  const std::size_t chunk_pages = args.chunk_pages;
  const std::size_t chunk_bytes = chunk_pages * kPageSize;
  const std::size_t total_bytes = args.total_mb * 1024ULL * 1024ULL;
  const std::size_t total_pages = total_bytes / kPageSize;
  const std::size_t num_chunks = total_pages / chunk_pages;

  MmapRegion dst(total_bytes);
  MmapRegion src(total_bytes);
  for (std::size_t p = 0; p < total_pages; ++p) {
    uzswap::bench::fill_page(src.page_ptr(p), p, DataPattern::kHigh,
                             uzswap::bench::derive_seed(args.seed, p, 9ULL));
  }

  std::vector<std::vector<char>> comp(num_chunks);
  const int bound = LZ4_compressBound(static_cast<int>(chunk_bytes));
  std::size_t total_comp = 0;
  for (std::size_t c = 0; c < num_chunks; ++c) {
    comp[c].resize(static_cast<std::size_t>(bound));
    int n = LZ4_compress_default(reinterpret_cast<const char*>(src.page_ptr(c * chunk_pages)),
                                 comp[c].data(), static_cast<int>(chunk_bytes), bound);
    if (n <= 0) throw std::runtime_error("LZ4_compress_default failed in Exp B4");
    comp[c].resize(static_cast<std::size_t>(n));
    total_comp += static_cast<std::size_t>(n);
  }
  const double ratio = static_cast<double>(total_bytes) / static_cast<double>(total_comp);

  if (::madvise(dst.data(), total_bytes, MADV_DONTNEED) != 0 ||
      ::mprotect(dst.data(), total_bytes, PROT_NONE) != 0) {
    throw std::runtime_error("Initial madvise/mprotect failed in Exp B4");
  }

  g_segv.dst_base = static_cast<uint8_t*>(dst.data());
  g_segv.dst_len = total_bytes;
  g_segv.src_base = nullptr;
  g_segv.compressed = &comp;
  g_segv.chunk_bytes = chunk_bytes;
  g_segv.use_lz4 = true;
  g_segv.handled.store(0);
  g_segv.errors.store(0);

  struct sigaction sa{}, old_sa{};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  if (::sigaction(SIGSEGV, &sa, &old_sa) != 0) throw std::runtime_error("sigaction failed");

  pin_to_cpu(0);

  LatencyHistogram h_chunk;
  uint64_t errors = 0;
  const uint64_t run_t0 = now_ns();
  for (std::size_t c = 0; c < num_chunks; ++c) {
    const uint64_t t0 = now_ns();
    volatile uint8_t b = dst.page_ptr(c * chunk_pages)[0];
    (void)b;
    h_chunk.record_ns(now_ns() - t0);
    for (std::size_t k = 0; k < chunk_pages; ++k) {
      const std::size_t p = c * chunk_pages + k;
      if (!uzswap::bench::verify_page(dst.page_ptr(p), p)) ++errors;
    }
  }
  const uint64_t run_t1 = now_ns();

  ::sigaction(SIGSEGV, &old_sa, nullptr);
  errors += g_segv.errors.load();

  const double elapsed_ms = static_cast<double>(run_t1 - run_t0) / 1e6;
  const double bw_mb_s = elapsed_ms > 0.0 ? (static_cast<double>(args.total_mb) / (elapsed_ms / 1000.0)) : 0.0;
  const double first_byte_p50 = h_chunk.percentile_us(0.50);
  const double per_page_p50 = first_byte_p50 / static_cast<double>(chunk_pages);

  std::cout << std::fixed << std::setprecision(3);
  std::cout << "{\n"
            << "  \"exp\": \"b4\",\n"
            << "  \"chunk_pages\": " << chunk_pages << ",\n"
            << "  \"lz4_ratio\": " << ratio << ",\n"
            << "  \"first_byte_p50_us\": " << first_byte_p50 << ",\n"
            << "  \"first_byte_p99_us\": " << h_chunk.percentile_us(0.99) << ",\n"
            << "  \"per_page_full_util_p50_us\": " << per_page_p50 << ",\n"
            << "  \"end_to_end_bw_mb_s\": " << bw_mb_s << ",\n"
            << "  \"checksum_errors\": " << errors << "\n"
            << "}\n";
  return errors == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args args = parse_args(argc, argv);
    if (args.exp == "b1") return run_exp_b1(args);
    if (args.exp == "b2") return run_exp_b2(args);
    if (args.exp == "b3") return run_exp_b3(args);
    if (args.exp == "b4") return run_exp_b4(args);
    std::cerr << "Unknown exp: " << args.exp << "\n";
    return 2;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
