#!/usr/bin/env python3
"""Generate stdlib/unicode/unicode_normalize_tables.wz from repo Unicode 18 data.

The generator compiles a host C probe against the vendored utf8proc 2.12.0
sources to extract the Unicode 18.0.0 tables.

Usage:
    python3 tools/generate_unicode_normalize_wz.py
    python3 tools/generate_unicode_normalize_wz.py --check
"""

import argparse
import hashlib
import json
from pathlib import Path

from generate_unicode_data import data_sha256, expand_properties, load_data

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_OUTPUT = ROOT / "stdlib" / "unicode" / "unicode_normalize_tables.wz"
LICENSE_PATH = ROOT / "runtime" / "native" / "unicode" / "vendor" / "utf8proc" / "LICENSE.md"

HANGUL_SBASE = 0xAC00
HANGUL_SCOUNT = 11172
HANGUL_LBASE = 0x1100
HANGUL_VBASE = 0x1161
HANGUL_TBASE = 0x11A7
HANGUL_LCOUNT = 19
HANGUL_VCOUNT = 21
HANGUL_TCOUNT = 28

# (WZ name, source table, maximum decomposition length, description)
TABLES = (
    ("nfd", "nfd", 4, "NFD"),
    ("nfkd", "nfkd", 18, "NFKD"),
)

# One page stores every scalar in a 16-scalar window.  The page starts with a
# 32-byte header holding two 6-bit offset digits per slot, high digit first,
# all biased by 32.  Offset zero means no decomposition.  A nonzero offset
# points from the page start to a record containing one 6-bit target count
# followed by four 6-bit digits per target.  Records are packed immediately
# after the header; offsets must fit in 12 bits.  Pages are small enough that
# direct string indexing stays cheap, while the generated source has only a few
# hundred string literals.
#
# The single-scalar row index is kept out of every page.  Each occupied page
# gets one separate 64-byte slot metadata block: four 6-bit digits per slot
# holding an 18-bit byte offset into the shared UTF-8 decomposition pool and a
# 6-bit byte length; zero length means no row.  A sparse generated page -> block
# offset selector locates the block.  This leaves the page bytes and record
# offsets exactly as before, so the generic path never touches index data.
#
# Page fields and metadata are printable ASCII so native string indexing is
# constant time instead of scanning preceding UTF-8.  The literal emitter
# escapes quotes, backslashes and non-ASCII pool scalars.
PAGE_SHIFT = 4
PAGE_SIZE = 1 << PAGE_SHIFT
PAGE_BIAS = 32
PAGE_DIGITS = 4
PAGE_DIGIT_BITS = 6
PAGE_DIGIT_MASK = (1 << PAGE_DIGIT_BITS) - 1
PAGE_HEADER_BYTES = PAGE_SIZE * 2
PAGE_OFFSET_BITS = 12
PAGE_OFFSET_LIMIT = 1 << PAGE_OFFSET_BITS
ROW_BLOCK_BYTES = PAGE_SIZE * PAGE_DIGITS
ROW_BLOCK_OFFSET_BITS = PAGE_DIGIT_BITS * 3
ROW_BLOCK_OFFSET_LIMIT = 1 << ROW_BLOCK_OFFSET_BITS
PAGE_POOL_OFFSET_BITS = PAGE_DIGIT_BITS * PAGE_DIGITS - PAGE_DIGIT_BITS
PAGE_POOL_LIMIT = 1 << PAGE_POOL_OFFSET_BITS
PAGE_LENGTH_LIMIT = 1 << PAGE_DIGIT_BITS


def hangul_decompose(cp):
    sindex = cp - HANGUL_SBASE
    lead = HANGUL_LBASE + sindex // (HANGUL_VCOUNT * HANGUL_TCOUNT)
    vowel = HANGUL_VBASE + (sindex % (HANGUL_VCOUNT * HANGUL_TCOUNT)) // HANGUL_TCOUNT
    trail = sindex % HANGUL_TCOUNT
    result = [lead, vowel]
    if trail:
        result.append(HANGUL_TBASE + trail)
    return tuple(result)


def scalar(cp):
    return 0 <= cp <= 0x10FFFF and not 0xD800 <= cp <= 0xDFFF


