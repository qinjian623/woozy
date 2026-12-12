# File sync and streaming statistics

This Linux example copies one regular file and scans binary data in 64 KiB
chunks. It accepts arbitrary bytes, including NUL and invalid UTF-8. The
[Woozy program](src/main.wz) uses only the standard library.

## Run

From the repository root, build the program and try it in a new directory.

```sh
woozyc build --project examples/filesync/lang.toml --opt 2 --out-dir build/filesync
app=build/filesync/program
work=$(mktemp -d)
printf 'one\nabc\000def' > "$work/source"
"$app" sync "$work/source" "$work/backup"  # created
"$app" sync "$work/source" "$work/backup"  # unchanged
"$app" stats "$work/backup"                # bytes=11 lines=2 max_line_bytes=7 nul=1
printf 'new data\n' > "$work/source"
"$app" sync "$work/source" "$work/backup" || echo 'Inspect the conflict before replacing'
"$app" sync --replace "$work/source" "$work/backup"
cmp "$work/source" "$work/backup"
printf 'a\nb\n' | "$app" stats -
```

`sync [--replace] SOURCE DEST` requires an existing destination directory.
It checks size and then compares equal-sized files byte for byte. An unchanged
destination keeps its inode and timestamps apart from possible access-time
updates. A conflict exits with status 1 and leaves both files intact. Use
`--replace` to allow replacement. Invalid arguments exit with status 2.

Copies go to a private file in the destination directory. After writing,
`fsync` and close, a hard link publishes a new file without overwriting a
concurrent creation. An explicit replacement uses rename. Both create a
fresh file with mode 0600 subject to the umask. Ownership, timestamps and
other metadata are not copied. File operands must be regular files. Symbolic
links at the final component and special files are rejected.

Use stable parent directories and a single writer. The program rechecks file
identity, size and change time before replacement. There is still a race
between that check and rename. The destination directory is not synced for
power-loss durability.

`stats FILE` reads a regular file. `stats -` reads standard input. LF ends a
line and is excluded from its length. A final nonempty line counts even if
it has no LF. The program counts bytes, lines, longest line in bytes and NUL
bytes without retaining complete lines.

## Test

```sh
python3 -B examples/filesync/run_tests.py --compiler "$(command -v woozyc)"
```

The test builds in a temporary directory. It checks empty files, binary data,
repeat runs, conflicts, a forced short write, links, FIFOs and standard input.
For a file over 80 MiB it limits each child to a 64 MiB address space and
checks statistics, replacement and a second comparison.
