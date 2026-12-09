# std/async structured-concurrency combinators

`stdlib/async/combinators.wz` adds three combinators to the `std/async` module
(package `asynclib`) without touching `stdlib/async/async.wz`. They are built
only from the runtime scope primitives that `gather` already uses:

- `__woozy_async_scope_begin(group)`
- `__woozy_async_scope_add(group, member)`
- `__woozy_async_scope_activate(member)` (kind-aware, idempotent activation)
- `__woozy_async_scope_wait()` (completion notification for the running group)
- `__woozy_async_task_status(member)`

No new `SystemOperation`, runtime edit or keyword is involved.

```wz
pub enum RaceOutcome[T,E] { Won(index usize, value T); Failed(index usize, error E); Empty; }
pub enum TimeoutOutcome[T,E] { Completed(value T); Failed(error E); TimedOut; }
pub enum Settled[T,E] { Ok(value T); Err(error E); Cancelled; }

pub func race[T,E](tasks Vec[Task[T,E]]) Task[RaceOutcome[T,E],Unit]
pub func timeout[T,E](task Task[T,E], milliseconds i64) Task[TimeoutOutcome[T,E],Unit]
pub func all_settled[T,E](tasks Vec[Task[T,E]]) Task[Vec[Settled[T,E]],Unit]
```

Every combinator is a normal function, not an async declaration, so it
snapshots its input handles and enrolls every member in the returned group Task
**before** the handle can be cancelled. The body activates members, waits on a
runtime completion notification (never on a periodic `sleep(1)` status scan),
and drains every member to a terminal state before it returns. That drain is
what guarantees a losing or cancelled sibling has already run its `defer`
cleanup when the caller observes the outcome.

## Contract

### `race`

- The input `Vec` is snapshotted synchronously; clearing or replacing the
  caller's `Vec` after the call cannot change which Tasks are raced.
- The first member to reach Done or Error wins and its input index is reported.
  The lowest input index wins a same-tick tie because the status scan ascends.
- An already-terminal winner (Done or Error) cancels the still-pending siblings
  instead of activating work whose result cannot be observed, then drains them
  before returning.
- Otherwise all pending members are activated and the body waits on the scope
  notification. On the first Done/Error it cancels every unfinished sibling and
  keeps draining until all members are terminal, so sibling cleanup finishes
  before `race` returns.
- When every member ends Cancelled and none settled, the first cancelled member
  is awaited so the cancellation propagates to the caller of `race`.
- An empty batch returns `RaceOutcome.Empty`.
- Cancelling the returned Task cancels and drains every enrolled member, then
  propagates cancellation.

### `timeout`

- Creates `timer = sleep(milliseconds)` (`milliseconds < 0` is clamped to `0`)
  and enrolls both the member and the timer in the returned Task's scope.
- If the member is already Done or Error on entry it wins regardless of the
  budget; the timer is cancelled and drained. If it is already Cancelled, the
  timer is drained and cancellation is propagated.
- If the member is still pending and `milliseconds <= 0`, both handles are
  cancelled and drained. A member that settled Done/Error during that drain is
  reported as `Completed`/`Failed`; otherwise the result is `TimedOut`.
- Otherwise both members are activated. The member is checked before the timer,
  so a member that settles in the same notification tick as an expiring
  deadline wins. A member that settles first cancels and drains the timer;
  an expiring timer cancels the member, drains it, and reports
  `Completed`/`Failed` if it settled during cancellation, else `TimedOut`.
- A member cancellation before the deadline cancels the timer, drains it and
  propagates cancellation.

### `all_settled`

- Snapshots and enrolls the input handles like the other combinators.
- Activates every pending member and never cancels a sibling because one member
  failed or was cancelled. It drains all members and returns one `Settled` slot
  per input position in the original order: `Ok`, `Err` or `Cancelled`.
- Already-terminal members are recorded before anything is activated.
- Duplicate handles and an empty batch work (`Ok([])` equivalent is an empty
  vector); every slot is filled exactly once.

## Runtime semantics this relies on

The scope primitives are the ones documented for `std/async` `gather`, see
`tests/stdlib_task_group/README.md`. In short: each completion bumps the group
generation and wakes the linked notification leaf under the executor lock, so a
completion that lands between the status scan and the wait is not lost. The
group stays pending until its own frame and every member frame finish their
cancel exit plans, and a group cancelled while never started is marked terminal
without resuming its frame. Dropping the last source handle of an unstarted,
uncancelled group does not cancel its members.

`Unit` values work for all three combinators, and a `Task` may be enrolled in
several groups or appear twice in one group; each enrollment is one runtime edge
with exactly one completion decrement.

## Tests

`run_tests.py` creates an isolated compiler prefix from the candidate compiler,
replaces its stdlib with this checkout's stdlib, checks the new sources with
`woozyc check --syntax-only`, and builds every fixture at O0 and O2. Each binary
is executed `--repeat` times (default 3) with a run timeout, so a hang or a
tick-dependent outcome fails the run.

```bash
python3 -B tests/stdlib_async_combinators/run_tests.py \
  --compiler /path/to/woozyc \
  --out /tmp/stdlib_async_combinators-evidence \
  --stage-dir /tmp/stdlib_async_combinators-stage
```

Each fixture is built with:

```bash
<stage>/bin/woozyc build --project <fixture>/lang.toml \
  --backend native --opt <0|2> --out-dir <evidence>/builds/<case>_O<opt>
```

and executed at `<evidence>/builds/<case>_O<opt>/program`.

Coverage:

- `race`: fast member wins over a slow one regardless of input order; the
  losing sibling's defer cleanup runs before `race` returns; a typed error wins
  and cancels-and-drains siblings; an empty batch returns `Empty`; cancelling
  the race Task cancels and drains all enrolled members; an already-completed
  member wins immediately while a pending sibling is cancelled without being
  activated; the lowest index wins a same-tick tie; an all-cancelled batch
  propagates cancellation.
- `timeout`: the member completes before the deadline; the deadline expires and
  the cancelled member's defer cleanup is observed before `TimedOut`; a typed
  error is propagated as `Failed`; an already-completed member with a zero
  budget reports `Completed`; a still-pending member with a zero budget reports
  `TimedOut` and is finished; an already-cancelled member propagates
  cancellation; cancelling the timeout Task itself cancels and drains the
  enrolled member and timer.
- `all_settled`: mixed Ok, Err and pre-cancelled members keep input order and a
  typed error does not cancel a slow successful sibling.

Linux x86_64 is the executed target. Darwin arm64 remains `not_run` here:
execution needs a Darwin host and the Linux bundle has no `ld64.lld`.
