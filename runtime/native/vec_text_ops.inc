// Included by runtime/native/panic.cpp: byte-append and text-range Vec helpers.
extern "C" bool lang_vec_try_append_range_v1(LangVec *destination,
                                             const LangVec *source,
                                             uint64_t offset,
                                             uint64_t count) noexcept {
  if (lang_vec_observe_v1 || !destination || !source ||
      destination->stride != 1 || source->stride != 1 ||
      has_owner_ops(destination) || has_owner_ops(source))
    return false;
  if (offset > source->length || offset > source->initialized ||
      count > source->length - offset || count > source->initialized - offset)
    return false;
  if (!count) return true;
  const uint64_t length = destination->length;
  if (length != destination->initialized || length > destination->capacity ||
      count > destination->capacity - length || !destination->data || !source->data ||
      __atomic_load_n(&destination->iterations, __ATOMIC_ACQUIRE))
    return false;
  auto *write = static_cast<uint8_t *>(destination->data) + length;
  const auto *read = static_cast<const uint8_t *>(source->data) + offset;
  if (byte_ranges_overlap(write, count, read, count)) return false;
  copy_bytes(write, read, count);
  destination->initialized = length + count;
  destination->length = length + count;
  return true;
}

extern "C" bool lang_vec_try_append_prefix_v1(LangVec *destination,
                                              const LangVec *source,
                                              uint64_t count) noexcept {
  return lang_vec_try_append_range_v1(destination, source, 0, count);
}

