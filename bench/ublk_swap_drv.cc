// uzswap_ublk_drv: Direction C — Linux 7.0 ublk (io_uring) userspace compressed swap block device
// Modes:
//   --mode ram_raw   : Uncompressed in-memory ublk block device (measures pure swap+blk-mq+io_uring floor)
//   --mode ram_lz4   : Per-4KB-page LZ4 compressed in-memory ublk swap device
//   --mode ram_zstd  : Per-4KB-page Zstd (level 1) compressed in-memory ublk swap device
//
// Deadlock safety: locks daemon memory with mlockall(MCL_CURRENT | MCL_FUTURE) after pre-allocating
// buffers so the ublk daemon can never be swapped onto itself.

#include <liburing.h>
#include <linux/ublk_cmd.h>
#include <lz4.h>
#include <zstd.h>

#include <atomic>
#include <cerrno>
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
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "sync_barrier.h"
#include "uzswap/memory_region.h"

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::Barrier;

constexpr uint32_t kQueueDepth = 64;
constexpr uint32_t kMaxIoBufBytes = 512 * 1024;  // 512 KiB max single I/O

std::atomic<bool> g_stop_requested{false};

void handle_signal(int /*sig*/) {
  g_stop_requested.store(true, std::memory_order_release);
}

struct DrvArgs {
  std::string mode = "ram_lz4";  // ram_raw | ram_lz4 | ram_zstd
  std::size_t size_mb = 1024;    // 1 GiB virtual block device
  int dev_id = 0;
  std::string ready_file;
  std::string stats_file;
};

DrvArgs parse_args(int argc, char** argv) {
  DrvArgs a;
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    auto val = [&](const char* f) -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + f);
      return argv[++i];
    };
    if (k == "--mode") a.mode = val("--mode");
    else if (k == "--size-mb") a.size_mb = std::stoull(val("--size-mb"));
    else if (k == "--dev-id") a.dev_id = std::stoi(val("--dev-id"));
    else if (k == "--ready-file") a.ready_file = val("--ready-file");
    else if (k == "--stats-file") a.stats_file = val("--stats-file");
    else throw std::invalid_argument("Unknown flag: " + k);
  }
  return a;
}

int ctrl_cmd(io_uring* ring, int ctrl_fd, uint32_t cmd_op,
             const ublksrv_ctrl_cmd& cmd_data) {
  io_uring_sqe* sqe = io_uring_get_sqe(ring);
  if (!sqe) return -ENOMEM;
  std::memset(sqe, 0, sizeof(*sqe));
  sqe->opcode = IORING_OP_URING_CMD;
  sqe->fd = ctrl_fd;
  sqe->cmd_op = cmd_op;
  std::memcpy(sqe->cmd, &cmd_data, sizeof(cmd_data));

  int rc = io_uring_submit(ring);
  if (rc < 0) return rc;

  io_uring_cqe* cqe = nullptr;
  rc = io_uring_wait_cqe(ring, &cqe);
  if (rc < 0) return rc;
  int res = cqe->res;
  io_uring_cqe_seen(ring, cqe);
  return res;
}

// ============================================================================
// In-memory 4KB-page store (raw / LZ4 / Zstd)
// ============================================================================
class PageStore {
 public:
  PageStore(const std::string& mode, std::size_t size_mb)
      : mode_(mode),
        num_pages_((size_mb * 1024ULL * 1024ULL) / kPageSize),
        is_raw_(mode == "ram_raw"),
        is_zstd_(mode == "ram_zstd") {
    if (is_raw_) {
      raw_region_ = std::make_unique<MmapRegion>(num_pages_ * kPageSize);
    } else {
      pages_.resize(num_pages_);
      if (is_zstd_) {
        cctx_ = ZSTD_createCCtx();
        dctx_ = ZSTD_createDCtx();
      }
    }
  }

  ~PageStore() {
    if (cctx_) ZSTD_freeCCtx(cctx_);
    if (dctx_) ZSTD_freeDCtx(dctx_);
  }

