#!/usr/bin/env python3
"""Real HTTP health/ejection/retry faults, including SIGKILL of an in-flight backend process."""
import argparse
import concurrent.futures
import http.client
import http.server
import json
import multiprocessing
import os
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

import integration as lab


class Backend(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, identity, port=0, start=True, entered=None, gate=None):
        self.identity, self.health_path = identity, "/healthz"
        self.health_status, self.health_mode, self.app_mode = 200, "normal", "ok"
        self.lock = threading.Lock()
        self.probes, self.apps = [], []
        self.entered, self.gate = entered or threading.Event(), gate or threading.Event()
        self.app_delay = 0
        self.closed = False
        super().__init__(("127.0.0.1", port), Handler)
        self.port = self.server_address[1]
        self.thread = None
        if start:
            self.thread = threading.Thread(target=self.serve_forever, kwargs={"poll_interval": .02}, daemon=True)
            self.thread.start()

    def close(self):
        if self.closed: return
        self.closed = True
        self.gate.set()
        self.shutdown(); self.server_close()
        if self.thread: self.thread.join(2)

    def handle_error(self, *_):
        pass  # Tests deliberately reset/truncate exchanges.

    def configure(self, **settings):
        with self.lock:
            for key, value in settings.items(): setattr(self, key, value)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_): pass

    def reply(self, status, body):
        self.send_response(status)
        if status != 204: self.send_header("Content-Length", str(len(body)))
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        if self.command != "HEAD" and status != 204: self.wfile.write(body)

    def exchange(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        with self.server.lock:
            if self.path == self.server.health_path:
                self.server.probes.append((time.monotonic(), self.path, self.headers.get("Host")))
                mode, status = self.server.health_mode, self.server.health_status
                health = True
            else:
                health = False
                mode, delay = self.server.app_mode, self.server.app_delay
                record = {"backend": self.server.identity, "method": self.command, "target": self.path,
                          "id": self.headers.get("X-Request-ID"), "body": body.decode("latin1")}
                self.server.apps.append(record)
        if health:
            if mode == "slow": time.sleep(2)
            if mode == "malformed":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nx")
            elif mode == "huge":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\n")
            elif mode == "truncated":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nx")
            elif mode == "chunked":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n")
            elif mode == "close":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nok")
            else: self.reply(status, b"ok")
            self.close_connection = True
            return
        self.server.entered.set()
        if self.path == "/hold": self.server.gate.wait(4)
        if delay: time.sleep(delay)
        if mode == "drop": self.close_connection = True; return
        if mode == "truncate":
            self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\ndiscard-this-partial-response")
            self.close_connection = True; return
        if mode == "info-drop":
            self.wfile.write(b"HTTP/1.1 103 Early Hints\r\nLink: </first-attempt>\r\n\r\n")
            self.close_connection = True; return
        if mode == "malformed":
            self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nx")
            self.close_connection = True; return
        if mode == "slow": time.sleep(.4)
        self.reply(503 if mode == "503" else 200, json.dumps(record).encode())

    do_GET = exchange
    do_HEAD = exchange
    do_POST = exchange


def process_backend(port, identity, entered):
    gate = threading.Event()
    if identity != "process-0": gate.set()
    backend = Backend(identity, port, start=False, entered=entered, gate=gate)
    backend.serve_forever(poll_interval=.02)


class FailoverIntegration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="tcp-lb-failover-")
        cls.root = Path(cls.directory.name)
        subprocess.run(["bash", str(lab.ROOT / "tools/generate_cert.sh"), str(cls.root)], check=True, capture_output=True)
        cls.cert, cls.key = cls.root/"server.crt", cls.root/"server.key"

    @classmethod
    def tearDownClass(cls): cls.directory.cleanup()

    def backend(self, identity="backend"):
        value = Backend(identity); self.addCleanup(value.close); return value

    def start(self, backends, *options, wait=True):
        lb = lab.Balancer([b.port for b in backends], *["--mode", "http", *options])
        self.addCleanup(lb.close)
        if wait: lb.wait_up(len(backends))
        return lb

    def request(self, lb, target="/", method="GET", body=None, identity="phase5", context=None):
        conn = (http.client.HTTPSConnection("127.0.0.1", lb.port, timeout=4, context=context)
                if context else http.client.HTTPConnection("127.0.0.1", lb.port, timeout=4))
        try:
            conn.request(method, target, body=body, headers={"X-Request-ID": identity, "Connection": "close"})
            reply = conn.getresponse()
            return reply.status, dict(reply.getheaders()), reply.read()
        finally: conn.close()

    def metric(self, lb, name, backend):
        return lb.value(f'{name}{{backend="127.0.0.1:{backend.port}"}}')

    def test_http_health_requires_valid_2xx_and_isolates_probe_accounting(self):
        backend = self.backend(); backend.configure(health_status=503)
        lb = self.start([backend], "--eject-backoff-ms", "100", wait=False)
        lab.eventually(lambda: self.metric(lb, "tcp_lb_backend_health_check_failures_total", backend) >= 1)
        self.assertEqual(lb.http("/readyz", metrics=True)[0], 503)
        self.assertEqual(lb.http("/healthz", metrics=True)[0], 200)
        self.assertEqual(lb.value("http_lb_started_requests_total"), 0)
        self.assertEqual(lb.value("tcp_lb_bytes_upstream_total"), 0)
        self.assertEqual(self.metric(lb, "http_lb_backend_attempts_total", backend), 0)
        backend.configure(health_status=204)
        lb.wait_up(1)
        self.assertEqual(len(backend.apps), 0)
        self.assertEqual(self.request(lb)[0], 200)

    def test_custom_probe_target_host_and_bounded_response_framing(self):
        backend = self.backend(); backend.configure(health_path="/ready?check=1", health_mode="chunked")
        lb = self.start([backend], "--http-health-path", "/ready?check=1", "--http-health-host", "health.test:8081")
        self.assertTrue(backend.probes)
        self.assertEqual(backend.probes[0][1:], ("/ready?check=1", "health.test:8081"))
        for mode in ("close", "normal"):
            backend.configure(health_mode=mode)
            before = len(backend.probes)
            lab.eventually(lambda: len(backend.probes) > before)
            self.assertEqual(self.request(lb)[0], 200)

    def test_bad_redirect_oversized_truncated_and_timed_out_health_are_down(self):
        for mode, status in (("normal", 302), ("malformed", 200), ("huge", 200), ("truncated", 200), ("slow", 200)):
            backend = self.backend(mode); backend.configure(health_mode=mode, health_status=status)
            lb = self.start([backend], "--health-timeout-ms", "80", wait=False)
            lab.eventually(lambda: self.metric(lb, "tcp_lb_backend_health_check_failures_total", backend) >= 1)
            self.assertEqual(self.metric(lb, "tcp_lb_backend_up", backend), 0)
            self.assertEqual(self.request(lb)[0], 502)

    def test_active_probe_backoff_and_cooldown_reentry(self):
        backend = self.backend(); backend.configure(health_status=503)
        lb = self.start([backend], "--health-interval-ms", "50", "--eject-backoff-ms", "100", "--eject-max-backoff-ms", "400", wait=False)
        lab.eventually(lambda: len(backend.probes) >= 4)
        times = [probe[0] for probe in backend.probes[:4]]
        for actual, minimum in zip((b-a for a, b in zip(times, times[1:])), (.09, .19, .39)):
            self.assertGreaterEqual(actual, minimum)
        backend.configure(health_status=200)
        lb.wait_up(1)
        self.assertEqual(self.request(lb)[0], 200)

    def test_passive_threshold_survives_good_probes_and_success_resets_it(self):
        backend = self.backend(); backend.configure(app_mode="503")
        lb = self.start([backend], "--passive-failure-threshold", "2", "--eject-backoff-ms", "500")
        self.assertEqual(self.request(lb)[0], 503)
        before = len(backend.probes)
        lab.eventually(lambda: len(backend.probes) > before)
        self.assertEqual(self.metric(lb, "tcp_lb_backend_consecutive_failures", backend), 1)
        backend.configure(app_mode="ok"); self.assertEqual(self.request(lb)[0], 200)
        self.assertEqual(self.metric(lb, "tcp_lb_backend_consecutive_failures", backend), 0)
        backend.configure(app_mode="503"); self.assertEqual(self.request(lb)[0], 503)
        self.assertEqual(self.metric(lb, "tcp_lb_backend_up", backend), 1)
        self.assertEqual(self.request(lb)[0], 503)
        self.assertEqual(self.metric(lb, "tcp_lb_backend_up", backend), 0)
        self.assertGreater(self.metric(lb, "tcp_lb_backend_backoff_seconds", backend), 0)

    def test_get_and_head_retry_once_on_a_different_backend_with_stable_id(self):
        for method in ("GET", "HEAD"):
            bad, good = self.backend("bad"), self.backend("good")
            bad.configure(app_mode="drop")
            lb = self.start([bad, good], "--health-interval-ms", "60000")
            status, headers, body = self.request(lb, method=method, identity="same-request")
            self.assertEqual(status, 200); self.assertEqual(headers["x-request-id"], "same-request")
            self.assertEqual([x["id"] for x in bad.apps+good.apps], ["same-request", "same-request"])
            if method == "GET": self.assertEqual(json.loads(body)["backend"], "good")
            else: self.assertEqual(body, b"")
            self.assertEqual(lb.value("http_lb_retries_total"), 1)
            self.assertEqual(lb.value("http_lb_retry_successes_total"), 1)
            self.assertEqual(lb.value("http_lb_started_requests_total"), 1)
            lab.eventually(lambda: self.metric(lb, "tcp_lb_backend_active_connections", bad) == 0)

    def test_truncated_or_informational_first_reply_is_discarded_before_retry(self):
        for mode in ("truncate", "info-drop"):
            bad, good = self.backend(mode), self.backend("good")
            bad.configure(app_mode=mode)
            lb = self.start([bad, good])
            status, headers, body = self.request(lb)
            self.assertEqual(status, 200)
            self.assertEqual(json.loads(body)["backend"], "good")
            self.assertNotIn("link", headers)
            self.assertNotIn(b"discard-this-partial-response", body)
            self.assertEqual(lb.value("http_lb_retries_total"), 1)

    def test_no_replay_for_post_or_body_bearing_get(self):
        for method, payload in (("POST", b"once"), ("GET", b"once"), ("HEAD", b"once")):
            bad, good = self.backend("bad"), self.backend("good"); bad.configure(app_mode="drop")
            lb = self.start([bad, good])
            self.assertEqual(self.request(lb, method=method, body=payload)[0], 502)
            self.assertEqual(len(bad.apps), 1); self.assertEqual(good.apps, [])
            self.assertEqual(lb.value("http_lb_retries_total"), 0)

    def test_no_retry_for_protocol_errors_or_complete_5xx(self):
        for mode, expected in (("malformed", 502), ("503", 503)):
            bad, good = self.backend("bad"), self.backend("good"); bad.configure(app_mode=mode)
            lb = self.start([bad, good])
            self.assertEqual(self.request(lb)[0], expected)
            self.assertEqual(good.apps, [])
            self.assertEqual(lb.value("http_lb_retries_total"), 0)

    def test_retry_budget_is_two_attempts_and_route_scope_is_preserved(self):
        bad, other, good = self.backend("bad"), self.backend("other"), self.backend("good")
        bad.configure(app_mode="drop"); other.configure(app_mode="drop")
        lb = self.start([bad, other, good], "--health-interval-ms", "60000")
        self.assertEqual(self.request(lb)[0], 502)
        self.assertEqual(len(bad.apps)+len(other.apps), 2); self.assertEqual(good.apps, [])
        self.assertEqual(lb.value("http_lb_retries_total"), 1)
        only = self.start([bad, good], "--route", "*,/,0", "--health-interval-ms", "60000")
        self.assertEqual(self.request(only)[0], 502)
        self.assertEqual(only.value("http_lb_retries_total"), 0)
        self.assertEqual(good.apps, [])

    def test_prewrite_connection_fallback_does_not_replay_post(self):
        dead, good = self.backend("dead"), self.backend("good")
        lb = self.start([dead, good], "--health-interval-ms", "60000")
        dead.close()
        result = self.request(lb, method="POST", body=b"one-copy")
        self.assertEqual(result[0], 200)
        self.assertEqual(json.loads(result[2])["body"], "one-copy")
        self.assertEqual(dead.apps, []); self.assertEqual(len(good.apps), 1)
        self.assertEqual(lb.value("http_lb_retries_total"), 1)

    def test_retry_uses_remaining_absolute_deadline(self):
        bad, slow = self.backend("bad"), self.backend("slow")
        bad.configure(app_mode="drop", app_delay=.06); slow.configure(app_mode="slow")
        lb = self.start([bad, slow], "--http-backend-timeout-ms", "150")
        started = time.monotonic()
        self.assertEqual(self.request(lb)[0], 504)
        self.assertLess(time.monotonic()-started, .7)
        self.assertEqual(lb.value("http_lb_retries_total"), 1)

    def test_old_success_after_ejection_cannot_repopulate_pool_or_recover_health(self):
        backend = self.backend()
        lb = self.start([backend], "--eject-backoff-ms", "2000", "--eject-max-backoff-ms", "2000")
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
            held = executor.submit(self.request, lb, "/hold")
            self.assertTrue(backend.entered.wait(3))
            backend.configure(app_mode="503")
            self.assertEqual(self.request(lb)[0], 503)
            self.assertEqual(self.metric(lb, "tcp_lb_backend_up", backend), 0)
            backend.gate.set()
            self.assertEqual(held.result(timeout=3)[0], 200)
        self.assertEqual(self.metric(lb, "http_lb_backend_idle_connections", backend), 0)
        self.assertEqual(self.metric(lb, "tcp_lb_backend_up", backend), 0)

    def test_client_delivery_failure_does_not_eject_or_retry_backend(self):
        backend = self.backend()
        lb = self.start([backend])
        client = socket.create_connection(("127.0.0.1", lb.port), timeout=3)
        client.sendall(b"GET /hold HTTP/1.1\r\nHost: x\r\n\r\n")
        self.assertTrue(backend.entered.wait(3))
        client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); client.close()
        backend.gate.set()
        lab.eventually(lambda: lb.value("http_lb_aborted_requests_total") == 1)
        self.assertEqual(self.metric(lb, "tcp_lb_backend_up", backend), 1)
        self.assertEqual(self.metric(lb, "http_lb_backend_failures_total", backend), 0)
        self.assertEqual(lb.value("http_lb_retries_total"), 0)

    def test_tls_retry_charges_one_rate_token_and_logs_one_request(self):
        bad, good = self.backend("bad"), self.backend("good"); bad.configure(app_mode="drop")
        lb = self.start([bad, good], "--tls-cert", str(self.cert), "--tls-key", str(self.key),
                        "--http-rate-limit-rps", "0.001", "--http-rate-limit-burst", "1")
        context = ssl.create_default_context(cafile=str(self.cert))
        first = self.request(lb, context=context, identity="retry-with-one-token")
        self.assertEqual(first[0], 200)
        self.assertEqual(self.request(lb, context=context)[0], 429)
        self.assertEqual(lb.value("http_lb_started_requests_total"), 2)
        self.assertEqual(lb.value("http_lb_retries_total"), 1)
        self.assertEqual(lb.value('http_lb_rate_limited_total{reason="tokens"}'), 1)
        lab.eventually(lambda: b"request_id=retry-with-one-token backend=" in os.pread(lb.log.fileno(), 1048576, 0))
        log = os.pread(lb.log.fileno(), 1048576, 0)
        self.assertEqual(log.count(b"request_id=retry-with-one-token "), 1)
        self.assertIn(b"attempts=2", log)

    def test_shutdown_cancels_an_incomplete_http_health_probe(self):
        backend = self.backend(); backend.configure(health_mode="slow")
        lb = self.start([backend], "--health-timeout-ms", "5000", wait=False)
        lab.eventually(lambda: bool(backend.probes))
        lb.process.terminate()
        self.assertEqual(lb.process.wait(timeout=3), 0)

    def test_killed_backend_mid_get_head_load_has_no_visible_failures(self):
        context = multiprocessing.get_context("spawn")
        processes, endpoints = [], []
        entered = context.Event()
        def cleanup():
            for process in processes:
                if process.is_alive(): process.terminate()
                process.join(3)
                if process.is_alive(): process.kill(); process.join()
        self.addCleanup(cleanup)
        for i in range(3):
            port = lab.free_port()
            process = context.Process(target=process_backend, args=(port, f"process-{i}", entered if i == 0 else None))
            process.start(); processes.append(process)
            endpoints.append(type("Endpoint", (), {"port": port})())
        lb = self.start(endpoints, "--http-backend-timeout-ms", "2000")
        def request(number):
            return self.request(lb, "/hold", "GET" if number%2 == 0 else "HEAD", identity=f"kill-{number}")[0]
        # Only the first process holds its response before headers; survivors can keep serving the load.
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as executor:
            futures = [executor.submit(request, number) for number in range(48)]
            self.assertTrue(entered.wait(3))
            processes[0].kill(); processes[0].join(3)
            statuses = [future.result(timeout=5) for future in futures]
        self.assertEqual(statuses, [200]*48)
        self.assertGreaterEqual(lb.value("http_lb_retries_total"), 1)
        lb.wait_up(2)
        self.assertEqual(lb.value("http_lb_aborted_requests_total"), 0)
        print("mid-load SIGKILL: 48 GET/HEAD requests completed with status 200", flush=True)

    def test_invalid_failover_configuration(self):
        cases = [("--http-health-path", "not-origin"), ("--http-health-path", "/bad\r\nheader"),
                 ("--http-health-host", "bad host"), ("--health-timeout-ms", "0"),
                 ("--passive-failure-threshold", "0"), ("--eject-backoff-ms", "0"),
                 ("--eject-backoff-ms", "500", "--eject-max-backoff-ms", "100")]
        for options in cases:
            result = subprocess.run([lab.BINARY, *options], capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 1)
            self.assertNotIn(b"event=listening", result.stdout)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=lab.BINARY)
    args, remaining = parser.parse_known_args()
    lab.BINARY = str(Path(args.binary).resolve())
    unittest.main(argv=[sys.argv[0], *remaining], verbosity=2)
