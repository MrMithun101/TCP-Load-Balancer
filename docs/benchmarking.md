# Benchmark methodology

For the Phase 6 wrk/NGINX comparison, profiling, CPU/RSS, and 100/1k/10k connection matrix, use [bench/README.md](../bench/README.md) and [measured results](../bench/RESULTS.md). The Python tools and checked-in results described below are historical correctness-oriented workloads, not the Phase 6 performance baseline. HTTP now parks complete idle clients outside workers; active operations and L4 streams remain worker bounded.

The benchmark client measures complete HTTP responses through a transparent TCP proxy. It uses Python's standard library; the native experiment also runs Python HTTP backends. This is an accessible correctness/reproducibility workload and can be limited by Python, the client, TCP delayed acknowledgments, scheduler contention, or the host. It is not a proxy saturation measurement.

`tools/benchmark.py` uses a fixed request count, partitions it among threads, and records successful-response latency from before connection/request setup through reading the full body. It accepts status 200 with a nonempty body. It reports errors by exception class, throughput as successful requests divided by total measured wall time, nearest-rank p50/p95/p99 of successful requests, concurrency, warmup count, keep-alive setting, backend response counts, and client platform. Latencies exclude failed requests; always inspect the error rate alongside percentiles. Warmup is sequential and excluded from the measured totals. These are closed-loop clients: results do not characterize open-loop overload.

```bash
make
python3 tools/experiment.py --requests 1000 --output benchmarks/local.json
docker compose up -d --build --wait
python3 tools/benchmark.py --requests 10000 --concurrency 16 --keep-alive \
  --output benchmarks/docker-http.json
python3 tools/compose_smoke.py
```

The native matrix compares round-robin and least-connections with `(workers, clients)` of `(4,4)`, `(32,16)`, and `(32,32)`. Each cell uses a fresh proxy and 1,000 measured requests in the checked-in sample. Do not use persistent concurrency above the worker count for a capacity comparison: waiting clients can time out while workers remain occupied by idle persistent connections.

For credible capacity results, use a separate client host, record CPU/memory/OS/instance type, use a production backend, compare direct-backend and proxied throughput, and repeat runs for at least 30 seconds after warmup. Run both connection-per-request and keep-alive workloads at several concurrency levels. Keep request/response sizes, backend implementation, compiler flags, machine configuration, and strategy fixed when comparing. Report repeated-run variability, errors, p95/p99, and resource usage. Do not select only the highest run. The scripts do not claim to remove load-generator bottlenecks.

The native fault experiment stops backend 0, polls the metrics state, generates a workload against the survivors, recreates backend 0 at the same address, waits for re-entry, then sends another workload. Detection/recovery durations include backend shutdown/start and polling overhead. Those workloads occur **after** observed convergence; they do not establish zero failed requests during the crash window. Active sessions on the crashed backend are expected to fail.

The Compose experiment uses a one-second health interval and 100ms observation polling. Its measured durations include `docker compose stop/start`. The native experiment uses a 100ms interval. Comparing these durations directly would conflate configuration and environment differences.

Checked-in results are local examples, not AWS results. The original README's ~9,600 requests/sec figure used `wrk`, nginx, and a different implementation/environment. No raw log for that run is available here, so it is not a baseline for the new Python workload. Replace or supplement these examples with EC2 results only after collecting them.
