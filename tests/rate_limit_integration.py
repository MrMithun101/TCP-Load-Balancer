#!/usr/bin/env python3
"""Per-peer HTTP admission tests over real plaintext and verified TLS sockets."""
import argparse
import concurrent.futures
import http.client
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import time
import unittest

import integration as lab
import http_integration as http_lab


class RateLimitIntegration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="tcp-lb-rate-")
        cls.root = Path(cls.directory.name)
        subprocess.run(["bash", str(lab.ROOT / "tools/generate_cert.sh"), str(cls.root)], check=True, capture_output=True)
        cls.cert, cls.key = cls.root / "server.crt", cls.root / "server.key"

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def start(self, *extra, rate="0.001", burst=1):
        backend = http_lab.Backend("rate-backend")
        self.addCleanup(backend.close)
        lb = lab.Balancer([backend.port], "--mode", "http", "--http-rate-limit-rps", str(rate),
                          "--http-rate-limit-burst", str(burst), *extra)
        self.addCleanup(lb.close)
        lb.wait_up(1)
        return lb

    def request(self, lb, method="GET", headers=None, source=None):
        conn = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=4, source_address=(source, 0) if source else None)
        try:
            conn.request(method, "/", headers={"Connection": "close", **(headers or {})})
            response = conn.getresponse()
            return response.status, dict(response.getheaders()), response.read()
        finally:
            conn.close()

    def token_rejections(self, lb):
        return lb.value('http_lb_rate_limited_total{reason="tokens"}')

    def test_disabled_has_no_buckets_and_preserves_plain_http(self):
        lb = self.start("--http-rate-limit-max-ips", "1", rate=0)
        for _ in range(12):
            self.assertEqual(self.request(lb)[0], 200)
        self.assertEqual(lb.value("http_lb_rate_limit_enabled"), 0)
        self.assertEqual(lb.value("http_lb_rate_limit_buckets"), 0)
        self.assertEqual(self.token_rejections(lb), 0)
        self.assertEqual(lb.value("tcp_lb_rate_limited_total"), 0)

    def test_burst_429_headers_metrics_and_no_upstream_work(self):
        lb = self.start(burst=2)
        self.assertEqual(self.request(lb)[0], 200)
        self.assertEqual(self.request(lb)[0], 200)
        upstream = lb.value("tcp_lb_bytes_upstream_total")
        status, headers, body = self.request(lb, headers={"X-Request-ID": "limited-id"})
        self.assertEqual(status, 429)
        self.assertTrue(1 <= int(headers["retry-after"]) <= 1000)
        self.assertEqual(headers["connection"], "close")
        self.assertEqual(headers["cache-control"], "no-store")
        self.assertEqual(headers["x-request-id"], "limited-id")
        self.assertEqual(body, b"429 Too Many Requests\n")
        self.assertEqual(lb.value("tcp_lb_bytes_upstream_total"), upstream)
        lab.eventually(lambda: self.token_rejections(lb) == 1)
        self.assertEqual(lb.value('http_lb_requests_total{backend="none",status="429"}'), 1)
        self.assertEqual(lb.value("http_lb_rate_limit_buckets"), 1)
        self.assertEqual(lb.value("http_lb_rate_limit_enabled"), 1)
        self.assertEqual(lb.value("tcp_lb_rate_limited_total"), 0)
        lab.eventually(lambda: lb.value("http_lb_active_requests") == 0)
        lab.eventually(lambda: b"request_id=limited-id backend=none status=429 delivered=1" in os.pread(lb.log.fileno(), 1048576, 0))

    def test_head_rejection_has_representation_length_and_no_body(self):
        lb = self.start()
        self.assertEqual(self.request(lb)[0], 200)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"HEAD / HTTP/1.1\r\nHost: x\r\n\r\n")
            with client.makefile("rb") as stream:
                status, headers, body = http_lab.response(stream, head=True)
                self.assertEqual(status, 429)
                self.assertEqual(int(headers["content-length"]), len(b"429 Too Many Requests\n"))
                self.assertEqual(body, b"")
                self.assertEqual(stream.read(), b"")

    def test_refill_allows_a_later_request(self):
        lb = self.start(rate=1)
        self.assertEqual(self.request(lb)[0], 200)
        reply = self.request(lb)
        self.assertEqual(reply[0], 429)
        self.assertEqual(reply[1]["retry-after"], "1")
        time.sleep(1.1)
        self.assertEqual(self.request(lb)[0], 200)

    def test_keepalive_and_new_connections_share_one_bucket(self):
        lb = self.start(burst=2)
        conn = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=3)
        try:
            conn.request("GET", "/")
            reply = conn.getresponse(); self.assertEqual(reply.status, 200); reply.read()
            self.assertEqual(self.request(lb)[0], 200)
            conn.request("GET", "/")
            reply = conn.getresponse(); self.assertEqual(reply.status, 429); reply.read()
        finally:
            conn.close()
        self.assertEqual(lb.value("http_lb_rate_limit_buckets"), 1)

    def test_serial_pipeline_charges_each_request_and_stops_after_429(self):
        lb = self.start(burst=2)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"".join(f"GET /{n} HTTP/1.1\r\nHost: x\r\nX-Request-ID: pipe-{n}\r\n\r\n".encode() for n in range(4)))
            with client.makefile("rb") as stream:
                for number, expected in enumerate((200, 200, 429)):
                    status, headers, _ = http_lab.response(stream)
                    self.assertEqual(status, expected)
                    self.assertEqual(headers["x-request-id"], f"pipe-{number}")
                self.assertEqual(stream.read(), b"")
        lab.eventually(lambda: lb.value("http_lb_started_requests_total") == 3)
        self.assertEqual(self.token_rejections(lb), 1)

    def test_forwarded_ip_headers_cannot_change_quota_identity(self):
        lb = self.start()
        self.assertEqual(self.request(lb, headers={"X-Forwarded-For": "198.51.100.1"})[0], 200)
        for value in ("198.51.100.2", "203.0.113.1, 203.0.113.2", "garbage"):
            self.assertEqual(self.request(lb, headers={"X-Forwarded-For": value, "X-Real-IP": value})[0], 429)
        self.assertEqual(lb.value("http_lb_rate_limit_buckets"), 1)

    def test_distinct_source_ips_and_capacity_fail_closed_then_evict(self):
        # Linux routes the loopback /8; some macOS hosts only configure 127.0.0.1.
        with socket.socket() as probe:
            try:
                probe.bind(("127.0.0.2", 0))
            except OSError:
                self.skipTest("a second loopback source IP is not configured on this host")
        lb = self.start()
        a = self.request(lb, source="127.0.0.1")
        b = self.request(lb, source="127.0.0.2")
        self.assertEqual((a[0], b[0]), (200, 200))
        self.assertEqual(json.loads(b[2])["headers"]["x-forwarded-for"], "127.0.0.2")
        self.assertEqual(self.request(lb, source="127.0.0.1")[0], 429)
        self.assertEqual(lb.value("http_lb_rate_limit_buckets"), 2)
        bounded = self.start("--http-rate-limit-max-ips", "1", "--http-rate-limit-idle-ms", "1000", rate=1000)
        self.assertEqual(self.request(bounded)[0], 200)
        full = self.request(bounded, source="127.0.0.2")
        self.assertEqual(full[0], 429)
        self.assertEqual(full[1]["retry-after"], "1")
        self.assertEqual(bounded.value('http_lb_rate_limited_total{reason="capacity"}'), 1)
        time.sleep(1.1)
        self.assertEqual(self.request(bounded, source="127.0.0.2")[0], 200)
        self.assertEqual(bounded.value("http_lb_rate_limit_buckets"), 1)
        self.assertEqual(bounded.value("http_lb_rate_limit_evictions_total"), 1)

    def test_rejects_before_reading_body_or_sending_100_continue(self):
        lb = self.start()
        self.assertEqual(self.request(lb)[0], 200)
        for framing in (b"Content-Length: 10000", b"Transfer-Encoding: chunked"):
            with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
                client.sendall(b"POST / HTTP/1.1\r\nHost: x\r\n" + framing +
                               b"\r\nExpect: 100-continue\r\nX-Request-ID: early-denial\r\n\r\n")
                with client.makefile("rb") as stream:
                    status, headers, _ = http_lab.response(stream)
                    self.assertEqual(status, 429)
                    self.assertEqual(headers["x-request-id"], "early-denial")
                    self.assertEqual(stream.read(), b"")

    def test_admitted_fragmented_fixed_and_chunked_bodies_charge_once(self):
        for framing in (b"Content-Length: 3\r\n\r\na\x00b", b"Transfer-Encoding: chunked\r\n\r\n3\r\na\x00b\r\n0\r\n\r\n"):
            lb = self.start()
            with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
                wire = b"POST / HTTP/1.1\r\nHost: x\r\n" + framing
                for start in range(0, len(wire), 5): client.sendall(wire[start:start+5])
                with client.makefile("rb") as stream:
                    status, _, body = http_lab.response(stream)
                    self.assertEqual(status, 200)
                    self.assertEqual(json.loads(body)["body"], "a\x00b")
                    client.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
                    self.assertEqual(http_lab.response(stream)[0], 429)

    def test_admitted_expect_continue_and_incomplete_body_are_not_refunded(self):
        lb = self.start()
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\nExpect: 100-continue\r\n\r\n")
            with client.makefile("rb") as stream:
                self.assertEqual(http_lab.response(stream)[0], 100)
                client.sendall(b"abc")
                self.assertEqual(http_lab.response(stream)[0], 200)
        self.assertEqual(self.request(lb)[0], 429)
        incomplete = self.start()
        with socket.create_connection(("127.0.0.1", incomplete.port), timeout=3) as client:
            client.sendall(b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\n")
            client.shutdown(socket.SHUT_WR)
            with client.makefile("rb") as stream: self.assertEqual(http_lab.response(stream)[0], 400)
        self.assertEqual(self.request(incomplete)[0], 429)

    def test_bad_headers_and_limits_keep_their_original_errors(self):
        lb = self.start("--http-max-header-bytes", "256", "--http-max-body-bytes", "4")
        self.assertEqual(self.request(lb)[0], 200)
        for wire, expected in ((b"GET / HTTP/1.1\r\n\r\n", 400),
                               (b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\n", 413),
                               (b"GET / HTTP/1.1\r\nHost: x\r\nX: " + b"x"*256+b"\r\n\r\n", 431)):
            with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
                client.sendall(wire)
                with client.makefile("rb") as stream: self.assertEqual(http_lab.response(stream)[0], expected)
        self.assertEqual(self.token_rejections(lb), 0)

    def test_concurrent_workers_share_one_peer_budget(self):
        lb = self.start("--workers", "8", burst=7)
        def run(index):
            status, headers, _ = self.request(lb, headers={"X-Request-ID": f"concurrent-{index}"})
            self.assertEqual(headers["x-request-id"], f"concurrent-{index}")
            return status
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as executor:
            results = list(executor.map(run, range(24)))
        self.assertEqual(results.count(200), 7)
        self.assertEqual(results.count(429), 17)
        lab.eventually(lambda: self.token_rejections(lb) == 17)
        self.assertEqual(lb.value("http_lb_rate_limit_buckets"), 1)

    def test_verified_tls12_and_tls13_apply_the_same_http_admission(self):
        for version in (ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3):
            lb = self.start("--tls-cert", str(self.cert), "--tls-key", str(self.key))
            context = ssl.create_default_context(cafile=str(self.cert))
            context.minimum_version = context.maximum_version = version
            context.set_alpn_protocols(["http/1.1"])
            with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as raw:
                with context.wrap_socket(raw, server_hostname="localhost", suppress_ragged_eofs=False) as client:
                    with client.makefile("rb") as stream:
                        client.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
                        self.assertEqual(http_lab.response(stream)[0], 200)
                        client.sendall(b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 200\r\nExpect: 100-continue\r\n\r\n")
                        status, headers, _ = http_lab.response(stream)
                        self.assertEqual(status, 429)
                        self.assertTrue(1 <= int(headers["retry-after"]) <= 1000)
                    self.assertEqual(client.recv(1), b"")
            self.assertEqual(lb.value("http_lb_started_requests_total"), 2)
            self.assertEqual(lb.value('tls_lb_handshakes_total{status="success"}'), 1)

    def test_invalid_configuration_and_l4_rejects_enabled_http_limit(self):
        cases = [("--http-rate-limit-rps", value) for value in ("nan", "inf", "-1", "0.0001", "1000001", "1x")]
        cases += [(option, "0") for option in ("--http-rate-limit-burst", "--http-rate-limit-max-ips", "--http-rate-limit-idle-ms")]
        cases += [("--http-rate-limit-rps", "1"), ("--http-rate-limit-max-ips", "1000001")]
        for options in cases:
            result = subprocess.run([lab.BINARY, *options], capture_output=True, timeout=5)
            self.assertNotEqual(result.returncode, 0)
            self.assertNotIn(b"event=listening", result.stdout)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=lab.BINARY)
    args, remaining = parser.parse_known_args()
    lab.BINARY = str(Path(args.binary).resolve())
    unittest.main(argv=[sys.argv[0], *remaining], verbosity=2)
