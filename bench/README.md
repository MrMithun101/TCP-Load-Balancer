# Reproducing the Phase 6 comparison

The only host dependencies are Docker with Compose v2, Python 3.9+, Git, and Bash. The benchmark image installs Debian's NGINX, wrk, perf, and diagnostic tools. None is a production proxy dependency. The scripts use Python's standard library.

## Build and run

Run from the repository root. Use the full baseline commit below. The builder exports only the selected revision's C++/headers/CMake files to a temporary context, then adds this revision's benchmark harness. It does not change your checkout.

```bash
python3 bench/build.py --ref e6dafa06914110517c60fbd1055a6bb34cf08243 --tag tcp-lb-bench:before
python3 bench/build.py --tag tcp-lb-bench:after
# Stop only this project's demo while measuring; leave its volumes intact.
docker compose stop
python3 bench/compare.py --label my-comparison --connections 100 1000 10000 --repeats 3 --duration 30 --warmup 5
python3 bench/summary.py bench/results/my-comparison --json bench/results/my-summary.json
```

The default resource budget is four pinned virtual CPUs (`0-3`) and 1536 MiB. `BENCH_CPUS`, `BENCH_CPUSET`, and `BENCH_MEMORY` can override it; record the actual cgroup limits and do not mix budgets in a comparison. CI uses a short two-CPU (`0-1`) smoke check, with no performance threshold.

Output directories must not already exist. Choose a new label for another experiment. The interleaved 27-trial matrix takes about sixteen minutes. `compare.py` exports the baseline ELF from its immutable image to a temporary read-only bind mount in the fixed runtime image. Both C++ revisions therefore use the same libraries, origin, and container. Baseline/fixed/NGINX rotate through all three run-order positions at each concurrency level. The helper removes its export container and temporary binary afterward. Do not compile or run other load tests concurrently with the measured matrix.

`bench/compose.yaml` provides the same isolated Docker resource limits and binds. An equivalent default matrix is:

```bash
BENCH_IMAGE=tcp-lb-bench:after BENCH_LABEL=another-after \
  docker compose -f bench/compose.yaml run --rm benchmark
```

The benchmark starts one NGINX origin process, exposing three identical 64-byte HTTP/1.1 endpoints on loopback, and one candidate at a time. The wrk client is in that same container. The proxy uses 32 workers and storage for 20,000 waiting/parked clients. NGINX uses four event-driven workers with 8,192 connection slots each, allowing it to use the same four assigned virtual CPUs. Its six cached idle upstream sockets per worker give the same total 24-socket cache budget as the C++ proxy. Both get the same container CPU/memory/descriptor limits; worker architecture is a measured difference. The direct-origin control is optional:

```bash
bash bench/run.sh my-origin tcp-lb-bench:after --targets origin --connections 100 1000 10000 --repeats 1 --duration 30 --warmup 5
```

## Profiling

Normal runs need no extra Linux capabilities. Software CPU-clock sampling is requested explicitly by `--profile`; the helper adds `PERFMON` and disables that container's seccomp filter to allow perf events. No privileged container or host sysctl change is required. Perf support still depends on the Docker host's kernel/policy. Preserve a denial if unsupported; do not substitute invented samples.

```bash
bash bench/run.sh my-profile-before tcp-lb-bench:before --targets proxy --connections 1000 --repeats 1 --duration 10 --warmup 5 --profile
bash bench/run.sh my-profile-after tcp-lb-bench:after --targets proxy --connections 1000 --repeats 1 --duration 10 --warmup 5 --profile
```

The primary table uses runs without profiling. CPU-clock profiles, aggregated function reports, worker wait-channel samples, and request/queue metrics provide separate diagnostic evidence. Kernel symbols can be unavailable inside Docker; user-space symbols and stacks remain useful. Binary perf recordings are ignored by Git; text reports are retained.

## Checking progress for every client

wrk is a closed-loop throughput client. Its percentiles describe completed samples; connections still waiting for a worker at test end can be absent. The fairness probe opens clients, sends one request on each, keeps those sockets open, then sends a new control request. It counts which clients actually received a 200 within five seconds and gives the control request two seconds.

```bash
BENCH_PROGRAM=fairness.py bash bench/run.sh my-fairness-before tcp-lb-bench:before
BENCH_PROGRAM=fairness.py bash bench/run.sh my-fairness-after tcp-lb-bench:after
```

This is a finite progress check, not another RPS benchmark. Socket storage stays bounded in both revisions. It directly exposes keep-alive worker monopolization that a high RPS over a small served subset can conceal.

