#include "../../runtime/native/text.hpp"
#include "../../runtime/native/thread.hpp"
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
void need(bool condition, const char *message) {
  if (!condition) throw std::runtime_error(message);
}
void drop(LangText &text) {
  if (text.owner) lang_handle_release_v1(text.owner);
  text = {};
}
LangVec *bytes(const std::vector<uint8_t> &data) {
  auto *result = lang_vec_new_v1(data.size(), 1, nullptr, nullptr);
  for (auto byte : data) lang_vec_init_v1(result, &byte);
  return result;
}
LangText text(const std::vector<uint8_t> &data) {
  auto *input = bytes(data);
  LangText result;
  const auto status = lang_text_from_bytes_v1(&result, input);
  lang_vec_release_v1(input);
  need(status == 0, "valid UTF-8 rejected");
  return result;
}
void equal_bytes(const LangText &value, const std::vector<uint8_t> &expected) {
  need(value.bytes == expected.size(), "UTF-8 byte count differs");
  auto *actual = lang_text_bytes_v1(&value);
  need(actual->length == expected.size() && actual->initialized == actual->length,
       "byte conversion length differs");
  for (uint64_t i = 0; i < actual->length; ++i)
    need(*static_cast<uint8_t *>(lang_vec_at_v1(actual, i)) == expected[i],
         "UTF-8 bytes differ");
  lang_vec_release_v1(actual);
}
uint64_t frees;
void (*real_destroy)(LangHandle *) noexcept;
void observed_destroy(LangHandle *owner) noexcept {
  __atomic_fetch_add(&frees, 1, __ATOMIC_RELAXED);
  real_destroy(owner);
}
void watch(LangHandle *owner) {
  frees = 0;
  real_destroy = owner->destroy;
  owner->destroy = observed_destroy;
}
void panic(const char *cause, const auto &operation) {
  int pipe_fds[2]; need(pipe(pipe_fds) == 0, "pipe failed");
  const auto child = fork(); need(child >= 0, "fork failed");
  if (!child) {
    close(pipe_fds[0]); dup2(pipe_fds[1], 2); close(pipe_fds[1]);
    operation(); _exit(77);
  }
  close(pipe_fds[1]);
  std::string record; char buffer[256];
  for (ssize_t size; (size = read(pipe_fds[0], buffer, sizeof(buffer))) > 0;)
    record.append(buffer, size);
  close(pipe_fds[0]);
  int status; need(waitpid(child, &status, 0) == child, "waitpid failed");
  need(WIFEXITED(status) && WEXITSTATUS(status) == 101, "missing Panic exit");
  need(record.find(std::string("LANG_NATIVE_PANIC:v1:") + cause + ":") !=
           std::string::npos, "missing Panic record");
}
constexpr uint8_t mixed[] = {'A', 0xe4, 0xb8, 0xad, 0xf0, 0x9f, 0x98, 0x80,
                             'e', 0xcc, 0x81, 0, 'Z'};
