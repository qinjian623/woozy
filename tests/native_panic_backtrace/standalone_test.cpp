// Standalone panic.cpp harness. This process links panic.o directly and never
// links runtime/native/start.cpp, so lang_native_startup_envp stays an
// unresolved weak reference and every environment lookup below uses the
// /proc/self/environ fallback.
//
// Build (the runner does this):
//   c++ -std=c++20 -O0 standalone_test.cpp panic.o -o standalone_test
// where panic.o is runtime/native/panic.cpp compiled with
// -DLANG_NATIVE_PANIC_TESTING.
//
// Modes:
//   nested   call leaf -> middle -> outer -> lang_native_panic_v1
//   bogus    enter panic with RBP forced to an unmapped address
//   guard    enter panic with RBP forced to a real PROT_NONE mmap page
//   probe    check frame/page readability and safe pipe reads on good and
//            PROT_NONE addresses
//   scanner  feed the /proc/self/environ scanner partial-prefix and
//            read-boundary-crossing entries

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#if defined(__linux__)
#include <sys/mman.h>
#endif

extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t cause,
                                                  uint64_t snapshot,
                                                  uint64_t begin,
                                                  uint64_t end) noexcept;
extern "C" int lang_native_backtrace_frame_readable_for_test(
    uintptr_t address) noexcept;

#if defined(__linux__)
extern "C" int lang_native_backtrace_page_readable_for_test(
    uintptr_t address) noexcept;
extern "C" int lang_native_backtrace_safe_read_for_test(
    uintptr_t address, void *destination, size_t length) noexcept;
extern "C" int lang_native_backtrace_scan_environ_for_test(
    const char *data, size_t size, size_t chunk) noexcept;

extern "C" __attribute__((visibility("hidden")))
uintptr_t lang_panic_test_frame = 0;
#endif

// panic.cpp also embeds the Vec core; these are the only external runtime
// entry points that object needs. They are unreachable in this harness.
extern "C" void *lang_alloc_v1(uint64_t, uint64_t) noexcept {
  return nullptr;
}
extern "C" void lang_free_v1(void *) noexcept {}
extern "C" void lang_weak_detach_v1(void *) noexcept {}
void *lang_try_alloc_pool_pair(uint64_t, uint64_t, void *&other) noexcept {
  other = nullptr;
  return nullptr;
}
bool lang_alloc_fits_pool_slot(const void *, uint64_t) noexcept {
  return false;
}
uint64_t lang_alloc_next_pool_payload(uint64_t bytes) noexcept {
  return bytes;
}

