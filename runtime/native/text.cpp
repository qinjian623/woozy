#include "text.hpp"
#include <bit>
#include <cstddef>
#include <new>
#include <type_traits>

extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t, uint64_t,
                                                 uint64_t, uint64_t) noexcept;
// Test-only weak Vec observer. Its presence forces the conservative copy path
// so identity/free event expectations remain identical to ordinary Vec drops.
extern "C" void lang_vec_observe_v1(uint32_t, const void *, uint64_t)
    __attribute__((weak));
static_assert(sizeof(LangText) == 32 && alignof(LangText) == 8 &&
              offsetof(LangText, data) == 0 && offsetof(LangText, bytes) == 8 &&
              offsetof(LangText, length) == 16 && offsetof(LangText, owner) == 24);

namespace {
constexpr int64_t kInvalid = -22;
constexpr uint64_t kHighBits = 0x8080808080808080ULL;
constexpr auto kTextKind = LangHandleKind::text;
[[noreturn]] void panic(uint32_t cause) noexcept {
  lang_native_panic_v1(cause, 0, 0, 0);
}
void destroy(LangHandle *owner) noexcept { lang_free_v1(owner); }
LangText allocate(uint64_t bytes, uint64_t length) noexcept {
  if (!bytes) return {};
  if (bytes > ~uint64_t{0} - sizeof(LangHandle)) panic(6);
  auto *owner = static_cast<LangHandle *>(
      lang_alloc_v1(sizeof(LangHandle) + bytes, alignof(LangHandle)));
  if (!owner) panic(5);
  *owner = {1, kTextKind, destroy, nullptr};
  return {reinterpret_cast<const uint8_t *>(owner + 1), bytes, length, owner};
}
void copy(uint8_t *__restrict to, const uint8_t *__restrict from,
          uint64_t bytes) noexcept {
  for (uint64_t i = 0; i < bytes; ++i) to[i] = from[i];
}
bool scalar(uint32_t rune) noexcept {
  return rune <= 0x10ffff && !(rune >= 0xd800 && rune <= 0xdfff);
}
uint32_t scalar_width(uint32_t rune) noexcept {
  return rune < 0x80 ? 1 : rune < 0x800 ? 2 : rune < 0x10000 ? 3 : 4;
}
void write_scalar(uint8_t *data, uint32_t rune, uint32_t width) noexcept {
  if (width == 1) {
    data[0] = static_cast<uint8_t>(rune);
    return;
  }
  for (auto i = width - 1; i != 0; --i) {
    data[i] = static_cast<uint8_t>(0x80 | (rune & 0x3f));
    rune >>= 6;
  }
  data[0] = static_cast<uint8_t>((width == 2 ? 0xc0 : width == 3 ? 0xe0 : 0xf0) | rune);
}
bool decode(const uint8_t *data, uint64_t bytes, uint64_t &offset,
            uint32_t &rune) noexcept {
  if (offset >= bytes) return false;
  const uint8_t first = data[offset];
  uint32_t count;
  if (first < 0x80) { rune = first; ++offset; return true; }
  if (first >= 0xc2 && first <= 0xdf) { count = 2; rune = first & 0x1f; }
  else if (first >= 0xe0 && first <= 0xef) { count = 3; rune = first & 0x0f; }
  else if (first >= 0xf0 && first <= 0xf4) { count = 4; rune = first & 0x07; }
  else return false;
  if (count > bytes - offset) return false;
  for (uint32_t i = 1; i < count; ++i) {
    const uint8_t byte = data[offset + i];
    if ((byte & 0xc0) != 0x80) return false;
    rune = (rune << 6) | (byte & 0x3f);
  }
  if ((count == 2 && rune < 0x80) || (count == 3 && rune < 0x800) ||
      (count == 4 && rune < 0x10000) || !scalar(rune)) return false;
  offset += count;
  return true;
}
bool count(const uint8_t *data, uint64_t bytes, uint64_t &length) noexcept {
  length = 0;
  uint64_t offset = 0;
  while (bytes - offset >= sizeof(uint64_t)) {
    uint64_t word;
    __builtin_memcpy(&word, data + offset, sizeof word);
    const auto end = offset + sizeof word;
    if ((word & kHighBits) == 0) {
      offset = end;
      length += sizeof word;
    } else {
      // A scalar starting in this word may extend into the next one.
      do {
        uint32_t rune;
        if (!decode(data, bytes, offset, rune)) return false;
        ++length;
      } while (offset < end);
    }
  }
  while (offset < bytes) {
    uint32_t rune;
    if (!decode(data, bytes, offset, rune)) return false;
    ++length;
  }
  return true;
}
// The replaced Vec descriptor is large enough for a text owner. The public
// LangHandle prefix is the ABI consumed by ordinary String retain/release;
// payload is read only by the external-payload destroy callback.
struct LangTextTransferOwner {
  LangHandle handle;
  void *payload;
};
static_assert(std::is_standard_layout_v<LangHandle>);
static_assert(std::is_trivially_copyable_v<LangHandle>);
static_assert(std::is_trivially_destructible_v<LangHandle>);
static_assert(std::is_standard_layout_v<LangVec>);
static_assert(std::is_trivially_copyable_v<LangVec>);
static_assert(std::is_trivially_destructible_v<LangVec>);
static_assert(std::is_standard_layout_v<LangTextTransferOwner>);
static_assert(sizeof(LangTextTransferOwner) == 40);
static_assert(alignof(LangTextTransferOwner) == 8);
static_assert(offsetof(LangTextTransferOwner, handle) == 0);
static_assert(offsetof(LangTextTransferOwner, payload) == 32);
constexpr uint64_t kVecHeaderBytes =
    (static_cast<uint64_t>(sizeof(LangVec)) + 15) & ~uint64_t{15};
static_assert(kVecHeaderBytes == 80);
static_assert(sizeof(LangTextTransferOwner) <= kVecHeaderBytes);

void destroy_inline_transfer_owner(LangHandle *handle) noexcept {
  // The payload is interior storage of this same allocation.
  lang_free_v1(handle);
}
void destroy_external_transfer_owner(LangHandle *handle) noexcept {
  // Match Vec final-release order: free the separate payload before the
  // descriptor allocation. The saved pointer belongs to the new owner, not to
  // the replaced Vec fields.
  auto *owner = reinterpret_cast<LangTextTransferOwner *>(handle);
  void *payload = owner->payload;
  lang_free_v1(payload);
  lang_free_v1(handle);
}

// Same strict UTF-8 language as count(), with the four-word ASCII block scan
// used by the measured transfer candidate. Keeping this local leaves the stock
// conversion routine unchanged.
bool count_utf8(const uint8_t *data, uint64_t bytes, uint64_t &length) noexcept {
  length = 0;
  uint64_t offset = 0;
  while (bytes - offset >= 4 * sizeof(uint64_t)) {
    uint64_t first, second, third, fourth;
    __builtin_memcpy(&first, data + offset, sizeof first);
    __builtin_memcpy(&second, data + offset + 8, sizeof second);
    __builtin_memcpy(&third, data + offset + 16, sizeof third);
    __builtin_memcpy(&fourth, data + offset + 24, sizeof fourth);
    if (((first | second | third | fourth) & kHighBits) != 0) break;
    offset += 4 * sizeof(uint64_t);
    length += 4 * sizeof(uint64_t);
  }
  while (bytes - offset >= sizeof(uint64_t)) {
    uint64_t word;
    __builtin_memcpy(&word, data + offset, sizeof word);
    const auto end = offset + sizeof word;
    if ((word & kHighBits) == 0) {
      offset = end;
      length += sizeof word;
    } else {
      do {
        uint32_t rune;
        if (!decode(data, bytes, offset, rune)) return false;
        ++length;
      } while (offset < end);
    }
  }
  while (offset < bytes) {
    uint32_t rune;
    if (!decode(data, bytes, offset, rune)) return false;
    ++length;
  }
  return true;
}

// A continuation byte has the high bit set and the next bit clear.
// Sum the continuation flags by byte; byte order does not affect the sum.
unsigned scalar_starts_word(const uint8_t *data) noexcept {
  uint64_t word;
  __builtin_memcpy(&word, data, sizeof word);
  const auto continuations = word & ~(word << 1) & kHighBits;
  constexpr uint64_t ones = 0x0101010101010101ULL;
  const auto count = ((continuations >> 7) * ones) >> 56;
  return sizeof word - static_cast<unsigned>(count);
}

uint64_t offset_for(const LangText &text, uint64_t index) noexcept {
  // Equal byte and scalar counts imply that this valid UTF-8 is ASCII.
  if (text.bytes == text.length) return index;
  // Inputs are checked text: valid UTF-8 with an exact scalar count, so the
  // scalars counted by length end exactly at bytes. Callers bound index by
  // length, so a suffix end is a constant-time lookup instead of a rescan.
  if (index == text.length) return text.bytes;
  // Past the midpoint the shorter side is the tail, so count scalars back
  // from the byte end instead of decoding index scalars from the front.
  // Each step skips a scalar's continuation bytes to its leading byte.
  if (index > text.length / 2) {
    // Callers bound index by length; keep the step count from wrapping if a
    // descriptor violates that precondition.
    if (index > text.length) panic(10);
    uint64_t remaining = text.length - index;
    uint64_t offset = text.bytes;
    constexpr auto width = sizeof(uint64_t);
    while (remaining > width && offset >= width) {
      offset -= width;
      remaining -= scalar_starts_word(text.data + offset);
    }
    while (remaining != 0) {
      if (!offset) panic(10);
      --offset;
      while ((text.data[offset] & 0xc0) == 0x80) {
        if (!offset) panic(10);
        --offset;
      }
      --remaining;
    }
    return offset;
  }
  uint64_t offset = 0;
  uint64_t remaining = index;
  constexpr auto width = sizeof(uint64_t);
  while (remaining >= width && text.bytes - offset >= width) {
    remaining -= scalar_starts_word(text.data + offset);
    offset += width;
  }
  if (offset != 0) {
    // A word can end in the middle of its last counted scalar.
    while (offset < text.bytes && (text.data[offset] & 0xc0) == 0x80) ++offset;
  }
  for (uint64_t i = 0; i < remaining; ++i) {
    uint32_t rune;
    if (!decode(text.data, text.bytes, offset, rune)) panic(10);
  }
  return offset;
}
void output(LangText *out, LangText result, const LangText *a,
            const LangText *b = nullptr) noexcept {
  auto *old = (out == a || out == b) ? out->owner : nullptr;
  *out = result;
  if (old) lang_handle_release_v1(old);
}
bool cursor_boundary(const LangText &text, uint64_t offset) noexcept {
  return offset <= text.bytes &&
      (offset == text.bytes || (text.data[offset] & 0xc0) != 0x80);
}
uint64_t cursor_span_length(const LangText &text, uint64_t start,
                            uint64_t end) noexcept {
  if (start > end || !cursor_boundary(text, start) ||
      !cursor_boundary(text, end)) panic(9);
  if (start == 0 && end == text.bytes) return text.length;
  uint64_t length = end - start;
  if (text.bytes != text.length) {
    // Count leading bytes in the already validated UTF-8 span.
    auto offset = start;
    constexpr auto word_bytes = sizeof(uint64_t);
    for (; end - offset >= word_bytes; offset += word_bytes)
      length -= word_bytes - scalar_starts_word(text.data + offset);
    for (; offset < end; ++offset)
      length -= (text.data[offset] & 0xc0) == 0x80;
  }
  return length;
}
// All lane loads have a full readable span. Matching a complete canonical
// UTF-8 encoding also matches its scalar, since a lead byte cannot equal a
// continuation byte. Lane positions are kept in memory order.
using MatchLane = uint8_t __attribute__((vector_size(16)));
struct MatchMask {
  uint64_t first, second;
};

static inline MatchMask byte_mask(MatchLane lanes) noexcept {
  MatchMask mask;
  __builtin_memcpy(&mask, &lanes, sizeof(mask));
  return mask;
}

static inline unsigned first_match(uint64_t mask) noexcept {
  if constexpr (std::endian::native == std::endian::little)
    return std::countr_zero(mask) / 8;
  else
    return std::countl_zero(mask) / 8;
}

static inline unsigned count_matches(uint64_t mask) noexcept {
  constexpr uint64_t ones = 0x0101010101010101ULL;
  return static_cast<unsigned>((((mask >> 7) & ones) * ones) >> 56);
}

static inline MatchLane matching_byte(const uint8_t *data,
                                      MatchLane needle) noexcept {
  MatchLane lane;
  __builtin_memcpy(&lane, data, sizeof(lane));
  return lane == needle;
}

[[gnu::always_inline]] static inline uint64_t
find_byte(const uint8_t *data, uint64_t offset, uint64_t end,
          uint8_t needle) noexcept {
  const MatchLane repeated = MatchLane{} + needle;
  constexpr auto lane = sizeof(MatchLane);
  // Combine eight consecutive lanes before branching. On a long miss this
  // halves the reduction and loop-control work per byte.
  while (end - offset >= 8 * lane) {
    const auto a = matching_byte(data + offset, repeated);
    const auto b = matching_byte(data + offset + lane, repeated);
    const auto c = matching_byte(data + offset + 2 * lane, repeated);
    const auto d = matching_byte(data + offset + 3 * lane, repeated);
    const auto e = matching_byte(data + offset + 4 * lane, repeated);
    const auto f = matching_byte(data + offset + 5 * lane, repeated);
    const auto g = matching_byte(data + offset + 6 * lane, repeated);
    const auto h = matching_byte(data + offset + 7 * lane, repeated);
    const auto full = byte_mask(((a | b) | (c | d)) | ((e | f) | (g | h)));
    if (full.first || full.second) {
      const MatchLane matches_by_lane[] = {a, b, c, d, e, f, g, h};
      for (const auto matches : matches_by_lane) {
        const auto mask = byte_mask(matches);
        if (mask.first) return offset + first_match(mask.first);
        if (mask.second) return offset + 8 + first_match(mask.second);
        offset += lane;
      }
    } else {
      offset += 8 * lane;
    }
  }
  while (end - offset >= lane) {
    const auto mask = byte_mask(matching_byte(data + offset, repeated));
    if (mask.first) return offset + first_match(mask.first);
    if (mask.second) return offset + 8 + first_match(mask.second);
    offset += lane;
  }
  while (offset < end && data[offset] != needle) ++offset;
  return offset;
}

template <unsigned Width, bool First>
uint64_t scan_rune_bytes(const uint8_t *data, uint64_t offset, uint64_t bytes,
                         const uint8_t *needle) noexcept {
  const auto end = bytes - (Width - 1);
  if constexpr (First) {
    // A complete UTF-8 encoding starts with its lead byte. Scan for that
    // byte in bulk, then verify the short suffix only at candidates. Dense
    // lead-byte matches fall back to the full-pattern vector scan so that
    // repeated false candidates cannot make this path slower than before.
    uint64_t at = offset;
    unsigned rejected = 0;
    while (at < end) {
      const auto candidate = find_byte(data, at, end, needle[0]);
      if (candidate == end) return end;
      unsigned i = 1;
      while (i < Width && data[candidate + i] == needle[i]) ++i;
      if (i == Width) return candidate;
      at = candidate + 1;
      if (++rejected == 4) break;
    }
    offset = at;
  }
  constexpr auto lane = sizeof(MatchLane);
  uint64_t total = 0;
  if (end - offset >= lane) {
    MatchLane repeated[Width];
    for (unsigned i = 0; i < Width; ++i) repeated[i] = MatchLane{} + needle[i];
    do {
      auto matches = matching_byte(data + offset, repeated[0]);
      for (unsigned i = 1; i < Width; ++i)
        matches &= matching_byte(data + offset + i, repeated[i]);
      const auto mask = byte_mask(matches);
      if constexpr (First) {
        if (mask.first) return offset + first_match(mask.first);
        if (mask.second) return offset + 8 + first_match(mask.second);
      } else {
        total += count_matches(mask.first) + count_matches(mask.second);
      }
      offset += lane;
    } while (end - offset >= lane);
  }
  for (; offset < end; ++offset) {
    if (data[offset] != needle[0]) continue;
    unsigned i = 1;
    while (i < Width && data[offset + i] == needle[i]) ++i;
    if (i != Width) continue;
    if constexpr (First) return offset;
    ++total;
  }
  if constexpr (First) return end;
  return total;
}

LangText cursor_view(const LangText &text, uint64_t start, uint64_t end,
                     uint64_t length) noexcept {
  if (start == end) return {};
  if (text.owner) lang_handle_retain_v1(text.owner);
  return {text.data + start, end - start, length, text.owner};
}
} // namespace