## What the raw files mean

- `environment.json`: kernel/architecture, cgroup limits, process descriptor limits, network sysctls, package/tool versions, proxy binary SHA-256, config hashes, and commands.
- `results.json` and `*-wrk.log`: every repetition, completed response rate, non-error response rate (statuses below 400), p50/p99, and separate connect/read/write/status/timeout counters. The counters can overlap; they are not summed into a fictional failure percentage.
- `*-samples.json`: samples approximately every 250 ms. CPU is total process-group CPU seconds divided by elapsed wall time; 100% is one logical CPU, so it can exceed 100%. RSS sums the candidate's processes (not each thread), excluding origin and generator. Shared NGINX pages can be counted in both master/worker RSS. Peak RSS is a sampled maximum, not kernel high-water accounting.
- p50/p99 use wrk's reported latency histogram, including its correction behavior. They exclude unanswered requests and are not a general end-to-end tail guarantee. The summary uses the mean/min/max of all three non-error RPS runs and the median of their p50/p99 values; it does not pool histograms.
- `preflight/` is diagnostic evidence of the original small upstream backlog and logging storm. Its results are excluded from the primary matrix; its exact old configs are retained. The corrected harness provisions origin admission for the requested load, uses a common five-second connect timeout, and discards request/error log output while preserving client error counters.

The comparison is healthy plaintext GET forwarding: same 64-byte bodies, round-robin upstreams, HTTP/1.1 persistence, 24 cached idle upstream sockets, 30-second client idle timeout, five-second upstream idle TTL, 512 frontend backlog, no TLS, and no rate limiter. Both produce access logs directed to `/dev/null`; implementations and buffering differ. This stock NGINX configuration does not implement the proxy's active HTTP probes or Prometheus instrumentation. The proxy fully buffers responses; NGINX buffering behaves equivalently for this small body, but not all response sizes. NGINX's per-operation timeout semantics also differ from the proxy's absolute backend deadline. These are workload comparisons, not interchangeable feature sets.

The load generator and backend share a four-CPU container quota and the same pinned virtual CPUs with the candidate. Docker Desktop has its own VM limits. Generator/backend CPU, scheduler contention, TCP startup bursts, and host activity can constrain results. This setup does not establish bare-metal capacity, independent-client capacity, 10,000 simultaneous in-flight upstream operations, TLS performance, open-loop overload behavior, AWS performance, or production availability.

Restore the optional interactive demo after measuring:

```bash
TLS_UID=$(id -u) TLS_GID=$(id -g) LB_RATE_RPS=5 LB_RATE_BURST=10 \
  docker compose -f compose.yaml -f compose.tls.yaml up -d --build --wait --wait-timeout 240
```

Measured results and interpretation belong in [RESULTS.md](RESULTS.md). Benchmark flags and results must be reported together.

Configuration references: [NGINX upstream keep-alive semantics](https://nginx.org/en/docs/http/ngx_http_upstream_module.html#keepalive), [proxy buffering/timeouts](https://nginx.org/en/docs/http/ngx_http_proxy_module.html), and [wrk Lua statistics and microsecond units](https://github.com/wg/wrk/blob/master/SCRIPTING).

## Additional diagnostic controls

The recorded results also include a 32-client control, which fits within the old worker count, and a larger-pool NGINX sensitivity check. They each use one 30-second measured trial after five-second warmup, separately from the three-repetition primary matrix.

```bash
python3 bench/compare.py --label my-serviceable-control --connections 32 --repeats 1 --duration 30 --warmup 5
docker run --rm --entrypoint python3 --cpus 4 --cpuset-cpus 0-3 --memory 1536m --pids-limit 512 \
  --ulimit nofile=131072:131072 --sysctl net.core.somaxconn=32768 \
  --sysctl 'net.ipv4.ip_local_port_range=10240 65535' \
  -v "$PWD/bench:/bench:ro" -v "$PWD/bench/results:/results" \
  -v "$PWD/bench/nginx-large-pool.conf:/bench/nginx.conf:ro" \
  tcp-lb-bench:after /bench/run.py --output /results/my-nginx-pool-control \
  --targets nginx --connections 10000 --repeats 1 --duration 30 --warmup 5
```

The alternate NGINX configuration raises the idle cache from six to 4096 sockets per worker. This changes its cache budget; it is a tuning control rather than an equivalent-cache comparison. The primary data and this control are both reported, so a small-cache reference is not presented as the best possible NGINX performance.