  void write_pages(uint64_t start_page, uint32_t count, const uint8_t* src) {
    writes_++;
    write_pages_ += count;
    if (is_raw_) {
      std::memcpy(raw_region_->page_ptr(start_page), src, static_cast<std::size_t>(count) * kPageSize);
      return;
    }

    const int lz4_bound = LZ4_compressBound(static_cast<int>(kPageSize));
    const std::size_t zstd_bound = ZSTD_compressBound(kPageSize);

    for (uint32_t i = 0; i < count; ++i) {
      const uint64_t p = start_page + i;
      if (p >= num_pages_) break;
      const uint8_t* in = src + static_cast<std::size_t>(i) * kPageSize;
      auto& slot = pages_[p];
      const std::size_t old_sz = slot.size();
      const bool was_present = !slot.empty();

      if (is_zstd_) {
        slot.resize(zstd_bound);
        size_t z = ZSTD_compressCCtx(cctx_, slot.data(), zstd_bound, in, kPageSize, 1);
        if (ZSTD_isError(z) || z >= kPageSize) {
          slot.resize(kPageSize);
          std::memcpy(slot.data(), in, kPageSize);
        } else {
          slot.resize(z);
        }
      } else {
        slot.resize(static_cast<std::size_t>(lz4_bound));
        int c = LZ4_compress_default(reinterpret_cast<const char*>(in), slot.data(),
                                     static_cast<int>(kPageSize), lz4_bound);
        if (c <= 0 || c >= static_cast<int>(kPageSize)) {
          slot.resize(kPageSize);
          std::memcpy(slot.data(), in, kPageSize);
        } else {
          slot.resize(static_cast<std::size_t>(c));
        }
      }

      if (!was_present) ++stored_pages_;
      pool_bytes_ = pool_bytes_ - old_sz + slot.size();
    }
  }

  void read_pages(uint64_t start_page, uint32_t count, uint8_t* dst) {
    reads_++;
    read_pages_ += count;
    if (is_raw_) {
      std::memcpy(dst, raw_region_->page_ptr(start_page), static_cast<std::size_t>(count) * kPageSize);
      return;
    }

    for (uint32_t i = 0; i < count; ++i) {
      const uint64_t p = start_page + i;
      uint8_t* out = dst + static_cast<std::size_t>(i) * kPageSize;
      if (p >= num_pages_ || pages_[p].empty()) {
        std::memset(out, 0, kPageSize);
        continue;
      }
      const auto& slot = pages_[p];
      if (slot.size() == kPageSize) {
        std::memcpy(out, slot.data(), kPageSize);
      } else if (is_zstd_) {
        size_t z = ZSTD_decompressDCtx(dctx_, out, kPageSize, slot.data(), slot.size());
        if (ZSTD_isError(z) || z != kPageSize) std::memset(out, 0, kPageSize);
      } else {
        int n = LZ4_decompress_safe(slot.data(), reinterpret_cast<char*>(out),
                                    static_cast<int>(slot.size()), static_cast<int>(kPageSize));
        if (n != static_cast<int>(kPageSize)) std::memset(out, 0, kPageSize);
      }
    }
  }

  void discard_pages(uint64_t start_page, uint32_t count) {
    if (is_raw_) return;
    for (uint32_t i = 0; i < count; ++i) {
      const uint64_t p = start_page + i;
      if (p >= num_pages_ || pages_[p].empty()) continue;
      pool_bytes_ -= pages_[p].size();
      pages_[p].clear();
      pages_[p].shrink_to_fit();
      --stored_pages_;
    }
  }

  uint64_t reads() const noexcept { return reads_; }
  uint64_t writes() const noexcept { return writes_; }
  uint64_t read_pages_cnt() const noexcept { return read_pages_; }
  uint64_t write_pages_cnt() const noexcept { return write_pages_; }
  uint64_t stored_pages() const noexcept { return stored_pages_; }
  uint64_t pool_bytes() const noexcept { return pool_bytes_; }

