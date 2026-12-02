// ASAN/UBSAN allocation shim: every runtime allocation is visible to
// LeakSanitizer so registry entries, Weak controls, queue nodes, and graph
// payloads can all be checked for leaks.
#include "../../../runtime/native/alloc.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace {
std::atomic<int64_t> g_live{0};
std::atomic<uint64_t> g_total{0};
} // namespace

extern "C" void *lang_alloc_v1(uint64_t size, uint64_t align) noexcept {
  if (align < sizeof(void *))
    align = sizeof(void *);
  void *ptr = nullptr;
  if (posix_memalign(&ptr, static_cast<size_t>(align),
                     static_cast<size_t>(size ? size : 1)) != 0)
    return nullptr;
  g_live.fetch_add(1, std::memory_order_relaxed);
  g_total.fetch_add(1, std::memory_order_relaxed);
  return ptr;
}

// The host heap never allocates Woozy pool slots.
bool lang_alloc_fits_pool_slot(const void *, uint64_t) noexcept { return false; }
uint64_t lang_alloc_next_pool_payload(uint64_t bytes) noexcept { return bytes; }
void *lang_try_alloc_pool_pair(uint64_t, uint64_t, void *&) noexcept {
  return nullptr;
}

extern "C" void lang_free_v1(void *ptr) noexcept {
  if (ptr) {
    g_live.fetch_sub(1, std::memory_order_relaxed);
    std::free(ptr);
  }
}

extern "C" void lang_alloc_fork_prepare_v1() noexcept {}
extern "C" void lang_alloc_fork_parent_v1() noexcept {}
extern "C" void lang_alloc_fork_child_v1() noexcept {}

extern "C" uint64_t gc_test_alloc_live() noexcept {
  return static_cast<uint64_t>(g_live.load(std::memory_order_relaxed));
}

extern "C" uint64_t gc_test_alloc_total() noexcept {
  return g_total.load(std::memory_order_relaxed);
}
