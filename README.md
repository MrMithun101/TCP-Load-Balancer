# TCP Load Balancer

A C++17 reverse proxy built to study connection ownership, bounded concurrency,
protocol correctness, and measurable failure recovery. It supports opaque L4 TCP
forwarding and HTTP/1.1 routing, optional nonblocking OpenSSL TLS termination,
per-peer HTTP rate limiting, active/passive backend health, and Prometheus/Grafana
observability. Linux uses epoll for data I/O; macOS provides a poll fallback.

The implementation and local Docker/kind experiments are working. It is a systems
portfolio project with explicit [limitations](#limitations), not a production
availability claim. Start with this README; [DESIGN.md](DESIGN.md) explains the
ownership rules, decisions, failure policy, and remaining engineering work.

## Architecture and execution model

```text
Clients (plaintext or optional frontend TLS)
                    |
              Data listener :8080
                    |
        +-----------+--------------------+
        | L4 mode                        | HTTP/1.1 mode
        v                                v
  Bounded task queue              Readiness dispatcher
        |                         parked / ready / running
  Fixed worker pool               |                  ^
  one worker per stream           v                  |
        |                     Fixed worker pool -----+
        |                     handshake or one exchange
        |                         |
        |                    route + rate admission
        |                    exclusive upstream pool
        +-------------------------+
                    |
        Routing reservations + backend health
                    |
              Backend servers

Health thread: TCP connect (L4) / GET /healthz (HTTP), plus passive ejection
Admin thread: :9090 /metrics, /healthz, /readyz -> Prometheus -> Grafana
HTTP log thread: bounded best-effort request records -> stdout
```

L4 workers own a client/backend socket pair for the stream's lifetime. Both
sockets are nonblocking, with 64 KiB buffers in each direction. Partial writes
apply backpressure. An EOF half-closes the opposite write direction only after
buffered bytes drain; traffic in the other direction can continue. Established
streams are never replayed or migrated.

HTTP uses a shared readiness dispatcher to keep complete idle connections outside
the workers. A worker handles a TLS handshake or one request/response exchange,
then returns exclusive session ownership. Buffered pipeline or TLS bytes schedule
another turn; otherwise the connection parks. Linux uses one-shot epoll events;
macOS uses poll. This is a hybrid design: partial requests, handshakes, upstream
I/O, and response writes can still occupy workers until their deadlines.

Round-robin and least-connections choose only healthy route candidates. Selection
and reservation share a mutex so simultaneous least-connections decisions see
pending reservations. HTTP selects per request; L4 selects per new stream.

## Run locally

Requires Docker with Compose v2; experiment scripts also require Python 3.9+.
Ports are bound to localhost. The default mode is L4.

```bash
docker compose up -d --build --wait --wait-timeout 180
curl http://127.0.0.1:8080/
curl http://127.0.0.1:9090/readyz
curl http://127.0.0.1:9090/metrics
python3 tools/compose_smoke.py
```

The fault script stops one backend, checks survivors, restarts it, verifies
recovery and Prometheus ingestion, and writes `benchmarks/container-fault.json`.
It attempts recovery on failure too. Demo backends use Python's standard library.

| Local endpoint | Purpose |
| --- | --- |
| [localhost:8080](http://localhost:8080/) | Data traffic; becomes HTTPS with the TLS overlay |
| [localhost:9090/healthz](http://localhost:9090/healthz) | Admin liveness; independent of backend availability |
| [localhost:9090/readyz](http://localhost:9090/readyz) | Ready only with at least one eligible healthy backend |
| [localhost:9095](http://localhost:9095/) | Prometheus |
| [L4 dashboard](http://localhost:3000/d/tcp-lb-l4) / [HTTP dashboard](http://localhost:3000/d/tcp-lb-http) | Grafana, anonymous read-only local viewer |

Enable HTTP routing, keep-alive, request metrics, and per-IP quotas:

```bash
LB_MODE=http LB_RATE_RPS=5 LB_RATE_BURST=10 \
  docker compose up -d --wait --wait-timeout 180 proxy
curl -H 'X-Request-ID: demo-1' http://127.0.0.1:8080/headers
curl --data-binary 'hello' http://127.0.0.1:8080/echo
```

Rate limiting is disabled by default (`LB_RATE_RPS=0`). A quota is shared across
workers in one process and keyed by the actual IPv4 socket peer. It is not shared
across replicas. Excess HTTP requests receive 429, `Retry-After`, and a request ID;
L4 has no HTTP request limiter.

The HTTPS example also requires the host OpenSSL CLI. Generate a certificate
once in an unused directory:

```bash
bash tools/generate_cert.sh out/certs
TLS_UID=$(id -u) TLS_GID=$(id -g) LB_MODE=http \
  docker compose -f compose.yaml -f compose.tls.yaml up -d --wait --wait-timeout 180 proxy
curl --cacert out/certs/server.crt https://localhost:8080/headers
```

The generator refuses to overwrite existing files. It creates a seven-day
self-signed localhost certificate and mode-0600 key; it changes no trust store.
The overlay defaults to HTTP mode; `LB_MODE=l4` enables TLS-terminated opaque
forwarding. Admin and upstream connections remain plaintext. Certificates load
at startup, so rotation requires a restart. [TLS configuration](docs/phase3-tls.md).

Restore plaintext L4 using only the base file, or stop the demo:

```bash
LB_MODE=l4 LB_RATE_RPS=0 docker compose up -d --wait --wait-timeout 180 proxy
docker compose down
```

Prometheus and Grafana volumes persist across `down`. Removing them with `down -v`
deletes monitoring history. The anonymous Grafana/admin configuration is for a
local demo; do not expose those ports to an untrusted network.

## Native build and configuration

Requires a C++17 compiler, Make or CMake 3.16+, OpenSSL 1.1.1+ development files,
and Python 3.9+ for tests. Install `libssl-dev openssl` on Debian/Ubuntu or
`openssl@3` through Homebrew. Make discovers usual Homebrew prefixes; set
`OPENSSL_PREFIX` for another location. CMake accepts `OPENSSL_ROOT_DIR`.

```bash
make
make test
```

For manual operation, start these backends in three terminals:

```bash
python3 tools/backend.py --port 9091 --id backend-1
python3 tools/backend.py --port 9092 --id backend-2
python3 tools/backend.py --port 9093 --id backend-3
```

Then start the proxy in a fourth terminal. Route indexes are zero-based:

```bash
./out/proxy --mode http --strategy least-conn \
  --workers 32 --max-queue 128 \
  --backends 127.0.0.1:9091,127.0.0.1:9092,127.0.0.1:9093 \
  --route 'example.test,/api/,1' --route '*,/,0,1,2'
```

In another terminal, send traffic or inspect options (`--help` exits without
opening listeners):

```bash
curl -H 'Host: example.test' http://127.0.0.1:8080/api/test
./out/proxy --help
```

Exact Host rules outrank wildcard rules, then the longest matching prefix wins.
No matching configured rule returns 404. With no rules, all backends are eligible.
See [configuration defaults and bounds](DESIGN.md#configuration-and-resource-bounds)
and the [HTTP guide](docs/phase2-http.md) for framing, limits and timeouts.

## Failure policy and observability

Backends start unavailable until an active probe succeeds. HTTP probes require a
fully framed 2xx response; L4 probes only establish a TCP connection. Application
failures can eject a backend after a configurable streak. Capped exponential
cooldown precedes probe-based readmission; generation checks discard stale
outcomes and invalidate idle upstream connections.

HTTP permits at most one attempt on a different eligible backend after the first.
A failed fresh connect before writing can fall back for any method. After writing
starts, only a body-free, trailer-free GET/HEAD can retry a qualifying transport
failure before any upstream response is delivered. Both attempts share one
absolute backend deadline, quota charge, request ID, and logical request record.
Complete 5xx and malformed responses are not retried. This is not an exactly-once
application guarantee. [Full failover policy](docs/phase5-failover.md).

| Metric family | What it measures |
| --- | --- |
| `tcp_lb_*` | Accepted connections, occupied workers, ready/queued work, forwarded bytes and backend health; transport session outcomes are not HTTP status codes |
| `http_lb_*` | Parsed request outcomes/durations, parked clients, upstream attempts/retries and quota decisions; absent in L4 mode |
| `tls_lb_*` | Handshake outcomes and durations; present only with frontend TLS |

HTTP status counters describe a selected final response; delivery can still abort.
Request duration starts when a worker observes request bytes, excluding idle and
preceding dispatch-queue wait. Client-side latency includes that wait. TLS timings
exclude queue wait; byte counters count forwarded application plaintext, not TLS
records. Probe traffic is excluded from HTTP application request/attempt counts.

Relaxed atomic counters keep telemetry off routing locks. Scrapes copy routing
state under its mutex and format afterward. Counters/histograms are approximate
concurrent observations, not a transactionally consistent snapshot. Host, path,
peer IP, and request ID never become metric labels. [Metric semantics](DESIGN.md#metrics-and-logs).

## Measured benchmarks and the scheduling fix

The recorded Phase 6 workload uses an Apple M1 (8 logical CPUs, 8 GiB RAM) and a
Linux arm64 Docker VM. Candidate, wrk, and NGINX origins share four pinned virtual
CPUs, a four-CPU quota, and 1536 MiB. Requests are plaintext HTTP/1.1 GETs with
64-byte replies; TLS and rate limiting are disabled. Each cell is the mean of
three 30-second trials after five-second warmup, with candidate order rotated.
NGINX has four workers and the same 24 total cached idle upstream slots.

| Requested connections | Phase 5 non-error RPS | Phase 6 non-error RPS | NGINX non-error RPS | Phase 6 p50 / p99 ms |
| ---: | ---: | ---: | ---: | ---: |
| 100 | 121,101 | 144,040 | 136,457 | 0.613 / 2.965 |
| 1,000 | 112,719 | 133,045 | 95,612 | 6.638 / 26.863 |
| 10,000 | 96,705 | 81,083 | 55,331 | 106.115 / 288.164 |

Latency values are medians of per-run percentiles, not pooled percentiles. Full
[results, CPU/RSS, errors and raw evidence](bench/RESULTS.md) retain all trials.
The fixed proxy/NGINX 100-client cells each recorded 31 wrk timeout events across
three runs; the primary table is not a zero-failure claim.

The earlier design let 32 idle keep-alive clients occupy all 32 workers. A separate
held-idle progress test established 10,000 connections: only 32 received a reply
before the fix, versus all 10,000 afterward. The fixed proxy then answered a new
control request in 4.205 ms. That is a finite progress test, not 10,000 simultaneous
upstream requests. RPS rose at 100/1,000 clients but fell at 10,000. A serviceable
32-client control exposed handoff overhead; a larger-cache NGINX control reached
85,710 RPS at 10,000 clients. These results do not establish a universal NGINX win
or production capacity. Baseline latency samples omit clients left waiting.

Recorded reproduction commands (choose an unused label for a new run):

```bash
python3 bench/build.py --ref e6dafa06914110517c60fbd1055a6bb34cf08243 --tag tcp-lb-bench:before
python3 bench/build.py --tag tcp-lb-bench:after
docker compose stop
python3 bench/compare.py --label my-comparison --connections 100 1000 10000 --repeats 3 --duration 30 --warmup 5
python3 bench/summary.py bench/results/my-comparison --json bench/results/my-summary.json
```

The current-tree build reproduces the harness, not an immutable historical ELF;
record its source/image hashes and do not relabel new numbers as Phase 6 results.
[The benchmark guide](bench/README.md) includes profiling, controls and demo
restoration. Old Python-workload artifacts and the unverified historical ~9,600
RPS statement are excluded from this table.

## Kubernetes and AWS

[The Kubernetes guide](k8s/README.md) provides Kustomize manifests with two proxy
replicas, stable backend Services, admin-port health probes, TLS Secrets and
per-Pod Prometheus scraping. With Docker API 1.48+, kubectl and kind v0.33.0:

```bash
python3 k8s/kind-test.py --output out/kind-test
```

Use a new output directory per run. The runner creates a dedicated single-node
kind cluster and kubeconfig, injects backend/probe failures, verifies 13 checks,
and deletes its cluster. No cloud account is needed. Quotas remain per replica;
single-node kind does not validate cross-node HA or full connection draining.

[The AWS runbook](docs/aws-deployment.md) covers the separate Terraform/EC2 path:
one proxy and two backend instances, release packaging, scoped IAM/OIDC and
cleanup. Those resources are billable. Live AWS deployment is unverified; this
repository does not claim an always-free hosted deployment.

## Checks and validation

```bash
cmake -S . -B out/cmake -DCMAKE_BUILD_TYPE=Release
cmake --build out/cmake -j2
ctest --test-dir out/cmake --output-on-failure

cmake -S . -B out/sanitize -DCMAKE_BUILD_TYPE=Debug -DTCP_LB_ENABLE_SANITIZERS=ON
cmake --build out/sanitize -j2
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir out/sanitize --output-on-failure
```

Use `detect_leaks=0` on macOS; LeakSanitizer is unavailable there. Every C++ target
uses `-Wall -Wextra -Wpedantic -Werror`. Docker provides the same Linux checks:

```bash
docker build --target sanitize-test --output=type=cacheonly .
```

The regression suite schedules 90 socket cases plus parser/limiter/health unit
coverage and a TLS readiness fixture. macOS skips the second-source-IP socket
case when its loopback alias is unavailable. CI also checks Compose, Grafana,
Terraform and kind. [Validation status](docs/validation.md) distinguishes local
passes from hosted CI failures; a CI workflow's presence does not mean every run
is green. No new performance measurements are claimed by the documentation phase.

## Limitations

- Client HTTP/1.1 requests and HTTP/1.0/1.1 upstream replies are fully buffered
  within configured limits. Pipelining is
  serial. There is no HTTP/2, HTTP/3, CONNECT, WebSocket/101 upgrade, or streaming
  response support. Connection-bound backend authentication is unsupported.
- Idle HTTP connections can park, but active parsing, handshakes, backend work and
  writes remain worker bounded. L4 uses one worker per stream. Default HTTP
  admission is only `32 + 128 = 160` clients; the 10,000-client benchmark raises it.
- IPv4 endpoints and startup-only DNS are supported. There is no dynamic service
  discovery, runtime configuration reload, or health quorum. Recreated Kubernetes
  Service IPs require a proxy restart; backend Pod replacement behind a stable
  Service works.
- TLS has one startup-loaded certificate chain, without SNI certificate selection,
  mTLS, upstream TLS, automatic renewal, session resumption or early data.
- Per-IP quotas are per process and can group clients behind NAT/SNAT. Shard-local
  capacity may reject a new peer while another shard has space. Retry safety
  depends on application GET/HEAD semantics and is not a general replay guarantee.
- SIGTERM cancels active work; there is no full connection draining. The Kubernetes
  preStop sleep only gives endpoint changes time to propagate. AWS has a single
  proxy; Kubernetes tests use one node. Neither demonstrates production HA.
- Logs are bounded and best-effort, metric snapshots are approximate, Kubernetes
  Prometheus storage is disposable, and admin/upstream traffic is plaintext.
  This repository supplies no public-service authentication or network isolation
  guarantee; review deployment controls before exposing it.

## Further reading

- [Design, invariants and trade-offs](DESIGN.md)
- [HTTP framing/routing](docs/phase2-http.md), [TLS](docs/phase3-tls.md),
  [rate limiting](docs/phase4-rate-limiting.md), [failover](docs/phase5-failover.md)
- [Observability](docs/phase1-observability.md), [dispatcher/performance design](docs/phase6-performance.md)
- [Benchmark methodology and evidence](bench/README.md), [Kubernetes operations](k8s/README.md),
  [AWS operations](docs/aws-deployment.md), [validation history](docs/validation.md)
