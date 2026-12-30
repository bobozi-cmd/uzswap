// libuzswap_kv_tier.so: Zero-modification LD_PRELOAD KV-Cache block-tiering hook for llama.cpp
// Redirects large aligned allocations (>= UZSWAP_KV_MIN_MB, default 64 MiB — i.e., FP16 KV-Cache)
// from posix_memalign() onto a dedicated ublk block device (UZSWAP_KV_DEV, e.g. /dev/ublkb0)
// via MAP_SHARED mmap. Stack, glibc malloc heap, and model weights remain 100% lossless in RAM.

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace {

constexpr std::size_t kPageSize = 4096;
constexpr std::size_t kMaxMappings = 32;

struct Mapping {
  void* ptr = nullptr;
  std::size_t len = 0;
};

using PosixMemalignFn = int (*)(void**, std::size_t, std::size_t);
using FreeFn = void (*)(void*);

std::mutex g_mu;
Mapping g_maps[kMaxMappings];
std::size_t g_map_cnt = 0;
int g_dev_fd = -1;
std::size_t g_next_off = 0;
std::atomic<bool> g_in_hook{false};
std::atomic<bool> g_sig_installed{false};

void handle_evict_sig(int) {
  const std::size_t n = g_map_cnt;
  for (std::size_t i = 0; i < n; ++i) {
    if (g_maps[i].ptr && g_maps[i].len > 0) {
      (void)::msync(g_maps[i].ptr, g_maps[i].len, MS_SYNC);
      (void)::madvise(g_maps[i].ptr, g_maps[i].len, MADV_DONTNEED);
    }
  }
  if (g_dev_fd >= 0) {
    (void)::fsync(g_dev_fd);
    (void)::posix_fadvise(g_dev_fd, 0, 0, POSIX_FADV_DONTNEED);
  }
}

std::size_t min_kv_bytes() {
  const char* env = std::getenv("UZSWAP_KV_MIN_MB");
  std::size_t mb = env ? std::strtoull(env, nullptr, 10) : 64;
  return mb * 1024ULL * 1024ULL;
}

}  // namespace

extern "C" int posix_memalign(void** memptr, std::size_t alignment, std::size_t size) {
  static PosixMemalignFn real_fn =
      reinterpret_cast<PosixMemalignFn>(dlsym(RTLD_NEXT, "posix_memalign"));

  const char* dev_path = std::getenv("UZSWAP_KV_DEV");
  if (dev_path && *dev_path && size >= min_kv_bytes() && !g_in_hook.exchange(true)) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_dev_fd < 0) {
      g_dev_fd = ::open(dev_path, O_RDWR);
    }
    if (g_dev_fd >= 0 && g_map_cnt < kMaxMappings) {
      const std::size_t aligned_len = ((size + kPageSize - 1) / kPageSize) * kPageSize;
      void* p = ::mmap(nullptr, aligned_len, PROT_READ | PROT_WRITE, MAP_SHARED, g_dev_fd,
                       static_cast<off_t>(g_next_off));
      if (p != MAP_FAILED) {
        g_maps[g_map_cnt++] = {p, aligned_len};
        if (!g_sig_installed.exchange(true)) {
          struct sigaction sa {};
          sa.sa_handler = handle_evict_sig;
          sigemptyset(&sa.sa_mask);
          sa.sa_flags = SA_RESTART;
          ::sigaction(SIGUSR1, &sa, nullptr);
        }
        std::fprintf(stderr,
                     "[uzswap_kv_tier] backed %.1f MiB KV-Cache at %s (offset=%.1f MiB)\n",
                     static_cast<double>(aligned_len) / (1024.0 * 1024.0), dev_path,
                     static_cast<double>(g_next_off) / (1024.0 * 1024.0));
        g_next_off += aligned_len;
        *memptr = p;
        g_in_hook.store(false);
        return 0;
      }
    }
    g_in_hook.store(false);
  }
  return real_fn(memptr, alignment, size);
}

extern "C" void free(void* ptr) {
  static FreeFn real_free = reinterpret_cast<FreeFn>(dlsym(RTLD_NEXT, "free"));
  if (!ptr) return;
  if (g_map_cnt > 0) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (std::size_t i = 0; i < g_map_cnt; ++i) {
      if (g_maps[i].ptr == ptr) {
        ::munmap(g_maps[i].ptr, g_maps[i].len);
        g_maps[i] = g_maps[--g_map_cnt];
        return;
      }
    }
  }
  real_free(ptr);
}
