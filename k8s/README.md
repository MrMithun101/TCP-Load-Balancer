# Kubernetes demo (Phase 7)

Two proxy replicas forward to three independently managed backends through stable
ClusterIP Services. Each backend has its own Service because the proxy resolves
hostnames only at startup. Replacing a backend Pod preserves that Service IP;
recreating a Service with a different ClusterIP requires restarting the proxies.
This is a local deployment exercise, not an EKS deployment or a production HA claim.

## Reproduce the acceptance test

Requires Python 3.9+, Bash, OpenSSL, Docker Engine with API 1.48+ (platform-specific
image export), kubectl, and kind v0.33.0. The pinned node is Kubernetes v1.35.8;
use kubectl within one minor version of that server. Both arm64 and amd64 are
supported. Allow roughly 4 GiB of Docker memory and at least 8 GiB of free host disk;
pause other demo stacks if resources are tight. No cloud account is needed.

```bash
python3 k8s/kind-test.py --output out/kind-test
```

The runner creates **only** `tcp-lb-phase7`, builds the existing Dockerfile runtime
and backend targets, loads native-platform image archives, and uses its own
`out/kind-test/kubeconfig` with an explicit context on every kubectl command.
The node image is pinned by digest in [kind.yaml](kind.yaml). It refuses an existing
cluster name by default, never changes your default kubeconfig, and deletes its
cluster on success or failure. Use a new output directory for each run to preserve
evidence. CI runs the same acceptance script and uploads a safe allowlist of
results/logs, excluding the kubeconfig and generated TLS key.

```bash
# Keep the cluster for inspection; delete it yourself after use.
python3 k8s/kind-test.py --keep-cluster --output out/kind-inspect
export KUBECONFIG="$PWD/out/kind-inspect/kubeconfig"
kubectl --context kind-tcp-lb-phase7 -n tcp-lb get pods,services
kind delete cluster --name tcp-lb-phase7
```

For a deliberately retained test cluster, `--reuse-cluster --keep-cluster
--kubeconfig PATH` explicitly opts into reconfiguring that cluster. `--skip-build`
is only for images already loaded into it. Never point this runner at a shared
cluster: its tests scale all demo backends to zero and deliberately break a
liveness probe. The automatically created cluster is the safe default.

## Inspect or deploy manually

Build/load the images as the runner does, then use the dedicated kubeconfig:

```bash
kubectl --context kind-tcp-lb-phase7 apply -k k8s/base
kubectl --context kind-tcp-lb-phase7 apply -k k8s/monitoring
kubectl --context kind-tcp-lb-phase7 -n tcp-lb rollout status deployment/tcp-lb
kubectl --context kind-tcp-lb-phase7 -n tcp-lb port-forward --address=127.0.0.1 service/tcp-lb 8080:8080
# Another terminal, same kubeconfig:
kubectl --context kind-tcp-lb-phase7 -n tcp-lb port-forward --address=127.0.0.1 service/prometheus 9095:9090
curl http://127.0.0.1:8080/
```

All Services use ClusterIP. There is no Ingress, public LoadBalancer, cloud resource,
or host-port mapping. Port-forward is a local inspection convenience and bypasses
normal Service endpoint selection; the test separately makes an in-cluster request
through the traffic Service and inspects EndpointSlice readiness.

The base is HTTP. Apply **one** overlay to select a different demo configuration:

| Kustomize directory | Behavior |
| --- | --- |
| `base` | HTTP, round robin, limits disabled |
| `overlays/l4` | Opaque TCP, limits disabled |
| `overlays/http-routes` | `example.test` + `/api/` selects backend 2; wildcard selects all |
| `overlays/tls` | HTTP behind verified frontend TLS |
| `overlays/tls-l4` | Opaque TCP after frontend TLS termination |
| `overlays/rate-limited` | HTTP, 0.001 requests/s, burst 3, 64 buckets per replica |
| `overlays/tls-rate-limited` | Same diagnostic quota after TLS termination |

The very low rate is for deterministic rejection tests. For normal use, edit
[base/proxy.env](base/proxy.env) or add a ConfigMapGenerator merge in your own
overlay. ConfigMap content hashes change the Pod template and trigger a rollout.
The demo runs four workers per replica with 128 queued slots; these resource
limits/settings are unrelated to the Phase 6 benchmark capacity measurements.

TLS overlays require a Secret created separately; no private key is checked in:

```bash
bash tools/generate_cert.sh out/k8s-certs
kubectl --context kind-tcp-lb-phase7 -n tcp-lb create secret tls tcp-lb-tls \
  --cert=out/k8s-certs/server.crt --key=out/k8s-certs/server.key
kubectl --context kind-tcp-lb-phase7 apply -k k8s/overlays/tls
kubectl --context kind-tcp-lb-phase7 -n tcp-lb rollout status deployment/tcp-lb
curl --cacert out/k8s-certs/server.crt https://127.0.0.1:8080/
```

