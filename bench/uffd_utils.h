#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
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

class UffdFd {
 public:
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

  int copy_raw(void* dst, const void* src, std::size_t len, uint64_t mode = 0) const noexcept {
    uffdio_copy c{};
    c.dst = reinterpret_cast<uint64_t>(dst);
    c.src = reinterpret_cast<uint64_t>(src);
    c.len = len;
    c.mode = mode;
    return ::ioctl(fd_, UFFDIO_COPY, &c);
  }

  int move_raw(void* dst, void* src, std::size_t len, uint64_t mode = 0) const noexcept {
    uffdio_move m{};
    m.dst = reinterpret_cast<uint64_t>(dst);
    m.src = reinterpret_cast<uint64_t>(src);
    m.len = len;
    m.mode = mode;
    return ::ioctl(fd_, UFFDIO_MOVE, &m);
  }

  int zeropage_raw(void* dst, std::size_t len, uint64_t mode = 0) const noexcept {
    uffdio_zeropage z{};
    z.range.start = reinterpret_cast<uint64_t>(dst);
    z.range.len = len;
    z.mode = mode;
    return ::ioctl(fd_, UFFDIO_ZEROPAGE, &z);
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

}  // namespace uzswap::uffd