namespace {

#if defined(__linux__)
constexpr size_t kTestPage = 4096;
#endif

[[gnu::noinline]] void nested_leaf() noexcept {
  lang_native_panic_v1(4, 11, 22, 33);
}

[[gnu::noinline]] void nested_middle() noexcept { nested_leaf(); }

[[gnu::noinline]] void nested_outer() noexcept { nested_middle(); }

// Forwards the panic arguments while RBP holds an unmapped address. The
// runtime must reject that saved frame pointer without dereferencing it.
extern "C" __attribute__((naked, noinline)) void panic_with_bogus_frame() {
  __asm__ volatile(
      "movl $0xdead0000, %ebp\n\t"
      "movl $4, %edi\n\t"
      "movl $11, %esi\n\t"
      "movl $22, %edx\n\t"
      "movl $33, %ecx\n\t"
      "subq $8, %rsp\n\t"
      "call lang_native_panic_v1\n\t"
      "ud2\n\t");
}

#if defined(__linux__)
// Same forwarding, but the saved frame pointer is a caller-selected address
// (the runner uses a real PROT_NONE mmap page here).
extern "C" __attribute__((naked, noinline)) void panic_with_test_frame() {
  __asm__ volatile(
      "movq lang_panic_test_frame(%rip), %rbp\n\t"
      "movl $4, %edi\n\t"
      "movl $11, %esi\n\t"
      "movl $22, %edx\n\t"
      "movl $33, %ecx\n\t"
      "subq $8, %rsp\n\t"
      "call lang_native_panic_v1\n\t"
      "ud2\n\t");
}

int run_guard() noexcept {
  void *region = mmap(nullptr, 2 * kTestPage, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (region == MAP_FAILED) {
    std::fprintf(stderr, "guard: mmap failed\n");
    return 3;
  }
  auto *base = static_cast<unsigned char *>(region);
  if (mprotect(base + kTestPage, kTestPage, PROT_NONE) != 0) {
    std::fprintf(stderr, "guard: mprotect failed\n");
    return 3;
  }
  lang_panic_test_frame = reinterpret_cast<uintptr_t>(base + kTestPage);
  panic_with_test_frame();
  return 3;
}
#endif

int run_probe() noexcept {
  volatile uintptr_t stack_word = 0;
  const uintptr_t stack_address =
      reinterpret_cast<uintptr_t>(const_cast<uintptr_t *>(&stack_word));
  struct Probe {
    uintptr_t address;
    int expected;
  };
  const Probe probes[] = {
      {stack_address, 1},
      {0, 0},
      {0x1000, 0},
      {0xdead000000ULL, 0},
      {UINTPTR_MAX - 3, 0},
  };
  for (const auto &probe : probes) {
    const int actual =
        lang_native_backtrace_frame_readable_for_test(probe.address);
    if (actual != probe.expected) {
      std::fprintf(stderr, "probe %#lx: got %d want %d\n",
                   static_cast<unsigned long>(probe.address), actual,
                   probe.expected);
      return 1;
    }
  }

#if defined(__linux__)
  void *region = mmap(nullptr, 2 * kTestPage, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (region == MAP_FAILED) {
    std::fprintf(stderr, "probe: mmap failed\n");
    return 1;
  }
  auto *base = static_cast<unsigned char *>(region);
  auto *guard = base + kTestPage;
  if (mprotect(guard, kTestPage, PROT_NONE) != 0) {
    std::fprintf(stderr, "probe: mprotect failed\n");
    munmap(region, 2 * kTestPage);
    return 1;
  }
  unsigned char bytes[16] = {0};
  const uintptr_t guard_address = reinterpret_cast<uintptr_t>(guard);
  const uintptr_t readable_address = reinterpret_cast<uintptr_t>(base);
  const int frame_guard =
      lang_native_backtrace_frame_readable_for_test(guard_address);
  const int page_guard =
      lang_native_backtrace_page_readable_for_test(guard_address);
  const int safe_guard = lang_native_backtrace_safe_read_for_test(
      guard_address, bytes, sizeof(bytes));
  const int frame_readable =
      lang_native_backtrace_frame_readable_for_test(readable_address);
  const int page_readable =
      lang_native_backtrace_page_readable_for_test(readable_address);
  const int safe_read = lang_native_backtrace_safe_read_for_test(
      readable_address, bytes, sizeof(bytes));
  munmap(region, 2 * kTestPage);

  if (frame_guard != 0 || page_guard != 0 || safe_guard != 0 ||
      frame_readable != 1 || page_readable != 1 || safe_read != 1) {
    std::fprintf(stderr,
                 "probe PROT_NONE: frame=%d page=%d safe=%d "
                 "frame-rw=%d page-rw=%d safe-rw=%d\n",
                 frame_guard, page_guard, safe_guard, frame_readable,
                 page_readable, safe_read);
    return 1;
  }
#endif
  return 0;
}

int run_scanner() noexcept {
#if defined(__linux__)
  static const char kPartial[] = "W\0WOOZY_BACKTRACE\0WOOZY_BACKTRACE=1\0";
  static const char kFirstZero[] =
      "WOOZY_BACKTRACE=0\0WOOZY_BACKTRACE=1\0";
  static const char kEmptyValue[] =
      "WOOZY_BACKTRACE=\0WOOZY_BACKTRACE=1\0";
  static const char kLongerName[] =
      "WOOZY_BACKTRACE_X=1\0WOOZY_BACKTRACE=1\0";
  static const char kPartialOnly[] = "W\0WOOZY_BACKTRACE\0";
  static const char kSimple[] = "WOOZY_BACKTRACE=1\0";
  static const char kDoubleZero[] = "WOOZY_BACKTRACE=00\0";

  struct Case {
    const char *label;
    const char *data;
    size_t size;
    int expected;
  };
  const Case cases[] = {
      {"partial-prefix", kPartial, sizeof(kPartial) - 1, 1},
      {"first-zero", kFirstZero, sizeof(kFirstZero) - 1, 0},
      {"empty-value", kEmptyValue, sizeof(kEmptyValue) - 1, 0},
      {"longer-name", kLongerName, sizeof(kLongerName) - 1, 1},
      {"partial-only", kPartialOnly, sizeof(kPartialOnly) - 1, 0},
      {"simple", kSimple, sizeof(kSimple) - 1, 1},
      {"double-zero", kDoubleZero, sizeof(kDoubleZero) - 1, 1},
  };

  char padded[700];
  std::memset(padded, 'A', 600);
  size_t padded_size = 600;
  padded[padded_size++] = '\0';
  static const char kTail[] = "WOOZY_BACKTRACE=1";
  std::memcpy(padded + padded_size, kTail, sizeof(kTail) - 1);
  padded_size += sizeof(kTail) - 1;
  padded[padded_size++] = '\0';

  const size_t chunks[] = {1, 7, 512, 0};
  for (const auto &test : cases) {
    for (const size_t chunk : chunks) {
      const int actual = lang_native_backtrace_scan_environ_for_test(
          test.data, test.size, chunk);
      if (actual != test.expected) {
        std::fprintf(stderr, "scanner %s chunk=%zu: got %d want %d\n",
                     test.label, chunk, actual, test.expected);
        return 1;
      }
    }
  }
  for (const size_t chunk : chunks) {
    const int actual = lang_native_backtrace_scan_environ_for_test(
        padded, padded_size, chunk);
    if (actual != 1) {
      std::fprintf(stderr, "scanner padded chunk=%zu: got %d want 1\n", chunk,
                   actual);
      return 1;
    }
  }
#endif
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  const char *mode = argc > 1 ? argv[1] : "";
  if (std::strcmp(mode, "nested") == 0) nested_outer();
  if (std::strcmp(mode, "bogus") == 0) panic_with_bogus_frame();
  if (std::strcmp(mode, "probe") == 0) return run_probe();
  if (std::strcmp(mode, "scanner") == 0) return run_scanner();
#if defined(__linux__)
  if (std::strcmp(mode, "guard") == 0) return run_guard();
#endif
  std::fprintf(stderr, "unknown mode: %s\n", mode);
  return 2;
}
