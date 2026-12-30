#pragma once

#include <lz4.h>
#include <sqlite3.h>
#include <zstd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <unordered_map>
#include <vector>

#include "sync_barrier.h"
#include "uffd_utils.h"
#include "uzswap/memory_region.h"

namespace uzswap::sqlite_limit {

struct EngineConfig {
  std::string mode = "cross_thread";   // cross_thread | sigbus
  std::string compressor = "lz4";      // lz4 | zstd
  std::size_t page_size = 16384;       // 16384 | 32768
  std::size_t max_slots = 40960;       // 640 MiB virtual arena @ 16KB
  std::size_t budget_bytes = 240ULL * 1024 * 1024;
  double high_watermark = 0.92;
  double low_watermark = 0.85;
  std::size_t evict_batch_slots = 16;  // 16 * 16KB = 256KB = 64 4KB pages
  bool async_evict = true;
  bool clean_skip = true;
  bool pin_handler = false;
};

struct EngineStats {
  uint64_t faults_in = 0;
  uint64_t clean_evicts_skipped = 0;
  uint64_t dirty_evicts_compressed = 0;
  uint64_t sync_evict_fallbacks = 0;
  uint64_t madvise_calls = 0;
  uint64_t pagemap_scans = 0;
  uint64_t final_resident_bytes = 0;
  uint64_t final_pool_bytes = 0;
  uint64_t final_raw_compressed_bytes = 0;
  uint64_t handler_errors = 0;
};

class UffdPagePool {
 public:
  enum SlotState : uint8_t {
    kFree = 0,
    kResident = 1,
    kEvicting = 2,
    kEvicted = 3,
  };

  struct Slot {
    sqlite3_pcache_page page{};
    unsigned int pgno = 0;
    std::atomic<uint32_t> pin_count{0};
    std::atomic<uint8_t> state{kFree};
    std::atomic<uint8_t> ref_bit{0};
    bool has_shadow = false;
    std::vector<char> compressed;
  };

  explicit UffdPagePool(const EngineConfig& cfg, std::size_t extra_bytes)
      : cfg_(cfg),
        extra_bytes_(extra_bytes),
        region_(cfg.max_slots * cfg.page_size),
        slots_(cfg.max_slots),
        extra_arena_(cfg.max_slots * std::max<std::size_t>(extra_bytes, 64)),
        staging_buf_(cfg.page_size),
        use_zstd_(cfg.compressor == "zstd"),
        use_sigbus_(cfg.mode == "sigbus") {
    for (std::size_t i = 0; i < cfg_.max_slots; ++i) {
      slots_[i].page.pBuf = static_cast<uint8_t*>(region_.data()) + i * cfg_.page_size;
      slots_[i].page.pExtra = extra_arena_.data() + i * std::max<std::size_t>(extra_bytes_, 64);
    }
    // Pre-touch staging buffer so decompression never triggers minor faults
    for (std::size_t off = 0; off < cfg_.page_size; off += kPageSize) {
      static_cast<uint8_t*>(staging_buf_.data())[off] = 0;
    }

    if (use_zstd_) {
      cctx_ = ZSTD_createCCtx();
      dctx_ = ZSTD_createDCtx();
    }

    uint64_t feats = 0;
    if (cfg_.clean_skip) feats |= UFFD_FEATURE_WP_ASYNC;
    if (use_sigbus_) feats |= UFFD_FEATURE_SIGBUS;

    uffd_.open(O_CLOEXEC | O_NONBLOCK, feats);
    uint64_t reg_mode = UFFDIO_REGISTER_MODE_MISSING;
    if (cfg_.clean_skip) reg_mode |= UFFDIO_REGISTER_MODE_WP;
    uffd_.register_range(region_.data(), region_.size_bytes(), reg_mode);

    if (cfg_.clean_skip) {
      pm_fd_ = ::open("/proc/self/pagemap", O_RDONLY);
      if (pm_fd_ < 0) {
        throw std::runtime_error("open(/proc/self/pagemap) failed");
      }
    }

    if (use_sigbus_) {
      install_sigbus();
    } else {
      start_fault_handler();
    }

    if (cfg_.async_evict) {
      start_evictor();
    }
  }

