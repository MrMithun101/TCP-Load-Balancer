#!/usr/bin/env python3
"""Real-socket integration and fault-injection tests; no third-party packages."""
import argparse
import collections
import concurrent.futures
import http.client
import os
from pathlib import Path
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from backend import Handler, Server

BINARY = str(ROOT / "out/proxy")
FAULT_BINARY = str(ROOT / "out/exception_fixture")


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def eventually(predicate, timeout=5):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            result = predicate()
            if result:
                return result
        except (OSError, http.client.HTTPException):
            pass
        time.sleep(0.02)
    raise AssertionError("condition did not become true before deadline")


class Backend:
    def __init__(self, name, port=0, server_class=Server, handler=Handler):
        self.server = server_class(("127.0.0.1", port), handler)
        self.server.identity = name
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
        self.thread.start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=2)


class Balancer:
    def __init__(self, ports, *extra, fixture=None, stdout=None):
        self.port, self.metrics_port = free_port(), free_port()
        while self.port == self.metrics_port:
            self.metrics_port = free_port()
        self.log = tempfile.TemporaryFile(mode="w+")
        command = [
            BINARY, "--port", str(self.port), "--metrics-port", str(self.metrics_port),
            "--backends", ",".join(f"127.0.0.1:{p}" for p in ports),
            "--health-interval-ms", "100", "--idle-timeout-ms", "3000", *extra,
        ]
        if fixture:
            command = [FAULT_BINARY, fixture, str(self.port), str(self.metrics_port), str(ports[0])]
        self.process = subprocess.Popen(command, stdout=self.log if stdout is None else stdout, stderr=self.log)
        try:
            eventually(lambda: self.http("/healthz", metrics=True)[0] == 200)
        except BaseException:
            self.close()
            raise

    def http(self, path="/", metrics=False):
        conn = http.client.HTTPConnection("127.0.0.1", self.metrics_port if metrics else self.port, timeout=3)
        try:
            conn.request("GET", path, headers={"Connection": "close"})
            response = conn.getresponse()
            return response.status, response.read().decode()
        finally:
            conn.close()

    def metrics(self):
        return self.http("/metrics", metrics=True)[1]

    def value(self, metric):
        for line in self.metrics().splitlines():
            if line.startswith(metric + " "):
                return float(line.split()[-1])
        raise AssertionError(f"missing metric: {metric}")

    def wait_up(self, count):
        eventually(lambda: sum(line.startswith("tcp_lb_backend_up{") and line.endswith(" 1")
                               for line in self.metrics().splitlines()) == count)

    def close(self):
        self.process.terminate()
        try:
            code = self.process.wait(timeout=4)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise AssertionError("balancer did not stop within 4 seconds")
        self.log.seek(0)
        output = self.log.read()
        self.log.close()
        if self.process.stdout:
            self.process.stdout.close()
        if code != 0:
            raise AssertionError(f"balancer exited with {code}: {output}")


class CollectEcho(socketserver.BaseRequestHandler):
    def handle(self):
        data = bytearray()
        while True:
            part = self.request.recv(65536)
            if not part:
                break
            data.extend(part)
        if data:
            self.request.sendall(data)


class EchoServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class Integration(unittest.TestCase):
    def setUp(self):
        self.backends = [Backend(f"backend-{i}") for i in range(3)]
        self.addCleanup(self.cleanup_backends)

    def cleanup_backends(self):
        for backend in self.backends:
            backend.close()

    def start(self, *extra, ports=None):
        lb = Balancer(ports or [b.port for b in self.backends], *extra)
        self.addCleanup(lb.close)
        lb.wait_up(len(ports) if ports else len(self.backends))
        return lb

    def test_round_robin_and_metrics(self):
        lb = self.start()
        counts = collections.Counter(lb.http()[1].strip() for _ in range(30))
        self.assertEqual(counts, {f"backend-{i}": 10 for i in range(3)})
        eventually(lambda: lb.value("tcp_lb_active_connections") == 0)
        text = lb.metrics()
        self.assertNotIn("} -", text)
        self.assertIn("tcp_lb_backend_connect_seconds_count 30", text)
        self.assertEqual(lb.value("tcp_lb_connections_total"), 30)
        self.assertEqual(lb.http("/missing", metrics=True)[0], 404)

    def test_keep_alive_and_session_isolation(self):
        lb = self.start()
        def session(_):
            conn = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=3)
            try:
                bodies = []
                for _ in range(4):
                    conn.request("GET", "/")
                    response = conn.getresponse()
                    self.assertEqual(response.status, 200)
                    bodies.append(response.read())
                self.assertEqual(len(set(bodies)), 1)
            finally:
                conn.close()
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            list(pool.map(session, range(24)))
        self.assertEqual(lb.process.poll(), None)

    def test_half_close_large_binary_payload_and_backpressure(self):
        echo = Backend("echo", server_class=EchoServer, handler=CollectEcho)
        self.backends.append(echo)
        lb = self.start(ports=[echo.port])
        payload = os.urandom(2 * 1024 * 1024 + 17)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=5) as client:
            client.sendall(payload)
            client.shutdown(socket.SHUT_WR)
            time.sleep(0.1)  # let the backend fill the proxy's downstream buffer
            received = bytearray()
            while True:
                part = client.recv(16384)
                if not part:
                    break
                received.extend(part)
        self.assertEqual(received, payload)
        eventually(lambda: lb.value("tcp_lb_bytes_downstream_total") == len(payload))
        self.assertEqual(lb.value("tcp_lb_bytes_upstream_total"), len(payload))

    def test_least_connections_reserves_and_releases(self):
        # These deliberately idle sessions must outlive slow sanitizer/metrics checks; idle expiry is tested separately.
        lb = self.start("--strategy", "least-conn", "--idle-timeout-ms", "15000")
        held = []
        try:
            for _ in range(3):
                sock = socket.create_connection(("127.0.0.1", lb.port), timeout=2)
                held.append(sock)
                # Finish a keep-alive exchange before testing release. Closing an
                # incomplete request permits a half-close response/drain, so it is
                # not a deterministic completed-session barrier on slow runners.
                sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
                response = http.client.HTTPResponse(sock)
                try:
                    response.begin()
                    self.assertEqual(response.status, 200)
                    self.assertEqual(response.read().decode().strip(), f"backend-{len(held)-1}")
                finally:
                    response.close()
                eventually(lambda: lb.value("tcp_lb_active_connections") == len(held))
            eventually(lambda: lb.metrics().count("tcp_lb_backend_active_connections{") == 3)
            held[0].close()
            eventually(lambda: lb.value("tcp_lb_active_connections") == 2)
            for _ in range(5):
                self.assertEqual(lb.http()[1].strip(), "backend-0")
                eventually(lambda: lb.value("tcp_lb_active_connections") == 2)
        finally:
            for sock in held:
                sock.close()

    def test_passive_failure_retries_before_forwarding(self):
        lb = self.start("--health-interval-ms", "60000")
        dead = self.backends.pop(0)
        dead.close()
        counts = collections.Counter(lb.http()[1].strip() for _ in range(12))
        self.assertEqual(set(counts), {"backend-1", "backend-2"})
        self.assertEqual(lb.value("tcp_lb_no_backend_total"), 0)
        self.assertIn(f'tcp_lb_backend_connect_failures_total{{backend="127.0.0.1:{dead.port}"}} 1', lb.metrics())

    def test_active_failure_detection_and_recovery(self):
        # This recovery test includes survivor traffic during the outage; bound cooldown below its five-second wait.
        # Dedicated health/failover tests separately verify the full configurable exponential backoff.
        lb = self.start("--eject-max-backoff-ms", "1000")
        dead = self.backends.pop(0)
        port = dead.port
        started = time.monotonic()
        dead.close()
        lb.wait_up(2)
        detection = time.monotonic() - started
        self.assertLess(detection, 3)
        self.assertTrue(all(lb.http()[1].strip() != "backend-0" for _ in range(12)))
        started = time.monotonic()
        self.backends.append(Backend("backend-0", port))
        lb.wait_up(3)
        recovery = time.monotonic() - started
        self.assertIn("backend-0", [lb.http()[1].strip() for _ in range(9)])
        print(f"fault experiment: detection={detection:.4f}s recovery={recovery:.4f}s", flush=True)

    def test_all_backends_down_readiness_and_fast_rejection(self):
        lb = self.start()
        while self.backends:
            self.backends.pop().close()
        lb.wait_up(0)
        self.assertEqual(lb.http("/healthz", metrics=True)[0], 200)
        self.assertEqual(lb.http("/readyz", metrics=True)[0], 503)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=2) as sock:
            self.assertEqual(sock.recv(1), b"")
        eventually(lambda: lb.value("tcp_lb_no_backend_total") == 1)

    def test_queue_is_bounded_and_shutdown_closes_idle_clients(self):
        lb = self.start("--workers", "1", "--max-queue", "1")
        clients = []
        try:
            clients.append(socket.create_connection(("127.0.0.1", lb.port), timeout=2))
            eventually(lambda: lb.value("tcp_lb_active_connections") == 1)
            clients.extend(socket.create_connection(("127.0.0.1", lb.port), timeout=2) for _ in range(8))
            eventually(lambda: lb.value("tcp_lb_rejected_connections_total") >= 1)
            self.assertLessEqual(lb.value("tcp_lb_queued_connections"), 1)
            lb.process.terminate()
            self.assertEqual(lb.process.wait(timeout=3), 0)
        finally:
            for sock in clients:
                sock.close()

    def test_idle_timeout_and_abrupt_disconnect(self):
        lb = self.start("--idle-timeout-ms", "200")
        with socket.create_connection(("127.0.0.1", lb.port), timeout=2) as sock:
            self.assertEqual(sock.recv(1), b"")
        eventually(lambda: lb.value("tcp_lb_idle_timeouts_total") == 1)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=2) as sock:
            sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        time.sleep(0.05)
        self.assertEqual(lb.http()[0], 200)

    def test_invalid_configuration(self):
        for args in (["--strategy", "unknown"], ["--port", "0"], ["--workers", "0"],
                     ["--backends", "bad"], ["--backends", "127.0.0.1:1,"], ["--backends", ""],
                     ["--backends", "127.0.0.1:1,127.0.0.1:1"], ["--unknown", "1"], ["--port"]):
            with self.subTest(args=args):
                # Allow instrumented process startup/exit; this checks CLI rejection, not a network deadline.
                result = subprocess.run([BINARY, *args], capture_output=True, timeout=5)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertTrue(result.stderr.startswith(b"error:"), result.stderr)
                self.assertNotIn(b"Sanitizer", result.stderr)
                self.assertNotIn(b"runtime error:", result.stderr)

    def test_connect_exception_releases_backend_reservation(self):
        lb = Balancer([self.backends[0].port], fixture="connect")
        self.addCleanup(lb.close)
        lb.wait_up(1)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=2) as sock:
            self.assertEqual(sock.recv(1), b"")
        eventually(lambda: lb.value("tcp_lb_proxy_errors_total") == 1)
        text = lb.metrics()
        self.assertIn(f'tcp_lb_backend_active_connections{{backend="127.0.0.1:{self.backends[0].port}"}} 0', text)
        self.assertIn('status="internal_error"} 1', text)
        self.assertEqual(lb.value("tcp_lb_active_connections"), 0)
        self.assertEqual(lb.http()[0], 200)

    def test_background_exception_is_joined_and_reported(self):
        port, admin = free_port(), free_port()
        while admin == port:
            admin = free_port()
        result = subprocess.run([FAULT_BINARY, "health", str(port), str(admin), str(self.backends[0].port)],
                                capture_output=True, text=True, timeout=4)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("event=background_error service=health", result.stderr)
        self.assertIn("all threads joined", result.stderr)
        self.assertNotIn("Sanitizer", result.stderr)
        self.assertNotIn("runtime error:", result.stderr)

    def test_live_bytes_are_visible_before_session_completion(self):
        lb = self.start()
        conn = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=3)
        self.addCleanup(conn.close)
        conn.request("GET", "/")
        response = conn.getresponse()
        self.assertEqual(response.status, 200)
        self.assertTrue(response.read())
        self.assertEqual(lb.value("tcp_lb_active_connections"), 1)
        self.assertEqual(lb.value("tcp_lb_completed_connections_total"), 0)
        self.assertGreater(lb.value("tcp_lb_bytes_upstream_total"), 0)
        self.assertGreater(lb.value("tcp_lb_bytes_downstream_total"), 0)

    def test_admin_slow_clients_do_not_block_scrapes(self):
        lb = self.start()
        slow = []
        try:
            for _ in range(16):
                sock = socket.create_connection(("127.0.0.1", lb.metrics_port), timeout=2)
                sock.sendall(b"GET /metrics HTTP/1.1\r\nX-Slow:")
                slow.append(sock)
            # The HTTP helper has a 3s deadline; servicing 16 slow clients serially would exceed it.
            self.assertEqual(lb.http("/healthz", metrics=True)[0], 200)
            self.assertIn("tcp_lb_connections_total", lb.metrics())
            self.assertEqual(lb.http()[0], 200)
        finally:
            for sock in slow:
                sock.close()

    def test_scrapes_during_load_have_valid_histograms_and_l4_names(self):
        lb = self.start()
        def load():
            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                list(pool.map(lambda _: lb.http(), range(80)))
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            work = pool.submit(load)
            for _ in range(12):
                text = lb.metrics()
                names = [line.split()[0].split("{")[0] for line in text.splitlines() if line and not line.startswith("#")]
                self.assertFalse(any("http" in name or "request" in name for name in names))
                self.assertIn("tcp_lb_rate_limited_total 0", text)
                for family in ("tcp_lb_session_duration_seconds", "tcp_lb_backend_connect_seconds"):
                    buckets = [float(line.split()[-1]) for line in text.splitlines() if line.startswith(family + "_bucket{")]
                    count = next(float(line.split()[-1]) for line in text.splitlines() if line.startswith(family + "_count "))
                    self.assertEqual(buckets, sorted(buckets))
                    self.assertEqual(buckets[-1], count)
            work.result()
        eventually(lambda: lb.value("tcp_lb_completed_connections_total") == 80)
        self.assertEqual(lb.value("tcp_lb_session_duration_seconds_count"), 80)
        self.assertEqual(lb.value("tcp_lb_proxy_errors_total"), 0)

    def test_active_probe_failures_are_counted(self):
        lb = self.start()
        dead = self.backends.pop(0)
        dead.close()
        lb.wait_up(2)
        key = f'tcp_lb_backend_health_check_failures_total{{backend="127.0.0.1:{dead.port}"}}'
        eventually(lambda: any(line.startswith(key + " ") and float(line.split()[-1]) >= 1
                               for line in lb.metrics().splitlines()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=BINARY)
    parser.add_argument("--fault-binary", default=FAULT_BINARY)
    args, remaining = parser.parse_known_args()
    BINARY = str(Path(args.binary).resolve())
    FAULT_BINARY = str(Path(args.fault_binary).resolve())
    unittest.main(argv=[sys.argv[0], *remaining], verbosity=2)
