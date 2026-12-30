#include <gtest/gtest.h>
#include <lz4.h>

#include <atomic>
#include <csignal>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <vector>

#include "data_pattern.h"
#include "sync_barrier.h"
#include "uffd_utils.h"
#include "uzswap/memory_region.h"

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::Barrier;
using uzswap::bench::DataPattern;
using uzswap::uffd::UffdFd;

TEST(UffdProbeTest, KernelFeatureSupport) {
  UffdFd uffd(O_CLOEXEC | O_NONBLOCK,
              UFFD_FEATURE_MOVE | UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_SIGBUS);
  EXPECT_TRUE((uffd.features() & UFFD_FEATURE_MOVE) != 0);
  EXPECT_TRUE((uffd.features() & UFFD_FEATURE_WP_ASYNC) != 0);
  EXPECT_TRUE((uffd.features() & UFFD_FEATURE_SIGBUS) != 0);
}

TEST(UffdProbeTest, CopyAndMovePreservePageIntegrity) {
  constexpr std::size_t kPages = 16;
  constexpr std::size_t kBytes = kPages * kPageSize;

  for (bool use_move : {false, true}) {
    MmapRegion dst(kBytes);
    MmapRegion src(kBytes);
    for (std::size_t i = 0; i < kPages; ++i) {
      uzswap::bench::fill_page(src.page_ptr(i), i, DataPattern::kHigh, 99);
    }
    ASSERT_EQ(::madvise(dst.data(), kBytes, MADV_DONTNEED), 0);
    ASSERT_EQ(uzswap::uffd::count_resident_pages(dst.data(), kBytes), 0U);

    UffdFd uffd(O_CLOEXEC | O_NONBLOCK, use_move ? UFFD_FEATURE_MOVE : 0);
    uffd.register_range(dst.data(), kBytes, UFFDIO_REGISTER_MODE_MISSING);

    std::atomic<bool> stop{false};
    Barrier ready(2);
    std::thread handler([&] {
      ready.arrive_and_wait();
      uffd_msg msg{};
      while (!stop.load(std::memory_order_relaxed)) {
        if (::read(uffd.fd(), &msg, sizeof(msg)) != static_cast<ssize_t>(sizeof(msg))) {
          continue;
        }
        const uintptr_t addr = msg.arg.pagefault.address & ~(kPageSize - 1);
        const std::size_t idx =
            (addr - reinterpret_cast<uintptr_t>(dst.data())) / kPageSize;
        int rc = use_move ? uffd.move_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize)
                          : uffd.copy_raw(reinterpret_cast<void*>(addr), src.page_ptr(idx), kPageSize);
        EXPECT_EQ(rc, 0);
      }
    });

    ready.arrive_and_wait();
    for (std::size_t i = 0; i < kPages; ++i) {
      EXPECT_TRUE(uzswap::bench::verify_page(dst.page_ptr(i), i)) << "use_move=" << use_move;
    }
    stop.store(true);
    handler.join();
    EXPECT_EQ(uzswap::uffd::count_resident_pages(dst.data(), kBytes), kPages);
  }
}

TEST(UffdProbeTest, PagemapScanExactDirtySetAndReset) {
  // Regression test for PR #3 P0-4:
  // Verify PAGEMAP_SCAN with PAGE_IS_WRITTEN distinguishes sparse-written pages
  // from both read-hot and cold pages (exact per-page bitmap), and resets to 0.
  constexpr std::size_t kPages = 256;
  constexpr std::size_t kBytes = kPages * kPageSize;
  MmapRegion reg(kBytes);
  for (std::size_t i = 0; i < kPages; ++i) reg.page_ptr(i)[0] = 1;

  UffdFd uffd(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_WP_ASYNC);
  uffd.register_range(reg.data(), kBytes,
                      UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP);
  uffd.writeprotect(reg.data(), kBytes, true);

  std::vector<uint8_t> expected_bitmap(kPages, 0);
  uint64_t read_sink = 0;
  for (std::size_t i = 0; i < kPages; ++i) {
    if (i % 4 == 0) {
      reg.page_ptr(i)[0] = 2;  // sparse-written
      expected_bitmap[i] = 1;
    } else if (i % 4 == 1) {
      // read-hot (must NOT be reported as PAGE_IS_WRITTEN)
      for (int r = 0; r < 8; ++r) {
        read_sink += static_cast<volatile uint8_t*>(reg.page_ptr(i))[0];
      }
    }
    // i % 4 == 2 or 3: cold untouched
  }
  (void)read_sink;

  int pm_fd = ::open("/proc/self/pagemap", O_RDONLY);
  ASSERT_GE(pm_fd, 0);
  std::vector<page_region> out(kPages);
  pm_scan_arg arg{};
  arg.size = sizeof(arg);
  arg.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
  arg.start = reinterpret_cast<uint64_t>(reg.data());
  arg.end = arg.start + kBytes;
  arg.vec = reinterpret_cast<uint64_t>(out.data());
  arg.vec_len = out.size();
  arg.category_mask = PAGE_IS_WRITTEN;
  arg.return_mask = PAGE_IS_WRITTEN;

  long nreg = ::ioctl(pm_fd, PAGEMAP_SCAN, &arg);
  ASSERT_GE(nreg, 0);

  std::vector<uint8_t> found_bitmap(kPages, 0);
  const uint64_t base = reinterpret_cast<uint64_t>(reg.data());
  for (long i = 0; i < nreg; ++i) {
    const std::size_t s = (out[i].start - base) / kPageSize;
    const std::size_t e = (out[i].end - base) / kPageSize;
    for (std::size_t p = s; p < e; ++p) found_bitmap[p] = 1;
  }
  EXPECT_EQ(found_bitmap, expected_bitmap);

  // Post-reset rescan must report 0 dirty pages
  arg.walk_end = 0;
  long rescan_nreg = ::ioctl(pm_fd, PAGEMAP_SCAN, &arg);
  ::close(pm_fd);
  ASSERT_GE(rescan_nreg, 0);
  std::size_t rescan_pages = 0;
  for (long i = 0; i < rescan_nreg; ++i) {
    rescan_pages += (out[i].end - out[i].start) / kPageSize;
  }
  EXPECT_EQ(rescan_pages, 0U);
}

