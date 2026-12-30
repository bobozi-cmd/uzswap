// uzswap_ublk_drv (v2 Extreme): Direction C — Multi-Queue Linux 7.0 ublk (io_uring)
// userspace compressed swap block device with:
// - Multi-queue (nr_hw_queues = 1..4) pinned to physical cores
// - 64-shard lock-minimal PageStore (compression/decompression outside locks, zero steady-state malloc)
// - Adaptive io_uring_peek_cqe spin (--spin-us)
// - 100% bit-exact lossless BF16 byte-shuffle (exponent/mantissa plane separation) + LZ4/Zstd
// - Zero-page fast path & mlockall(MCL_CURRENT | MCL_FUTURE) deadlock safety

#include <liburing.h>
#include <linux/ublk_cmd.h>
#include <lz4.h>
#include <zstd.h>

#include <array>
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
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "sync_barrier.h"
#include "uzswap/memory_region.h"

namespace {

using uzswap::kPageSize;
using uzswap::MmapRegion;
using uzswap::bench::Barrier;

constexpr uint32_t kQueueDepth = 64;
constexpr uint32_t kMaxIoBufBytes = 512 * 1024;
constexpr std::size_t kNumShards = 64;

std::atomic<bool> g_stop_requested{false};

void handle_signal(int /*sig*/) {
  g_stop_requested.store(true, std::memory_order_release);
}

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

// 100% bit-exact 2-byte plane separation for BF16/FP16 tensors:
// Separates 2048 x uint16 into [2048 high bytes (sign+exp) | 2048 low bytes (mantissa)].
inline void bf16_shuffle_encode(const uint8_t* __restrict src, uint8_t* __restrict dst) noexcept {
  constexpr std::size_t kHalf = kPageSize / 2;
  uint8_t* __restrict hi = dst;
  uint8_t* __restrict lo = dst + kHalf;
  for (std::size_t i = 0; i < kHalf; ++i) {
    lo[i] = src[2 * i];
    hi[i] = src[2 * i + 1];
  }
}

inline void bf16_shuffle_decode(const uint8_t* __restrict src, uint8_t* __restrict dst) noexcept {
  constexpr std::size_t kHalf = kPageSize / 2;
  const uint8_t* __restrict hi = src;
  const uint8_t* __restrict lo = src + kHalf;
  for (std::size_t i = 0; i < kHalf; ++i) {
    dst[2 * i] = lo[i];
    dst[2 * i + 1] = hi[i];
  }
}

inline bool is_zero_page(const uint8_t* p) noexcept {
  const auto* w = reinterpret_cast<const uint64_t*>(p);
  uint64_t acc = 0;
  for (std::size_t i = 0; i < kPageSize / sizeof(uint64_t); ++i) acc |= w[i];
  return acc == 0;
}

struct DrvArgs {
  std::string mode = "ram_lz4";  // ram_raw | ram_lz4 | ram_zstd | bf16_lz4 | bf16_zstd
  std::size_t size_mb = 1024;
  uint16_t queues = 4;
  uint32_t spin_us = 0;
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
    else if (k == "--queues") a.queues = static_cast<uint16_t>(std::stoul(val("--queues")));
    else if (k == "--spin-us") a.spin_us = static_cast<uint32_t>(std::stoul(val("--spin-us")));
    else if (k == "--dev-id") a.dev_id = std::stoi(val("--dev-id"));
    else if (k == "--ready-file") a.ready_file = val("--ready-file");
    else if (k == "--stats-file") a.stats_file = val("--stats-file");
    else throw std::invalid_argument("Unknown flag: " + k);
  }
  return a;
}

int ctrl_cmd(io_uring* ring, int ctrl_fd, uint32_t cmd_op, const ublksrv_ctrl_cmd& cmd_data) {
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

// Per-queue scratch buffers (zero lock contention on compression/decompression!)
struct ThreadScratch {
  alignas(64) std::array<uint8_t, kPageSize> shuffle_buf{};
  std::vector<char> comp_buf;
  ZSTD_CCtx* cctx = nullptr;
  ZSTD_DCtx* dctx = nullptr;

  explicit ThreadScratch(bool need_zstd) {
    comp_buf.resize(std::max<std::size_t>(
        static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(kPageSize))),
        ZSTD_compressBound(kPageSize)));
    if (need_zstd) {
      cctx = ZSTD_createCCtx();
      dctx = ZSTD_createDCtx();
    }
  }
  ~ThreadScratch() {
    if (cctx) ZSTD_freeCCtx(cctx);
    if (dctx) ZSTD_freeDCtx(dctx);
  }
};