 private:
  std::string mode_;
  std::size_t num_pages_ = 0;
  bool is_raw_ = false;
  bool is_zstd_ = false;
  std::unique_ptr<MmapRegion> raw_region_;
  std::vector<std::vector<char>> pages_;
  ZSTD_CCtx* cctx_ = nullptr;
  ZSTD_DCtx* dctx_ = nullptr;

  uint64_t reads_ = 0;
  uint64_t writes_ = 0;
  uint64_t read_pages_ = 0;
  uint64_t write_pages_ = 0;
  uint64_t stored_pages_ = 0;
  uint64_t pool_bytes_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
  try {
    const DrvArgs args = parse_args(argc, argv);
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    // Pre-allocate storage before mlockall
    PageStore store(args.mode, args.size_mb);

    int ctrl_fd = ::open("/dev/ublk-control", O_RDWR);
    if (ctrl_fd < 0) {
      throw std::runtime_error(std::string("open(/dev/ublk-control) failed: ") + std::strerror(errno));
    }

    io_uring ctrl_ring{};
    io_uring_params cp{};
    cp.flags = IORING_SETUP_SQE128;
    if (io_uring_queue_init_params(16, &ctrl_ring, &cp) < 0) {
      throw std::runtime_error("ctrl io_uring_queue_init_params failed");
    }

    // 1. UBLK_U_CMD_ADD_DEV
    ublksrv_ctrl_dev_info dev_info{};
    dev_info.nr_hw_queues = 1;
    dev_info.queue_depth = kQueueDepth;
    dev_info.max_io_buf_bytes = kMaxIoBufBytes;
    dev_info.dev_id = static_cast<uint32_t>(args.dev_id);
    dev_info.ublksrv_pid = getpid();
    dev_info.flags = UBLK_F_CMD_IOCTL_ENCODE | UBLK_F_URING_CMD_COMP_IN_TASK;

    ublksrv_ctrl_cmd add_cmd{};
    add_cmd.dev_id = dev_info.dev_id;
    add_cmd.queue_id = static_cast<uint16_t>(-1);
    add_cmd.addr = reinterpret_cast<uint64_t>(&dev_info);
    add_cmd.len = sizeof(dev_info);

    int rc = ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_ADD_DEV, add_cmd);
    if (rc < 0) {
      throw std::runtime_error(std::string("UBLK_U_CMD_ADD_DEV failed: ") + std::strerror(-rc));
    }
    const uint32_t dev_id = dev_info.dev_id;

    // 2. UBLK_U_CMD_SET_PARAMS
    ublk_params params{};
    params.len = sizeof(params);
    params.types = UBLK_PARAM_TYPE_BASIC;
    params.basic.attrs = UBLK_ATTR_VOLATILE_CACHE;
    params.basic.logical_bs_shift = 12;   // 4 KiB
    params.basic.physical_bs_shift = 12;  // 4 KiB
    params.basic.io_opt_shift = 12;
    params.basic.io_min_shift = 12;
    params.basic.max_sectors = kMaxIoBufBytes >> 9;
    params.basic.dev_sectors = (args.size_mb * 1024ULL * 1024ULL) >> 9;

