#!/usr/bin/env python3
"""Closed-loop wrk matrix with raw logs, per-process CPU/RSS, and upstream/queue evidence."""
import argparse
import datetime
import hashlib
import http.client
import json
import os
from pathlib import Path
import platform
import signal
import subprocess
import time

ROOT = Path(__file__).resolve().parent


def fetch(port, path='/'):
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=2)
    try:
        c.request('GET', path, headers={'Connection': 'close'})
        r = c.getresponse()
        body = r.read()
        assert r.status == 200, (r.status, body[:100])
        return body.decode()
    finally:
        c.close()


def wait_ready(port, path='/', timeout=15):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            return fetch(port, path)
        except (OSError, http.client.HTTPException, AssertionError):
            time.sleep(.05)
    raise RuntimeError(f'port {port} did not become ready')


def start(command, log):
    return subprocess.Popen(command, stdout=log, stderr=log, start_new_session=True)


def stop(process):
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        process.wait(timeout=8)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait()


def sample(group):
    cpu, rss, threads, states = 0., 0, 0, {}
    for p in Path('/proc').iterdir():
        if not p.name.isdigit():
            continue
        try:
            fields = (p / 'stat').read_text().rsplit(')', 1)[1].split()
            if int(fields[2]) != group:
                continue
            cpu += (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')
            rss += int(fields[21]) * os.sysconf('SC_PAGE_SIZE')
            threads += int(fields[17])
            for task in (p / 'task').iterdir():
                state = (task / 'wchan').read_text().strip()
                states[state] = states.get(state, 0) + 1
        except (OSError, ValueError, ProcessLookupError):
            pass
    return {'cpu_seconds': cpu, 'rss_bytes': rss, 'threads': threads, 'wait_channels': states}


def metrics():
    text = fetch(9090, '/metrics')
    names = ('tcp_lb_active_connections', 'tcp_lb_queued_connections', 'tcp_lb_rejected_connections_total',
             'http_lb_active_requests', 'http_lb_started_requests_total', 'http_lb_aborted_requests_total',
             'tcp_lb_background_errors_total', 'http_lb_parked_connections', 'tcp_lb_connections_total')
    return {name: float(next((line.split()[-1] for line in text.splitlines() if line.startswith(name+' ')), 'nan'))
            for name in names if any(line.startswith(name+' ') for line in text.splitlines())}


def cpu_stat():
    return {line.split()[0]:int(line.split()[1]) for line in Path('/sys/fs/cgroup/cpu.stat').read_text().splitlines()}


def run(args):
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=False)
    env = {'timestamp_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(), 'platform': platform.platform(),
           'cpu_model': Path('/proc/cpuinfo').read_text(), 'memory': Path('/proc/meminfo').read_text(),
           'cpu_max': Path('/sys/fs/cgroup/cpu.max').read_text(),
           'memory_max': Path('/sys/fs/cgroup/memory.max').read_text(),
           'pids_max': Path('/sys/fs/cgroup/pids.max').read_text().strip(),
           'cpuset_effective': Path('/sys/fs/cgroup/cpuset.cpus.effective').read_text().strip(),
           'process_limits': Path('/proc/self/limits').read_text(),
           'sysctls': {name: Path('/proc/sys/'+name.replace('.', '/')).read_text().strip() for name in ('net.core.somaxconn','net.ipv4.ip_local_port_range')},
           'command': subprocess.list2cmdline(['python3', str(ROOT/'run.py'), *os.sys.argv[1:]]),
           'proxy_sha256': hashlib.sha256(Path('/usr/local/bin/proxy').read_bytes()).hexdigest(),
           'baseline_proxy_sha256': hashlib.sha256(Path(args.baseline_binary).read_bytes()).hexdigest() if args.baseline_binary else None,
           'configs': {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in (ROOT/'backend.conf', ROOT/'nginx.conf', ROOT/'report.lua', ROOT/'run.py', ROOT/'run.sh')},
           'packages': subprocess.run(['dpkg-query','-W','nginx','nginx-light','wrk','linux-perf','libssl3'],capture_output=True,text=True).stdout,
           'versions': {name: subprocess.run(command, capture_output=True, text=True).stdout + subprocess.run(command, capture_output=True, text=True).stderr
                        for name, command in {'nginx':['nginx','-v'], 'wrk':['wrk','--version'], 'perf':['perf','--version']}.items()},
           'policy': 'Shared container and resource quota (recorded above), loopback; targets run separately; 64-byte fixed response; HTTP/1.1 keep-alive; no TLS/rate limiting; per-process resources exclude generator/backend.'}
    (output/'environment.json').write_text(json.dumps(env, indent=2)+'\n')
    rows = []
    with (output/'backend.log').open('w') as log:
        backend = start(['nginx','-c',str(ROOT/'backend.conf'),'-g','daemon off;'], log)
        try:
            wait_ready(9091)
            for connections in args.connections:
                for repeat in range(args.repeats):
                    # Rotate ordering so each candidate gets each position once across three repetitions.
                    position = repeat % len(args.targets)
                    for target in args.targets[position:] + args.targets[:position]:
                        project = target in ('proxy','before','after')
                        binary = args.baseline_binary if target == 'before' else '/usr/local/bin/proxy'
                        name = f'{target}-c{connections}-r{repeat+1}'
                        command = ([binary,'--mode','http','--workers',str(args.workers),'--max-queue','20000',
                                    '--connect-timeout-ms','5000','--backends','127.0.0.1:9091,127.0.0.1:9092,127.0.0.1:9093'] if project else
                                   ['nginx','-c',str(ROOT/'nginx.conf'),'-g','daemon off;'])
                        if target == 'origin': command = ['nginx','-c',str(ROOT/'backend.conf'),'-g','daemon off;']
                        port = 9091 if target == 'origin' else 8080
                        url = f'http://127.0.0.1:{port}/'
                        with (output/(name+'-server.log')).open('w') as serverlog:
                            server = backend if target == 'origin' else subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=serverlog, start_new_session=True)
                            try:
                                if project:
                                    wait_ready(9090, '/readyz')
                                assert wait_ready(port) == '0123456789abcdef'*4
                                wrk = ['wrk','-t4','-c'+str(connections),'-T2s','--latency','-s',str(ROOT/'report.lua')]
                                subprocess.run([*wrk,'-d'+str(args.warmup)+'s',url], check=True, stdout=subprocess.DEVNULL)
                                profile = None
                                if args.profile and project:
                                    profile = start(['perf','record','-e','cpu-clock','-F','99','-g','-p',str(server.pid),'-o',str(output/(name+'.perf.data')),'--','sleep',str(args.duration)], serverlog)
                                samples = []
                                before, began = sample(server.pid), time.monotonic()
                                group_before = cpu_stat()
                                with (output/(name+'-wrk.log')).open('w') as wrklog:
                                    client = subprocess.Popen([*wrk,'-d'+str(args.duration)+'s',url],stdout=wrklog,stderr=wrklog)
                                    while client.poll() is None:
                                        s = sample(server.pid); s['elapsed_seconds'] = time.monotonic()-began
                                        if project:
                                            try: s['metrics'] = metrics()
                                            except (OSError,http.client.HTTPException): pass
                                        samples.append(s)
                                        time.sleep(.25)
                                    assert client.returncode == 0
                                elapsed, after = time.monotonic()-began, sample(server.pid)
                                group_after = cpu_stat()
                                if profile:
                                    profile.wait(timeout=5)
                                    result = subprocess.run(['perf','report','--stdio','--children','--call-graph','none','--sort','symbol','-i',str(output/(name+'.perf.data'))],capture_output=True,text=True)
                                    (output/(name+'-perf.txt')).write_text(result.stdout+result.stderr)
                                raw = (output/(name+'-wrk.log')).read_text()
                                result = json.loads(next(line.removeprefix('BENCH_JSON ') for line in raw.splitlines() if line.startswith('BENCH_JSON ')))
                                result['non_error_rps'] = (result['responses']-result['errors']['status'])/result['duration_seconds']
                                result.update({'target':target, 'connections_requested':connections, 'repeat':repeat+1,
                                               'command':[*wrk,'-d'+str(args.duration)+'s',url],
                                               'server_command':command, 'cpu_percent_one_core':100*(after['cpu_seconds']-before['cpu_seconds'])/elapsed,
                                               'rss_peak_mib':max(s['rss_bytes'] for s in samples)/1048576,
                                               'samples_file':name+'-samples.json',
                                               'cgroup_cpu_delta':{key:group_after[key]-group_before[key] for key in group_before}})
                                (output/(name+'-samples.json')).write_text(json.dumps(samples,indent=2)+'\n')
                                rows.append(result)
                                (output/'results.json').write_text(json.dumps(rows,indent=2)+'\n')
                                print(json.dumps(result),flush=True)
                            finally:
                                if target != 'origin': stop(server)
        finally:
            stop(backend)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True)
    parser.add_argument('--connections',type=int,nargs='+',default=[100,1000,10000])
    parser.add_argument('--repeats',type=int,default=3)
    parser.add_argument('--duration',type=int,default=30)
    parser.add_argument('--warmup',type=int,default=5)
    parser.add_argument('--targets',nargs='+',choices=['proxy','nginx','origin','before','after'],default=['proxy','nginx'])
    parser.add_argument('--baseline-binary',help='Read-only baseline ELF exported by compare.py')
    parser.add_argument('--workers',type=int,default=32)
    parser.add_argument('--profile',action='store_true')
    args = parser.parse_args()
    if any(n<4 or n%4 for n in args.connections) or not 1<=args.workers<=4096 or min(args.duration,args.warmup,args.repeats)<1:
        parser.error('connections must be positive multiples of 4; workers 1..4096; durations/repeats positive')
    if 'before' in args.targets and not args.baseline_binary:parser.error('--baseline-binary is required for before target')
    run(args)
