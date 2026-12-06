#!/usr/bin/env python3
"""Local, destructive-to-its-own-cluster Kubernetes acceptance test; stdlib only."""
import argparse
import contextlib
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import socket
import ssl
import subprocess
import time
import urllib.parse
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
SELECTOR = 'app.kubernetes.io/name=tcp-load-balancer'


class Test:
    def __init__(self, args):
        self.args = args
        self.out = Path(args.output).resolve()
        if ROOT / 'out' not in self.out.parents:
            raise ValueError('Output must be beneath ignored out/: it contains a kubeconfig and TLS key')
        self.out.mkdir(parents=True, exist_ok=False)
        self.config = Path(args.kubeconfig).resolve() if args.kubeconfig else self.out / 'kubeconfig'
        self.kube = ['kubectl', '--kubeconfig', str(self.config), '--context', 'kind-' + args.cluster,
                     '--namespace', 'tcp-lb']
        self.results = []
        self.owned = False
        self.ca = None

    def run(self, argv, data=None, timeout=240):
        result = subprocess.run(argv, cwd=ROOT, input=data, text=True, capture_output=True, timeout=timeout)
        if result.returncode:
            # Never print stdin: it may contain the TLS Secret.
            raise RuntimeError(f'{argv[:8]}: {result.stderr[-6000:]} {result.stdout[-6000:]}')
        return result.stdout

    def k(self, *argv, **kwargs):
        return self.run(self.kube + list(argv), **kwargs)

    def obj(self, *argv):
        return json.loads(self.k(*argv, '-o', 'json'))

    def wait(self, description, predicate, timeout=150):
        deadline = time.monotonic() + timeout
        last = None
        while time.monotonic() < deadline:
            try:
                if predicate():
                    return
            except (OSError, RuntimeError, ValueError, http.client.HTTPException) as exc:
                last = exc
            time.sleep(1)
        raise AssertionError(f'timed out: {description}; last error: {last}')

    def check(self, name, action):
        print(f'CHECK {name}', flush=True)
        start = time.monotonic()
        action()
        self.results.append({'check': name, 'passed': True, 'seconds': round(time.monotonic()-start, 2)})
        (self.out / 'results.json').write_text(json.dumps(self.results, indent=2) + '\n')
        print(f'PASS  {name}', flush=True)

    def pods(self, selector=SELECTOR):
        return self.obj('get', 'pods', '-l', selector)['items']

    def live_pods(self):
        return [p for p in self.pods() if not p['metadata'].get('deletionTimestamp')]

    def rollout(self, name='tcp-lb'):
        self.k('rollout', 'status', 'deployment/' + name, '--timeout=180s')

    def apply(self, profile='base'):
        directory = 'k8s/base' if profile == 'base' else 'k8s/overlays/' + profile
        self.k('apply', '-k', directory)
        self.rollout()
        self.wait('two ready proxies', lambda: len(self.live_pods()) == 2 and all(
            any(c['type'] == 'Ready' and c['status'] == 'True' for c in p['status']['conditions'])
            for p in self.live_pods()))

    @contextlib.contextmanager
    def forward(self, resource, remote):
        with socket.socket() as s:
            s.bind(('127.0.0.1', 0))
            port = s.getsockname()[1]
        log = self.out / f'forward-{resource.replace("/", "-")}-{remote}-{port}.log'
        with log.open('w') as stream:
            process = subprocess.Popen(self.kube + ['port-forward', '--address=127.0.0.1', resource,
                                                   f'{port}:{remote}'], stdout=stream, stderr=stream)
            try:
                self.wait('port forward', lambda: process.poll() is None and 'Forwarding from' in log.read_text(), 20)
                yield port
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    def request(self, port, path='/', method='GET', body=None, headers=None, tls=False, version=None):
        connection = self.connection(port, tls, version)
        try:
            connection.request(method, path, body=body, headers=headers or {})
            response = connection.getresponse()
            return response.status, dict((k.lower(), v) for k, v in response.getheaders()), response.read()
        finally:
            connection.close()

    def connection(self, port, tls=False, version=None):
        if not tls:
            return http.client.HTTPConnection('127.0.0.1', port, timeout=8)
        context = ssl.create_default_context(cafile=str(self.ca))
        if version:
            context.minimum_version = context.maximum_version = version
        return http.client.HTTPSConnection('127.0.0.1', port, timeout=8, context=context)

    def metrics(self, port):
        status, _, body = self.request(port, '/metrics')
        assert status == 200
        return body.decode()

    def number(self, metrics, name):
        return sum(float(line.split()[-1]) for line in metrics.splitlines()
                   if line.startswith(name + ' ') or line.startswith(name + '{'))

    def ready_endpoints(self):
        slices = self.obj('get', 'endpointslices', '-l', 'kubernetes.io/service-name=tcp-lb')['items']
        return sum(len(e['addresses']) for s in slices for e in s.get('endpoints', [])
                   if e.get('conditions', {}).get('ready') is True)

    def scale(self, replicas):
        self.k('scale', 'deployment/backend-1', 'deployment/backend-2', 'deployment/backend-3',
               '--replicas=' + str(replicas))

    def setup(self):
        names = self.run([self.args.kind, 'get', 'clusters']).splitlines()
        if self.args.cluster in names:
            if not (self.args.reuse_cluster and self.args.keep_cluster and self.config.exists()):
                raise RuntimeError('Cluster already exists: use a different name, or explicit --reuse-cluster '
                                   '--keep-cluster --kubeconfig for this test cluster.')
        else:
            if self.args.reuse_cluster:
                raise RuntimeError('--reuse-cluster specified but cluster does not exist')
            if self.config.exists():
                raise RuntimeError('Refusing to overwrite an existing kubeconfig')
            self.owned = True
            self.run([self.args.kind, 'create', 'cluster', '--name', self.args.cluster, '--config',
                      'k8s/kind.yaml', '--kubeconfig', str(self.config), '--wait', '180s'], timeout=360)
        self.k('wait', '--for=condition=Ready', 'node', '--all', '--timeout=180s')
        if not self.args.skip_build:
            env = dict(os.environ, BUILDX_GIT_INFO='false')
            for target, image in [('runtime', 'tcp-lb-proxy'), ('backend', 'tcp-lb-backend')]:
                with (self.out / (target + '-build.log')).open('w') as log:
                    subprocess.run(['docker', 'build', '--target', target, '-t', image + ':phase7', '.'],
                                   cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=600)
            self.run(['docker', 'pull', 'prom/prometheus:v3.2.1'])
            architecture = self.run(['docker', 'info', '--format', '{{.Architecture}}']).strip()
            architecture = {'aarch64': 'arm64', 'x86_64': 'amd64'}.get(architecture, architecture)
            # Select the runnable platform; Docker's containerd store may retain an index
            # referencing other platforms/attestations absent from its local content.
            archive = self.out / 'image.tar'
            for image in ['tcp-lb-proxy:phase7', 'tcp-lb-backend:phase7', 'prom/prometheus:v3.2.1']:
                try:
                    self.run(['docker', 'image', 'save', '--platform', 'linux/' + architecture,
                              image, '-o', str(archive)])
                    self.run([self.args.kind, 'load', 'image-archive', '--name', self.args.cluster, str(archive)])
                finally:
                    archive.unlink(missing_ok=True)
        self.k('apply', '-f', 'k8s/base/namespace.yaml')
        for directory in [ROOT/'k8s/base', ROOT/'k8s/monitoring', *sorted((ROOT/'k8s/overlays').iterdir())]:
            self.k('apply', '--dry-run=server', '-k', str(directory))
        self.k('apply', '-k', 'k8s/base')
        self.k('apply', '-k', 'k8s/monitoring')
        for name in ['backend-1', 'backend-2', 'backend-3', 'tcp-lb', 'prometheus']:
            self.rollout(name)
        self.run(['bash', 'tools/generate_cert.sh', str(self.out/'certs')])
        self.ca = self.out/'certs/server.crt'
        secret = self.k('create', 'secret', 'tls', 'tcp-lb-tls', '--cert=' + str(self.ca),
                        '--key=' + str(self.out/'certs/server.key'), '--dry-run=client', '-o', 'json')
        self.k('apply', '-f', '-', data=secret)
        self.k('exec', 'deployment/prometheus', '--', 'promtool', 'check', 'config',
               '/etc/prometheus/prometheus.yml')
        denied = subprocess.run(self.kube + ['auth', 'can-i', 'get', 'secrets',
                                           '--as=system:serviceaccount:tcp-lb:prometheus'],
                                capture_output=True, text=True, timeout=15)
        assert denied.returncode == 1 and denied.stdout.strip() == 'no'
        self.wait('two service endpoints', lambda: self.ready_endpoints() == 2)

    def http(self):
        backend = self.pods('app.kubernetes.io/instance=backend-1')[0]['metadata']['name']
        value = self.k('exec', backend, '--', 'python3', '-c',
                       "import urllib.request; print(urllib.request.urlopen('http://tcp-lb:8080/').read().decode())")
        assert value.strip() in {'backend-1', 'backend-2', 'backend-3'}
        for pod in self.live_pods():
            with self.forward('pod/'+pod['metadata']['name'], 9090) as admin:
                self.wait('three healthy backends', lambda: self.number(self.metrics(admin), 'tcp_lb_backend_up') == 3)
            with self.forward('pod/'+pod['metadata']['name'], 8080) as port:
                seen = {self.request(port)[1]['x-backend'] for _ in range(12)}
                assert seen == {'backend-1', 'backend-2', 'backend-3'}, seen
                status, headers, body = self.request(port, '/headers', headers={
                    'X-Request-ID': 'k8s-check', 'X-Forwarded-For': '198.51.100.5'})
                data = json.loads(body)
                assert status == 200 and headers['x-request-id'] == data['x-request-id'] == 'k8s-check'
                assert data['x-forwarded-for'] != '198.51.100.5'
                connection = self.connection(port)
                try:
                    for method, body in [('POST', b'kubernetes-body'), ('GET', None)]:
                        connection.request(method, '/', body=body)
                        response = connection.getresponse()
                        assert response.status == 200
                        result = response.read()
                        if body:
                            assert result == body
                finally:
                    connection.close()
                idle = [socket.create_connection(('127.0.0.1', port), timeout=5) for _ in range(8)]
                try:
                    assert self.request(port)[0] == 200  # Four workers, eight idle clients.
                finally:
                    for client in idle:
                        client.close()

    def query(self, port, expression):
        url = f'http://127.0.0.1:{port}/api/v1/query?' + urllib.parse.urlencode({'query': expression})
        with urllib.request.urlopen(url, timeout=5) as response:
            result = json.load(response)
        assert result['status'] == 'success'
        return result['data']['result']

    def prometheus(self):
        with self.forward('service/prometheus', 9090) as port:
            def ingested():
                rows = self.query(port, 'up{job="tcp-load-balancer"}')
                return len(rows) == 2 and len({r['metric']['pod'] for r in rows}) == 2 and all(
                    r['value'][1] == '1' for r in rows)
            self.wait('distinct healthy scrape targets', ingested)
            self.wait('real per-pod HTTP metrics', lambda: len(self.query(port,
                'sum by(pod)(http_lb_requests_total{job="tcp-load-balancer",status="200"})')) == 2)
            (self.out/'prometheus-targets.json').write_text(json.dumps(self.query(port,
                'up{job="tcp-load-balancer"}'), indent=2)+'\n')

    def backend_replacement(self):
        service_ip = self.obj('get', 'service/backend-1')['spec']['clusterIP']
        old = self.pods('app.kubernetes.io/instance=backend-1')[0]
        self.k('delete', 'pod', old['metadata']['name'], '--wait=true')
        self.wait('replacement backend ready', lambda: len(self.pods('app.kubernetes.io/instance=backend-1')) == 1
                  and self.pods('app.kubernetes.io/instance=backend-1')[0]['metadata']['uid'] != old['metadata']['uid']
                  and self.pods('app.kubernetes.io/instance=backend-1')[0]['status'].get('containerStatuses', [{}])[0].get('ready'))
        assert service_ip == self.obj('get', 'service/backend-1')['spec']['clusterIP']
        self.k('scale', 'deployment/backend-1', '--replicas=0')
        try:
            self.k('wait', '--for=delete', 'pod', '-l', 'app.kubernetes.io/instance=backend-1', '--timeout=90s')
            for pod in self.live_pods():
                with self.forward('pod/'+pod['metadata']['name'], 9090) as admin:
                    self.wait('only two healthy backends', lambda: self.number(self.metrics(admin), 'tcp_lb_backend_up') == 2)
                with self.forward('pod/'+pod['metadata']['name'], 8080) as port:
                    assert {self.request(port)[1]['x-backend'] for _ in range(8)} == {'backend-2', 'backend-3'}
            assert self.ready_endpoints() == 2
        finally:
            self.k('scale', 'deployment/backend-1', '--replicas=1')
            self.rollout('backend-1')
        self.http()

    def backend_outage(self):
        before = {p['metadata']['uid']: p['status']['containerStatuses'][0]['restartCount'] for p in self.live_pods()}
        self.scale(0)
        try:
            self.wait('no ready traffic endpoints', lambda: self.ready_endpoints() == 0)
            for pod in self.live_pods():
                with self.forward('pod/'+pod['metadata']['name'], 9090) as port:
                    assert self.request(port, '/healthz')[0] == 200
                    assert self.request(port, '/readyz')[0] == 503
            # Longer than three failed five-second liveness probes would need.
            time.sleep(20)
            assert self.ready_endpoints() == 0
            assert before == {p['metadata']['uid']: p['status']['containerStatuses'][0]['restartCount'] for p in self.live_pods()}
            self.prometheus()
        finally:
            self.scale(1)
            for name in ['backend-1', 'backend-2', 'backend-3']:
                self.rollout(name)
        self.wait('traffic endpoints recover', lambda: self.ready_endpoints() == 2)
        self.http()

    def liveness(self):
        patch = {'spec': {'template': {'spec': {'containers': [{'name': 'proxy', 'livenessProbe': {
            'httpGet': {'path': '/intentional-liveness-failure', 'port': 'admin'}}}]}}}}
        self.k('patch', 'deployment/tcp-lb', '--type=strategic', '-p', json.dumps(patch))
        try:
            self.rollout()
            self.wait('kubelet restarts on failed liveness', lambda: any(
                p['status'].get('containerStatuses', [{}])[0].get('restartCount', 0) > 0
                for p in self.live_pods()), 90)
            events = self.obj('get', 'events')['items']
            assert any(e.get('reason') == 'Unhealthy' and 'Liveness probe failed' in e.get('message', '') for e in events)
            assert any(e.get('reason') == 'Killing' and 'liveness' in e.get('message', '').lower() for e in events)
            (self.out/'liveness-events.json').write_text(json.dumps(events, indent=2)+'\n')
        finally:
            self.apply()

    def routes(self):
        self.apply('http-routes')
        with self.forward('service/tcp-lb', 8080) as port:
            assert {self.request(port, '/api/test', headers={'Host': 'example.test'})[1]['x-backend']
                    for _ in range(6)} == {'backend-2'}
            assert {self.request(port, '/', headers={'Host': 'other.test'})[1]['x-backend']
                    for _ in range(12)} == {'backend-1', 'backend-2', 'backend-3'}

    def mode(self, profile, tls=False, l4=False):
        self.apply(profile)
        for pod in self.live_pods():
            name = 'pod/'+pod['metadata']['name']
            with self.forward(name, 8080) as port:
                versions = [ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3] if tls else [None]
                for version in versions:
                    assert self.request(port, tls=tls, version=version)[0] == 200
                    assert self.request(port, method='POST', body=b'preserved-body', tls=tls, version=version)[2] == b'preserved-body'
            with self.forward(name, 9090) as admin:
                metrics = self.metrics(admin)
                assert ('http_lb_requests_total' in metrics) != l4
                assert ('tls_lb_handshakes_total' in metrics) == tls
                assert 'tcp_lb_connections_total' in metrics
                if tls:
                    assert self.number(metrics, 'tls_lb_handshakes_total') >= 4
                assert self.request(admin, '/readyz')[0] == self.request(admin, '/healthz')[0] == 200

    def rate(self, profile, tls=False):
        self.apply(profile)
        for pod in self.live_pods():
            name = 'pod/'+pod['metadata']['name']
            with self.forward(name, 8080) as port, self.forward(name, 9090) as admin:
                for _ in range(3):
                    assert self.request(port, tls=tls)[0] == 200
                before = self.number(self.metrics(admin), 'http_lb_backend_attempts_total')
                # Send only headers. Rejection must precede 100 Continue/body reads.
                connection = self.connection(port, tls)
                try:
                    connection.putrequest('POST', '/')
                    for key, value in [('Content-Length', '1000'), ('Expect', '100-continue')]:
                        connection.putheader(key, value)
                    connection.endheaders()
                    response = connection.getresponse()
                    assert response.status == 429
                    assert int(response.getheader('Retry-After')) > 0
                    assert response.getheader('X-Request-ID')
                    response.read()
                finally:
                    connection.close()
                status, headers, body = self.request(port, method='HEAD', tls=tls)
                assert status == 429 and body == b'' and int(headers['retry-after']) > 0
                metrics = self.metrics(admin)
                assert self.number(metrics, 'http_lb_rate_limited_total') == 2
                assert self.number(metrics, 'http_lb_rate_limit_buckets') == 1
                assert self.number(metrics, 'http_lb_backend_attempts_total') == before

    def snapshot(self):
        for resource in ['pods', 'deployments', 'services', 'endpointslices', 'events']:
            try:
                (self.out/(resource+'.json')).write_text(self.k('get', resource, '-o', 'json'))
            except Exception:
                pass
        for pod in self.live_pods():
            name = pod['metadata']['name']
            (self.out/(name+'.log')).write_text(self.k('logs', name, '--tail=200'))

    def execute(self):
        try:
            for name, action in [('server validation and deployment', self.setup),
                                 ('HTTP and in-cluster Service routing', self.http),
                                 ('per-Pod Prometheus ingestion and RBAC', self.prometheus),
                                 ('stable backend VIP and partial failure', self.backend_replacement),
                                 ('readiness isolation, liveness and outage monitoring', self.backend_outage),
                                 ('failed liveness causes kubelet restart', self.liveness),
                                 ('HTTP Host and path routing', self.routes),
                                 ('plain L4 and metric separation', lambda: self.mode('l4', l4=True)),
                                 ('verified TLS 1.2/1.3 HTTP', lambda: self.mode('tls', tls=True)),
                                 ('verified TLS 1.2/1.3 L4', lambda: self.mode('tls-l4', tls=True, l4=True)),
                                 ('plain HTTP per-replica rate limit', lambda: self.rate('rate-limited')),
                                 ('TLS HTTP per-replica rate limit', lambda: self.rate('tls-rate-limited', tls=True)),
                                 ('restore HTTP and monitoring', lambda: (self.apply(), self.http(), self.prometheus()))]:
                self.check(name, action)
        finally:
            try:
                self.snapshot()
            except Exception as exc:
                print(f'Diagnostic snapshot unavailable: {exc}', flush=True)
            finally:
                if self.owned and not self.args.keep_cluster:
                    self.run([self.args.kind, 'delete', 'cluster', '--name', self.args.cluster,
                              '--kubeconfig', str(self.config)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kind', default=shutil.which('kind') or 'kind')
    parser.add_argument('--cluster', default='tcp-lb-phase7')
    parser.add_argument('--output', default='out/kind-test')
    parser.add_argument('--kubeconfig')
    parser.add_argument('--keep-cluster', action='store_true')
    parser.add_argument('--reuse-cluster', action='store_true')
    parser.add_argument('--skip-build', action='store_true', help='Images already built and loaded into this cluster')
    args = parser.parse_args()
    if args.skip_build and not args.reuse_cluster:
        parser.error('--skip-build requires an explicitly reused cluster with loaded images')
    if not re.fullmatch(r'tcp-lb-[a-z0-9-]+', args.cluster):
        parser.error('use a project-scoped cluster name starting with tcp-lb-')
    Test(args).execute()
    print('All 13 Kubernetes acceptance checks passed.', flush=True)


if __name__ == '__main__':
    main()