  ~UffdPagePool() {
    stop_.store(true, std::memory_order_release);
    evict_cv_.notify_all();
    if (evictor_thread_.joinable()) evictor_thread_.join();
    if (fault_thread_.joinable()) fault_thread_.join();
    if (use_sigbus_) uninstall_sigbus();
    if (pm_fd_ >= 0) ::close(pm_fd_);
    if (cctx_) ZSTD_freeCCtx(cctx_);
    if (dctx_) ZSTD_freeDCtx(dctx_);
  }

  void set_measuring(bool m) noexcept { measuring_.store(m, std::memory_order_release); }

  sqlite3_pcache_page* fetch(unsigned int key, int create_flag) {
    auto it = pgno_to_slot_.find(key);
    if (it != pgno_to_slot_.end()) {
      std::size_t sid = it->second;
      Slot& s = slots_[sid];
      s.pin_count.fetch_add(1, std::memory_order_seq_cst);
      s.ref_bit.store(1, std::memory_order_relaxed);
      while (s.state.load(std::memory_order_acquire) == kEvicting) {
        ::sched_yield();
      }
      if (s.state.load(std::memory_order_acquire) == kEvicted) {
        // Trigger user-space fault cleanly before SQLite can pass pBuf to any syscall
        volatile uint8_t b = static_cast<uint8_t*>(s.page.pBuf)[0];
        (void)b;
      }
      return &s.page;
    }

    if (create_flag == 0) return nullptr;

    // Allocate a new slot from virgin pool or free list
    std::size_t sid = 0;
    if (!free_slots_.empty()) {
      sid = free_slots_.back();
      free_slots_.pop_back();
    } else if (next_virgin_slot_ < cfg_.max_slots) {
      sid = next_virgin_slot_++;
    } else {
      return nullptr;
    }

    Slot& s = slots_[sid];
    s.pgno = key;
    s.has_shadow = false;
    s.compressed.clear();
    s.pin_count.store(1, std::memory_order_seq_cst);
    s.ref_bit.store(1, std::memory_order_relaxed);

    // Ensure slot is resident via UFFDIO_ZEROPAGE (both virgin & recycled slots are unmapped
    // inside the MODE_MISSING uffd region, so touching them directly would trap!)
    auto r = uffd_.zeropage_range(s.page.pBuf, cfg_.page_size);
    if (r.rc != 0 && r.err != EEXIST) {
      handler_errors_.fetch_add(1, std::memory_order_relaxed);
      std::abort();
    }
    s.state.store(kResident, std::memory_order_release);
    resident_bytes_.fetch_add(cfg_.page_size, std::memory_order_relaxed);
    pgno_to_slot_[key] = sid;

    maybe_trigger_eviction();
    return &s.page;
  }

  void unpin(sqlite3_pcache_page* p, int discard) {
    std::size_t sid = ptr_to_slot(p->pBuf);
    Slot& s = slots_[sid];
    if (discard) {
      pgno_to_slot_.erase(s.pgno);
      s.pgno = 0;
      s.pin_count.store(0, std::memory_order_seq_cst);
      if (s.has_shadow) {
        pool_bytes_.fetch_sub(s.compressed.size(), std::memory_order_relaxed);
        raw_compressed_bytes_.fetch_sub(cfg_.page_size, std::memory_order_relaxed);
        s.compressed.clear();
        s.has_shadow = false;
      }
      if (s.state.load(std::memory_order_acquire) == kResident) {
        ::madvise(s.page.pBuf, cfg_.page_size, MADV_DONTNEED);
        resident_bytes_.fetch_sub(cfg_.page_size, std::memory_order_relaxed);
        s.state.store(kEvicted, std::memory_order_release);
      }
      free_slots_.push_back(sid);
    } else {
      s.pin_count.fetch_sub(1, std::memory_order_seq_cst);
      maybe_trigger_eviction();
    }
  }

  void rekey(sqlite3_pcache_page* p, unsigned int old_key, unsigned int new_key) {
    auto it = pgno_to_slot_.find(old_key);
    if (it != pgno_to_slot_.end()) {
      std::size_t sid = it->second;
      pgno_to_slot_.erase(it);
      slots_[sid].pgno = new_key;
      pgno_to_slot_[new_key] = sid;
    } else {
      std::size_t sid = ptr_to_slot(p->pBuf);
      slots_[sid].pgno = new_key;
      pgno_to_slot_[new_key] = sid;
    }
  }

