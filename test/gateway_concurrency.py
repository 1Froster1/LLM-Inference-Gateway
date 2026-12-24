#!/usr/bin/env python3
"""Deterministic admission tests using gated mock requests, never the real vLLM."""
import concurrent.futures
from contextlib import contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import subprocess
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT/'build/qt-check/bin/llm_gateway'
KEY = 'concurrency-test-only'


def until(predicate, timeout=5):
    end = time.monotonic()+timeout
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(.01)
    raise AssertionError('condition did not become true')


class Backend(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *_):
        pass

    def do_GET(self):
        self.send_response(200)
        self.send_header('Content-Length', '2')
        self.end_headers()
        self.wfile.write(b'{}')

    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        name = data.get('id', 'fast')
        with self.server.lock:
            self.server.entered.append(name)
            self.server.active += 1
            self.server.peak = max(self.server.peak, self.server.active)
            gate = self.server.gates.setdefault(name, threading.Event())
        try:
            if data.get('hold'):
                gate.wait(8)
            self.send_response(200)
            self.send_header('Content-Length', '2')
            self.send_header('Connection', 'close')
            self.end_headers()
            self.wfile.write(b'{}')
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            with self.server.lock:
                self.server.active -= 1


@contextmanager
def gateway(max_inflight=None, **settings):
    upstream = ThreadingHTTPServer(('127.0.0.1', 0), Backend)
    upstream.lock = threading.Lock()
    upstream.entered, upstream.gates = [], {}
    upstream.active = upstream.peak = 0
    threading.Thread(target=upstream.serve_forever, daemon=True).start()
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
    env = dict(os.environ, LLM_GATEWAY_API_KEYS=KEY, LLM_GATEWAY_QUEUE_CAPACITY='9', LLM_GATEWAY_QUEUE_TIMEOUT_MS='5000',
               LLM_GATEWAY_FIRST_BYTE_TIMEOUT_MS='6000', LLM_GATEWAY_TOTAL_TIMEOUT_MS='10000')
    env.pop('LLM_GATEWAY_MAX_INFLIGHT', None)
    if max_inflight is not None:
        env['LLM_GATEWAY_MAX_INFLIGHT'] = str(max_inflight)
    env.update(settings)

    def call(body=None, path='/v1/chat/completions'):
        conn = http.client.HTTPConnection('127.0.0.1', port, timeout=12)
        conn.request('POST' if body is not None else 'GET', path,
                     json.dumps(body) if body is not None else None,
                     {'Authorization': 'Bearer '+KEY, 'Content-Type':'application/json'})
        response = conn.getresponse()
        status, payload = response.status, response.read()
        conn.close()
        return status, payload

    def snapshot():
        status, data = call(path='/admin/snapshot')
        assert status == 200
        return json.loads(data)

    def release(name):
        with upstream.lock:
            upstream.gates[name].set()

    def raw(name):
        body = json.dumps({'id':name, 'hold':True}).encode()
        conn = socket.create_connection(('127.0.0.1', port), timeout=3)
        conn.sendall((f'POST /v1/chat/completions HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer {KEY}\r\nContent-Length: {len(body)}\r\n\r\n').encode()+body)
        return conn

    with open(os.devnull, 'w') as log:
        process = subprocess.Popen([str(BINARY), '127.0.0.1', str(port), str(upstream.server_port)],
                                   env=env, stdout=log, stderr=log)
        try:
            def ready():
                try:
                    snapshot()
                    return True
                except OSError:
                    return False
            until(ready)
            yield upstream, call, snapshot, release, raw
        finally:
            with upstream.lock:
                for gate in upstream.gates.values():
                    gate.set()
            process.terminate()
            process.wait(timeout=10)
            upstream.shutdown()
            upstream.server_close()


