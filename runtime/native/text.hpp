#pragma once
#include "handle.hpp"
#include "vec.hpp"
#include <cstdint>

struct LangText {
  const uint8_t *data;
  uint64_t bytes;
  uint64_t length;
  LangHandle *owner;
};

// Inputs contain valid UTF-8 and an exact Unicode scalar count. Literal
// storage has no owner. Outputs own one reference and need no NUL terminator.
// Output storage is uninitialized, except concat/slice/compact may replace an input
// descriptor in place; that case releases the overwritten reference.
extern "C" {
void lang_text_concat_v1(LangText *out, const LangText *a,
                         const LangText *b) noexcept;
int32_t lang_text_compare_v1(const LangText *a, const LangText *b) noexcept;
// The inputs are equally sized readable ranges. Null is allowed when bytes is zero.
bool lang_text_bytes_equal_v1(const uint8_t *a, const uint8_t *b,
                             uint64_t bytes) noexcept;
uint32_t lang_text_at_v1(const LangText *text, uint64_t index) noexcept;
void lang_text_slice_v1(LangText *out, const LangText *text,
                        uint64_t start, uint64_t end) noexcept;
// Private std/text cursor protocol. Native positions are byte offsets at
// Unicode boundaries in the same source string. read packs the scalar in
// the high 32 bits and the forward step in the low 32 bits. Forward reads require a position
// before the end.
// A nonempty Native cursor slice retains its original source storage.
uint64_t lang_text_cursor_at_v1(const LangText *text, uint64_t index) noexcept;
uint64_t lang_text_cursor_read_v1(const LangText *text, uint64_t cursor) noexcept;
// Backward read takes the end boundary of a scalar and packs its byte width.
uint64_t lang_text_cursor_read_back_v1(const LangText *text, uint64_t end) noexcept;
void lang_text_compact_v1(LangText *out, const LangText *text) noexcept;
void lang_text_cursor_slice_v1(LangText *out, const LangText *text,
                              uint64_t start, uint64_t end) noexcept;
// Append the source bytes between two cursor positions, as for cursor_slice.
void lang_text_append_cursor_range_v1(LangVec *destination, const LangText *text,
                                     uint64_t start, uint64_t end) noexcept;
// Same checked range as cursor_slice, with storage independent of a heap input.
void lang_text_cursor_compact_v1(LangText *out, const LangText *text,
                                uint64_t start, uint64_t end) noexcept;
// Compose a new copy of checked cursor ranges, with separator between ranges.
// Each pair of values in ranges refers to the same immutable source text.
void lang_text_join_ranges_v1(LangText *out, const LangText *source,
                              const LangVec *ranges, const LangText *separator) noexcept;
// Return the first matching byte at or after start, or the Vec length.
uint64_t lang_text_find_byte_v1(const LangVec *bytes, uint64_t start,
                               uint8_t needle) noexcept;
// Return the first matching raw byte at or after start, or the byte length.
// The borrowed range comes from a valid immutable string. An out-of-range
// start returns the byte length without reading any byte.
uint64_t lang_text_find_byte_in_string_v1(const uint8_t *data, uint64_t bytes,
                                         uint64_t start, uint8_t needle) noexcept;
// Return the last matching byte in [0, end), or bytes on a miss or invalid end.
uint64_t lang_text_find_byte_before_v1(const uint8_t *data, uint64_t bytes,
                                      uint64_t end, uint8_t needle) noexcept;
uint64_t lang_text_count_rune_v1(const LangText *text, uint32_t rune) noexcept;
// Return the first matching code-point index at or after start, or text length.
uint64_t lang_text_find_ascii_markers_v1(const uint8_t *data, uint64_t bytes,
                                         uint64_t first, uint64_t end,
                                         uint32_t markers) noexcept;
uint64_t lang_text_find_rune_v1(const LangText *text, uint64_t start,
                                uint32_t rune) noexcept;
// Classify ASCII markers packed in order from the low byte. On a primary
// match, write its first byte offset and return true. If only secondary
// markers match, write the text's byte length and return true. If nothing
// matches, return false and leave the output uninitialized.
bool lang_text_classify_ascii_v1(const LangText *text, uint32_t markers,
                                  uint64_t *out) noexcept;
// Same classification, with a checked append of the whole text on false.
// A true result leaves the published destination bytes and length unchanged.
bool lang_text_append_unmarked_ascii_v1(LangVec *destination, const LangText *text,
                                       uint32_t markers, uint64_t *out) noexcept;
// Package-private incremental slicing for std/unicode. cursor is a one-element
// Vec[u64] holding an opaque backend offset (Native byte offset, Python
// code-point offset). It advances by count code points and returns a retained
// view of the source, like lang_text_slice_v1. A zero count returns the empty
// string without advancing the cursor.
void lang_unicode_text_take_v1(LangText *out, const LangText *text,
                               LangVec *cursor, uint64_t count) noexcept;
// Invalid UTF-8/scalars return -EINVAL and initialize out to the empty string.
int64_t lang_text_from_bytes_v1(LangText *out, const LangVec *bytes) noexcept;
// Private std/text transfer used by std/csv. `bytes` is a fully initialized
// trivial Vec[u8] carrying one caller-owned reference. This entry always
// consumes exactly that reference: success moves the payload when the Vec is
// unique, unpinned, Weak-free and unobserved, otherwise it copies and releases
// the offered reference. Invalid UTF-8 returns -EINVAL with an empty String
// after releasing the Vec. A pinned final reference follows ordinary Vec
// release semantics (Panic); source callers only pass a fresh builder.
int64_t lang_text_take_bytes_v1(LangText *out, LangVec *bytes) noexcept;
// Private std/text checked range conversion (operation 246). The Vec must be
// a fully initialized byte vector and start <= end <= its length/initialized
// prefix. Invalid UTF-8 returns -EINVAL with out set to the empty string; an
// invalid range Panics. The historical symbol name is kept for runtime ABI
// stability; it is the single range-conversion implementation.
int64_t lang_csv_text_from_range_v1(LangText *out, const LangVec *bytes,
                                      uint64_t start, uint64_t end) noexcept;
int64_t lang_text_from_utf8_v1(LangText *out, const uint8_t *data, uint64_t bytes) noexcept;
int64_t lang_text_from_rune_v1(LangText *out, uint32_t rune) noexcept;
LangVec *lang_text_bytes_v1(const LangText *text) noexcept;
// Append encoded bytes in [start, end). The immutable text is borrowed for
// the copy only. The range need not align with Unicode scalar boundaries.
void lang_text_append_utf8_range_v1(LangVec *destination, const LangText *text,
                                    uint64_t start, uint64_t end) noexcept;
// Append all bytes, doubling an ASCII byte at and after its known first match.
// An invalid offset or a nonmatching/non-ASCII byte Panics.
void lang_text_append_doubled_ascii_v1(LangVec *destination, const LangText *text,
                                       uint64_t first, uint32_t byte) noexcept;
}
