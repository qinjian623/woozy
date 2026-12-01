"""Extract Wz table data from the vendored utf8proc. Used only by generators."""

import hashlib
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VENDOR = ROOT / "runtime/native/unicode/vendor/utf8proc"
DATA_FILE = VENDOR / "utf8proc_data.c"

C_PROGRAM = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define UTF8PROC_STATIC 1
#include "utf8proc.c"

/* Decode the direct (non-recursive) canonical decomposition sequence that
   utf8proc stores for a codepoint.  This is the same sequence encoding used
   by seqindex_write_char_decomposed in the vendored translation unit. */
static int direct_canonical_decomposition(int32_t cp, int32_t *out, int cap) {
  const utf8proc_property_t *property = utf8proc_get_property(cp);
  const utf8proc_uint16_t *entry;
  int length, count = 0;
  if (property->decomp_seqindex == UINT16_MAX || property->decomp_type != 0)
    return 0;
  entry = &utf8proc_sequences[property->decomp_seqindex & 0x3FFF];
  length = property->decomp_seqindex >> 14;
  if (length >= 3) {
    length = *entry;
    entry++;
  }
  for (; length >= 0; entry++, length--) {
    int32_t value = seqindex_decode_entry(&entry);
    if (count >= cap)
      return -1;
    out[count++] = value;
  }
  return count;
}

static int emit_mapping(int32_t cp, unsigned int options, char tag) {
  int32_t buffer[512];
  utf8proc_ssize_t length = utf8proc_decompose_char(
      cp, buffer, (utf8proc_ssize_t)(sizeof(buffer) / sizeof(buffer[0])),
      options, NULL);
  int i;
  if (length < 0 ||
      length > (utf8proc_ssize_t)(sizeof(buffer) / sizeof(buffer[0]))) {
    fprintf(stderr, "decomposition overflow for U+%04X\n", (unsigned)cp);
    return 1;
  }
  if (length == 1 && buffer[0] == cp)
    return 0;
  printf("%c %d", tag, cp);
  for (i = 0; i < length; ++i)
    printf(" %d", buffer[i]);
  putchar('\n');

  utf8proc_uint8_t encoded[4];
  utf8proc_uint8_t *normalized = NULL;
  utf8proc_ssize_t encoded_length = utf8proc_encode_char(cp, encoded);
  utf8proc_ssize_t normalized_length = utf8proc_map(
      encoded, encoded_length, &normalized,
      UTF8PROC_COMPOSE | (options & UTF8PROC_COMPAT));
  if (normalized_length < 0) {
    fprintf(stderr, "normalization failed for U+%04X\n", (unsigned)cp);
    return 1;
  }
  if (normalized_length != encoded_length ||
      memcmp(normalized, encoded, (size_t)encoded_length) != 0)
    printf("%c %d\n", tag == 'D' ? 'N' : 'Q', cp);
  free(normalized);
  return 0;
}