TEST(UffdProbeTest, ResolveRangeHandlesMultiPageAndInvalidError) {
  constexpr std::size_t kPages = 4;
  constexpr std::size_t kBytes = kPages * kPageSize;

  MmapRegion dst(kBytes);
  MmapRegion src(kBytes);
  for (std::size_t i = 0; i < kPages; ++i) {
    uzswap::bench::fill_page(src.page_ptr(i), i, DataPattern::kHigh, 77);
  }
  ASSERT_EQ(::madvise(dst.data(), kBytes, MADV_DONTNEED), 0);

  UffdFd uffd(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_MOVE);
  uffd.register_range(dst.data(), kBytes, UFFDIO_REGISTER_MODE_MISSING);

  auto r = uffd.move_range(dst.data(), src.data(), kBytes);
  EXPECT_EQ(r.rc, 0);
  EXPECT_EQ(r.done, kBytes);
  for (std::size_t i = 0; i < kPages; ++i) {
    EXPECT_TRUE(uzswap::bench::verify_page(dst.page_ptr(i), i));
  }

  // Attempting to copy into an already-present range must return EEXIST (non-zero rc)
  auto r_dup = uffd.copy_range(dst.data(), src.data(), kPageSize);
  EXPECT_NE(r_dup.rc, 0);
  EXPECT_EQ(r_dup.err, EEXIST);
}

TEST(UffdProbeTest, MissingAndWpAsyncCopyModeWpBehavior) {
  // Regression test for PR #3 Round-2 P1-4:
  // Verify how MISSING + WP_ASYNC interacts with UFFDIO_COPY, UFFDIO_COPY_MODE_WP, and UFFDIO_MOVE.
  constexpr std::size_t kPages = 8;
  constexpr std::size_t kBytes = kPages * kPageSize;

  MmapRegion dst(kBytes);
  MmapRegion src(kBytes);
  for (std::size_t i = 0; i < kPages; ++i) {
    uzswap::bench::fill_page(src.page_ptr(i), i, DataPattern::kHigh, 55);
  }
  ASSERT_EQ(::madvise(dst.data(), kBytes, MADV_DONTNEED), 0);

  UffdFd uffd(O_CLOEXEC | O_NONBLOCK, UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_MOVE);
  uffd.register_range(dst.data(), kBytes,
                      UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP);

  // 1. Plain UFFDIO_COPY (without UFFDIO_COPY_MODE_WP) installs page without uffd-wp bit,
  //    so PAGEMAP_SCAN(PAGE_IS_WRITTEN) reports it as dirty immediately.
  auto r_plain = uffd.copy_range(dst.page_ptr(0), src.page_ptr(0), kPageSize, 0);
  ASSERT_EQ(r_plain.rc, 0);
  EXPECT_EQ(uzswap::uffd::scan_pagemap_written(dst.page_ptr(0), kPageSize, false), 1U);

  // 2. UFFDIO_COPY with UFFDIO_COPY_MODE_WP installs page write-protected,
  //    so PAGEMAP_SCAN reports 0 dirty until the application actually writes to it!
  auto r_wp = uffd.copy_range(dst.page_ptr(1), src.page_ptr(1), kPageSize, UFFDIO_COPY_MODE_WP);
  ASSERT_EQ(r_wp.rc, 0);
  EXPECT_EQ(uzswap::uffd::scan_pagemap_written(dst.page_ptr(1), kPageSize, false), 0U);
  // Read does not mark dirty
  volatile uint8_t b = dst.page_ptr(1)[0];
  (void)b;
  EXPECT_EQ(uzswap::uffd::scan_pagemap_written(dst.page_ptr(1), kPageSize, false), 0U);
  // Write flips PAGE_IS_WRITTEN to 1
  dst.page_ptr(1)[0] = 0xAA;
  EXPECT_EQ(uzswap::uffd::scan_pagemap_written(dst.page_ptr(1), kPageSize, true), 1U);
  // After reset, rescan is 0
  EXPECT_EQ(uzswap::uffd::scan_pagemap_written(dst.page_ptr(1), kPageSize, false), 0U);
}

}  // namespace
