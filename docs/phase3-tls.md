# Phase 3: nonblocking TLS termination

This page records Phase 3. In [Phase 6 HTTP mode](phase6-performance.md), a completed TLS session can move between workers through exclusive dispatch; concurrent SSL calls remain prohibited. L4 retains worker-owned stream lifetime.

The data listener optionally terminates client TLS before the existing L4 or HTTP path. Without TLS paths, plaintext behavior remains the default. Upstream backend connections, health probes, and the admin listener keep their existing protocols. No rate limiter or Phase 4 work is included.

## Build and local certificates

OpenSSL 1.1.1 or newer is required at build and runtime. Debian/Ubuntu builds need `libssl-dev` and `openssl`; the Dockerfile installs these in the build stage and `libssl3` in the runtime stage. On macOS, install `openssl@3` with Homebrew. Make discovers the usual Homebrew installation directories without running Homebrew; `OPENSSL_PREFIX=/custom/prefix make test` overrides discovery. CMake uses `find_package(OpenSSL 1.1.1 REQUIRED)` and imported SSL/Crypto targets. Set `-DOPENSSL_ROOT_DIR=/custom/prefix` if necessary.

```bash
make test
bash tools/generate_cert.sh
```

The script writes `out/certs/server.crt` and `out/certs/server.key`, with SANs for `localhost`, `127.0.0.1`, and `::1`. It generates a seven-day RSA-2048/SHA-256 self-signed server certificate. The unencrypted key has mode 0600, temporary files are private, and existing destinations are not overwritten. An optional first argument selects a different output directory. `out/` and `*.key` are ignored by Git and Docker build context rules. The script does not install a certificate into any trust store.

With local backends running on ports 9091–9093:

```bash
./out/proxy --mode http --port 8443 --metrics-port 9443 \
  --tls-cert out/certs/server.crt --tls-key out/certs/server.key
curl --cacert out/certs/server.crt https://localhost:8443/
curl http://127.0.0.1:9443/metrics
# Use --mode l4 with the same certificate flags for TLS-wrapped opaque forwarding.
```

For the existing Docker demo:

```bash
bash tools/generate_cert.sh  # Run only if the files do not already exist.
TLS_UID=$(id -u) TLS_GID=$(id -g) \
  docker compose -f compose.yaml -f compose.tls.yaml up -d --build --wait --wait-timeout 240
curl --cacert out/certs/server.crt https://localhost:8080/headers
python3 tools/monitoring_smoke.py --http --tls-ca out/certs/server.crt
docker compose exec -T prometheus promtool check metrics < out/phase3-tls-metrics.prom
```

The TLS overlay defaults to HTTP mode; set `LB_MODE=l4` to wrap L4 instead. The container uses the supplied UID/GID so it can read the owner's mode-0600 private key from a read-only bind mount; this does not require making the key world-readable. The existing localhost-bound data port now requires HTTPS. Restore plaintext HTTP with `LB_MODE=http docker compose up -d proxy`, or plaintext L4 with `LB_MODE=l4 docker compose up -d proxy` (omit the overlay). The [HTTP dashboard](http://localhost:3000/d/tcp-lb-http) continues to show HTTP observations after decryption.

## Configuration

| Option | Default | Meaning |
| --- | --- | --- |
| `--tls-cert PATH` | unset | PEM leaf certificate followed by any intermediate certificates |
| `--tls-key PATH` | unset | Matching unencrypted PEM private key |
| `--tls-handshake-timeout-ms N` | 5000 | Absolute deadline for a worker's client handshake attempt |
| `--tls-shutdown-timeout-ms N` | 1000 | Deadline for writing a TLS close notification |

Both paths are required together. The context loads and checks the certificate/key before opening listeners. Missing, malformed, encrypted, unreadable, or mismatched keys fail startup; key loading never prompts for a password. Files are loaded once, so certificate rotation requires restarting the process. Clients remain responsible for trust, hostname, and certificate-validity verification.

The minimum protocol is TLS 1.2; TLS 1.2 and 1.3 are tested. Cipher selection follows OpenSSL's defaults. Compression and renegotiation are disabled. Session caching/tickets are disabled, and early application data is unsupported. HTTP mode negotiates only `http/1.1` when ALPN is offered and rejects an offer containing no supported protocol; clients without ALPN remain supported. L4 termination selects no application protocol. There is one certificate chain per listener, with no SNI certificate selection, mTLS, upstream TLS, or runtime reload.

## Readiness, buffering, and shutdown

`TlsContext` owns one startup-only SSL_CTX. Each worker owns a separate `TlsStream`/SSL and its two 16 KiB retry buffers; SSL objects are never shared between threads. The OpenSSL context remains alive until all workers have joined. Existing relaxed telemetry counters provide thread-safe metrics without adding application locks.