  void truncate(unsigned int limit) {
    std::vector<unsigned int> to_remove;
    for (const auto& kv : pgno_to_slot_) {
      if (kv.first >= limit) to_remove.push_back(kv.first);
    }
    for (unsigned int k : to_remove) {
      std::size_t sid = pgno_to_slot_[k];
      unpin(&slots_[sid].page, 1);
    }
  }

  int page_count() const noexcept { return static_cast<int>(pgno_to_slot_.size()); }

  EngineStats stats() const noexcept {
    EngineStats st;
    st.faults_in = faults_in_.load(std::memory_order_relaxed);
    st.clean_evicts_skipped = clean_evicts_skipped_.load(std::memory_order_relaxed);
    st.dirty_evicts_compressed = dirty_evicts_compressed_.load(std::memory_order_relaxed);
    st.sync_evict_fallbacks = sync_evict_fallbacks_.load(std::memory_order_relaxed);
    st.madvise_calls = madvise_calls_.load(std::memory_order_relaxed);
    st.pagemap_scans = pagemap_scans_.load(std::memory_order_relaxed);
    st.final_resident_bytes = resident_bytes_.load(std::memory_order_relaxed);
    st.final_pool_bytes = pool_bytes_.load(std::memory_order_relaxed);
    st.final_raw_compressed_bytes = raw_compressed_bytes_.load(std::memory_order_relaxed);
    st.handler_errors = handler_errors_.load(std::memory_order_relaxed);
    return st;
  }

 private:
  std::size_t ptr_to_slot(const void* p) const noexcept {
    auto off = reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(region_.data());
    return off / cfg_.page_size;
  }

  std::size_t current_total_bytes() const noexcept {
    return resident_bytes_.load(std::memory_order_relaxed) +
           pool_bytes_.load(std::memory_order_relaxed);
  }

  void maybe_trigger_eviction() {
    const std::size_t total = current_total_bytes();
    const auto high = static_cast<std::size_t>(static_cast<double>(cfg_.budget_bytes) * cfg_.high_watermark);
    if (cfg_.async_evict) {
      if (total >= cfg_.budget_bytes) {
        if (measuring_.load(std::memory_order_relaxed)) {
          sync_evict_fallbacks_.fetch_add(1, std::memory_order_relaxed);
        }
        std::lock_guard<std::mutex> lk(evict_exec_mu_);
        evict_down_to(static_cast<std::size_t>(static_cast<double>(cfg_.budget_bytes) * cfg_.low_watermark));
      } else if (total >= high) {
        evict_cv_.notify_one();
      }
    } else {
      if (total >= cfg_.budget_bytes) {
        std::lock_guard<std::mutex> lk(evict_exec_mu_);
        evict_down_to(static_cast<std::size_t>(static_cast<double>(cfg_.budget_bytes) * cfg_.low_watermark));
      }
    }
  }

