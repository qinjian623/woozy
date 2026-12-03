#include "slice.hpp"

#if defined(__linux__) && defined(__x86_64__)
extern "C" const unsigned char lang_vec_single_thread_inline_v1 __attribute__((weak));
extern "C" void lang_vec_observe_v1(uint32_t, const void *, uint64_t) __attribute__((weak));
#endif

extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t, uint64_t,
                                                 uint64_t, uint64_t) noexcept;

// The borrowed-Slice ABI depends on the published LangVec layout.
static_assert(sizeof(LangVec) == 80, "LangVec ABI must stay 80 bytes");
static_assert(offsetof(LangVec, length) == 8, "LangVec length offset changed");
static_assert(offsetof(LangVec, initialized) == 16,
              "LangVec initialized offset changed");
static_assert(offsetof(LangVec, iterations) == 32,
              "LangVec iterations offset changed");

namespace {

constexpr uint64_t kMaxU64 = ~uint64_t{0};

[[noreturn]] void slice_panic(uint32_t cause) noexcept {
  lang_native_panic_v1(cause, 0, 0, 0);
}

// A zeroed LangSlice is the only owner-less state. It represents no borrow and
// can be copied, inspected, or dropped repeatedly without touching a Vec.
void require_blank_or_owner(const LangSlice &slice) noexcept {
  if (!slice.owner && (slice.start || slice.length)) slice_panic(10);
}

// start + length must not wrap, stay inside the Vec length, and (for a new
// borrowed view) cover only initialized elements.
void validate_range(LangVec *owner, uint64_t start, uint64_t length,
                    bool check_initialized) noexcept {
  if (!owner) slice_panic(10);
  if (start > kMaxU64 - length) slice_panic(9);
  const uint64_t end = start + length;
  if (end > owner->length) slice_panic(9);
  if (check_initialized && end > owner->initialized) slice_panic(4);
}

void validate_live(const LangSlice &slice, bool check_initialized) noexcept {
  require_blank_or_owner(slice);
  if (!slice.owner) return;
  validate_range(slice.owner, slice.start, slice.length, check_initialized);
}

#if defined(__linux__) && defined(__x86_64__)
// Called only by a compiler that has already ruled out other threads.
bool use_ordinary_counters() noexcept {
  return &lang_vec_single_thread_inline_v1 && !lang_vec_observe_v1;
}
#endif

template <bool Ordinary> void unpin_and_release(LangVec *owner) noexcept {
  if constexpr (Ordinary) {
    if (!owner->iterations) slice_panic(8);
    --owner->iterations;
    if (owner->refs > 1) {
      --owner->refs;
      return;
    }
  } else {
    lang_vec_end_v1(owner);
  }
  // Preserve Weak detachment, collector hooks and element cleanup on final release.
  lang_vec_release_v1(owner);
}

// Pin after the strong retain. The caller must already synchronize structural
// Vec changes; rechecking against the pinned length makes an unsynchronized
// structural change fail rather than silently relocate the slice's data.
template <bool Ordinary>
void retain_and_pin(LangVec *owner, uint64_t end) noexcept {
  uint64_t pinned_length;
  if constexpr (Ordinary) {
    if (owner->refs == kMaxU64) slice_panic(7);
    ++owner->refs;
    if (owner->iterations == kMaxU64) slice_panic(8);
    ++owner->iterations;
    pinned_length = owner->length;
  } else {
    lang_vec_retain_v1(owner);
    pinned_length = lang_vec_begin_v1(owner);
  }
  if (end > pinned_length) {
    unpin_and_release<Ordinary>(owner);
    slice_panic(9);
  }
  if (end > owner->initialized) {
    unpin_and_release<Ordinary>(owner);
    slice_panic(4);
  }
}

template <bool Ordinary>
void slice_new(LangSlice *out, LangVec *owner, uint64_t start,
               uint64_t end) noexcept {
  if (!out || !owner) slice_panic(10);
  if (start > end) slice_panic(9);
  const uint64_t length = end - start;
  validate_range(owner, start, length, true);
  retain_and_pin<Ordinary>(owner, end);
  out->owner = owner;
  out->start = start;
  out->length = length;
}

template <bool Ordinary> void slice_copy(void *storage) noexcept {
  if (!storage) slice_panic(10);
  auto &slice = *static_cast<LangSlice *>(storage);
  require_blank_or_owner(slice);
  if (!slice.owner) return;

  const uint64_t start = slice.start;
  const uint64_t length = slice.length;
  validate_range(slice.owner, start, length, true);
  retain_and_pin<Ordinary>(slice.owner, start + length);
}

template <bool Ordinary> void slice_drop(void *storage) noexcept {
  if (!storage) slice_panic(10);
  auto &slice = *static_cast<LangSlice *>(storage);
  LangVec *owner = slice.owner;
  const uint64_t start = slice.start;
  const uint64_t length = slice.length;
  slice.owner = nullptr;
  slice.start = 0;
  slice.length = 0;

  if (!owner) {
    if (start || length) slice_panic(10);
    return;
  }
  validate_range(owner, start, length, true);
  // End the pin before final element cleanup can call back into Woozy.
  unpin_and_release<Ordinary>(owner);
}
template <bool Ordinary>
void slice_sub(LangSlice *out, const LangSlice *source,
               uint64_t start, uint64_t end) noexcept {
  if (!out || !source) slice_panic(10);
  LangVec *owner = source->owner;
  const uint64_t base_start = source->start;
  const uint64_t base_length = source->length;

  if (!owner) {
    if (base_start || base_length) slice_panic(10);
    if (start > end || end > base_length) slice_panic(9);
    out->owner = nullptr;
    out->start = 0;
    out->length = 0;
    return;
  }

  validate_range(owner, base_start, base_length, true);
  if (start > end || end > base_length) slice_panic(9);
  // Check the absolute endpoint before adding: a malformed source must not
  // make start + index wrap into a valid-looking Vec element.
  if (base_start > kMaxU64 - start || base_start > kMaxU64 - end)
    slice_panic(9);
  const uint64_t absolute_start = base_start + start;
  const uint64_t absolute_end = base_start + end;
  if (absolute_end < absolute_start) slice_panic(9);
  if (out == source) {
    // Replace an in-place source without leaking its old pin/reference. The
    // new view is fully pinned before the old view is released.
    LangSlice result{};
    slice_new<Ordinary>(&result, owner, absolute_start, absolute_end);
    unpin_and_release<Ordinary>(owner);
    *out = result;
    return;
  }
  slice_new<Ordinary>(out, owner, absolute_start, absolute_end);
}

} // namespace

