#!/usr/bin/env python3
"""HTTP mode integration tests with real client/upstream sockets; stdlib only."""
import argparse
import concurrent.futures
import http.client
import json
import os
from pathlib import Path
import socket
import socketserver
import subprocess
import sys
import threading
import time
import unittest

import integration as lab


class Backend(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, identity):
        self.identity = identity
        self.connections = 0
        self.lock = threading.Lock()
        super().__init__(("127.0.0.1", 0), Handler)
        self.port = self.server_address[1]
        self.thread = threading.Thread(target=self.serve_forever, kwargs={"poll_interval": .02}, daemon=True)
        self.thread.start()

    def close(self):
        self.shutdown()
        self.server_close()
        self.thread.join(2)

    def handle_error(self, *_):
        pass  # Failure/timeout tests intentionally close sockets mid-exchange.


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        self.request.settimeout(3)
        connection = None
        while True:
            line = self.rfile.readline(16385)
            if not line:
                return  # A TCP-only probe performs no HTTP exchange.
            method, target, _ = line.decode().strip().split(" ")
            headers = {}
            while True:
                line = self.rfile.readline(16385)
                if line == b"\r\n":
                    break
                if not line:
                    return
                name, value = line.decode().split(":", 1)
                headers[name.lower()] = value.strip()
            trailers = {}
            if headers.get("transfer-encoding") == "chunked":
                body = bytearray()
                while True:
                    count = int(self.rfile.readline().split(b";", 1)[0], 16)
                    if not count:
                        break
                    body.extend(self.rfile.read(count))
                    assert self.rfile.read(2) == b"\r\n"
                while True:
                    line = self.rfile.readline()
                    if line == b"\r\n":
                        break
                    name, value = line.decode().split(":", 1)
                    trailers[name.lower()] = value.strip()
                body = bytes(body)
            else:
                body = self.rfile.read(int(headers.get("content-length", 0)))
            if target == "/healthz":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\nok\n")
                return
            if connection is None:
                with self.server.lock:
                    self.server.connections += 1
                    connection = self.server.connections
            if target.startswith("/slow"):
                time.sleep(.35)
            if target == "/drop":
                return
            if target == "/bad-framing":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nxx")
                return
            if target == "/truncate":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nshort")
                return
            if target == "/extra":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nxx")
                return
            if target == "/trickle":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\n")
                for _ in range(20):
                    self.wfile.write(b"x")
                    time.sleep(.04)
                continue
            if target == "/chunk-response":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTrailer: X-Sum\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\nX-Sum: yes\r\n\r\n")
                self.wfile.flush()
                continue
            if target == "/close-framed":
                self.wfile.write(b"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nclose-body")
                return
            if target == "/informational":
                self.wfile.write(b"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\n")
            if target == "/no-content":
                self.wfile.write(b"HTTP/1.1 204 No Content\r\n\r\n")
                self.wfile.flush()
                continue
            payload = json.dumps({"backend": self.server.identity, "connection": connection,
                                  "method": method, "target": target, "headers": headers,
                                  "body": body.decode("latin1"), "trailers": trailers}).encode()
            if target == "/large":
                payload = b"x" * 10000
            status = b"418 Teapot" if target == "/teapot" else b"200 OK"
            close = target == "/close-after" or headers.get("connection") == "close"
            self.wfile.write(b"HTTP/1.1 " + status + b"\r\nContent-Type: application/json\r\nContent-Length: " +
                             str(len(payload)).encode() + b"\r\n" +
                             (b"Connection: close\r\n" if close else b"") +
                             (b"WWW-Authenticate: test\r\n" if target == "/challenge" else b"") + b"\r\n")
            if method != "HEAD":
                self.wfile.write(payload)
            self.wfile.flush()
            if close or target == "/silent-close":
                return


def response(file, head=False):
    line = file.readline()
    if not line:
        raise AssertionError("missing HTTP response")
    status = int(line.split(b" ")[1])
    headers = {}
    while True:
        line = file.readline()
        if line == b"\r\n":
            break
        if not line:
            raise AssertionError("truncated response headers")
        key, value = line.decode().split(":", 1)
        headers[key.lower()] = value.strip()
    body = b""
    if not head and status >= 200 and status not in (204, 304):
        if headers.get("transfer-encoding") == "chunked":
            while True:
                count = int(file.readline().strip(), 16)
                if not count:
                    break
                body += file.read(count)
                assert file.read(2) == b"\r\n"
            while file.readline() != b"\r\n":
                pass
        else:
            body = file.read(int(headers.get("content-length", 0)))
    return status, headers, body


