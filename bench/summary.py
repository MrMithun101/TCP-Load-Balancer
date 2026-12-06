#!/usr/bin/env python3
"""Render all repeated trials without choosing only the fastest run."""
import argparse
from collections import defaultdict
import json
from pathlib import Path
import statistics


def summarize(paths):
    groups=defaultdict(list)
    for path in paths:
        for row in json.loads((path/'results.json').read_text()):groups[(path.name,row['target'],row['connections_requested'])].append(row)
    output=[]
    for (label,target,connections),rows in groups.items():
        rps=[(r['responses']-r['errors']['status'])/r['duration_seconds'] for r in rows]
        errors={name:sum(r['errors'][name] for r in rows) for name in ('connect','read','write','status','timeout')}
        telemetry=[]
        for row in rows:telemetry+=json.loads((next(p for p in paths if p.name==label)/row['samples_file']).read_text())
        def median(key):
            values=[r[key] for r in rows if r[key] is not None]
            return statistics.median(values) if values else None
        result={'build':label,'target':target,'connections_requested':connections,'trials':len(rows),
                'non_error_rps_mean':statistics.mean(rps),'non_error_rps_min':min(rps),'non_error_rps_max':max(rps),
                'p50_ms_median':median('p50_ms'),
                'p99_ms_median':median('p99_ms'),
                'cpu_percent_mean':statistics.mean(r['cpu_percent_one_core'] for r in rows),
                'rss_peak_mib':max(r['rss_peak_mib'] for r in rows),'errors_sum':errors}
        for metric in ('tcp_lb_active_connections','tcp_lb_queued_connections','http_lb_parked_connections'):
            values=[s['metrics'][metric] for s in telemetry if metric in s.get('metrics',{})]
            if values:result[metric]={'mean':statistics.mean(values),'max':max(values)}
        output.append(result)
    return output


def markdown(rows):
    lines=['| Build | Target | Connections requested | Non-error RPS mean [min–max] | p50 / p99 ms | CPU % | Peak RSS MiB |',
           '| --- | --- | ---: | ---: | ---: | ---: | ---: |']
    for r in rows:
        latency=' / '.join(f'{r[key]:.3f}' if r[key] is not None else 'n/a' for key in ('p50_ms_median','p99_ms_median'))
        lines.append(f"| {r['build']} | {r['target']} | {r['connections_requested']:,} | {r['non_error_rps_mean']:,.0f} [{r['non_error_rps_min']:,.0f}–{r['non_error_rps_max']:,.0f}] | {latency} | {r['cpu_percent_mean']:.1f} | {r['rss_peak_mib']:.2f} |")
    lines+=['','| Build | Target | Connections requested | Connect / read / write errors | Timeouts | Status errors |',
            '| --- | --- | ---: | ---: | ---: | ---: |']
    for r in rows:
        e=r['errors_sum'];lines.append(f"| {r['build']} | {r['target']} | {r['connections_requested']:,} | {e['connect']} / {e['read']} / {e['write']} | {e['timeout']} | {e['status']} |")
    return '\n'.join(lines)+'\n'


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('directories',type=Path,nargs='+')
    p.add_argument('--json',type=Path)
    args=p.parse_args();rows=summarize(args.directories)
    if args.json:args.json.write_text(json.dumps(rows,indent=2)+'\n')
    print(markdown(rows))
