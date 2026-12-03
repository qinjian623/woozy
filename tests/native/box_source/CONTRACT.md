# `std/box` source contract

Task: source-level `Box[T]` for approved Weak and read-only-capture work
Contract: `compiler-dev/1`
Date: 2026-11-12, compact-cell integration 2026-12-03

## 1 Public source interface

`stdlib/box/box.wz` defines the module. Callers use the public logical path:

```woozy
import "std/box" as box;

pub struct Box[T] { /* private compiler-owned cell */ }

pub func new[T](value T) Box[T]
pub func get[T](value Box[T]) T
pub func set[T](value Box[T], next T)
```

These three functions are the complete public API. The implementation uses
one ordinary generic struct with one private compiler-owned
`__woozy_BoxCell[T]` handle and three private `std/box` operations. It adds no
keyword, public intrinsic, public option, or utility API.

- The single field is not exported. External field reads, external struct
  construction naming the field, and unknown names such as `box.len` are
  rejected with `E_PRIVATE_ACCESS` or `E_NAME_NOT_FOUND`.
- `__woozy_BoxCell[T]` is spellable only inside `std/box`. It is a distinct
  private type and is never accepted by Vec operations.
- There is no exported raw address, pointer, buffer, storage handle, length,
  capacity, push/pop/resize/clear, or any operation that can change the cell
  length.
- The canonical declaration is `std/box.Box`. Weak recognizes exactly that
  declaration and its private cell field.

## 2 Value and ownership semantics

- `Box[T]` is a value struct. Copying a `Box[T]` copies the private cell
  handle by the ordinary ARC rule, so all copies share one cell.
- `new` creates one cell and stores an ordinary copy of `value`.
- `get` returns a normal owned copy: scalar/bool/POD values are plain values;
  `Vec`, `string`, struct, enum, and nested `Box` values follow the existing
  logical-copy rule, not a deep copy.
- `set` copies the input into the cell and drops the previous value exactly
  once by the selected cell representation. No new public drop, retain, or
  lifetime mechanism is introduced.
- Assigning a `Box[T]` binding changes only which cell that binding references;
  it does not change another alias's cell. Mutating through any alias is
  observable through all aliases.
- A `Box[T]` value can outlive the lexical scope of the binding that created
  it; the private cell handle retains its cell under the existing ARC rules.

## 3 Native representation and IR

- The static element predicate is shared by construction, copy/drop, Weak, GC
  and get/set. `T` is compact only when it is non-empty, contains only source
  value types (scalars and recursively compact structs/enums), has no
  copy/drop/Weak/GC edge, and has ABI alignment at most 8.
- Compact `T`: one `LangHandle` (32 bytes, kind `box_cell`) plus inline payload
  at offset 32, one allocation. `new` lowers to `lang_box_cell_new_v1`,
  `get`/`set` are direct typed payload load/store. The cell uses the ordinary
  handle retain/release and the canonical Weak slot at offset 24. It is never
  registered with the cycle collector.
- Non-qualifying `T`: the existing one-element `Vec[T]` fallback with
  `lang_vec_new_v1`/`lang_vec_at_v1`/`lang_vec_set_v1`, real element
  copy/drop callbacks, ordinary Vec ARC and the Vec Weak slot at offset 72.
  Its cycle-collector edge classification keeps the original Vec rule: the
  fallback always reports a strong edge and is registered/traced
  conservatively; it does not recurse into the element type and stop at an
  active recursive type.
- No general Box get/set runtime helper is invented. The only private runtime
  symbol in generated IR is `lang_box_cell_new_v1` (plus the established
  handle/Weak/Vec symbols).

## 4 Acceptance coverage

- Native O0/O2: aliases, owned `get`, overwrite, original-binding scope,
  scalar/struct/enum/string/Vec elements, `defer`, typed `throws`, nested
  `Box`, and Mutex-guarded multi-thread mutation.
- Compact-only fixtures (`cleanup`, `compact-values`) must not create a
  LangVec. Mixed/fallback fixtures (`core`, `dropcount`, `managed-fallback`)
  must use the real Vec operations for their owning payloads.
- The Native backend rejects private field reads, private construction, and an
  unexported API name. No program is produced for those cases.
- Native observer evidence: every allocation is freed exactly once, compact
  cells allocate exactly one block, and the live Vec set returns to zero for
  the fallback path.
- Source Weak fixtures cover compact and fallback Box lifecycle: downgrade,
  alias mutation, upgrade, final strong release, Weak detach, and post-scope
  `None`.
- `recursive-gc` covers `enum Link { End; Next(value box.Box[Link]); }`: a
  member-owning fallback Box cycle is created, then 4096 allocations trigger
  collection. The original Weak must report `None` (exit 0) at both O0 and O2,
  with balanced allocation/Vec observer events. This is a pure fallback Box
  fixture: it must not contain `lang_box_cell_new_v1`.

## 5 Explicit limits

- Native cycle collection is not available in the current source tree. A
  Native `Box` cycle may remain allocated; this task does not assert reclaim
  and does not normalize a leak as a passing pipeline result.
- Source-level `Weak[T]` behavior is covered by `tests/native/weak_source`;
  this module itself defines no Weak API.
- Cross-thread safety is not added by `Box`. Programs must synchronize shared
  mutation themselves; the Native fixture uses `std/sync.Mutex`.
- The Wz selfhost emitter is not changed here. Its port is the same private
  type, three private operations, one predicate and the two cell
  representations.
- No arbitrary new utility API, extra manifest option, or root documentation
  change is part of this contract.
