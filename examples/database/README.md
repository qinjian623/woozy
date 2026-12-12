# SQLite and PostgreSQL from Woozy

Both Linux x86_64 projects use [C bindings](../../docs/FFI.md) and the
hosted runtime. Each project has its own binding JSON, C adapter and Woozy
entry point. The adapters keep SQL text and C output pointers in C. Woozy
passes integer parameters, checks results and owns the database handles.

## Run

Install a C compiler, `ar`, `pkg-config` and SQLite development files.
PostgreSQL needs the libpq development files. To run the query, also install
`postgres` and `initdb` and use a non-root account.

From the repository root, run

```sh
python3 -B examples/database/run_tests.py --cli "$(command -v woozyc)"
```

The runner copies each project into a private temporary directory, builds
its C adapter into `lib/`, then runs ordinary `woozyc build` and executes
the resulting programs at both `--opt 0` and `--opt 2`.

Without libpq it reports the PostgreSQL tests as skipped. With libpq alone
it checks the connection failure case. Use `--require-postgres` to fail if
the live query cannot run. To select a server installation, pass
`--postgres-bin /path/to/bin` with the directory containing both executables.
This also requires the query to run.

## Checks

- [SQLite](sqlite/src/main.wz) opens `:memory:`, creates a table, starts a
  transaction and binds an integer to a prepared insert. It checks that a
  duplicate key fails, queries a present and an absent key, rolls back and
  verifies the row disappeared. The statement release function calls
  `sqlite3_finalize`. After the connection leaves scope the example checks
  that `sqlite3_close` returned success. The saved close status is only for
  this single-connection example.
- [PostgreSQL](postgresql/src/main.wz) links libpq and expects exit code 11
  with no server. The runner then creates a fresh cluster with TCP disabled.
  Its Unix socket and local trust authentication are confined to the private
  test directory. The adapter calls `PQexecParams` with separate values
  19 and 23. Woozy checks the single returned field and reads its two bytes
  while the result is still alive. The release functions are `PQclear`
  and `PQfinish`. The runner stops the server and removes its data.

The examples use synchronous calls. A database call on the async executor
thread blocks other tasks on that executor until the call returns.

For a persistent SQLite database, see the [reservation HTTP API](rest/)
and its [loopback reverse proxy](../reverse_proxy/). Their test runner uses
a temporary database, including across a server restart.
