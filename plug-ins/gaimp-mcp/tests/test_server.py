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

import http.client
import json
import os
import shutil
import stat
import sys
import tempfile
import unittest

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

    def call_tool(self, name, args, settings):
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
        with open(os.path.join(self.dir, 'settings.json'), 'w') as f:
            json.dump({'permission': 'full'}, f)
        os.utime(os.path.join(self.dir, 'settings.json'), ns=(1, 1))
        resp, _ = self.rpc('tools/list', {}, session)
        self.assertEqual([t['name'] for t in resp['result']['tools']], ['echo', 'danger'])


class SettingsTokenTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix='gaimp-mcp-unit-')

    def tearDown(self):
        shutil.rmtree(self.dir, ignore_errors=True)

    def test_settings_validation(self):
        with open(os.path.join(self.dir, 'settings.json'), 'w') as f:
            json.dump({'permission': 'root', 'port': 99999, 'allow_remote': 'yes',
                       'call_timeout': 5, 'unknown': 1}, f)
        s = srv.Settings(self.dir)
        self.assertEqual(s.get('permission'), 'edit')
        self.assertEqual(s.get('port'), srv.DEFAULT_PORT)
        self.assertIs(s.get('allow_remote'), False)
        self.assertEqual(s.get('call_timeout'), 5)
        self.assertEqual(len(s.warnings), 3)

    def test_settings_bad_json(self):
        with open(os.path.join(self.dir, 'settings.json'), 'w') as f:
            f.write('{nope')
        s = srv.Settings(self.dir)
        self.assertEqual(s.snapshot(), srv.DEFAULT_SETTINGS)
        self.assertTrue(s.warnings)

    def test_token_created_0600_and_reused(self):
        token, path = srv.read_or_create_token(self.dir)
        self.assertGreaterEqual(len(token), 32)
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
        again, _ = srv.read_or_create_token(self.dir)
        self.assertEqual(token, again)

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
