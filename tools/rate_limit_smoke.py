#!/usr/bin/env python3
"""Verify a fresh local HTTP/TLS demo configured at 0.001 requests/s and burst 3."""
import argparse
import http.client
import json
import math
from pathlib import Path
import ssl

import monitoring_smoke as monitoring


def run(certificate=None):
    context = ssl.create_default_context(cafile=certificate) if certificate else None
    if context:
        monitoring.TLS_CONTEXT = context
    # Wait for the new configured proxy's sample, rather than a previous instance's up series.
    monitoring.eventually(lambda: any(row["value"][1] == "1" for row in monitoring.query(
        'http_lb_rate_limit_enabled{job="tcp-load-balancer"} == 1 and on(job,instance) '
        '(http_lb_started_requests_total{job="tcp-load-balancer"} == 0)', grafana=True)))
    connection = (http.client.HTTPSConnection("127.0.0.1", 8080, timeout=4, context=context)
                  if context else http.client.HTTPConnection("127.0.0.1", 8080, timeout=4))
    try:
        for number in range(3):
            connection.request("GET", "/headers", headers={"X-Request-ID": f"phase4-allow-{number}",
                                                           "X-Forwarded-For": f"198.51.100.{number+1}"})
            reply = connection.getresponse()
            assert reply.status == 200, "start a fresh proxy with --http-rate-limit-rps 0.001 --http-rate-limit-burst 3"
            body = json.loads(reply.read())
            assert body["x-request-id"] == f"phase4-allow-{number}"
            assert body["x-forwarded-for"] != f"198.51.100.{number+1}"
        before = monitoring.get(9090, "/metrics")
        upstream_before = next(line for line in before.splitlines() if line.startswith("tcp_lb_bytes_upstream_total "))
        connection.request("POST", "/echo", headers={"Content-Length": "1000", "Expect": "100-continue",
                                                       "X-Request-ID": "phase4-denied", "X-Forwarded-For": "203.0.113.9"})
        reply = connection.getresponse()
        assert reply.status == 429
        retry_after = int(reply.getheader("retry-after"))
        assert 1 <= retry_after <= 1000
        assert reply.getheader("connection") == "close" and reply.getheader("cache-control") == "no-store"
        assert reply.getheader("x-request-id") == "phase4-denied"
        assert reply.read() == b"429 Too Many Requests\n"
        # No request body is sent: admission must reject before Continue/body processing.
        connection.request("HEAD", "/", headers={"X-Request-ID": "phase4-head-denied"})
        reply = connection.getresponse()
        assert reply.status == 429 and reply.read() == b""
        assert reply.getheader("x-request-id") == "phase4-head-denied"
    finally:
        connection.close()
    def finished_metrics():
        text = monitoring.get(9090, "/metrics")
        return text if ('http_lb_requests_total{backend="none",status="429"} 2\n' in text and
                        'http_lb_active_requests 0\n' in text) else False
    exposition = monitoring.eventually(finished_metrics)
    upstream_after = next(line for line in exposition.splitlines() if line.startswith("tcp_lb_bytes_upstream_total "))
    assert upstream_before == upstream_after
    assert 'http_lb_rate_limited_total{reason="tokens"} 2\n' in exposition
    assert 'http_lb_rate_limited_total{reason="capacity"} 0\n' in exposition
    assert 'http_lb_requests_total{backend="none",status="429"} 2\n' in exposition
    assert 'http_lb_rate_limit_buckets 1\n' in exposition
    assert 'tcp_lb_rate_limited_total 0\n' in exposition
    monitoring.eventually(lambda: any(math.isfinite(float(row["value"][1])) for row in monitoring.query(
        'histogram_quantile(0.99,sum by(le)(rate(http_lb_request_duration_seconds_bucket[1m])))')))
    dashboard = json.loads(monitoring.get(3000, "/api/dashboards/uid/tcp-lb-http"))
    assert dashboard["meta"]["provisioned"]
    verified = []
    for panel in dashboard["dashboard"]["panels"]:
        for target in panel.get("targets", []):
            expression = target["expr"].replace("$__rate_interval", "1m")
            values = monitoring.query(expression, grafana=True)
            assert values and all(math.isfinite(float(row["value"][1])) for row in values), panel["title"]
            verified.append({"panel": panel["title"], "query": expression, "series": len(values)})
    output = Path("out"); output.mkdir(exist_ok=True)
    prefix = "phase4-tls" if context else "phase4-http"
    (output / (prefix+"-metrics.prom")).write_text(exposition)
    report = {"tls_verified": bool(context), "allowed": 3, "rejected": 2, "retry_after": retry_after,
              "bucket_count": 1, "upstream_unchanged_on_rejection": True, "dashboard_queries": verified}
    (output / (prefix+"-monitoring.json")).write_text(json.dumps(report, indent=2)+"\n")
    print(f"Rate admission, early 429/HEAD, bounded metrics, and {len(verified)} dashboard queries verified ({prefix}).")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tls-ca", help="Use HTTPS and trust the specified local certificate")
    run(parser.parse_args().tls_ca)
