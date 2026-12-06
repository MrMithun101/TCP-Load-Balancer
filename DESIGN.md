# Reverse proxy design

Status: implemented through Phase 7; this Phase 8 document describes the current
code. The intended audience is an engineer reviewing correctness, operating the
local demo, or deciding where a future change belongs. [README.md](README.md)
contains entry-point commands; [validation history](docs/validation.md) separates
local evidence from hosted CI outcomes.

## Problem and scope

The proxy explores how a small C++17 service can preserve connection ownership,
apply explicit resource bounds, recover from backend faults, and expose useful
telemetry without confusing connection activity with HTTP requests. Its two
execution modes intentionally make different concurrency trade-offs.

Requirements are Linux epoll, a fixed worker pool, round-robin/least-connections
selection, opaque L4 forwarding, bounded HTTP/1.1 parsing, optional client TLS,
request admission, health/ejection, a restricted retry budget, and reproducible
measurements. The macOS poll path supports development and correctness testing.
OpenSSL is the runtime dependency; there is no Boost, HTTP framework, or
Prometheus client library. Python/Docker/kind are tooling dependencies.

Production HA, arbitrary HTTP streaming, a fully asynchronous upstream reactor,
dynamic discovery, distributed quotas, exactly-once execution, and automatic
certificate management are outside the implemented scope. These are limits, not
properties implied by the deployment examples.

## Components and data flow

```text
main / Config -> Listener (startup-resolved endpoints, TLS context, Metrics)
                   |
                   +-> L4 ThreadPool -> Proxy::forward / TLS relay -> fresh origin socket
                   |
                   +-> HttpDispatch -> ThreadPool -> HttpProxy::step
                   |                                  | parser + rate admission
                   |                                  | route + backend lease
                   |                                  + HttpPool -> origin
                   |                   completion <---+
                   |
                   +-> health thread -> BackendHealth transitions
                   +-> admin thread  -> routing snapshot + Metrics::render

HTTP-only HttpLog: bounded records -> dedicated stdout writer
```

| Source | Responsibility |
| --- | --- |
| `main.cpp`, `config.h` | CLI validation, immutable startup settings, signal request |
| `listener.cpp/h` | Service lifetime, routing reservations, probes, passive results, TLS setup |
| `http_dispatch.cpp/h` | HTTP admission, idle readiness, exclusive worker handoff, expiry |
| `thread_pool.cpp/h` | Fixed workers, bounded task queue, join on destruction |
| `proxy.cpp/h`, `tls_proxy.cpp` | L4 buffers, backpressure, directional EOF and TLS relay |
| `http_parser.cpp/h`, `http_proxy.cpp/h` | Framing, request lifecycle, routing, serialization, retries |
| `http_io.cpp/h`, `readiness.h`, `tls.cpp/h` | Deadline/cancellation-aware nonblocking I/O and OpenSSL state |
| `http_pool.cpp/h`, `http_log.cpp/h` | Exclusive idle upstream cache and best-effort request logging |
| `backend_health.cpp/h`, `health_probe.cpp/h` | Ejection generations/backoff and bounded HTTP health probes |
| `rate_limiter.cpp/h` | Per-peer sharded token buckets and safe lazy eviction |
| `metrics.cpp/h`, `admin.cpp/h` | Atomic telemetry, exposition and separate admin server |
| `network.cpp/h`, `scope_exit.h` | RAII descriptors, startup DNS, bounded connects and cleanup guards |

## Threading and ownership

One main listener/dispatcher thread admits data clients. A fixed pool executes
data work. Separate health and admin threads keep control traffic independent of
worker availability. HTTP adds one logging thread. The health thread probes
backends sequentially; it does not create a thread per backend.

The main reactor does not parse requests, perform TLS cryptography, or wait on
upstream sockets. Those operations occur in workers using nonblocking descriptors
and readiness waits. A worker can wait for its own operation; this distinction is
why idle HTTP scheduling is scalable while simultaneous active operations remain
worker bounded. Startup DNS/certificate I/O is synchronous before serving.

### L4 ownership

An accepted socket enters the bounded task queue. One worker takes it, optionally
finishes a TLS handshake, reserves a healthy backend, connects, and owns both
socket directions until completion, timeout, error, or cancellation. L4 uses a
fresh backend socket for every client. It never caches an opaque stream across
clients, avoiding unconsumed bytes and connection-bound state leakage.

