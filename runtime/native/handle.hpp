#pragma once
#include <cstddef>
#include <cstdint>

struct LangWeakControl;

enum class LangHandleKind : uint64_t {
  thread = 1,
  mutex,
  condvar,
  atomic_i64,
  text,
  ipc,
  // Private compact fixed-payload Box cell from box_cell.hpp. Appended after
  // every existing kind so old kind values and the 32-byte header stay fixed.
  box_cell,
};
struct LangHandle {
  uint64_t refs;
  LangHandleKind kind;
  void (*destroy)(LangHandle *) noexcept;
  // Canonical Weak slot for ARC-shared handles. Constructors write null before
  // publication; the shared release path detaches it once before destroy.
  LangWeakControl *weak_control;
};
// The C++ seed emitter inlines nonfinal String-owner refcount updates against
// this exact prefix. String owners are only created as text handles by
// runtime/native/text.cpp, so the kind value and layout are part of the
// capability advertised by lang_text_owner_single_thread_inline_v1.
static_assert(sizeof(LangHandle) == 32 && alignof(LangHandle) == 8 &&
              offsetof(LangHandle, refs) == 0 &&
              offsetof(LangHandle, kind) == 8 &&
              offsetof(LangHandle, destroy) == 16 &&
              offsetof(LangHandle, weak_control) == 24);
static_assert(static_cast<uint64_t>(LangHandleKind::text) == 5);
static_assert(static_cast<uint64_t>(LangHandleKind::box_cell) == 7);
extern "C" void lang_handle_retain_v1(LangHandle *) noexcept;
extern "C" void lang_handle_release_v1(LangHandle *) noexcept;
extern "C" [[noreturn]] void lang_handle_panic_v1() noexcept;
