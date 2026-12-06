#!/usr/bin/env python3
"""HTTP readiness dispatch: idle clients, exclusive TLS migration, fairness, bounds, and shutdown."""
import argparse
import concurrent.futures
import http.client
import json
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import unittest

import integration as lab
import http_integration as http_lab


class DispatchIntegration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix='tcp-lb-dispatch-')
        cls.root = Path(cls.directory.name)
        subprocess.run(['bash',str(lab.ROOT/'tools/generate_cert.sh'),str(cls.root)],check=True,capture_output=True)
        cls.context = ssl.create_default_context(cafile=str(cls.root/'server.crt'))

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def start(self, *extra, tls=False):
        backend = http_lab.Backend('dispatch-backend')
        self.addCleanup(backend.close)
        flags = ['--tls-cert',str(self.root/'server.crt'),'--tls-key',str(self.root/'server.key')] if tls else []
        lb = lab.Balancer([backend.port],'--mode','http','--workers','1','--max-queue','32',*flags,*extra)
        self.addCleanup(lb.close)
        lb.wait_up(1)
        return lb

    def client(self, lb, tls=False):
        c = (http.client.HTTPSConnection('localhost',lb.port,timeout=3,context=self.context) if tls else
             http.client.HTTPConnection('127.0.0.1',lb.port,timeout=3))
        self.addCleanup(c.close)
        return c

    def exchange(self, client, identity):
        client.request('GET','/headers',headers={'X-Request-ID':identity})
        r=client.getresponse(); body=json.loads(r.read())
        self.assertEqual(r.status,200)
        self.assertEqual(r.getheader('x-request-id'),identity)
        self.assertEqual(body['headers']['x-request-id'],identity)

    def test_idle_persistent_clients_do_not_monopolize_one_worker(self):
        lb=self.start()
        clients=[self.client(lb) for _ in range(12)]
        for i,c in enumerate(clients): self.exchange(c,f'first-{i}')
        lab.eventually(lambda: lb.value('http_lb_parked_connections')==12 and lb.value('tcp_lb_active_connections')==0)
        with concurrent.futures.ThreadPoolExecutor(max_workers=12) as pool:
            list(pool.map(lambda pair:self.exchange(pair[1],f'second-{pair[0]}'),enumerate(clients)))
        lab.eventually(lambda: lb.value('http_lb_active_requests')==0)
        self.assertEqual(lb.value('http_lb_started_requests_total'),24)

    def test_clients_without_first_bytes_do_not_take_a_worker(self):
        lb=self.start()
        idle=[socket.create_connection(('127.0.0.1',lb.port),timeout=3) for _ in range(16)]
        for c in idle:self.addCleanup(c.close)
        lab.eventually(lambda:lb.value('http_lb_parked_connections')==16)
        self.exchange(self.client(lb),'active-among-idle')

    def test_completed_tls_handshakes_park_and_resume_on_one_worker(self):
        lb=self.start(tls=True)
        clients=[self.client(lb,tls=True) for _ in range(8)]
        for c in clients:c.connect()
        lab.eventually(lambda:lb.value('http_lb_parked_connections')==8 and lb.value('tcp_lb_active_connections')==0)
        for i,c in enumerate(clients):self.exchange(c,f'tls-first-{i}')
        for i,c in enumerate(reversed(clients)):self.exchange(c,f'tls-second-{i}')
        self.assertEqual(lb.value('http_lb_started_requests_total'),16)
        self.assertEqual(lb.value('http_lb_aborted_requests_total'),0)

    def test_buffered_serial_pipeline_yields_without_losing_bytes(self):
        lb=self.start(tls=True)
        with socket.create_connection(('127.0.0.1',lb.port),timeout=3) as raw:
            with self.context.wrap_socket(raw,server_hostname='localhost') as c:
                # Multiple TLS records and a buffered HTTP pipeline exercise both SSL and parser pending bytes.
                for start in range(0,24,4):
                    c.sendall(b''.join(f'GET /item-{i} HTTP/1.1\r\nHost: localhost\r\nX-Request-ID: pipe-{i}\r\n\r\n'.encode() for i in range(start,start+4)))
                with c.makefile('rb') as stream:
                    for i in range(24):
                        status,headers,body=http_lab.response(stream)
                        self.assertEqual(status,200);self.assertEqual(headers['x-request-id'],f'pipe-{i}')
                        self.assertEqual(json.loads(body)['target'],f'/item-{i}')
        lab.eventually(lambda:lb.value('http_lb_active_requests')==0)
        self.assertEqual(lb.value('http_lb_started_requests_total'),24)

    def test_total_connection_storage_is_bounded_and_released(self):
        lb=self.start('--max-queue','3')
        idle=[socket.create_connection(('127.0.0.1',lb.port),timeout=3) for _ in range(4)]
        for c in idle:self.addCleanup(c.close)
        lab.eventually(lambda:lb.value('http_lb_parked_connections')==4)
        with socket.create_connection(('127.0.0.1',lb.port),timeout=3) as excess:
            self.assertEqual(excess.recv(1),b'')
        self.assertEqual(lb.value('tcp_lb_rejected_connections_total'),1)
        idle.pop().close()
        # Readiness removes a closing client from the parked gauge before its worker returns ownership.
        # Wait for destruction/accounting, which actually releases its admission slot.
        lab.eventually(lambda:lb.value('http_lb_parked_connections')==3 and lb.value('tcp_lb_completed_connections_total')>=1)
        self.exchange(self.client(lb),'capacity-returned')

    def test_idle_expiry_and_descriptor_reuse_do_not_cross_sessions(self):
        lb=self.start('--idle-timeout-ms','200')
        c=self.client(lb);self.exchange(c,'expires')
        lab.eventually(lambda:lb.value('http_lb_parked_connections')==0)
        self.assertEqual(c.sock.recv(1),b'')
        for i in range(100):
            c=self.client(lb);self.exchange(c,f'reused-{i}');c.close()
        lab.eventually(lambda:lb.value('http_lb_parked_connections')==0)
        self.assertEqual(lb.value('http_lb_aborted_requests_total'),0)
        self.assertEqual(lb.value('tcp_lb_background_errors_total'),0)

    def test_shutdown_closes_parked_and_partial_tls_clients(self):
        lb=self.start(tls=True)
        clients=[self.client(lb,tls=True) for _ in range(12)]
        for c in clients:c.connect()
        clients[0].sock.sendall(b'GET / HTTP/1.1\r\nHost:')
        lab.eventually(lambda:lb.value('http_lb_active_requests')==1)
        lb.process.terminate()
        self.assertEqual(lb.process.wait(timeout=3),0)
        # Registered cleanup also verifies a clean exit and captures sanitizer diagnostics.


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--binary',default=lab.BINARY)
    args,remaining=parser.parse_known_args()
    lab.BINARY=str(Path(args.binary).resolve())
    unittest.main(argv=[sys.argv[0],*remaining],verbosity=2)
