#ifndef LANG_RUNTIME_NATIVE_ALLOC_HPP
#define LANG_RUNTIME_NATIVE_ALLOC_HPP

#include <cstddef>
#include <cstdint>

extern "C" void *lang_alloc_v1(uint64_t size, uint64_t align) noexcept;
extern "C" void lang_free_v1(void *ptr) noexcept;

// Try two independent, aligned pool allocations under one lock. Return
// the first block and publish the second only if both allocations succeeded.
void *lang_try_alloc_pool_pair(uint64_t first, uint64_t second,
                              void *&other) noexcept;

// ptr must be a live allocation returned by lang_alloc_v1. A pooled slot may
// physically hold more payload bytes than were requested.
bool lang_alloc_fits_pool_slot(const void *ptr, uint64_t bytes) noexcept;
// Capacity of the next larger pooled slot, or payload_bytes when none fits.
uint64_t lang_alloc_next_pool_payload(uint64_t payload_bytes) noexcept;

// Acquire before fork; parent releases, child resets inherited ticket state.
extern "C" void lang_alloc_fork_prepare_v1() noexcept;
extern "C" void lang_alloc_fork_parent_v1() noexcept;
extern "C" void lang_alloc_fork_child_v1() noexcept;

#endif
