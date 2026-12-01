# Dynamic trait object acceptance

`cases.json` lists accepted and rejected programs. Accepted programs build
and run at O0 and O2. The runner verifies that they are self-contained
x86_64 ELF files with no `PT_INTERP` and no strong undefined symbols.
Rejection cases check the required diagnostic and ensure the compiler
leaves no program.

```sh
python3 tests/trait_objects/run_trait_cases.py \
  --cli build/llvm-clang/woozyc \
  --root . \
  --out /tmp/trait-results \
  --native
```

CTest target: `trait_objects.cases`.
