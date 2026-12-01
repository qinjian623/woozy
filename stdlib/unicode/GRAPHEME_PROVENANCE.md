# Unicode 18.0.0 grapheme-boundary provenance

`unicode_grapheme_tables.wz` is generated, not hand-edited.  It provides the
property data for the package-internal `wz_grapheme_boundaries` scanner in
`unicode_grapheme.wz`.  The only public entry points are the existing
`std/unicode.boundaries`, `grapheme_count` and `graphemes`; the scanner is not
`pub`, so other packages cannot call it.

## Implementation and fixture paths

- Scanner: `stdlib/unicode/unicode_grapheme.wz` (`wz_grapheme_boundaries`,
  `wz_grapheme_count`, and the one-pass `wz_grapheme_slices` used by
  `graphemes` for mixed input)
- Generated data: `stdlib/unicode/unicode_grapheme_tables.wz`
- Public delegates: `stdlib/unicode/unicode.wz` (`boundaries`,
  `grapheme_count`, `graphemes`)
- Generator: `tools/generate_unicode_grapheme_wz.py`
- Official conformance runner:
  `tests/stdlib_unicode_grapheme/run_conformance.py`
- Small directory fixture:
  `tests/stdlib_unicode_grapheme/src/main.wz`
- Table verifier: `tests/stdlib_unicode_grapheme/verify_tables.py`

## Pinned sources

The generator uses a host C compiler to read Unicode 18.0.0 data from the
vendored utf8proc 2.12.0 sources in `runtime/native/unicode/vendor/utf8proc`.
The SHA-256 of `utf8proc_data.c` is
`b4911d4162d216afa612317a9b981851e15d672f4d93b25f3a1eb986f8c0aedb`.

The `--ucd-dir` option verifies the hashes of the official UCD files below.

| File | Upstream URL | SHA-256 | Used for |
| --- | --- | --- | --- |
| `auxiliary/GraphemeBreakProperty.txt` | <https://www.unicode.org/Public/18.0.0/ucd/auxiliary/GraphemeBreakProperty.txt> | `0839dcb79e4ac639ecd538b1abf7c9d22e3f9dd265b7e182d33627aa4d75b45a` | `Grapheme_Cluster_Break` |
| `emoji/emoji-data.txt` | <https://www.unicode.org/Public/18.0.0/ucd/emoji/emoji-data.txt> | `80d00f8e616a0ef27fd6b8de3b758c06383b5d917e2977709578e68baf733bf1` | `Extended_Pictographic` |
| `DerivedCoreProperties.txt` | <https://www.unicode.org/Public/18.0.0/ucd/DerivedCoreProperties.txt> | `09c928886a178fcafd93c29e4bd59073a058e5a100b716d425cb563ab50f68c9` | `InCB` (`Indic_Conjunct_Break`) |
| `UnicodeData.txt` | <https://www.unicode.org/Public/18.0.0/ucd/UnicodeData.txt> | `0736451de439ae7baf1425136617da495e09ee5afbe6e394374db7009ea08950` | general categories and names |

Official grapheme test oracle:
`tests/native/unicode/data/GraphemeBreakTest.txt`
(Unicode 18.0.0, 853 cases, SHA-256
`b0cf047ee94485bbdc846de2b902f5f8a815f6b674f9d04223cddadd91c9df31`).

The data license is the existing `UNICODE-LICENSE.txt` in this directory
(SHA-256 `e7a93b009565cfce55919a381437ac4db883e9da2126fa28b91d12732bc53d96`).
The generator refuses to run if that file changes.

## Generated data

The table stores one packed property per code point:
`boundclass | indic_conjunct_break << 8`, using the utf8proc class numbers.
Unassigned code points are reset to Other/None because that is the observable
behavior of the existing utf8proc 2.12.0-backed native runtime; the official
files assign some unassigned ranges defaults.  The official UCD files remain
the pinned provenance for the assigned properties.

- 1,631 non-default runs before block splitting;
- 143 non-default 256-code-point blocks;
- 1,671 block-local range-tree leaves;
- 2,168 total property runs in utf8proc (including default runs);
- generated file: 453,659 bytes, SHA-256
  `5798afbb0d2eca0d837137bfdafab7f4a8d93d7c7ed288badebd24f3b85901a1`.

The lookup is a `switch` on `rune >> 8` followed by a small balanced range tree
over the low byte.  It allocates nothing and decodes no page.

## Regeneration and checks

```sh
python3 tools/generate_unicode_grapheme_wz.py
python3 tools/generate_unicode_grapheme_wz.py --check
python3 tools/generate_unicode_grapheme_wz.py --check --ucd-dir /path/to/ucd-18.0.0
python3 tests/stdlib_unicode_grapheme/verify_tables.py
python3 tests/stdlib_unicode_grapheme/run_conformance.py \
  --compiler /path/to/frozen/woozyc --work-dir /tmp/grapheme-conformance
```

`graphemes` keeps the empty, single-scalar and pure-ASCII fast paths.  For
mixed input `wz_grapheme_slices` reads each scalar once through the shared
text cursor operation 234, applies the same `grapheme_break_step` state
machine, and emits each cluster as a retained source view through operation
235.  It neither copies the UTF-8 source nor materializes a boundary vector.

Unassigned code points follow the vendored utf8proc defaults.
`verify_tables.py` parses every generated leaf and compares all 1,114,112
code points with utf8proc. The conformance runner calls the three public
grapheme functions and compares their results against the official boundary
data.