Linux forwarding waits use epoll; macOS uses poll. The L4 accept loop itself uses
poll, and the small admin server also uses poll on both platforms. The project
does not claim every descriptor is driven by one global epoll instance.

### HTTP ownership and handoff

The dispatcher alone owns the session registry, unique readiness IDs, ready queue,
and scheduling transitions. Sessions contain the client socket, optional SSL
object, peer identity, persistent I/O adapter, and pending HTTP bytes.

```text
new plaintext client -> Parked --readable/expiry--> Ready --enqueue--> Running
new TLS client -------------------------------> Ready                 |
                                                                      |
       Parked <------ keep-alive, no buffered bytes <--- completion ----+
       Ready  <------ buffered HTTP/TLS bytes       <--- completion ----+
       closed <------ error / nonpersistent / expired / shutdown -------+
```

Linux registers client readiness with EPOLLONESHOT, so another event cannot
schedule a concurrent owner. Unique tokens protect against stale events after
file-descriptor reuse. macOS builds a poll set from parked entries. Completed
idle clients park; partial messages stay with the current worker and deadline.

A worker executes a handshake or one complete HTTP exchange, stores its result,
and publishes the entry through a mutex-protected intrusive completion list. A
nonblocking pipe wakes the reactor; notifications coalesce for a completion batch.
The list requires no allocation when returning ownership. The queue mutex
publishes the session to the next worker. SSL state may move between workers,
but two threads never call it concurrently. OpenSSL-buffered input or pending
pipeline bytes request another turn without requiring a new kernel event.

Why epoll: one-shot readiness gives a clear ownership boundary for many idle Linux
clients without scanning every parked descriptor on each ready event. This
implementation still scans idle expiry at most once per 50 ms. The poll fallback
has linear descriptor scans and is not a Linux performance equivalence claim.
No edge-triggered drain protocol or io_uring implementation is claimed.

### Shared-state synchronization

| State | Synchronization and invariant |
| --- | --- |
| Backend availability, cursor, active reservations, health generations | Routing mutex; choose and reserve atomically; snapshot before network I/O |
| Worker tasks and stop flag | Pool mutex/condition variable; bounded insertion and consistent shutdown |
| Completion results/session transfer | Completion mutex; producer publishes before reactor resumes ownership |
| Idle upstream descriptors | One mutex per backend; move-only exclusive leases and generation validation |
| Peer buckets and eviction order | One mutex per shard; refill/consume/insert/evict are a single transaction |
| Request log queue | Try-lock admission; contention can drop records rather than block a data worker |
| Telemetry and cancellation flags | Atomics; relaxed telemetry does not publish application objects |

Socket I/O does not run under the routing lock. Pool expiry/cleanliness checks and
descriptor destruction are kept outside its ownership lock where possible.
Metric formatting follows a copied routing snapshot. Data structures that only
the reactor mutates need no shared registry lock.

## Connection and request lifecycle

### L4 forwarding

1. Admit and queue, then take worker ownership and optionally handshake TLS.
2. Choose/reserve a healthy backend; connect with a bounded timeout. Before any
   application forwarding, a failed connect can try other untried healthy
   backends, up to the configured backend count.
3. Relay with two 64 KiB direction buffers. Read only when buffer space exists;
   preserve unsent bytes across partial writes.
4. On EOF, drain that direction before `shutdown(SHUT_WR)` on the destination.
   Keep the reverse direction open. TLS uses close notifications under its retry
   rules; unexpected encrypted TCP EOF is truncation, not clean TLS completion.
5. Release the reservation and descriptors on every exit. Once forwarding starts,
   there is no stream replay or migration to another backend.

### HTTP exchange

1. A worker observes initial plaintext request bytes, starts request accounting,
   and incrementally validates start line, headers and framing. Header and total
   request deadlines are absolute after request processing begins.
2. At valid complete headers, preserve a valid supplied request ID or use a
   generated ID. If enabled, charge the actual peer's token bucket before reading
   its body or writing `100 Continue`. A rejection closes the connection with
   429, `Retry-After`, `Cache-Control: no-store`, and the request ID. HEAD sends no
   response body. Invalid headers retain their parser errors.
3. Buffer the request body within its cap. Chunked framing, trailers and serial
   pipelines are supported; pipeline bytes remain with the client session.
