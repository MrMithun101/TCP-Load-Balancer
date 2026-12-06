#!/usr/bin/env python3
"""Verify the local provisioned Grafana dashboard and every panel's PromQL."""
import http.client
import argparse
import ipaddress
import json
import math
import ssl
from pathlib import Path
import time
import urllib.parse

TLS_CONTEXT = None


def get(port, path, headers=None):
    conn = (http.client.HTTPSConnection("127.0.0.1", port, timeout=3, context=TLS_CONTEXT)
            if port == 8080 and TLS_CONTEXT else http.client.HTTPConnection("127.0.0.1", port, timeout=3))
    try:
        conn.request("GET", path, headers={"Connection": "close", **(headers or {})})
        response = conn.getresponse()
        body = response.read().decode()
        if response.status != 200:
            raise AssertionError(f"HTTP {response.status}: {path}: {body[:300]}")
        return body
    finally:
        conn.close()


def eventually(check, timeout=45):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            result = check()
            if result:
                return result
        except (OSError, http.client.HTTPException, AssertionError):
            pass
        time.sleep(.25)
    raise AssertionError("monitoring did not become ready before the deadline")


def query(expr, grafana=False):
    path = "/api/v1/query?" + urllib.parse.urlencode({"query": expr})
    result = json.loads(get(3000 if grafana else 9095,
                            "/api/datasources/proxy/uid/prometheus" + path if grafana else path))
    assert result["status"] == "success", result
    return result["data"]["result"]


def run(http_mode=False):
    uid = "tcp-lb-http" if http_mode else "tcp-lb-l4"
    prefix = "phase2-http" if http_mode else "phase1"
    if TLS_CONTEXT:
        prefix = "phase3-tls"
    exposition = get(9090, "/metrics")
    assert ("http_lb_requests_total" in exposition) == http_mode, "running proxy mode differs from the requested check"
    eventually(lambda: json.loads(get(3000, "/api/health"))["database"] == "ok")
    dashboard = eventually(lambda: json.loads(get(3000, "/api/dashboards/uid/" + uid)))
    assert dashboard["meta"]["provisioned"], "dashboard was not provisioned"
    eventually(lambda: any(row["value"][1] == "1" for row in query('up{job="tcp-load-balancer"}', grafana=True)))
    if http_mode:
        observed = json.loads(get(8080, "/headers", {"X-Request-ID": "phase2-docker-check", "X-Forwarded-For": "spoofed"}))
        assert observed["x-request-id"] == "phase2-docker-check", observed
        ipaddress.IPv4Address(observed["x-forwarded-for"])
        assert observed["x-forwarded-for"] != "spoofed", observed
        conn = (http.client.HTTPSConnection("127.0.0.1", 8080, timeout=3, context=TLS_CONTEXT)
                if TLS_CONTEXT else http.client.HTTPConnection("127.0.0.1", 8080, timeout=3))
        try:
            for payload in (b"phase2-body-1", b"phase2-body-2"):
                conn.request("POST", "/echo", body=payload)
                reply = conn.getresponse()
                assert reply.status == 200 and reply.read() == payload
                assert reply.getheader("x-request-id")
        finally:
            conn.close()
    # Generate finished sessions after the first scrape so rate/quantile panels receive observations.
    for _ in range(80):
        get(8080, "/")
    family = "http_lb_request_duration_seconds_bucket" if http_mode else "tcp_lb_session_duration_seconds_bucket"
    quantile = f'histogram_quantile(0.99,sum by(le)(rate({family}[1m])))'
    eventually(lambda: any(math.isfinite(float(row["value"][1])) for row in query(quantile)))
    verified = []
    for panel in dashboard["dashboard"]["panels"]:
        for target in panel.get("targets", []):
            expr = target["expr"].replace("$__rate_interval", "1m")
            values = query(expr, grafana=True)
            assert values, f"empty panel: {panel['title']}: {expr}"
            assert all(math.isfinite(float(row["value"][1])) for row in values), panel["title"]
            verified.append({"panel": panel["title"], "query": expr, "series": len(values)})
    output = Path("out")
    output.mkdir(exist_ok=True)
    (output / (prefix + "-metrics.prom")).write_text(get(9090, "/metrics"))
    report = {"dashboard_uid": uid, "provisioned": True,
              "datasource_proxy_verified": True, "panel_queries": verified}
    if TLS_CONTEXT:
        tls_queries = [
            'tls_lb_handshakes_total{job="tcp-load-balancer",status="success"}',
            'tls_lb_handshake_duration_seconds_count{job="tcp-load-balancer"}',
            'histogram_quantile(0.99,sum by(le)(rate(tls_lb_handshake_duration_seconds_bucket{job="tcp-load-balancer"}[1m])))',
        ]
        report["tls_queries"] = []
        for expr in tls_queries:
            def finite_series():
                values = query(expr, grafana=True)
                return values if values and all(math.isfinite(float(row["value"][1])) for row in values) else False
            values = eventually(finite_series)
            report["tls_queries"].append({"query": expr, "series": len(values)})
    (output / (prefix + "-monitoring.json")).write_text(json.dumps(report, indent=2) + "\n")
    print(f"Provisioned dashboard and {len(verified)} queries verified through Grafana's Prometheus datasource.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--http", action="store_true", help="Verify the HTTP dashboard with LB_MODE=http")
    parser.add_argument("--tls-ca", help="Trust this local CA/certificate and use HTTPS for the data listener")
    args = parser.parse_args()
    if args.tls_ca:
        TLS_CONTEXT = ssl.create_default_context(cafile=args.tls_ca)
    run(args.http)