Accepted sockets stay nonblocking. Handshake, reads, writes, and close notification calls interpret both `SSL_ERROR_WANT_READ` and `SSL_ERROR_WANT_WRITE`, independent of the operation that produced them. Linux waits use epoll and macOS waits use poll. Absolute deadlines and short readiness waits observe cancellation without resetting the deadline for partial progress. Certificate/key file I/O occurs only at startup; TLS cryptographic work occurs in the bounded worker pool.

Writes retain the exact bytes, address, and length across retries, including partial TLS record writes. Reads use a stable retry buffer. The L4 TLS relay retains the existing bounded 64 KiB buffers per direction and services both upstream and downstream readiness. It retries a pending TLS write before another TLS read; a read that wants write readiness also completes before a new application write. OpenSSL-buffered plaintext is processed even if the socket produces no new kernel read event. HTTP continues using its existing bounded message buffers and serial pipelining.

In L4 mode, a received `close_notify` becomes upstream EOF only after decrypted bytes drain. Upstream EOF produces a TLS `close_notify` only after downstream plaintext drains. Sending that notification closes the writing direction while the receiving direction can finish. Unexpected TCP EOF is a TLS truncation/error, not clean EOF. Fatal TLS failures do not trigger further SSL I/O. Best-effort teardown skips unfinished application I/O rather than violating OpenSSL retry rules, and it never performs network operations from an SSL destructor. Process cancellation closes descriptors after workers return.

The worker-per-client model remains: a stalled handshake consumes a worker until its deadline. Queue wait precedes the handshake deadline and is excluded from the histogram. Admin monitoring runs independently; this phase does not add a shared reactor, admission rate limiter, or a high-connection-count performance claim.

## Handshake metrics

These families appear only when TLS is configured. No SNI, cipher string, certificate path, client address, or request ID becomes a metric label.

| Family | Meaning |
| --- | --- |
| `tls_lb_active_handshakes` | Workers currently setting up a TLS client connection |
| `tls_lb_handshakes_total{status}` | Attempts with `success`, `error`, `timeout`, or `cancelled` outcomes |
| `tls_lb_handshake_duration_seconds` | All attempt lifetimes, including failures/timeouts/cancellation; excludes queue wait |

The duration histogram uses the existing fine buckets starting at 50 microseconds. These are handshake measurements, separate from TCP session lifetime and HTTP request duration/count. TCP session lifetime includes handshake and teardown; HTTP timing starts with decrypted request bytes. Handshake failures do not fabricate HTTP request observations. Byte counters measure application plaintext forwarded by the proxy, excluding TLS framing and handshake bytes. Scrapes have the same approximate multi-counter consistency as earlier phases.

```promql
sum by(status)(rate(tls_lb_handshakes_total[1m]))
tls_lb_active_handshakes
histogram_quantile(0.99,sum by(le)(rate(tls_lb_handshake_duration_seconds_bucket[1m])))
```

## Required checks

```bash
make test
docker build --target sanitize-test --output=type=cacheonly .
# Or build the sanitizer configuration directly:
cmake -S . -B out/sanitize -DCMAKE_BUILD_TYPE=Debug -DTCP_LB_ENABLE_SANITIZERS=ON
cmake --build out/sanitize -j2
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir out/sanitize --output-on-failure
```

The suite preserves 16 L4 and 22 HTTP integration tests and parser cases with 10,000 seeded malformed-input trials. Twelve TLS integration tests add certificate/SAN verification, key permissions/no-overwrite, startup failures, TLS versions and ALPN, fragmented handshake flights, coalesced handshake/application bytes, pipelining/chunked bodies/IDs/pooling, binary forwarding, TLS half-close draining, timeout/admin responsiveness, truncation, concurrency, and cancellation. A C++ socketpair fixture deterministically forces handshake WANT_READ/WANT_WRITE and write backpressure with small socket buffers and a long test chain, checking retry-byte integrity, buffered plaintext, and close notifications in TLS 1.2 and 1.3.

On macOS set `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`; LeakSanitizer is not supported on that platform. Linux runs use `detect_leaks=1`.

Strict warnings apply to all targets. The CMake sanitizer option instruments the proxy core and both exception/TLS fixtures. OpenSSL is linked as the system dependency. CI runs the extended suites and a verified-certificate TLS container smoke check; local observations are recorded in [validation status](validation.md). No throughput benchmark is part of Phase 3.

Implementation references: [OpenSSL nonblocking I/O guide](https://docs.openssl.org/3.5/man7/ossl-guide-tls-client-non-block/), [write retry contract](https://docs.openssl.org/3.0/man3/SSL_write/), and [shutdown semantics](https://docs.openssl.org/3.0/man3/SSL_shutdown/).