4. Match normalized Host (case-insensitive, optional port removed) and the path
   prefix without its query string. Exact Host outranks wildcard, then longest
   prefix wins; equal-priority rules retain their configuration order. No rules
   means all backends; no matching configured rule produces 404.
5. Reserve an eligible backend and acquire an exclusive clean idle socket or
   establish a new one. Serialize the request with a stable request ID, the
   actual peer as X-Forwarded-For, and sanitized hop-by-hop headers. A supplied
   forwarding header cannot impersonate the quota peer.
6. Fully parse/buffer a bounded upstream reply before final delivery. Validate
   informational replies, HEAD/bodyless semantics, framing and extra bytes.
   Timeouts produce 504; unavailable or invalid upstream exchanges produce 502.
   Client framing/size/deadline errors have their own 4xx/501 responses.
7. Write the response, finish one logical request observation/log record, release
   backend ownership, and return the client to the dispatcher if persistent.

Messages with conflicting or unsupported framing are rejected rather than guessed.
Full buffering simplifies validation, serial pipeline ownership and retry safety,
but increases per-active-request memory and prevents streaming/upgrade support.

### Upstream cache isolation

The pool stores at most eight idle sockets per backend by default, with five-second
idle TTL checked lazily. This bounds cached descriptors, not active connections;
active exchanges are bounded by workers. Each acquisition moves exclusive socket
ownership to one request. EOF, unexpected readable bytes, expiry, generation
mismatch and nonpersistent/incompletely framed exchanges prevent reuse.

Authorization or Proxy-Authorization requests avoid the shared cache;
WWW-Authenticate responses are not returned to it. This is a conservative guard,
not support for arbitrary connection-bound application authentication. Requests
with cookies may reuse sockets; backends must follow stateless HTTP request semantics. A backend can close after a clean
check, so the bounded transport retry policy remains necessary.

## Health, failover and retry policy

Every backend starts unavailable. L4 probes make a fresh TCP connection; HTTP
probes send a fresh GET (default `/healthz`) and require a fully framed 2xx reply
within the health deadline. HTTP probe parsing uses separate 8 KiB header/4 KiB
body limits. Probes neither consume rate tokens nor populate the application pool
or HTTP request/attempt counters.

Active failure ejects immediately. Passive network/protocol errors and HTTP 5xx
outcomes contribute to a configurable consecutive failure threshold (default 1).
Client-side failures are not classified as backend faults. Successful current
application outcomes reset the passive streak; they cannot bypass an ejection.

Ejection changes the generation, removes the backend from selection, invalidates
cached HTTP descriptors, and schedules recovery after exponential backoff
(default 250 ms initially, capped at 30 s). Failed recovery probes extend the
backoff; readmission requires a successful due probe. A successful probe of an
already healthy backend does not erase a passive streak; successful readmission
resets the streak but retains backoff escalation until successful application
traffic. A completion/probe carries its generation so an older result cannot
revive or poison a newer health epoch. Pool operations also validate generations.
Routing and pool locks are not held across each other during network work.

Actual detection/recovery includes the sequential probe sweep, individual probe
deadlines, interval sleep and cooldown. It is not bounded by the interval alone.
`/readyz` returns 200 when the service is not stopping and any backend is up;
it does not promise every configured route has a healthy candidate or free workers.
`/healthz` reports a responsive admin handler even if every backend is down.

HTTP has at most two total selected attempts, on distinct candidates within the
matched route, sharing one absolute backend deadline:

| First-attempt outcome | Another attempt allowed? |
| --- | --- |
| Fresh connect fails before writing any request | Yes, for any method if another eligible candidate and time remain |
| Qualifying write/read transport failure or truncated response before client delivery | Only body-free, trailer-free GET/HEAD |
| Complete upstream 5xx | No; record failure, return the complete response |
| Malformed upstream protocol | No; eject/report as applicable and return 502 |
| Client error/cancellation, exhausted deadline, no alternative | No |
| Established L4 forwarding failure | No |

A retry does not charge another rate token or create another logical request ID,
log record or HTTP request count. Backend attempt/retry counters expose the extra
work separately. GET/HEAD may have reached the first application before its reply
was lost. Safe method semantics are the application's responsibility; there is
no general exactly-once guarantee or guarantee of success under multiple faults.

## Rate-limiter design