def validate_mapping(mapping, label, max_length):
    if not mapping:
        raise RuntimeError(label + " table is empty")
    for cp, targets in mapping.items():
        if not scalar(cp) or cp == 0:
            raise RuntimeError(label + " has an invalid source")
        if not 1 <= len(targets) <= max_length:
            raise RuntimeError("%s row U+%04X has %d targets" % (label, cp, len(targets)))
        for target in targets:
            if not scalar(target) or target == 0:
                raise RuntimeError("%s row U+%04X has an invalid target" % (label, cp))
        for target in targets:
            if target in mapping:
                raise RuntimeError("%s row U+%04X is not fully decomposed" % (label, cp))


def validate_hangul(nfd, nfkd):
    for cp in range(HANGUL_SBASE, HANGUL_SBASE + HANGUL_SCOUNT):
        expected = hangul_decompose(cp)
        if nfd.get(cp) != expected or nfkd.get(cp) != expected:
            raise RuntimeError("Hangul decomposition mismatch at U+%04X" % cp)


def hangul_utf8_literals(mapping):
    """Return the shared leading+vowel prefixes and all tailed rows.

    Every leading Jamo is a three-byte scalar and every vowel Jamo is a
    three-byte scalar, so all 19*21 = 399 leading+vowel pairs share one
    2394-byte table.  A syllable with a nonzero tail has one immutable
    nine-byte row in a second contiguous table.  Rows are ordered by
    leading+vowel pair and then by tail 1..27, so the fast path can derive
    the row ordinal from the pair and tail without another lookup.  Both
    tables must match the algorithmic decomposition exactly.
    """
    prefixes = bytearray()
    tailed = bytearray()
    pair_count = HANGUL_LCOUNT * HANGUL_VCOUNT
    tail_count = HANGUL_TCOUNT - 1
    for pair in range(pair_count):
        lead = pair // HANGUL_VCOUNT
        vowel = pair % HANGUL_VCOUNT
        prefix = (HANGUL_LBASE + lead, HANGUL_VBASE + vowel)
        cp = HANGUL_SBASE + pair * HANGUL_TCOUNT
        targets = mapping.get(cp)
        if targets != prefix:
            raise RuntimeError("Hangul prefix mismatch at U+%04X" % cp)
        prefix_bytes = encode_row(prefix)
        prefixes.extend(prefix_bytes)
        for tail in range(1, HANGUL_TCOUNT):
            cp = HANGUL_SBASE + pair * HANGUL_TCOUNT + tail
            expected = prefix + (HANGUL_TBASE + tail,)
            targets = mapping.get(cp)
            if targets != expected:
                raise RuntimeError("Hangul tailed row mismatch at U+%04X" % cp)
            row = encode_row(targets)
            if (len(row) != 9 or row[:6] != prefix_bytes or
                    row[6:] != encode_row((HANGUL_TBASE + tail,))):
                raise RuntimeError("unexpected Hangul tailed row bytes at U+%04X" %
                                   cp)
            tailed.extend(row)
    if len(prefixes) != pair_count * 6:
        raise RuntimeError("unexpected Hangul prefix literal size")
    if len(tailed) != pair_count * tail_count * 9:
        raise RuntimeError("unexpected Hangul tailed literal size")
    return bytes(prefixes), bytes(tailed)


def normalize_rows(mapping):
    return {
        cp: tuple(targets)
        for cp, targets in mapping.items()
        if not HANGUL_SBASE <= cp < HANGUL_SBASE + HANGUL_SCOUNT
    }


def validate_composition(composition):
    seen = set()
    for (first, second), composite in composition.items():
        if not (scalar(first) and scalar(second) and scalar(composite)):
            raise RuntimeError("composition pair has a non-scalar")
        if first == 0 or second == 0 or composite == 0:
            raise RuntimeError("composition pair contains U+0000")
        key = (first, second)
        if key in seen:
            raise RuntimeError("duplicate composition pair")
        seen.add(key)


def ccc_ranges(ccc):
    ranges = []
    for cp, value in sorted(ccc.items()):
        if not scalar(cp) or not 1 <= value <= 255:
            raise RuntimeError("bad combining class at U+%04X" % cp)
        if ranges and ranges[-1][1] + 1 == cp and ranges[-1][2] == value:
            ranges[-1] = (ranges[-1][0], cp, value)
        else:
            ranges.append((cp, cp, value))
    return ranges


