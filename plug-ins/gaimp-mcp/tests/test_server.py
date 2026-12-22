#   GAIMP - AI-native image editor
#   Copyright (C) 2026 The GAIMP authors
#
#   This program is free software: you can redistribute it and/or modify
#   it under the terms of the GNU General Public License as published by
#   the Free Software Foundation; either version 3 of the License, or
#   (at your option) any later version.
#
#   This program is distributed in the hope that it will be useful,
#   but WITHOUT ANY WARRANTY; without even the implied warranty of
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#   GNU General Public License for more details.
#
#   You should have received a copy of the GNU General Public License
#   along with this program.  If not, see <https://www.gnu.org/licenses/>.

"""Unit tests of the transport/protocol layer with a fake backend.

These need neither GAIMP nor the Gimp module and always run.
"""

import base64
import http.client
import http.server
import io
import threading
import json
import os
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import gaimp_mcp_png as png          # noqa: E402
import gaimp_mcp_server as srv       # noqa: E402


class FakeBackend:
    def __init__(self):
        self.calls = []

    def instructions(self):
        return 'fake instructions'

    def list_tools(self, permission):
        tools = [{'name': 'echo', 'inputSchema': {'type': 'object'}}]
        if permission == 'full':
            tools.append({'name': 'danger', 'inputSchema': {'type': 'object'}})
        return tools

    def has_tool(self, name):
        return name in ('echo', 'fail', 'crash', 'danger')

    def call_tool(self, name, args, settings, record=None):
        self.calls.append((name, args, settings['permission']))
        if name == 'fail':
            raise srv.ToolError('it failed')
        if name == 'crash':
            raise RuntimeError('boom')
        return [{'type': 'text', 'text': json.dumps(args)}], {'echo': args}

    def list_resources(self):
        return []

    def list_resource_templates(self):
        return [{'uriTemplate': 'gaimp://image/{id}/composite.png', 'name': 'composite'}]

    def read_resource(self, uri, settings):
        if uri == 'gaimp://ok':
            return [{'uri': uri, 'mimeType': 'text/plain', 'text': 'hi'}]
        raise srv.ToolError('no such resource')


class CoreTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='gaimp-mcp-unit-')
        self.backend = FakeBackend()
        self.log = srv.ActivityLog(self.dir)
        self.core = srv.McpCore(self.backend, srv.Settings(self.dir), self.log)

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def rpc(self, method, params=None, session=None, req_id=1):
        msg = {'jsonrpc': '2.0', 'id': req_id, 'method': method}
        if params is not None:
            msg['params'] = params
        return self.core.handle_message(msg, session)

    def init(self, version='2025-06-18'):
        resp, session = self.rpc('initialize', {'protocolVersion': version,
                                                'clientInfo': {'name': 'unit', 'version': '1'},
                                                'capabilities': {}})
        return resp, session

    def test_initialize_negotiates_version(self):
        resp, session = self.init('2025-06-18')
        self.assertEqual(resp['result']['protocolVersion'], '2025-06-18')
        self.assertEqual(resp['result']['instructions'], 'fake instructions')
        self.assertIsNotNone(session)
        resp, _ = self.init('1999-01-01')
        self.assertEqual(resp['result']['protocolVersion'], srv.LATEST_PROTOCOL_VERSION)

    def test_invalid_and_unknown(self):
        resp, _ = self.core.handle_message({'id': 1, 'method': 'ping'}, None)
        self.assertEqual(resp['error']['code'], srv.INVALID_REQUEST)
        _, session = self.init()
        resp, _ = self.rpc('no/such', session=session)
        self.assertEqual(resp['error']['code'], srv.METHOD_NOT_FOUND)
        resp, _ = self.rpc('ping', session=session)
        self.assertEqual(resp['result'], {})

    def test_notification_has_no_response(self):
        _, session = self.init()
        resp, _ = self.core.handle_message({'jsonrpc': '2.0', 'method': 'notifications/initialized'},
                                           session)
        self.assertIsNone(resp)

    def test_tools_call_and_log(self):
        _, session = self.init()
        resp, _ = self.rpc('tools/call', {'name': 'echo', 'arguments': {'a': 1}}, session)
        self.assertFalse(resp['result']['isError'])
        self.assertEqual(resp['result']['structuredContent'], {'echo': {'a': 1}})
        resp, _ = self.rpc('tools/call', {'name': 'fail'}, session)
        self.assertTrue(resp['result']['isError'])
        self.assertIn('it failed', resp['result']['content'][0]['text'])
        resp, _ = self.rpc('tools/call', {'name': 'crash'}, session)
        self.assertTrue(resp['result']['isError'])
        resp, _ = self.rpc('tools/call', {'name': 'nope'}, session)
        self.assertEqual(resp['error']['code'], srv.INVALID_PARAMS)
        with open(self.log.path, encoding='utf-8') as f:
            records = [json.loads(line) for line in f]
        self.assertEqual([r['tool'] for r in records], ['echo', 'fail', 'crash', 'nope'])
        self.assertEqual([r['ok'] for r in records], [True, False, False, False])
        self.assertEqual(records[0]['client'], 'unit/1')
        self.assertIn('duration_ms', records[0])
        self.assertEqual(stat.S_IMODE(os.stat(self.log.path).st_mode), 0o600)

    def test_no_structured_content_for_old_protocol(self):
        _, session = self.init('2025-03-26')
        resp, _ = self.rpc('tools/call', {'name': 'echo', 'arguments': {}}, session)
        self.assertNotIn('structuredContent', resp['result'])

    def test_resources(self):
        _, session = self.init()
        resp, _ = self.rpc('resources/read', {'uri': 'gaimp://ok'}, session)
        self.assertEqual(resp['result']['contents'][0]['text'], 'hi')
        resp, _ = self.rpc('resources/read', {'uri': 'gaimp://missing'}, session)
        self.assertEqual(resp['error']['code'], srv.RESOURCE_NOT_FOUND)
        resp, _ = self.rpc('resources/templates/list', {}, session)
        self.assertEqual(len(resp['result']['resourceTemplates']), 1)

    def test_tools_list_follows_permission(self):
        _, session = self.init()
        resp, _ = self.rpc('tools/list', {}, session)
        self.assertEqual([t['name'] for t in resp['result']['tools']], ['echo'])

    def test_settings_not_hot_reloaded(self):
        # Review finding 1c: an agent that manages to write settings.json
        # must not get a new permission level without a GAIMP restart.
        _, session = self.init()
        with open(os.path.join(self.dir, 'settings.json'), 'w') as f:
            json.dump({'permission': 'full'}, f)
        os.utime(os.path.join(self.dir, 'settings.json'), ns=(1, 1))
        resp, _ = self.rpc('tools/list', {}, session)
        self.assertEqual([t['name'] for t in resp['result']['tools']], ['echo'])
        self.rpc('tools/call', {'name': 'echo', 'arguments': {}}, session)
        self.assertEqual(self.backend.calls[-1][2], 'edit')
        # A fresh start does read it.
        self.assertEqual(srv.Settings(self.dir).get('permission'), 'full')


    def _records(self):
        # Every line must pass the strict parser the dock uses too.
        with open(self.log.path, 'rb') as f:
            return [srv.strict_json_loads(line) for line in f]

    def test_log_lone_surrogate_and_nan(self):
        # Review S3: a lone surrogate raised UnicodeEncodeError (the tool
        # ran with no log row) and NaN was written as bare NaN.
        resp, session = self.rpc('initialize', {'protocolVersion': '2025-06-18',
                                                'clientInfo': {'name': 'bad\ud800name'},
                                                'capabilities': {}})
        resp, _ = self.rpc('tools/call', {'name': 'echo',
                                          'arguments': {'s': 'x\udc00y', 'n': float('nan'),
                                                        'i': float('inf')}}, session)
        self.assertFalse(resp['result']['isError'])
        [record] = self._records()
        self.assertEqual(record['tool'], 'echo')
        self.assertTrue(record['ok'])
        self.assertEqual(record['client'], 'bad\ufffdname')
        self.assertEqual(record['args'], {'s': 'x\ufffdy', 'n': 'nan', 'i': 'inf'})
        with open(self.log.path, 'rb') as f:
            self.assertTrue(all(b < 0x80 for b in f.read()))

    def test_log_nul_and_big_int_keep_tool_name(self):
        # PR #6 review: U+0000 (the dock's strict parser refuses \u0000)
        # and integers outside int64 (json-glib cannot hold them) made the
        # whole row "unreadable entry" and lost its tool name.
        resp, session = self.rpc('initialize', {'protocolVersion': '2025-06-18',
                                                'clientInfo': {'name': 'nul\x00client'},
                                                'capabilities': {}})
        big = 2 ** 63
        self.rpc('tools/call', {'name': 'echo',
                                'arguments': {'k\x00ey': 'v\x00al', 'big': big,
                                              'neg': -big - 1, 'max': big - 1,
                                              'min': -big, 'huge': 10 ** 5000,
                                              'nested': [{'n': -(10 ** 30)}],
                                              big: 'int key'}}, session)
        self.rpc('tools/call', {'name': 'no\x00such'}, session)
        with open(self.log.path, 'rb') as f:
            raw = f.read()
        self.assertNotIn(b'\\u0000', raw)
        echo, nosuch = self._records()
        self.assertEqual(echo['tool'], 'echo')
        self.assertEqual(echo['client'], 'nul\ufffdclient')
        args = echo['args']
        self.assertEqual(args['k\ufffdey'], 'v\ufffdal')
        self.assertEqual(args['big'], str(big))
        self.assertEqual(args['neg'], str(-big - 1))
        self.assertEqual(args['max'], big - 1)
        self.assertEqual(args['min'], -big)
        self.assertIsInstance(args['huge'], str)
        self.assertLess(len(args['huge']), 100)
        self.assertEqual(args['nested'], [{'n': str(-(10 ** 30))}])
        self.assertEqual(args[str(big)], 'int key')
        self.assertEqual(nosuch['tool'], 'no\ufffdsuch')
        self.assertIs(nosuch['ok'], False)

        def ints(value):
            if isinstance(value, bool):
                return []
            if isinstance(value, int):
                return [value]
            if isinstance(value, dict):
                return [i for v in value.values() for i in ints(v)]
            if isinstance(value, list):
                return [i for v in value for i in ints(v)]
            return []
        for record in (echo, nosuch):
            for i in ints(record):
                self.assertTrue(-2 ** 63 <= i < 2 ** 63, i)

    def test_json_safe_helpers(self):
        self.assertEqual(srv._safe_text('a\x00b\ud800'), 'a\ufffdb\ufffd')
        self.assertEqual(srv._json_safe(2 ** 63 - 1), 2 ** 63 - 1)
        self.assertEqual(srv._json_safe(-2 ** 63), -2 ** 63)
        self.assertEqual(srv._json_safe(2 ** 63), '9223372036854775808')
        self.assertIs(srv._json_safe(True), True)
        self.assertEqual(srv._json_safe({'\x00': 1}), {'\ufffd': 1})

    def test_log_row_even_if_args_cannot_be_logged(self):
        _, session = self.init()
        with mock.patch.object(srv, 'summarize_args', side_effect=RuntimeError('no')):
            resp, _ = self.rpc('tools/call', {'name': 'echo', 'arguments': {'a': 1}}, session)
        self.assertFalse(resp['result']['isError'])
        [record] = self._records()
        self.assertEqual(record['args'], '<unloggable arguments>')
        self.assertTrue(record['ok'])

    def test_log_row_even_if_record_cannot_be_encoded(self):
        _, session = self.init()
        err = io.StringIO()
        with mock.patch.object(srv, '_json_safe', side_effect=RuntimeError('no')), \
             mock.patch.object(sys, 'stderr', err):
            self.rpc('tools/call', {'name': 'fail', 'arguments': {}}, session)
        [record] = self._records()
        self.assertEqual(record['tool'], 'fail')
        self.assertIs(record['ok'], False)
        self.assertEqual(record['error'], 'it failed')
        self.assertEqual(record['args'], '<unloggable arguments>')
        self.assertIn('cannot encode', err.getvalue())

    def test_log_write_never_raises(self):
        err = io.StringIO()
        with mock.patch.object(sys, 'stderr', err), \
             mock.patch.object(srv.os, 'open', side_effect=ValueError('odd')):
            self.log.write({'tool': 'x'})
        self.assertIn('cannot write activity log', err.getvalue())

class SettingsTokenTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='gaimp-mcp-unit-')

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def _write(self, text):
        with open(os.path.join(self.dir, 'settings.json'), 'w') as f:
            f.write(text)

    def assert_fails_closed(self, s):
        expected = dict(srv.DEFAULT_SETTINGS, enabled=False)
        self.assertTrue(s.invalid)
        self.assertEqual(s.snapshot(), expected)
        self.assertIn('stays OFF', s.warnings[-1])

    def test_no_settings_file_is_defaults(self):
        s = srv.Settings(self.dir)
        self.assertFalse(s.invalid)
        self.assertEqual(s.snapshot(), srv.DEFAULT_SETTINGS)
        self.assertEqual(s.warnings, [])

    def test_settings_valid(self):
        self._write(json.dumps({'enabled': False, 'permission': 'read-only', 'port': 9000,
                                'call_timeout': 5, 'unknown': 1}))
        s = srv.Settings(self.dir)
        self.assertFalse(s.invalid)
        self.assertIs(s.get('enabled'), False)
        self.assertEqual(s.get('permission'), 'read-only')
        self.assertEqual(s.get('port'), 9000)
        self.assertEqual(s.get('call_timeout'), 5)
        self.assertEqual(s.warnings, [])

    def test_settings_validation_fails_closed(self):
        # Review B1: an invalid key used to be dropped and the rest kept,
        # so a file meant to turn the bridge down could leave it on.
        self._write(json.dumps({'permission': 'root', 'port': 99999, 'allow_remote': 'yes',
                                'call_timeout': 5, 'unknown': 1}))
        s = srv.Settings(self.dir)
        self.assert_fails_closed(s)
        self.assertEqual(len(s.warnings), 4)

    def test_settings_bad_json_fails_closed(self):
        self._write('{nope')
        self.assert_fails_closed(srv.Settings(self.dir))

    def test_settings_not_utf8_fails_closed(self):
        # Review B1: a non-UTF-8 folder name made json.load fail and the
        # bridge came up enabled at 'edit' although the user chose off.
        with open(os.path.join(self.dir, 'settings.json'), 'wb') as f:
            f.write(b'{"enabled": false, "permission": "read-only", '
                    b'"export_dirs": ["/home/\xe9l\xe8ve"]}')
        self.assert_fails_closed(srv.Settings(self.dir))

    def test_settings_unreadable_fails_closed(self):
        os.mkdir(os.path.join(self.dir, 'settings.json'))
        self.assert_fails_closed(srv.Settings(self.dir))

    def test_strict_json_corpus(self):
        # Review S1: the same corpus is run by app/tests/test-agent-bridge.c,
        # so the bridge and the Preferences page accept the same files.
        with open(os.path.join(HERE, 'strict-json-corpus.json'), encoding='utf-8') as f:
            corpus = json.load(f)
        self.assertGreater(len(corpus['cases']), 40)
        path = os.path.join(self.dir, 'settings.json')
        for case in corpus['cases']:
            with self.subTest(case['name']):
                if 'b64' in case:
                    data = base64.b64decode(case['b64'])
                else:
                    data = case['text'].encode('utf-8')
                with open(path, 'wb') as f:
                    f.write(data)
                s = srv.Settings(self.dir)
                if case['valid']:
                    self.assertFalse(s.invalid, s.warnings)
                    self.assertIs(s.get('enabled'), True)
                    self.assertEqual(s.get('permission'), 'read-only')
                else:
                    self.assertTrue(s.invalid)
                    self.assertIs(s.get('enabled'), False)

    def test_strict_json_loads(self):
        for bad in ('{"a": NaN}', '{"a": Infinity}', '{"a": -Infinity}', '{"a": 1e400}',
                    '{"a": "\\ud800"}', '{"a": "\\udc00x"}', '{"a": "\\u0000"}',
                    '{"a": 1, "a": 2}', '\ufeff{}', '{"a": 1}{"b": 2}', '{"a": 1,}',
                    "{'a': 1}", '{"a": 1} // c', '{"a": "x\ty"}'):
            with self.subTest(bad):
                with self.assertRaises(ValueError):
                    srv.strict_json_loads(bad.encode('utf-8', 'surrogatepass'))
        self.assertEqual(srv.strict_json_loads(b'{"a": [1, 2.5, "\\u00e9"]}'),
                         {'a': [1, 2.5, '\u00e9']})

    def test_token_created_0600_and_reused(self):
        token, path = srv.read_or_create_token(self.dir)
        self.assertGreaterEqual(len(token), 32)
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
        again, _ = srv.read_or_create_token(self.dir)
        self.assertEqual(token, again)

    def test_token_perms_repaired(self):
        token, path = srv.read_or_create_token(self.dir)
        os.chmod(path, 0o644)
        again, _ = srv.read_or_create_token(self.dir)
        self.assertEqual(token, again)
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)

    def test_token_symlink_not_followed(self):
        target = os.path.join(self.dir, 'elsewhere')
        with open(target, 'w') as f:
            f.write('x' * 64)
        _, path = srv.read_or_create_token(self.dir)
        os.unlink(path)
        os.symlink(target, path)
        token, path2 = srv.read_or_create_token(self.dir)
        self.assertFalse(os.path.islink(path2))
        self.assertNotEqual(token, 'x' * 64)
        with open(target) as f:
            self.assertEqual(f.read(), 'x' * 64)

    def test_young_garbage_token_replaced(self):
        # A fresh but unusable token file (e.g. left by a crash mid-write)
        # must not make startup fail: it is replaced once it is stale.
        path = os.path.join(self.dir, 'token')
        with open(path, 'w') as f:
            f.write('junk')
        token, _ = srv.read_or_create_token(self.dir)
        self.assertGreaterEqual(len(token), 32)
        with open(path) as f:
            self.assertEqual(f.read().strip(), token)

    def test_token_fifo_does_not_hang(self):
        path = os.path.join(self.dir, 'token')
        os.mkfifo(path)
        token, _ = srv.read_or_create_token(self.dir)
        self.assertGreaterEqual(len(token), 32)
        self.assertTrue(os.path.isfile(path))

    def test_token_creation_race(self):
        # Review finding 3: concurrent first starts must agree on one token.
        script = ('import sys; sys.path.insert(0, %r); import gaimp_mcp_server as s; '
                  'print(s.read_or_create_token(sys.argv[1])[0])' % os.path.dirname(HERE))
        for round_ in range(5):
            d = os.path.join(self.dir, 'r%d' % round_)
            os.makedirs(d)
            procs = [subprocess.Popen([sys.executable, '-c', script, d], stdout=subprocess.PIPE)
                     for _ in range(8)]
            tokens = {p.communicate(timeout=60)[0].strip() for p in procs}
            self.assertEqual(len(tokens), 1, tokens)
            with open(os.path.join(d, 'token'), 'rb') as f:
                self.assertEqual(f.read().strip(), tokens.pop())

    def test_token_regenerate_request(self):
        token, path = srv.read_or_create_token(self.dir)
        marker = os.path.join(self.dir, srv.TOKEN_REGENERATE)
        open(marker, 'w').close()
        warnings = []
        new, path2 = srv.read_or_create_token(self.dir, warnings)
        self.assertEqual(path, path2)
        self.assertNotEqual(new, token)
        self.assertGreaterEqual(len(new), 32)
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
        with open(path) as f:
            self.assertEqual(f.read().strip(), new)
        self.assertFalse(os.path.lexists(marker))
        self.assertTrue(any('replaced' in w for w in warnings), warnings)
        # Only once: the next start keeps the new token.
        again, _ = srv.read_or_create_token(self.dir)
        self.assertEqual(again, new)
        self.assertEqual([n for n in os.listdir(self.dir) if n.startswith('token.')], [])

    def test_token_regenerate_waits_for_running_bridge(self):
        # Another live GAIMP still serves with the old token: replacing it
        # would lock that GAIMP's clients out, so the request waits.
        token, path = srv.read_or_create_token(self.dir)
        marker = os.path.join(self.dir, srv.TOKEN_REGENERATE)
        open(marker, 'w').close()
        other = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])
        try:
            srv.write_json_atomic(os.path.join(self.dir, 'server.json'), {'pid': other.pid})
            warnings = []
            same, _ = srv.read_or_create_token(self.dir, warnings)
            self.assertEqual(same, token)
            self.assertTrue(os.path.lexists(marker))
            self.assertTrue(any('another GAIMP' in w for w in warnings), warnings)
        finally:
            other.kill()
            other.wait()
        # Once it has quit (stale server.json), the request is honoured.
        new, _ = srv.read_or_create_token(self.dir)
        self.assertNotEqual(new, token)
        self.assertFalse(os.path.lexists(marker))

    def test_token_regenerate_ignores_own_pid(self):
        token, _ = srv.read_or_create_token(self.dir)
        srv.write_json_atomic(os.path.join(self.dir, 'server.json'), {'pid': os.getpid()})
        open(os.path.join(self.dir, srv.TOKEN_REGENERATE), 'w').close()
        new, _ = srv.read_or_create_token(self.dir)
        self.assertNotEqual(new, token)

    def test_loopback_detection(self):
        for host in ('127.0.0.1', '::1', 'localhost'):
            self.assertTrue(srv.is_loopback_host(host), host)
        for host in ('0.0.0.0', '192.168.1.2', '::'):
            self.assertFalse(srv.is_loopback_host(host), host)


