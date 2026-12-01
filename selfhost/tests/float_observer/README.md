# Native floating-point observer

The Wz driver runs the compiler's regular project loader, resolver, semantic
checker, HIR verifier, Native lowering, LLVM emitter, and executable builder.
It writes the pre-optimization LLVM and metadata for scalar signatures.
The LLVM observer checks the module, its hash and the actual LLVM types before
replacing the private entry body with calls to the requested functions.

The harness checks exact output bits, floating-point classification and the
x86-64 floating-point environment at Native O0 and O2. It also tests rejection
of invalid LLVM, mismatched metadata, missing functions and wrong expected bits,
and verifies that Panic exits with code 101.

```sh
python3 -B selfhost/tests/float_observer/test_controls.py -v

python3 -B selfhost/tests/float_observer/run.py --profile full \
  --woozyc /path/to/seed/woozyc \
  --toolchain /path/to/llvm/bin --strace /path/to/strace \
  --work-dir /path/to/an/empty/run-directory
```

The representative profile runs 10 original fixtures and 76 probes. The full
profile adds 3,411 dynamic probes and six value and cleanup probes. Each profile
checks both optimization levels. The driver and observer require the Linux
x86-64 Native toolchain.

The runner saves stdout, stderr and commands in the run directory, rejects
unsafe reuse of a nonempty directory, and checks timeout and process cleanup
before interpreting every command's exit status. The results include source,
binary and tool hashes.

For a CLI comparison, pass `--candidate-cli`. The runner compares its object
and executable byte-for-byte with the driver's. A result carries the
`component` status unless `--accepted-proof` matches the candidate and its
frozen inputs. To reuse a driver, pass its original `--driver-build-evidence`
with `--driver-binary`. The runner verifies the binary, driver source, compiler
source tree, bootstrap, helper and runtime hashes before use.
