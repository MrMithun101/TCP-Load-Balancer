# Validation status — Phase 8, December 6, 2026

## Documentation and implementation review

- Rewrote the README around the current architecture and execution model, local/native/TLS commands, request lifecycle, failover, metric semantics, measured benchmark summary, Kubernetes/AWS scope, checks and limitations. Added an ASCII architecture diagram without a rendering-tool dependency.
- Added `DESIGN.md` as an engineering design document: goals/non-goals, component map, exclusive session ownership, one-shot readiness and completion publication, synchronization boundaries, L4 half-closes, HTTP parsing/pooling/retry lifecycle, health generations/backoff, limiter capacity/eviction trade-offs, TLS retry contracts, observability consistency, defaults/bounds, exception lifetime and shutdown, measurement evidence and deployment trust boundaries.
- Cross-checked descriptions against current C++ implementation and CLI help. HTTP idle readiness is distinct from active worker I/O; cookie-bearing requests may reuse upstream sockets; successful health probes do not reset flapping-application backoff; readiness does not guarantee every route is available. No runtime, test, benchmark, deployment or CI implementation changed in this phase.

## Strict builds and regression checks

- Fresh native macOS/Clang strict compilation and `make test` passed with `-Wall -Wextra -Wpedantic -Werror`. All 90 scheduled socket cases completed: 89 passed, with the existing unavailable-127.0.0.2 source-IP case skipped. Parser deterministic/10000 malformed-input trials, limiter/health/pool scenarios, and the TLS readiness/backpressure fixture passed. Log: `out/phase8/native-release.log`.
- Fresh Linux GCC/OpenSSL release and ASan/UBSan/LeakSanitizer checks each passed all nine CTest groups, with no sanitizer findings. Used the existing `sanitize-test` Docker target with `--no-cache-filter sanitize-test` to execute checks again rather than reuse a test-result layer. Log: `out/phase8/linux-checks.log`. The existing credential-free Docker configuration avoided the previously observed local credential-helper stall.
- Native README routing example passed on isolated temporary ports: three standard-library backends, least-connections configuration, exact Host/prefix selection of backend 2, request-ID forwarding, POST echo, readiness and metrics. All temporary processes were stopped. Evidence: `out/phase8/readme-smoke.json`.

## Documentation, measurement and scope checks