extern "C" void lang_slice_new_v1(LangSlice *out, LangVec *owner,
                                  uint64_t start, uint64_t end) noexcept {
  slice_new<false>(out, owner, start, end);
}

extern "C" void lang_slice_copy_v1(void *storage) noexcept {
  slice_copy<false>(storage);
}

extern "C" void lang_slice_drop_v1(void *storage) noexcept {
  slice_drop<false>(storage);
}

#if defined(__linux__) && defined(__x86_64__)
// The compiler resolves these optional hooks only for proven single-threaded
// executables. Keep observer links and runtimes without the marker atomic.
extern "C" void lang_slice_new_single_thread_v1(
    LangSlice *out, LangVec *owner, uint64_t start, uint64_t end) noexcept {
  if (use_ordinary_counters()) slice_new<true>(out, owner, start, end);
  else slice_new<false>(out, owner, start, end);
}

extern "C" void lang_slice_copy_single_thread_v1(void *storage) noexcept {
  if (use_ordinary_counters()) slice_copy<true>(storage);
  else slice_copy<false>(storage);
}

extern "C" void lang_slice_drop_single_thread_v1(void *storage) noexcept {
  if (use_ordinary_counters()) slice_drop<true>(storage);
  else slice_drop<false>(storage);
}

extern "C" void lang_slice_sub_single_thread_v1(
    LangSlice *out, const LangSlice *source, uint64_t start, uint64_t end) noexcept {
  if (use_ordinary_counters()) slice_sub<true>(out, source, start, end);
  else slice_sub<false>(out, source, start, end);
}
#endif

extern "C" void lang_slice_sub_v1(LangSlice *out, const LangSlice *source,
                                  uint64_t start, uint64_t end) noexcept {
  slice_sub<false>(out, source, start, end);
}

extern "C" void *lang_slice_at_v1(const LangSlice *slice,
                                  uint64_t index) noexcept {
  if (!slice) slice_panic(10);
  LangVec *owner = slice->owner;
  if (!owner) {
    if (slice->start || slice->length) slice_panic(10);
    // A blank slice has no elements, so every index is out of bounds.
    slice_panic(4);
  }
  if (index >= slice->length) slice_panic(4);
  if (slice->start > kMaxU64 - index) slice_panic(9);
  // lang_vec_at_v1 rechecks the absolute length and initialized prefix and is
  // the only producer of the typed backend's slot pointer.
  return lang_vec_at_v1(owner, slice->start + index);
}

extern "C" uint64_t lang_slice_length_v1(const LangSlice *slice) noexcept {
  if (!slice) slice_panic(10);
  validate_live(*slice, false);
  return slice->length;
}