class HttpTests(unittest.TestCase):
    def setUp(self):
        self.gimpdir = tempfile.mkdtemp(prefix='gaimp-mcp-unit-')
        self.bridge = srv.BridgeServer(self.gimpdir, FakeBackend(), env={'GAIMP_MCP_PORT': '0'})
        self.info = self.bridge.start()

    def tearDown(self):
        self.bridge.stop()
        shutil.rmtree(self.gimpdir, ignore_errors=True)

    def post(self, body, headers=None, token=True):
        conn = http.client.HTTPConnection('127.0.0.1', self.info['port'], timeout=10)
        h = {'Content-Type': 'application/json', 'Accept': 'application/json, text/event-stream'}
        if token:
            h['Authorization'] = 'Bearer ' + self.bridge.token
        h.update(headers or {})
        conn.request('POST', '/mcp', body=json.dumps(body).encode(), headers=h)
        resp = conn.getresponse()
        data = resp.read()
        conn.close()
        return resp, data

    def test_server_json(self):
        path = os.path.join(self.gimpdir, 'gaimp-mcp', 'server.json')
        with open(path) as f:
            info = json.load(f)
        self.assertEqual(info['port'], self.info['port'])
        self.assertEqual(info['host'], '127.0.0.1')
        self.assertNotIn('token', info)

    def test_auth_and_origin(self):
        msg = {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
               'params': {'protocolVersion': '2025-06-18', 'capabilities': {},
                          'clientInfo': {'name': 'unit'}}}
        resp, _ = self.post(msg, token=False)
        self.assertEqual(resp.status, 401)
        resp, _ = self.post(msg, headers={'Authorization': 'Bearer wrong'})
        self.assertEqual(resp.status, 401)
        resp, _ = self.post(msg, headers={'Origin': 'http://evil.example'})
        self.assertEqual(resp.status, 403)
        resp, data = self.post(msg, headers={'Origin': 'http://localhost:%d' % self.info['port']})
        self.assertEqual(resp.status, 200)
        self.assertTrue(resp.getheader('Mcp-Session-Id'))
        self.assertEqual(json.loads(data)['result']['serverInfo']['name'], 'gaimp-mcp')

    def test_stop_removes_server_json(self):
        path = os.path.join(self.gimpdir, 'gaimp-mcp', 'server.json')
        self.bridge.stop()
        self.assertFalse(os.path.exists(path))

    def _init_msg(self):
        return {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
                'params': {'protocolVersion': '2025-06-18', 'capabilities': {},
                           'clientInfo': {'name': 'unit'}}}

    def test_session_required(self):
        # Review finding 7: after initialize every request needs a session.
        ping = {'jsonrpc': '2.0', 'id': 2, 'method': 'ping'}
        resp, _ = self.post(ping)
        self.assertEqual(resp.status, 400)
        resp, _ = self.post(ping, headers={'Mcp-Session-Id': 'nope'})
        self.assertEqual(resp.status, 404)
        resp, _ = self.post(self._init_msg())
        sid = resp.getheader('Mcp-Session-Id')
        resp, data = self.post(ping, headers={'Mcp-Session-Id': sid})
        self.assertEqual(resp.status, 200)
        self.assertEqual(json.loads(data)['result'], {})

    def test_accept_header(self):
        resp, _ = self.post(self._init_msg(), headers={'Accept': 'text/html'})
        self.assertEqual(resp.status, 406)
        resp, _ = self.post(self._init_msg(), headers={'Accept': 'application/json;q=0'})
        self.assertEqual(resp.status, 406)
        for accept in ('application/json', '*/*', 'text/event-stream, application/*'):
            resp, _ = self.post(self._init_msg(), headers={'Accept': accept})
            self.assertEqual(resp.status, 200, accept)

    def test_idle_connection_timeout(self):
        old = srv._Handler.timeout
        srv._Handler.timeout = 1
        try:
            s = socket.create_connection(('127.0.0.1', self.info['port']), 5)
            s.settimeout(10)
            t0 = time.monotonic()
            data = s.recv(100)   # server must hang up on the idle client
            self.assertEqual(data, b'')
            self.assertLess(time.monotonic() - t0, 8)
            s.close()
        finally:
            srv._Handler.timeout = old

    def test_trickle_request_deadline(self):
        # One byte every 0.5 s never trips the (2 s) per-recv timeout, but the
        # whole request must arrive within REQUEST_DEADLINE (here 2 s).
        old = (srv._Handler.timeout, srv.REQUEST_DEADLINE)
        srv._Handler.timeout = 2
        srv.REQUEST_DEADLINE = 2
        try:
            s = socket.create_connection(('127.0.0.1', self.info['port']), 5)
            s.settimeout(0.5)
            t0 = time.monotonic()
            request = b'POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n' + b'X-Pad: ' + b'a' * 200
            closed = False
            for byte in request:
                try:
                    s.sendall(bytes([byte]))
                except OSError:
                    closed = True
                    break
                try:
                    if s.recv(100) == b'':
                        closed = True
                        break
                except socket.timeout:
                    pass
                if time.monotonic() - t0 > 15:
                    break
            elapsed = time.monotonic() - t0
            s.close()
            self.assertTrue(closed, 'trickling client was never disconnected')
            self.assertLess(elapsed, 8)
        finally:
            srv._Handler.timeout, srv.REQUEST_DEADLINE = old

    def test_connection_cap(self):
        d = tempfile.mkdtemp(prefix='gaimp-mcp-unit-')
        old = srv.MAX_CONNECTIONS
        srv.MAX_CONNECTIONS = 2
        b = srv.BridgeServer(d, FakeBackend(), env={'GAIMP_MCP_PORT': '0'})
        info = b.start()
        srv.MAX_CONNECTIONS = old
        try:
            idle = [socket.create_connection(('127.0.0.1', info['port']), 5) for _ in range(2)]
            time.sleep(0.3)
            s = socket.create_connection(('127.0.0.1', info['port']), 5)
            s.settimeout(5)
            self.assertTrue(s.recv(100).startswith(b'HTTP/1.1 503'))
            s.close()
            for c in idle:
                c.close()
            time.sleep(0.3)
            conn = http.client.HTTPConnection('127.0.0.1', info['port'], timeout=5)
            conn.request('GET', '/mcp')
            self.assertEqual(conn.getresponse().status, 401)
            conn.close()
        finally:
            b.stop()
            shutil.rmtree(d, ignore_errors=True)

    def test_host_checked_in_remote_mode(self):
        # Review finding 5: remote mode keeps a Host allowlist.
        d = tempfile.mkdtemp(prefix='gaimp-mcp-unit-')
        try:
            os.makedirs(os.path.join(d, 'gaimp-mcp'))
            with open(os.path.join(d, 'gaimp-mcp', 'settings.json'), 'w') as f:
                json.dump({'bind': '0.0.0.0', 'allow_remote': True,
                           'allowed_hosts': ['gaimp.example']}, f)
            b = srv.BridgeServer(d, FakeBackend(), env={'GAIMP_MCP_PORT': '0'})
            info = b.start()
            try:
                self.assertTrue(info['remote'])

                def go(host):
                    conn = http.client.HTTPConnection('127.0.0.1', info['port'], timeout=10)
                    conn.putrequest('POST', '/mcp', skip_host=True)
                    body = json.dumps(self._init_msg()).encode()
                    for k, v in (('Host', host), ('Content-Type', 'application/json'),
                                 ('Authorization', 'Bearer ' + b.token),
                                 ('Content-Length', str(len(body)))):
                        conn.putheader(k, v)
                    conn.endheaders(body)
                    st = conn.getresponse().status
                    conn.close()
                    return st
                self.assertEqual(go('evil.example:%d' % info['port']), 403)
                self.assertEqual(go('gaimp.example:%d' % info['port']), 200)
                self.assertEqual(go('127.0.0.1:%d' % info['port']), 200)
            finally:
                b.stop()
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def test_remote_bind_refused_without_opt_in(self):
        d = tempfile.mkdtemp(prefix='gaimp-mcp-unit-')
        try:
            os.makedirs(os.path.join(d, 'gaimp-mcp'))
            with open(os.path.join(d, 'gaimp-mcp', 'settings.json'), 'w') as f:
                json.dump({'bind': '0.0.0.0'}, f)
            b = srv.BridgeServer(d, FakeBackend(), env={'GAIMP_MCP_PORT': '0'})
            info = b.start()
            try:
                self.assertEqual(info['host'], '127.0.0.1')
                self.assertFalse(info['remote'])
                self.assertTrue(any('allow_remote' in w for w in info['warnings']))
            finally:
                b.stop()
        finally:
            shutil.rmtree(d, ignore_errors=True)


