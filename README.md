# TCP Load Balancer

A high-performance TCP load balancer written in C++17. It distributes incoming client connections across multiple backend servers using **Round Robin** or **Least Connections** strategies, with a connection pool for backend reuse and a thread pool for concurrent request handling.

Tested at **~9,600 requests/sec** with zero errors under `wrk` load testing.

---

## Features

- **Two load balancing strategies** — Round Robin and Least Connections
- **Connection pool** — reuses backend connections instead of creating a new one per request
- **Thread pool** — handles multiple clients concurrently without spawning a thread per connection
- **TCP half-close support** — correctly handles HTTP keep-alive so clients can send multiple requests on the same connection
- **Cross-platform** — uses `epoll` on Linux for scalability, `select` on macOS for compatibility
- **Docker support** — runs with nginx backends out of the box

---

## Architecture

```
Client
  │
  ▼
Listener (port 8080)        ← accepts incoming TCP connections
  │
  ├── ThreadPool             ← dispatches each connection to a worker thread
  │
  ├── Load Balancer          ← picks a backend (Round Robin / Least Connections)
  │
  ├── ConnectionPool         ← acquires a reusable backend connection
  │
  └── Proxy::forward()       ← bidirectionally forwards data between client and backend
            │
            ├── epoll   (Linux)
            └── select  (macOS)
```

<img width="618.75" height="670" alt="image" src="https://github.com/user-attachments/assets/d894f56e-3052-4b3b-badd-140e7c907e4c" />

### File Overview

| File | Responsibility |
|---|---|
| `main.cpp` | Entry point — starts the listener on port 8080 |
| `listener.cpp/h` | Accepts client connections, selects backend, dispatches to thread pool | 
| `proxy.cpp/h` | Bidirectional data forwarding with TCP half-close handling |
| `connection_pool.cpp/h` | Manages a pool of persistent backend connections |
| `thread_pool.cpp/h` | Fixed-size worker thread pool for concurrent connection handling |
| `nginx.conf` | nginx config for Docker — runs 3 backends on ports 9091, 9092, 9093 |
| `Dockerfile` | Builds and runs the proxy + nginx backends in Ubuntu 22.04 |

---


## Getting Started

### Prerequisites

**macOS:**
```bash
brew install cmake
```

**Linux / Ubuntu:**
```bash
apt-get install -y g++ cmake
```

### Build

```bash
cmake -B build && cmake --build build
```

### Run (macOS — manual backends)

Open 3 terminals and start backend servers:
```bash
# Terminal 1
while true; do nc -l 9091; done

# Terminal 2
while true; do nc -l 9092; done

# Terminal 3
while true; do nc -l 9093; done
```

Then start the proxy:
```bash
./build/proxy
```

### Run (Docker — nginx backends included)

```bash
docker build -t tcp-lb .
docker run -it --rm -p 8080:8080 tcp-lb
```

This starts nginx listening on ports 9091, 9092, 9093 and the proxy on port 8080 — all inside the container.

---

## Testing

### Basic request
```bash
curl http://localhost:8080
```

### Load test with wrk
```bash
wrk -t2 -c10 -d5s http://localhost:8080
```

Expected output:
```
~9,600 requests/sec
0 errors
```

---

## Load Balancing Strategies

### Round Robin (default)
Distributes connections evenly across all backends in order: 9091 → 9092 → 9093 → 9091 → ...

### Least Connections
Routes each new connection to whichever backend currently has the fewest active connections. Better for workloads where requests have varying duration.

To switch strategies, pass it to the `Listener` constructor in `main.cpp`:
```cpp
Listener listener(8080, "least-conn");   // Least Connections
Listener listener(8080, "round-robin");  // Round Robin (default)
```

---

## How It Works

### Connection Pool
Backend connections are kept alive and reused across multiple client requests. When a client connects:
1. `acquire()` checks the pool for a healthy idle connection
2. If none exist, it creates a new connection to the backend on demand
3. After the request is done, if the backend connection is still alive it's returned to the pool with `release()` — otherwise it's closed and discarded

### TCP Half-Close
Standard proxies close both connections when either side disconnects. This breaks HTTP keep-alive because nginx closes its connection after sending a response, which would kill the client connection too — causing `wrk` to error on the 2nd request.

This proxy implements proper TCP half-close:
- When one side closes, `shutdown(SHUT_WR)` is called on the other side
- The loop continues until **both** sides are fully done
- This allows clients to send multiple requests on a single connection

### epoll vs select
On Linux, `epoll` is used inside `Proxy::forward()` for efficient I/O multiplexing — it scales to thousands of concurrent connections without degrading. On macOS, `select` is used as a fallback since `epoll` is Linux-only. The switch is handled automatically via `#ifdef __linux__`.

---

## Benchmarks

Tested inside Docker on Apple M-series with `wrk -t2 -c10 -d5s`:

| Metric | Result |
|---|---|
| Requests/sec | ~9,600 |
| Avg latency | 12.93ms |
| Max latency | 139.33ms |
| Total requests | 49,076 in 5s |
| Errors | 0 |