def saturation(configured, expected, capacity=9):
    with gateway(configured, LLM_GATEWAY_QUEUE_CAPACITY=str(capacity)) as (backend, call, snapshot, release, _), concurrent.futures.ThreadPoolExecutor(max_workers=expected+capacity+2) as pool:
        assert snapshot()['max_inflight'] == expected and snapshot()['capacity'] == capacity
        active = []
        for i in range(expected):
            name = f'active-{i}'
            active.append(pool.submit(call, {'id':name, 'hold':True}))
            until(lambda: len(backend.entered) == i+1)
        queued = []
        for i in range(capacity):
            queued.append(pool.submit(call, {'id':f'queue-{i}', 'hold':True}))
            until(lambda: snapshot()['queue'] == i+1)
        data = snapshot()
        assert data['active'] == expected and data['queue'] == capacity
        assert call({'id':'overflow'})[0] == 429
        assert backend.peak == expected, 'Requests did not actually overlap at mock upstream'
        # Release a single lane and verify all waiting requests advance in FIFO order.
        release('active-0')
        for i in range(capacity):
            until(lambda: len(backend.entered) == expected+i+1)
            assert backend.entered[expected+i] == f'queue-{i}'
            assert snapshot()['active'] <= expected
            release(f'queue-{i}')
        for i in range(1, expected):
            release(f'active-{i}')
        assert all(job.result()[0] == 200 for job in active+queued)
        until(lambda: snapshot()['active'] == 0 and snapshot()['queue'] == 0)
        status, metrics = call(path='/metrics')
        assert status == 200 and f'llm_gateway_max_inflight {expected}\n'.encode() in metrics
    print(f'PASS actual {expected}-way overlap, {capacity} queued, overflow 429, FIFO and complete slot recovery')


def cancellations():
    with gateway(1) as (backend, call, snapshot, release, raw), concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        running = raw('cancel-running')
        until(lambda: len(backend.entered) == 1)
        queued = raw('cancel-queued')
        until(lambda: snapshot()['queue'] == 1)
        queued.close()
        until(lambda: snapshot()['queue'] == 0)
        follower = pool.submit(call, {'id':'follower'})
        until(lambda: snapshot()['queue'] == 1)
        running.close()
        assert follower.result()[0] == 200
        until(lambda: snapshot()['active'] == 0 and snapshot()['queue'] == 0)
        release('cancel-running')
    print('PASS queued disconnect removes position; running disconnect releases slot for follower')


def timeouts():
    for setting, outcome in [('LLM_GATEWAY_FIRST_BYTE_TIMEOUT_MS','first_byte_timeout'),
                             ('LLM_GATEWAY_TOTAL_TIMEOUT_MS','total_timeout')]:
        with gateway(1, **{setting:'150'}) as (backend, call, snapshot, release, _):
            assert call({'id':'timeout', 'hold':True})[0] == 504
            until(lambda: snapshot()['active'] == 0)
            assert snapshot()['outcomes'][outcome] == 1
            assert call({'id':'after-timeout'})[0] == 200
            release('timeout')
    with gateway(1, LLM_GATEWAY_QUEUE_TIMEOUT_MS='150') as (_, call, snapshot, release, raw):
        running=raw('blocker')
        until(lambda: snapshot()['active'] == 1)
        assert call({'id':'queue-timeout'})[0] == 504
        assert snapshot()['outcomes']['queue_timeout'] == 1 and snapshot()['queue'] == 0
        running.close()
        until(lambda: snapshot()['active'] == 0)
        assert call({'id':'after-queue-timeout'})[0] == 200
        release('blocker')
    print('PASS queue, first-byte and total timeouts release only their own slot/position')


def invalid_config():
    for value in ['', '0', '-1', 'abc', '65536']:
        env=dict(os.environ, LLM_GATEWAY_API_KEYS=KEY, LLM_GATEWAY_MAX_INFLIGHT=value)
        result=subprocess.run([str(BINARY),'127.0.0.1','1'],env=env,capture_output=True,timeout=3)
        assert result.returncode == 2 and b'invalid LLM_GATEWAY_MAX_INFLIGHT' in result.stderr
    print('PASS invalid concurrency values fail startup')


if __name__ == '__main__':
    invalid_config()
    saturation(None, 3)
    saturation(2, 2)
    saturation(3, 3, 30)
    cancellations()
    timeouts()