def quick_check_ranges(changed, decomposition, composition):
    """Return scalars that are not NFC/NFKC quick-check Yes.

    A scalar is No when normalizing the single scalar for this form changes it.
    A scalar is Maybe when it can combine with a preceding character.  Hangul
    V and T jamo are added explicitly because their algorithmic compositions
    are not rows in the composition table.  Treating Maybe as "not Yes" gives
    the conservative Quick_Check identity test: all-Yes plus canonical order
    is sufficient, while the converse is not assumed.
    """
    maybe = {second for _first, second in composition}
    maybe.update(range(0x1161, 0x1176))
    maybe.update(range(0x11a8, 0x11c3))
    bad = set(maybe)
    bad.update(changed)
    for cp, targets in decomposition.items():
        # A stable precomposed scalar can still expose its first decomposed
        # component to the preceding scalar.
        if len(targets) > 1 and targets[0] in maybe:
            bad.add(cp)
    ranges = []
    for cp in sorted(bad):
        if not scalar(cp):
            raise RuntimeError("quick-check range has an invalid scalar")
        if ranges and ranges[-1][1] + 1 == cp:
            ranges[-1] = (ranges[-1][0], cp)
        else:
            ranges.append((cp, cp))
    return ranges


def emit_bad_ranges(lines, ranges, name):
    records = [(start, end, 1) for start, end in ranges]
    emit_range_selector(lines, records, name)


def encode_row(targets):
    return "".join(chr(value) for value in targets).encode("utf-8")


def validate_row_order(mapping, ccc):
    # The scalar fast path returns rows directly, so it cannot reorder here.
    # Check each non-starter run within the already-decomposed input data.
    for cp, targets in mapping.items():
        previous = 0
        for target in targets:
            current = ccc.get(target, 0)
            if current and current < previous:
                raise RuntimeError("decomposition row U+%04X is not canonically ordered" % cp)
            previous = current


def build_pool(row_sets):
    """Return one deduplicated UTF-8 blob and byte-offset metadata per row."""
    rows = sorted({encode_row(targets)
                   for mapping in row_sets
                   for targets in mapping.values()})
    data = bytearray()
    offsets = {}
    for row in rows:
        if len(row) >= PAGE_LENGTH_LIMIT:
            raise RuntimeError("decomposition row does not fit in 6-bit length")
        if len(data) >= PAGE_POOL_LIMIT:
            raise RuntimeError("decomposition pool does not fit in 18-bit offset")
        offsets[row] = (len(data), len(row))
        data.extend(row)
    return bytes(data), offsets


def wz_string_literal(data):
    """Emit a Wz string literal that decodes to exactly these UTF-8 bytes."""
    parts = []
    for char in data.decode("utf-8"):
        value = ord(char)
        if char == '"' or char == "\\":
            parts.append("\\" + char)
        elif 0x20 <= value <= 0x7e:
            parts.append(char)
        else:
            parts.append("\\u{%x}" % value)
    return '"' + "".join(parts) + '"'


def encode_page(slots, width):
    offsets = [0] * PAGE_SIZE
    records = []
    for slot in range(PAGE_SIZE):
        targets = slots.get(slot)
        if targets is None:
            continue
        if not 1 <= len(targets) < width:
            raise RuntimeError("page target count exceeds allowed width")
        if len(targets) > PAGE_DIGIT_MASK:
            raise RuntimeError("page target count does not fit in 6 bits")
        offset = PAGE_HEADER_BYTES + len(records)
        if offset >= PAGE_OFFSET_LIMIT:
            raise RuntimeError("page record offset does not fit in 12 bits")
        offsets[slot] = offset
        records.append(chr(PAGE_BIAS + len(targets)))
        for value in targets:
            if not 0 <= value < (1 << (PAGE_DIGIT_BITS * PAGE_DIGITS)):
                raise RuntimeError("page scalar does not fit in four 6-bit digits")
            for shift in range(PAGE_DIGIT_BITS * (PAGE_DIGITS - 1), -1,
                               -PAGE_DIGIT_BITS):
                records.append(chr(PAGE_BIAS + ((value >> shift) & PAGE_DIGIT_MASK)))
    header = []
    for offset in offsets:
        if not 0 <= offset < PAGE_OFFSET_LIMIT:
            raise RuntimeError("page slot offset does not fit in 12 bits")
        header.append(chr(PAGE_BIAS + ((offset >> PAGE_DIGIT_BITS) & PAGE_DIGIT_MASK)))
        header.append(chr(PAGE_BIAS + (offset & PAGE_DIGIT_MASK)))
    return "".join(header + records)


