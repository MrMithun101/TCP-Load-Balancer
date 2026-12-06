# Phase 1: L4 observability and exception safety

Scope: retain C++17, the existing per-session Linux epoll forwarding path, both routing strategies, and all L4 behavior. Add transport observability and a local Grafana demo. HTTP proxying, TLS, rate limiting, failover-policy changes, profiling, and Kubernetes remain later phases.

## What the metrics mean

The admin port stays at **9090** by default for compatibility; `--metrics-port` and `--metrics-bind` configure it independently of the client listener. `/metrics` is Prometheus text exposition written by this project, `/healthz` reports the admin service is responding, and `/readyz` requires a reachable eligible backend.

| Family | Unit / interpretation |
| --- | --- |
| `tcp_lb_connections_total` | Accepted client connections, including connections later rejected by queue admission |
| `tcp_lb_active_connections` | Workers connecting/forwarding a TCP session |
| `tcp_lb_queued_connections` | Accepted clients awaiting admission/dispatch; may briefly include admission in progress |
| `tcp_lb_sessions_total{backend,status}` | Finished worker sessions; configured backend labels plus `none`, and six fixed transport outcomes |
| `tcp_lb_session_duration_seconds` | Time from worker session start through backend connect/forwarding termination, including errors, idle deadlines and shutdown; excludes queue time |
| `tcp_lb_backend_connect_seconds` | Application TCP connect attempts, including unsuccessful and exceptional attempts; health probes excluded |
| `tcp_lb_bytes_upstream_total`, `tcp_lb_bytes_downstream_total` | Payload bytes accepted by successful sends to the backend/client; updated during open sessions, not TCP/IP wire bytes |
| `tcp_lb_backend_up{backend}` | TCP probe reachability or passive connect-failure state |
| `tcp_lb_backend_health_check_failures_total{backend}` | Every failed active TCP connect probe, including failures while already down |
| `tcp_lb_background_errors_total` | Unexpected admin/health service exceptions, which initiate process shutdown |
| `tcp_lb_rate_limited_total` | Constant-zero placeholder until Phase 4; no enforcement exists |

Session statuses are `completed`, `error`, `idle_timeout`, `shutdown`, `no_backend`, and `internal_error`. `completed` means a TCP stream completed normally, including a valid zero-byte session; it does not assert an application request succeeded. `none` attributes sessions with no reachable eligible backend or failure before selection. A thrown connect setup error is attributed to the selected backend. Rejected queued clients never start a worker session and have their own counter. Accepted clients discarded during shutdown before worker dispatch also have no session observation.

**There are no HTTP request counters, HTTP status labels, request-duration histograms, or HTTP RPS panels.** Those require the Phase 2 parser. A TCP connection may contain zero, one, or many application requests. Arbitrary TCP payloads remain opaque. Existing external HTTP benchmark reports keep their distinct HTTP workload interpretation.

## Counter and histogram design

`Counter` wraps an unsigned 64-bit atomic using `memory_order_relaxed` for reads, increments, and gauge decrements. Metrics need atomic numeric updates but do not publish application state or synchronize socket lifetimes. Routing uses its mutex, the queue uses its mutex/condition variable, and teardown joins threads. Relaxed statistics therefore require no stronger ordering. The counters are shared rather than allocated per worker: their storage and lifetime are simple and fixed, and backend cardinality is bounded at startup. Cache contention at high throughput is a tradeoff to measure in Phase 6, not an unmeasured claim of scalability.

No allocation, routing lock, or string formatting occurs during counter updates. Each successful forwarding send increments the corresponding byte counter. Histogram observation computes the bin, performs one atomic bin increment and one atomic integer-nanosecond sum update. Bins are disjoint internally, with bounds from 1ms to 300s plus infinity; scrapes accumulate bins into Prometheus cumulative buckets. `_count` and `+Inf` are derived from the same local accumulation and always match within a scrape. Count buckets remain monotonic even during updates.

