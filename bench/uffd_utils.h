#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "uzswap/memory_region.h"

namespace uzswap::uffd {

inline uint64_t now_ns() noexcept {
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

inline bool pin_current_thread_to_cpu(int cpu_id) noexcept {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu_id, &set);
  return ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set) == 0;
}

// Reads the aggregate x86 TLB shootdown interrupt count from /proc/interrupts.
// Returns 0 if the TLB line is unavailable on this kernel/architecture.
inline uint64_t read_tlb_shootdowns() noexcept {
  std::ifstream in("/proc/interrupts");
  if (!in) return 0;
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    std::string label;
    if (!(iss >> label)) continue;
    if (label == "TLB:") {
      uint64_t sum = 0;
      uint64_t val = 0;
      while (iss >> val) sum += val;
      return sum;
    }
  }
  return 0;
}

class UffdFd {
 public:
  static constexpr int kMaxEagainRetries = 1000;

  UffdFd() = default;

  explicit UffdFd(int flags, uint64_t requested_features = 0) {
    open(flags, requested_features);
  }

  ~UffdFd() { close(); }

  UffdFd(const UffdFd&) = delete;
  UffdFd& operator=(const UffdFd&) = delete;

  UffdFd(UffdFd&& other) noexcept
      : fd_(other.fd_), supported_features_(other.supported_features_) {
    other.fd_ = -1;
    other.supported_features_ = 0;
  }

  UffdFd& operator=(UffdFd&& other) noexcept {
    if (this != &other) {
      close();
      fd_ = other.fd_;
      supported_features_ = other.supported_features_;
      other.fd_ = -1;
      other.supported_features_ = 0;
    }
    return *this;
  }

  void open(int flags, uint64_t requested_features = 0) {
    close();
    long raw = ::syscall(__NR_userfaultfd, flags);
    if (raw < 0) {
      throw std::runtime_error(std::string("userfaultfd() failed: ") + std::strerror(errno));
    }
    fd_ = static_cast<int>(raw);

    uffdio_api api{};
    api.api = UFFD_API;
    api.features = requested_features;
    if (::ioctl(fd_, UFFDIO_API, &api) != 0) {
      int err = errno;
      close();
      throw std::runtime_error(std::string("UFFDIO_API failed: ") + std::strerror(err));
    }
    supported_features_ = api.features;
  }

  void close() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  int fd() const noexcept { return fd_; }
  uint64_t features() const noexcept { return supported_features_; }

  void register_range(void* start, std::size_t len, uint64_t mode) const {
    uffdio_register reg{};
    reg.range.start = reinterpret_cast<uint64_t>(start);
    reg.range.len = len;
    reg.mode = mode;
    if (::ioctl(fd_, UFFDIO_REGISTER, &reg) != 0) {
      throw std::runtime_error(std::string("UFFDIO_REGISTER failed: ") + std::strerror(errno));
    }
  }

  void unregister_range(void* start, std::size_t len) const {
    uffdio_range range{};
    range.start = reinterpret_cast<uint64_t>(start);
    range.len = len;
    if (::ioctl(fd_, UFFDIO_UNREGISTER, &range) != 0) {
      throw std::runtime_error(std::string("UFFDIO_UNREGISTER failed: ") + std::strerror(errno));
    }
  }

  void writeprotect(void* start, std::size_t len, bool enable_wp) const {
    uffdio_writeprotect wp{};
    wp.range.start = reinterpret_cast<uint64_t>(start);
    wp.range.len = len;
    wp.mode = enable_wp ? UFFDIO_WRITEPROTECT_MODE_WP : 0;
    if (::ioctl(fd_, UFFDIO_WRITEPROTECT, &wp) != 0) {
      throw std::runtime_error(std::string("UFFDIO_WRITEPROTECT failed: ") +
                               std::strerror(errno));
    }
  }

  struct ResolveResult {
    int rc = 0;           // 0 on full completion, -1 on error
    int err = 0;          // errno if rc != 0
    std::size_t done = 0; // actual bytes resolved
  };

  // Handles partial completions and bounded -EAGAIN retries cleanly.
  ResolveResult copy_range(void* dst, const void* src, std::size_t len,
                           uint64_t mode = 0) const noexcept {
    ResolveResult res{};
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    int eagain_retries = 0;
    while (res.done < len) {
      uffdio_copy c{};
      c.dst = reinterpret_cast<uint64_t>(d + res.done);
      c.src = reinterpret_cast<uint64_t>(s + res.done);
      c.len = len - res.done;
      c.mode = mode;
      int rc = ::ioctl(fd_, UFFDIO_COPY, &c);
      if (c.copy > 0) {
        res.done += static_cast<std::size_t>(c.copy);
        eagain_retries = 0;
      }
      if (rc == 0) continue;
      if (errno == EAGAIN && ++eagain_retries <= kMaxEagainRetries) {
        ::sched_yield();
        continue;
      }
      res.rc = -1;
      res.err = errno;
      return res;
    }
    return res;
  }

