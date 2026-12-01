#include "text.hpp"
#include <bit>
#include <cstddef>

extern "C" [[noreturn]] void lang_native_panic_v1(uint32_t, uint64_t,
                                                 uint64_t, uint64_t) noexcept;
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
  for (uint64_t i = 0; i < index; ++i) {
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
  uint64_t length = end - start;
  if (text.bytes != text.length) {
    // Count leading bytes in the already validated UTF-8 span.
    for (auto offset = start; offset < end; ++offset)
      length -= (text.data[offset] & 0xc0) == 0x80;
  }
  return length;
}
// Search complete SIMD lanes first. The byte order of the machine does not
// matter: the vector comparison only decides whether the lane contains a
// match, and the scalar loop selects the earliest matching address.
uint64_t find_byte(const uint8_t *data, uint64_t offset, uint64_t end,
                   uint8_t needle) noexcept {
  using Bytes = uint8_t __attribute__((vector_size(16)));
  using Words = uint64_t __attribute__((vector_size(16)));
  const Bytes repeated = Bytes{} + needle;
  while (end - offset >= sizeof(Bytes)) {
    Bytes lane;
    __builtin_memcpy(&lane, data + offset, sizeof(lane));
    const auto matches = lane == repeated;
    Words mask;
    __builtin_memcpy(&mask, &matches, sizeof(mask));
    if (mask[0] | mask[1]) {
      for (uint64_t i = 0; i < sizeof(Bytes); ++i)
        if (data[offset + i] == needle) return offset + i;
    }
    offset += sizeof(Bytes);
  }
  while (offset < end && data[offset] != needle) ++offset;
  return offset;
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
  uint64_t matches = 0;
  if (rune < 0x80) {
    // An ASCII byte can only represent a complete scalar in valid UTF-8.
    for (uint64_t offset = 0; offset < text->bytes; ++offset)
      matches += text->data[offset] == static_cast<uint8_t>(rune);
  } else {
    const auto width = scalar_width(rune);
    if (width > text->bytes) return 0;
    uint8_t encoded[4];
    write_scalar(encoded, rune, width);
    // A valid leading byte cannot match a continuation byte. Equality over
    // this bounded window therefore implies one complete matching scalar.
    const auto last = text->bytes - width;
    for (uint64_t offset = 0; offset <= last; ++offset) {
      if (text->data[offset] != encoded[0]) continue;
      bool equal = true;
      for (uint32_t i = 1; i < width; ++i)
        equal &= text->data[offset + i] == encoded[i];
      matches += equal;
    }
  }
  return matches;
}
extern "C" uint64_t lang_text_find_byte_v1(const LangVec *bytes,
                                            uint64_t start, uint8_t needle) noexcept {
  if (!bytes || bytes->stride != 1 || bytes->length != bytes->initialized ||
      (bytes->length != 0 && !bytes->data)) panic(10);
  if (start > bytes->length) panic(9);
  return find_byte(static_cast<const uint8_t *>(bytes->data), start,
                   bytes->length, needle);
}
extern "C" uint64_t lang_text_find_rune_v1(const LangText *text,
                                             uint64_t start, uint32_t rune) noexcept {
  if (!text || !scalar(rune)) panic(10);
  if (start > text->length) panic(9);
  if (start == text->length) return start;
  const auto begin = offset_for(*text, start);
  auto offset = begin;
  uint32_t first;
  if (!decode(text->data, text->bytes, offset, first)) panic(10);
  if (first == rune) return start;

  const auto width = scalar_width(rune);
  if (width > text->bytes - offset) return text->length;
  uint8_t encoded[4];
  write_scalar(encoded, rune, width);
  const auto end = text->bytes - width + 1;
  while (offset < end) {
    // A scalar's lead byte cannot match a UTF-8 continuation byte.
    const auto candidate = find_byte(text->data, offset, end, encoded[0]);
    if (candidate == end) break;
    uint32_t i = 1;
    while (i < width && text->data[candidate + i] == encoded[i]) ++i;
    if (i == width)
      return start + cursor_span_length(*text, begin, candidate);
    offset = candidate + 1;
  }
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
  uint64_t bytes = gaps * separator->bytes;
  uint64_t points = gaps * separator->length;
  for (uint64_t i = 0; i < ranges->length; i += 2) {
    const auto start = ends[i], end = ends[i + 1];
    const auto length = cursor_span_length(*source, start, end);
    const auto width = end - start;
    if (width > kMax - bytes) panic(6);
    bytes += width;
    points += length;
  }
  auto result = allocate(bytes, points);
  if (bytes) {
    auto *dest = const_cast<uint8_t *>(result.data);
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