class _FakeBridgeHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_POST(self):
        st = self.server.state
        msg = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        sid = self.headers.get('Mcp-Session-Id')
        st['seen'].append((msg.get('method'), msg.get('id'), sid))

        def send(code, obj, headers=()):
            body = json.dumps(obj).encode() if obj is not None else b''
            self.send_response(code)
            for k, v in headers:
                self.send_header(k, v)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        if msg.get('method') == 'initialize':
            st['n'] += 1
            st['session'] = 's%d' % st['n']
            send(200, {'jsonrpc': '2.0', 'id': msg['id'],
                       'result': {'protocolVersion': '2025-06-18', 'capabilities': {},
                                  'serverInfo': {'name': 'fake'}}},
                 [('Mcp-Session-Id', st['session'])])
        elif 'id' not in msg:
            send(202, None)
        elif sid != st['session']:
            send(404, {'jsonrpc': '2.0', 'id': None,
                       'error': {'code': -32600, 'message': 'Unknown session'}})
        elif msg.get('method') == 'bad':
            send(400, {'jsonrpc': '2.0', 'id': None,
                       'error': {'code': -32600, 'message': 'rejected'}})
        else:
            send(200, {'jsonrpc': '2.0', 'id': msg['id'], 'result': {'ok': sid}})


class ShimUnitTests(unittest.TestCase):
    """The stdio shim against a fake bridge (no GAIMP needed)."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='gaimp-mcp-shim-')
        os.makedirs(os.path.join(self.dir, 'gaimp-mcp'))
        with open(os.path.join(os.path.dirname(HERE), 'gaimp-mcp.in')) as f:
            src = f.read()
        for k, v in (('GIMPDIR', 'GAIMP'), ('GIMP_APP_VERSION', '3.3'),
                     ('GIMP_CONSOLE', 'gaimp-console-3.3'), ('GIMP_VERSION', 'test')):
            src = src.replace('@%s@' % k, v)
        self.shim = os.path.join(self.dir, 'gaimp-mcp-shim.py')
        with open(self.shim, 'w') as f:
            f.write(src)
        self.httpd = http.server.ThreadingHTTPServer(('127.0.0.1', 0), _FakeBridgeHandler)
        self.httpd.state = {'n': 0, 'session': None, 'seen': []}
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()
        port = self.httpd.server_address[1]
        token = os.path.join(self.dir, 'gaimp-mcp', 'token')
        with open(token, 'w') as f:
            f.write('t' * 40)
        with open(os.path.join(self.dir, 'gaimp-mcp', 'server.json'), 'w') as f:
            json.dump({'url': 'http://127.0.0.1:%d/mcp' % port, 'host': '127.0.0.1',
                       'port': port, 'pid': os.getpid(), 'token_file': token}, f)

    def tearDown(self):
        self.httpd.shutdown()
        self.httpd.server_close()
        shutil.rmtree(self.dir, ignore_errors=True)

    def test_error_ids_and_session_recovery(self):
        env = dict(os.environ, GIMP3_DIRECTORY=self.dir, GAIMP_MCP_NO_LAUNCH='1')
        p = subprocess.Popen([sys.executable, self.shim], stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, text=True)

        def ask(msg):
            p.stdin.write(json.dumps(msg) + '\n')
            p.stdin.flush()
            return json.loads(p.stdout.readline())
        try:
            r = ask({'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
                     'params': {'protocolVersion': '2025-06-18', 'capabilities': {},
                                'clientInfo': {'name': 'unit'}}})
            self.assertEqual(r['id'], 1)
            p.stdin.write(json.dumps({'jsonrpc': '2.0', 'method': 'notifications/initialized'})
                          + '\n')
            r = ask({'jsonrpc': '2.0', 'id': 2, 'method': 'ping'})
            self.assertEqual(r, {'jsonrpc': '2.0', 'id': 2, 'result': {'ok': 's1'}})
            # An HTTP-level error without an id is answered with the
            # client's request id instead of id: null (review finding 6c).
            r = ask({'jsonrpc': '2.0', 'id': 3, 'method': 'bad'})
            self.assertEqual(r['id'], 3)
            self.assertEqual(r['error']['message'], 'rejected')
            # The bridge "restarts" and forgets the session: the shim
            # re-initializes transparently and retries.
            self.httpd.state['session'] = 'gone'
            r = ask({'jsonrpc': '2.0', 'id': 4, 'method': 'ping'})
            self.assertEqual(r, {'jsonrpc': '2.0', 'id': 4, 'result': {'ok': 's2'}})
            methods = [m for m, _, _ in self.httpd.state['seen']]
            self.assertEqual(methods[-4:], ['ping', 'initialize', 'notifications/initialized',
                                            'ping'])
        finally:
            p.stdin.close()
            p.wait(20)
            p.stdout.close()
            p.stderr.close()


class PngTests(unittest.TestCase):
    def test_round_trip(self):
        for bpp in (1, 2, 3, 4):
            w, h = 5, 3
            pixels = bytes((x * 40 + y * 7 + c) % 256
                           for y in range(h) for x in range(w) for c in range(bpp))
            data = png.encode(w, h, bpp, pixels)
            decoded = png.decode(data)
            for y in range(h):
                for x in range(w):
                    i = (y * w + x) * bpp
                    self.assertEqual(tuple(png.pixel(decoded, x, y)), tuple(pixels[i:i + bpp]))


if __name__ == '__main__':
    unittest.main()