Certificates are read at process startup. Updating a Secret requires
`kubectl ... rollout restart deployment/tcp-lb`; there is no automatic certificate
reload. The Secret volume is read-only, mode 0440, accessible to non-root UID/GID
10001 through fsGroup. The seven-day self-signed certificate is for localhost
only. Upstream and admin traffic remain plaintext inside this local namespace.

## Probes and lifecycle

All probes address named port `admin` (9090), never the optionally encrypted data
port. Startup waits for `/healthz` (up to 60 failed one-second probes). Liveness
checks `/healthz` every five seconds with three failures before restart. Readiness
checks `/readyz` every two seconds with two failures before endpoint withdrawal.
The handler requires at least one healthy, eligible backend for readiness; liveness
remains successful during a backend outage. Backend readiness/liveness use their
own HTTP `/healthz`. Readiness recovery follows active health checks and bounded
backoff, not a fixed instantaneous deadline.

Rolling updates allow one surge and no unavailable replicas, with a preferred
spread across nodes. A three-second preStop sleep gives endpoint changes time to
propagate; SIGTERM then cancels active sessions. This does **not** provide full
connection draining or guarantee uninterrupted long-lived TCP sessions. The
single-node kind test cannot establish cross-node or control-plane availability.

Pods have requests/limits, non-root users, read-only root filesystems, dropped
capabilities, no privilege escalation, and RuntimeDefault seccomp under a namespace
with restricted Pod Security enforcement. Application Pods do not receive service
account tokens. There is no persistent storage or NetworkPolicy in this demo.

## Prometheus and metric semantics

Optional [monitoring](monitoring/) runs Prometheus v3.2.1 with a namespace-only Role
that can list/watch/get Pods. It cannot read Secrets. Pod discovery selects the
proxy label, scrape annotation, and named admin port, yielding one target per
replica rather than sampling a load-balanced Service. Unready proxies remain
scrape targets during backend outages. The admin Service also publishes unready
addresses for diagnostics; application clients should use the traffic Service.
If changing the fixed `tcp-lb` namespace, also change discovery and RoleBinding.

Prometheus uses a bounded, disposable emptyDir (256 MiB), one-hour/64 MB retention
and 16 MB WAL segments. History disappears on Pod replacement. This is enough for
the exercise, not durable monitoring. Grafana remains available in the separate
Compose demo; the Kubernetes task does not require a second Grafana installation.

Useful queries:

```promql
up{job="tcp-load-balancer"}
sum by (pod) (tcp_lb_backend_up{job="tcp-load-balancer"})
sum by (pod) (rate(http_lb_requests_total{job="tcp-load-balancer"}[1m]))
sum by (pod) (rate(http_lb_rate_limited_total{job="tcp-load-balancer"}[1m]))
sum by (pod) (rate(tls_lb_handshakes_total{job="tcp-load-balancer"}[1m]))
```

`tcp_lb_*` measures transport/backend state; `http_lb_*` measures HTTP requests,
attempts and quota decisions and is absent in L4; `tls_lb_*` measures handshakes
and is absent without TLS. Health probes are excluded from application request
and backend-attempt counters. Quotas and bounded storage are **per peer IP per
proxy process**. Two replicas do not share a global quota. Kubernetes SNAT and
port-forward may change the observed peer address; forwarded headers do not
change the quota key. Do not claim original-client fairness without validating
the intended network topology.

## What the test verifies

Thirteen checks cover server-side dry-run validation of every overlay; restricted
Pods; HTTP forwarding/IDs/peer header handling, keep-alive POSTs and idle clients;
two distinct Prometheus targets and real request ingestion; backend Pod replacement
with stable Service IP; partial and total backend outages; zero ready traffic
endpoints with no proxy restarts during outage and continued scraping; kubelet
restart after a deliberately failing liveness probe; recovery; Host/path routes;
L4 metric separation; certificate-verified TLS 1.2/1.3 in HTTP and L4; early
429/Retry-After including body-free Expect and HEAD rejections in HTTP and TLS;
and restoration to HTTP. Existing native/Linux suites retain detailed parser,
backpressure, retries, half-close, limits, and sanitizer coverage.

Results live in the selected ignored output directory. See the current
[validation record](../docs/validation.md) for measured local results and limits.

References: [kind quick start](https://kind.sigs.k8s.io/docs/user/quick-start/),
[Kubernetes probes](https://kubernetes.io/docs/tasks/configure-pod-container/configure-liveness-readiness-startup-probes/),
[Kustomize](https://kubernetes.io/docs/tasks/manage-kubernetes-objects/kustomization/),
[Prometheus Kubernetes discovery](https://prometheus.io/docs/prometheus/latest/configuration/configuration/#kubernetes_sd_config).
