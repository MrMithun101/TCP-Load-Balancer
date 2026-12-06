#!/usr/bin/env python3
"""HTTP workload generator for testing a transparent TCP proxy; stdlib only."""
import argparse
import collections
import concurrent.futures
import datetime
import http.client
import json
import math
from pathlib import Path
import platform
import time
from urllib.parse import urlsplit


def benchmark(url, requests=1000, concurrency=16, keep_alive=False, warmup=30):
    target = urlsplit(url)
    if target.scheme != "http" or not target.hostname:
        raise ValueError("expected an http:// URL")
    if min(requests, concurrency) < 1 or warmup < 0:
        raise ValueError("requests/concurrency must be positive and warmup nonnegative")

    def worker(count):
        latencies, errors, backends = [], collections.Counter(), collections.Counter()
        conn = None
        for _ in range(count):
            started = time.perf_counter()
            try:
                if conn is None:
                    conn = http.client.HTTPConnection(target.hostname, target.port or 80, timeout=5)
                conn.request("GET", target.path or "/", headers={} if keep_alive else {"Connection": "close"})
                response = conn.getresponse()
                body = response.read()
                if response.status != 200 or not body:
                    raise RuntimeError(f"HTTP {response.status} or empty body")
                latencies.append((time.perf_counter() - started) * 1000)
                backends[response.getheader("X-Backend", "unknown")] += 1
            except (OSError, http.client.HTTPException, RuntimeError) as error:
                errors[type(error).__name__] += 1
                if conn:
                    conn.close()
                conn = None
            finally:
                if not keep_alive and conn:
                    conn.close()
                    conn = None
        if conn:
            conn.close()
        return latencies, errors, backends

    worker(warmup)
    started = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
        results = list(pool.map(worker, [requests // concurrency + (i < requests % concurrency) for i in range(concurrency)]))
    elapsed = time.perf_counter() - started
    latencies = sorted(value for values, _, _ in results for value in values)
    errors, backends = collections.Counter(), collections.Counter()
    for _, error_counts, backend_counts in results:
        errors.update(error_counts)
        backends.update(backend_counts)

    def percentile(p):
        return round(latencies[max(0, math.ceil(len(latencies) * p) - 1)], 3) if latencies else None

    return {
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "client_platform": platform.platform(), "python": platform.python_version(),
        "url": url, "requests": requests, "warmup_requests": warmup,
        "concurrency": concurrency, "keep_alive": keep_alive,
        "successful_requests": len(latencies), "errors": dict(errors),
        "error_rate": round((requests - len(latencies)) / requests, 6),
        "elapsed_seconds": round(elapsed, 6), "requests_per_second": round(len(latencies) / elapsed, 2),
        "latency_ms": {"p50": percentile(.5), "p95": percentile(.95), "p99": percentile(.99)},
        "backend_responses": dict(backends),
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", default="http://127.0.0.1:8080/")
    parser.add_argument("--requests", type=int, default=1000)
    parser.add_argument("--concurrency", type=int, default=16)
    parser.add_argument("--warmup", type=int, default=30)
    parser.add_argument("--keep-alive", action="store_true")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    report = benchmark(args.url, args.requests, args.concurrency, args.keep_alive, args.warmup)
    rendered = json.dumps(report, indent=2) + "\n"
    print(rendered, end="")
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(rendered)
    raise SystemExit(1 if report["error_rate"] else 0)