    ublksrv_ctrl_cmd setp_cmd{};
    setp_cmd.dev_id = dev_id;
    setp_cmd.queue_id = static_cast<uint16_t>(-1);
    setp_cmd.addr = reinterpret_cast<uint64_t>(&params);
    setp_cmd.len = sizeof(params);
    rc = ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_SET_PARAMS, setp_cmd);
    if (rc < 0) {
      throw std::runtime_error(std::string("UBLK_U_CMD_SET_PARAMS failed: ") + std::strerror(-rc));
    }

    // 3. Open /dev/ublkc<dev_id> and mmap io_desc ring
    std::string cdev_path = "/dev/ublkc" + std::to_string(dev_id);
    int cdev_fd = ::open(cdev_path.c_str(), O_RDWR);
    if (cdev_fd < 0) {
      throw std::runtime_error("open(" + cdev_path + ") failed: " + std::strerror(errno));
    }

    const std::size_t cmd_buf_sz =
        ((kQueueDepth * sizeof(ublksrv_io_desc) + kPageSize - 1) / kPageSize) * kPageSize;
    void* iod_mmap = ::mmap(nullptr, cmd_buf_sz, PROT_READ, MAP_SHARED | MAP_POPULATE,
                            cdev_fd, UBLKSRV_CMD_BUF_OFFSET);
    if (iod_mmap == MAP_FAILED) {
      throw std::runtime_error(std::string("mmap ublkc failed: ") + std::strerror(errno));
    }
    auto* iods = static_cast<const ublksrv_io_desc*>(iod_mmap);

    // Pre-allocate per-tag I/O bounce buffers
    MmapRegion io_bufs(static_cast<std::size_t>(kQueueDepth) * kMaxIoBufBytes);

    // Prevent swap-on-self deadlock!
    if (::mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
      std::cerr << "Warning: mlockall failed: " << std::strerror(errno) << "\n";
    }

    // 4. Start queue worker thread
    Barrier queue_armed(2);
    std::atomic<bool> worker_failed{false};

    std::thread worker([&] {
      io_uring qring{};
      io_uring_params qp{};
      qp.flags = IORING_SETUP_SQE128 | IORING_SETUP_COOP_TASKRUN;
      if (io_uring_queue_init_params(kQueueDepth * 2, &qring, &qp) < 0) {
        worker_failed.store(true);
        queue_armed.arrive_and_wait();
        return;
      }
      int fds[1] = {cdev_fd};
      if (io_uring_register_files(&qring, fds, 1) < 0) {
        worker_failed.store(true);
        io_uring_queue_exit(&qring);
        queue_armed.arrive_and_wait();
        return;
      }

      auto submit_io_cmd = [&](uint32_t op, uint16_t tag, int32_t result) {
        io_uring_sqe* sqe = io_uring_get_sqe(&qring);
        if (!sqe) std::abort();
        std::memset(sqe, 0, sizeof(*sqe));
        sqe->opcode = IORING_OP_URING_CMD;
        sqe->flags = IOSQE_FIXED_FILE;
        sqe->fd = 0;  // fixed file index 0 = cdev_fd
        sqe->cmd_op = op;
        sqe->user_data = tag;
        auto* cmd = reinterpret_cast<ublksrv_io_cmd*>(sqe->cmd);
        cmd->q_id = 0;
        cmd->tag = tag;
        cmd->result = result;
        cmd->addr = reinterpret_cast<uint64_t>(
            static_cast<uint8_t*>(io_bufs.data()) + static_cast<std::size_t>(tag) * kMaxIoBufBytes);
      };

      // Submit initial FETCH_REQ for every tag
      for (uint16_t tag = 0; tag < kQueueDepth; ++tag) {
        submit_io_cmd(UBLK_U_IO_FETCH_REQ, tag, 0);
      }
      io_uring_submit(&qring);
      queue_armed.arrive_and_wait();

      while (true) {
        io_uring_cqe* cqe = nullptr;
        int wrc = io_uring_wait_cqe(&qring, &cqe);
        if (wrc == -EINTR) continue;
        if (wrc < 0) break;

        unsigned head = 0;
        unsigned count = 0;
        bool aborted = false;
        io_uring_for_each_cqe(&qring, head, cqe) {
          ++count;
          const uint16_t tag = static_cast<uint16_t>(cqe->user_data);
          if (cqe->res == UBLK_IO_RES_ABORT || cqe->res < 0) {
            aborted = true;
            continue;
          }

          const ublksrv_io_desc& iod = iods[tag];
          const uint8_t op = ublksrv_get_op(&iod);
          const uint64_t start_page = iod.start_sector >> 3;  // 512B sector -> 4KB page
          const uint32_t nr_pages = iod.nr_sectors >> 3;
          uint8_t* buf = static_cast<uint8_t*>(io_bufs.data()) +
                         static_cast<std::size_t>(tag) * kMaxIoBufBytes;
          int32_t io_res = static_cast<int32_t>(iod.nr_sectors << 9);

          if (op == UBLK_IO_OP_READ) {
            store.read_pages(start_page, nr_pages, buf);
          } else if (op == UBLK_IO_OP_WRITE) {
            store.write_pages(start_page, nr_pages, buf);
          } else if (op == UBLK_IO_OP_DISCARD || op == UBLK_IO_OP_WRITE_ZEROES) {
            store.discard_pages(start_page, nr_pages);
          } else if (op == UBLK_IO_OP_FLUSH) {
            io_res = 0;
          }

          submit_io_cmd(UBLK_U_IO_COMMIT_AND_FETCH_REQ, tag, io_res);
        }
        io_uring_cq_advance(&qring, count);
        if (aborted) break;
        io_uring_submit(&qring);
      }

      io_uring_queue_exit(&qring);
    });

    queue_armed.arrive_and_wait();
    if (worker_failed.load()) throw std::runtime_error("ublk queue worker failed to initialize");

    // 5. UBLK_U_CMD_START_DEV
    ublksrv_ctrl_cmd start_cmd{};
    start_cmd.dev_id = dev_id;
    start_cmd.queue_id = static_cast<uint16_t>(-1);
    start_cmd.data[0] = static_cast<uint64_t>(getpid());
    rc = ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_START_DEV, start_cmd);
    if (rc < 0) {
      throw std::runtime_error(std::string("UBLK_U_CMD_START_DEV failed: ") + std::strerror(-rc));
    }

    if (!args.ready_file.empty()) {
      FILE* rf = std::fopen(args.ready_file.c_str(), "w");
      if (rf) {
        std::fprintf(rf, "/dev/ublkb%u\n", dev_id);
        std::fclose(rf);
      }
    }

    // Wait for SIGTERM / SIGINT
    while (!g_stop_requested.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // 6. Graceful shutdown: STOP_DEV -> join worker -> DEL_DEV
    ublksrv_ctrl_cmd stop_cmd{};
    stop_cmd.dev_id = dev_id;
    stop_cmd.queue_id = static_cast<uint16_t>(-1);
    ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_STOP_DEV, stop_cmd);

    worker.join();

    ublksrv_ctrl_cmd del_cmd{};
    del_cmd.dev_id = dev_id;
    del_cmd.queue_id = static_cast<uint16_t>(-1);
    ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_DEL_DEV, del_cmd);

    ::munmap(iod_mmap, cmd_buf_sz);
    ::close(cdev_fd);
    io_uring_queue_exit(&ctrl_ring);
    ::close(ctrl_fd);

    const double ratio =
        store.pool_bytes() > 0
            ? (static_cast<double>(store.stored_pages() * kPageSize) / static_cast<double>(store.pool_bytes()))
            : 0.0;

    std::string stats_json;
    {
      char buf[512];
      std::snprintf(buf, sizeof(buf),
                    "{\"mode\":\"%s\",\"reads\":%llu,\"writes\":%llu,\"read_pages\":%llu,"
                    "\"write_pages\":%llu,\"stored_pages\":%llu,\"pool_mb\":%.2f,\"pool_ratio\":%.2f}\n",
                    args.mode.c_str(),
                    static_cast<unsigned long long>(store.reads()),
                    static_cast<unsigned long long>(store.writes()),
                    static_cast<unsigned long long>(store.read_pages_cnt()),
                    static_cast<unsigned long long>(store.write_pages_cnt()),
                    static_cast<unsigned long long>(store.stored_pages()),
                    static_cast<double>(store.pool_bytes()) / (1024.0 * 1024.0),
                    ratio);
      stats_json = buf;
    }
    if (!args.stats_file.empty()) {
      FILE* sf = std::fopen(args.stats_file.c_str(), "w");
      if (sf) {
        std::fputs(stats_json.c_str(), sf);
        std::fclose(sf);
      }
    } else {
      std::cout << stats_json;
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