extern "C" void lang_text_concat_v1(LangText *out, const LangText *a,
                                     const LangText *b) noexcept {
  if (!out || !a || !b) panic(10);
  if (a->bytes > ~uint64_t{0} - b->bytes ||
      a->length > ~uint64_t{0} - b->length) panic(6);
  LangText result;
  if (!a->bytes || !b->bytes) {
    result = a->bytes ? *a : *b;
    if (!result.bytes) result = {};
    if (result.owner) lang_handle_retain_v1(result.owner);
  } else {
    result = allocate(a->bytes + b->bytes, a->length + b->length);
    auto *data = const_cast<uint8_t *>(result.data);
    copy(data, a->data, a->bytes);
    copy(data + a->bytes, b->data, b->bytes);
  }
  output(out, result, a, b);
}
extern "C" int32_t lang_text_compare_v1(const LangText *a,
                                         const LangText *b) noexcept {
  if (!a || !b) panic(10);
  // Text is immutable. Views starting at the same address share their prefix.
  if (a->data != b->data) {
    const uint64_t bytes = a->bytes < b->bytes ? a->bytes : b->bytes;
    if (bytes && a->data[0] != b->data[0])
      return a->data[0] < b->data[0] ? -1 : 1;
    uint64_t i = bytes ? 1 : 0;
    for (; bytes - i >= sizeof(uint64_t); i += sizeof(uint64_t)) {
      uint64_t left, right;
      __builtin_memcpy(&left, a->data + i, sizeof left);
      __builtin_memcpy(&right, b->data + i, sizeof right);
      if (left == right) continue;
      // The first byte in memory must be the most significant byte.
      if constexpr (std::endian::native == std::endian::little)
        return __builtin_bswap64(left) < __builtin_bswap64(right) ? -1 : 1;
      if constexpr (std::endian::native == std::endian::big)
        return left < right ? -1 : 1;
      break;
    }
    for (; i < bytes; ++i)
      if (a->data[i] != b->data[i]) return a->data[i] < b->data[i] ? -1 : 1;
  }
  return a->bytes == b->bytes ? 0 : a->bytes < b->bytes ? -1 : 1;
}
extern "C" bool lang_text_bytes_equal_v1(const uint8_t *a, const uint8_t *b,
                                         uint64_t bytes) noexcept {
  // A block holds four native-width vectors. The fixed-size copies permit
  // unaligned ranges, and reads happen only within a complete block.
  using Bytes16 = uint64_t __attribute__((vector_size(16)));
  constexpr auto block_bytes = 4 * sizeof(Bytes16);
  if (bytes >= block_bytes) {
    // Preserve the cheap first-word rejection before pulling in a full block.
    uint64_t first_left, first_right;
    __builtin_memcpy(&first_left, a, sizeof first_left);
    __builtin_memcpy(&first_right, b, sizeof first_right);
    if (first_left != first_right) return false;
    do {
      Bytes16 different{};
      for (uint64_t offset = 0; offset < block_bytes; offset += sizeof(Bytes16)) {
        Bytes16 left, right;
        __builtin_memcpy(&left, a + offset, sizeof left);
        __builtin_memcpy(&right, b + offset, sizeof right);
        different |= left ^ right;
      }
      if ((different[0] | different[1]) != 0) return false;
      a += block_bytes;
      b += block_bytes;
      bytes -= block_bytes;
    } while (bytes >= block_bytes);
  }
  while (bytes >= sizeof(uint64_t)) {
    uint64_t left, right;
    __builtin_memcpy(&left, a, sizeof left);
    __builtin_memcpy(&right, b, sizeof right);
    if (left != right) return false;
    a += sizeof(uint64_t);
    b += sizeof(uint64_t);
    bytes -= sizeof(uint64_t);
  }
  for (uint64_t index = 0; index < bytes; ++index)
    if (a[index] != b[index]) return false;
  return true;
}
extern "C" uint32_t lang_text_at_v1(const LangText *text,
                                     uint64_t index) noexcept {
  if (!text) panic(10);
  if (index >= text->length) panic(4);
  if (text->bytes == text->length) return text->data[index];
  auto offset = offset_for(*text, index);
  uint32_t rune;
  if (!decode(text->data, text->bytes, offset, rune)) panic(10);
  return rune;
}
extern "C" void lang_text_slice_v1(LangText *out, const LangText *text,
                                    uint64_t start, uint64_t end) noexcept {
  if (!out || !text) panic(10);
  if (start > end || end > text->length) panic(9);
  if (start == end) return output(out, {}, text);
  const auto first = offset_for(*text, start), last = offset_for(*text, end);
  output(out, cursor_view(*text, first, last, end - start), text);
}
extern "C" uint64_t lang_text_cursor_at_v1(const LangText *text,
                                            uint64_t index) noexcept {
  if (!text) panic(10);
  if (index > text->length) panic(9);
  return offset_for(*text, index);
}
extern "C" uint64_t lang_text_cursor_read_v1(const LangText *text,
                                              uint64_t cursor) noexcept {
  if (!text) panic(10);
  if (cursor >= text->bytes) panic(4);
  const uint8_t lead = text->data[cursor];
  if (lead < 0x80) return (static_cast<uint64_t>(lead) << 32) | 1;
  uint32_t rune;
  auto next = cursor;
  if (!decode(text->data, text->bytes, next, rune)) panic(4);
  return (static_cast<uint64_t>(rune) << 32) | (next - cursor);
}
extern "C" uint64_t lang_text_cursor_read_back_v1(const LangText *text,
                                                   uint64_t end) noexcept {
  if (!text) panic(10);
  if (!end || !cursor_boundary(*text, end)) panic(4);
  auto start = end - 1;
  uint8_t lead = text->data[start];
  if (lead < 0x80) return (static_cast<uint64_t>(lead) << 32) | 1;
  uint32_t rune = 0;
  uint32_t width = 1;
  uint32_t shift = 0;
  // Assemble continuation bytes as we find the lead instead of decoding them
  // again forwards. The prefix and scalar checks still reject invalid UTF-8.
  while ((lead & 0xc0) == 0x80) {
    if (!start || width == 4) panic(4);
    rune |= static_cast<uint32_t>(lead & 0x3f) << shift;
    shift += 6;
    ++width;
    lead = text->data[--start];
  }
  // Valid multibyte prefixes are 110, 1110 and 11110.
  if (width == 1 || (lead >> (7 - width)) != (2u << width) - 2)
    panic(4);
  rune |= static_cast<uint32_t>(lead & (0x7fu >> width)) << shift;
  if (!scalar(rune) || scalar_width(rune) != width) panic(4);
  return (static_cast<uint64_t>(rune) << 32) | width;
}
extern "C" void lang_text_compact_v1(LangText *out, const LangText *text) noexcept {
  if (!out || !text) panic(10);
  auto result = allocate(text->bytes, text->length);
  copy(const_cast<uint8_t *>(result.data), text->data, text->bytes);
  output(out, result, text);
}
extern "C" void lang_text_cursor_slice_v1(LangText *out, const LangText *text,
                                           uint64_t start, uint64_t end) noexcept {
  if (!out || !text) panic(10);
  const auto length = cursor_span_length(*text, start, end);
  output(out, cursor_view(*text, start, end, length), text);
}
extern "C" void lang_text_append_cursor_range_v1(LangVec *destination,
                                                  const LangText *text,
                                                  uint64_t start,
                                                  uint64_t end) noexcept {
  if (!destination || !text) panic(10);
  // Validate the cursor bounds before handing byte offsets to the shared
  // append implementation; on this backend cursor positions are byte offsets
  // at scalar boundaries.
  cursor_span_length(*text, start, end);
  lang_text_append_utf8_range_v1(destination, text, start, end);
}
extern "C" void lang_text_cursor_compact_v1(LangText *out, const LangText *text,
                                             uint64_t start, uint64_t end) noexcept {
  if (!out || !text) panic(10);
  const auto length = cursor_span_length(*text, start, end);
  if (start == end) return output(out, {}, text);
  // Static storage has no heap allocation that a slice could keep alive.
  if (!text->owner) return output(out, cursor_view(*text, start, end, length), text);
  auto result = allocate(end - start, length);
  copy(const_cast<uint8_t *>(result.data), text->data + start, result.bytes);
  output(out, result, text);
}
extern "C" uint64_t lang_text_count_rune_v1(const LangText *text,
                                              uint32_t rune) noexcept {
  if (!text || !scalar(rune)) panic(10);
  if (rune < 0x80) {
    uint64_t matches = 0;
    // An ASCII byte can only represent a complete scalar in valid UTF-8.
    for (uint64_t offset = 0; offset < text->bytes; ++offset)
      matches += text->data[offset] == static_cast<uint8_t>(rune);
    return matches;
  }
  const auto width = scalar_width(rune);
  if (width > text->bytes) return 0;
  uint8_t encoded[4];
  write_scalar(encoded, rune, width);
  switch (width) {
  case 2: return scan_rune_bytes<2, false>(text->data, 0, text->bytes, encoded);
  case 3: return scan_rune_bytes<3, false>(text->data, 0, text->bytes, encoded);
  default: return scan_rune_bytes<4, false>(text->data, 0, text->bytes, encoded);
  }
}
extern "C" uint64_t lang_text_find_byte_v1(const LangVec *bytes,
                                            uint64_t start, uint8_t needle) noexcept {
  if (!bytes || bytes->stride != 1 || bytes->length != bytes->initialized ||
      (bytes->length != 0 && !bytes->data)) panic(10);
  if (start > bytes->length) panic(9);
  return find_byte(static_cast<const uint8_t *>(bytes->data), start,
                   bytes->length, needle);
}
extern "C" uint64_t lang_text_find_byte_in_string_v1(
    const uint8_t *data, uint64_t bytes, uint64_t start, uint8_t needle) noexcept {
  if (start >= bytes) return bytes;
  return find_byte(data, start, bytes, needle);
}
extern "C" uint64_t lang_text_find_byte_before_v1(
    const uint8_t *data, uint64_t bytes, uint64_t end, uint8_t needle) noexcept {
  if (end > bytes) return bytes;
  const MatchLane repeated = MatchLane{} + needle;
  constexpr auto lane = sizeof(MatchLane);
  auto last = [](uint64_t mask) {
    // first_match counts from the start of a lane in memory order.
    return 7U - first_match(__builtin_bswap64(mask));
  };
  auto position_in_lane = [&](MatchLane matches) -> uint64_t {
    const auto mask = byte_mask(matches);
    if (mask.second) return 8 + last(mask.second);
    if (mask.first) return last(mask.first);
    return lane;
  };
  if (end >= lane) {
    end -= lane;
    const auto position = position_in_lane(matching_byte(data + end, repeated));
    if (position != lane) return end + position;
  }
  constexpr auto group_size = 4 * lane;
  while (end >= group_size) {
    end -= group_size;
    const auto a = matching_byte(data + end, repeated);
    const auto b = matching_byte(data + end + lane, repeated);
    const auto c = matching_byte(data + end + 2 * lane, repeated);
    const auto d = matching_byte(data + end + 3 * lane, repeated);
    const auto mask = byte_mask((a | b) | (c | d));
    if (mask.first || mask.second) {
      const MatchLane lanes[] = {a, b, c, d};
      for (uint64_t i = 4; i != 0; --i) {
        const auto position = position_in_lane(lanes[i - 1]);
        if (position != lane) return end + (i - 1) * lane + position;
      }
    }
  }
  while (end >= lane) {
    end -= lane;
    const auto position = position_in_lane(matching_byte(data + end, repeated));
    if (position != lane) return end + position;
  }
  while (end != 0) {
    if (data[--end] == needle) return end;
  }
  return bytes;
}
namespace {
template <bool TwoMarkers>
uint64_t find_ascii_markers(const uint8_t *data, uint64_t first, uint64_t end,
                            uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept {
  const MatchLane lane_a = MatchLane{} + a;
  const MatchLane lane_b = MatchLane{} + b;
  const MatchLane lane_c = MatchLane{} + c;
  const MatchLane lane_d = MatchLane{} + d;
  auto match = [&](uint64_t begin) {
    MatchLane lane;
    __builtin_memcpy(&lane, data + begin, sizeof(lane));
    MatchLane matches = (lane == lane_a) | (lane == lane_b);
    if constexpr (!TwoMarkers) matches |= (lane == lane_c) | (lane == lane_d);
    return matches;
  };
  constexpr auto lane_size = sizeof(MatchLane);
  // Check the first lane before grouping. On a miss, reduce one memory
  // block at a time. Search its masks in address order only on a hit.
  if (end - first >= lane_size) {
    const auto mask = byte_mask(match(first));
    if (mask.first) return first + first_match(mask.first);
    if (mask.second) return first + 8 + first_match(mask.second);
    first += lane_size;
  }
  constexpr auto group_size = 4 * lane_size;
  while (end - first >= group_size) {
    const auto m0 = match(first);
    const auto m1 = match(first + lane_size);
    const auto m2 = match(first + 2 * lane_size);
    const auto m3 = match(first + 3 * lane_size);
    const auto mask = byte_mask((m0 | m1) | (m2 | m3));
    if (mask.first || mask.second) {
      const MatchLane matches_by_lane[] = {m0, m1, m2, m3};
      for (const auto lane : matches_by_lane) {
        const auto hits = byte_mask(lane);
        if (hits.first) return first + first_match(hits.first);
        if (hits.second) return first + 8 + first_match(hits.second);
        first += lane_size;
      }
    } else {
      first += group_size;
    }
  }
  while (end - first >= lane_size) {
    const auto mask = byte_mask(match(first));
    if (mask.first) return first + first_match(mask.first);
    if (mask.second) return first + 8 + first_match(mask.second);
    first += lane_size;
  }
  while (first < end) {
    const auto byte = data[first];
    bool matched = byte == a || byte == b;
    if constexpr (!TwoMarkers) matched |= byte == c || byte == d;
    if (matched) break;
    ++first;
  }
  return first;
}
}

// Return the first of four ASCII markers in [first, end), or end when
// none matches. Duplicated markers are permitted. A match cannot lie on a
// UTF-8 continuation byte, even when the supplied bounds split a scalar.
extern "C" uint64_t lang_text_find_ascii_markers_v1(
    const uint8_t *data, uint64_t bytes, uint64_t first, uint64_t end,
    uint32_t markers) noexcept {
  if (first > end || end > bytes) panic(9);
  if ((markers & 0x80808080u) || (first < end && !data)) panic(10);

  const auto a = static_cast<uint8_t>(markers);
  const auto b = static_cast<uint8_t>(markers >> 8);
  const auto c = static_cast<uint8_t>(markers >> 16);
  const auto d = static_cast<uint8_t>(markers >> 24);
  if ((markers >> 16) == (markers & 0xffff))
    return find_ascii_markers<true>(data, first, end, a, b, c, d);
  return find_ascii_markers<false>(data, first, end, a, b, c, d);
}
extern "C" uint64_t lang_text_find_rune_v1(const LangText *text,
                                             uint64_t start, uint32_t rune) noexcept {
  if (!text || !scalar(rune)) panic(10);
  if (start > text->length) panic(9);
  if (start == text->length) return start;
  const auto begin = start ? offset_for(*text, start) : 0;
  auto offset = begin;
  uint32_t first;
  if (!decode(text->data, text->bytes, offset, first)) panic(10);
  if (first == rune) return start;

  const auto width = scalar_width(rune);
  if (width > text->bytes - offset) return text->length;
  uint8_t encoded[4];
  write_scalar(encoded, rune, width);
  const auto end = text->bytes - (width - 1);
  uint64_t found;
  switch (width) {
  case 1: found = find_byte(text->data, offset, end, encoded[0]); break;
  case 2: found = scan_rune_bytes<2, true>(text->data, offset, text->bytes, encoded); break;
  case 3: found = scan_rune_bytes<3, true>(text->data, offset, text->bytes, encoded); break;
  default: found = scan_rune_bytes<4, true>(text->data, offset, text->bytes, encoded); break;
  }
  if (found < end) return start + cursor_span_length(*text, begin, found);
  return text->length;
}
extern "C" bool lang_text_classify_ascii_v1(const LangText *text,
                                              uint32_t markers,
                                              uint64_t *out) noexcept {
  if (!text || !out || (markers & 0x80808080u)) panic(10);
  const auto primary = static_cast<uint8_t>(markers);
  const auto first = static_cast<uint8_t>(markers >> 8);
  const auto second = static_cast<uint8_t>(markers >> 16);
  const auto third = static_cast<uint8_t>(markers >> 24);
  const auto size = text->bytes;
  uint64_t offset = 0;
  bool secondary_found = false;
  using Bytes = uint8_t __attribute__((vector_size(16)));
  auto any = [](Bytes matches) {
    uint64_t lanes[2];
    __builtin_memcpy(lanes, &matches, sizeof(lanes));
    return (lanes[0] | lanes[1]) != 0;
  };
  const Bytes wanted = Bytes{} + primary;
  const Bytes a = Bytes{} + first;
  const Bytes b = Bytes{} + second;
  const Bytes c = Bytes{} + third;
  for (; size - offset >= sizeof(Bytes); offset += sizeof(Bytes)) {
    Bytes lane;
    __builtin_memcpy(&lane, text->data + offset, sizeof(lane));
    if (any(lane == wanted)) {
      for (uint64_t i = 0; i < sizeof(lane); ++i) {
        if (text->data[offset + i] == primary) {
          *out = offset + i;
          return true;
        }
      }
    }
    if (!secondary_found) {
      secondary_found = any((lane == a) | (lane == b) | (lane == c));
    }
  }
  for (; offset < size; ++offset) {
    const auto byte = text->data[offset];
    if (byte == primary) {
      *out = offset;
      return true;
    }
    secondary_found |= byte == first || byte == second || byte == third;
  }
  if (secondary_found) *out = size;
  return secondary_found;
}

namespace {
using Bytes = uint8_t __attribute__((vector_size(16)));

bool any(Bytes matches) noexcept {
  uint64_t lanes[2];
  __builtin_memcpy(lanes, &matches, sizeof(lanes));
  return (lanes[0] | lanes[1]) != 0;
}

[[gnu::noinline]] bool append_unmarked_slow(
    LangVec *destination, const LangText *text, uint32_t markers,
    uint64_t *first) noexcept {
  if (lang_text_classify_ascii_v1(text, markers, first)) return true;
  lang_text_append_utf8_range_v1(destination, text, 0, text->bytes);
  return false;
}
}

extern "C" bool lang_text_append_unmarked_ascii_v1(
    LangVec *destination, const LangText *text, uint32_t markers,
    uint64_t *first) noexcept {
  if (!text || !first || (markers & 0x80808080u))
    panic(10);
  const auto size = text->bytes;
  if (!destination || destination->stride != 1 || destination->copy ||
      destination->drop || !size || !text->data ||
      __atomic_load_n(&destination->iterations, __ATOMIC_ACQUIRE)) {
    return append_unmarked_slow(destination, text, markers, first);
  }
  const auto previous = destination->length;
  if (destination->initialized != previous ||
      previous > destination->capacity ||
      size > destination->capacity - previous || !destination->data) {
    return append_unmarked_slow(destination, text, markers, first);
  }

  // Text storage is immutable and does not alias the Vec payload. No length
  // changes and no callbacks occur before the entire input is classified.
  const auto *read = text->data;
  auto *write = static_cast<uint8_t *>(destination->data) + previous;
  uint64_t offset = 0;
  if (size >= sizeof(Bytes)) {
    const Bytes a = Bytes{} + static_cast<uint8_t>(markers);
    const Bytes b = Bytes{} + static_cast<uint8_t>(markers >> 8);
    const Bytes c = Bytes{} + static_cast<uint8_t>(markers >> 16);
    const Bytes d = Bytes{} + static_cast<uint8_t>(markers >> 24);
    for (; size - offset >= sizeof(Bytes); offset += sizeof(Bytes)) {
      Bytes lane;
      __builtin_memcpy(&lane, read + offset, sizeof(lane));
      if (any((lane == a) | (lane == b) | (lane == c) | (lane == d))) {
        return lang_text_classify_ascii_v1(text, markers, first);
      }
      __builtin_memcpy(write + offset, &lane, sizeof(lane));
    }
  }
  for (; offset < size; ++offset) {
    const auto byte = read[offset];
    const auto difference = markers ^ (uint32_t{byte} * 0x01010101u);
    if ((difference - 0x01010101u) & ~difference & 0x80808080u) {
      return lang_text_classify_ascii_v1(text, markers, first);
    }
    write[offset] = byte;
  }
  const auto length = previous + size;
  destination->initialized = length;
  destination->length = length;
  return false;
}

extern "C" void lang_text_join_ranges_v1(
    LangText *out, const LangText *source, const LangVec *ranges,
    const LangText *separator) noexcept {
  if (!out || !source || !ranges || !separator || ranges->stride != sizeof(uint64_t)
      || ranges->length != ranges->initialized || (ranges->length & 1)
      || ranges->copy || ranges->drop || (ranges->length && !ranges->data))
    panic(10);
  if (!ranges->length) {
    output(out, {}, source, separator);
    return;
  }

  constexpr auto kMax = ~uint64_t{0};
  const auto *ends = static_cast<const uint64_t *>(ranges->data);
  const uint64_t gaps = ranges->length / 2 - 1;
  if (gaps && separator->bytes > kMax / gaps) panic(6);
  const auto separator_bytes = gaps * separator->bytes;
  uint64_t bytes = separator_bytes;
  uint64_t points = gaps * separator->length;
  uint64_t run_start = ends[0], run_end = run_start;
  if (!cursor_boundary(*source, run_start)) panic(9);
  auto run_points = [&]() {
    return cursor_span_length(*source, run_start, run_end);
  };
  bool ordered = true;
  auto validate_ranges = [&]<bool TryComplement>() {
    // Still validate every cut. A separator may only be inserted between
    // complete UTF-8 scalars.
    for (uint64_t i = 0; i < ranges->length; i += 2) {
      const auto start = ends[i], end = ends[i + 1];
      if (start > end || !cursor_boundary(*source, end)) panic(9);
      if (start != run_end) {
        if (!cursor_boundary(*source, start)) panic(9);
        if constexpr (TryComplement) {
          if (start < run_end) ordered = false;
        } else {
          points += run_points();
        }
        run_start = start;
      }
      run_end = end;
      const auto width = end - start;
      if (width > kMax - bytes) panic(6);
      bytes += width;
    }
    if constexpr (!TryComplement) points += run_points();
  };

  const auto last = ends[ranges->length - 1];
  const auto extent = last >= run_start && last <= source->bytes ? last - run_start : 0;
  // Ordered ranges cannot retain more than their combined extent. Only
  // consider a second pass if its endpoint table could cost fewer bytes
  // to read than the largest possible saving in scalar counting.
  const bool try_complement = source->bytes != source->length &&
      extent > source->bytes / 2 &&
      ranges->length < (extent - (source->bytes - extent)) / sizeof(*ends);
  if (!try_complement) {
    validate_ranges.operator()<false>();
  } else {
    validate_ranges.operator()<true>();
    const auto kept_bytes = bytes - separator_bytes;
    if (ordered && kept_bytes == source->bytes) {
      points += source->length;
    } else if (ordered && source->bytes - kept_bytes < kept_bytes) {
      // Count the smaller complement and subtract it from the cached total.
      uint64_t retained = source->length;
      uint64_t offset = 0;
      for (uint64_t i = 0; i < ranges->length; i += 2) {
        const auto start = ends[i];
        if (start != offset) retained -= cursor_span_length(*source, offset, start);
        offset = ends[i + 1];
      }
      if (offset < source->bytes)
        retained -= cursor_span_length(*source, offset, source->bytes);
      points += retained;
    } else {
      // Overlap, reordering, or unexpectedly little retained text: count
      // the kept runs with their original multiplicity.
      uint64_t start = ends[0], end = start;
      for (uint64_t i = 0; i < ranges->length; i += 2) {
        if (ends[i] != end) {
          points += cursor_span_length(*source, start, end);
          start = ends[i];
        }
        end = ends[i + 1];
      }
      points += cursor_span_length(*source, start, end);
    }
  }
  auto result = allocate(bytes, points);
  if (bytes) {
    auto *dest = const_cast<uint8_t *>(result.data);
    // The checked total already includes every range and separator. If
    // the final contiguous run covers the total, the other runs and
    // separator gaps add no bytes.
    if (run_end - run_start == bytes) {
      copy(dest, source->data + run_start, bytes);
      output(out, result, source, separator);
      return;
    }
    for (uint64_t i = 0; i < ranges->length; i += 2) {
      if (i && separator->bytes) {
        copy(dest, separator->data, separator->bytes);
        dest += separator->bytes;
      }
      const auto start = ends[i], width = ends[i + 1] - start;
      if (width) {
        copy(dest, source->data + start, width);
        dest += width;
      }
    }
  }
  output(out, result, source, separator);
}
extern "C" void lang_unicode_text_take_v1(LangText *out, const LangText *text,
                                           LangVec *cursor, uint64_t count) noexcept {
  if (!out || !text || !cursor) panic(10);
  if (cursor->stride != sizeof(uint64_t) || cursor->length != 1 ||
      cursor->initialized != 1 || !cursor->data) panic(10);
  auto *state = static_cast<uint64_t *>(cursor->data);
  const uint64_t start = *state;
  uint64_t end = start;
  if (text->bytes == text->length) {
    // ASCII: code-point and byte offsets coincide.
    if (start > text->length || count > text->length - start) panic(9);
    end = start + count;
  } else {
    if (!cursor_boundary(*text, start)) panic(9);
    for (uint64_t i = 0; i < count; ++i) {
      if (end >= text->bytes) panic(9);
      uint32_t rune;
      if (!decode(text->data, text->bytes, end, rune)) panic(10);
    }
  }
  *state = end;
  output(out, cursor_view(*text, start, end, count), text);
}
extern "C" int64_t lang_text_from_utf8_v1(LangText *out,
                                            const uint8_t *data,
                                            uint64_t bytes) noexcept {
  if (!out) panic(10);
  *out = {};
  if (bytes && !data) return kInvalid;
  auto result = allocate(bytes, 0);
  auto *destination = const_cast<uint8_t *>(result.data);
  bool ascii = true;
  uint64_t offset = 0;
  for (; bytes - offset >= sizeof(uint64_t); offset += sizeof(uint64_t)) {
    uint64_t word;
    __builtin_memcpy(&word, data + offset, sizeof word);
    __builtin_memcpy(destination + offset, &word, sizeof word);
    ascii &= (word & kHighBits) == 0;
  }
  for (; offset < bytes; ++offset) {
    const uint8_t byte = data[offset];
    destination[offset] = byte;
    ascii &= byte < 0x80;
  }
  if (ascii) {
    result.length = bytes;
  } else if (!count(result.data, result.bytes, result.length)) {
    if (result.owner) lang_handle_release_v1(result.owner);
    return kInvalid;
  }
  *out = result;
  return 0;
}
extern "C" int64_t lang_text_from_bytes_v1(LangText *out,
                                             const LangVec *bytes) noexcept {
  if (!out) panic(10);
  *out = {};
  if (!bytes || bytes->stride != 1 || bytes->initialized != bytes->length ||
      bytes->copy || bytes->drop || (bytes->length && !bytes->data)) return kInvalid;
  return lang_text_from_utf8_v1(out, static_cast<const uint8_t *>(bytes->data), bytes->length);
}
extern "C" int64_t lang_text_take_bytes_v1(LangText *out,
                                             LangVec *bytes) noexcept {
  if (!out) panic(10);
  *out = {};
  if (!bytes || bytes->stride != 1 || bytes->initialized != bytes->length ||
      bytes->capacity < bytes->length || bytes->copy || bytes->drop ||
      (bytes->length && !bytes->data)) panic(10);

  // An empty builder has no payload to transfer. Consume the offered reference
  // and return the canonical empty ownerless String.
  if (!bytes->length) {
    lang_vec_release_v1(bytes);
    return 0;
  }

  const auto *data = static_cast<const uint8_t *>(bytes->data);
  const uint64_t byte_count = bytes->length;
  uint64_t scalar_count = 0;
  if (!count_utf8(data, byte_count, scalar_count)) {
    // Match the consume ABI: an invalid conversion still releases exactly one
    // offered reference. The source layer turns the error into its existing
    // Panic instead of publishing corrupt text.
    lang_vec_release_v1(bytes);
    return kInvalid;
  }

  const uint64_t refs = __atomic_load_n(&bytes->refs, __ATOMIC_ACQUIRE);
  const uint64_t iterations =
      __atomic_load_n(&bytes->iterations, __ATOMIC_ACQUIRE);
  const LangWeakControl *weak =
      __atomic_load_n(&bytes->weak_control, __ATOMIC_ACQUIRE);
  if (refs == 1 && iterations == 0 && weak == nullptr &&
      lang_vec_observe_v1 == nullptr) {
    void *payload = bytes->data;
    const bool inline_payload =
        payload == reinterpret_cast<uint8_t *>(bytes) + kVecHeaderBytes;
    LangHandle handle{1, LangHandleKind::text,
                      inline_payload ? destroy_inline_transfer_owner
                                     : destroy_external_transfer_owner,
                      nullptr};
    // The original owning reference becomes the text owner in place: no
    // retain and no release are issued for it. Save every field first, then
    // start the replacement owner's lifetime at the old descriptor base.
    auto *owner = ::new (static_cast<void *>(bytes))
        LangTextTransferOwner{handle, inline_payload ? nullptr : payload};
    // The verified move suppresses every later Vec cleanup, so the unused Vec
    // tail needs no defensive rewrite. The inline payload starts at offset 80
    // and is untouched by the 40-byte owner.
    *out = {static_cast<const uint8_t *>(payload), byte_count, scalar_count,
            &owner->handle};
    return 0;
  }

  // Aliases, Weak, an active pin, or a test observer keep value semantics: copy
  // first, then consume exactly the one offered reference. A pinned final
  // release follows ordinary Vec cleanup and Panics; a fresh CSV builder never
  // has an active pin.
  // Counted above, before allocation. As with other Vec operations, the
  // caller must synchronize against writes to shared byte storage.
  auto result = allocate(byte_count, scalar_count);
  copy(const_cast<uint8_t *>(result.data), data, byte_count);
  *out = result;
  lang_vec_release_v1(bytes);
  return 0;
}
extern "C" int64_t lang_csv_text_from_range_v1(LangText *out,
                                                  const LangVec *bytes,
                                                  uint64_t start,
                                                  uint64_t end) noexcept {
  if (!out) panic(10);
  *out = {};
  if (!bytes || bytes->stride != 1 || bytes->initialized != bytes->length ||
      bytes->copy || bytes->drop || (bytes->length && !bytes->data)) return kInvalid;
  if (start > end || end > bytes->length || end > bytes->initialized) panic(9);
  const auto *data = static_cast<const uint8_t *>(bytes->data);
  return lang_text_from_utf8_v1(out, data ? data + start : nullptr, end - start);
}
extern "C" int64_t lang_text_from_rune_v1(LangText *out,
                                            uint32_t rune) noexcept {
  if (!out) panic(10);
  *out = {};
  if (!scalar(rune)) return kInvalid;
  const auto width = scalar_width(rune);
  auto result = allocate(width, 1);
  write_scalar(const_cast<uint8_t *>(result.data), rune, width);
  *out = result;
  return 0;
}
extern "C" LangVec *lang_text_bytes_v1(const LangText *text) noexcept {
  if (!text) panic(10);
  auto *bytes = lang_vec_new_v1(text->bytes, 1, nullptr, nullptr);
  copy(static_cast<uint8_t *>(bytes->data), text->data, text->bytes);
  bytes->initialized = text->bytes;
  return bytes;
}
