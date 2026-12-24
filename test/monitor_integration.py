#!/usr/bin/env python3
"""Isolated monitor integration test: mock upstream, temporary ports, no real keys."""
import concurrent.futures
import http.client
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = Path(__file__).resolve().parents[1]
KEY = 'monitor-integration-only'


class Backend(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *_):
        pass

    def do_GET(self):
        self.send_response(200)
        self.send_header('Content-Length', '2')
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(b'{}')

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers.get('Content-Length', '0'))))
        time.sleep(body.get('delay', 0))
        if body.get('mode') == 'error':
            self.wfile.write(b'HTT')
            self.wfile.flush()
            time.sleep(.03)
            self.wfile.write(b'P/1.1 503 Service Unavailable\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}')
            self.close_connection = True
            return
        data = b'data: {"choices":[{"delta":{"content":"hello"}}]}\n\ndata: [DONE]\n\n' if body.get('stream') else b'{"ok":true}'
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Content-Type', 'text/event-stream' if body.get('stream') else 'application/json')
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(data)


def free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def main():
    upstream = ThreadingHTTPServer(('127.0.0.1', 0), Backend)
    threading.Thread(target=upstream.serve_forever, daemon=True).start()
    port = free_port()

    def call(method, path, body=None, key=KEY, source='127.0.0.1', headers=None):
        conn = http.client.HTTPConnection('127.0.0.1', port, timeout=10, source_address=(source, 0))
        h = {'Authorization': 'Bearer ' + key, 'Content-Type': 'application/json'}
        h.update(headers or {})
        conn.request(method, path, json.dumps(body) if body is not None else None, h)
        response = conn.getresponse()
        status, data = response.status, response.read()
        conn.close()
        return status, data

    def snapshot():
        status, body = call('GET', '/admin/snapshot')
        assert status == 200
        return json.loads(body)

    env = dict(os.environ, LLM_GATEWAY_API_KEYS=KEY, LLM_GATEWAY_MAX_INFLIGHT='1', LLM_GATEWAY_QUEUE_CAPACITY='9', LLM_GATEWAY_QUEUE_TIMEOUT_MS='600',
               LLM_GATEWAY_TOTAL_TIMEOUT_MS='3000')
    with tempfile.TemporaryDirectory(prefix='gateway-monitor-test-') as temp, open(os.devnull, 'w') as log:
        process = subprocess.Popen([str(ROOT/'build/qt-check/bin/llm_gateway'), '127.0.0.1', str(port),
                                    str(upstream.server_port)], env=env, stdout=log, stderr=log)
        try:
            for _ in range(100):
                try:
                    snapshot()
                    break
                except (OSError, http.client.HTTPException):
                    time.sleep(.03)
            else:
                raise AssertionError('gateway did not start')
            assert call('GET', '/admin/snapshot', key='wrong')[0] == 401
            assert snapshot()['requests'] == [], 'monitor polling must not create request records'
            assert call('POST', '/v1/chat/completions', {}, key='wrong')[0] == 401
            assert call('POST', '/v1/chat/completions', {'prompt':'do-not-store'}, source='127.0.0.2',
                        headers={'X-Forwarded-For':'203.0.113.99'})[0] == 200
            assert call('POST', '/v1/chat/completions', {'mode':'error'})[0] == 503
            assert b'data: [DONE]' in call('POST', '/v1/chat/completions', {'stream':True})[1]
            time.sleep(.05)
            data = snapshot()
            assert any(r['ip']=='127.0.0.2' and r['port']>0 and r['status']==200 for r in data['requests'])
            assert all(r['ip']!='203.0.113.99' for r in data['requests'])
            assert any(r['status']==503 and r['first_byte_ms']>=0 for r in data['requests'])
            assert 'do-not-store' not in json.dumps(data) and KEY not in json.dumps(data)
            print('PASS authentication, direct peer IP, split upstream status, SSE and metadata privacy')

            stages = set()
            with concurrent.futures.ThreadPoolExecutor(max_workers=12) as pool:
                jobs = [pool.submit(call, 'POST', '/v1/chat/completions', {'delay':.25}) for _ in range(12)]
                while not all(job.done() for job in jobs):
                    data = snapshot()
                    stages.update(r['stage'] for r in data['requests'])
                    assert data['active'] <= 1 and data['queue'] <= 9
                    time.sleep(.03)
                statuses = [job.result()[0] for job in jobs]
            assert 'queued' in stages and 'running' in stages
            assert 429 in statuses and 504 in statuses
            time.sleep(.05)
            assert any(r['queue_ms']>0 and r['finished'] for r in snapshot()['requests'])
            print('PASS active/queued lifecycle, queue capacity, queue timeout and measured waiting time')

            ui_env = dict(os.environ, QT_QPA_PLATFORM='offscreen', XDG_CONFIG_HOME=temp,
                          LLM_GATEWAY_MONITOR_KEY=KEY)
            for name, extra in [('overview', []), ('details', ['--details'])]:
                subprocess.run([str(ROOT/'build/qt-check/bin/gateway_console'), '--url',
                                f'http://127.0.0.1:{port}', '--connect', '--window-size', '1024x700', '--screenshot-delay','2600',
                                '--screenshot', f'/tmp/gateway-console-{name}.png', *extra],
                               env=ui_env, stdout=log, stderr=log, check=True, timeout=15)
                image = Path(f'/tmp/gateway-console-{name}.png').read_bytes()
                assert len(image) > 10000
                assert struct.unpack('>II', image[16:24]) == (1024,700), 'Small-screen window exceeded requested size'
            print('PASS Qt offscreen startup, connected overview and request details rendering')

            for _ in range(510):
                assert call('POST', '/v1/chat/completions', {}, key='wrong')[0] == 401
            data = snapshot()
            assert len(data['requests']) == 500
            ids = [int(r['id']) for r in data['requests']]
            assert ids == sorted(ids, reverse=True)
            print('PASS bounded 500-record history and newest-first ordering')
        finally:
            process.terminate()
            process.wait(timeout=10)
            upstream.shutdown()


if __name__ == '__main__':
    main()