- Recomputed the primary benchmark summary from the retained raw trial/sample files using `bench/summary.py`; every README RPS and p50/p99 table cell matches the recomputed values. Historical error counts and the progress/throughput distinction remain explicit. No new throughput runs, performance numbers or capacity claims were added. Evidence: `out/phase8/recomputed-summary.json` and `recomputed-tables.md`.
- Checked Markdown code fences, local links/anchors, whitespace, and CLI options used in the examples. Source/document hashes and the review diff are retained in ignored `out/phase8/`.
- The pushed Phase 7 hosted run passed Kubernetes, containers and Terraform. Its macOS job failed while waiting for all three test backends to become healthy before the SIGKILL test began; Ubuntu was cancelled by matrix fail-fast. This is a recorded hosted validation limit, not a Phase 8 local test failure or proof that hosted CI is green. The current native/Linux reruns passed without changing that harness. See [the Phase 7 run](https://github.com/MrMithun101/TCP-Load-Balancer/actions/runs/47667816791).
- Existing kind manifests and benchmark measurements were not rerun or changed for documentation-only edits. No cloud resources were created and the existing local demo was left running. Phase 8 is complete. Work stopped at Phase 8.

---

# Validation status — Phase 7, December 6, 2026

## Kubernetes manifests and live acceptance

- Added Kustomize base manifests with two proxy replicas, three independently managed backend Deployments and stable ClusterIP Services, generated configuration, restricted non-root Pods, requests/limits, admin-port startup/liveness/readiness probes, and Prometheus scrape annotations. Optional monitoring includes per-Pod discovery, namespace-only Pod RBAC, bounded disposable storage, and no Secret permissions.
- Added HTTP routes, L4, HTTP TLS, L4 TLS, and plain/TLS HTTP rate-limit overlays. Certificate keys are generated locally and mounted read-only through a separately created Secret; no key or kubeconfig is committed.
- All eight Kustomize configurations rendered and passed server-side dry-run against kind v0.33.0 / Kubernetes v1.35.8 on Linux arm64 in Docker Desktop. The node image is pinned by digest; kubectl v1.34.1 is within supported client/server version skew.
- The first live acceptance run passed all 13 checks: in-cluster Service routing, forwarding headers and IDs, keep-alive POSTs, idle clients beyond workers, two distinct Prometheus targets with real request ingestion, RBAC denial for Secrets, backend Pod replacement without Service-IP change, survivor routing, complete backend outage and recovery, actual kubelet restart after injected liveness failure, Host/path routing, L4 metric separation, verified TLS 1.2/1.3 in both modes, and early per-replica 429/Retry-After including Expect and HEAD in HTTP/TLS.
- During the total backend outage, the traffic Service had zero ready endpoints while both proxies stayed alive without restart for more than a full liveness failure window. Prometheus continued scraping both unready proxies successfully. Saved evidence: `out/phase7/acceptance/{results.json,prometheus-targets.json,liveness-events.json}` and resource/log snapshots.

- The final clean workflow also passed all 13 checks end to end, including cluster creation, Docker builds, architecture-specific image imports, server validation, live feature checks, and automatic deletion with the dedicated kubeconfig. Final results and snapshots: `out/phase7/final-kind3/`; log: `out/phase7/final-kind3.log`.

## Native regression checks

- `make test` passed all 90 scheduled socket cases: 89 passed and the existing unavailable-127.0.0.2 source-IP case skipped on macOS. Parser deterministic/10000 seeded malformed-input cases, eight limiter scenarios, four health/pool scenarios, and the TLS readiness/backpressure fixture passed.
- Native ASan/UBSan passed the same complete suites using the previously built sanitizer binaries whose C++ source hashes are unchanged. LeakSanitizer is unavailable on macOS (`detect_leaks=0`). The updated regression Python harness was used. Logs: `out/phase7/native-release-final.log` and `out/phase7/native-sanitize.log`.
- The prior Phase 6 hosted CI run passed containers and Terraform; macOS failed the held least-connections release test, and Ubuntu was cancelled by matrix fail-fast. That test closed an incomplete HTTP request while expecting immediate full-session release. It now completes and validates keep-alive exchanges before closing one held connection, preserving the routing/release assertions. Dedicated half-close/backpressure tests remain. No production C++ behavior changed.

## Linux strict builds and sanitizers

- Fresh GCC 12.2 / OpenSSL 3.0.22 release and ASan/UBSan builds use `-Wall -Wextra -Wpedantic -Werror`. Linux LeakSanitizer is enabled with `detect_leaks=1`. Release and sanitizer runs each passed all nine CTest groups with no sanitizer findings. The complete runs are retained in `out/phase7/linux-checks-final.log`.

## Reproduction, security, and scope

- The stdlib-only acceptance runner builds existing Docker targets, exports native-platform image archives, uses an isolated kubeconfig and explicit context, refuses an existing cluster by default, preserves safe diagnostics, and removes only its own cluster. A dedicated CI job installs checksum-verified kind/kubectl, runs this runner, and uploads an allowlist excluding keys and kubeconfigs. Hosted Phase 7 CI had not run at this local validation checkpoint.
- Syntax checks cover Python/YAML, all Kustomize renderings, and diff whitespace. Checked-source hashes and the review patch are retained under ignored `out/phase7/`.
- Restored the existing Compose HTTPS demo at 5 requests/second with burst 10; verified certificate-trusted forwarding, `/healthz`, `/readyz`, Grafana health, and successful Prometheus ingestion. All demo services are running; configured container health checks passed. The temporary kind cluster was deleted. Evidence: `out/phase7/demo-restored.json`.
- Phase 7 is complete. Work stopped before Phase 8.
- Local setup initially encountered Docker's multi-platform archive import issue, iCloud-offloaded files, host disk/memory pressure, and a credential-helper stall after restart. Native-platform archives, a byte-identical verified header restore, scoped obsolete project-cache cleanup, and an isolated credential-free public-image configuration addressed these environment issues. No unrelated images, volumes, or source data were removed.
- Quotas remain per process/peer IP; Service DNS resolution is startup-only; Secret changes require proxy restart; preStop provides endpoint propagation time but not full connection draining. Single-node kind does not validate production HA, EKS, original-client-IP behavior, or durable monitoring. No AWS resources or Phase 8 work were performed.

---

# Validation status — Phase 6, December 6, 2026

## Strict builds and regression tests

- Native macOS arm64/Apple Clang 21/OpenSSL 3.6.2 and Linux arm64/Debian bookworm/GCC 12.2/OpenSSL 3.0.22 strict builds passed with `-Wall -Wextra -Wpedantic -Werror`.
- `make test` passed the original L4, HTTP, TLS, rate-limit, and failover suites plus seven new HTTP dispatch cases: 90 scheduled socket cases, 89 passed on macOS and the existing unavailable-127.0.0.2 source-IP case skipped. Parser deterministic cases and 10000 seeded malformed inputs, eight limiter scenarios, four health/pool scenarios, and the TLS readiness/backpressure fixture passed.
- New cases cover idle clients beyond worker count, empty initial sockets, completed idle TLS handshakes, buffered multi-record pipelines, bounded admission/release, idle expiry, descriptor reuse, and shutdown with parked/partial TLS clients. The existing 48-request SIGKILL failover case still passed.
- Final source hashes are recorded in `out/phase6/checked-source-sha256.json`; benchmark source provenance is also published in `bench/results/source-manifest.json`.

## ASan and UBSan

- Complete native suites passed under ASan/UBSan (`detect_leaks=0`, because macOS lacks LeakSanitizer).
- Linux release and ASan/UBSan/LeakSanitizer (`detect_leaks=1`) each passed all nine CTest groups. Command: `BUILDX_GIT_INFO=false docker build --target sanitize-test --output=type=cacheonly .`.
- No sanitizer findings were reported. Logs: `out/phase6/native-release.log`, `out/phase6/native-sanitize.log`, and `out/phase6/linux-checks.log`.
- An initial Linux sanitizer dispatch test raced slot destruction: the parked gauge dropped before the closing job released admission ownership. The test now waits for completed-connection accounting; final native and Linux checks passed. Production ownership policy was unchanged by this harness correction.

## Benchmarks, profiling, and controls

- Recorded all 27 primary trials: Phase 5 baseline, fixed Phase 6 proxy, and four-worker NGINX; 100/1000/10000 requested connections; three 30-second trials per cell after five-second warmup. All candidates share one runtime container, loopback origins, four pinned virtual CPUs, four-CPU quota, 1536 MiB, and a 24-socket total idle-upstream cache budget. Order rotates across repetitions.
- Mean completed non-error RPS: 121101 → 144040 at 100 clients (+18.9%); 112719 → 133045 at 1000 (+18.0%); 96705 → 81083 at 10000 (-16.2%). These completed-response rates do not imply all baseline clients receive service. All latency, CPU/RSS, variability, and error counts are published, including rare wrk timeout events.
- A separate held-idle probe established all 10000 TCP connections. The baseline answered 32, with 9968 queued and zero active HTTP requests despite all workers occupied. The fix answered all 10000, parked them with zero occupied workers, and answered a new control request in 4.205 ms. This is a finite progress check, not an additional RPS or universal availability claim.
- A single fully serviceable 32-client control measured 101662 → 83239 RPS, exposing handoff overhead. A separate larger-cache NGINX control measured 85710 RPS at 10000 clients, versus 55331 mean in the equal-small-cache primary reference; its cache budget differs. Direct-origin controls and separate 99 Hz software CPU-clock perf recordings are retained. Kernel symbols were restricted; CPU samples are not presented as time asleep.
- No build, correctness test, perf capture, or other load test overlapped the primary matrix. Necessary eviction of identified obsolete project caches occurred during the 1000-client group after host disk space became low; all measured repetitions are retained, and host metadata discloses this incidental I/O. Partial/pilot setup runs are excluded for recorded configuration reasons, not fastest-run selection.
- [Measured results and exact commands](../bench/RESULTS.md), [reproduction guide](../bench/README.md), and raw `bench/results/` evidence provide full context. These are co-located local Docker workload results on an 8-core/8-GiB Apple M1, not AWS, dedicated-client, or production-capacity results.

## Docker, monitoring, and CI smoke

- Rebuilt the local demo and verified L4 backend stop/restart routing to survivors, recovery to all three backends, and successful Prometheus ingestion. All 18 L4 Grafana queries passed.
- Plaintext HTTP and certificate-verified TLS demos passed forwarding-header/ID, persistent POST-body, and monitoring checks. All 23 HTTP dashboard queries passed, including the new worker/ready/parked panel. TLS handshake observations remain separate from TCP and HTTP request metrics.
- Fresh limited HTTP and TLS demos each admitted three requests then rejected two early requests with 429/Retry-After, including HEAD, without additional application upstream bytes. One stored bucket and all 23 HTTP dashboard queries were verified. The original phase reports were preserved.
- `promtool` accepted L4, HTTP, TLS, and both limited expositions, the scrape config, and all four alerts. Evidence is in `out/phase6/{l4,http,tls,rate-http,rate-tls}-*` and demo logs.
- The exact new CI benchmark smoke passed locally: two pinned CPUs, 100 requested clients, two-second measurement after one-second warmup, both candidates returning nonzero completed responses with no HTTP status errors. Its numbers are excluded from performance tables. The workflow includes this smoke and uploads its artifacts; full benchmarks are not run automatically on every push.
- Restored the interactive HTTPS demo to 5 requests/second, burst 10, 4096 maximum IP buckets, and a 60000 ms idle floor. Monitoring keeps its existing localhost plaintext ports.

## Supporting checks and scope

- Python, Bash, YAML, dashboard JSON/layout, current documentation links, release reproducibility/contents, checked-source hashes, and diff whitespace were verified. Logs, checks summary, and review diff are retained in ignored `out/phase6/`.
- The Phase 5 hosted run finished with its macOS active-recovery test failing and Ubuntu cancelled by matrix fail-fast; containers and Terraform passed. That historical test assumed recovery within five seconds despite configurable exponential cooldown. It now explicitly caps its test cooldown to one second; dedicated tests retain full backoff coverage. Production backoff defaults are unchanged.
- Phase 6 remains local and uncommitted/unpushed at this checkpoint; its hosted CI has not run. No live AWS deployment or Phase 7 Kubernetes work was performed. Phase 6 is complete; work stopped before Phase 7.

---

# Validation status — Phase 5, December 6, 2026

## Strict builds and regression tests

- Native macOS arm64/Apple Clang 21 and Linux arm64/Debian bookworm/GCC 12.2 strict builds passed with `-Wall -Wextra -Wpedantic -Werror`.
- `make test` retained the original 16 L4, 22 HTTP, 12 TLS, and 15 rate-limit socket cases and added 18 failover cases: 83 scheduled cases. macOS passed 82 and skipped the existing second-source-IP case because 127.0.0.2 is unavailable. Linux CMake passed all eight CTest groups.
- Parser deterministic cases and 10,000 seeded malformed-input trials, eight limiter scenarios, four new deterministic health/pool scenarios, and the TLS readiness/backpressure fixture passed.
- The new socket tests exercise HTTP probe status/framing/limits, custom Host/path, ejection thresholds, exponential cooldown/recovery, stale probes and in-flight results, pool invalidation, route-bounded retry, POST/body-bearing GET/HEAD safety, shared deadlines, client errors, shutdown, and verified TLS with single-token admission and one logical request log.
- The controlled backend process test used SIGKILL during 48 concurrent GET/HEAD requests. All 48 returned 200, with at least one actual second attempt and no aborted request. This is a specific fault correctness result, not a throughput benchmark or a general availability guarantee.

## ASan and UBSan

- Complete native macOS suites passed with ASan/UBSan (`detect_leaks=0`, because LeakSanitizer is unavailable there).
- Linux release and ASan/UBSan with `detect_leaks=1` each passed all eight CTest groups, including the new health/pool and failover suites. Command: `BUILDX_GIT_INFO=false docker build --target sanitize-test --output=type=cacheonly .`.
- No sanitizer findings were reported. Logs: `out/phase5-native-release.log`, `out/phase5-native-sanitize.log`, and `out/phase5-linux-checks.log`.

## Docker, metrics, and dashboard

- Rebuilt the six-service local demo. L4 backend stop/restart recovery routed all 60 post-convergence requests to survivors and restored all three backend identities afterward. Evidence: `out/phase5-l4-container-fault.json`.
- Verified all 18 provisioned L4 dashboard queries and all 20 HTTP queries through Grafana's Prometheus datasource. Plaintext HTTP and certificate-verified TLS checks also verified forwarding headers, IDs, persistent POST bodies, and separate TLS handshake observations. Reports: `out/phase5-{l4,http,tls}-monitoring.json`.
- Fresh limited HTTP and TLS demos each admitted three requests then returned two early 429 responses, including a body-free HEAD response, without changing application upstream traffic on rejection. One stored bucket and all 20 HTTP dashboard queries were verified. Reports: `out/phase5-rate-{http,tls}-monitoring.json`.
- `promtool` accepted L4, HTTP, TLS, and both limited expositions, the scrape configuration, and all four alert rules. Backend health events, application attempts/retries, logical HTTP requests, TCP sessions, and TLS handshakes retain their distinct units.
- The final demo is HTTPS on port 8080, rate 5 requests/second, burst 10, maximum 4096 IP buckets, and a 60000 ms idle floor. Use the generated local certificate as explicit trust. Monitoring ports retain their existing local plaintext configuration.

## Supporting checks and scope

- Python/YAML/dashboard JSON syntax, dashboard ID/layout checks, current documentation links, certificate-script shell syntax, and changed-file whitespace passed. The release package is reproducible, includes the new sources/tests, and excludes generated certificates/private keys.
- During validation, the process-kill test harness was changed to keep its response gate inside each backend process, avoiding a controller wait on a lock held by a killed process. The TLS monitoring checker now waits for finite histogram query values after startup rather than accepting an initial nonempty NaN sample. The final checks passed after these harness corrections.
- Source hashes, reports, logs, and a review diff are retained in ignored `out/`: `phase5-checks.json`, `phase5-checked-source-sha256.json`, and `phase5.patch`.
- The [previous Phase 4 hosted CI run](https://github.com/MrMithun101/TCP-Load-Balancer/actions/runs/47622941790) passed all four jobs. The existing CI commands automatically include Phase 5's new Make/CMake tests. Phase 5 remains local and uncommitted/unpushed at this checkpoint; its hosted workflow has not run.
- No new throughput benchmark or live AWS deployment was performed. See [Phase 5 design and configuration](phase5-failover.md). Phase 5 is complete; work stopped before Phase 6.

---

# Validation status — Phase 4, December 6, 2026

## Strict builds and regression tests

- Native macOS arm64/Apple Clang 21 and Linux arm64/Debian bookworm/GCC 12.2 builds passed with `-Wall -Wextra -Wpedantic -Werror`.
- Preserved and passed the original 16 L4, 22 HTTP, and 12 TLS socket tests, plus deterministic parser cases and 10,000 seeded malformed-input trials.
- Eight deterministic limiter scenarios passed, covering burst/refill and retry rounding, clock ordering, disabled storage, safe expiry, full capacity, 10,000-IP bounded churn, bounded cleanup work, concurrent same/distinct peers, header pauses, and invalid settings.
- Fifteen new rate-limit socket cases cover request admission, 429/Retry-After/HEAD/log/metric behavior, shared budgets, spoof resistance, pipelines and fragmented bodies, early rejection before Continue/body, non-refunded body failure, original parse/size errors, concurrency, and verified TLS 1.2/1.3.
- macOS ran 64 socket cases successfully and skipped the second-source-IP case because 127.0.0.2 is unavailable. Linux passed the full suites. The distinct-source/capacity case was also explicitly run with the final Linux runtime binary in an isolated loopback container: one case run, zero skipped (`out/phase4-linux-source-ip.log`).

## ASan and UBSan

- The complete native suites passed under ASan/UBSan; native macOS uses `detect_leaks=0` because LeakSanitizer is unavailable on that platform.
- Linux CMake release and ASan/UBSan with `detect_leaks=1` each passed all six CTest groups. Command: `BUILDX_GIT_INFO=false docker build --target sanitize-test --output=type=cacheonly .`.
- No sanitizer findings were reported. Logs: `out/phase4-native-release.log`, `out/phase4-native-sanitize.log`, and `out/phase4-linux-checks.log`.

## Docker, metrics, and dashboard

- The rebuilt L4 demo passed backend stop/restart recovery: all 60 post-convergence requests reached survivors, then responses from all three backends returned. All 16 L4 Grafana queries passed. Evidence: `out/phase4-l4-container-fault.json` and `out/phase4-l4-monitoring.json`.
- Fresh limited plaintext and certificate-verified TLS demos each admitted three requests, rejected a body-free POST and a HEAD with 429/Retry-After, retained IDs, and left upstream traffic unchanged on rejection. Each report confirms one stored bucket and all 15 provisioned HTTP dashboard queries. Reports: `out/phase4-http-monitoring.json` and `out/phase4-tls-monitoring.json`.
- Prometheus `promtool` accepted L4 and both limited HTTP/TLS expositions, the scrape configuration, and all four alert rules. New rate-limit panels were visually inspected: rejection reasons, stored buckets, evictions, and the 0–1 enabled state.
- The local demo is now HTTPS on port 8080, with HTTP limiting enabled at 5 requests/second, burst 10, maximum 4096 stored IP buckets, and a 60-second idle floor. This is demo configuration, not a throughput measurement. The data listener requires the generated local certificate for verification; monitoring retains its existing local plaintext ports.

## Supporting checks and scope

- Python/YAML/dashboard JSON syntax and changed-file whitespace checks passed. Checked-source hashes, build/test logs, metric snapshots, monitoring reports, and a review diff are retained in ignored `out/` (`phase4-checks.json`, `phase4-checked-source-sha256.json`, `phase4.patch`).
- The [previous Phase 3 GitHub Actions run](https://github.com/MrMithun101/TCP-Load-Balancer/actions/runs/47619675468) passed all four hosted jobs after the earlier push. Phase 4 CI includes the extended suites and HTTP/TLS quota demos. At this local validation checkpoint, the new workflow had not yet run on hosted Actions; its result is tracked separately in GitHub Actions after publication.
- This record covers local Phase 4 checks. No new throughput benchmark, live AWS deployment, or Phase 5 failover work was performed.

See [Phase 4 design, configuration, and trade-offs](phase4-rate-limiting.md). Phase 4 is complete; work stopped before Phase 5.

---

# Validation status — Phase 3, December 6, 2026

## Strict builds and regression tests

- macOS arm64/Apple Clang 21 with OpenSSL 3.6.2 and Linux arm64/Debian bookworm/GCC 12.2 with OpenSSL 3.0.22 built with `-Wall -Wextra -Wpedantic -Werror`.
- Final suites passed: 16 L4 socket/exception tests, 22 HTTP integration tests, 12 TLS integration tests, deterministic parser cases, and 10,000 seeded malformed-input trials.
- TLS tests verify trusted localhost/IP certificates, TLS 1.2/1.3 and HTTP ALPN, fragmented handshakes, coalesced application data, HTTP IDs/framing/pooling, binary L4 forwarding, TLS half-close draining, truncation detection, bounded timeouts, admin responsiveness, concurrent HTTPS clients, startup failures, and cancellation.
- A C++ socketpair fixture forced both handshake WANT directions and application-write backpressure with small socket buffers, checked retry bytes and buffered plaintext, and verified close notifications in both TLS versions.

## ASan and UBSan

- Final native macOS suites passed under ASan/UBSan. macOS uses `detect_leaks=0` because LeakSanitizer is unavailable there; Linux enables `detect_leaks=1`. No sanitizer findings were reported in the passing runs.
- Final Linux CMake release and sanitizer configurations each passed all four CTest groups. Command: `BUILDX_GIT_INFO=false docker build --target sanitize-test --output=type=cacheonly .`.
- Native sanitizer compile commands and output are in `out/phase3-native-sanitize.log`; the final L4 harness recheck is in `out/phase3-native-sanitize-l4-final.log`. Linux output is in `out/phase3-linux-checks.log`.

## Local TLS demo and monitoring

- Rebuilt the runtime with libssl3 and started the optional Compose TLS overlay using the owner's UID/GID and a read-only mode-0600 private key. The proxy, three backends, and Grafana are healthy; Prometheus is running and scraping successfully.
- Verified HTTPS using the generated certificate as explicit trust, including forwarded headers, request IDs, persistent POST bodies, all 11 existing HTTP Grafana panel queries, and three TLS metric queries through the Grafana datasource. Reports: `out/phase3-tls-monitoring.json` and `out/phase3-tls-metrics.prom`.
- `promtool` accepted TLS/HTTP exposition, scrape configuration, and all four alert rules. HTTP request counts, TCP session observations, and TLS handshake observations retain separate units.
- The demo is currently HTTPS on `https://localhost:8080`; use `curl --cacert out/certs/server.crt` or the documented Python check. Monitoring stays on its existing local plaintext ports. `LB_MODE=http docker compose up -d proxy` restores plaintext HTTP; `LB_MODE=l4 docker compose up -d proxy` restores plaintext L4.

## Supporting checks and recovered failures

- Python/YAML syntax, certificate script `bash -n`, and changed-file whitespace checks passed. Release packaging included TLS sources/fixtures/script and excluded generated certificates/keys; repeated packaging produced identical bytes before the final test-harness timing adjustment.
- Initial disk pressure caused a Docker metadata failure and native temporary-file errors. Docker Desktop was restarted to recover the environment. Source files, persistent volumes, and historical benchmark artifacts were retained. Optional Buildx Git metadata collection was disabled because local Git reads stalled; the review diff and whitespace checks use the Phase 3 starting snapshot.
- One concurrent native run failed the existing held-session least-connections assertion, and a Linux sanitizer run exceeded the existing two-second invalid-CLI subprocess limit. The test harness now holds those deliberately idle sessions for 15 seconds and allows five seconds for instrumented CLI startup/exit. Network/protocol timeout assertions are unchanged. The final full native and Linux suites passed; the earlier failure logs are retained in `out/`.
- CI configuration includes OpenSSL discovery/install and the verified-certificate container smoke check. Hosted GitHub Actions and live AWS remain unverified.

See [Phase 3 design, certificate configuration, and commands](phase3-tls.md), `out/phase3-checks.json`, and `out/phase3.patch`. Phase 3 is complete; work stopped before Phase 4. No new throughput benchmark or live AWS deployment was performed.

---

# Validation status — Phase 2, December 6, 2026

## Strict builds and regression tests

- Native macOS arm64/Clang release and Linux arm64/GCC 12.2 CMake release builds passed with `-Wall -Wextra -Wpedantic -Werror`.
- Each passed the original 16 L4 socket/exception tests, 22 HTTP integration tests, deterministic parser cases, and 10,000 seeded malformed-input parser trials.
- HTTP coverage includes body framing, partial reads, serial pipelining, routing, request IDs, keep-alive/pooling, authentication isolation, malformed/oversized inputs, deadlines and 502/504 mapping, injected connector failures, concurrent client isolation, and stalled log consumers.

## ASan and UBSan

- The same suites passed under native macOS ASan/UBSan and Linux CMake `TCP_LB_ENABLE_SANITIZERS=ON`, without reported findings.
- Linux release and sanitizer checks ran using `docker build --target sanitize-test --output=type=cacheonly .`; all three CTest groups passed in each configuration. This exercised Linux epoll as well as the native macOS poll path.

## Docker, monitoring, and supporting checks

- Rebuilt the local demo in both L4 and HTTP modes. L4 stop/restart recovery sent all 60 post-convergence requests to surviving backends and restored responses from all three backends afterward. Raw observations: `out/phase2-l4-container-fault.json`.
- Verified all 16 L4 and 11 HTTP Grafana panel queries through the provisioned Prometheus datasource against live observations. Verified forwarded headers, request IDs, persistent clients, and POST body integrity in the HTTP container demo.
- Prometheus `promtool` accepted both modes' metric exposition, the scrape configuration, and all four alert rules. Visually inspected the separate HTTP dashboard, including request duration, backend reuse, and the 0–100% server-error axis.
- Python syntax, YAML/JSON configuration, and diff whitespace checks passed. CI configuration now exercises both Docker modes; hosted GitHub Actions itself remains unverified.

Commands, supported protocol scope, metric semantics, and limits are in [Phase 2 design and configuration](phase2-http.md). Logs, monitoring reports, and the Phase 2 review diff are retained in ignored `out/`. The demo is currently running in HTTP mode; `LB_MODE=l4 docker compose up -d proxy` restores L4.

Phase 2 is complete. No new performance benchmark or live AWS deployment was performed, and no Phase 3 work was started.

---

# Validation status — Phase 1, December 6, 2026

- Strict native Clang build: `-Wall -Wextra -Wpedantic -Werror`; all 16 socket and exception-injection tests passed.
- The final 16 tests passed under native macOS ASan/UBSan.
- Linux arm64/GCC 12.2 CMake release and ASan/UBSan configurations built cleanly and both passed the final suite inside BuildKit. Command: `docker build --target sanitize-test --output=type=cacheonly .`.
- Six-container local demo, provisioned Grafana datasource/dashboard, and all 16 dashboard queries verified against real data. Backend stop/restart recovery verified separately; raw observations are in `out/phase1-container-fault.json`.
- Prometheus configuration, all four alert rules, and metrics text exposition checked with `promtool`.
- Grafana visually inspected; TCP/HTTP distinctions are visible and failed-session fraction is bounded to a 0–100% axis.
- No Phase 1 throughput benchmark or performance improvement is claimed. Existing benchmark artifacts were preserved.

The host ran out of disk space during Docker image export, causing container-tool and bind-mount failures. Removed only this project's regenerable Terraform provider cache and the affected generated test image; restarted Docker and refreshed monitoring mounts. Final Linux checks used BuildKit without exporting another large image. Recovered checks passed. Before Terraform is next used, rerun `terraform init` to restore its provider cache. Source files, lockfile, Terraform state, and historical benchmark reports were retained.

See [Phase 1 design and commands](phase1-observability.md). Build/test logs, monitoring verification, and a diff against the Phase 1 starting-file snapshot are in the ignored `out/` directory. Work stopped before Phase 2; hosted GitHub Actions and live AWS remain unverified.

---

# Validation status — November 21, 2026

## Implemented and verified locally

- C++17 build with Clang on macOS arm64, with `-Wall -Wextra -Wpedantic` and no compiler warnings.
- Ten real-socket integration tests on macOS: routing/accounting, persistent session isolation, 2 MiB+ binary payload and half-close integrity, least-connections reservation/release, passive failover, active failure/re-entry, all-backend outage/readiness, queue limits/shutdown, idle/reset handling, and invalid configuration.
- The same suite on Linux arm64/GCC 12 in Docker using CMake/CTest and the epoll forwarding path.
- The Linux suite with AddressSanitizer and UndefinedBehaviorSanitizer enabled; no reported findings.
- A five-container Compose stack: proxy, three independent demo backends, and Prometheus. The actual fault test routed 60/60 post-convergence requests to the two survivors and restored all three backends after restart. Prometheus confirmed a successful scrape. Raw observations: `benchmarks/container-fault.json`.
- `promtool check config` validated the scrape configuration and all four alert rules.
- Native benchmark matrix and a stop/start experiment; raw JSON in `benchmarks/local.json`. These measure a local Python HTTP workload, not EC2 capacity or the earlier nginx/wrk claim.
- Terraform initialization/provider-schema validation and formatting. The rendered EC2 bootstrap and deployment shell scripts pass `bash -n`.
- Python scripts compile, YAML parses, and repeated release packaging produces identical SHA-256 bytes from an explicit source allowlist.

No check establishes absence of every possible defect. In particular, live AWS behavior and x86-64 hosted CI still require verification.

## Prepared, awaiting external setup

- Terraform for one proxy and two backend EC2 instances, S3 releases, IAM/SSM, networking, and CloudWatch log groups.
- GitHub Actions CI on Linux/macOS plus container and Terraform checks.
- GitHub OIDC authentication and SSM deployment workflow with SHA-256 checks, backend-first ordering, and readiness verification.
- An AWS deployment, monitoring, failure-test, and teardown runbook.

No AWS account was selected, no cloud resources were provisioned, no GitHub environment was configured, and no commit or push was performed in this work. The workflow files have not been executed by hosted GitHub Actions.

## Resume wording

Supported by the current local evidence:

> Extended a C++17 TCP load balancer with health-based routing, automatic backend re-entry, Prometheus metrics, bounded concurrency, and Linux/macOS integration tests; validated backend failure recovery and multi-megabyte TCP forwarding.

After a successful AWS deployment and hosted workflow run, with evidence retained:

> Deployed a C++17 TCP load balancer and backend services on AWS EC2 using Terraform and GitHub Actions/SSM; added Prometheus monitoring, CloudWatch logs, and fault-recovery testing, with measured throughput and p95 latency under concurrent load.

Replace the generic measurement wording with actual repeatable EC2 results. Do not claim CloudWatch application metrics, multi-AZ availability, zero-downtime deployment, or zero errors during a crash unless those behaviors are separately implemented and verified.
