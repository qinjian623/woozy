# Loopback reverse proxy

This [Woozy program](src/main.wz) forwards reservation requests to the
[SQLite API](../database/rest/) using the asynchronous handler in
`std/http_server`, nonblocking `std/net` sockets and the `std/http` codec.

Run the API's [build and test commands](../database/rest/README.md#build-and-test)
and start the API. In a separate terminal, give the proxy its upstream
port. For example, if the API announced port 41000, run

```sh
build/reservations/proxy/program 41000
```

The proxy prints its own `LISTENING 127.0.0.1 PORT` line. Use that second
port for the client commands. For example, with proxy port 42000, run

```sh
curl -i --data-binary '42' http://127.0.0.1:42000/reservations
curl -i http://127.0.0.1:42000/reservations/42
curl -i -X DELETE http://127.0.0.1:42000/reservations/42
```

Both directions stay on IPv4 loopback. The program requires exactly one
port from 1 to 65535. To compile just the proxy, run
`woozyc build --project examples/reverse_proxy/lang.toml --opt 2 --out-dir build/proxy`.

## What crosses the proxy

- The upstream address is fixed at startup. The proxy accepts GET, POST
  and DELETE on `/reservations` and paths under it, with up to 64 body
  bytes. Unknown routes return 404 and unsupported methods return 405.
- Each request opens a new upstream connection. The handler sends a new
  Host value, requests `Connection: close` and lets the codec frame the
  body. Client headers are discarded.
- The handler buffers up to 72 KiB through EOF and accepts a response with
  up to 8 KiB of headers and 64 KiB of body. It passes through the status,
  body and selected headers (`Content-Type`, `Allow` and `Location`), excluding
  headers named by `Connection`. The server handles client-side framing.
- Connection errors, malformed or truncated replies and oversized replies
  produce 502. The two-second deadline covers connect, send and receive.
  A timeout cancels the exchange and returns 504. The proxy never retries
  writes. A timed-out reservation may have been committed, so check its
  ID with GET before retrying.

This local example has no TLS, streaming, HTTP upgrades or connection pool.
It expects the upstream to honor connection close and send a single final
response. Stop the process with Ctrl-C.