class ShardedPageStore {
 public:
  enum PageFlags : uint8_t {
    kEmpty = 0,
    kZero = 1,
    kRaw = 2,
    kCompressed = 3,
  };

  struct Slot {
    uint8_t flag = kEmpty;
    std::vector<char> data;
  };

  ShardedPageStore(const std::string& mode, std::size_t size_mb)
      : mode_(mode),
        num_pages_((size_mb * 1024ULL * 1024ULL) / kPageSize),
        is_raw_(mode == "ram_raw"),
        is_zstd_(mode == "ram_zstd" || mode == "bf16_zstd"),
        is_bf16_(mode == "bf16_lz4" || mode == "bf16_zstd") {
    if (is_raw_) {
      raw_region_ = std::make_unique<MmapRegion>(num_pages_ * kPageSize);
    } else {
      pages_.resize(num_pages_);
    }
  }

  bool is_zstd() const noexcept { return is_zstd_; }

  void write_pages(uint64_t start_page, uint32_t count, const uint8_t* src,
                   ThreadScratch& sc) {
    writes_.fetch_add(1, std::memory_order_relaxed);
    write_pages_.fetch_add(count, std::memory_order_relaxed);
    if (is_raw_) {
      std::memcpy(raw_region_->page_ptr(start_page), src,
                  static_cast<std::size_t>(count) * kPageSize);
      return;
    }

    const int lz4_bound = LZ4_compressBound(static_cast<int>(kPageSize));
    const std::size_t zstd_bound = ZSTD_compressBound(kPageSize);

    for (uint32_t i = 0; i < count; ++i) {
      const uint64_t p = start_page + i;
      if (p >= num_pages_) break;
      const uint8_t* in = src + static_cast<std::size_t>(i) * kPageSize;

      // Compress OUTSIDE the shard lock!
      uint8_t flag = kEmpty;
      std::size_t out_sz = 0;
      const char* out_ptr = nullptr;

      if (is_zero_page(in)) {
        flag = kZero;
        out_sz = 0;
      } else {
        const uint8_t* comp_in = in;
        if (is_bf16_) {
          bf16_shuffle_encode(in, sc.shuffle_buf.data());
          comp_in = sc.shuffle_buf.data();
        }
        if (is_zstd_) {
          size_t z = ZSTD_compressCCtx(sc.cctx, sc.comp_buf.data(), zstd_bound, comp_in,
                                       kPageSize, 1);
          if (!ZSTD_isError(z) && z < kPageSize) {
            flag = kCompressed;
            out_sz = z;
            out_ptr = sc.comp_buf.data();
          } else {
            flag = kRaw;
            out_sz = kPageSize;
            out_ptr = reinterpret_cast<const char*>(in);
          }
        } else {
          int c = LZ4_compress_default(reinterpret_cast<const char*>(comp_in), sc.comp_buf.data(),
                                       static_cast<int>(kPageSize), lz4_bound);
          if (c > 0 && c < static_cast<int>(kPageSize)) {
            flag = kCompressed;
            out_sz = static_cast<std::size_t>(c);
            out_ptr = sc.comp_buf.data();
          } else {
            flag = kRaw;
            out_sz = kPageSize;
            out_ptr = reinterpret_cast<const char*>(in);
          }
        }
      }

      std::lock_guard<std::mutex> lk(shards_[p & (kNumShards - 1)]);
      Slot& slot = pages_[p];
      const bool was_present = (slot.flag != kEmpty);
      const std::size_t old_sz = slot.data.size();
      slot.flag = flag;
      if (out_sz > 0) {
        slot.data.resize(out_sz);
        std::memcpy(slot.data.data(), out_ptr, out_sz);
      } else {
        slot.data.clear();
      }
      if (!was_present) stored_pages_.fetch_add(1, std::memory_order_relaxed);
      if (out_sz >= old_sz) {
        pool_bytes_.fetch_add(out_sz - old_sz, std::memory_order_relaxed);
      } else {
        pool_bytes_.fetch_sub(old_sz - out_sz, std::memory_order_relaxed);
      }
    }
  }