  void evict_down_to(std::size_t target_bytes) {
    const std::size_t n_alloc = next_virgin_slot_.load(std::memory_order_relaxed);
    if (n_alloc == 0) return;

    while (current_total_bytes() > target_bytes) {
      std::vector<std::size_t> victims;
      victims.reserve(cfg_.evict_batch_slots);

      std::size_t scanned = 0;
      const std::size_t max_scan = n_alloc * 2 + 16;
      while (victims.size() < cfg_.evict_batch_slots && scanned < max_scan) {
        std::size_t sid = clock_hand_ % n_alloc;
        clock_hand_ = (clock_hand_ + 1) % n_alloc;
        ++scanned;

        Slot& s = slots_[sid];
        if (s.state.load(std::memory_order_acquire) != kResident) continue;
        if (s.pin_count.load(std::memory_order_acquire) != 0) continue;
        if (s.ref_bit.exchange(0, std::memory_order_relaxed) != 0) continue;

        uint8_t expected = kResident;
        if (!s.state.compare_exchange_strong(expected, kEvicting, std::memory_order_acq_rel)) {
          continue;
        }
        if (s.pin_count.load(std::memory_order_seq_cst) != 0) {
          s.state.store(kResident, std::memory_order_release);
          continue;
        }
        victims.push_back(sid);
      }

      if (victims.empty()) break;

      std::sort(victims.begin(), victims.end());

      // Batch PAGEMAP_SCAN over contiguous victim runs if clean_skip is enabled
      std::vector<uint8_t> victim_dirty(victims.size(), 1);
      if (cfg_.clean_skip && pm_fd_ >= 0) {
        std::size_t i = 0;
        while (i < victims.size()) {
          std::size_t j = i + 1;
          while (j < victims.size() && victims[j] == victims[j - 1] + 1) ++j;
          const uint64_t start_addr =
              reinterpret_cast<uint64_t>(slots_[victims[i]].page.pBuf);
          const uint64_t run_bytes = (j - i) * cfg_.page_size;
          const std::size_t run_4k = run_bytes / kPageSize;
          scan_out_.resize(std::max(scan_out_.size(), run_4k));

          pm_scan_arg arg{};
          arg.size = sizeof(arg);
          arg.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
          arg.start = start_addr;
          arg.end = start_addr + run_bytes;
          arg.vec = reinterpret_cast<uint64_t>(scan_out_.data());
          arg.vec_len = scan_out_.size();
          arg.category_mask = PAGE_IS_WRITTEN;
          arg.return_mask = PAGE_IS_WRITTEN;

          long nreg = ::ioctl(pm_fd_, PAGEMAP_SCAN, &arg);
          if (measuring_.load(std::memory_order_relaxed)) {
            pagemap_scans_.fetch_add(1, std::memory_order_relaxed);
          }
          if (nreg >= 0) {
            for (std::size_t k = i; k < j; ++k) victim_dirty[k] = 0;
            for (long r = 0; r < nreg; ++r) {
              uint64_t rs = scan_out_[r].start;
              uint64_t re = scan_out_[r].end;
              std::size_t k0 = static_cast<std::size_t>((rs - start_addr) / cfg_.page_size);
              std::size_t k1 = static_cast<std::size_t>((re - 1 - start_addr) / cfg_.page_size);
              for (std::size_t k = k0; k <= k1 && (i + k) < j; ++k) {
                victim_dirty[i + k] = 1;
              }
            }
          }
          i = j;
        }
      }

      const bool meas = measuring_.load(std::memory_order_relaxed);
      for (std::size_t idx = 0; idx < victims.size(); ++idx) {
        Slot& s = slots_[victims[idx]];
        if (cfg_.clean_skip && s.has_shadow && victim_dirty[idx] == 0) {
          if (meas) clean_evicts_skipped_.fetch_add(1, std::memory_order_relaxed);
          continue;
        }

        // Compress victim into s.compressed
        const std::size_t old_sz = s.has_shadow ? s.compressed.size() : 0;
        std::size_t comp_sz = 0;
        if (use_zstd_) {
          const std::size_t bound = ZSTD_compressBound(cfg_.page_size);
          s.compressed.resize(bound);
          size_t z = ZSTD_compressCCtx(cctx_, s.compressed.data(), bound,
                                       s.page.pBuf, cfg_.page_size, 1);
          if (ZSTD_isError(z)) {
            handler_errors_.fetch_add(1, std::memory_order_relaxed);
            std::abort();
          }
          comp_sz = z;
        } else {
          const int bound = LZ4_compressBound(static_cast<int>(cfg_.page_size));
          s.compressed.resize(static_cast<std::size_t>(bound));
          int c = LZ4_compress_default(static_cast<const char*>(s.page.pBuf),
                                       s.compressed.data(),
                                       static_cast<int>(cfg_.page_size), bound);
          if (c <= 0) {
            handler_errors_.fetch_add(1, std::memory_order_relaxed);
            std::abort();
          }
          comp_sz = static_cast<std::size_t>(c);
        }
        s.compressed.resize(comp_sz);

        if (!s.has_shadow) {
          raw_compressed_bytes_.fetch_add(cfg_.page_size, std::memory_order_relaxed);
          s.has_shadow = true;
        }
        if (comp_sz >= old_sz) {
          pool_bytes_.fetch_add(comp_sz - old_sz, std::memory_order_relaxed);
        } else {
          pool_bytes_.fetch_sub(old_sz - comp_sz, std::memory_order_relaxed);
        }
        if (meas) dirty_evicts_compressed_.fetch_add(1, std::memory_order_relaxed);
      }

      // Coalesced batch madvise(MADV_DONTNEED)
      std::size_t i = 0;
      while (i < victims.size()) {
        std::size_t j = i + 1;
        while (j < victims.size() && victims[j] == victims[j - 1] + 1) ++j;
        void* run_ptr = slots_[victims[i]].page.pBuf;
        const std::size_t run_bytes = (j - i) * cfg_.page_size;
        if (::madvise(run_ptr, run_bytes, MADV_DONTNEED) != 0) {
          handler_errors_.fetch_add(1, std::memory_order_relaxed);
          std::abort();
        }
        if (meas) madvise_calls_.fetch_add(1, std::memory_order_relaxed);
        i = j;
      }

      resident_bytes_.fetch_sub(victims.size() * cfg_.page_size, std::memory_order_relaxed);
      for (std::size_t sid : victims) {
        slots_[sid].state.store(kEvicted, std::memory_order_release);
      }
    }
  }