class HttpIntegration(unittest.TestCase):
    def setUp(self):
        self.backends = [Backend(f"http-{i}") for i in range(3)]
        self.addCleanup(self.cleanup_backends)

    def cleanup_backends(self):
        for backend in self.backends:
            backend.close()

    def start(self, *options, ports=None):
        lb = lab.Balancer(ports or [b.port for b in self.backends], "--mode", "http", *options)
        self.addCleanup(lb.close)
        lb.wait_up(len(ports) if ports else 3)
        return lb

    def http(self, lb, target="/", method="GET", body=None, headers=None):
        connection = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=3)
        try:
            connection.request(method, target, body=body, headers={"Connection": "close", **(headers or {})})
            reply = connection.getresponse()
            return reply.status, dict(reply.getheaders()), reply.read()
        finally:
            connection.close()

    def raw(self, lb, wire, head=False):
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(wire)
            with client.makefile("rb") as stream:
                return response(stream, head=head)

    def test_http_routing_uses_host_then_longest_prefix(self):
        lb = self.start("--route", "*,/,2", "--route", "example.test,/,0",
                        "--route", "example.test,/api/,1")
        for host, target, expected in (("EXAMPLE.TEST:8080", "/api/items?x=y", "http-1"),
                                        ("example.test", "/other", "http-0"), ("other.test", "/api/items", "http-2")):
            status, _, body = self.http(lb, target, headers={"Host": host})
            self.assertEqual(status, 200)
            self.assertEqual(json.loads(body)["backend"], expected)

    def test_route_miss_is_404_including_head_without_body(self):
        lb = self.start("--route", "only.test,/api/,0")
        self.assertEqual(self.http(lb, headers={"Host": "unknown"})[0], 404)
        status, headers, body = self.raw(lb, b"HEAD / HTTP/1.1\r\nHost: unknown\r\n\r\n", head=True)
        self.assertEqual(status, 404)
        self.assertEqual(body, b"")
        self.assertEqual(headers["connection"], "close")

    def test_client_keepalive_and_serial_pipelining(self):
        lb = self.start()
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            first = b"GET /one HTTP/1.1\r\nHost: test\r\n\r\n"
            second = b"GET /two HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
            client.sendall(first + second)
            with client.makefile("rb") as stream:
                self.assertEqual(json.loads(response(stream)[2])["target"], "/one")
                self.assertEqual(json.loads(response(stream)[2])["target"], "/two")
                self.assertEqual(stream.read(1), b"")

    def test_sequential_keepalive_and_backend_reuse_across_clients(self):
        lb = self.start(ports=[self.backends[0].port])
        connection = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=3)
        values = []
        try:
            for _ in range(4):
                connection.request("GET", "/")
                reply = connection.getresponse()
                self.assertEqual(reply.status, 200)
                values.append(json.loads(reply.read()))
        finally:
            connection.close()
        later = json.loads(self.http(lb)[2])
        self.assertEqual(len({v["connection"] for v in [*values, later]}), 1)
        self.assertGreaterEqual(lb.value(f'http_lb_backend_reuses_total{{backend="127.0.0.1:{self.backends[0].port}"}}'), 4)

    def test_content_length_partial_reads_and_binary_body(self):
        lb = self.start()
        body = bytes(range(256)) * 16
        wire = b"POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: " + str(len(body)).encode() + b"\r\nConnection: close\r\n\r\n" + body
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            for start in range(0, len(wire), 7):
                client.sendall(wire[start:start+7])
            with client.makefile("rb") as stream:
                status, _, received = response(stream)
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(received)["body"].encode("latin1"), body)

    def test_chunked_body_extensions_and_preserved_trailers(self):
        lb = self.start()
        status, _, body = self.raw(lb, b"POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n3;test=\"a;b\"\r\nabc\r\n2\r\nde\r\n0\r\nX-Sum: yes\r\n\r\n")
        self.assertEqual(status, 200)
        observed = json.loads(body)
        self.assertEqual(observed["body"], "abcde")
        self.assertEqual(observed["trailers"], {"x-sum": "yes"})
        self.assertNotIn("content-length", observed["headers"])

    def test_expect_continue_and_unsupported_expectation(self):
        lb = self.start()
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"POST / HTTP/1.1\r\nHost: test\r\nContent-Length: 3\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n")
            with client.makefile("rb") as stream:
                self.assertEqual(response(stream)[0], 100)
                client.sendall(b"abc")
                status, _, body = response(stream)
                self.assertEqual(status, 200)
                self.assertEqual(json.loads(body)["body"], "abc")
        self.assertEqual(self.raw(lb, b"POST / HTTP/1.1\r\nHost: test\r\nExpect: invalid\r\n\r\n")[0], 417)

    def test_forwarded_headers_id_and_hop_by_hop_removal(self):
        lb = self.start()
        status, headers, body = self.http(lb, headers={"X-Forwarded-For": "spoofed", "X-Request-ID": "my-id_123",
                                                      "Connection": "close, X-Remove", "X-Remove": "secret"})
        self.assertEqual(status, 200)
        forwarded = json.loads(body)["headers"]
        self.assertEqual(forwarded["x-forwarded-for"], "127.0.0.1")
        self.assertEqual(forwarded["x-request-id"], "my-id_123")
        self.assertEqual(headers["x-request-id"], "my-id_123")
        self.assertNotIn("x-remove", forwarded)
        generated = [self.http(lb)[1]["x-request-id"] for _ in range(4)]
        self.assertEqual(len(set(generated)), 4)
        lab.eventually(lambda: b"request_id=my-id_123" in os.pread(lb.log.fileno(), 100000, 0))

    def test_bad_input_limits_and_framing_smuggling_rejected(self):
        lb = self.start("--http-max-header-bytes", "256", "--http-max-body-bytes", "8")
        malformed = [b"GET / HTTP/1.1\r\n\r\n", b"GET / HTTP/1.1\nHost: x\n\n",
                     b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx",
                     b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n",
                     b"GET / HTTP/1.1\r\nHost: x\r\nX-Request-ID: bad id\r\n\r\n"]
        for wire in malformed:
            with self.subTest(wire=wire):
                self.assertEqual(self.raw(lb, wire)[0], 400)
        self.assertEqual(self.raw(lb, b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 9\r\n\r\n")[0], 413)
        self.assertEqual(self.raw(lb, b"GET / HTTP/1.1\r\nHost: x\r\nX: " + b"a"*300 + b"\r\n\r\n")[0], 431)
        self.assertEqual(self.raw(lb, b"GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n\r\n")[0], 501)

    def test_upstream_chunked_close_framed_head_and_bodyless_responses(self):
        lb = self.start(ports=[self.backends[0].port])
        self.assertEqual(self.http(lb, "/chunk-response")[2], b"abcde")
        self.assertEqual(self.http(lb, "/close-framed")[2], b"close-body")
        self.assertEqual(self.http(lb, method="HEAD")[2], b"")
        self.assertEqual(self.http(lb, "/no-content")[0], 204)
        status, _, _ = self.http(lb, "/teapot")
        self.assertEqual(status, 418)

    def test_informational_responses_are_framed_before_final(self):
        lb = self.start()
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"GET /informational HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
            with client.makefile("rb") as stream:
                self.assertEqual(response(stream)[0], 103)
                self.assertEqual(response(stream)[0], 200)

    def test_backend_failure_truncation_and_limit_return_502(self):
        lb = self.start("--http-max-response-bytes", "4096")
        for target in ("/drop", "/truncate", "/bad-framing", "/large", "/extra"):
            with self.subTest(target=target):
                lb.wait_up(3)  # Each case must exercise its response parser, not a previous case's ejection.
                self.assertEqual(self.http(lb, target)[0], 502)

    def test_backend_deadline_is_504_and_client_header_deadline_is_408(self):
        lb = self.start("--http-backend-timeout-ms", "100", "--http-header-timeout-ms", "100")
        self.assertEqual(self.http(lb, "/slow")[0], 504)
        self.assertEqual(self.http(lb, "/trickle")[0], 504)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"GET / HTTP/1.1\r\nHost:")
            with client.makefile("rb") as stream:
                self.assertEqual(response(stream)[0], 408)
        self.assertEqual(self.http(lb)[0], 200)

    def test_pool_discards_closed_sockets_and_does_not_share_authenticated_sessions(self):
        lb = self.start(ports=[self.backends[0].port])
        first = json.loads(self.http(lb, "/close-after")[2])
        next_request = json.loads(self.http(lb)[2])
        self.assertNotEqual(first["connection"], next_request["connection"])
        authenticated = [json.loads(self.http(lb, headers={"Authorization": "Bearer test"})[2]) for _ in range(2)]
        self.assertNotEqual(authenticated[0]["connection"], authenticated[1]["connection"])
        challenge = json.loads(self.http(lb, "/challenge")[2])
        after = json.loads(self.http(lb)[2])
        self.assertNotEqual(challenge["connection"], after["connection"])
        silent = json.loads(self.http(lb, "/silent-close")[2])
        time.sleep(.05)
        self.assertNotEqual(silent["connection"], json.loads(self.http(lb)[2])["connection"])

    def test_pool_ttl_and_disable(self):
        for options in (("--http-pool-idle-ms", "50"), ("--http-pool-size", "0")):
            lb = self.start(*options, ports=[self.backends[0].port])
            first = json.loads(self.http(lb)[2])
            time.sleep(.08)
            second = json.loads(self.http(lb)[2])
            self.assertNotEqual(first["connection"], second["connection"])

    def test_request_metrics_are_per_request_and_separate_from_tcp(self):
        lb = self.start(ports=[self.backends[0].port])
        connection = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=3)
        try:
            for _ in range(3):
                connection.request("GET", "/")
                reply = connection.getresponse()
                self.assertEqual(reply.status, 200)
                reply.read()
        finally:
            connection.close()
        key = f'http_lb_requests_total{{backend="127.0.0.1:{self.backends[0].port}",status="200"}}'
        lab.eventually(lambda: lb.value(key) == 3)
        self.assertEqual(lb.value("tcp_lb_connections_total"), 1)
        self.assertEqual(lb.value("http_lb_request_duration_seconds_count"), 3)
        self.assertEqual(lb.value("http_lb_active_requests"), 0)
        self.assertEqual(lb.value("http_lb_aborted_requests_total"), 0)

    def test_concurrent_clients_do_not_mix_request_ids_or_bodies(self):
        lb = self.start()
        def run(i):
            identity, payload = f"client-{i}", f"body-{i}"
            status, headers, body = self.http(lb, "/echo", "POST", payload, {"X-Request-ID": identity})
            self.assertEqual(status, 200)
            self.assertEqual(headers["x-request-id"], identity)
            self.assertEqual(json.loads(body)["body"], payload)
        with concurrent.futures.ThreadPoolExecutor(max_workers=12) as pool:
            list(pool.map(run, range(60)))

    def test_invalid_http_configuration(self):
        for args in (("--mode", "bad"), ("--route", "bad"), ("--route", "x,/,9"),
                     ("--route", "x,/,0,0"), ("--http-max-header-bytes", "1")):
            result = subprocess.run([lab.BINARY, *args], capture_output=True, timeout=3)
            self.assertEqual(result.returncode, 1)
            self.assertTrue(result.stderr.startswith(b"error:"), result.stderr)
            self.assertNotIn(b"Sanitizer", result.stderr)
            self.assertNotIn(b"runtime error:", result.stderr)

    def test_body_deadline_and_half_closed_client(self):
        lb = self.start("--http-request-timeout-ms", "100")
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\na")
            with client.makefile("rb") as stream:
                self.assertEqual(response(stream)[0], 408)
        with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
            client.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
            client.shutdown(socket.SHUT_WR)
            with client.makefile("rb") as stream:
                self.assertEqual(response(stream)[0], 200)
                self.assertEqual(stream.read(), b"")

    def test_pipelined_bodies_do_not_consume_the_next_request(self):
        lb = self.start()
        for framed in (b"Content-Length: 3\r\n\r\nabc", b"Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n"):
            with socket.create_connection(("127.0.0.1", lb.port), timeout=3) as client:
                client.sendall(b"POST /first HTTP/1.1\r\nHost: x\r\n" + framed +
                               b"GET /second HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
                with client.makefile("rb") as stream:
                    self.assertEqual(json.loads(response(stream)[2])["body"], "abc")
                    self.assertEqual(json.loads(response(stream)[2])["target"], "/second")

    def test_http_connect_exception_and_connect_timeout_are_clean_responses(self):
        for fixture, expected in (("http-connect", 502), ("http-timeout", 504)):
            lb = lab.Balancer([self.backends[0].port], fixture=fixture)
            self.addCleanup(lb.close)
            lb.wait_up(1)
            self.assertEqual(self.http(lb)[0], expected)
            lab.eventually(lambda: lb.value("tcp_lb_active_connections") == 0)
            self.assertIn(f'tcp_lb_backend_active_connections{{backend="127.0.0.1:{self.backends[0].port}"}} 0', lb.metrics())
            if fixture == "http-connect":
                self.assertEqual(self.http(lb)[0], 200)

    def test_slow_log_consumer_does_not_block_http_or_shutdown(self):
        lb = lab.Balancer([self.backends[0].port], "--mode", "http", stdout=subprocess.PIPE)
        self.addCleanup(lb.close)
        lb.wait_up(1)
        # Intentionally never consume the child's stdout pipe. Request processing must keep progressing.
        connection = http.client.HTTPConnection("127.0.0.1", lb.port, timeout=3)
        try:
            for _ in range(600):
                connection.request("GET", "/", headers={"X-Request-ID": "x"*128})
                reply = connection.getresponse()
                self.assertEqual(reply.status, 200)
                reply.read()
        finally:
            connection.close()
        lb.process.terminate()
        self.assertEqual(lb.process.wait(timeout=3), 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=lab.BINARY)
    parser.add_argument("--fault-binary", default=lab.FAULT_BINARY)
    args, remaining = parser.parse_known_args()
    lab.BINARY = str(Path(args.binary).resolve())
    lab.FAULT_BINARY = str(Path(args.fault_binary).resolve())
    unittest.main(argv=[sys.argv[0], *remaining], verbosity=2)