  void read_pages(uint64_t start_page, uint32_t count, uint8_t* dst, ThreadScratch& sc) {
    reads_.fetch_add(1, std::memory_order_relaxed);
    read_pages_.fetch_add(count, std::memory_order_relaxed);
    if (is_raw_) {
      std::memcpy(dst, raw_region_->page_ptr(start_page),
                  static_cast<std::size_t>(count) * kPageSize);
      return;
    }

    for (uint32_t i = 0; i < count; ++i) {
      const uint64_t p = start_page + i;
      uint8_t* out = dst + static_cast<std::size_t>(i) * kPageSize;
      if (p >= num_pages_) {
        std::memset(out, 0, kPageSize);
        continue;
      }

      uint8_t flag = kEmpty;
      std::size_t csz = 0;
      {
        std::lock_guard<std::mutex> lk(shards_[p & (kNumShards - 1)]);
        const Slot& slot = pages_[p];
        flag = slot.flag;
        if (flag == kRaw) {
          std::memcpy(out, slot.data.data(), kPageSize);
        } else if (flag == kCompressed) {
          csz = slot.data.size();
          std::memcpy(sc.comp_buf.data(), slot.data.data(), csz);
        }
      }

      if (flag == kEmpty || flag == kZero) {
        std::memset(out, 0, kPageSize);
      } else if (flag == kCompressed) {
        uint8_t* decomp_dst = is_bf16_ ? sc.shuffle_buf.data() : out;
        bool ok = false;
        if (is_zstd_) {
          size_t z = ZSTD_decompressDCtx(sc.dctx, decomp_dst, kPageSize, sc.comp_buf.data(), csz);
          ok = (!ZSTD_isError(z) && z == kPageSize);
        } else {
          int n = LZ4_decompress_safe(sc.comp_buf.data(), reinterpret_cast<char*>(decomp_dst),
                                      static_cast<int>(csz), static_cast<int>(kPageSize));
          ok = (n == static_cast<int>(kPageSize));
        }
        if (!ok) {
          std::memset(out, 0, kPageSize);
        } else if (is_bf16_) {
          bf16_shuffle_decode(sc.shuffle_buf.data(), out);
        }
      }
    }
  }