def page_literals(rows, width):
    pages = {}
    for cp, targets in rows.items():
        page = cp >> PAGE_SHIFT
        slot = cp & (PAGE_SIZE - 1)
        pages.setdefault(page, {})[slot] = targets
    return {page: encode_page(slots, width)
            for page, slots in pages.items()}


def build_row_index(rows, pool_offsets):
    """Return metadata blocks plus a compact sorted page -> offset index."""
    pages = {}
    for cp, targets in rows.items():
        page = cp >> PAGE_SHIFT
        slot = cp & (PAGE_SIZE - 1)
        pages.setdefault(page, {})[slot] = targets
    blocks = [chr(PAGE_BIAS) * ROW_BLOCK_BYTES]  # offset zero means no block
    entries = []
    for page in sorted(pages):
        metadata = [chr(PAGE_BIAS)] * ROW_BLOCK_BYTES
        for slot, targets in pages[page].items():
            row = encode_row(targets)
            try:
                pool_offset, byte_length = pool_offsets[row]
            except KeyError:
                raise RuntimeError("row index row is missing from the pool")
            if pool_offset >= PAGE_POOL_LIMIT:
                raise RuntimeError("row index pool offset does not fit in 18 bits")
            packed = (pool_offset << PAGE_DIGIT_BITS) | byte_length
            if packed >= (1 << (PAGE_DIGIT_BITS * PAGE_DIGITS)):
                raise RuntimeError("row index entry does not fit in four 6-bit digits")
            for digit in range(PAGE_DIGITS):
                shift = PAGE_DIGIT_BITS * (PAGE_DIGITS - 1 - digit)
                metadata[slot * PAGE_DIGITS + digit] = chr(
                    PAGE_BIAS + ((packed >> shift) & PAGE_DIGIT_MASK))
        offset = len(blocks) * ROW_BLOCK_BYTES
        if offset >= ROW_BLOCK_OFFSET_LIMIT:
            raise RuntimeError("row index block offset does not fit in 18 bits")
        entries.append((page, offset))
        blocks.append("".join(metadata))
    index = []
    for page, offset in entries:
        for value in (page, offset):
            if not 0 <= value < ROW_BLOCK_OFFSET_LIMIT:
                raise RuntimeError("row index key does not fit in 18 bits")
            for shift in (12, 6, 0):
                index.append(chr(PAGE_BIAS + ((value >> shift) & PAGE_DIGIT_MASK)))
    return "".join(blocks), "".join(index), len(entries)


# Large generated selectors are emitted as bounded named helpers.  The
# sorted entries are split into contiguous balanced chunks of at most
# SELECTOR_CHUNK_ENTRIES leaves; every chunk becomes its own function and the
# public selector performs a numeric binary search over the chunk boundaries
# before calling the matching helper.  The total comparison count stays
# O(log n) (log chunks + log chunk size), the comparisons remain integer
# branches, and no selector scans linearly.
SELECTOR_CHUNK_ENTRIES = 32


def selector_chunk_bounds(count):
    if count == 0:
        return []
    chunks = (count + SELECTOR_CHUNK_ENTRIES - 1) // SELECTOR_CHUNK_ENTRIES
    base, extra = divmod(count, chunks)
    bounds = []
    start = 0
    for index in range(chunks):
        size = base + (1 if index < extra else 0)
        bounds.append((start, start + size))
        start += size
    return bounds


def emit_key_tree(lines, keyed, lo, hi, indent, key_var, default, low, high,
                  leaf):
    pad = "    " * indent
    if lo >= hi:
        lines.append(pad + "return %s;" % default)
        return
    middle = (lo + hi) // 2
    entry = keyed[middle]
    lines.append(pad + "if %s < %d {" % (key_var, low(entry)))
    emit_key_tree(lines, keyed, lo, middle, indent + 1, key_var, default,
                  low, high, leaf)
    lines.append(pad + "} else if %s > %d {" % (key_var, high(entry)))
    emit_key_tree(lines, keyed, middle + 1, hi, indent + 1, key_var, default,
                  low, high, leaf)
    lines.append(pad + "} else {")
    lines.append(pad + "    return %s;" % leaf(entry))
    lines.append(pad + "}")


