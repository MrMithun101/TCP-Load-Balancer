#!/usr/bin/env python3
"""Dependency-free demo HTTP backend. Never use this as an application server."""
import argparse
import http.server
import json
import os
import time


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def read_body(self):
        limit = 2 * 1024 * 1024
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            body = bytearray()
            metadata = 0
            while True:
                line = self.rfile.readline(16385)
                metadata += len(line)
                if metadata > 16384 or not line.endswith(b"\r\n"):
                    raise ValueError("chunk metadata limit")
                count = int(line.split(b";", 1)[0], 16)
                if count < 0 or len(body)+count > limit:
                    raise ValueError("body limit")
                if not count:
                    break
                part = self.rfile.read(count)
                if len(part) != count or self.rfile.read(2) != b"\r\n":
                    raise ValueError("truncated chunk")
                body.extend(part)
            while True:
                line = self.rfile.readline(16385)
                metadata += len(line)
                if metadata > 16384 or not line:
                    raise ValueError("trailer limit")
                if line == b"\r\n":
                    return bytes(body)
        count = int(self.headers.get("Content-Length", 0))
        if count < 0 or count > limit:
            raise ValueError("body limit")
        body = self.rfile.read(count)
        if len(body) != count:
            raise ValueError("truncated body")
        return body

    def reply(self, body, content_type="text/plain"):
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("X-Backend", self.server.identity)
        self.end_headers()
        try:
            if self.command != "HEAD":
                self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self):
        try:
            self.read_body()  # Consume even a GET body before reusing an HTTP connection.
        except ValueError:
            self.send_error(400)
            self.close_connection = True
            return
        if self.path.startswith("/slow"):
            time.sleep(0.1)
        if self.path == "/healthz":
            self.reply(b"ok\n")
            return
        body = (self.server.identity + "\n").encode()
        if self.path == "/headers":
            body = json.dumps({"backend": self.server.identity, "host": self.headers.get("Host"),
                               "x-forwarded-for": self.headers.get("X-Forwarded-For"),
                               "x-request-id": self.headers.get("X-Request-ID")}).encode()
            self.reply(body, "application/json")
        else:
            self.reply(body)

    def do_HEAD(self):
        self.do_GET()

    def do_POST(self):
        try:
            body = self.read_body()
        except ValueError:
            self.send_error(400)
            self.close_connection = True
            return
        self.reply(body, "application/octet-stream")

    def log_message(self, *_):
        pass


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 512


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=9091)
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--id", default=os.environ.get("BACKEND_ID", "backend-1"))
    args = parser.parse_args()
    server = Server((args.bind, args.port), Handler)
    server.identity = args.id
    print(f"backend={args.id} port={server.server_port}", flush=True)
    server.serve_forever()