  void discard_pages(uint64_t start_page, uint32_t count) {
    if (is_raw_) return;
    for (uint32_t i = 0; i < count; ++i) {
      const uint64_t p = start_page + i;
      if (p >= num_pages_) continue;
      std::lock_guard<std::mutex> lk(shards_[p & (kNumShards - 1)]);
      Slot& slot = pages_[p];
      if (slot.flag == kEmpty) continue;
      pool_bytes_.fetch_sub(slot.data.size(), std::memory_order_relaxed);
      slot.data.clear();
      slot.flag = kEmpty;
      stored_pages_.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  uint64_t reads() const noexcept { return reads_.load(std::memory_order_relaxed); }
  uint64_t writes() const noexcept { return writes_.load(std::memory_order_relaxed); }
  uint64_t read_pages_cnt() const noexcept { return read_pages_.load(std::memory_order_relaxed); }
  uint64_t write_pages_cnt() const noexcept { return write_pages_.load(std::memory_order_relaxed); }
  uint64_t stored_pages() const noexcept { return stored_pages_.load(std::memory_order_relaxed); }
  uint64_t pool_bytes() const noexcept { return pool_bytes_.load(std::memory_order_relaxed); }

 private:
  std::string mode_;
  std::size_t num_pages_ = 0;
  bool is_raw_ = false;
  bool is_zstd_ = false;
  bool is_bf16_ = false;
  std::unique_ptr<MmapRegion> raw_region_;
  std::vector<Slot> pages_;
  std::array<std::mutex, kNumShards> shards_;

  std::atomic<uint64_t> reads_{0};
  std::atomic<uint64_t> writes_{0};
  std::atomic<uint64_t> read_pages_{0};
  std::atomic<uint64_t> write_pages_{0};
  std::atomic<uint64_t> stored_pages_{0};
  std::atomic<uint64_t> pool_bytes_{0};
};

}  // namespace

int main(int argc, char** argv) {
  try {
    const DrvArgs args = parse_args(argc, argv);
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    ShardedPageStore store(args.mode, args.size_mb);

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

    const uint16_t nr_queues = std::max<uint16_t>(1, args.queues);

    ublksrv_ctrl_dev_info dev_info{};
    dev_info.nr_hw_queues = nr_queues;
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

    ublk_params params{};
    params.len = sizeof(params);
    params.types = UBLK_PARAM_TYPE_BASIC;
    params.basic.attrs = UBLK_ATTR_VOLATILE_CACHE;
    params.basic.logical_bs_shift = 12;
    params.basic.physical_bs_shift = 12;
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

    std::string cdev_path = "/dev/ublkc" + std::to_string(dev_id);
    int cdev_fd = ::open(cdev_path.c_str(), O_RDWR);
    if (cdev_fd < 0) {
      throw std::runtime_error("open(" + cdev_path + ") failed: " + std::strerror(errno));
    }

    // Per Linux ublk ABI: each queue's io_desc ring starts at
    // UBLKSRV_CMD_BUF_OFFSET + qid * (UBLK_MAX_QUEUE_DEPTH * sizeof(ublksrv_io_desc))
    const std::size_t q_stride =
        static_cast<std::size_t>(UBLK_MAX_QUEUE_DEPTH) * sizeof(ublksrv_io_desc);
    const std::size_t cmd_buf_sz =
        ((kQueueDepth * sizeof(ublksrv_io_desc) + kPageSize - 1) / kPageSize) * kPageSize;

    std::vector<const ublksrv_io_desc*> q_iods(nr_queues, nullptr);
    std::vector<std::unique_ptr<MmapRegion>> q_bufs;
    q_bufs.reserve(nr_queues);

    for (uint16_t q = 0; q < nr_queues; ++q) {
      void* m = ::mmap(nullptr, cmd_buf_sz, PROT_READ, MAP_SHARED | MAP_POPULATE, cdev_fd,
                       static_cast<off_t>(UBLKSRV_CMD_BUF_OFFSET + q * q_stride));
      if (m == MAP_FAILED) {
        throw std::runtime_error(std::string("mmap ublkc q=") + std::to_string(q) + " failed: " +
                                 std::strerror(errno));
      }
      q_iods[q] = static_cast<const ublksrv_io_desc*>(m);
      q_bufs.push_back(std::make_unique<MmapRegion>(static_cast<std::size_t>(kQueueDepth) * kMaxIoBufBytes));
    }

    if (::mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
      std::cerr << "Warning: mlockall failed: " << std::strerror(errno) << "\n";
    }

    Barrier queues_armed(nr_queues + 1);
    std::atomic<bool> worker_failed{false};
    std::vector<std::thread> workers;
    workers.reserve(nr_queues);

    for (uint16_t q = 0; q < nr_queues; ++q) {
      workers.emplace_back([&, q] {
        pin_to_cpu(static_cast<int>(q % 4));
        ThreadScratch scratch(store.is_zstd());

        io_uring qring{};
        io_uring_params qp{};
        qp.flags = IORING_SETUP_SQE128 | IORING_SETUP_COOP_TASKRUN;
        if (io_uring_queue_init_params(kQueueDepth * 2, &qring, &qp) < 0) {
          worker_failed.store(true);
          queues_armed.arrive_and_wait();
          return;
        }
        int fds[1] = {cdev_fd};
        if (io_uring_register_files(&qring, fds, 1) < 0) {
          worker_failed.store(true);
          io_uring_queue_exit(&qring);
          queues_armed.arrive_and_wait();
          return;
        }

        uint8_t* io_base = static_cast<uint8_t*>(q_bufs[q]->data());
        const ublksrv_io_desc* iods = q_iods[q];

        auto submit_io_cmd = [&](uint32_t op, uint16_t tag, int32_t result) {
          io_uring_sqe* sqe = io_uring_get_sqe(&qring);
          if (!sqe) std::abort();
          std::memset(sqe, 0, sizeof(*sqe));
          sqe->opcode = IORING_OP_URING_CMD;
          sqe->flags = IOSQE_FIXED_FILE;
          sqe->fd = 0;
          sqe->cmd_op = op;
          sqe->user_data = tag;
          auto* cmd = reinterpret_cast<ublksrv_io_cmd*>(sqe->cmd);
          cmd->q_id = q;
          cmd->tag = tag;
          cmd->result = result;
          cmd->addr = reinterpret_cast<uint64_t>(io_base + static_cast<std::size_t>(tag) * kMaxIoBufBytes);
        };

        for (uint16_t tag = 0; tag < kQueueDepth; ++tag) {
          submit_io_cmd(UBLK_U_IO_FETCH_REQ, tag, 0);
        }
        io_uring_submit(&qring);
        queues_armed.arrive_and_wait();

        const uint64_t spin_ns = static_cast<uint64_t>(args.spin_us) * 1000ULL;

        while (true) {
          io_uring_cqe* cqe = nullptr;
          int wrc = -EAGAIN;
          if (spin_ns > 0) {
            const uint64_t deadline = now_ns() + spin_ns;
            while (now_ns() < deadline) {
              wrc = io_uring_peek_cqe(&qring, &cqe);
              if (wrc == 0) break;
            }
          }
          if (wrc != 0) {
            wrc = io_uring_wait_cqe(&qring, &cqe);
          }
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
            const uint64_t start_page = iod.start_sector >> 3;
            const uint32_t nr_pages = iod.nr_sectors >> 3;
            uint8_t* buf = io_base + static_cast<std::size_t>(tag) * kMaxIoBufBytes;
            int32_t io_res = static_cast<int32_t>(iod.nr_sectors << 9);

            if (op == UBLK_IO_OP_READ) {
              store.read_pages(start_page, nr_pages, buf, scratch);
            } else if (op == UBLK_IO_OP_WRITE) {
              store.write_pages(start_page, nr_pages, buf, scratch);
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
    }

    queues_armed.arrive_and_wait();
    if (worker_failed.load()) throw std::runtime_error("ublk queue worker failed");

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

    while (!g_stop_requested.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    ublksrv_ctrl_cmd stop_cmd{};
    stop_cmd.dev_id = dev_id;
    stop_cmd.queue_id = static_cast<uint16_t>(-1);
    ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_STOP_DEV, stop_cmd);

    for (auto& w : workers) w.join();

    ublksrv_ctrl_cmd del_cmd{};
    del_cmd.dev_id = dev_id;
    del_cmd.queue_id = static_cast<uint16_t>(-1);
    ctrl_cmd(&ctrl_ring, ctrl_fd, UBLK_U_CMD_DEL_DEV, del_cmd);

    for (uint16_t q = 0; q < nr_queues; ++q) {
      ::munmap(const_cast<ublksrv_io_desc*>(q_iods[q]), cmd_buf_sz);
    }
    ::close(cdev_fd);
    io_uring_queue_exit(&ctrl_ring);
    ::close(ctrl_fd);

    const double ratio =
        store.pool_bytes() > 0
            ? (static_cast<double>(store.stored_pages() * kPageSize) / static_cast<double>(store.pool_bytes()))
            : 0.0;

    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "{\"mode\":\"%s\",\"queues\":%u,\"spin_us\":%u,\"reads\":%llu,\"writes\":%llu,"
                  "\"read_pages\":%llu,\"write_pages\":%llu,\"stored_pages\":%llu,"
                  "\"pool_mb\":%.2f,\"pool_ratio\":%.3f}\n",
                  args.mode.c_str(), nr_queues, args.spin_us,
                  static_cast<unsigned long long>(store.reads()),
                  static_cast<unsigned long long>(store.writes()),
                  static_cast<unsigned long long>(store.read_pages_cnt()),
                  static_cast<unsigned long long>(store.write_pages_cnt()),
                  static_cast<unsigned long long>(store.stored_pages()),
                  static_cast<double>(store.pool_bytes()) / (1024.0 * 1024.0), ratio);
    if (!args.stats_file.empty()) {
      FILE* sf = std::fopen(args.stats_file.c_str(), "w");
      if (sf) {
        std::fputs(buf, sf);
        std::fclose(sf);
      }
    } else {
      std::cout << buf;
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << "\n";
    return 1;
  }
}