def emit_key_dispatch(lines, keyed, bounds, chunk_names, lo, hi, indent,
                      key_var, default, low, high):
    pad = "    " * indent
    if lo >= hi:
        lines.append(pad + "return %s;" % default)
        return
    middle = (lo + hi) // 2
    start, end = bounds[middle]
    lines.append(pad + "if %s < %d {" % (key_var, low(keyed[start])))
    emit_key_dispatch(lines, keyed, bounds, chunk_names, lo, middle,
                      indent + 1, key_var, default, low, high)
    lines.append(pad + "} else if %s > %d {" % (key_var,
                                                high(keyed[end - 1])))
    emit_key_dispatch(lines, keyed, bounds, chunk_names, middle + 1, hi,
                      indent + 1, key_var, default, low, high)
    lines.append(pad + "} else {")
    lines.append(pad + "    return %s(%s);" % (chunk_names[middle], key_var))
    lines.append(pad + "}")


def emit_key_selector(lines, keyed, name, default, low, high, leaf, ret):
    bounds = selector_chunk_bounds(len(keyed))
    chunk_names = ["%s_chunk_%d" % (name, index)
                   for index in range(len(bounds))]
    for index, (start, end) in enumerate(bounds):
        lines.append("func %s(rune u32) %s {" % (chunk_names[index], ret))
        emit_key_tree(lines, keyed, start, end, 1, "rune", default,
                      low, high, leaf)
        lines.append("    return %s;" % default)
        lines.append("}")
        lines.append("")
    lines.append("func %s(rune u32) %s {" % (name, ret))
    emit_key_dispatch(lines, keyed, bounds, chunk_names, 0, len(bounds), 1,
                      "rune", default, low, high)
    lines.append("    return %s;" % default)
    lines.append("}")


def emit_page_selector(lines, pages, name):
    keyed = [(page, pages[page]) for page in sorted(pages)]
    emit_key_selector(lines, keyed, name, '""',
                      lambda entry: entry[0], lambda entry: entry[0],
                      lambda entry: json.dumps(entry[1]), "string")


def emit_range_selector(lines, ranges, name):
    emit_key_selector(lines, ranges, name, "0",
                      lambda entry: entry[0], lambda entry: entry[1],
                      lambda entry: str(entry[2]), "u32")


def emit_pair_tree(lines, pairs, lo, hi, indent):
    pad = "    " * indent
    if lo >= hi:
        lines.append(pad + "return 0;")
        return
    middle = (lo + hi) // 2
    first, second, composite = pairs[middle]
    before = "first < %d || (first == %d && second < %d)" % (
        first, first, second)
    after = "first > %d || (first == %d && second > %d)" % (
        first, first, second)
    lines.append(pad + "if " + before + " {")
    emit_pair_tree(lines, pairs, lo, middle, indent + 1)
    lines.append(pad + "} else if " + after + " {")
    emit_pair_tree(lines, pairs, middle + 1, hi, indent + 1)
    lines.append(pad + "} else {")
    lines.append(pad + "    return %d;" % composite)
    lines.append(pad + "}")


def emit_pair_dispatch(lines, pairs, bounds, chunk_names, lo, hi, indent):
    pad = "    " * indent
    if lo >= hi:
        lines.append(pad + "return 0;")
        return
    middle = (lo + hi) // 2
    start, end = bounds[middle]
    first, second = pairs[start][0], pairs[start][1]
    lines.append(pad + "if first < %d || (first == %d && second < %d) {" % (
        first, first, second))
    emit_pair_dispatch(lines, pairs, bounds, chunk_names, lo, middle,
                       indent + 1)
    first, second = pairs[end - 1][0], pairs[end - 1][1]
    lines.append(pad + "} else if first > %d || (first == %d && second > %d) {" % (
        first, first, second))
    emit_pair_dispatch(lines, pairs, bounds, chunk_names, middle + 1, hi,
                       indent + 1)
    lines.append(pad + "} else {")
    lines.append(pad + "    return %s(first,second);" % chunk_names[middle])
    lines.append(pad + "}")


def emit_compose_selector(lines, pairs, name):
    pairs = sorted(pairs)
    bounds = selector_chunk_bounds(len(pairs))
    chunk_names = ["%s_chunk_%d" % (name, index)
                   for index in range(len(bounds))]
    for index, (start, end) in enumerate(bounds):
        lines.append("func %s(first u32, second u32) u32 {" % chunk_names[index])
        emit_pair_tree(lines, pairs, start, end, 1)
        lines.append("    return 0;")
        lines.append("}")
        lines.append("")
    lines.append("func %s(first u32, second u32) u32 {" % name)
    emit_pair_dispatch(lines, pairs, bounds, chunk_names, 0, len(bounds), 1)
    lines.append("    return 0;")
    lines.append("}")


