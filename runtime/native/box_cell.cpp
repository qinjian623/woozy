#include "box_cell.hpp"

#include <cstddef>
#include <cstdint>

#include "alloc.hpp"

// Actual terminal Panic entry. The compact cell uses the existing native
// causes instead of defining a second panic protocol.
extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t cause,
                                                  uint64_t snapshot,
                                                  uint64_t begin,
                                                  uint64_t end) noexcept;

namespace {

constexpr uint64_t kMaxU64 = ~uint64_t{0};

[[noreturn]] inline void misuse_panic() noexcept {
  lang_handle_panic_v1();
}

[[noreturn]] inline void allocation_size_panic() noexcept {
  lang_native_panic_v1(6, 0, 0, 0);
}

[[noreturn]] inline void allocation_panic() noexcept {
  lang_native_panic_v1(5, 0, 0, 0);
}

// lang_handle_release_v1 detaches weak_control before calling this hook. The
// hook owns no payload cleanup: the payload is a transparent fixed value and
// the LangHandle address is the allocation base.
void destroy_box_cell(LangHandle *handle) noexcept {
  if (!handle || handle->kind != LangHandleKind::box_cell ||
      handle->destroy != destroy_box_cell)
    misuse_panic();
  lang_free_v1(handle);
}

} // namespace

extern "C" LangHandle *lang_box_cell_new_v1(uint64_t payload_bytes,
                                             uint64_t payload_align) noexcept {
  if (!payload_bytes) misuse_panic();
  if (!payload_align || (payload_align & (payload_align - 1)) != 0 ||
      payload_align > kLangBoxCellMaxPayloadAlignV1 ||
      kLangBoxCellPayloadOffsetV1 % payload_align != 0)
    misuse_panic();
  // The fixed offset is part of the allocation size, so reject it before the
  // allocator can round an overflowing request.
  if (payload_bytes > kMaxU64 - kLangBoxCellHeaderBytesV1)
    allocation_size_panic();

  const uint64_t allocation_bytes =
      kLangBoxCellHeaderBytesV1 + payload_bytes;
  // The prefix needs only 8-byte alignment, but one 16-aligned allocator call
  // keeps the payload 16-aligned in practice. The public payload_align limit
  // remains 8; that physical fact is not a v1 guarantee.
  void *memory = lang_alloc_v1(allocation_bytes, 16);
  if (!memory) allocation_panic();

  auto *cell = static_cast<LangHandle *>(memory);
  cell->refs = 1;
  cell->kind = LangHandleKind::box_cell;
  cell->destroy = destroy_box_cell;
  // Publish a null canonical Weak slot exactly like every other ARC handle.
  cell->weak_control = nullptr;
  return cell;
}

extern "C" void *lang_box_cell_payload_v1(LangHandle *cell) noexcept {
  if (!cell || cell->kind != LangHandleKind::box_cell ||
      cell->destroy != destroy_box_cell)
    misuse_panic();
  return reinterpret_cast<unsigned char *>(cell) +
         kLangBoxCellPayloadOffsetV1;
}