  ResolveResult move_range(void* dst, void* src, std::size_t len,
                           uint64_t mode = 0) const noexcept {
    ResolveResult res{};
    auto* d = static_cast<uint8_t*>(dst);
    auto* s = static_cast<uint8_t*>(src);
    int eagain_retries = 0;
    while (res.done < len) {
      uffdio_move m{};
      m.dst = reinterpret_cast<uint64_t>(d + res.done);
      m.src = reinterpret_cast<uint64_t>(s + res.done);
      m.len = len - res.done;
      m.mode = mode;
      int rc = ::ioctl(fd_, UFFDIO_MOVE, &m);
      if (m.move > 0) {
        res.done += static_cast<std::size_t>(m.move);
        eagain_retries = 0;
      }
      if (rc == 0) continue;
      if (errno == EAGAIN && ++eagain_retries <= kMaxEagainRetries) {
        ::sched_yield();
        continue;
      }
      res.rc = -1;
      res.err = errno;
      return res;
    }
    return res;
  }

  ResolveResult zeropage_range(void* dst, std::size_t len, uint64_t mode = 0) const noexcept {
    ResolveResult res{};
    auto* d = static_cast<uint8_t*>(dst);
    int eagain_retries = 0;
    while (res.done < len) {
      uffdio_zeropage z{};
      z.range.start = reinterpret_cast<uint64_t>(d + res.done);
      z.range.len = len - res.done;
      z.mode = mode;
      int rc = ::ioctl(fd_, UFFDIO_ZEROPAGE, &z);
      if (z.zeropage > 0) {
        res.done += static_cast<std::size_t>(z.zeropage);
        eagain_retries = 0;
      }
      if (rc == 0) continue;
      if (errno == EAGAIN && ++eagain_retries <= kMaxEagainRetries) {
        ::sched_yield();
        continue;
      }
      res.rc = -1;
      res.err = errno;
      return res;
    }
    return res;
  }

  int copy_raw(void* dst, const void* src, std::size_t len, uint64_t mode = 0) const noexcept {
    return copy_range(dst, src, len, mode).rc;
  }

  int move_raw(void* dst, void* src, std::size_t len, uint64_t mode = 0) const noexcept {
    return move_range(dst, src, len, mode).rc;
  }

  int zeropage_raw(void* dst, std::size_t len, uint64_t mode = 0) const noexcept {
    return zeropage_range(dst, len, mode).rc;
  }

 private:
  int fd_ = -1;
  uint64_t supported_features_ = 0;
};

inline std::size_t count_resident_pages(void* base, std::size_t size_bytes) {
  const std::size_t n = size_bytes / kPageSize;
  std::vector<unsigned char> vec(n, 0);
  if (::mincore(base, size_bytes, vec.data()) != 0) {
    throw std::runtime_error(std::string("mincore failed: ") + std::strerror(errno));
  }
  std::size_t res = 0;
  for (unsigned char c : vec) {
    if (c & 1U) ++res;
  }
  return res;
}

inline std::size_t scan_pagemap_written(void* base, std::size_t size_bytes, bool reset_wp) {
  int pm_fd = ::open("/proc/self/pagemap", O_RDONLY);
  if (pm_fd < 0) {
    throw std::runtime_error(std::string("open(/proc/self/pagemap) failed: ") +
                             std::strerror(errno));
  }
  const std::size_t num_pages = size_bytes / kPageSize;
  std::vector<page_region> out(num_pages);
  pm_scan_arg arg{};
  arg.size = sizeof(arg);
  arg.flags = PM_SCAN_CHECK_WPASYNC | (reset_wp ? PM_SCAN_WP_MATCHING : 0ULL);
  arg.start = reinterpret_cast<uint64_t>(base);
  arg.end = arg.start + size_bytes;
  arg.vec = reinterpret_cast<uint64_t>(out.data());
  arg.vec_len = out.size();
  arg.category_mask = PAGE_IS_WRITTEN;
  arg.return_mask = PAGE_IS_WRITTEN;

  long nreg = ::ioctl(pm_fd, PAGEMAP_SCAN, &arg);
  int err = errno;
  ::close(pm_fd);
  if (nreg < 0) {
    throw std::runtime_error(std::string("PAGEMAP_SCAN failed: ") + std::strerror(err));
  }
  std::size_t found = 0;
  for (long i = 0; i < nreg; ++i) {
    found += (out[i].end - out[i].start) / kPageSize;
  }
  return found;
}

}  // namespace uzswap::uffd