  bool resolve_slot_in_handler(std::size_t sid) noexcept {
    Slot& s = slots_[sid];
    const auto& cbuf = s.compressed;
    if (cbuf.empty()) return false;

    if (use_zstd_) {
      size_t z = ZSTD_decompressDCtx(dctx_, staging_buf_.data(), cfg_.page_size,
                                     cbuf.data(), cbuf.size());
      if (ZSTD_isError(z) || z != cfg_.page_size) return false;
    } else {
      int out_n = LZ4_decompress_safe(cbuf.data(), static_cast<char*>(staging_buf_.data()),
                                      static_cast<int>(cbuf.size()),
                                      static_cast<int>(cfg_.page_size));
      if (out_n != static_cast<int>(cfg_.page_size)) return false;
    }

    if (!cfg_.clean_skip && s.has_shadow) {
      pool_bytes_.fetch_sub(s.compressed.size(), std::memory_order_relaxed);
      raw_compressed_bytes_.fetch_sub(cfg_.page_size, std::memory_order_relaxed);
      if (!use_sigbus_) {
        s.compressed.clear();
        s.compressed.shrink_to_fit();
      } else {
        s.compressed.clear();
      }
      s.has_shadow = false;
    }

    resident_bytes_.fetch_add(cfg_.page_size, std::memory_order_relaxed);
    s.state.store(kResident, std::memory_order_release);
    if (measuring_.load(std::memory_order_relaxed)) {
      faults_in_.fetch_add(1, std::memory_order_relaxed);
    }

    const uint64_t copy_mode = cfg_.clean_skip ? UFFDIO_COPY_MODE_WP : 0ULL;
    auto r = uffd_.copy_range(s.page.pBuf, staging_buf_.data(), cfg_.page_size, copy_mode);
    if (r.rc != 0 && r.err != EEXIST) return false;
    return true;
  }

  void start_fault_handler() {
    uzswap::bench::Barrier ready(2);
    fault_thread_ = std::thread([&, this] {
      if (cfg_.pin_handler) uzswap::uffd::pin_current_thread_to_cpu(1);
      ready.arrive_and_wait();

      const auto base = reinterpret_cast<uintptr_t>(region_.data());
      const auto end = base + region_.size_bytes();
      uffd_msg msg{};
      while (!stop_.load(std::memory_order_relaxed)) {
        ssize_t n = ::read(uffd_.fd(), &msg, sizeof(msg));
        if (n != static_cast<ssize_t>(sizeof(msg))) {
          if (!cfg_.pin_handler) {
            pollfd pfd{uffd_.fd(), POLLIN, 0};
            ::poll(&pfd, 1, 10);
          }
          continue;
        }
        const uintptr_t addr = msg.arg.pagefault.address;
        if (addr < base || addr >= end) {
          handler_errors_.fetch_add(1, std::memory_order_relaxed);
          std::abort();
        }
        const std::size_t sid = (addr - base) / cfg_.page_size;
        if (!resolve_slot_in_handler(sid)) {
          handler_errors_.fetch_add(1, std::memory_order_relaxed);
          std::abort();
        }
      }
    });
    ready.arrive_and_wait();
  }

  void start_evictor() {
    evictor_thread_ = std::thread([this] {
      const auto high = static_cast<std::size_t>(static_cast<double>(cfg_.budget_bytes) * cfg_.high_watermark);
      const auto low = static_cast<std::size_t>(static_cast<double>(cfg_.budget_bytes) * cfg_.low_watermark);
      while (!stop_.load(std::memory_order_acquire)) {
        {
          std::unique_lock<std::mutex> lk(evict_wait_mu_);
          evict_cv_.wait_for(lk, std::chrono::milliseconds(5), [&] {
            return stop_.load(std::memory_order_acquire) || current_total_bytes() >= high;
          });
        }
        if (stop_.load(std::memory_order_acquire)) break;
        if (current_total_bytes() >= high) {
          std::lock_guard<std::mutex> lk(evict_exec_mu_);
          evict_down_to(low);
        }
      }
    });
  }

