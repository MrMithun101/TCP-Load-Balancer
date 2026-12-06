# Phase 6 — Measuring and removing keep-alive worker monopolization

The Phase 5 proxy bounded workers and queue storage, but a worker owned a client for its entire HTTP keep-alive connection. A client waiting between completed requests still occupied that worker. With 32 such clients, other accepted clients could wait indefinitely even when there was little useful work. Completed-request RPS and latency hid that lack of progress for other clients.

Phase 6 adds a reproducible wrk/NGINX comparison, CPU-clock profiling, resource/queue sampling, and a finite per-client progress check. [Measured results](../bench/RESULTS.md) and [exact reproduction commands](../bench/README.md) accompany the code. Historical Python-workload results remain separate.

## The fix

`HttpDispatch` owns admitted HTTP connections and a bounded ready queue. On Linux it uses a shared epoll set and one-shot client readiness. macOS uses poll for correctness. A worker handles a handshake or one complete HTTP exchange, then returns exclusive ownership to the dispatcher. A completed idle keep-alive session parks outside the worker pool. Buffered HTTP pipeline bytes or OpenSSL input schedule another turn without waiting for another kernel event.

The same connection retains its parser pending bytes, actual peer identity, TLS state/retry buffers, and client I/O adapter across turns. A session can migrate between workers, but never runs in two simultaneously. An intrusive completion list under one mutex publishes results and transfers ownership back to the reactor without allocating on the completion path. A nonblocking pipe wakes the reactor; notifications coalesce by completion batch. Pool queue synchronization publishes the next worker's ownership. Every shared lock/atomic has a purpose comment.

Unique readiness tokens prevent stale events from referring to a different client after descriptor reuse. The reactor alone changes the connection registry and scheduling state. One-shot readiness prevents duplicate jobs. Workers finish and join before the registry, completion lock, descriptors, or TLS/session storage are destroyed. Exceptional exits and process cancellation follow the same ownership order.

Admission remains bounded by `--workers + --max-queue` total HTTP clients, including parked and queued connections. `--max-queue` still caps worker task storage. At default settings this admits at most 160 HTTP connections; the benchmark explicitly selects 20,000 waiting/parked slots for its 10,000-client cases. Descriptor limits must cover client I/O adapters and upstream descriptors as well as client sockets. Readiness expiry scans are throttled to every 50 ms; Linux event dispatch does not scan the whole idle registry for each request.

New plaintext clients park until first bytes. TLS handshakes retain their existing worker admission, timeout, cancellation, and outcome accounting. After a handshake completes, an idle TLS client parks before its first HTTP request. Idle connection expiry can be delayed by the bounded ready/task queue; it is not a hard scheduling SLA. TLS shutdown remains bounded and uses the session's exclusive state.

## What stays bounded and what remains limited

This change removes idle HTTP keep-alive ownership from workers. Active HTTP parsing, upstream I/O, and response writes still use the original deadline-driven per-worker epoll/poll adapters. Slow partial requests, slow backends, fragmented TLS handshakes, or blocked writes can still occupy workers until their deadlines. This is not a fully asynchronous HTTP state machine, and it does not promise 10,000 concurrent upstream operations. HTTP bodies remain fully buffered within their existing caps.

L4 retains worker-per-stream forwarding, bounded buffers, and half-close behavior. Established L4 byte streams are not migrated or replayed. HTTP route selection, exclusive upstream pooling, authentication isolation, passive ejection/generations, one bounded retry, per-IP rate admission, request IDs, and one logical log/metric observation remain in their original request pipeline.

`tcp_lb_active_connections` continues to count occupied workers. In HTTP mode it now counts active dispatch jobs rather than including parked clients. `tcp_lb_queued_connections` counts ready jobs waiting for execution. `http_lb_parked_connections` separately reports clients awaiting first/next HTTP readiness. The rejection counter covers the mode's bounded admission storage. TCP session observations in HTTP mode span admitted connection lifetime, including parked time; L4 worker-session accounting is unchanged. HTTP request durations still begin at observed request bytes and do not include parked time or ready/task-queue waiting before the worker observes request bytes. Client-side benchmark latency includes that waiting.

Tests cover more persistent clients than workers, empty initial sockets, completed idle TLS handshakes, multi-record TLS pipelines, storage admission/release, idle expiry, rapid descriptor reuse, and shutdown with parked and partial TLS clients. All earlier L4, HTTP, TLS, rate-limit, parser, and failover tests remain enabled. The historical active-recovery test now explicitly caps its backoff below its five-second wait; separate deterministic and socket suites still test full exponential backoff. This addresses the Phase 5 hosted macOS test's unbounded outage-duration assumption without changing production recovery policy.

See [validation status](validation.md) for completed checks. Phase 7 Kubernetes work is outside this phase.
