# Native data format checks against Python

From the repository root, run

```sh
python3 -B tests/stdlib_interop/run.py --compiler "$(command -v woozyc)" --opt 0
```

The runner builds one native Woozy program at the selected optimization level
(default 0). It generates inputs with the Python standard library, runs Woozy
once, then reads Woozy's outputs with Python. All files live in a temporary
directory. The program changes the JSON, CSV and tar contents before writing
them. For gzip it writes both decoded bytes and a new compressed stream.

| Format | What Python verifies |
| --- | --- |
| JSON | Unicode escapes, supplementary characters, nulls, empty containers, booleans, large integers and fractions. The output reaches 256 nested containers. |
| CSV | Empty rows versus a single empty field, quotes, commas, embedded CR/LF and NUL, UTF-8 fields of 4095–4097 bytes and the default 1 MiB field limit. |
| POSIX ustar | Names, metadata, directory, symbolic link and regular file contents at 0, 511, 512 and 513 bytes. One path uses a 155-byte prefix and a 100-byte name. No extraction to disk. |
| gzip | Single members with a filename, including empty data and payloads of 32767–32769 and 65535–65537 bytes. Compressed input and stored blocks are both exercised. |

The checks compare decoded data. Header padding, JSON whitespace and compressed
byte sequences can differ. This fixture covers valid inputs in the shared
formats. It does not test malformed data, archive extraction, PAX extensions or
concatenated gzip members.

A Woozy exit code of 11, 12, 13 or 15 identifies an error in JSON, CSV,
tar or gzip handling. Code 14 means the runner supplied no gzip cases.