A scrape is an approximate view: families, bins, and sums are loaded independently rather than as one transactional snapshot. Cross-family totals or histogram sums can reflect slightly different instants under concurrent traffic. Values reset on restart. Session lifetime is observed only when a worker session finishes; byte counters remain live. Quantiles are bucket estimates and are undefined until the selected rate window has observations.

The admin service preallocates its client/event vectors for 64 clients, accepts bounded 4 KiB headers, and uses fixed 500ms read and 500ms response deadlines. Client recv/send calls are nonblocking and driven by readiness. A short routing lock copies only backend health and occupancy into an already-allocated snapshot; labels, histogram aggregation, and exposition formatting happen outside that lock. Health-transition logging likewise happens outside it. The admin loop uses portable poll over this small bounded set; Linux data forwarding continues using epoll.

## Exception and shutdown policy

Backend reservations have a scope guard immediately after selection. Connect setup exceptions, forwarding exceptions, normal EOF, timeouts, and retries all release the reservation exactly once. A separate scope guard records the final session status/duration, and a worker activity guard releases occupancy. These callbacks perform no allocation. Queue admission exceptions undo the queued count before propagating.

Unexpected exceptions from either background service are caught at its thread entry, logged, counted, and converted to a stop flag. Main stops accepting, active forwarding observes cancellation, all service and worker threads are joined, and the process returns a nonzero error. Thread-start failures also stop and join threads already launched. Service callbacks are captured by value so they remain alive during unwinding. Socket RAII closes descriptors on each path. Shutdown is bounded cancellation rather than a graceful application-level drain.

The test-only connector fixture injects a connect exception after reservation, then allows later requests to succeed. A second mode throws inside the health thread to verify orderly nonzero exit instead of `std::terminate`. No production CLI fault switches or environment hooks were added.

## Local dashboard

```bash
docker compose up -d --build --wait --wait-timeout 240
python3 tools/compose_smoke.py --output out/phase1-container-fault.json
python3 tools/monitoring_smoke.py
docker compose exec -T prometheus promtool check config /etc/prometheus/prometheus.yml
docker compose exec -T prometheus promtool check metrics < out/phase1-metrics.prom
```

Open [Grafana](http://localhost:3000/d/tcp-lb-l4). File provisioning installs a fixed Prometheus datasource and read-only dashboard: accepted TCP connections/s, TCP session p50/p95/p99 lifetime, connect latency, active/queued connections, backend reachability, failed-session fraction, live byte throughput, health failures, queue rejections, and the rate-limiter placeholder. HTTP semantics are explicitly excluded in titles/descriptions.

Anonymous Viewer access and port 3000 are bound to localhost for this demo. No external Grafana account, image-rendering plugin, C++ metrics client, or new application library is required. The existing AWS deployment configuration is unchanged by this local dashboard addition.

## Checks

Every CMake C++ target uses `-Wall -Wextra -Wpedantic -Werror`. The `TCP_LB_ENABLE_SANITIZERS` option instruments both the core library and executables with ASan/UBSan and frame pointers.

```bash
make test
cmake -S . -B out/cmake -DCMAKE_BUILD_TYPE=Release
cmake --build out/cmake -j2
ctest --test-dir out/cmake --output-on-failure
cmake -S . -B out/sanitize -DCMAKE_BUILD_TYPE=Debug -DTCP_LB_ENABLE_SANITIZERS=ON
cmake --build out/sanitize -j2
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
  ctest --test-dir out/sanitize --output-on-failure
# The same configurations on Linux when developing on macOS:
docker build --target test -t tcp-lb-phase1-test .
docker build --target sanitize-test -t tcp-lb-phase1-sanitize .
```

The integration suite contains 16 tests, retaining the ten L4 regressions and adding exception release, background failure, live bytes, slow admin clients, concurrent histogram scrapes, and active health-failure counters. The monitoring smoke check verifies provisioned dashboard identity, anonymous datasource access, and every panel's actual PromQL result through Grafana. No throughput benchmark or performance improvement is claimed by Phase 1. Historical benchmark artifacts remain unchanged.