Each enabled process has up to 16 shards (fewer if the IP limit is smaller). A
mixed actual IPv4 peer address selects a shard. Each shard owns a map, LRU order,
fixed capacity and mutex. Its capacities sum to `http_rate_limit_max_ips`, default
4096. Multiple workers/connections for one peer share a bucket.

At time `t`, tokens refill as `min(burst, tokens + rate * elapsed)` using a
monotonic clock; admission consumes one. Shard timestamps do not move backward if
callers reach the lock in a different order. Insufficient tokens yield a rounded-up
minimum-one-second Retry-After estimate. An admitted but later aborted request
is not refunded; one retry stays part of that admission.

Forgetting a bucket must not grant fresh tokens earlier than a natural full
refill. The effective idle eviction age is therefore at least
`max(configured_idle_age, burst / rate)`. Up to eight stale LRU entries are removed
per admission. Active buckets are never evicted to admit a new peer; a full shard
returns a capacity 429 with a retry estimate. Lazy eviction means expired entries
can remain counted until later traffic cleans them up.

Shards shorten contention but partition capacity: a hot/full shard can reject a
new IP while another shard has room. Cleanup cost is bounded; storage is bounded
by configured peer count. It is not a distributed limiter or a global ceiling
across Kubernetes replicas. NAT/SNAT can collapse many clients onto one bucket;
X-Forwarded-For is intentionally untrusted for quota identity. Limits are checked
after TLS and headers, so they do not protect handshake/connection admission costs.

## TLS and protocol boundaries

One immutable startup SSL_CTX owns the certificate chain/key. Each connection has
its own SSL object and stable read/write retry buffers; it can migrate only with
exclusive session ownership. The context outlives all workers and sessions.
TLS 1.2/1.3 are tested. OpenSSL defaults select ciphers; compression,
renegotiation, session caching/tickets, and early application data are disabled
or unsupported. HTTP advertises only HTTP/1.1 through ALPN; L4 termination selects
no application protocol. There is no SNI certificate selection or mTLS.

Handshake, application I/O and close notification handle both WANT_READ and
WANT_WRITE regardless of the original operation. Writes preserve bytes/address/
length across retries. Buffered plaintext is considered even without a new socket
event. Absolute deadlines and cancellation checks prevent partial progress from
indefinitely extending an operation. TLS cryptographic operations remain worker
work, not reactor work. Destructors free SSL state without initiating network I/O.

Without certificate flags, L4 can pass opaque end-to-end TLS bytes to a backend.
With flags, the proxy terminates frontend TLS and forwards plaintext upstream.
Admin and health traffic remain plaintext in either case. Certificate/config
reload requires process restart; local self-signed certificates are not a
production issuance system.

## Metrics and logs

Relaxed atomic counters avoid acquiring routing locks for telemetry. They provide
atomic individual updates, not application-state publication or a globally
consistent scrape. Per-thread counters could reduce shared cache-line contention
but would add registration, lifetime and aggregation rules as HTTP sessions migrate.
The current implementation chooses simple shared atomics; contention is a profiling
question rather than a lock-free throughput guarantee. Histograms increment one
disjoint bin plus their sum;
exposition builds cumulative buckets from observed bins. Bucket totals/counts
are formed consistently from that sampled bin set, while concurrent sum and other
metrics may describe slightly different instants. Backend state is copied under
the routing lock and formatted afterward. Labels are bounded to configured
backends plus `none`, numeric status codes, and fixed outcome/reason sets.

The admin server multiplexes up to 64 clients with a 4 KiB header bound and 500 ms
read/write deadlines on its own thread. It serves `/metrics`, `/healthz` and
`/readyz`. A slow scraper does not consume a data worker. Text formatting and
per-scrape output still cost CPU and memory proportional to configured series;
there is no authenticated public management API.

| Observation | Timing/meaning |
| --- | --- |
| `tcp_lb_connections_total` | Accepted data TCP sockets, including those later rejected |
| `tcp_lb_active_connections` | Occupied data workers; parked HTTP clients are excluded |
| `tcp_lb_queued_connections` | Waiting L4 jobs or HTTP ready/task-queued jobs |
| `http_lb_parked_connections` | Admitted HTTP sessions awaiting first/next readiness |
| TCP session histogram/outcomes | L4 worker session; HTTP admitted lifetime including parked time, attributed to backend `none` |
| `http_lb_requests_total{backend,status}` | Selected final response at request completion/abort, not guaranteed delivery |
| HTTP duration and aborted count | First observed request bytes through final write or abort; excludes prior idle/dispatch wait |
| HTTP backend attempts/retries | Application upstream work, separate from logical requests and probes |
| TLS handshake histogram/outcomes | Attempt duration, including failure/cancellation, excluding task-queue wait |
| Forwarded byte counters | Application plaintext, excluding TLS records/handshakes |

