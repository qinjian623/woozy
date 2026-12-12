# A SQLite reservation API

The [Woozy server](src/main.wz) uses `std/http_server` and shares the
[SQLite C binding](../sqlite/binding.json) with the transaction example.
The listener is local HTTP/1.1 on a kernel-assigned port. A reservation is
a single positive integer, enforced by a SQLite primary key. Each request
opens `reservations.sqlite3` in the process's working directory and uses a
bound parameter. The table is created on first use.

## Build and test

Use Linux x86_64 with the hosted Woozy runtime, Python 3 with sqlite3, a C
compiler, `ar`, `pkg-config` and SQLite development files. From the repository
root, choose a new output directory and run

```sh
python3 -B examples/database/run_http_tests.py --cli "$(command -v woozyc)" \
  --opt 2 --out build/reservations
```

The runner builds a private copy of the C adapter, compiles both services,
and tests the API directly and through the [reverse proxy](../../reverse_proxy/).
It restarts the server and verifies persistence, holds a separate SQLite write
lock to exercise contention and checks proxy failures against a loopback peer.
Tests use a temporary working directory. Omit `--out` to also remove the
binaries on exit. Use `--opt 0` for unoptimized builds.

## Run

Start the server in a fresh directory that will own its data.

```sh
mkdir build/reservations/data
(cd build/reservations/data && ../rest/program)
```

Use the port from the printed `LISTENING 127.0.0.1 PORT` line in another
terminal. The following example assumes port 41000.

```sh
base=http://127.0.0.1:41000
curl -i --data-binary '42' "$base/reservations"
curl -i "$base/reservations/42"
curl -i -X DELETE "$base/reservations/42"
```

| Request | Success | Other outcomes |
| --- | --- | --- |
| `POST /reservations` with body `42` | 201, `{"id":42}` and `Location: /reservations/42` | 409 if already reserved |
| `GET /reservations/42` | 200 and `{"id":42}` | 404 if missing |
| `DELETE /reservations/42` | 204, empty body | 404 if missing |

The body or path ID must be decimal text in the range 1 through 2147483647,
with no leading zeros, sign or whitespace. Invalid IDs return 400, unknown
routes 404 and unsupported methods 405 with `Allow`. Requests have an 8 KiB
header limit, at most 48 headers and a 64-byte body limit. A busy database
returns 503 and other database errors return 500.

This is a local example without authentication or TLS. Synchronous SQLite
operations run on the executor thread. A slow disk operation can delay
other requests. Stop the service with Ctrl-C. Running it again from the
same directory preserves the reservations.