def emit_row_index(lines, label, row_meta, index, count):
    upper = label.upper()
    lines.append("// Sparse sorted page -> metadata-block index: %d entries, "
                 "six 6-bit digits per entry (18-bit page, 18-bit byte offset)."
                 % count)
    lines.append("const WZ_NORMALIZE_%s_ROW_INDEX_COUNT u32 = %d;" %
                 (upper, count))
    lines.append("const WZ_NORMALIZE_%s_ROW_INDEX string = %s;" %
                 (upper, wz_string_literal(index.encode("utf-8"))))
    lines.append("const WZ_NORMALIZE_%s_ROW_META string = %s;" %
                 (upper, wz_string_literal(row_meta.encode("utf-8"))))
    lines.append("")
    lines.append("func wz_normalize_%s_row_offset(page u32) u32 {" % label)
    lines.append("    var low usize = 0;")
    lines.append("    var high usize = usize(WZ_NORMALIZE_%s_ROW_INDEX_COUNT);" % upper)
    lines.append("    for low < high {")
    lines.append("        let middle = (low + high) / 2;")
    lines.append("        let base = middle * 6;")
    lines.append("        let key = wz_normalize_row_index_value(WZ_NORMALIZE_%s_ROW_INDEX,base);" % upper)
    lines.append("        if page < key {")
    lines.append("            high = middle;")
    lines.append("        } else if page > key {")
    lines.append("            low = middle + 1;")
    lines.append("        } else {")
    lines.append("            return wz_normalize_row_index_value(WZ_NORMALIZE_%s_ROW_INDEX,base + 3);" % upper)
    lines.append("        }")
    lines.append("    }")
    lines.append("    return 0;")
    lines.append("}")


def license_notice():
    data = LICENSE_PATH.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    lines = [
        "// Embedded utf8proc and Unicode data license notices.",
        "// Source: runtime/native/unicode/vendor/utf8proc/LICENSE.md",
        "// SHA-256: " + digest,
        "// --- begin embedded LICENSE.md ---",
    ]
    text = data.decode("utf-8")
    for line in text.splitlines():
        lines.append("// " + line if line else "//")
    lines.append("// --- end embedded LICENSE.md ---")
    return lines