  static inline UffdPagePool* g_sigbus_pool_ = nullptr;
  struct sigaction old_sa_{};

  static void sigbus_trampoline(int /*sig*/, siginfo_t* si, void* /*ucontext*/) {
    const int saved_errno = errno;
    UffdPagePool* self = g_sigbus_pool_;
    if (self == nullptr) {
      struct sigaction dfl{};
      dfl.sa_handler = SIG_DFL;
      ::sigaction(SIGBUS, &dfl, nullptr);
      ::raise(SIGBUS);
      ::_exit(128 + SIGBUS);
    }
    const auto addr = reinterpret_cast<uintptr_t>(si->si_addr);
    const auto base = reinterpret_cast<uintptr_t>(self->region_.data());
    if (addr < base || addr >= base + self->region_.size_bytes()) {
      struct sigaction dfl{};
      dfl.sa_handler = SIG_DFL;
      ::sigaction(SIGBUS, &dfl, nullptr);
      ::raise(SIGBUS);
      ::_exit(128 + SIGBUS);
    }
    const std::size_t sid = (addr - base) / self->cfg_.page_size;
    if (!self->resolve_slot_in_handler(sid)) {
      self->handler_errors_.fetch_add(1, std::memory_order_relaxed);
      struct sigaction dfl{};
      dfl.sa_handler = SIG_DFL;
      ::sigaction(SIGBUS, &dfl, nullptr);
      ::raise(SIGBUS);
      ::_exit(128 + SIGBUS);
    }
    errno = saved_errno;
  }

  void install_sigbus() {
    g_sigbus_pool_ = this;
    struct sigaction sa{};
    sa.sa_sigaction = sigbus_trampoline;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (::sigaction(SIGBUS, &sa, &old_sa_) != 0) {
      throw std::runtime_error("sigaction(SIGBUS) failed");
    }
  }

  void uninstall_sigbus() {
    ::sigaction(SIGBUS, &old_sa_, nullptr);
    if (g_sigbus_pool_ == this) g_sigbus_pool_ = nullptr;
  }

  EngineConfig cfg_;
  std::size_t extra_bytes_ = 0;
  MmapRegion region_;
  std::vector<Slot> slots_;
  std::vector<uint8_t> extra_arena_;
  MmapRegion staging_buf_;
  std::vector<page_region> scan_out_;
  std::unordered_map<unsigned int, std::size_t> pgno_to_slot_;
  std::vector<std::size_t> free_slots_;
  std::atomic<std::size_t> next_virgin_slot_{0};
  std::size_t clock_hand_ = 0;

  bool use_zstd_ = false;
  bool use_sigbus_ = false;
  ZSTD_CCtx* cctx_ = nullptr;
  ZSTD_DCtx* dctx_ = nullptr;
  uzswap::uffd::UffdFd uffd_;
  int pm_fd_ = -1;

  std::atomic<bool> stop_{false};
  std::atomic<bool> measuring_{false};
  std::atomic<uint64_t> resident_bytes_{0};
  std::atomic<uint64_t> pool_bytes_{0};
  std::atomic<uint64_t> raw_compressed_bytes_{0};
  std::atomic<uint64_t> faults_in_{0};
  std::atomic<uint64_t> clean_evicts_skipped_{0};
  std::atomic<uint64_t> dirty_evicts_compressed_{0};
  std::atomic<uint64_t> sync_evict_fallbacks_{0};
  std::atomic<uint64_t> madvise_calls_{0};
  std::atomic<uint64_t> pagemap_scans_{0};
  std::atomic<uint64_t> handler_errors_{0};

  std::thread fault_thread_;
  std::thread evictor_thread_;
  std::mutex evict_wait_mu_;
  std::mutex evict_exec_mu_;
  std::condition_variable evict_cv_;
};

// SQLite sqlite3_pcache_methods2 bridge
struct SqlitePcacheBridge {
  static inline sqlite3_pcache_methods2 default_methods{};
  static inline EngineConfig active_cfg{};
  static inline UffdPagePool* last_pool = nullptr;

