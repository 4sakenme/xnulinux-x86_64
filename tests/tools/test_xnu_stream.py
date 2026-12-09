#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Tests for tools/hosted/xnu-stream.py: Host/token checks, TURN host-ip skip, and Input bounds.

    python3 tests/tools/test_xnu_stream.py
"""
import argparse
import errno
import http.client
import importlib.util
import io
import json
import os
import socket
import struct
import tempfile
import threading
import unittest
from unittest import mock

TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'hosted', 'xnu-stream.py')
spec = importlib.util.spec_from_file_location('xnu_stream', TOOL)
xnu_stream = importlib.util.module_from_spec(spec)
spec.loader.exec_module(xnu_stream)


class AllowedHostsTest(unittest.TestCase):
    def test_loopback_default(self):
        hosts = xnu_stream.allowed_hosts('127.0.0.1:8555', advertise='127.0.0.1', host_ip='10.0.0.5')
        self.assertIn('127.0.0.1:8555', hosts)
        self.assertIn('localhost:8555', hosts)
        self.assertIn('[::1]:8555', hosts)
        self.assertNotIn('10.0.0.5:8555', hosts)
        self.assertNotIn('evil.example:8555', hosts)

    def test_wildcard_and_advertise(self):
        hosts = xnu_stream.allowed_hosts('0.0.0.0:8555', advertise='203.0.113.10', host_ip='10.0.0.5')
        self.assertIn('203.0.113.10:8555', hosts)
        self.assertIn('10.0.0.5:8555', hosts)
        self.assertIn('127.0.0.1:8555', hosts)
        self.assertNotIn('0.0.0.0:8555', hosts)
        self.assertNotIn('evil.example:8555', hosts)

    def test_explicit_ip_and_port_80(self):
        hosts = xnu_stream.allowed_hosts('10.0.0.9:80', advertise='127.0.0.1')
        self.assertIn('10.0.0.9:80', hosts)
        self.assertIn('10.0.0.9', hosts)
        self.assertIn('localhost', hosts)


class ResolveHostIpTest(unittest.TestCase):
    def test_skips_udp_probe_in_turn_mode(self):
        args = argparse.Namespace(host_ip='', turn_server='turn.example:3478')
        with mock.patch.object(socket, 'socket', side_effect=AssertionError('must not open socket in TURN mode')):
            self.assertEqual(xnu_stream.resolve_host_ip(args), '')

    def test_preserves_explicit_host_ip(self):
        args = argparse.Namespace(host_ip='192.0.2.5', turn_server='')
        with mock.patch.object(socket, 'socket', side_effect=AssertionError('must not open socket when host_ip is set')):
            self.assertEqual(xnu_stream.resolve_host_ip(args), '192.0.2.5')


class InputValidationTest(unittest.TestCase):
    def _make_input(self):
        f = tempfile.NamedTemporaryFile(delete=False)
        f.close()
        self.addCleanup(os.unlink, f.name)
        inp = xnu_stream.Input(f.name)
        self.addCleanup(inp.out.close)
        return inp, f.name

    def _read_records(self, path):
        with open(path, 'rb') as f:
            raw = f.read()
        self.assertEqual(len(raw) % 8, 0)
        return [struct.unpack_from('<HHi', raw, i) for i in range(0, len(raw), 8)]

    def test_non_finite_and_out_of_range_values_do_not_raise_or_poison(self):
        inp, path = self._make_input()
        for bad in (
            None,
            [1, 2, 3],
            {'t': 'm', 'x': float('nan'), 'y': 0.5},
            {'t': 'm', 'x': float('inf'), 'y': 0.5},
            {'t': 'm', 'x': float('-inf'), 'y': 0.5},
            {'t': 's', 'x': float('nan'), 'y': 1.0},
            {'t': 's', 'x': float('inf'), 'y': 0.0},
            {'t': 'w', 'y': float('inf')},
            {'t': 'w', 'x': float('nan')},
            {'t': 'k', 'c': 'KeyA', 'd': 1, 'mods': float('inf')},
        ):
            inp.message(bad)
        # sx/sy must not be poisoned by NaN/Inf, and valid huge wheel/scroll values clamp cleanly to i32.
        inp.message({'t': 's', 'x': 10.0, 'y': -5.0})
        inp.message({'t': 'w', 'y': 10**20, 'x': -10**20})
        inp.message({'t': 'm', 'x': 0.5, 'y': 0.25})
        recs = self._read_records(path)
        self.assertIn((xnu_stream.EV_REL, xnu_stream.REL_HWHEEL_HI_RES, 30), recs)
        self.assertIn((xnu_stream.EV_REL, xnu_stream.REL_WHEEL_HI_RES, -15), recs)
        self.assertIn((xnu_stream.EV_REL, 8, 2147483647), recs)
        self.assertIn((xnu_stream.EV_REL, 6, -2147483648), recs)
        self.assertIn((xnu_stream.EV_ABS, 0, int(0.5 * 32767)), recs)

    def test_on_message_catches_overflow_and_struct_error(self):
        session = xnu_stream.Session.__new__(xnu_stream.Session)

        class RaisingInput:
            def message(self, m):
                if m == {'case': 'overflow'}:
                    raise OverflowError('too big')
                raise struct.error('out of range')

        session.input = RaisingInput()
        session.on_message(None, json.dumps({'case': 'overflow'}))
        session.on_message(None, json.dumps({'case': 'struct'}))
        session.on_message(None, 'not json')


class HttpSecurityTest(unittest.TestCase):
    def setUp(self):
        self.token = '0123456789abcdef0123456789abcdef'
        self.stop_calls = []

        class FakeWorker:
            def __init__(self):
                self.written = []
                self.stdin = self

            def poll(self):
                return None

            def write(self, data):
                self.written.append(data)

            def flush(self):
                pass

        self.worker = FakeWorker()
        self.state = {'worker': self.worker, 'stats': {'frames': 12}, 'lock': threading.Lock()}

        def stop(replaced=False):
            self.stop_calls.append(replaced)

        args = argparse.Namespace(http='127.0.0.1:0', advertise='127.0.0.1', host_ip='')
        valid_hosts = set()
        Handler = xnu_stream.make_handler(args, [], self.state, stop, lambda w: None, self.token, valid_hosts)
        self.server = xnu_stream.make_http_server('127.0.0.1:0', Handler)
        self.port = self.server.server_address[1]
        valid_hosts.update(xnu_stream.allowed_hosts('127.0.0.1:%d' % self.port, advertise='127.0.0.1'))
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.addCleanup(self._shutdown)

    def _shutdown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(2)

    def _request(self, method, path, headers=None, body=b''):
        conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=5)
        try:
            conn.putrequest(method, path, skip_host=True)
            hdrs = dict(headers or {})
            if 'Host' not in hdrs:
                hdrs['Host'] = '127.0.0.1:%d' % self.port
            if body and 'Content-Length' not in hdrs:
                hdrs['Content-Length'] = str(len(body))
            for k, v in hdrs.items():
                conn.putheader(k, v)
            conn.endheaders()
            if body:
                conn.send(body)
            resp = conn.getresponse()
            return resp.status, resp.read(), dict(resp.getheaders())
        finally:
            conn.close()

    def test_rejects_dns_rebinding_host(self):
        for method, path in (('GET', '/'), ('GET', '/stats'), ('POST', '/session'), ('POST', '/answer')):
            status, _, _ = self._request(method, path, headers={'Host': 'evil.example:%d' % self.port})
            self.assertEqual(status, 403, (method, path))
        self.assertEqual(self.stop_calls, [])

    def test_rejects_cross_origin_post(self):
        status, _, _ = self._request(
            'POST',
            '/session',
            headers={'Origin': 'http://evil.example', 'X-Xnu-Token': self.token},
        )
        self.assertEqual(status, 403)
        self.assertEqual(self.stop_calls, [])

    def test_get_page_does_not_leak_token(self):
        status, body, headers = self._request('GET', '/')
        self.assertEqual(status, 200)
        self.assertNotIn(self.token.encode(), body)
        self.assertEqual(headers.get('Referrer-Policy'), 'no-referrer')

    def test_session_and_answer_require_token(self):
        for path in ('/session', '/answer'):
            status, _, _ = self._request('POST', path, body=b'v=0')
            self.assertEqual(status, 403, path)
            status, _, _ = self._request('POST', path, headers={'X-Xnu-Token': 'wrong'}, body=b'v=0')
            self.assertEqual(status, 403, path)
        self.assertEqual(self.stop_calls, [])
        self.assertEqual(self.worker.written, [])

    def test_answer_accepts_header_or_query_token(self):
        status, _, _ = self._request('POST', '/answer', headers={'X-Xnu-Token': self.token}, body=b'v=0-header')
        self.assertEqual(status, 200)
        status, _, _ = self._request('POST', '/answer?k=' + self.token, body=b'v=0-query')
        self.assertEqual(status, 200)
        self.assertEqual(
            [json.loads(line)['sdp'] for line in self.worker.written],
            ['v=0-header', 'v=0-query'],
        )

    def test_non_ascii_token_returns_403(self):
        for path in ('/session?k=%C3%A9', '/answer?k=%C3%A9'):
            status, _, _ = self._request('POST', path, body=b'v=0')
            self.assertEqual(status, 403, path)
        status, _, _ = self._request('POST', '/answer', headers={'X-Xnu-Token': '\xe9'}, body=b'v=0')
        self.assertEqual(status, 403)
        self.assertEqual(self.stop_calls, [])
        self.assertEqual(self.worker.written, [])

    def test_ipv6_http_server_binds_and_serves(self):
        args = argparse.Namespace(http='[::1]:0', advertise='127.0.0.1', host_ip='')
        valid_hosts = set()
        Handler = xnu_stream.make_handler(args, [], self.state, lambda replaced=False: None, lambda w: None, self.token, valid_hosts)
        try:
            srv = xnu_stream.make_http_server('[::1]:0', Handler)
        except OSError as e:
            if e.errno in (errno.EAFNOSUPPORT, errno.EADDRNOTAVAIL):
                self.skipTest('IPv6 loopback unavailable: %s' % e)
            raise
        port = srv.server_address[1]
        valid_hosts.update(xnu_stream.allowed_hosts('[::1]:%d' % port, advertise='127.0.0.1'))
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            self.assertEqual(srv.address_family, socket.AF_INET6)
            conn = http.client.HTTPConnection('::1', port, timeout=5)
            try:
                conn.request('GET', '/', headers={'Host': '[::1]:%d' % port})
                resp = conn.getresponse()
                self.assertEqual(resp.status, 200)
                resp.read()
            finally:
                conn.close()
        finally:
            srv.shutdown()
            srv.server_close()
            t.join(2)


class SessionCloseTest(unittest.TestCase):
    def test_close_replaced_logs_failure_and_releases_input(self):
        session = xnu_stream.Session.__new__(xnu_stream.Session)
        session.closed = False
        released = []
        pipe_states = []

        class FailingChannel:
            def emit(self, *_args):
                raise RuntimeError('channel not open')

        class FakeInput:
            def release_all(self):
                released.append(True)

        class FakePipe:
            def set_state(self, st):
                pipe_states.append(st)

        class FakeGst:
            class State:
                NULL = 'NULL'

        session.channel = FailingChannel()
        session.input = FakeInput()
        session.pipe = FakePipe()
        stderr = io.StringIO()
        with mock.patch.object(xnu_stream, 'Gst', FakeGst), \
             mock.patch.object(xnu_stream.os, '_exit', side_effect=SystemExit(0)) as mock_exit, \
             mock.patch('sys.stderr', stderr):
            with self.assertRaises(SystemExit):
                session.close(replaced=True)
        self.assertIn('replaced notice failed: channel not open', stderr.getvalue())
        self.assertEqual(released, [True])
        self.assertEqual(pipe_states, ['NULL'])
        mock_exit.assert_called_once_with(0)


if __name__ == '__main__':
    unittest.main()
