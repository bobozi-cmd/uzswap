#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

namespace uzswap {

constexpr std::size_t kPageSize = 4096;

// Backend-agnostic virtual memory region abstraction.
// Kernel baselines use MmapRegion; future directions (uffd / mprotect / ublk)
// can plug into the exact same benchmark harness through this interface.
class IMemoryRegion {
 public:
  virtual ~IMemoryRegion() = default;

  virtual void* data() noexcept = 0;
  virtual const void* data() const noexcept = 0;
  virtual std::size_t size_bytes() const noexcept = 0;
  virtual std::string backend_name() const = 0;

  std::size_t num_pages() const noexcept { return size_bytes() / kPageSize; }

  uint8_t* page_ptr(std::size_t page_idx) noexcept {
    return static_cast<uint8_t*>(data()) + page_idx * kPageSize;
  }

  const uint8_t* page_ptr(std::size_t page_idx) const noexcept {
    return static_cast<const uint8_t*>(data()) + page_idx * kPageSize;
  }
};

// Standard anonymous private mmap region backed by Linux VM (RAM / swap / zswap).
class MmapRegion final : public IMemoryRegion {
 public:
  explicit MmapRegion(std::size_t size_bytes) : size_bytes_(align_up(size_bytes)) {
    if (size_bytes_ == 0) {
      throw std::invalid_argument("MmapRegion size must be > 0");
    }
    void* p = ::mmap(nullptr, size_bytes_, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
      throw std::runtime_error("mmap failed for size " + std::to_string(size_bytes_));
    }
    base_ = p;
  }

  ~MmapRegion() override {
    if (base_ != nullptr) {
      ::munmap(base_, size_bytes_);
      base_ = nullptr;
    }
  }

  MmapRegion(const MmapRegion&) = delete;
  MmapRegion& operator=(const MmapRegion&) = delete;

  void* data() noexcept override { return base_; }
  const void* data() const noexcept override { return base_; }
  std::size_t size_bytes() const noexcept override { return size_bytes_; }
  std::string backend_name() const override { return "mmap"; }

 private:
  static std::size_t align_up(std::size_t n) noexcept {
    return (n + kPageSize - 1) & ~(kPageSize - 1);
  }

  void* base_ = nullptr;
  std::size_t size_bytes_ = 0;
};

}  // namespace uzswap