  struct Handle {
    bool is_uffd = false;
    sqlite3_pcache* fallback = nullptr;
    std::unique_ptr<UffdPagePool> pool;
  };

  static int xInit(void* arg) { return default_methods.xInit(arg); }
  static void xShutdown(void* arg) { default_methods.xShutdown(arg); }

  static sqlite3_pcache* xCreate(int szPage, int szExtra, int bPurgeable) {
    auto* h = new Handle();
    if (bPurgeable && static_cast<std::size_t>(szPage) == active_cfg.page_size) {
      h->is_uffd = true;
      h->pool = std::make_unique<UffdPagePool>(active_cfg, static_cast<std::size_t>(szExtra));
      last_pool = h->pool.get();
    } else {
      h->is_uffd = false;
      h->fallback = default_methods.xCreate(szPage, szExtra, bPurgeable);
    }
    return reinterpret_cast<sqlite3_pcache*>(h);
  }

  static void xCachesize(sqlite3_pcache* p, int nCachesize) {
    auto* h = reinterpret_cast<Handle*>(p);
    if (!h->is_uffd) default_methods.xCachesize(h->fallback, nCachesize);
  }

  static int xPagecount(sqlite3_pcache* p) {
    auto* h = reinterpret_cast<Handle*>(p);
    return h->is_uffd ? h->pool->page_count() : default_methods.xPagecount(h->fallback);
  }

  static sqlite3_pcache_page* xFetch(sqlite3_pcache* p, unsigned key, int createFlag) {
    auto* h = reinterpret_cast<Handle*>(p);
    return h->is_uffd ? h->pool->fetch(key, createFlag)
                      : default_methods.xFetch(h->fallback, key, createFlag);
  }

  static void xUnpin(sqlite3_pcache* p, sqlite3_pcache_page* pPage, int discard) {
    auto* h = reinterpret_cast<Handle*>(p);
    if (h->is_uffd) h->pool->unpin(pPage, discard);
    else default_methods.xUnpin(h->fallback, pPage, discard);
  }

  static void xRekey(sqlite3_pcache* p, sqlite3_pcache_page* pPage, unsigned oldKey, unsigned newKey) {
    auto* h = reinterpret_cast<Handle*>(p);
    if (h->is_uffd) h->pool->rekey(pPage, oldKey, newKey);
    else default_methods.xRekey(h->fallback, pPage, oldKey, newKey);
  }

  static void xTruncate(sqlite3_pcache* p, unsigned iLimit) {
    auto* h = reinterpret_cast<Handle*>(p);
    if (h->is_uffd) h->pool->truncate(iLimit);
    else default_methods.xTruncate(h->fallback, iLimit);
  }

  static void xDestroy(sqlite3_pcache* p) {
    auto* h = reinterpret_cast<Handle*>(p);
    if (h->is_uffd) {
      if (last_pool == h->pool.get()) last_pool = nullptr;
    } else {
      default_methods.xDestroy(h->fallback);
    }
    delete h;
  }

  static void xShrink(sqlite3_pcache* p) {
    auto* h = reinterpret_cast<Handle*>(p);
    if (!h->is_uffd && default_methods.xShrink) default_methods.xShrink(h->fallback);
  }

  static void install(const EngineConfig& cfg) {
    active_cfg = cfg;
    last_pool = nullptr;
    if (sqlite3_config(SQLITE_CONFIG_GETPCACHE2, &default_methods) != SQLITE_OK) {
      throw std::runtime_error("SQLITE_CONFIG_GETPCACHE2 failed");
    }
    sqlite3_pcache_methods2 m{};
    m.iVersion = 1;
    m.pArg = default_methods.pArg;
    m.xInit = xInit;
    m.xShutdown = xShutdown;
    m.xCreate = xCreate;
    m.xCachesize = xCachesize;
    m.xPagecount = xPagecount;
    m.xFetch = xFetch;
    m.xUnpin = xUnpin;
    m.xRekey = xRekey;
    m.xTruncate = xTruncate;
    m.xDestroy = xDestroy;
    m.xShrink = xShrink;
    if (sqlite3_config(SQLITE_CONFIG_PCACHE2, &m) != SQLITE_OK) {
      throw std::runtime_error("SQLITE_CONFIG_PCACHE2 failed");
    }
  }
};

}  // namespace uzswap::sqlite_limit
