#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace uzswap::bench {

// Reusable C++17 barrier (std::barrier is C++20).
class Barrier {
 public:
  explicit Barrier(std::size_t count) : threshold_(count), count_(count) {}

  void arrive_and_wait() {
    std::unique_lock<std::mutex> lk(mu_);
    const std::size_t gen = generation_;
    if (--count_ == 0) {
      ++generation_;
      count_ = threshold_;
      cv_.notify_all();
    } else {
      cv_.wait(lk, [&] { return gen != generation_; });
    }
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::size_t threshold_;
  std::size_t count_;
  std::size_t generation_ = 0;
};

// One-shot start gate controlled exclusively by the coordinator thread.
// Workers arrive at warmup_done_barrier, then block on start_gate.wait().
// The coordinator records getrusage() and t0 AFTER warmup_done_barrier returns
// (when all workers are guaranteed idle at start_gate) and ONLY THEN calls release().
class StartGate {
 public:
  void wait() {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [&] { return open_; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      open_ = true;
    }
    cv_.notify_all();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool open_ = false;
};

}  // namespace uzswap::bench
