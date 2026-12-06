#!/usr/bin/env python3
"""Fault test the running local Compose stack and verify Prometheus ingestion."""
import argparse
import collections
import datetime
import http.client
import json
from pathlib import Path
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def fetch(port, path="/"):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        conn.request("GET", path, headers={"Connection": "close"})
        response = conn.getresponse()
        body = response.read().decode()
        if response.status != 200:
            raise AssertionError(f"HTTP {response.status}: {body}")
        return body
    finally:
        conn.close()


def wait_for(predicate, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.1)
    raise AssertionError("health state did not converge")


def healthy():
    return sum(line.startswith("tcp_lb_backend_up{") and line.endswith(" 1")
               for line in fetch(9090, "/metrics").splitlines())


def run():
    wait_for(lambda: healthy() == 3)
    initial = collections.Counter(fetch(8080).strip() for _ in range(30))
    assert set(initial) == {"backend-1", "backend-2", "backend-3"}, initial
    started = time.monotonic()
    subprocess.run(["docker", "compose", "stop", "backend1"], cwd=ROOT, check=True)
    try:
        wait_for(lambda: healthy() == 2)
        detection = time.monotonic() - started
        degraded = collections.Counter(fetch(8080).strip() for _ in range(60))
        assert set(degraded) == {"backend-2", "backend-3"}, degraded
    finally:
        started = time.monotonic()
        subprocess.run(["docker", "compose", "start", "backend1"], cwd=ROOT, check=True)
    wait_for(lambda: healthy() == 3)
    recovery = time.monotonic() - started
    restored = collections.Counter(fetch(8080).strip() for _ in range(30))
    assert set(restored) == {"backend-1", "backend-2", "backend-3"}, restored
    def scraped():
        result = json.loads(fetch(9095, '/api/v1/query?query=up%7Bjob%3D%22tcp-load-balancer%22%7D'))
        return any(item["value"][1] == "1" for item in result["data"]["result"])
    wait_for(scraped)
    return {"timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
            "environment": "local Docker Compose; includes docker stop/start and polling overhead",
            "initial_responses": dict(initial), "degraded_responses": dict(degraded),
            "restored_responses": dict(restored), "detection_seconds": round(detection, 6),
            "recovery_seconds": round(recovery, 6), "prometheus_scrape_up": True}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=Path("benchmarks/container-fault.json"))
    args = parser.parse_args()
    report = run()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