HTTP families are absent in L4; TLS families are absent without TLS configuration.
The compatibility `tcp_lb_rate_limited_total` remains zero; HTTP 429 decisions
use `http_lb_rate_limited_total{reason}`. TCP latency/RPS must not be relabeled as
HTTP request latency/RPS. Histogram quantiles are bucket estimates, not exact
client percentiles; benchmark latency also includes queue/network time.

The HTTP logger uses a 128-record queue and try-lock enqueue. Its dedicated writer
owns stdout writes; data workers do not wait for log I/O. Pipe/terminal output is
nonblocking; regular-file writes can still block the logging thread. Contention,
backpressure, allocation failure, and shutdown can drop records, counted in
`http_lb_log_dropped_total`. This is operational correlation, not an audit log.

`monitoring/alerts.yml` supplies backend, scrape and queue rules. Alert delivery
requires a separately configured Alertmanager; a firing rule is not proof of a
delivered notification.

## Configuration and resource bounds

Configuration is immutable for a process. CLI validation rejects invalid sizes,
unknown strategies/modes, incomplete TLS paths and a positive HTTP rate configured
in L4. Conflicting listener bindings fail startup
when the sockets are opened. There are 1–128 configured backends; endpoints
resolve to IPv4 once at startup. Compose/Kubernetes configuration feeds these same CLI options, not a second
runtime configuration parser. `./out/proxy --help` is the option reference.

| Setting | Default | Scope |
| --- | --- | --- |
| Data/admin bind | `127.0.0.1:8080` / `127.0.0.1:9090` | Compose/kind explicitly bind container interfaces |
| Mode / strategy | L4 / round-robin | HTTP and least-conn are opt-in |
| Workers / waiting capacity | 32 / 128 | L4 task queue; HTTP total admitted clients capped at their sum (160) |
| L4 buffers | 64 KiB each direction | Per active stream, plus TLS buffers if enabled |
| HTTP headers / request body / response body | 16 KiB / 1 MiB / 4 MiB | Per message; serialization/pending buffers add memory |
| Header / total request / backend / client-write deadline | 5 s / 10 s / 5 s / 5 s | Absolute operation budgets; backend budget spans retries |
| TCP connect / client idle | 250 ms / 30 s | Idle is forwarding/readiness inactivity, not total lifetime |
| Health interval / HTTP health timeout | 1 s / 1 s | Sequential sweeps; L4 probe uses connect timeout |
| Passive threshold / initial and max backoff | 1 / 250 ms / 30 s | Per backend health epoch |
| Idle upstream cache / TTL | 8 per backend / 5 s | Cache only; checked lazily |
| Rate / burst / maximum IPs / idle floor | Disabled / 100 / 4096 / 60 s | Per peer per process; eviction may wait longer for refill safety |
| TLS handshake / close notification | 5 s / 1 s | Worker operation budgets; excludes queue wait |

HTTP's ready queue and task storage are bounded by admission and pool capacity;
the listen backlog, kernel buffers, duplicate I/O descriptors, upstream descriptors
and OS descriptor limits are separate resources. Raising `max-queue` is not a
promise of active service capacity or bounded end-to-end latency. HTTP idle expiry
can be delayed by queued cleanup work. Fully buffered messages mean memory grows
with active workers and configured payload limits; this is not a fixed total-RSS
budget. Per-backend metric/cache state also grows with configured backend count.

## Exceptions and shutdown

RAII sockets and scope guards release reservations/accounting on normal and
exceptional exits. If worker construction fails partway through, already-created
threads are notified and joined. Health/admin thread entry points catch exceptions,
record a background error, request service cancellation, and join before reporting
failure to main. Session failures close their owned work without unwinding across
thread entry points.

