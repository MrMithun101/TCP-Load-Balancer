#!/usr/bin/env python3
"""Keep clients open after one response, then test whether another request can make progress."""
import argparse
import asyncio
from collections import Counter
import json
from pathlib import Path
import subprocess
import time

from run import ROOT, fetch, start, stop, wait_ready, metrics


async def body(reader):
    header = await reader.readuntil(b'\r\n\r\n')
    lines = header.split(b'\r\n')
    status = int(lines[0].split()[1])
    length = int(next(line.split(b':',1)[1] for line in lines[1:] if line.lower().startswith(b'content-length:')))
    payload = await reader.readexactly(length)
    assert status == 200 and payload == b'0123456789abcdef'*4
    return status


async def probe(count):
    clients, outcomes, semaphore = [], [], asyncio.Semaphore(128)
    async def one(number):
        began = time.monotonic()
        try:
            async with semaphore:
                reader,writer = await asyncio.wait_for(asyncio.open_connection('127.0.0.1',8080),5)
                clients.append(writer)
                writer.write(f'GET / HTTP/1.1\r\nHost: localhost\r\nX-Request-ID: fairness-{number}\r\n\r\n'.encode())
                await writer.drain()
            status = await asyncio.wait_for(body(reader),5)
            outcomes.append({'status':status,'latency_seconds':time.monotonic()-began})
        except (OSError,ValueError,asyncio.TimeoutError,asyncio.IncompleteReadError) as e:
            outcomes.append({'error':type(e).__name__})
    try:
        await asyncio.gather(*(one(number) for number in range(count)))
        snapshot = metrics()
        began = time.monotonic()
        late = 'timeout'
        # Original workers stay occupied by idle keep-alive sessions while this request waits.
        reader,writer = await asyncio.wait_for(asyncio.open_connection('127.0.0.1',8080),3)
        clients.append(writer)
        writer.write(b'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n')
        await writer.drain()
        try:
            late = await asyncio.wait_for(body(reader),2)
        except (OSError,asyncio.TimeoutError,asyncio.IncompleteReadError):
            pass
        return {'connections_requested':count,'connected':len(clients)-1,
                'initial_200':sum(row.get('status')==200 for row in outcomes),
                'initial_errors':dict(Counter(row['error'] for row in outcomes if 'error' in row)),
                'late_status':late,'late_seconds':time.monotonic()-began,'metrics_while_clients_held':snapshot}
    finally:
        for client in clients: client.close()
        await asyncio.gather(*(client.wait_closed() for client in clients),return_exceptions=True)


def main(args):
    output=Path(args.output);output.mkdir(parents=True,exist_ok=False)
    rows=[]
    with (output/'backend.log').open('w') as log:
        backend=start(['nginx','-c',str(ROOT/'backend.conf'),'-g','daemon off;'],log)
        try:
            wait_ready(9091)
            for count in args.connections:
                with (output/f'proxy-{count}.log').open('w') as log:
                    server=subprocess.Popen(['/usr/local/bin/proxy','--mode','http','--workers','32','--max-queue','20000',
                                              '--backends','127.0.0.1:9091,127.0.0.1:9092,127.0.0.1:9093'],
                                             stdout=subprocess.DEVNULL,stderr=log,start_new_session=True)
                    try:
                        wait_ready(9090,'/readyz')
                        row=asyncio.run(probe(count));rows.append(row);print(json.dumps(row),flush=True)
                        (output/'results.json').write_text(json.dumps(rows,indent=2)+'\n')
                    finally:stop(server)
        finally:stop(backend)


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',required=True)
    parser.add_argument('--connections',type=int,nargs='+',default=[100,1000,10000])
    main(parser.parse_args())