def render(source_digest, nfd, nfkd, ccc, composition,
           nfc_bad, nfkc_bad, pool, pool_offsets, hangul):
    lines = [
        "// Generated by tools/generate_unicode_normalize_wz.py. Do not edit by hand.",
        "//",
        "// Unicode 18.0.0 canonical/compatibility decomposition, canonical",
        "// composition, canonical combining classes and conservative NFC/NFKC",
        "// quick-check identity sets for std/unicode.  Hangul syllables are",
        "// decomposed algorithmically and are not stored in the tables.  This",
        "// is a modified extraction of the Unicode 18.0.0 data shipped with the",
        "// repository.",
        "//",
        "// Source: runtime/native/unicode/vendor/utf8proc (version 2.12.0).",
        "// utf8proc_data.c SHA-256 " + source_digest,
        "//",
    ]
    lines.extend(license_notice())
    lines.extend([
        "package unicode;",
        "",
        'const WZ_NORMALIZE_UNICODE_VERSION string = "18.0.0";',
        "const WZ_NORMALIZE_PAGE_SHIFT u32 = %d;" % PAGE_SHIFT,
        "const WZ_NORMALIZE_PAGE_MASK u32 = %d;" % (PAGE_SIZE - 1),
        "",
        "func wz_normalize_row_index_value(data string, index usize) u32 {",
        "    var value u32 = u32(data[index]) - 32;",
        "    value = (value << 6) | (u32(data[index + 1]) - 32);",
        "    value = (value << 6) | (u32(data[index + 2]) - 32);",
        "    return value;",
        "}",
        "",
    ])

    lines.append("// Shared immutable UTF-8 decomposition pool: %d unique "
                 "rows, %d bytes." % (len(pool_offsets), len(pool)))
    lines.append("const WZ_NORMALIZE_DECOMP_POOL string = %s;" %
                 wz_string_literal(pool))
    lines.append("")
    prefixes, tailed = hangul
    lines.append("// Hangul scalar fast path.  The 19*21 leading+vowel Jamo")
    lines.append("// pairs are stored in L-major then V-major order, six UTF-8")
    lines.append("// bytes each.  The second table holds every nonzero-tail")
    lines.append("// syllable as one contiguous nine-byte row, ordered by pair")
    lines.append("// and then tail 1..27.")
    lines.append("const WZ_NORMALIZE_HANGUL_PREFIXES string = %s;" %
                 wz_string_literal(prefixes))
    lines.append("const WZ_NORMALIZE_HANGUL_TAILED string = %s;" %
                 wz_string_literal(tailed))
    lines.append("")

    for label, attr, max_length, title in TABLES:
        rows = {"nfd": nfd, "nfkd": nfkd}[attr]
        width = max_length + 1
        pages = page_literals(rows, width)
        row_meta, row_index, row_count = build_row_index(rows, pool_offsets)
        lines.append("// %s: %d non-Hangul entries, %d occupied %d-scalar pages."
                     % (title, len(rows), len(pages), PAGE_SIZE))
        lines.append("// Separate row index: %d occupied pages each have a "
                     "64-byte slot metadata block; the page bytes below are "
                     "unchanged from the base layout." % row_count)
        emit_row_index(lines, label, row_meta, row_index, row_count)
        lines.append("")
        lines.append("// Each page has a 32-byte ASCII header of two 6-bit "
                     "record-offset digits per slot; records hold one 6-bit "
                     "count and four 6-bit digits per target, all biased by 32.")
        emit_page_selector(lines, pages, "wz_normalize_%s_page" % label)
        lines.append("")

    lines.append("// Canonical combining classes: %d nonzero ranges." % len(ccc))
    emit_range_selector(lines, ccc, "wz_normalize_ccc")
    lines.append("")

    lines.append("// NFC quick-check Not-Yes scalars: %d ranges." % len(nfc_bad))
    emit_bad_ranges(lines, nfc_bad, "wz_normalize_nfc_bad")
    lines.append("")
    lines.append("// NFKC quick-check Not-Yes scalars: %d ranges." % len(nfkc_bad))
    emit_bad_ranges(lines, nfkc_bad, "wz_normalize_nfkc_bad")
    lines.append("")

    pairs = [(first, second, composite)
             for (first, second), composite in composition.items()]
    lines.append("// Canonical composition pairs: %d." % len(pairs))
    emit_compose_selector(lines, pairs, "wz_normalize_compose_pair")
    return "\n".join(lines) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args(argv)

    data = load_data()
    nfd_raw = {cp: tuple(targets) for cp, *targets in data["nfd"]}
    nfkd_raw = {cp: tuple(targets) for cp, *targets in data["nfkd"]}
    composition = {(first, second): composite
                   for first, second, composite in data["composition"]}
    ccc = expand_properties(data["ccc_changes"], 0)
    validate_mapping(nfd_raw, "NFD", 4)
    validate_mapping(nfkd_raw, "NFKD", 18)
    validate_hangul(nfd_raw, nfkd_raw)
    validate_composition(composition)

    nfd = normalize_rows(nfd_raw)
    nfkd = normalize_rows(nfkd_raw)
    validate_row_order(nfd, ccc)
    validate_row_order(nfkd, ccc)
    pool, pool_offsets = build_pool((nfd, nfkd))
    if len(nfd) != 2081 or len(nfkd) != 5982:
        raise RuntimeError("unexpected non-Hangul entry counts")
    ranges = ccc_ranges(ccc)
    nfc_bad = quick_check_ranges(data["nfc_changed"], nfd_raw, composition)
    nfkc_bad = quick_check_ranges(data["nfkc_changed"], nfkd_raw, composition)
    hangul = hangul_utf8_literals(nfd_raw)
    text = render(data_sha256(),
                  nfd, nfkd, ranges, composition, nfc_bad, nfkc_bad,
                  pool, pool_offsets, hangul)

    if args.check:
        current = args.output.read_text(encoding="utf-8")
        if current != text:
            raise SystemExit("generated table differs from " + str(args.output))
        print("ok " + str(args.output))
        return
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(text, encoding="utf-8", newline="\n")
    print("wrote %s (%d bytes)" % (args.output, len(text.encode("utf-8"))))


if __name__ == "__main__":
    main()
