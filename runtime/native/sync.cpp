#include "sync.hpp"

#include "gc_program.hpp"

#include <cstddef>
#include <cstdint>

#include "alloc.hpp"
#include "weak.hpp"

#if defined(__aarch64__) && defined(__APPLE__)
#include "darwin.hpp"
#include "../darwin/posix.hpp"
#endif

#if (defined(__x86_64__) && defined(__linux__)) || \
    (defined(__aarch64__) && defined(__APPLE__))

#if defined(__linux__)
extern "C" uintptr_t lang_native_cached_tid() noexcept
    __attribute__((weak, visibility("hidden")));
#endif

// Actual runtime Panic entry from panic.cpp. It is terminal and reports the
// cause plus a source span; synchronization misuse has no source span.
extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t cause,
                                                  uint64_t snapshot,
                                                  uint64_t begin,
                                                  uint64_t end) noexcept;

namespace {

#if defined(__linux__)
// Local Linux x86_64 syscall numbers, keeping kernel/libc headers out of the
// freestanding runtime.
constexpr long kSysFutex = 202;
constexpr long kSysGettid = 186;
constexpr long kSysClockGettime = 228;
constexpr long kClockMonotonic = 1;
constexpr long kFutexWait = 128; // FUTEX_WAIT_PRIVATE
constexpr long kFutexWake = 129; // FUTEX_WAKE_PRIVATE
using OwnerId = uint32_t;
#else
namespace darwin = lang::native::darwin;
using OwnerId = int64_t;
#endif

constexpr long kErrIntr = -4;
constexpr long kErrAgain = -11;
constexpr int64_t kTimedOut = -110;
constexpr int64_t kInvalidTimeout = -22;
#if defined(__linux__)
constexpr int64_t kNanoseconds = 1000000000;
constexpr int64_t kMaxSeconds = 0x7fffffffffffffffLL;
constexpr int64_t kMaxWaitSeconds = 9000000000LL;
#endif

// Mutex word values. A waiter always leaves the word at 2 while it sleeps, so
// an unlock that observes anything other than 1 must wake a sleeper.
constexpr uint32_t kMutexFree = 0;
constexpr uint32_t kMutexHeld = 1;
constexpr uint32_t kMutexContended = 2;

[[noreturn]] inline void misuse_panic() noexcept {
  lang_handle_panic_v1();
}

// Allocation failure uses the existing runtime cause (5).
[[noreturn]] inline void allocation_panic() noexcept {
  lang_native_panic_v1(5, 0, 0, 0);
}

inline OwnerId current_tid() noexcept {
#if defined(__APPLE__)
  const OwnerId result = darwin::thread_id();
#else
  long result;
  // Core startup owns the TLS cache. Hosted links still use the kernel ID.
  if (lang_native_cached_tid) {
    result = static_cast<long>(lang_native_cached_tid());
  } else {
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(kSysGettid)
                     : "rcx", "r11", "memory", "cc");
  }
#endif
  if (result <= 0) misuse_panic();
  return static_cast<OwnerId>(result);
}