constexpr uint32_t runes[] = {'A', 0x4e2d, 0x1f600, 'e', 0x301, 0, 'Z'};
void search_guard_page() {
  constexpr uint64_t kMaxSearchBytes = 144;
  constexpr struct RuneCase {
    uint64_t width;
    uint8_t encoded[4];
    uint32_t rune, absent;
  } cases[] = {{2, {0xc3, 0xa9}, 0xe9, 0xea},
               {3, {0xe4, 0xb8, 0xad}, 0x4e2d, 0x4e2e},
               {4, {0xf0, 0x9f, 0x98, 0x80}, 0x1f600, 0x1f601}};
  const long page = sysconf(_SC_PAGESIZE);
  need(page >= static_cast<long>(kMaxSearchBytes), "invalid page size");
  auto *pages = static_cast<uint8_t *>(mmap(nullptr, page * 2,
      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  need(pages != MAP_FAILED, "could not map search guard");
  need(mprotect(pages + page, page, PROT_NONE) == 0, "could not guard search");
  for (uint64_t size = 1; size <= kMaxSearchBytes; ++size) {
    auto *data = pages + page - size;
    for (uint64_t i = 0; i < size; ++i) data[i] = 'a';
    data[size - 1] = 'z';
    LangText ascii{data, size, size, nullptr};
    need(lang_text_find_rune_v1(&ascii, 0, 'z') == size - 1 &&
             lang_text_find_rune_v1(&ascii, 0, 'q') == size &&
             lang_text_find_rune_v1(&ascii, size, 'z') == size,
         "guard-page ASCII search differs");
    need(lang_text_find_byte_in_string_v1(data, size, 0, 'z') == size - 1 &&
             lang_text_find_byte_in_string_v1(data, size, 0, 'q') == size &&
             lang_text_find_byte_in_string_v1(data, size, size, 'z') == size &&
             lang_text_find_byte_in_string_v1(data, size, ~uint64_t{0}, 'z') == size,
         "guard-page string byte search differs");
    // The first match must win even when a later marker occupies the low
    // byte of the packed argument. Leave the end byte outside the range too.
    constexpr uint32_t markers = 0x000a0d7a;
    need(lang_text_find_ascii_markers_v1(data, size, 0, size, markers) == size - 1 &&
             lang_text_find_ascii_markers_v1(data, size, 0, size - 1, markers) == size - 1 &&
             lang_text_find_ascii_markers_v1(data, size, size, size, markers) == size,
         "guard-page marker range differs");
    if (size > 1) {
      data[0] = '\r';
      need(lang_text_find_ascii_markers_v1(data, size, 0, size, markers) == 0 &&
               lang_text_find_ascii_markers_v1(data, size, 1, size, markers) == size - 1,
           "guard-page marker order differs");
      data[0] = 'a';
    }
    uint8_t copy[kMaxSearchBytes];
    for (uint64_t i = 0; i < size; ++i) copy[i] = data[i];
    LangText other{copy, size, size, nullptr};
    need(lang_text_bytes_equal_v1(data, copy, size) &&
             lang_text_bytes_equal_v1(copy, data, size),
         "guard-page equal byte ranges differ");
    LangText prefix{data, size - 1, size - 1, nullptr};
    need(lang_text_compare_v1(&ascii, &other) == 0 &&
             lang_text_compare_v1(&prefix, &ascii) == -1 &&
             lang_text_compare_v1(&ascii, &prefix) == 1,
         "guard-page equal or shared-prefix comparison differs");
    for (uint64_t i = 0; i < size; ++i) {
      copy[i] = data[i] - 1;
      need(!lang_text_bytes_equal_v1(data, copy, size) &&
               !lang_text_bytes_equal_v1(copy, data, size),
           "guard-page differing byte ranges compare equal");
      need(lang_text_compare_v1(&ascii, &other) == 1 &&
               lang_text_compare_v1(&other, &ascii) == -1,
           "guard-page differing byte comparison differs");
      copy[i] = data[i];
    }
    // The first match spans a lane boundary, the second ends at the guard.
    constexpr uint64_t first = 15;
    for (const auto &example : cases) {
      if (size < first + 2 * example.width) continue;
      for (uint64_t i = 0; i < size; ++i) data[i] = 'a';
      const uint64_t last = size - example.width;
      for (uint64_t i = 0; i < example.width; ++i) {
        data[first + i] = example.encoded[i];
        data[last + i] = example.encoded[i];
      }
      LangText utf8{data, size, size - 2 * (example.width - 1), nullptr};
      need(lang_text_find_rune_v1(&utf8, 0, example.rune) == first &&
               lang_text_find_rune_v1(&utf8, first + 1, example.rune) ==
                   utf8.length - 1 &&
               lang_text_find_rune_v1(&utf8, 0, example.absent) == utf8.length &&
               lang_text_count_rune_v1(&utf8, example.rune) == 2 &&
               lang_text_count_rune_v1(&utf8, example.absent) == 0,
           "guard-page UTF-8 count or search differs");
      need(lang_text_find_byte_in_string_v1(data, size, last + 1, example.encoded[1]) == last + 1,
           "string byte search missed a UTF-8 continuation byte");
      for (uint64_t index = 0; index <= utf8.length; ++index) {
        const auto expected = index <= first ? index
            : index == utf8.length ? size : index + example.width - 1;
        need(lang_text_cursor_at_v1(&utf8, index) == expected,
             "guard-page UTF-8 cursor offset differs");
      }
    }
  }
  need(munmap(pages, page * 2) == 0, "could not release search guard");
}
void reverse_byte_guard_page() {
  const long page = sysconf(_SC_PAGESIZE);
  need(page >= 144, "invalid page size");
  auto *pages = static_cast<uint8_t *>(mmap(nullptr, page * 3,
      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  need(pages != MAP_FAILED, "could not map reverse search guard");
  need(mprotect(pages, page, PROT_NONE) == 0 &&
       mprotect(pages + 2 * page, page, PROT_NONE) == 0,
       "could not guard reverse search");
  constexpr uint8_t codes[] = {0, 'a', 0x80, 0xc2};
  for (uint64_t size = 1; size <= 144; ++size) {
    for (auto *data : {pages + page, pages + 2 * page - size}) {
      for (uint64_t i = 0; i < size; ++i)
        data[i] = codes[(i + i / 7) % 4];
      for (uint64_t end = 0; end <= size; ++end) {
        for (const auto needle : codes) {
          uint64_t expected = size;
          for (uint64_t i = end; i != 0; --i) {
            if (data[i - 1] == needle) { expected = i - 1; break; }
          }
          need(lang_text_find_byte_before_v1(data, size, end, needle) == expected,
               "guard-page reverse byte search differs");
        }
        need(lang_text_find_byte_before_v1(data, size, end, 'q') == size,
             "guard-page reverse byte search found an absent byte");
      }
      need(lang_text_find_byte_before_v1(data, size, size + 1, 'a') == size,
           "out-of-range reverse byte search differs");
    }
  }
  need(lang_text_find_byte_before_v1(nullptr, 0, 0, 0) == 0,
       "empty reverse byte search differs");
  need(munmap(pages, page * 3) == 0, "could not release reverse search guard");
}
void append_unmarked_ascii() {
  constexpr uint32_t markers = 0x0d0a2c22;
  constexpr uint64_t unset = ~uint64_t{0};
  auto *out = lang_vec_new_reserved_v1(96, 1, nullptr, nullptr);
  const uint8_t original = '!';
  lang_vec_push_v1(out, &original);
  std::vector<uint8_t> data(35, 'a');
  data[0] = 0xce;
  data[1] = 0xbb;
  auto plain = text(data);
  uint64_t first = unset;
  need(!lang_text_append_unmarked_ascii_v1(out, &plain, markers, &first) &&
           first == unset && out->length == 36 && out->initialized == 36,
       "unmarked text append differs");
  const auto capacity = out->capacity;
  data[20] = ',';
  auto secondary = text(data);
  need(lang_text_append_unmarked_ascii_v1(out, &secondary, markers, &first) &&
           first == secondary.bytes && out->length == 36 && out->capacity == capacity,
       "secondary marker should preserve the destination");
  data[34] = '"';
  auto primary = text(data);
  lang_vec_begin_v1(out);
  need(lang_text_append_unmarked_ascii_v1(out, &primary, markers, &first) &&
           first == 34 && out->length == 36 && out->initialized == 36,
       "later primary marker should win while destination is pinned");
  panic("active-iteration", [&] {
    lang_text_append_unmarked_ascii_v1(out, &plain, markers, &first);
  });
  lang_vec_end_v1(out);
  need(*static_cast<uint8_t *>(lang_vec_at_v1(out, 0)) == original,
       "marked input overwrote the existing prefix");
  for (uint64_t index = 0; index < plain.bytes; ++index)
    need(*static_cast<uint8_t *>(lang_vec_at_v1(out, index + 1)) == plain.data[index],
         "marked input overwrote previously appended bytes");
  auto *grow = lang_vec_new_reserved_v1(0, 1, nullptr, nullptr);
  need(!lang_text_append_unmarked_ascii_v1(grow, &plain, markers, &first) &&
           grow->length == plain.bytes && grow->initialized == plain.bytes,
       "unmarked text must grow a small destination");
  lang_vec_release_v1(grow);
  lang_vec_release_v1(out);
  drop(primary);
  drop(secondary);
  drop(plain);
}

void values() {
  append_unmarked_ascii();
  LangText empty{};
  need(empty.bytes == 0 && empty.length == 0 && !empty.owner, "invalid empty");
  need(lang_text_find_rune_v1(&empty, 0, 'a') == 0, "search empty differs");
  need(lang_text_bytes_equal_v1(nullptr, nullptr, 0), "empty byte ranges differ");
  search_guard_page();
  auto zero = text({}); need(!zero.data && !zero.owner && !zero.length, "empty allocated");
  LangText literal{mixed, sizeof(mixed), 7, nullptr};
  for (uint64_t i = 0; i < 7; ++i)
    need(lang_text_at_v1(&literal, i) == runes[i], "literal scalar index differs");
  auto value = text({mixed, mixed + sizeof(mixed)});
  need(value.length == 7 && value.bytes == 13 && value.owner,
       "code points were confused with bytes");
  need(value.owner->kind == LangHandleKind::text, "text owner kind differs");
  for (uint64_t index = 0; index < value.length; ++index) {
    const auto rune = runes[index];
    need(lang_text_find_rune_v1(&value, 0, rune) == index &&
             lang_text_find_rune_v1(&value, index, rune) == index &&
             lang_text_find_rune_v1(&value, index + 1, rune) == value.length,
         "rune search code-point index differs");
  }
  panic("vec-slice", [&]{lang_text_find_rune_v1(&value, value.length + 1, 'a');});
  panic("runtime-handle-misuse", [&]{lang_text_find_rune_v1(&value, 0, 0xd800);});
  panic("runtime-handle-misuse", [&]{lang_text_find_rune_v1(&value, 0, 0x110000);});
  // Search validates the initial scalar before using raw byte comparisons.
  const LangText missing_bytes{nullptr, 0, 1, nullptr};
  panic("runtime-handle-misuse", [&]{lang_text_find_rune_v1(&missing_bytes, 0, 'a');});
  constexpr uint8_t truncated[] = {0xf0, 0x9f};
  const LangText bad_first{truncated, sizeof(truncated), 1, nullptr};
  panic("runtime-handle-misuse", [&]{lang_text_find_rune_v1(&bad_first, 0, 'a');});
  need(lang_text_compare_v1(&value, &literal) == 0, "literal/dynamic comparison differs");
  equal_bytes(value, {mixed, mixed + sizeof(mixed)});
  for (uint64_t i = 0; i < 7; ++i)
    need(lang_text_at_v1(&value, i) == runes[i], "dynamic scalar index differs");
  uint64_t cursor = value.bytes;
  for (uint64_t i = 7; i > 0; --i) {
    const uint64_t read = lang_text_cursor_read_back_v1(&value, cursor);
    need((read >> 32) == runes[i - 1], "backward cursor scalar differs");
    cursor -= static_cast<uint32_t>(read);
    need(cursor == lang_text_cursor_at_v1(&value, i - 1),
         "backward cursor moved by the wrong byte width");
  }
  cursor = 0;
  for (uint64_t i = 0; i < 7; ++i) {
    const uint64_t read = lang_text_cursor_read_v1(&value, cursor);
    need((read >> 32) == runes[i], "forward cursor scalar differs");
    cursor += static_cast<uint32_t>(read);
    need(cursor == lang_text_cursor_at_v1(&value, i + 1),
         "forward cursor moved by the wrong byte width");
  }
  need(cursor == value.bytes, "forward cursor did not reach the byte end");
  LangText view;
  lang_text_slice_v1(&view, &value, 1, 6);
  need(lang_text_find_rune_v1(&view, 1, 0x0301) == 3 &&
           lang_text_find_rune_v1(&view, 1, 0) == 4,
       "rune search of Unicode slice differs");
  LangText compacted;
  lang_text_compact_v1(&compacted, &view);
  need(compacted.owner && compacted.owner != view.owner &&
           compacted.length == view.length &&
           lang_text_compare_v1(&compacted, &view) == 0,
       "compact reused the old storage or changed the string");
  lang_text_compact_v1(&view, &view);
  need(view.owner && view.owner != value.owner &&
           lang_text_compare_v1(&view, &compacted) == 0,
       "in-place compact reused the old storage or changed the string");
  drop(compacted);
  drop(view);
  LangText literal_field;
  lang_text_cursor_compact_v1(&literal_field, &literal, 1, 8);
  need(!literal_field.owner && literal_field.data == mixed + 1 &&
           literal_field.bytes == 7 && literal_field.length == 2,
       "literal field was copied or changed");
  auto owned_field = text({mixed, mixed + sizeof(mixed)});
  auto *source_owner = owned_field.owner;
  lang_text_cursor_compact_v1(&owned_field, &owned_field, 1, 8);
  need(owned_field.owner && owned_field.owner != source_owner &&
           lang_text_compare_v1(&owned_field, &literal_field) == 0,
       "heap field retained the source allocation or changed content");
  drop(owned_field);
  for (uint64_t start = 0; start <= 7; ++start)
    for (uint64_t end = start; end <= 7; ++end) {
      LangText slice;
      lang_text_slice_v1(&slice, &value, start, end);
      need(slice.length == end - start, "slice scalar count differs");
      for (uint64_t i = start; i < end; ++i)
        need(lang_text_at_v1(&slice, i - start) == runes[i], "slice split UTF-8");
      if (start == end) need(!slice.owner && !slice.data && !slice.bytes, "empty slice retains storage");
      drop(slice);
    }
  LangText all;
  lang_text_slice_v1(&all, &literal, 0, 7);
  need(!all.owner && all.data == literal.data, "literal slice allocated");
  drop(all);
  auto cjk = text({0xe4,0xb8,0xad,0xe6,0x96,0x87,0xed,0x95,0x9c,0xe6,0x97,0xa5});
  need(cjk.length == 4 && lang_text_at_v1(&cjk, 2) == 0xd55c, "CJK count differs");
  drop(cjk);
  auto composed = text({0xc3,0xa9});
  auto decomposed = text({'e',0xcc,0x81});
  need(composed.length == 1 && decomposed.length == 2 &&
           lang_text_compare_v1(&composed, &decomposed) > 0, "text was normalized");
  need(lang_text_compare_v1(&empty, &value) < 0 &&
           lang_text_compare_v1(&value, &empty) > 0 &&
           lang_text_compare_v1(&empty, &empty) == 0, "prefix ordering differs");
  drop(composed); drop(decomposed); drop(value);
  const uint32_t edges[] = {0,0x7f,0x80,0x7ff,0x800,0xd7ff,0xe000,0xfeff,0xffff,0x10000,0x10ffff};
  const std::vector<std::vector<uint8_t>> encodings = {
    {0},{0x7f},{0xc2,0x80},{0xdf,0xbf},{0xe0,0xa0,0x80},
    {0xed,0x9f,0xbf},{0xee,0x80,0x80},{0xef,0xbb,0xbf},{0xef,0xbf,0xbf},
    {0xf0,0x90,0x80,0x80},{0xf4,0x8f,0xbf,0xbf}};
  size_t position = 0;
  for (auto rune : edges) {
    LangText encoded;
    need(lang_text_from_rune_v1(&encoded, rune) == 0 && encoded.length == 1 &&
             lang_text_at_v1(&encoded, 0) == rune, "rune roundtrip differs");
    need(lang_text_cursor_read_back_v1(&encoded, encoded.bytes) ==
             ((static_cast<uint64_t>(rune) << 32) | encoded.bytes),
         "backward cursor differs at a UTF-8 width boundary");
    need(lang_text_cursor_read_v1(&encoded, 0) ==
             ((static_cast<uint64_t>(rune) << 32) | encoded.bytes),
         "forward cursor differs at a UTF-8 width boundary");
    equal_bytes(encoded, encodings[position++]);
    for (auto other : edges) {
      LangText right;
      need(lang_text_from_rune_v1(&right, other) == 0, "comparison scalar rejected");
      const int expected = rune == other ? 0 : rune < other ? -1 : 1;
      need(lang_text_compare_v1(&encoded, &right) == expected,
           "UTF-8 ordering differs from scalar ordering");
      drop(right);
    }
    auto *data = lang_text_bytes_v1(&encoded);
    LangText decoded;
    need(lang_text_from_bytes_v1(&decoded, data) == 0 && decoded.length == 1 &&
             lang_text_compare_v1(&encoded, &decoded) == 0, "UTF-8 roundtrip differs");
    lang_vec_release_v1(data); drop(encoded); drop(decoded);
  }
}
void invalid() {
  const std::vector<std::vector<uint8_t>> bad = {
    {0x80},{0xbf},{0xc0,0x80},{0xc1,0xbf},{0xc2},{0xc2,0x20},
    {0xe0,0x80,0x80},{0xe0,0x9f,0xbf},{0xed,0xa0,0x80},{0xed,0xbf,0xbf},
    {0xe2,0x82},{0xe2,0x28,0xa1},{0xf0,0x80,0x80,0x80},{0xf0,0x8f,0xbf,0xbf},
    {0xf4,0x90,0x80,0x80},{0xf5,0x80,0x80,0x80},{0xff},{0xfe},
    {0xf0,0x9f,0x98},{0xe2,0x82,0xac,0x80},{0xf8,0x88,0x80,0x80,0x80},
    {'A',0,0xc0,0x80}};
  for (const auto &data : bad) {
    auto *input = bytes(data); LangText result{mixed,13,7,nullptr};
    need(lang_text_from_bytes_v1(&result, input) == -22 && !result.data &&
             !result.owner && !result.bytes && !result.length, "invalid UTF-8 accepted");
    lang_vec_release_v1(input);
  }
  for (uint32_t rune : {0xd800u,0xdfffu,0x110000u,0xffffffffu}) {
    LangText result{mixed,13,7,nullptr};
    need(lang_text_from_rune_v1(&result, rune) == -22 && !result.data &&
             !result.owner && !result.bytes && !result.length, "invalid scalar accepted");
  }
  LangText result;
  need(lang_text_from_bytes_v1(&result, nullptr) == -22, "null Vec accepted");
  auto *input = bytes({'a'});
  input->stride = 2; need(lang_text_from_bytes_v1(&result, input) == -22, "non-byte Vec accepted");
  input->stride = 1; input->initialized = 0;
  need(lang_text_from_bytes_v1(&result, input) == -22, "uninitialized Vec accepted");
  input->initialized = 1; lang_vec_release_v1(input);
}
void range_conversion() {
  auto *input = bytes({'a',0xe4,0xb8,0xad,'b',0,0xf0,0x9f,0x98,0x80});
  LangText result;
  need(lang_csv_text_from_range_v1(&result,input,1,4) == 0,
       "valid CJK range rejected");
  equal_bytes(result,{0xe4,0xb8,0xad});
  drop(result);
  need(lang_csv_text_from_range_v1(&result,input,6,10) == 0,
       "valid supplementary-plane range rejected");
  equal_bytes(result,{0xf0,0x9f,0x98,0x80});
  drop(result);
  need(lang_csv_text_from_range_v1(&result,input,4,6) == 0,
       "valid ASCII/NUL range rejected");
  equal_bytes(result,{'b',0});
  drop(result);
  need(lang_csv_text_from_range_v1(&result,input,0,0) == 0 &&
           !result.owner && !result.data && !result.bytes && !result.length,
       "empty range allocated storage");
  need(lang_csv_text_from_range_v1(&result,input,2,4) == -22 &&
           !result.owner && !result.data && !result.bytes && !result.length,
       "range starting in a continuation byte was accepted");
  auto *bad = bytes({'a',0xff,'b'});
  need(lang_csv_text_from_range_v1(&result,bad,1,2) == -22 &&
           !result.owner && !result.data && !result.bytes && !result.length,
       "invalid UTF-8 range was accepted");
  bad->stride = 2;
  need(lang_csv_text_from_range_v1(&result,bad,0,1) == -22,
       "non-byte range source was accepted");
  bad->stride = 1; bad->initialized = 0;
  need(lang_csv_text_from_range_v1(&result,bad,0,1) == -22,
       "uninitialized range source was accepted");
  lang_vec_release_v1(bad);
  need(lang_csv_text_from_range_v1(&result,input,4,4) == 0,
       "interior empty range rejected");
  drop(result);
  panic("vec-slice", [&]{LangText out;lang_csv_text_from_range_v1(&out,input,4,3);});
  panic("vec-slice", [&]{LangText out;lang_csv_text_from_range_v1(&out,input,0,11);});
  need(lang_csv_text_from_range_v1(&result,input,0,10) == 0,
       "whole valid range rejected");
  uint8_t replacement = 'z'; lang_vec_set_v1(input, 0, &replacement);
  equal_bytes(result,{'a',0xe4,0xb8,0xad,'b',0,0xf0,0x9f,0x98,0x80});
  drop(result);
  lang_vec_release_v1(input);
}
void ownership() {
  auto *input = bytes({'A',0xe4,0xb8,0xad,'Z'});
  LangText value;
  need(lang_text_from_bytes_v1(&value, input) == 0, "copy from bytes failed");
  uint8_t replacement = 'B'; lang_vec_set_v1(input, 0, &replacement);
  need(lang_text_at_v1(&value, 0) == 'A', "string shares mutable Vec storage");
  auto *exported = lang_text_bytes_v1(&value);
  lang_vec_set_v1(exported, 0, &replacement);
  need(lang_text_at_v1(&value, 0) == 'A', "byte export shares immutable storage");
  lang_vec_release_v1(input); lang_vec_release_v1(exported);
  watch(value.owner);
  LangText slice; lang_text_slice_v1(&slice, &value, 1, 2);
  need(slice.owner == value.owner && value.owner->refs == 2, "slice did not retain owner");
  drop(value);
  need(!frees && lang_text_at_v1(&slice, 0) == 0x4e2d, "slice owner freed early");
  drop(slice); need(frees == 1, "shared storage was not freed once");

  value = text({'a','b'}); watch(value.owner);
  lang_text_concat_v1(&value, &value, &value);
  need(frees == 1 && value.length == 4, "concat replacement leaked old owner");
  equal_bytes(value, {'a','b','a','b'});
  lang_text_slice_v1(&value, &value, 1, 3);
  equal_bytes(value, {'b','a'});
  LangText empty{}, copied;
  auto *owner = value.owner;
  lang_text_concat_v1(&copied, &empty, &value);
  need(copied.owner == owner && owner->refs == 2, "empty concat did not retain");
  lang_text_concat_v1(&value, &empty, &value);
  need(owner->refs == 2, "empty in-place concat changed reference count");
  drop(copied); drop(value);
  lang_text_concat_v1(&empty, &empty, &empty);
  need(!empty.owner && !empty.data && !empty.length, "empty concat allocated");
  value = text({'x'}); watch(value.owner);
  lang_text_slice_v1(&value, &value, 1, 1);
  need(frees == 1 && !value.owner, "empty replacement retained old owner");
}
void failures() {
  LangText value{mixed,13,7,nullptr};
  panic("vec-index", [&]{lang_text_at_v1(&value, 7);});
  panic("vec-index", [&]{lang_text_at_v1(&value, ~uint64_t{0});});
  panic("vec-index", [&]{lang_text_cursor_read_v1(&value, value.bytes);});
  panic("vec-index", [&]{lang_text_cursor_read_v1(&value, value.bytes+1);});
  panic("vec-index", [&]{lang_text_cursor_read_v1(&value, ~uint64_t{0});});
  panic("vec-index", [&]{lang_text_cursor_read_back_v1(&value, 0);});
  panic("vec-index", [&]{lang_text_cursor_read_back_v1(&value, 2);});
  panic("vec-index", [&]{lang_text_cursor_read_back_v1(&value, value.bytes+1);});
  for (const auto &invalid : std::vector<std::vector<uint8_t>>{
           {0xc2}, {0x80}, {'A',0x80}, {0xc0,0x80}, {0xe0,0x9f,0xbf},
           {0xed,0xa0,0x80}, {0xf4,0x90,0x80,0x80}, {0xf8,0x80,0x80,0x80,0x80}}) {
    LangText malformed{invalid.data(), invalid.size(), 1, nullptr};
    panic("vec-index", [&]{lang_text_cursor_read_back_v1(&malformed, malformed.bytes);});
  }
  // Forward reads start at a lead byte.  The 0b11 cases are the false accepts
  // of an AND-of-raw-bytes continuation check; truncated and out-of-range
  // sequences must also stay on the runtime Panic path.
  for (const auto &invalid : std::vector<std::vector<uint8_t>>{
           {0xc2}, {0x80}, {0xc0,0x80}, {0xe2,0x82},
           {0xe0,0x9f,0xbf}, {0xed,0xa0,0x80}, {0xed,0xbf,0xbf},
           {0xe4,0xc0,0xad}, {0xe4,0xb8,0xe0},
           {0xf4,0x90,0x80,0x80}, {0xf5,0x80,0x80,0x80},
           {0xf8,0x80,0x80,0x80,0x80}, {0xf0,0x9f,0x98},
           {0xf0,0x9f,0xc0,0x80}, {0xf0,0x9f,0x98,0xff},
           {0xf0,0x9f,0x00,0x80}}) {
    LangText malformed{invalid.data(), invalid.size(), 1, nullptr};
    panic("vec-index", [&]{lang_text_cursor_read_v1(&malformed, 0);});
  }
  panic("vec-slice", [&]{LangText out;lang_text_slice_v1(&out,&value,3,2);});
  panic("vec-slice", [&]{LangText out;lang_text_slice_v1(&out,&value,0,8);});
  panic("vec-slice", [&]{LangText out;lang_text_cursor_compact_v1(&out,&value,2,8);});
  panic("vec-slice", [&]{LangText out;lang_text_cursor_compact_v1(&out,&value,1,14);});
  panic("allocation-size-overflow", [&]{
    LangText a{mixed,~uint64_t{0},1,nullptr}, out;
    lang_text_concat_v1(&out,&a,&value);
  });
  panic("allocation-size-overflow", [&]{
    LangText a{mixed,1,~uint64_t{0},nullptr}, out;
    lang_text_concat_v1(&out,&a,&value);
  });
  panic("allocation-size-overflow", []{
    LangVec input{};input.length=input.initialized=~uint64_t{0};
    input.stride=1;input.data=const_cast<uint8_t *>(mixed);LangText out;
    lang_text_from_bytes_v1(&out,&input);
  });
  panic("allocation-failed", []{
    rlimit limit{0,0}; if(setrlimit(RLIMIT_AS,&limit)) _exit(78);
    static uint8_t data[8192];LangVec input{};
    input.length=input.initialized=sizeof(data);input.stride=1;input.data=data;
    LangText out;lang_text_from_bytes_v1(&out,&input);
  });
}
void whole_cursor_compact() {
  constexpr uint64_t repeats = 768;
  std::vector<uint8_t> padded{'x'};
  for (uint64_t i = 0; i < repeats; ++i)
    padded.insert(padded.end(), mixed, mixed + sizeof(mixed));
  padded.push_back('y');
  auto whole_source = text(padded);
  LangText whole_view;
  lang_text_slice_v1(&whole_view, &whole_source, 1, whole_source.length - 1);
  need(whole_view.owner == whole_source.owner, "view did not retain its source");
  lang_text_cursor_compact_v1(&whole_view, &whole_view, 0, whole_view.bytes);
  need(whole_view.owner && whole_view.owner != whole_source.owner &&
           whole_view.length == repeats * 7,
       "whole non-ASCII view compact retained the source or changed the count");
  drop(whole_source);
  equal_bytes(whole_view, {padded.begin() + 1, padded.end() - 1});
  drop(whole_view);
}
void find_byte_range() {
  std::vector<uint8_t> data(45, 0x80);
  data[16] = 0;
  data[32] = 0;
  auto *source = bytes(data);
  need(lang_text_find_byte_v1(source, 1, 0) == 16 &&
       lang_text_find_byte_v1(source, 17, 0) == 32 &&
       lang_text_find_byte_v1(source, 33, 0) == data.size(),
       "wrong byte search result across a lane or tail");
  need(lang_text_find_byte_v1(source, data.size(), 0xff) == data.size(),
       "search at the end must return the end");
  panic("vec-slice", [&]{lang_text_find_byte_v1(source, data.size() + 1, 0);});
  auto *partial = lang_vec_new_v1(1, 1, nullptr, nullptr);
  panic("runtime-handle-misuse", [&]{lang_text_find_byte_v1(partial, 0, 0);});
  lang_vec_release_v1(partial);
  lang_vec_release_v1(source);
}
void append_range() {
  auto source = text({mixed, mixed + sizeof(mixed)});
  auto *output = bytes({'X'});
  const auto length = source.bytes;
  lang_vec_begin_v1(output);
  lang_text_append_utf8_range_v1(output, &source, length, length);
  need(output->length == 1, "empty append changed the destination");
  panic("vec-slice", [&]{lang_text_append_utf8_range_v1(output, &source, length, 0);});
  panic("vec-slice", [&]{lang_text_append_utf8_range_v1(output, &source, length + 1, length + 1);});
  panic("active-iteration", [&]{lang_text_append_utf8_range_v1(output, &source, 0, 1);});
  lang_vec_end_v1(output);
  lang_text_append_utf8_range_v1(output, &source, 2, length);
  drop(source);
  need(output->length == length - 1 && output->initialized == output->length,
       "append did not publish the full copied range");
  need(*static_cast<const uint8_t *>(lang_vec_at_v1(output, 0)) == 'X',
       "append changed the original prefix");
  for (uint64_t offset = 2; offset < length; ++offset)
    need(*static_cast<const uint8_t *>(lang_vec_at_v1(output, offset - 1)) == mixed[offset],
         "copied range changed after the text owner was released");
  lang_vec_release_v1(output);
}
void append_doubled_ascii() {
  auto source = text({'a',0xe4,0xb8,0xad,0,'b',0,'c'});
  auto *output = bytes({'X'});
  panic("vec-slice", [&]{lang_text_append_doubled_ascii_v1(output, &source, 8, 0);});
  panic("vec-slice", [&]{lang_text_append_doubled_ascii_v1(output, &source, 3, 0);});
  panic("vec-slice", [&]{lang_text_append_doubled_ascii_v1(output, &source, 1, 0xe4);});
  lang_vec_begin_v1(output);
  panic("active-iteration", [&]{lang_text_append_doubled_ascii_v1(output, &source, 4, 0);});
  lang_vec_end_v1(output);
  panic("allocation-size-overflow", [&]{
    output->initialized = output->length = output->capacity = ~uint64_t{0};
    lang_text_append_doubled_ascii_v1(output, &source, 4, 0);
  });
  lang_text_append_doubled_ascii_v1(output, &source, 4, 0);
  drop(source);
  LangText result;
  need(lang_text_from_bytes_v1(&result, output) == 0,
       "duplicated ASCII must preserve UTF-8");
  equal_bytes(result, {'X','a',0xe4,0xb8,0xad,0,0,'b',0,0,'c'});
  need(output->initialized == output->length && result.length == 9,
       "duplicate append did not publish the complete output");
  drop(result);
  lang_vec_release_v1(output);
}
void append_doubled_ascii_guard_pages() {
  const long page = sysconf(_SC_PAGESIZE);
  need(page >= 4096, "invalid page size");
  auto *pages = static_cast<uint8_t *>(mmap(nullptr, page * 4,
      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  need(pages != MAP_FAILED, "could not map append guards");
  need(mprotect(pages + page, page, PROT_NONE) == 0 &&
       mprotect(pages + page * 3, page, PROT_NONE) == 0,
       "could not protect append guards");

  for (uint64_t length = 1; length <= 65; ++length) {
    auto *data = pages + page - length;
    for (uint32_t marker = 0; marker < 128; ++marker) {
      const uint64_t first = (marker + length / 2) % length;
      for (uint64_t i = 0; i < length; ++i)
        data[i] = (i + marker) % 5 == 0 ? marker : marker ^ 1;
      uint64_t scalars = length;
      // Test a UTF-8 continuation byte whose low seven bits equal the marker.
      // Keep the marker position outside the two-byte scalar.
      if (marker < 64 && length >= 4 && first < length - 2) {
        data[length - 2] = 0xc2;
        data[length - 1] = 0x80 | marker;
        --scalars;
      }
      data[first] = marker;

      std::vector<uint8_t> expected = {'X', 'Y'};
      for (uint64_t i = 0; i < length; ++i) {
        expected.push_back(data[i]);
        if (i >= first && data[i] == marker) expected.push_back(data[i]);
      }
      LangText source{data, length, scalars, nullptr};
      auto *destination = pages + page * 3 - expected.size();
      destination[0] = 'X';
      destination[1] = 'Y';
      LangVec output{};
      output.data = destination;
      output.length = output.initialized = 2;
      output.capacity = expected.size();
      output.stride = 1;
      lang_text_append_doubled_ascii_v1(&output, &source, first, marker);
      need(output.length == expected.size() && output.initialized == output.length,
           "guarded append did not publish the full output");
      for (size_t i = 0; i < expected.size(); ++i)
        need(destination[i] == expected[i], "guarded append produced different bytes");
    }
  }
  need(munmap(pages, page * 4) == 0, "could not unmap append guards");
}
void join_ranges() {
  auto source = text({mixed, mixed + sizeof(mixed)});
  auto separator = text({0xc3, 0xb8});
  uint64_t offsets[] = {1, 4, 11, 13, 4, 8};
  LangVec ranges{};
  ranges.length = ranges.initialized = 6;
  ranges.stride = sizeof(uint64_t);
  ranges.data = offsets;
  panic("vec-slice", [&]{
    LangText out;
    offsets[0] = 2;
    lang_text_join_ranges_v1(&out, &source, &ranges, &separator);
  });
  panic("runtime-handle-misuse", [&]{
    LangText out;
    ranges.length = ranges.initialized = 3;
    lang_text_join_ranges_v1(&out, &source, &ranges, &separator);
  });
  // Try all pairs of valid spans, including complete partitions, gaps,
  // overlaps, reversed order and empty spans.
  const LangText empty_separator{};
  constexpr uint64_t boundaries[] = {0, 1, 4, 8, 9, 11, 12, 13};
  constexpr uint64_t count = sizeof(boundaries) / sizeof(boundaries[0]);
  uint64_t pairs[4];
  LangVec pair_ranges{};
  pair_ranges.length = pair_ranges.initialized = 4;
  pair_ranges.stride = sizeof(uint64_t);
  pair_ranges.data = pairs;
  for (uint64_t a = 0; a < count; ++a) {
    for (uint64_t b = a; b < count; ++b) {
      for (uint64_t c = 0; c < count; ++c) {
        for (uint64_t d = c; d < count; ++d) {
          pairs[0] = boundaries[a];
          pairs[1] = boundaries[b];
          pairs[2] = boundaries[c];
          pairs[3] = boundaries[d];
          std::vector<uint8_t> expected(mixed + pairs[0], mixed + pairs[1]);
          expected.insert(expected.end(), mixed + pairs[2], mixed + pairs[3]);
          LangText out;
          lang_text_join_ranges_v1(&out, &source, &pair_ranges, &empty_separator);
          equal_bytes(out, expected);
          need(out.length == b - a + d - c, "joined code-point count differs");
          drop(out);
          expected.insert(expected.begin() + (pairs[1] - pairs[0]), {0xc3, 0xb8});
          lang_text_join_ranges_v1(&out, &source, &pair_ranges, &separator);
          equal_bytes(out, expected);
          need(out.length == b - a + d - c + 1, "joined code-point count differs");
          drop(out);
        }
      }
    }
  }
  // The intermediate cut in a complete partition must be a scalar boundary.
  panic("vec-slice", [&]{
    LangText out;
    pairs[0] = 0;
    pairs[1] = pairs[2] = 2;
    pairs[3] = source.bytes;
    lang_text_join_ranges_v1(&out, &source, &pair_ranges, &empty_separator);
  });
  lang_text_join_ranges_v1(&source, &source, &ranges, &separator);
  drop(separator);
  need(source.length == 6, "joined code-point count differs");
  equal_bytes(source, {0xe4,0xb8,0xad,0xc3,0xb8,0,'Z',0xc3,0xb8,
                       0xf0,0x9f,0x98,0x80});
  drop(source);
}
void take_bytes() {
  const std::vector<uint8_t> expected{'x', 0xe4, 0xb8, 0xad, 0, 'z'};
  auto *source = bytes(expected);
  const auto *data = source->data;
  LangText owned;
  need(lang_text_take_bytes_v1(&owned, source) == 0 && owned.data == data &&
           owned.length == 4, "unique byte buffer was not transferred");
  equal_bytes(owned, expected);
  drop(owned);

  auto *aliased = bytes(expected);
  lang_vec_retain_v1(aliased);
  LangText copied;
  need(lang_text_take_bytes_v1(&copied, aliased) == 0 &&
           copied.data != aliased->data && aliased->refs == 1,
       "aliased conversion did not copy and consume one reference");
  equal_bytes(copied, expected);
  *static_cast<uint8_t *>(lang_vec_at_v1(aliased, 0)) = 'q';
  equal_bytes(copied, expected);
  drop(copied);
  lang_vec_release_v1(aliased);

  auto *invalid = bytes({0xf0, 0x9f});
  lang_vec_retain_v1(invalid);
  LangText rejected;
  need(lang_text_take_bytes_v1(&rejected, invalid) == -22 && !rejected.owner &&
           !rejected.data && invalid->refs == 1,
       "invalid conversion did not consume one reference");
  lang_vec_release_v1(invalid);
}
void copy_context(void *pointer) {
  lang_handle_retain_v1(static_cast<LangText *>(pointer)->owner);
}
void drop_context(void *pointer) {
  lang_handle_release_v1(static_cast<LangText *>(pointer)->owner);
}
int64_t reader(void *pointer) noexcept {
  auto *text = static_cast<LangText *>(pointer);
  for (uint64_t repeat=0; repeat<1000; ++repeat) {
    for(uint64_t i=0;i<7;++i)
      if(lang_text_at_v1(text,i)!=runes[i]) return 1;
    LangText slice;lang_text_slice_v1(&slice,text,1,6);
    if(slice.length!=5 || lang_text_at_v1(&slice,1)!=0x1f600) return 2;
    lang_handle_release_v1(slice.owner);
  }
  return 0;
}
void concurrency() {
  auto value = text({mixed,mixed+sizeof(mixed)});
  LangHandle *workers[8];
  for(auto &worker:workers) {
    worker=lang_thread_spawn_v1(reader,&value,sizeof(value),copy_context,drop_context);
    need(lang_thread_error_v1(worker)==0,"reader creation failed");
  }
  drop(value);
  for(auto *worker:workers) {
    need(lang_thread_wait_v1(worker)==0 && lang_thread_result_v1(worker)==0,
         "concurrent immutable text read failed");
    lang_handle_release_v1(worker);
  }
}
} // namespace
int main() {
  try { values(); invalid(); range_conversion(); search_guard_page(); reverse_byte_guard_page();
  find_byte_range(); append_range();
  append_doubled_ascii(); append_doubled_ascii_guard_pages();
  join_ranges(); ownership(); failures(); whole_cursor_compact(); take_bytes(); concurrency(); }
  catch(const std::exception &error) {std::cerr<<error.what()<<'\n';return 1;}
  std::cout<<"passed: UTF-8/codepoints, invalid encodings, checked ranges, slices, copies, aliases, ARC, Panic and concurrent readers\n";
}
