#include <cstdint>
extern "C" void *__real_lang_alloc_v1(uint64_t, uint64_t) noexcept;
extern "C" void *__real__Z24lang_try_alloc_pool_pairmmRPv(
    uint64_t, uint64_t, void *&) noexcept;
extern "C" void __real_lang_free_v1(void *) noexcept;
extern "C" int __real_main();
namespace {
// Keep the bookkeeping separate from the allocator under test. Exhausting
// this table fails the fixture instead of silently dropping a live address.
void *live[256];
uint64_t allocations, frees, invalid_allocations, invalid_frees;

void record_allocation(void *value) noexcept {
  void **empty = nullptr;
  if (value) {
    for (auto &slot : live) {
      if (slot == value) {
        ++invalid_allocations;
        return;
      }
      if (!slot && !empty) empty = &slot;
    }
  }
  if (!empty) {
    ++invalid_allocations;
    return;
  }
  *empty = value;
  ++allocations;
}
}
extern "C" void *__wrap_lang_alloc_v1(uint64_t bytes, uint64_t align) noexcept {
  auto *value = __real_lang_alloc_v1(bytes, align);
  if (value) record_allocation(value);
  return value;
}
extern "C" void *__wrap__Z24lang_try_alloc_pool_pairmmRPv(
    uint64_t first, uint64_t second, void *&other) noexcept {
  auto *value = __real__Z24lang_try_alloc_pool_pairmmRPv(first, second, other);
  if (value) {
    record_allocation(value);
    record_allocation(other);
  }
  return value;
}
extern "C" void __wrap_lang_free_v1(void *value) noexcept {
  if (!value) return;
  for (auto &slot : live) {
    if (slot != value) continue;
    slot = nullptr;
    ++frees;
    __real_lang_free_v1(value);
    return;
  }
  ++invalid_frees;
}
extern "C" int __wrap_main() {
  const auto status = __real_main();
  char record[128]; unsigned size = 0;
  auto append = [&](uint64_t value) {
    char digits[24]; unsigned count = 0;
    do { digits[count++] = static_cast<char>('0' + value % 10); value /= 10; } while (value);
    while (count) record[size++] = digits[--count];
  };
  append(allocations); record[size++] = ':'; append(frees); record[size++] = '\n';
  if (invalid_allocations || invalid_frees) {
    for (char ch : "invalid alloc/free: ")
      if (ch) record[size++] = ch;
    append(invalid_allocations); record[size++] = ':';
    append(invalid_frees); record[size++] = '\n';
  }
  long written;
  __asm__ volatile("syscall" : "=a"(written)
      : "a"(1L), "D"(2L), "S"(record), "d"(uint64_t(size))
      : "rcx", "r11", "memory");
  if (status) return status;
  return allocations && allocations == frees && !invalid_allocations &&
                 !invalid_frees
             ? 0
             : 77;
}
