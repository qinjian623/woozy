// Literal reproduction of the two independent ASan counterexamples from the
// external async/GC review (runtime_lifetime_asan.cpp, asan-registry.log and
// asan-cancel-waiter.log), pointed at this working tree's executor.
//
//   ./review_counterexamples           # registry: new -> release -> shutdown
//   ./review_counterexamples second    # cancel a suspended waiter, then let
//                                      # the child complete
//   ./review_counterexamples epoll     # concurrent foreign release during
//                                      # epoll_wait / kqueue wait
//
// Both modes are expected to exit 0. Before the lifetime fix the first mode
// reported a heap-use-after-free in lang_async_shutdown_v1 (the released
// future stayed in the registry) and the second reported one in complete()
// (the cancelled and released waiter was still in the child's waiter list).
//
// This file is intentionally independent of the hosted test harness: it only
// needs an allocator, a free and the panic entry point.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>

extern "C" void *lang_alloc_v1(uint64_t n, uint64_t) noexcept {
  return std::malloc(n);
}
extern "C" void lang_free_v1(void *p) noexcept { std::free(p); }
extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t, uint64_t, uint64_t,
                                                  uint64_t) noexcept {
  std::abort();
}

#include "../../runtime/native/gc_program.hpp"

extern "C" {
uint32_t lang_gc_program_enabled_v1 = 0;
}
extern "C" bool lang_gc_program_register_v1(void *,
                                            const LangGcOps *) noexcept {
  return false;
}
extern "C" void lang_gc_program_unregister_v1(void *) noexcept {}
extern "C" int32_t lang_gc_program_enter_safe_v1(void) noexcept { return 0; }
extern "C" void lang_gc_program_leave_safe_v1(int32_t) noexcept {}
extern "C" int32_t lang_gc_program_enter_critical_v1(void) noexcept {
  return 0;
}
extern "C" void lang_gc_program_leave_critical_v1(int32_t) noexcept {}

#include "../../runtime/native/async.cpp"

int main(int argc, char **argv) {
  if (argc >= 2 && std::strcmp(argv[1], "epoll") == 0) {
    for (int round = 0; round < 1000; ++round) {
      int fds[2] = {-1, -1};
      if (pipe(fds) != 0)
        return 2;
      void *fd_wait = lang_async_wait_fd_v1(fds[0], 0x001);
      lang_async_scope_activate_v1(fd_wait);
      void *peer = lang_async_wait_fd_v1(fds[0], 0x001);
      lang_async_scope_activate_v1(peer);
      void *timer = lang_async_sleep_v1(5);
      std::thread worker([&]() {
        const char byte = 'x';
        (void)write(fds[1], &byte, 1);
        lang_async_task_release_v1(fd_wait);
      });
      lang_async_run_until_v1(timer);
      worker.join();
      lang_async_run_until_v1(peer);
      if (lang_async_status_v1(peer) != kDone)
        return 3;
      lang_async_task_release_v1(peer);
      lang_async_task_release_v1(timer);
      close(fds[0]);
      close(fds[1]);
    }
    lang_async_shutdown_v1();
    if (g_all != nullptr) {
      std::fprintf(stderr, "registry residue after epoll race\n");
      return 1;
    }
    std::printf("epoll concurrent release counterexample: no use-after-free\n");
    return 0;
  }
  if (argc == 1) {
    void *task = lang_async_task_new_v1();
    lang_async_task_release_v1(task);
    lang_async_shutdown_v1();
    if (g_all != nullptr) {
      std::fprintf(stderr, "registry residue after release\n");
      return 1;
    }
    std::printf("registry counterexample: no use-after-free\n");
    return 0;
  }
  auto *task = static_cast<Future *>(lang_async_task_new_v1());
  auto *timer = static_cast<Future *>(lang_async_sleep_v1(100));
  g_current = task;
  (void)lang_async_await_v1(timer);
  g_current = nullptr;
  task->flags |= kStarted | kSuspended;
  lang_async_cancel_v1(task);
  complete(task, kCancelled);
  lang_async_task_release_v1(task);
  complete(timer, kDone);
  if (timer->waiters != nullptr) {
    std::fprintf(stderr, "released waiter left in the target list\n");
    return 1;
  }
  lang_async_task_release_v1(timer);
  lang_async_shutdown_v1();
  if (g_all != nullptr) {
    std::fprintf(stderr, "registry residue after cancel\n");
    return 1;
  }
  std::printf("cancel-waiter counterexample: no use-after-free\n");
  return 0;
}