extern "C" void lang_io_vec_append_bytes_v1(LangVec *v,
                                             const LangVec *source,
                                             uint64_t offset,
                                             uint64_t count) noexcept {
  // This is a typed byte operation, not a generic element copy. Reject a
  // descriptor that could require element callbacks before touching storage.
  if (!v || !source || v->stride != 1 || source->stride != 1 ||
      v->copy || v->drop || source->copy || source->drop)
    vec_panic(4);
  if (offset > source->length || count > source->length - offset)
    vec_panic(9);
  if (count && (offset > source->initialized ||
                count > source->initialized - offset))
    vec_panic(4);
  // A zero-byte append is a no-op even while the target is pinned, matching
  // resize's no-change path.
  if (!count) return;
  if (__atomic_load_n(&v->iterations, __ATOMIC_ACQUIRE)) vec_panic(8);
  // Appending after an uninitialized gap cannot publish a contiguous
  // initialized prefix, so reject that descriptor state before any write.
  if (v->initialized != v->length || !source->data) vec_panic(4);
  const uint64_t old_length = v->length;
  if (count > kMaxU64 - old_length) vec_panic(6);
  const uint64_t new_length = old_length + count;
  const bool distinct_source = source != v;
  if (distinct_source) {
    // Pin the source prefix while its bytes are read. A self-append skips the
    // pin because the target's active-iteration check already covers it and
    // growth must remain legal for this descriptor.
    (void)lang_vec_begin_v1(const_cast<LangVec *>(source));
  }
  const bool grow = new_length > v->capacity;
  const void *input =
      static_cast<const unsigned char *>(source->data) + offset;
  StageBuffer alias;
  if (grow && distinct_source &&
      byte_ranges_overlap(v->data, v->capacity, input, count)) {
    // Growth may release the old target payload. Snapshot the entire source
    // range first so a raw alias that starts before the target stays valid.
    if (!alias.reserve(count)) vec_panic(5);
    copy_bytes(alias.data(), input, count);
    input = alias.data();
  }
  if (grow) grow_storage(v, new_length);
  // A self-append must read the relocated prefix after growth, never the old
  // payload pointer captured above.
  if (!distinct_source) input = element(v, offset);
  copy_bytes(element(v, old_length), input, count);
  // Publish the completed byte range before exposing its length.
  v->initialized = new_length;
  v->length = new_length;
  if (distinct_source) lang_vec_end_v1(const_cast<LangVec *>(source));
}
extern "C" void lang_text_append_doubled_ascii_v1(
    LangVec *destination, const LangText *text, uint64_t first,
    uint32_t needle) noexcept {
  if (!destination || destination->stride != 1 || destination->copy ||
      destination->drop || !text)
    vec_panic(4);
  const uint64_t bytes = text->bytes;
  if (first >= bytes || needle >= 128) vec_panic(9);
  if (__atomic_load_n(&destination->iterations, __ATOMIC_ACQUIRE)) vec_panic(8);
  const uint64_t previous = destination->length;
  if (destination->initialized != previous || !text->data) vec_panic(4);
  if (bytes >= kMaxU64 - previous) vec_panic(6);
  const auto *data = text->data;
  if (data[first] != needle) vec_panic(9);

  const auto marker = static_cast<uint8_t>(needle);
  constexpr uint64_t byte_ones = 0x0101010101010101ull;
  constexpr uint64_t low_bits = 0x7f7f7f7f7f7f7f7full;
  constexpr uint64_t high_bits = 0x8080808080808080ull;
  const uint64_t pattern = byte_ones * marker;
  // Each byte of the sum is at most 254, so it cannot carry into its
  // neighbor. The high bit is set exactly for bytes equal to the marker.
  const auto matches = [&](uint64_t word) {
    const uint64_t differing = word ^ pattern;
    return ~(((differing & low_bits) + low_bits) | differing) & high_bits;
  };
  uint64_t extra = 1;
  uint64_t i = first + 1;
  for (; bytes - i >= sizeof(uint64_t); i += sizeof(uint64_t)) {
    uint64_t word;
    __builtin_memcpy(&word, data + i, sizeof(word));
    extra += ((matches(word) >> 7) * byte_ones) >> 56;
  }
  for (; i < bytes; ++i) extra += data[i] == marker;
  if (extra > kMaxU64 - previous - bytes) vec_panic(6);
  const uint64_t length = previous + bytes + extra;
  if (length > destination->capacity) grow_storage(destination, length);
  // The immutable text does not alias the mutable output Vec.
  auto *write = static_cast<uint8_t *>(element(destination, previous));
  copy_bytes(write, data, first);
  write += first;
  i = first;
  for (; bytes - i >= sizeof(uint64_t); i += sizeof(uint64_t)) {
    uint64_t word;
    __builtin_memcpy(&word, data + i, sizeof(word));
    if (!matches(word)) {
      __builtin_memcpy(write, &word, sizeof(word));
      write += sizeof(word);
    } else {
      for (uint64_t offset = 0; offset < sizeof(word); ++offset) {
        const uint8_t byte = data[i + offset];
        *write++ = byte;
        if (byte == marker) *write++ = byte;
      }
    }
  }
  for (; i < bytes; ++i) {
    const uint8_t byte = data[i];
    *write++ = byte;
    if (byte == marker) *write++ = byte;
  }
  destination->initialized = length;
  destination->length = length;
}

extern "C" void lang_text_append_utf8_range_v1(
    LangVec *destination, const LangText *text, uint64_t start,
    uint64_t end) noexcept {
  if (!destination || destination->stride != 1 || destination->copy ||
      destination->drop || !text)
    vec_panic(4);
  if (start > end || end > text->bytes) vec_panic(9);
  const uint64_t count = end - start;
  if (!count) return;
  if (__atomic_load_n(&destination->iterations, __ATOMIC_ACQUIRE)) vec_panic(8);
  const uint64_t previous = destination->length;
  if (destination->initialized != previous || !text->data) vec_panic(4);
  if (count > kMaxU64 - previous) vec_panic(6);
  const uint64_t length = previous + count;
  // Text storage is immutable and never aliases a mutable vector payload.
  if (length > destination->capacity) grow_storage(destination, length);
  copy_bytes(element(destination, previous), text->data + start, count);
  destination->initialized = length;
  destination->length = length;
}