#if defined(__linux__)
// futex(uaddr, op, val, timeout, uaddr2, val3). The timeout, second address
// and third value are always null/zero here, but x86_64 still requires their
// registers.
inline long sys_futex(uint32_t *address, long operation,
                      uint32_t value) noexcept {
  register long r10 __asm__("r10") = 0;
  register long r8 __asm__("r8") = 0;
  register long r9 __asm__("r9") = 0;
  long result;
  __asm__ volatile("syscall"
                   : "=a"(result)
                   : "a"(kSysFutex), "D"(address), "S"(operation),
                     "d"(static_cast<long>(value)), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory", "cc");
  return result;
}
struct KernelTime {
  int64_t seconds;
  int64_t nanoseconds;
};
inline long sys_time(long clock, KernelTime &out) noexcept {
  long result;
  __asm__ volatile("syscall"
                   : "=a"(result)
                   : "a"(kSysClockGettime), "D"(clock),
                     "S"(reinterpret_cast<long>(&out))
                   : "rcx", "r11", "memory", "cc");
  return result;
}
inline long sys_futex_wait_until(uint32_t *address, uint32_t value,
                                 const KernelTime *timeout) noexcept {
  register long r10 __asm__("r10") = reinterpret_cast<long>(timeout);
  register long r8 __asm__("r8") = 0;
  register long r9 __asm__("r9") = 0;
  long result;
  __asm__ volatile("syscall"
                   : "=a"(result)
                   : "a"(kSysFutex), "D"(address), "S"(kFutexWait),
                     "d"(static_cast<long>(value)), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory", "cc");
  return result;
}
struct Deadline {
  bool finite;
  int64_t seconds;
  int64_t nanoseconds;
  int64_t init(int64_t timeout_ns) noexcept {
    if (timeout_ns < -1) return kInvalidTimeout;
    finite = timeout_ns >= 0;
    if (!finite) return 0;
    if (timeout_ns == 0) {
      seconds = 0;
      nanoseconds = 0;
      return 0;
    }
    KernelTime now;
    const long status = sys_time(kClockMonotonic, now);
    if (status < 0) return status;
    if (now.seconds < 0 || now.nanoseconds < 0 ||
        now.nanoseconds >= kNanoseconds)
      return kInvalidTimeout;
    const int64_t whole = timeout_ns / kNanoseconds;
    const int64_t part = timeout_ns % kNanoseconds;
    if (whole > kMaxSeconds - now.seconds) {
      seconds = kMaxSeconds;
      nanoseconds = kNanoseconds - 1;
      return 0;
    }
    seconds = now.seconds + whole;
    nanoseconds = now.nanoseconds + part;
    if (nanoseconds >= kNanoseconds) {
      if (seconds == kMaxSeconds)
        nanoseconds = kNanoseconds - 1;
      else {
        ++seconds;
        nanoseconds -= kNanoseconds;
      }
    }
    return 0;
  }
  int64_t remaining(KernelTime &out) noexcept {
    KernelTime now;
    const long status = sys_time(kClockMonotonic, now);
    if (status < 0) return status;
    if (now.seconds > seconds ||
        (now.seconds == seconds && now.nanoseconds >= nanoseconds))
      return kTimedOut;
    int64_t whole = seconds - now.seconds;
    int64_t part = nanoseconds - now.nanoseconds;
    if (part < 0) {
      --whole;
      part += kNanoseconds;
    }
    if (whole < 0 || (whole == 0 && part == 0)) return kTimedOut;
    if (whole > kMaxWaitSeconds) {
      whole = kMaxWaitSeconds;
      part = 0;
    }
    out = {whole, part};
    return 0;
  }
};
#else
struct Deadline {
  bool finite;
  uint64_t ticks;
  int64_t init(int64_t timeout_ns) noexcept {
    if (timeout_ns < -1) return kInvalidTimeout;
    finite = timeout_ns >= 0;
    if (timeout_ns <= 0) return 0;
    return darwin::monotonic_deadline(static_cast<uint64_t>(timeout_ns), ticks);
  }
};
#endif

// Restart only on EINTR. EAGAIN means the futex word changed before sleep and
// the caller's predicate loop must re-check it.
inline void futex_wait(uint32_t *address, uint32_t expected) noexcept {
  for (;;) {
#if defined(__APPLE__)
    const int status = darwin::address_wait(address, expected);
    const int64_t result = status < 0 ? darwin::error(-status) : 0;
#else
    const long result = sys_futex(address, kFutexWait, expected);
#endif
    if (result >= 0 || result == kErrAgain) return;
    if (result != kErrIntr) misuse_panic();
  }
}

inline void futex_wake(uint32_t *address) noexcept {
#if defined(__APPLE__)
  if (darwin::address_wake(address, false) < 0) misuse_panic();
#else
  if (sys_futex(address, kFutexWake, 1u) < 0) misuse_panic();
#endif
}

// Notifiers still hold the queue lock through wake so the waiter's stack
// stays alive. Contention sleeps on the lock word, without changing the
// caller's GC state. Queue owners do not poll, call user code or wait.
struct QueueLock {
  uint32_t value;
};

inline void queue_acquire(QueueLock &lock) noexcept {
  uint32_t free = kMutexFree;
  if (__atomic_compare_exchange_n(&lock.value, &free, kMutexHeld, false,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return;
  while (__atomic_exchange_n(&lock.value, kMutexContended, __ATOMIC_ACQUIRE) !=
         kMutexFree)
    futex_wait(&lock.value, kMutexContended);
}

inline void queue_release(QueueLock &lock) noexcept {
  if (__atomic_exchange_n(&lock.value, kMutexFree, __ATOMIC_RELEASE) == kMutexContended)
    futex_wake(&lock.value);
}

struct MutexState {
  // 0 free, 1 held, 2 held with waiters.
  uint32_t lock;
  // Kernel thread ID of the owner, or 0 when unlocked.
  OwnerId owner;
};

struct Waiter {
  // Futex word: 0 waiting, 1 notified. Notifiers publish with release and
  // wakeers observe with acquire, so no generation counter can wrap.
  uint32_t signalled;
  Waiter *next;
};

struct CondvarState {
  QueueLock queue_lock;
  Waiter *head;
  Waiter *tail;
  // Registered waiters that have not yet returned to their caller. Notifiers
  // remove entries from the list, but the count remains until the waiter
  // finishes, so destroying a condvar with signalled-but-not-returned waiters
  // still Panics.
  uint32_t waiters;
};

struct AtomicI64State {
  int64_t value;
};

struct MutexObject {
  LangHandle handle;
  MutexState state;
};

struct CondvarObject {
  LangHandle handle;
  CondvarState state;
};

struct AtomicI64Object {
  LangHandle handle;
  AtomicI64State state;
};

static_assert(sizeof(LangHandle) == 32, "LangHandle layout must stay 32 bytes");
static_assert(offsetof(LangHandle, weak_control) == 24,
              "Weak slot must follow destroy");
static_assert(offsetof(MutexObject, handle) == 0,
              "handle must be the first MutexObject member");
static_assert(offsetof(CondvarObject, handle) == 0,
              "handle must be the first CondvarObject member");
static_assert(offsetof(AtomicI64Object, handle) == 0,
              "handle must be the first AtomicI64Object member");
static_assert(alignof(AtomicI64Object) >= alignof(int64_t),
              "AtomicI64 state must be naturally aligned");
static_assert(offsetof(LangHandle, kind) == LANG_NATIVE_HANDLE_KIND_OFFSET_V1);
static_assert(offsetof(AtomicI64Object, state) + offsetof(AtomicI64State, value) ==
              LANG_NATIVE_ATOMIC_I64_VALUE_OFFSET_V1);

template <typename Object>
Object *allocate_object(LangHandleKind kind,
                        void (*destroy)(LangHandle *) noexcept) noexcept {
  void *memory = lang_alloc_v1(sizeof(Object), alignof(Object));
  if (!memory)
    allocation_panic();
  auto *object = static_cast<Object *>(memory);
  object->handle.refs = 1;
  object->handle.kind = kind;
  object->handle.destroy = destroy;
  object->handle.weak_control = nullptr;
  return object;
}

template <typename Object>
Object *require(LangHandle *handle, LangHandleKind kind) noexcept {
  if (!handle || handle->kind != kind)
    misuse_panic();
  return reinterpret_cast<Object *>(handle);
}

void mutex_destroy(LangHandle *handle) noexcept {
  auto *object = reinterpret_cast<MutexObject *>(handle);
  if (__atomic_load_n(&object->state.lock, __ATOMIC_ACQUIRE) != kMutexFree ||
      __atomic_load_n(&object->state.owner, __ATOMIC_RELAXED) != 0)
    misuse_panic();
  lang_free_v1(handle);
}

void condvar_destroy(LangHandle *handle) noexcept {
  auto *object = reinterpret_cast<CondvarObject *>(handle);
  queue_acquire(object->state.queue_lock);
  const bool busy =
      object->state.head != nullptr || object->state.waiters != 0;
  queue_release(object->state.queue_lock);
  if (busy)
    misuse_panic();
  lang_free_v1(handle);
}

void atomic_i64_destroy(LangHandle *handle) noexcept { lang_free_v1(handle); }

} // namespace

extern "C" {

LangHandle *lang_mutex_new_v1() noexcept {
  auto *object =
      allocate_object<MutexObject>(LangHandleKind::mutex, &mutex_destroy);
  object->state.lock = kMutexFree;
  object->state.owner = 0;
  return &object->handle;
}

void lang_mutex_lock_v1(LangHandle *handle) noexcept {
  auto *object = require<MutexObject>(handle, LangHandleKind::mutex);
  MutexState &state = object->state;
  const OwnerId self = current_tid();

  uint32_t expected = kMutexFree;
  if (__atomic_compare_exchange_n(&state.lock, &expected, kMutexHeld, false,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    __atomic_store_n(&state.owner, self, __ATOMIC_RELAXED);
    return;
  }

  // The word is held. If this thread already owns it, this is a recursive
  // lock, which the nonrecursive contract rejects. The owner word is cleared
  // before unlock publishes the free word, so a stale owner can never make a
  // different holder look like self.
  if (__atomic_load_n(&state.owner, __ATOMIC_RELAXED) == self)
    misuse_panic();

  for (;;) {
    // Mark contention and try to take the word. A zero result means the
    // previous owner released and this thread acquired.
    if (__atomic_exchange_n(&state.lock, kMutexContended, __ATOMIC_ACQUIRE) ==
        kMutexFree)
      break;
    {
      // Contended lock wait: the owner word is the only state read and no
      // runtime lock is held while sleeping.
      lang::native::gc_program::SafeGuard safe;
      futex_wait(&state.lock, kMutexContended);
    }
  }
  __atomic_store_n(&state.owner, self, __ATOMIC_RELAXED);
}

void lang_mutex_unlock_v1(LangHandle *handle) noexcept {
  auto *object = require<MutexObject>(handle, LangHandleKind::mutex);
  MutexState &state = object->state;
  const OwnerId self = current_tid();

  if (__atomic_load_n(&state.owner, __ATOMIC_RELAXED) != self)
    misuse_panic();

  // Clear ownership before publishing the free word; a new contender that sees
  // the held word but the zero owner simply blocks instead of reporting a
  // recursive lock.
  __atomic_store_n(&state.owner, 0u, __ATOMIC_RELAXED);
  if (__atomic_exchange_n(&state.lock, kMutexFree, __ATOMIC_RELEASE) !=
      kMutexHeld)
    futex_wake(&state.lock);
}

LangHandle *lang_condvar_new_v1() noexcept {
  auto *object =
      allocate_object<CondvarObject>(LangHandleKind::condvar, &condvar_destroy);
  object->state.queue_lock.value = 0;
  object->state.head = nullptr;
  object->state.tail = nullptr;
  object->state.waiters = 0;
  return &object->handle;
}

bool condvar_wait(LangHandle *condvar_handle, LangHandle *mutex_handle,
                  int64_t timeout_ns) noexcept {
  if (timeout_ns < -1) misuse_panic();
  auto *condvar =
      require<CondvarObject>(condvar_handle, LangHandleKind::condvar);
  auto *mutex = require<MutexObject>(mutex_handle, LangHandleKind::mutex);
  const OwnerId self = current_tid();

  if (__atomic_load_n(&mutex->state.owner, __ATOMIC_RELAXED) != self ||
      __atomic_load_n(&mutex->state.lock, __ATOMIC_RELAXED) == kMutexFree)
    misuse_panic();

  Deadline deadline{};
  const int64_t initialized = deadline.init(timeout_ns);
  if (initialized < 0) misuse_panic();

  Waiter waiter{0u, nullptr};

  // Register before releasing the external mutex. A notifier that observes the
  // predicate change after the unlock must therefore find this waiter.
  queue_acquire(condvar->state.queue_lock);
  waiter.next = nullptr;
  if (condvar->state.tail)
    condvar->state.tail->next = &waiter;
  else
    condvar->state.head = &waiter;
  condvar->state.tail = &waiter;
  ++condvar->state.waiters;
  queue_release(condvar->state.queue_lock);

  // The contract always releases the external mutex before sleeping, even for
  // a zero timeout, and reacquires it before returning on every path.
  lang_mutex_unlock_v1(mutex_handle);

  bool wait_error = false;
  for (;;) {
    // The futex word is checked under acquire. A notification stores it with
    // release before waking; EAGAIN/EINTR return to this predicate. Remaining
    // time is recomputed from the fixed monotonic deadline, never restarted.
    if (__atomic_load_n(&waiter.signalled, __ATOMIC_ACQUIRE)) break;
    if (timeout_ns == 0) break;
    long result;
#if defined(__APPLE__)
    {
      lang::native::gc_program::SafeGuard safe;
      result = deadline.finite
          ? darwin::address_wait_until(&waiter.signalled, 0u, deadline.ticks)
          : darwin::address_wait(&waiter.signalled, 0u);
    }
    if (result == -ETIMEDOUT) break;
    if (result < 0) result = darwin::error(static_cast<int>(-result));
#else
    if (deadline.finite) {
      KernelTime remaining;
      const int64_t status = deadline.remaining(remaining);
      if (status == kTimedOut) break;
      if (status < 0) {
        wait_error = true;
        break;
      }
      lang::native::gc_program::SafeGuard safe;
      result = sys_futex_wait_until(&waiter.signalled, 0u, &remaining);
    } else {
      lang::native::gc_program::SafeGuard safe;
      result = sys_futex(&waiter.signalled, kFutexWait, 0u);
    }
#endif
    if (result >= 0 || result == kErrIntr || result == kErrAgain ||
        result == kTimedOut)
      continue;
    wait_error = true;
    break;
  }

  // A notifier may still hold the queue lock while it touches this stack
  // waiter. Reacquire it before removing links, decrementing the count or
  // returning, so the notifier never writes through a dead stack pointer.
  // The signalled word is read under the same lock, which makes the final
  // notification-versus-timeout decision race-free.
  queue_acquire(condvar->state.queue_lock);
  Waiter **link = &condvar->state.head;
  Waiter *previous = nullptr;
  while (*link && *link != &waiter) {
    previous = *link;
    link = &(*link)->next;
  }
  if (*link == &waiter) {
    *link = waiter.next;
    if (condvar->state.tail == &waiter)
      condvar->state.tail = previous;
  }
  if (condvar->state.waiters != 0)
    --condvar->state.waiters;
  const bool notified =
      __atomic_load_n(&waiter.signalled, __ATOMIC_ACQUIRE) != 0;
  queue_release(condvar->state.queue_lock);

  // The contract is that wait returns with the external mutex held, including
  // timeout and error cleanup paths.
  lang_mutex_lock_v1(mutex_handle);
  if (wait_error) misuse_panic();
  return notified;
}
void lang_condvar_wait_v1(LangHandle *condvar_handle,
                          LangHandle *mutex_handle) noexcept {
  (void)condvar_wait(condvar_handle, mutex_handle, -1);
}

bool lang_condvar_wait_for_v1(LangHandle *condvar_handle,
                              LangHandle *mutex_handle,
                              int64_t timeout_ns) noexcept {
  return condvar_wait(condvar_handle, mutex_handle, timeout_ns);
}

void lang_condvar_notify_one_v1(LangHandle *handle) noexcept {
  auto *condvar = require<CondvarObject>(handle, LangHandleKind::condvar);
  queue_acquire(condvar->state.queue_lock);

  Waiter *previous = nullptr;
  Waiter *waiter = condvar->state.head;
  while (waiter &&
         __atomic_load_n(&waiter->signalled, __ATOMIC_RELAXED) != 0) {
    previous = waiter;
    waiter = waiter->next;
  }

  if (waiter) {
    if (previous)
      previous->next = waiter->next;
    else
      condvar->state.head = waiter->next;
    if (condvar->state.tail == waiter)
      condvar->state.tail = previous;
    waiter->next = nullptr;

    // Release the signalled word while holding the queue lock, then wake. The
    // waiter cannot return before reacquiring this lock, so this stack node is
    // still alive for the wakeup.
    __atomic_store_n(&waiter->signalled, 1u, __ATOMIC_RELEASE);
    futex_wake(&waiter->signalled);
  }

  queue_release(condvar->state.queue_lock);
}

void lang_condvar_notify_all_v1(LangHandle *handle) noexcept {
  auto *condvar = require<CondvarObject>(handle, LangHandleKind::condvar);
  queue_acquire(condvar->state.queue_lock);

  Waiter *waiter = condvar->state.head;
  condvar->state.head = nullptr;
  condvar->state.tail = nullptr;
  while (waiter) {
    Waiter *next = waiter->next;
    waiter->next = nullptr;
    if (__atomic_load_n(&waiter->signalled, __ATOMIC_RELAXED) == 0) {
      __atomic_store_n(&waiter->signalled, 1u, __ATOMIC_RELEASE);
      futex_wake(&waiter->signalled);
    }
    waiter = next;
  }

  queue_release(condvar->state.queue_lock);
}

LangHandle *lang_atomic_i64_new_v1(int64_t initial) noexcept {
  auto *object = allocate_object<AtomicI64Object>(LangHandleKind::atomic_i64,
                                                  &atomic_i64_destroy);
  object->state.value = initial;
  return &object->handle;
}

int64_t lang_atomic_i64_load_v1(LangHandle *handle) noexcept {
  auto *object = require<AtomicI64Object>(handle, LangHandleKind::atomic_i64);
  return __atomic_load_n(&object->state.value, __ATOMIC_SEQ_CST);
}

void lang_atomic_i64_store_v1(LangHandle *handle, int64_t value) noexcept {
  auto *object = require<AtomicI64Object>(handle, LangHandleKind::atomic_i64);
  __atomic_store_n(&object->state.value, value, __ATOMIC_SEQ_CST);
}

int64_t lang_atomic_i64_fetch_add_v1(LangHandle *handle,
                                     int64_t delta) noexcept {
  auto *object = require<AtomicI64Object>(handle, LangHandleKind::atomic_i64);
  return __atomic_fetch_add(&object->state.value, delta, __ATOMIC_SEQ_CST);
}

bool lang_atomic_i64_compare_exchange_v1(LangHandle *handle, int64_t expected,
                                         int64_t desired) noexcept {
  auto *object = require<AtomicI64Object>(handle, LangHandleKind::atomic_i64);
  int64_t observed = expected;
  return __atomic_compare_exchange_n(&object->state.value, &observed, desired,
                                     false, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST);
}

} // extern "C"

#endif
