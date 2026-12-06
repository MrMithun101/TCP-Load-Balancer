# Phase 6 measured results — December 6, 2026

This is a local plaintext HTTP/1.1 workload comparison and a keep-alive scheduling fix. It is not a production capacity claim. The old proxy could report high RPS over a small served subset while other connected clients waited indefinitely. The fixed proxy releases workers when complete HTTP clients are idle and gives other ready clients a turn.

## Environment and exact workload

- Host: Apple M1, 8 logical CPUs, 8 GiB RAM; macOS 26.3.1 (a). Host/thermal observations: [host.json](results/host.json).
- Docker Desktop VM: Linux 6.12.76-linuxkit, aarch64, 8 virtual CPUs, 4,108,828,672 reported bytes RAM. Candidate, one NGINX origin process, and wrk share four pinned virtual CPUs (`0-3`), a four-CPU quota, 1536 MiB, 512 PID slots, and a 131072 descriptor limit. Virtual CPU placement is controlled by Docker/macOS; this does not isolate physical host cores.
- GCC 12.2.0, C++17, `-O2 -g -DNDEBUG -fno-omit-frame-pointer`, `-Wall -Wextra -Wpedantic -Werror`; OpenSSL 3.0.22 is linked but TLS is disabled in this workload. NGINX 1.22.1 and Debian wrk 4.1.0. Complete package versions and cgroup limits are in [environment.json](results/comparison/environment.json).
- Baseline: [Phase 5 commit e6dafa0](https://github.com/MrMithun101/TCP-Load-Balancer/commit/e6dafa06914110517c60fbd1055a6bb34cf08243). Fixed: the Phase 6 working-tree sources identified in [source-manifest.json](results/source-manifest.json). The baseline ELF is exported from its immutable image and mounted read-only into the fixed runtime image; both use identical runtime libraries. Image IDs: [images.json](results/comparison/images.json).
- Both C++ revisions use 32 workers, `--max-queue 20000`, round-robin, and a five-second connect limit. NGINX uses four event workers and 8192 connection slots per worker. Its six cached idle upstream sockets per worker match the C++ total idle budget of `3 × 8 = 24`. Three identical loopback origins return exactly 64 bytes. Both use HTTP/1.1 persistence, 30-second client idle timeout, five-second upstream idle TTL, and a 512 frontend backlog. The origin's 32768 backlog and explicit namespace TCP limits accommodate the connection burst. TLS and rate limiting are disabled.
- Every cell has three measured 30-second trials after a separate five-second warmup. Before/fixed/NGINX rotate order so each gets each position once. A fresh candidate starts per trial. Builds, correctness tests, perf, and other load tests do not overlap the primary matrix. The ordinary demo is stopped while measuring; its volumes are preserved.
- `wrk -t4 -c1000 -T2s --latency -s /bench/report.lua -d30s http://127.0.0.1:8080/` is the 1000-connection command; the matrix substitutes 100 and 10000. Warmup uses `-d5s`. Exact per-trial argument arrays are in the raw JSON/logs.

These are the recorded commands. The repository already contains `comparison/`; to repeat them, use a new label such as `my-comparison` and match that path in the summary command:

```bash
python3 bench/build.py --ref e6dafa06914110517c60fbd1055a6bb34cf08243 --tag tcp-lb-bench:before
python3 bench/build.py --tag tcp-lb-bench:after
docker compose stop
python3 bench/compare.py --label comparison --connections 100 1000 10000 --repeats 3 --duration 30 --warmup 5
python3 bench/summary.py bench/results/comparison --json bench/results/summary.json
```

See [all reproduction, profiling, progress-check, and restoration commands](README.md).

## All repeated trials

`before` is the Phase 5 ELF, `after` is the fixed Phase 6 ELF, and `nginx` is the four-worker reference. RPS is the mean of completed responses with status below 400, with the minimum/maximum of all three runs. The fixture returns 200, so a reference/proxy-generated 4xx/5xx is excluded from that rate. p50/p99 are the median of each run's wrk percentiles, not a pooled histogram. CPU is the mean candidate process-group CPU percentage (100% = one logical CPU); origin and generator are excluded. RSS is the largest sampled sum of candidate process RSS, not PSS; shared NGINX pages can be counted in the master and several workers.

| Build | Target | Connections requested | Non-error RPS mean [min–max] | p50 / p99 ms | CPU % | Peak RSS MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| comparison | before | 100 | 121,101 [118,878–124,142] | 0.214 / 0.834 | 255.8 | 6.16 |
| comparison | after | 100 | 144,040 [139,798–148,960] | 0.613 / 2.965 | 264.6 | 6.30 |
| comparison | nginx | 100 | 136,457 [131,703–139,444] | 0.624 / 4.335 | 199.2 | 37.78 |
| comparison | before | 1,000 | 112,719 [105,762–117,992] | 0.217 / 0.768 | 247.0 | 6.29 |
| comparison | after | 1,000 | 133,045 [122,901–138,409] | 6.638 / 26.863 | 265.0 | 6.68 |
| comparison | nginx | 1,000 | 95,612 [83,992–102,802] | 11.038 / 52.070 | 188.2 | 47.18 |
| comparison | before | 10,000 | 96,705 [84,539–113,972] | 0.243 / 1.151 | 243.3 | 7.54 |
| comparison | after | 10,000 | 81,083 [71,338–85,965] | 106.115 / 288.164 | 247.4 | 10.93 |
| comparison | nginx | 10,000 | 55,331 [52,549–59,101] | 186.497 / 803.706 | 220.7 | 134.93 |

| Build | Target | Connections requested | Connect / read / write errors | Timeouts | Status errors |
| --- | --- | ---: | ---: | ---: | ---: |
| comparison | before | 100 | 0 / 0 / 0 | 0 | 0 |
| comparison | after | 100 | 0 / 0 / 0 | 31 | 0 |
| comparison | nginx | 100 | 0 / 0 / 0 | 31 | 0 |
| comparison | before | 1,000 | 0 / 0 / 0 | 0 | 0 |
| comparison | after | 1,000 | 0 / 0 / 0 | 0 | 0 |
| comparison | nginx | 1,000 | 0 / 0 / 0 | 39 | 0 |
| comparison | before | 10,000 | 0 / 0 / 0 | 0 | 0 |
| comparison | after | 10,000 | 0 / 0 / 0 | 0 | 0 |
| comparison | nginx | 10,000 | 0 / 0 / 0 | 0 | 0 |

Error counts are summed across the three runs by type. They can overlap and are not combined into a fictional failure percentage. Raw evidence: [all trials](results/comparison/results.json), [summary](results/summary.json), and the adjacent `*-wrk.log` / `*-samples.json` files.

Measured changes within this workload:

- 100 requested connections: proxy mean non-error RPS 121,101 → 144,040 (+18.9%); NGINX 136,457.
- 1,000 requested connections: proxy mean non-error RPS 112,719 → 133,045 (+18.0%); NGINX 95,612.
- 10,000 requested connections: proxy mean non-error RPS 96,705 → 81,083 (-16.2%); NGINX 55,331.

These are observations from three repetitions, not a statistical significance claim or a general NGINX win/loss statement. In particular, the baseline does not give every requested client service. Its lower completed-response percentiles must not be interpreted as better latency for the full client population.

## The bottleneck and finite progress check

The Phase 5 worker owned an entire HTTP client connection. After a successful response, it waited for that same client even when other clients were queued. In the held-idle experiment, all 32 workers were occupied with zero active HTTP requests; 9968 of 10000 connected clients remained queued. That isolates worker ownership from backend capacity or parsing cost.

The separate progress probe opens clients, sends one request per client, retains every socket, and then tries a new control request. Initial replies have a five-second budget; the control has two seconds. It is a finite correctness/progress experiment, not another throughput test.

| Connected clients | Initial 200 before | Initial 200 after | New control before | New control after |
| ---: | ---: | ---: | --- | ---: |
| 100 | 32 | 100 | timeout at 2.008 s | 200 in 0.629 ms |
| 1,000 | 32 | 1,000 | timeout at 2.008 s | 200 in 0.959 ms |
| 10,000 | 32 | 10,000 | timeout at 2.028 s | 200 in 4.205 ms |

Before: all requested TCP connections were established, but only 32 received a response. After: all 10000 received 200; the snapshot had zero occupied workers, zero queued jobs, and 10000 parked clients. Both use the same 32-worker limit. The control request also completes after the fix. Raw evidence: [before](results/fairness-before/results.json), [after](results/fairness-after/results.json).

The fix introduces a bounded HTTP readiness registry, Linux one-shot epoll (macOS poll), and exclusive session handoff. Workers perform a handshake or one complete exchange, then park an idle client. Buffered HTTP/TLS input schedules another turn. Unique readiness tokens avoid descriptor-reuse confusion, and an allocation-free completion list plus a nonblocking pipe transfers ownership. Idle/ready/task storage is bounded by admission; workers join before session/TLS storage is destroyed. L4 remains worker-per-stream. [Design and remaining limits](../docs/phase6-performance.md).

## Profiling evidence

Separate software `cpu-clock` recordings at 99 Hz capture the baseline and fixed proxy under 1000 requested connections. These runs use `--profile` and are excluded from the primary throughput table. Text function reports and wait-channel/queue samples are retained:

- [Baseline perf report](results/profile-before/proxy-c1000-r1-perf.txt), [samples](results/profile-before/proxy-c1000-r1-samples.json).
- [Fixed perf report](results/profile-after/proxy-c1000-r1-perf.txt), [samples](results/profile-after/proxy-c1000-r1-samples.json).

In the recorded profiles, the inclusive `HttpIO::wait` CPU share was 16.84% before and 7.35% after; the fixed dispatcher run path accounted for 4.97%. These are relative CPU-sample shares under profiling, not absolute wait durations or a causal percentage speedup. CPU sampling shows the active forwarding/read/write paths; CPU-clock samples do not measure time asleep. Wait-channel snapshots, queue metrics, and the held-idle experiment supply the blocking/progress evidence. Kernel symbols are restricted inside Docker, so unresolved kernel addresses are not assigned invented function names. The experiment identifies the dominant scheduling limit for the 10k-client goal; it does not claim that every remaining CPU hotspot is eliminated.

## Fully serviceable 32-client control

The three required stress levels exceed the baseline worker count. A separate 32-client control lets both versions serve the full client set. It uses one 30-second trial per target after five-second warmup; it is a diagnostic control, not a three-repetition primary cell.

| Build | Target | Connections requested | Non-error RPS mean [min–max] | p50 / p99 ms | CPU % | Peak RSS MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| serviceable-control | before | 32 | 101,662 [101,662–101,662] | 0.246 / 2.785 | 248.6 | 6.16 |
| serviceable-control | after | 32 | 83,239 [83,239–83,239] | 0.330 / 1.853 | 241.7 | 5.92 |
| serviceable-control | nginx | 32 | 110,427 [110,427–110,427] | 0.239 / 4.370 | 181.0 | 37.02 |

| Build | Target | Connections requested | Connect / read / write errors | Timeouts | Status errors |
| --- | --- | ---: | ---: | ---: | ---: |
| serviceable-control | before | 32 | 0 / 0 / 0 | 0 | 0 |
| serviceable-control | after | 32 | 0 / 0 / 0 | 0 | 0 |
| serviceable-control | nginx | 32 | 0 / 0 / 0 | 16 | 0 |


Raw control: [results](results/serviceable-control/results.json). This single control measured 101,662 → 83,239 RPS for the proxy. It exposes handoff overhead when the old design can already serve every client; it does not establish a general low-concurrency regression from one trial. The scheduling fix therefore has a documented cost as well as a progress benefit.

## NGINX pool-size sensitivity

The primary comparison holds total idle upstream cache capacity at 24. That is a shared resource constraint, not a claim of optimal NGINX tuning. At high event-driven concurrency, a small per-worker cache can cause extra upstream connection churn. A separate one-trial 30-second control raises NGINX's cache from six to 4096 sockets per worker, leaving the CPU budget, origins, and other settings unchanged. Its resource budget is deliberately different; it is excluded from the primary table.

| Build | Target | Connections requested | Non-error RPS mean [min–max] | p50 / p99 ms | CPU % | Peak RSS MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| nginx-pool-control | nginx | 10,000 | 85,710 [85,710–85,710] | 104.245 / 333.017 | 224.3 | 138.31 |

| Build | Target | Connections requested | Connect / read / write errors | Timeouts | Status errors |
| --- | --- | ---: | ---: | ---: | ---: |
| nginx-pool-control | nginx | 10,000 | 0 / 0 / 0 | 0 | 0 |


Raw control: [results](results/nginx-pool-control/results.json), [environment/config hashes](results/nginx-pool-control/environment.json), [alternate config](nginx-large-pool.conf). This control is a tuning sensitivity check, not an equivalent-cache before/after result or a claim that either implementation universally beats NGINX.

## Direct-origin control

The same origin and wrk tools also ran without a proxy, once for 30 seconds at each connection count after five-second warmup. These are controls, not repeated before/after cells. They help expose origin/generator limits; co-location still prevents an independent capacity measurement.

| Build | Target | Connections requested | Non-error RPS mean [min–max] | p50 / p99 ms | CPU % | Peak RSS MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| origin | origin | 100 | 303,180 [303,180–303,180] | 0.279 / 2.504 | 98.1 | 22.30 |
| origin | origin | 1,000 | 223,096 [223,096–223,096] | 4.016 / 27.090 | 98.9 | 22.67 |
| origin | origin | 10,000 | 202,829 [202,829–202,829] | 41.249 / 88.532 | 98.2 | 27.05 |

| Build | Target | Connections requested | Connect / read / write errors | Timeouts | Status errors |
| --- | --- | ---: | ---: | ---: | ---: |
| origin | origin | 100 | 0 / 0 / 0 | 0 | 0 |
| origin | origin | 1,000 | 0 / 0 / 0 | 0 | 0 |
| origin | origin | 10,000 | 0 / 0 / 0 | 652 | 0 |


Raw control: [results](results/origin/results.json), [environment](results/origin/environment.json).

## Limitations and checks

- Requested wrk connections are not a promise of service to every client. Its completed-sample latency histogram and timeout counters can conceal indefinitely unanswered clients. The progress probe is necessary to interpret the old result.
- A necessary eviction of obsolete project build caches occurred during the 1000-client group when host disk space became low. All repetitions are retained, including that interval; no build, correctness test, perf capture, or second load test overlapped the primary matrix. See the host metadata. The environment is not a noise-free laboratory.
- The candidate, generator, and origin share CPU/memory and a Docker VM. CPU scheduling, virtual core placement, request/response size, TCP startup, and connection churn matter. The origin control is not a separate-client-host or production-backend test. Do not compare these numbers with the historical Python workload or the unverified ~9600 RPS claim.
- Common forwarding settings do not make the implementations identical. The C++ proxy keeps active HTTP operations worker bounded and fully buffers responses. NGINX is event driven and has different buffering, per-operation timeouts, and per-worker pools. NGINX does not run this proxy's active HTTP probes or Prometheus instrumentation in this configuration. Both direct access-log output to `/dev/null`; logging implementations differ.
- The fixed proxy can keep idle clients outside workers, but partial messages, TLS handshakes, slow backends, and writes can still occupy workers until their deadlines. Admission is explicitly raised for the benchmark. This does not demonstrate 10000 simultaneous upstream requests, 10000 L4 streams, TLS capacity, open-loop overload behavior, or production availability.
- Exploratory setup errors are retained separately in [preflight](results/preflight/README.md) and excluded from the primary table. They exposed upstream connect timeouts, failed passive recovery, and an error-log storm; the final harness corrected the origin/TCP admission budget and common connect timeout before measurement. A one-worker NGINX pilot was also discarded in favor of four workers matching the assigned CPUs. No fastest-run selection is used.
- Strict native/Linux builds, all original regression suites plus seven new dispatch tests, and ASan/UBSan checks passed. Linux enables leak detection. Detailed final Docker/Prometheus/Grafana and validation evidence is recorded in [validation status](../docs/validation.md).

Phase 6 stops here. Kubernetes and live AWS work are separate phases.
