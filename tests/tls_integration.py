#!/usr/bin/env python3
"""TLS real-socket tests using Python's OpenSSL client and the existing L4/HTTP fixtures."""
import argparse
import concurrent.futures
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import socketserver
import ssl
import subprocess
import sys
import tempfile
import time
import unittest

import integration as lab
import http_integration as http_lab

TLS_FIXTURE = str(lab.ROOT / "out/tls_fixture")


class DuplexEcho(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(5)
        while True:
            data = self.request.recv(65536)
            if not data:
                return
            self.request.sendall(data)


class TlsIntegration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="tcp-lb-tls-")
        cls.root = Path(cls.directory.name)
        subprocess.run(["bash", str(lab.ROOT / "tools/generate_cert.sh"), str(cls.root)], check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        cls.cert, cls.key = cls.root / "server.crt", cls.root / "server.key"
        cls.context = ssl.create_default_context(cafile=str(cls.cert))
        cls.context.set_alpn_protocols(["http/1.1"])

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def start(self, mode="http", *extra, backend=None):
        if backend is None:
            backend = http_lab.Backend("tls-backend")
            self.addCleanup(backend.close)
        lb = lab.Balancer([backend.port], "--mode", mode, "--tls-cert", str(self.cert), "--tls-key", str(self.key), *extra)
        self.addCleanup(lb.close)
        lb.wait_up(1)
        return lb

    def connect(self, lb, context=None):
        raw = socket.create_connection(("127.0.0.1", lb.port), timeout=3)
        try:
            return (context or self.context).wrap_socket(raw, server_hostname="localhost", suppress_ragged_eofs=False)
        except BaseException:
            raw.close()
            raise

    def test_certificate_script_san_permissions_and_no_overwrite(self):
        before = hashlib.sha256(self.key.read_bytes()).digest()
        self.assertEqual(self.key.stat().st_mode & 0o777, 0o600)
        result = subprocess.run(["bash", str(lab.ROOT / "tools/generate_cert.sh"), str(self.root)], capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(hashlib.sha256(self.key.read_bytes()).digest(), before)
        lb = self.start()
        for host in ("localhost", "127.0.0.1", "::1"):
            with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as raw:
                with self.context.wrap_socket(raw, server_hostname=host) as client:
                    self.assertTrue(client.getpeercert())

    def test_tls12_tls13_and_http_alpn(self):
        lb = self.start()
        for version in (ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3):
            context = ssl.create_default_context(cafile=str(self.cert))
            context.minimum_version = context.maximum_version = version
            context.set_alpn_protocols(["h2", "http/1.1"])
            with self.connect(lb, context) as client:
                self.assertEqual(client.selected_alpn_protocol(), "http/1.1")
                client.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                with client.makefile("rb") as stream:
                    self.assertEqual(http_lab.response(stream)[0], 200)
                self.assertEqual(client.recv(1), b"")  # Requires close_notify, not ragged EOF.
        context = ssl.create_default_context(cafile=str(self.cert))
        context.set_alpn_protocols(["h2"])
        with self.assertRaises(ssl.SSLError):
            self.connect(lb, context)
        legacy = ssl.create_default_context(cafile=str(self.cert))
        legacy.maximum_version = ssl.TLSVersion.TLSv1_2
        with self.connect(lb, legacy) as client:  # ALPN absent is valid for HTTP/1.1.
            self.assertIsNone(client.selected_alpn_protocol())

    def test_http_pipelining_chunked_ids_and_pooling_over_tls(self):
        lb = self.start()
        wire = (b"POST /one HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nX-Request-ID: tls-1\r\n\r\n"
                b"3\r\na\x00b\r\n0\r\n\r\nGET /two HTTP/1.1\r\nHost: localhost\r\nX-Request-ID: tls-2\r\nConnection: close\r\n\r\n")
        with self.connect(lb) as client:
            for start in range(0, len(wire), 3):
                client.sendall(wire[start:start+3])
            with client.makefile("rb") as stream:
                first, second = http_lab.response(stream), http_lab.response(stream)
                self.assertEqual((first[0], second[0]), (200, 200))
                self.assertEqual(first[1]["x-request-id"], "tls-1")
                self.assertEqual(second[1]["x-request-id"], "tls-2")
                a, b = json.loads(first[2]), json.loads(second[2])
                self.assertEqual(a["body"], "a\x00b")
                self.assertEqual(a["connection"], b["connection"])
                self.assertEqual(a["headers"]["x-forwarded-for"], "127.0.0.1")
            self.assertEqual(client.recv(1), b"")
        lab.eventually(lambda: lb.value('tls_lb_handshakes_total{status="success"}') == 1)
        self.assertEqual(lb.value("http_lb_started_requests_total"), 2)
        self.assertEqual(lb.value("tls_lb_handshake_duration_seconds_count"), 1)
        self.assertEqual(lb.value("tls_lb_active_handshakes"), 0)
        self.assertEqual(lb.value('http_lb_backend_reuses_total{backend="127.0.0.1:' + str(lb_backend_port(lb)) + '"}'), 1)

    def test_fragmented_tls_handshake_and_coalesced_application_data(self):
        lb = self.start()
        incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        client = self.context.wrap_bio(incoming, outgoing, server_hostname="localhost")
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as raw:
            complete = False
            while not complete:
                try:
                    client.do_handshake()
                    complete = True
                except ssl.SSLWantReadError:
                    pass
                if complete:
                    client.write(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                data = outgoing.read()
                # Send the ClientHello in single bytes, and the final handshake flight with HTTP data.
                if not complete:
                    for byte in data:
                        raw.sendall(bytes([byte]))
                else:
                    raw.sendall(data)
                if not complete:
                    incoming.write(raw.recv(65536))
            response = b""
            while b"tls-backend" not in response:
                try:
                    response += client.read(65536)
                except ssl.SSLWantReadError:
                    data = raw.recv(65536)
                    self.assertTrue(data)
                    incoming.write(data)
            self.assertIn(b"HTTP/1.1 200", response)

    def test_l4_full_duplex_large_binary_and_backpressure(self):
        backend = lab.Backend("echo", server_class=lab.EchoServer, handler=DuplexEcho)
        self.addCleanup(backend.close)
        lb = self.start("l4", backend=backend)
        payload = bytes(range(256)) * 8192
        # Large payload with alternating reads/writes exercises many TLS records without client-side races.
        with self.connect(lb) as client:
            actual = bytearray()
            for start in range(0, len(payload), 32768):
                block = payload[start:start+32768]
                client.sendall(block)
                while len(actual) < start+len(block):
                    actual.extend(client.recv(65536))
            self.assertEqual(bytes(actual), payload)
        self.assertNotIn("http_lb_", lb.metrics())

    def test_l4_tls_half_close_drains_before_backend_fin(self):
        backend = lab.Backend("collect", server_class=lab.EchoServer, handler=lab.CollectEcho)
        self.addCleanup(backend.close)
        lb = self.start("l4", backend=backend)
        incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        client = self.context.wrap_bio(incoming, outgoing, server_hostname="localhost")
        payload = b"half-close\x00" * 20000
        with socket.create_connection(("127.0.0.1", lb.port), timeout=4) as raw:
            while True:
                try:
                    client.do_handshake()
                    break
                except ssl.SSLWantReadError:
                    raw.sendall(outgoing.read())
                    incoming.write(raw.recv(65536))
            raw.sendall(outgoing.read())
            client.write(payload)
            try:
                client.unwrap()  # Sends close_notify without closing TCP's receiving direction.
            except ssl.SSLWantReadError:
                pass
            raw.sendall(outgoing.read())
            actual = bytearray()
            while len(actual) < len(payload):
                try:
                    data = client.read(65536)
                    self.assertTrue(data)
                    actual.extend(data)
                except ssl.SSLWantReadError:
                    data = raw.recv(65536)
                    self.assertTrue(data)
                    incoming.write(data)
            self.assertEqual(bytes(actual), payload)

    def test_stalled_handshake_deadline_and_admin_remain_responsive(self):
        lb = self.start("http", "--workers", "2", "--tls-handshake-timeout-ms", "180")
        with socket.create_connection(("127.0.0.1", lb.port), timeout=2) as raw:
            raw.sendall(b"\x16\x03")
            lab.eventually(lambda: lb.value("tls_lb_active_handshakes") == 1)
            self.assertEqual(lb.http("/readyz", metrics=True)[0], 200)
            with self.connect(lb) as client:
                client.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                self.assertIn(b"200 OK", client.recv(4096))
            lab.eventually(lambda: lb.value('tls_lb_handshakes_total{status="timeout"}') == 1)
            self.assertEqual(raw.recv(1), b"")
        lab.eventually(lambda: lb.value("tls_lb_active_handshakes") == 0)
        self.assertEqual(lb.value("http_lb_started_requests_total"), 1)

    def test_invalid_records_plaintext_and_reset_do_not_poison_next_client(self):
        lb = self.start()
        for wire in (b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n", b"\x16\x03\x03\x00\x05wrong"):
            with socket.create_connection(("127.0.0.1", lb.port), timeout=2) as raw:
                raw.sendall(wire)
                try:
                    self.assertNotIn(b"HTTP/1.1 200", raw.recv(1024))
                except ConnectionResetError:
                    pass
        lab.eventually(lambda: lb.value('tls_lb_handshakes_total{status="error"}') == 2)
        with self.connect(lb) as client:
            client.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            self.assertIn(b"200 OK", client.recv(4096))

    def test_unexpected_tcp_eof_is_error_not_clean_tls_eof(self):
        lb = self.start("l4")
        client = self.connect(lb)
        fd = client.detach()
        os.close(fd)  # Deliberately omit close_notify.
        lab.eventually(lambda: lb.value("tcp_lb_proxy_errors_total") == 1)
        self.assertEqual(lb.value('tls_lb_handshakes_total{status="success"}'), 1)
        self.assertEqual(lb.value("http_lb_started_requests_total") if "http_lb_" in lb.metrics() else 0, 0)

    def test_certificate_configuration_fails_before_listening(self):
        other = self.root / "other"
        subprocess.run(["bash", str(lab.ROOT / "tools/generate_cert.sh"), str(other)], check=True, capture_output=True)
        for options in (("--tls-cert", str(self.cert)), ("--tls-key", str(self.key)),
                        ("--tls-cert", str(self.cert), "--tls-key", str(other / "server.key")),
                        ("--tls-cert", str(other / "missing"), "--tls-key", str(self.key)),
                        ("--tls-cert", str(self.cert), "--tls-key", str(self.cert)),
                        ("--tls-handshake-timeout-ms", "0"), ("--tls-shutdown-timeout-ms", "0")):
            result = subprocess.run([lab.BINARY, *options], capture_output=True, timeout=3)
            self.assertNotEqual(result.returncode, 0)
            self.assertNotIn(b"event=listening", result.stdout)

    def test_concurrent_https_sessions_and_shutdown_during_handshake(self):
        lb = self.start("http", "--workers", "8", "--tls-handshake-timeout-ms", "10000")
        def request(index):
            connection = http.client.HTTPSConnection("127.0.0.1", lb.port, timeout=5, context=self.context)
            try:
                connection.request("GET", "/", headers={"X-Request-ID": str(index)})
                reply = connection.getresponse()
                self.assertEqual(reply.status, 200)
                self.assertEqual(reply.getheader("x-request-id"), str(index))
                reply.read()
            finally:
                connection.close()
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as executor:
            list(executor.map(request, range(32)))
        with socket.create_connection(("127.0.0.1", lb.port), timeout=2):
            lab.eventually(lambda: lb.value("tls_lb_active_handshakes") == 1)
            started = time.monotonic()
            lb.process.terminate()
            self.assertEqual(lb.process.wait(timeout=3), 0)
            self.assertLess(time.monotonic()-started, 3)

    def test_small_socket_openssl_retry_and_shutdown_fixture(self):
        chain = self.root / "long-chain.pem"
        chain.write_bytes(self.cert.read_bytes()*24)
        result = subprocess.run([TLS_FIXTURE, str(chain), str(self.key)], capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertIn(b"WANT_READ/WANT_WRITE", result.stdout)


def lb_backend_port(lb):
    for line in lb.metrics().splitlines():
        if line.startswith('tcp_lb_backend_up{backend="127.0.0.1:'):
            return int(line.split(':')[1].split('"')[0])
    raise AssertionError("backend label missing")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=lab.BINARY)
    parser.add_argument("--tls-fixture", default=TLS_FIXTURE)
    args, remaining = parser.parse_known_args()
    lab.BINARY = str(Path(args.binary).resolve())
    TLS_FIXTURE = str(Path(args.tls_fixture).resolve())
    unittest.main(argv=[sys.argv[0], *remaining], verbosity=2)
