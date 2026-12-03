#ifndef LANG_RUNTIME_NATIVE_BOX_CELL_HPP
#define LANG_RUNTIME_NATIVE_BOX_CELL_HPP

#include <cstddef>
#include <cstdint>

#include "handle.hpp"

// Private compact fixed-payload Box cell ABI, version 1.
//
// Layout of one allocation returned by lang_box_cell_new_v1:
//
//   offset  0: LangHandle (32 bytes, 8-byte aligned)
//   offset 24: LangHandle::weak_control, the existing canonical Weak slot
//   offset 32: payload (payload_bytes, caller-selected alignment <= 8)
//
// The payload shares the LangHandle allocation. There is no second allocation,
// no descriptor pointer, and no length/capacity/stride word. The cell never
// grows or relocates. lang_free_v1 receives the LangHandle address.
//
// Payload contract:
//   * payload_bytes must be non-zero.
//   * payload_align must be a power of two in [1, 8] and divide offset 32.
//     alignof(T) == 16 or larger is explicitly unsupported by this version,
//     even though the allocator base happens to be 16-byte aligned.
//   * The payload is uninitialized on return. The runtime never runs a
//     constructor, copy, move, drop, or destructor on it. Construction and
//     destruction of the payload value are transparent to this ABI.
//   * The payload must contain only a fixed-size value with no ARC owner,
//     copy/drop callback, Weak edge, or other managed reference. This API does
//     not register the cell with the cycle collector and does not trace it.
//     It is not a general replacement for LangVec for owning elements.
//   * The cell is ordinary ARC-shared through LangHandle retain/release.
//     lang_handle_release_v1 performs the final Weak detach before calling the
//     private destroy hook, which frees this one allocation.
//
// Typed emitters should load/store exactly the statically known payload width
// at (unsigned char *)handle + 32. The handle prefix is 8-byte aligned and the
// payload offset is 32, so widths aligned to 1, 2, 4, or 8 are valid. A
// generated load/store may omit the dynamic kind check only when the value's
// static type proves it is this compact cell kind. The checked payload helper
// below is for tests, dynamic validation, and diagnostic paths, not for every
// production get/set. The in-header typed helpers model the direct emitter
// form; they do not validate kind at runtime.
inline constexpr uint64_t kLangBoxCellVersionV1 = 1;
inline constexpr uint64_t kLangBoxCellHeaderBytesV1 = sizeof(LangHandle);
inline constexpr uint64_t kLangBoxCellPayloadOffsetV1 = sizeof(LangHandle);
inline constexpr uint64_t kLangBoxCellMaxPayloadAlignV1 = 8;

static_assert(kLangBoxCellHeaderBytesV1 == 32,
              "compact Box must keep the 32-byte LangHandle header");
static_assert(kLangBoxCellPayloadOffsetV1 == 32,
              "compact Box payload offset is part of the inline ABI");
static_assert(kLangBoxCellPayloadOffsetV1 % kLangBoxCellMaxPayloadAlignV1 == 0,
              "supported payload alignments must divide the fixed offset");
static_assert(offsetof(LangHandle, weak_control) == 24,
              "compact Box reuses the existing Weak slot at offset 24");

extern "C" {
// Minimal versioned private create. Panic rules (terminal LANG_NATIVE_PANIC):
//   * payload_bytes == 0                    -> runtime-handle-misuse (10)
//   * invalid/unsupported payload_align     -> runtime-handle-misuse (10)
//   * payload_bytes > UINT64_MAX - 32       -> allocation-size-overflow (6)
//   * lang_alloc_v1 returns null            -> allocation-failed (5)
LangHandle *lang_box_cell_new_v1(uint64_t payload_bytes,
                                 uint64_t payload_align) noexcept;

// Validate kind and destroy hook, then return the payload pointer. Null, a
// non-box_cell handle, or a forged destroy hook Panics with cause 10. Generated
// inline access may use the documented offset instead of calling this helper.
void *lang_box_cell_payload_v1(LangHandle *cell) noexcept;
}

template <typename T>
inline T lang_box_cell_load_v1(const LangHandle *cell) noexcept {
  static_assert(sizeof(T) != 0, "compact Box supports only non-empty values");
  static_assert(alignof(T) <= kLangBoxCellMaxPayloadAlignV1,
                "compact Box v1 does not support payload alignment above 8");
  static_assert(kLangBoxCellPayloadOffsetV1 % alignof(T) == 0,
                "payload offset must satisfy the value alignment");
  T value;
  __builtin_memcpy(&value,
                   reinterpret_cast<const unsigned char *>(cell) +
                       kLangBoxCellPayloadOffsetV1,
                   sizeof(T));
  return value;
}

template <typename T>
inline void lang_box_cell_store_v1(LangHandle *cell, const T &value) noexcept {
  static_assert(sizeof(T) != 0, "compact Box supports only non-empty values");
  static_assert(alignof(T) <= kLangBoxCellMaxPayloadAlignV1,
                "compact Box v1 does not support payload alignment above 8");
  static_assert(kLangBoxCellPayloadOffsetV1 % alignof(T) == 0,
                "payload offset must satisfy the value alignment");
  __builtin_memcpy(reinterpret_cast<unsigned char *>(cell) +
                       kLangBoxCellPayloadOffsetV1,
                   &value, sizeof(T));
}

#endif