int main(void) {
  int32_t cp;
  int previous_boundclass = -1, previous_indic = -1;
  int previous_ccc = -1;

  printf("V %s %s\n", utf8proc_unicode_version(), utf8proc_version());

  for (cp = 0; cp < 0x110000; ++cp) {
    const utf8proc_property_t *property = utf8proc_get_property(cp);
    if (property->boundclass != previous_boundclass ||
        property->indic_conjunct_break != previous_indic) {
      printf("G %d %d\n", cp,
             property->boundclass | (property->indic_conjunct_break << 8));
      previous_boundclass = property->boundclass;
      previous_indic = property->indic_conjunct_break;
    }
    if (property->combining_class != previous_ccc) {
      printf("A %d %d\n", cp, property->combining_class);
      previous_ccc = property->combining_class;
    }
  }

  for (cp = 0; cp < 0x110000; ++cp) {
    const utf8proc_property_t *property;
    int32_t direct[16];
    int length;

    /* Surrogates are not scalar values. */
    if (cp >= 0xD800 && cp <= 0xDFFF)
      continue;

    if (emit_mapping(cp, UTF8PROC_DECOMPOSE, 'D') != 0)
      return 2;
    if (emit_mapping(cp, UTF8PROC_DECOMPOSE | UTF8PROC_COMPAT, 'K') != 0)
      return 2;
    /* Candidate composition pairs are direct two-codepoint canonical
       decompositions.  Probe the actual normalizer so composition
       exclusions and unreachable equal-combining-class pairs are omitted,
       exactly as utf8proc would behave. */
    property = utf8proc_get_property(cp);
    length = direct_canonical_decomposition(cp, direct, 16);
    if (length < 0) {
      fprintf(stderr, "direct decomposition overflow for U+%04X\n",
              (unsigned)cp);
      return 2;
    }
    if (length == 2 && !property->comp_exclusion) {
      int32_t pair[2];
      int32_t normalized;
      pair[0] = direct[0];
      pair[1] = direct[1];
      normalized = utf8proc_normalize_utf32(pair, 2, UTF8PROC_COMPOSE);
      if (normalized == 1 && pair[0] == cp)
        printf("C %d %d %d\n", direct[0], direct[1], cp);
    }
  }

  return 0;
}
"""


def _compile_probe(directory):
    compiler = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
    if not compiler:
        raise RuntimeError("a host C compiler (cc or gcc) is required")
    source = Path(directory) / "unicode18_probe.c"
    binary = Path(directory) / "unicode18_probe"
    source.write_text(C_PROGRAM, encoding="ascii")
    command = [
        compiler,
        "-O2",
        "-std=c99",
        "-Wall",
        "-Wextra",
        "-I",
        str(VENDOR),
        str(source),
        "-o",
        str(binary),
    ]
    result = subprocess.run(
        command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
    )
    if result.returncode != 0:
        raise RuntimeError(
            "failed to compile utf8proc probe:\n" + (result.stderr or "")
        )
    return binary


def _read_probe(binary):
    result = subprocess.run(
        [str(binary)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
    )
    if result.returncode != 0:
        raise RuntimeError(
            "utf8proc probe failed:\n" + (result.stderr or "exit %d" % result.returncode)
        )
    return result.stdout


def _checked_ranges(changes, label):
    if not changes or changes[0][0] != 0:
        raise RuntimeError(label + " ranges must start at U+0000")
    previous = -1
    for start, _ in changes:
        if start <= previous or start > 0x10FFFF:
            raise RuntimeError(label + " ranges are not strictly increasing")
        previous = start


def _parse_probe(text):
    unicode_version = None
    utf8proc_version = None
    grapheme_changes = []
    ccc_changes = []
    nfd = []
    nfkd = []
    nfc_changed = set()
    nfkc_changed = set()
    composition = []
    seen = set()

    for line in text.splitlines():
        if not line:
            continue
        fields = line.split()
        tag = fields[0]
        if tag == "V":
            unicode_version, utf8proc_version = fields[1], fields[2]
            continue
        values = [int(field) for field in fields[1:]]
        if tag == "G":
            grapheme_changes.append((values[0], values[1]))
        elif tag == "A":
            ccc_changes.append((values[0], values[1]))
        elif tag == "D":
            _check_cp(values, "NFD")
            nfd.append(values)
        elif tag == "K":
            _check_cp(values, "NFKD")
            nfkd.append(values)
        elif tag == "N":
            nfc_changed.add(values[0])
        elif tag == "Q":
            nfkc_changed.add(values[0])
        elif tag == "C":
            if len(values) != 3:
                raise RuntimeError("bad composition row: " + line)
            key = (values[0], values[1])
            if key in seen:
                raise RuntimeError("duplicate composition pair: " + line)
            seen.add(key)
            composition.append(values)
        else:
            raise RuntimeError("unknown probe line: " + line)

    if unicode_version != "18.0.0":
        raise RuntimeError(
            "vendored utf8proc reports Unicode %r, expected 18.0.0"
            % (unicode_version,)
        )
    if utf8proc_version != "2.12.0":
        raise RuntimeError(
            "vendored utf8proc reports version %r, expected 2.12.0"
            % (utf8proc_version,)
        )
    _checked_ranges(grapheme_changes, "grapheme")
    _checked_ranges(ccc_changes, "combining class")
    expected_counts = {
        "NFD": (nfd, 13253),
        "NFKD": (nfkd, 17154),
        "composition": (composition, 961),
    }
    for label, (rows, expected) in expected_counts.items():
        if len(rows) != expected:
            raise RuntimeError(
                "%s table has %d rows, expected %d for Unicode 18.0.0"
                % (label, len(rows), expected)
            )
    for rows, label in (
        (nfd, "NFD"),
        (nfkd, "NFKD"),
    ):
        keys = [row[0] for row in rows]
        if keys != sorted(keys):
            raise RuntimeError(label + " rows are not sorted")
        if len(keys) != len(set(keys)):
            raise RuntimeError(label + " rows contain duplicate code points")
    return {
        "grapheme_changes": grapheme_changes,
        "ccc_changes": ccc_changes,
        "nfd": nfd,
        "nfkd": nfkd,
        "nfc_changed": nfc_changed,
        "nfkc_changed": nfkc_changed,
        "composition": composition,
    }


def _check_cp(values, label):
    if len(values) < 2:
        raise RuntimeError(label + " row has no mapping")
    cp = values[0]
    if not 0 <= cp <= 0x10FFFF or 0xD800 <= cp <= 0xDFFF:
        raise RuntimeError("%s row has invalid source U+%04X" % (label, cp))
    for target in values[1:]:
        if not 0 <= target <= 0x10FFFF or 0xD800 <= target <= 0xDFFF:
            raise RuntimeError("%s row has invalid target %d" % (label, target))

def load_data():
    with tempfile.TemporaryDirectory(prefix="woozy-unicode-") as work:
        return _parse_probe(_read_probe(_compile_probe(work)))


def expand_properties(changes, default):
    properties = {}
    for (start, value), (end, _) in zip(changes, [*changes[1:], (0x110000, 0)]):
        if value != default:
            properties.update((cp, value) for cp in range(start, end))
    return properties


def data_sha256():
    return hashlib.sha256(DATA_FILE.read_bytes()).hexdigest()