SIGINT/SIGTERM request cancellation. Forwarding loops check it between bounded
readiness waits. HTTP dispatch's pool is destroyed first and joins queued/running
callbacks before session entries, completion synchronization and wake descriptors
are destroyed. Health/admin services join before Listener destruction; shared TLS
context and routing state outlive users. This ordering also applies on exceptions.

Shutdown cancels rather than fully draining active streams/requests. Slow
non-network operations (including regular-file log output) do not gain a strict
shutdown-time guarantee from socket deadlines. The three-second Kubernetes
preStop sleep provides endpoint propagation time, not zero-downtime draining.

## Measurement and design evidence

The Phase 5 HTTP worker stayed with a whole keep-alive connection. With 32 held
idle clients it consumed all 32 workers while no HTTP request was active. The
Phase 6 dispatcher removes that idle ownership. A finite progress check established
10,000 clients: 32 received replies before versus all 10,000 after; a new control
request then completed in 4.205 ms after the fix. It does not establish 10,000
concurrent upstream operations.

The repeated local wrk matrix measured non-error RPS of 121,101 → 144,040 at 100
requested connections, 112,719 → 133,045 at 1,000, and 96,705 → 81,083 at 10,000.
The baseline's low completed-response latency excludes unserved clients. A
serviceable 32-client control measured 101,662 → 83,239 RPS in one trial,
exposing handoff overhead. A larger-cache NGINX control reached 85,710 RPS at
10,000 clients; tuning changes the comparison.

The host was an 8-core/8-GiB Apple M1; all workloads shared four pinned Docker
virtual CPUs and 1536 MiB, with 64-byte plaintext HTTP replies and three
30-second trials per primary cell. Neither the generator nor origins were
independently hosted. Software CPU-clock profiles, queue samples, all errors,
source/config hashes and full reproduction commands live in
[bench/RESULTS.md](bench/RESULTS.md) and [bench/README.md](bench/README.md).
CPU samples are not time asleep; the progress check supplies the blocking evidence.
These measurements justify the ownership change without claiming universal
throughput improvement, production capacity, or new Phase 8 benchmark results.

## Deployment and trust boundaries

Compose publishes only localhost ports, with a separate optional TLS overlay.
Grafana's anonymous viewer is a demo setting. Admin and upstream traffic are
plaintext and require appropriate network controls outside the process.

Kubernetes provides two proxy replicas, three backend Deployments with separate
stable ClusterIP Services, generated ConfigMaps, restricted non-root Pods, bounded
resources, and startup/readiness/liveness probes on the plaintext admin port.
Stable backend Service IPs accommodate startup-only DNS; replacing a Service IP
requires proxy restart. TLS Secrets mount read-only for the non-root process;
rotation needs an explicit rollout. Rate state is not shared across replicas.

Prometheus discovers each proxy Pod's admin port directly, including unready Pods,
so complete backend outages remain observable. Its namespace-only Role reads Pods,
not Secrets. Kubernetes monitoring uses disposable bounded emptyDir storage;
Compose monitoring uses persistent local volumes. Neither is a managed monitoring
service. The single-node kind suite proves local configuration and behavior,
not cross-node HA or public-network safety. [Kubernetes guide](k8s/README.md).

The separate AWS runbook creates a billable single-proxy EC2 demo with two backends;
live deployment is unverified. It is not an EKS deployment or a high-availability
architecture. [AWS runbook](docs/aws-deployment.md).

## Verification and future decisions

Current tests include deterministic parser cases and 10,000 seeded malformed
inputs, limiter/health/pool scenarios, 90 real-socket cases across L4, HTTP, TLS,
rate limits, failover and dispatch, plus the forced TLS readiness fixture.
Strict warnings and ASan/UBSan apply to core/fixtures; Linux enables leak checking.
The 13-check kind runner verifies Service routing, probe behavior, outages,
replacement, scraping, TLS and admission, then deletes its isolated cluster.
Refer to [validation history](docs/validation.md) for platform skips, exact runs
and hosted failures rather than treating the existence of tests as proof of a
passing hosted run.

Future work needs its own scope and evidence. Candidate decisions include a fully
asynchronous active HTTP state machine, streaming framing/backpressure, dynamic
DNS/config/certificate reload, explicit drain deadlines, better overload fairness,
independent-client performance tests, cross-node fault testing and stable hosted
CI timing. Distributed quotas and trusted proxy identities require a deployment
trust model, not merely a shared header. None is implemented or promised by this
documentation phase.
