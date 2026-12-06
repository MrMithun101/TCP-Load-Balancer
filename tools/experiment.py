#!/usr/bin/env python3
"""Run isolated native benchmarks and a backend crash/recovery experiment."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
import time
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import integration as lab
from benchmark import benchmark


def run(binary, requests):
    lab.BINARY = str(Path(binary).resolve())
    backends = [lab.Backend(f"backend-{i}") for i in range(3)]
    reports = []
    try:
        for strategy in ("round-robin", "least-conn"):
            for workers, concurrency in ((4, 4), (32, 16), (32, 32)):
                lb = lab.Balancer([b.port for b in backends], "--strategy", strategy, "--workers", str(workers))
                try:
                    lb.wait_up(3)
                    # Persistent clients must not exceed worker count in this architecture.
                    report = benchmark(f"http://127.0.0.1:{lb.port}/", requests, concurrency, True)
                    report.update(strategy=strategy, workers=workers, backend="Python stdlib ThreadingHTTPServer; same host")
                    reports.append(report)
                    print(f"{strategy} workers={workers} concurrency={concurrency}: {report['requests_per_second']} req/s p95={report['latency_ms']['p95']}ms errors={report['error_rate']}", flush=True)
                finally:
                    lb.close()
        lb = lab.Balancer([b.port for b in backends])
        try:
            lb.wait_up(3)
            dead = backends.pop(0)
            start = time.monotonic()
            dead.close()
            lb.wait_up(2)
            detection = time.monotonic() - start
            degraded = benchmark(f"http://127.0.0.1:{lb.port}/", requests, 16, True)
            start = time.monotonic()
            backends.append(lab.Backend("backend-0", dead.port))
            lb.wait_up(3)
            recovery = time.monotonic() - start
            restored = benchmark(f"http://127.0.0.1:{lb.port}/", requests, 16, True)
            fault = {"health_interval_ms": 100, "connect_timeout_ms": 250,
                     "detection_seconds": round(detection, 6), "recovery_seconds": round(recovery, 6),
                     "measurement": "time from initiating server stop/start until polling observes health state; includes polling/server lifecycle overhead",
                     "degraded_workload": degraded, "restored_workload": restored}
        finally:
            lb.close()
    finally:
        for backend in backends:
            backend.close()
    return {"environment": "native loopback; client, proxy and demo backends share one host; not an EC2 result",
            "proxy_binary_sha256": hashlib.sha256(Path(binary).read_bytes()).hexdigest(),
            "binary": str(Path(binary)), "configurations": reports, "fault_experiment": fault}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default="out/proxy")
    parser.add_argument("--requests", type=int, default=1000)
    parser.add_argument("--output", type=Path, default=Path("benchmarks/local.json"))
    args = parser.parse_args()
    result = run(args.binary, args.requests)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(f"Saved {args.output}")
    raise SystemExit(int(any(r["error_rate"] for r in result["configurations"]) or
                         result["fault_experiment"]["degraded_workload"]["error_rate"] > 0 or
                         result["fault_experiment"]["restored_workload"]["error_rate"] > 0))
