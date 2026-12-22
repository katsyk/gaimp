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

"""Tests of the gaimp-assistant direct-provider helper.

Everything runs locally: a fake provider (http.server) speaks each
provider's wire format, an in-process GAIMP MCP bridge with a fake tool
backend runs the tools, and fake keyring programs (secret-tool, security)
or a fake advapi32 stand in for the system keyring.  The real keyring and
the network are never used: the helper runs with PATH set to a directory
that holds only the fakes, and with no D-Bus session address.
"""

import base64
import contextlib
import http.server
import io
import importlib.machinery
import importlib.util
import json
import os
import re
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.dirname(HERE)
sys.path.insert(0, SRC)

import gaimp_mcp_server as srv       # noqa: E402

KEY = 'sk-test-0123456789abcdefSECRET'
PNG = base64.b64encode(b'\x89PNG\r\n\x1a\nfake-png-bytes').decode('ascii')


def helper_path():
    explicit = os.environ.get('GAIMP_ASSISTANT_TEST_HELPER')
    if explicit:
        return explicit
    root = os.environ.get('GIMP_GLOBAL_BUILD_ROOT')
    if root:
        built = os.path.join(root, 'plug-ins', 'gaimp-mcp', 'gaimp-assistant')
        if os.path.exists(built):
            return built
    return os.path.join(SRC, 'gaimp-assistant.in')


def load_helper():
    loader = importlib.machinery.SourceFileLoader('gaimp_assistant_mod', helper_path())
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


# Fake tool backend behind a real (in-process) bridge ---------------------------

class ToolBackend:
    def __init__(self):
        self.calls = []

    def instructions(self):
        return 'bridge instructions for tests'

    def list_tools(self, permission):
        return [{'name': 'echo', 'description': 'Echo the arguments.',
                 'inputSchema': {'type': 'object',
                                 'properties': {'a': {'type': 'integer'},
                                                'mode': {'type': ['string', 'null'],
                                                         'enum': ['x', 'y']}},
                                 'required': ['a'], 'additionalProperties': False}},
                {'name': 'render_view', 'description': 'Render.',
                 'inputSchema': {'type': 'object',
                                 'properties': {'image_id': {'type': 'integer'},
                                                'layer_id': {'type': 'integer'},
                                                'max_size': {'type': 'integer'}}}},
                {'name': 'fail', 'inputSchema': {'type': 'object'}}]

    def has_tool(self, name):
        return name in ('echo', 'render_view', 'fail')

    def call_tool(self, name, args, settings, record=None):
        self.calls.append((name, args))
        if name == 'fail':
            raise srv.ToolError('it failed')
        if name == 'render_view':
            return ([{'type': 'image', 'data': PNG, 'mimeType': 'image/png'},
                     {'type': 'text', 'text': json.dumps({'image_id': args.get('image_id'),
                                                          'width': 4, 'height': 4})}], None)
        return [{'type': 'text', 'text': json.dumps(args)}], {'echo': args}

    def list_resources(self):
        return []

    def list_resource_templates(self):
        return []

    def read_resource(self, uri, settings):
        raise srv.ToolError('no such resource')


# Fake provider ---------------------------------------------------------------

class FakeProvider:
    """Scripted HTTP server: each request pops the next (status, body,
    headers, delay) and is recorded."""

    def __init__(self):
        self.script = []
        self.default = None
        self.requests = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def _serve(self):
                n = int(self.headers.get('Content-Length') or 0)
                body = self.rfile.read(n) if n else b''
                outer.requests.append({'method': self.command, 'path': self.path,
                                       'headers': {k.lower(): v for k, v
                                                   in self.headers.items()},
                                       'raw': body,
                                       'json': json.loads(body) if body else None})
                item = outer.script.pop(0) if outer.script else outer.default
                if item is None:
                    item = (500, {'error': {'message': 'script exhausted'}})
                status, payload = item[0], item[1]
                headers = item[2] if len(item) > 2 else {}
                delay = item[3] if len(item) > 3 else 0
                if delay:
                    time.sleep(delay)
                data = payload if isinstance(payload, bytes) else json.dumps(payload).encode()
                try:
                    self.send_response(status)
                    self.send_header('Content-Type', 'application/json')
                    self.send_header('Content-Length', str(len(data)))
                    for k, v in headers.items():
                        self.send_header(k, v)
                    self.end_headers()
                    self.wfile.write(data)
                except OSError:
                    pass

            do_GET = do_POST = _serve

        self.httpd = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.url = 'http://127.0.0.1:%d' % self.port
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


# Fake keyrings ---------------------------------------------------------------

FAKE_SECRET_TOOL = r'''#!%(python)s
import json, os, sys
store = os.environ['FAKE_KEYRING_STORE']
with open(os.environ['FAKE_KEYRING_ARGV'], 'a') as f:
    f.write(json.dumps(sys.argv[1:]) + '\n')
if os.environ.get('FAKE_KEYRING_BROKEN'):
    sys.stderr.write('Cannot autolaunch D-Bus without X11 $DISPLAY\n')
    sys.exit(1)
try:
    data = json.load(open(store))
except (OSError, ValueError):
    data = {}
cmd, args = sys.argv[1], sys.argv[2:]
args = [a for a in args if not a.startswith('--label')]
attrs = '|'.join(args)
if cmd == 'store':
    data[attrs] = sys.stdin.read()
elif cmd == 'lookup':
    if attrs not in data:
        sys.exit(1)
    sys.stdout.write(data[attrs])
    sys.exit(0)
elif cmd == 'clear':
    data.pop(attrs, None)
json.dump(data, open(store, 'w'))
'''

FAKE_SECURITY = r'''#!%(python)s
import json, os, shlex, sys
store = os.environ['FAKE_KEYRING_STORE']
with open(os.environ['FAKE_KEYRING_ARGV'], 'a') as f:
    f.write(json.dumps(sys.argv[1:]) + '\n')
try:
    data = json.load(open(store))
except (OSError, ValueError):
    data = {}
def opts(args):
    o, i = {}, 0
    while i < len(args):
        if args[i] in ('-s', '-a', '-w', '-l') and i + 1 < len(args) and not args[i + 1].startswith('-'):
            o[args[i]] = args[i + 1]; i += 2
        else:
            o[args[i]] = True; i += 1
    return o
argv = sys.argv[1:]
if argv == ['-i']:
    for line in sys.stdin:
        argv = shlex.split(line)
        if argv and argv[0] == 'add-generic-password':
            o = opts(argv[1:])
            data[o['-s'] + '|' + o['-a']] = o['-w'] + ('-mangled' if os.environ.get('FAKE_SECURITY_MANGLE') else '')
    json.dump(data, open(store, 'w'))
    sys.exit(0)
o = opts(argv[1:])
k = o['-s'] + '|' + o['-a']
if argv[0] == 'find-generic-password':
    if k not in data:
        sys.stderr.write('security: SecKeychainSearchCopyNext: The specified item could not be found in the keychain.\n')
        sys.exit(44)
    print(data[k])
elif argv[0] == 'delete-generic-password':
    if k not in data:
        sys.exit(44)
    del data[k]
    json.dump(data, open(store, 'w'))
'''


class Env:
    """Temp dirs, fake keyring programs, bridge and fake provider."""

    def __init__(self, keyring='secret-tool', bridge=True):
        self.root = tempfile.mkdtemp(prefix='gaimp-assistant-test-')
        self.gimpdir = os.path.join(self.root, 'config')
        self.bindir = os.path.join(self.root, 'bin')
        os.makedirs(self.gimpdir)
        os.makedirs(self.bindir)
        self.store = os.path.join(self.root, 'keyring.json')
        self.argv_log = os.path.join(self.root, 'keyring-argv.log')
        self.keyring = keyring
        for name, text in (('secret-tool', FAKE_SECRET_TOOL), ('security', FAKE_SECURITY)):
            path = os.path.join(self.bindir, name)
            with open(path, 'w') as f:
                f.write(text % {'python': sys.executable})
            os.chmod(path, stat.S_IRWXU)
        self.provider = FakeProvider()
        self.backend = ToolBackend()
        self.bridge = None
        if bridge:
            self.bridge = srv.BridgeServer(self.gimpdir, self.backend,
                                           env={'GAIMP_MCP_PORT': '0'})
            self.bridge.start()

    def env(self, extra=None):
        env = {'PATH': self.bindir, 'HOME': self.root,
               'FAKE_KEYRING_STORE': self.store, 'FAKE_KEYRING_ARGV': self.argv_log,
               'GAIMP_ASSISTANT_KEYRING': self.keyring, 'GIMP3_DIRECTORY': self.gimpdir,
               'LANG': 'C.UTF-8'}
        env.update(extra or {})
        return env

    def run(self, req, extra_env=None, timeout=60):
        req = dict(req)
        req.setdefault('config_dir', self.gimpdir)
        p = subprocess.run([sys.executable, '-I', helper_path()],
                           input=(json.dumps(req) + '\n').encode(), capture_output=True,
                           env=self.env(extra_env), timeout=timeout)
        out = p.stdout.decode()
        events = [json.loads(line) for line in out.splitlines() if line.strip()]
        return p, out, p.stderr.decode(), events

    def set_key(self, provider, key=KEY):
        p, out, err, events = self.run({'mode': 'set-key', 'provider': provider, 'key': key})
        assert events == [{'type': 'key', 'provider': provider, 'set': True}], (out, err)

    def close(self):
        if self.bridge:
            self.bridge.stop()
        self.provider.close()
        shutil.rmtree(self.root, ignore_errors=True)

    def all_files_text(self):
        """Every file the bridge and the helper wrote, except the token file."""
        token_file = self.bridge.token_path if self.bridge else None
        for base, _dirs, files in os.walk(self.gimpdir):
            for name in files:
                path = os.path.join(base, name)
                if path == token_file:
                    continue
                with open(path, 'rb') as f:
                    yield path, f.read().decode('utf-8', 'replace')


def anthropic_tool_use(tid, name, args, text=None):
    content = ([{'type': 'text', 'text': text}] if text else []) + \
        [{'type': 'tool_use', 'id': tid, 'name': name, 'input': args}]
    return (200, {'id': 'msg_1', 'type': 'message', 'role': 'assistant', 'content': content,
                  'stop_reason': 'tool_use',
                  'usage': {'input_tokens': 10, 'output_tokens': 5}})


def anthropic_text(text):
    return (200, {'id': 'msg_2', 'type': 'message', 'role': 'assistant',
                  'content': [{'type': 'text', 'text': text}], 'stop_reason': 'end_turn',
                  'usage': {'input_tokens': 20, 'output_tokens': 7,
                            'cache_read_input_tokens': 3}})


def openai_tool_call(cid, name, args_json):
    return (200, {'id': 'c1', 'choices': [{'index': 0, 'finish_reason': 'tool_calls',
                                           'message': {'role': 'assistant', 'content': None,
                                                       'tool_calls': [{'id': cid, 'type': 'function',
                                                                       'function': {'name': name,
                                                                                    'arguments': args_json}}]}}],
                  'usage': {'prompt_tokens': 11, 'completion_tokens': 4}})


def openai_text(text):
    return (200, {'id': 'c2', 'choices': [{'index': 0, 'finish_reason': 'stop',
                                           'message': {'role': 'assistant', 'content': text}}],
                  'usage': {'prompt_tokens': 30, 'completion_tokens': 6}})


def gemini_call(name, args):
    return (200, {'candidates': [{'content': {'role': 'model', 'parts': [
        {'functionCall': {'name': name, 'args': args}, 'thoughtSignature': 'sig-abc'}]}}],
        'usageMetadata': {'promptTokenCount': 9, 'candidatesTokenCount': 3}})


def gemini_text(text):
    return (200, {'candidates': [{'content': {'role': 'model', 'parts': [{'text': text}]}}],
                  'usageMetadata': {'promptTokenCount': 15, 'candidatesTokenCount': 2}})


class Base(unittest.TestCase):
    keyring = 'secret-tool'

    def setUp(self):
        self.e = Env(self.keyring)

    def tearDown(self):
        self.e.close()

    def assert_no_secrets(self, out, err):
        token = self.e.bridge.token
        for text in (out, err):
            self.assertNotIn(KEY, text)
            self.assertNotIn(token, text)
        for r in self.e.provider.requests:
            blob = json.dumps(r['headers']) + r['raw'].decode('utf-8', 'replace') + r['path']
            self.assertNotIn(token, blob)
        for path, text in self.e.all_files_text():
            self.assertNotIn(KEY, text, path)
            self.assertNotIn(token, text, path)
        with open(self.e.argv_log) as f:
            self.assertNotIn(KEY, f.read())


class ProviderLoopTests(Base):
    def run_req(self, provider, **kw):
        req = {'mode': 'run', 'provider': provider, 'base_url': self.e.provider.url,
               'prompt': 'make it pop'}
        req.update(kw)
        return self.e.run(req)

    def test_anthropic_tool_loop(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [anthropic_tool_use('tu_1', 'echo', {'a': 1}, 'Working.'),
                                  anthropic_text('Done.')]
        p, out, err, ev = self.run_req('anthropic')
        self.assertEqual(p.returncode, 0, err)
        types = [x['type'] for x in ev]
        # One event per content block: the text, then the tool call.
        self.assertEqual(types, ['system', 'assistant', 'assistant', 'user', 'assistant',
                                 'result'], out)
        self.assertEqual(ev[0]['model'], 'Anthropic · claude-sonnet-5-6')
        self.assertEqual(ev[1]['message']['content'],
                         [{'type': 'text', 'text': 'Working.'}])
        self.assertEqual(ev[2]['message']['content'],
                         [{'type': 'tool_use', 'id': 'tu_1', 'name': 'echo', 'input': {'a': 1}}])
        res = ev[3]['message']['content'][0]
        self.assertEqual(res['tool_use_id'], 'tu_1')
        self.assertEqual(json.loads(res['content'][0]['text']), {'a': 1})
        self.assertFalse(res['is_error'])
        final = ev[-1]
        self.assertEqual((final['subtype'], final['is_error'], final['num_turns']),
                         ('success', False, 2))
        self.assertEqual(final['usage'], {'input_tokens': 33, 'output_tokens': 12})
        # The answer is shown once, in the assistant event; the result
        # event only closes the run.
        self.assertEqual(final['result'], '')
        self.assertEqual(out.count('Done.'), 1, out)
        self.assertEqual(final['session_id'], ev[0]['session_id'])
        self.assertEqual(self.e.backend.calls, [('echo', {'a': 1})])

        r1, r2 = self.e.provider.requests
        self.assertEqual(r1['path'], '/v1/messages')
        self.assertEqual(r1['headers']['x-api-key'], KEY)
        self.assertEqual(r1['headers']['anthropic-version'], '2023-06-01')
        self.assertEqual(r1['json']['max_tokens'], 16384)
        self.assertEqual(r1['json']['model'], 'claude-sonnet-5-6')
        self.assertNotIn('authorization', r1['headers'])
        self.assertIn('bridge instructions for tests', r1['json']['system'])
        names = [t['name'] for t in r1['json']['tools']]
        self.assertEqual(names, ['echo', 'render_view', 'fail'])
        self.assertEqual(r1['json']['tools'][0]['input_schema']['required'], ['a'])
        self.assertEqual(r1['json']['messages'][0]['role'], 'user')
        last = r2['json']['messages'][-1]
        self.assertEqual(last['content'][0]['type'], 'tool_result')
        self.assertEqual(last['content'][0]['tool_use_id'], 'tu_1')
        # The run went through the bridge: activity log row as gaimp-assistant.
        with open(os.path.join(self.e.gimpdir, 'gaimp-mcp', 'activity.jsonl')) as f:
            rows = [json.loads(line) for line in f]
        rows = [r for r in rows if r.get('tool')]
        self.assertEqual([r['tool'] for r in rows], ['echo'])
        self.assertTrue(rows[0]['client'].startswith('gaimp-assistant'), rows)
        self.assertEqual(rows[0]['permission'], 'edit')
        self.assert_no_secrets(out, err)

    def test_openai_tool_loop(self):
        self.e.set_key('openai')
        self.e.provider.script = [openai_tool_call('call_9', 'echo', '{"a": 2}'),
                                  openai_text('All set.')]
        p, out, err, ev = self.run_req('openai')
        self.assertEqual([x['type'] for x in ev],
                         ['system', 'assistant', 'user', 'assistant', 'result'], out)
        self.assertEqual(ev[0]['model'], 'OpenAI · gpt-6.3-astra')
        self.assertEqual(ev[-1]['usage'], {'input_tokens': 41, 'output_tokens': 10})
        r1, r2 = self.e.provider.requests
        self.assertEqual(r1['path'], '/chat/completions')
        self.assertEqual(r1['headers']['authorization'], 'Bearer ' + KEY)
        self.assertEqual(r1['json']['messages'][0]['role'], 'system')
        self.assertEqual(r1['json']['tools'][0]['type'], 'function')
        self.assertEqual(r1['json']['tools'][0]['function']['name'], 'echo')
        tool_msg = r2['json']['messages'][-1]
        self.assertEqual(tool_msg['role'], 'tool')
        self.assertEqual(tool_msg['tool_call_id'], 'call_9')
        self.assertEqual(json.loads(tool_msg['content']), {'a': 2})
        self.assertEqual(r2['json']['messages'][-2]['tool_calls'][0]['id'], 'call_9')
        self.assert_no_secrets(out, err)

    def test_openai_bad_arguments_and_unknown_tool_go_back_to_model(self):
        self.e.set_key('openai')
        bad = openai_tool_call('c1', 'echo', '{not json')
        unknown = openai_tool_call('c2', 'rm_rf', '{}')
        self.e.provider.script = [bad, unknown, openai_text('ok')]
        p, out, err, ev = self.run_req('openai')
        results = [x['message']['content'][0] for x in ev if x['type'] == 'user']
        self.assertTrue(all(r['is_error'] for r in results), out)
        self.assertIn('not valid JSON', results[0]['content'][0]['text'])
        self.assertIn('no tool named', results[1]['content'][0]['text'])
        self.assertEqual(self.e.backend.calls, [])
        self.assertEqual(ev[-1]['subtype'], 'success')

    def test_tool_error_is_reported_to_model(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [anthropic_tool_use('t1', 'fail', {}), anthropic_text('Sorry')]
        p, out, err, ev = self.run_req('anthropic')
        res = ev[2]['message']['content'][0]
        self.assertTrue(res['is_error'])
        sent = self.e.provider.requests[1]['json']['messages'][-1]['content'][0]
        self.assertTrue(sent['is_error'])
        self.assertIn('it failed', sent['content'][0]['text'])

    def test_xai_uses_openai_wire_format(self):
        self.e.set_key('xai')
        self.e.provider.script = [openai_text('Hi from grok')]
        p, out, err, ev = self.run_req('xai')
        self.assertEqual(ev[0]['model'], 'xAI · grok-4.7')
        self.assertEqual(self.e.provider.requests[0]['json']['model'], 'grok-4.7')
        self.assertEqual(self.e.provider.requests[0]['headers']['authorization'], 'Bearer ' + KEY)
        self.assertEqual(ev[-2]['message']['content'], [{'type': 'text', 'text': 'Hi from grok'}])
        self.assertEqual(ev[-1]['subtype'], 'success')
        self.assertEqual(out.count('Hi from grok'), 1, out)

    def test_gemini_tool_loop(self):
        self.e.set_key('gemini')
        self.e.provider.script = [gemini_call('echo', {'a': 3}), gemini_text('Finished.')]
        p, out, err, ev = self.run_req('gemini', model='gemini-x')
        self.assertEqual([x['type'] for x in ev],
                         ['system', 'assistant', 'user', 'assistant', 'result'], out)
        r1, r2 = self.e.provider.requests
        self.assertEqual(r1['path'], '/v1beta/models/gemini-x:generateContent')
        self.assertEqual(r1['headers']['x-goog-api-key'], KEY)
        self.assertNotIn('key=', r1['path'])
        decl = r1['json']['tools'][0]['functionDeclarations'][0]
        self.assertEqual(decl['name'], 'echo')
        self.assertEqual(decl['parameters']['type'], 'OBJECT')
        self.assertEqual(decl['parameters']['properties']['a'], {'type': 'INTEGER'})
        self.assertEqual(decl['parameters']['properties']['mode'],
                         {'type': 'STRING', 'nullable': True, 'enum': ['x', 'y']})
        self.assertNotIn('additionalProperties', json.dumps(decl))
        self.assertIn('bridge instructions', r1['json']['systemInstruction']['parts'][0]['text'])
        model_turn, reply = r2['json']['contents'][-2:]
        self.assertEqual(model_turn['parts'][0]['thoughtSignature'], 'sig-abc')
        fr = reply['parts'][0]['functionResponse']
        self.assertEqual(fr['name'], 'echo')
        self.assertEqual(json.loads(fr['response']['content']), {'a': 3})
        self.assertEqual(ev[-1]['usage'], {'input_tokens': 24, 'output_tokens': 5})
        self.assert_no_secrets(out, err)

    def test_compatible_without_key_and_without_vision(self):
        self.e.provider.script = [openai_tool_call('c1', 'render_view', '{"image_id": 1}'),
                                  openai_text('Looks fine.')]
        p, out, err, ev = self.run_req('openai-compatible', model='local-model',
                                       snapshot=True, image_id=1)
        self.assertEqual(ev[0]['model'], 'OpenAI-compatible server · local-model')
        r1, r2 = self.e.provider.requests
        self.assertNotIn('authorization', r1['headers'])
        # No vision: no snapshot, and no image content sent anywhere.
        self.assertEqual(self.e.backend.calls, [('render_view', {'image_id': 1})])
        self.assertNotIn('image_url', r1['raw'].decode() + r2['raw'].decode())
        self.assertIn('not shown', r2['json']['messages'][-1]['content'])

    def test_compatible_needs_model(self):
        p, out, err, ev = self.run_req('openai-compatible')
        self.assertEqual(ev[0]['type'], 'error')
        self.assertIn('No model name', ev[0]['message'])

    def test_snapshot_attached_for_vision_provider(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [anthropic_text('I see a 4x4 image.')]
        p, out, err, ev = self.run_req('anthropic', snapshot=True, image_id=7, layer_id=3)
        self.assertEqual(self.e.backend.calls,
                         [('render_view', {'image_id': 7, 'max_size': 768, 'layer_id': 3})])
        self.assertEqual(ev[1]['message']['content'][0]['name'], 'render_view')
        self.assertEqual(ev[2]['message']['content'][0]['content'][-1], {'type': 'image'})
        first = self.e.provider.requests[0]['json']['messages'][0]['content']
        self.assertEqual(first[0], {'type': 'image', 'source': {
            'type': 'base64', 'media_type': 'image/png', 'data': PNG}})
        self.assertIn('snapshot of the current view of image 7', first[1]['text'])
        self.assertNotIn(PNG, out)
        # History keeps no image data.
        sid = ev[0]['session_id']
        path = os.path.join(self.e.gimpdir, 'agent-assistant', 'sessions', sid + '.json')
        with open(path) as f:
            self.assertNotIn(PNG, f.read())
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)

    def test_openai_tool_images_follow_as_user_message(self):
        self.e.set_key('openai')
        self.e.provider.script = [openai_tool_call('c1', 'render_view', '{"image_id": 2}'),
                                  openai_text('ok')]
        self.run_req('openai')
        msgs = self.e.provider.requests[1]['json']['messages']
        self.assertEqual(msgs[-2]['role'], 'tool')
        self.assertEqual(msgs[-1]['role'], 'user')
        self.assertEqual(msgs[-1]['content'][1]['image_url']['url'],
                         'data:image/png;base64,' + PNG)

    def test_gemini_tool_images_inline(self):
        self.e.set_key('gemini')
        self.e.provider.script = [gemini_call('render_view', {'image_id': 2}), gemini_text('ok')]
        self.run_req('gemini')
        parts = self.e.provider.requests[1]['json']['contents'][-1]['parts']
        self.assertIn('functionResponse', parts[0])
        self.assertEqual(parts[1], {'inlineData': {'mimeType': 'image/png', 'data': PNG}})

    def test_session_resume(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [anthropic_text('First answer')]
        _, _, _, ev = self.run_req('anthropic', prompt='first question')
        sid = ev[0]['session_id']
        self.assertRegex(sid, '^[0-9a-f]{32}$')
        self.e.provider.script = [anthropic_text('Second answer')]
        _, _, _, ev2 = self.run_req('anthropic', prompt='second question', session_id=sid)
        self.assertEqual(ev2[0]['session_id'], sid)
        msgs = self.e.provider.requests[-1]['json']['messages']
        self.assertEqual([m['role'] for m in msgs], ['user', 'assistant', 'user'])
        self.assertEqual(msgs[0]['content'][-1]['text'], 'first question')
        # A session of another provider is not reused; a bad id gets a new one.
        self.e.set_key('openai')
        self.e.provider.script = [openai_text('x'), openai_text('y')]
        self.run_req('openai', session_id=sid)
        self.assertEqual(len(self.e.provider.requests[-1]['json']['messages']), 2)
        _, _, _, ev3 = self.run_req('openai', session_id='../../etc/passwd')
        self.assertRegex(ev3[0]['session_id'], '^[0-9a-f]{32}$')

    def test_max_turns(self):
        self.e.set_key('anthropic')
        self.e.provider.default = anthropic_tool_use('t', 'echo', {'a': 1})
        p, out, err, ev = self.run_req('anthropic', max_turns=3)
        self.assertEqual(len(self.e.provider.requests), 3)
        final = ev[-1]
        self.assertEqual((final['type'], final['subtype'], final['is_error'], final['num_turns']),
                         ('result', 'error_max_turns', True, 3))
        # The cap holds even when the request asks for more.
        self.e.provider.requests.clear()
        self.run_req('anthropic', max_turns=10 ** 6)
        self.assertEqual(len(self.e.provider.requests), 50)

    def test_secrets_echoed_by_model_are_redacted(self):
        self.e.set_key('anthropic')
        token = self.e.bridge.token
        self.e.provider.script = [anthropic_tool_use('t', 'echo', {'a': 1, 's': token}),
                                  anthropic_text('your key is %s and token %s' % (KEY, token))]
        p, out, err, ev = self.run_req('anthropic')
        self.assertIn('[redacted]', out)
        self.assert_no_secrets(out, err)


def anthropic_many_calls(n, stop='tool_use'):
    content = [{'type': 'tool_use', 'id': 'tu_%d' % i, 'name': 'echo', 'input': {'a': i}}
               for i in range(n)]
    return (200, {'id': 'm', 'type': 'message', 'role': 'assistant', 'content': content,
                  'stop_reason': stop, 'usage': {'input_tokens': 1, 'output_tokens': 1}})


def openai_many_calls(n, finish='tool_calls'):
    calls = [{'id': 'call_%d' % i, 'type': 'function',
              'function': {'name': 'echo', 'arguments': json.dumps({'a': i})}} for i in range(n)]
    return (200, {'id': 'c', 'choices': [{'index': 0, 'finish_reason': finish,
                                          'message': {'role': 'assistant', 'content': None,
                                                      'tool_calls': calls}}]})


def gemini_many_calls(n, finish=None):
    cand = {'content': {'role': 'model', 'parts': [
        {'functionCall': {'name': 'echo', 'args': {'a': i}}} for i in range(n)]}}
    if finish:
        cand['finishReason'] = finish
    return (200, {'candidates': [cand]})


def with_stop(item, provider, value):
    status, body = item[0], json.loads(json.dumps(item[1]))
    if provider == 'anthropic':
        body['stop_reason'] = value
    elif provider == 'gemini':
        body['candidates'][0]['finishReason'] = value
    else:
        body['choices'][0]['finish_reason'] = value
    return (status, body)


class ReviewFixTests(Base):
    """One test (or more) per item of the PR #10 review."""

    def run_req(self, provider='anthropic', extra_env=None, **kw):
        req = {'mode': 'run', 'provider': provider, 'base_url': self.e.provider.url,
               'prompt': 'make it pop'}
        req.update(kw)
        return self.e.run(req, extra_env=extra_env)

    def notices(self, ev):
        return [x['message'] for x in ev if x['type'] == 'system' and x.get('subtype') == 'notice']

    # 1. model not available ---------------------------------------------------

    def test_model_not_found_messages(self):
        cases = (
            ('anthropic', None, (404, {'type': 'error', 'error': {
                'type': 'not_found_error', 'message': 'model: claude-old'}}), 'claude-old',
             'Anthropic'),
            ('openai', None, (404, {'error': {'code': 'model_not_found', 'type':
                                              'invalid_request_error', 'message':
                                              'The model `gpt-old` does not exist'}}),
             'gpt-old', 'OpenAI'),
            ('xai', None, (400, {'code': 'Some', 'error':
                                 'Model not found: grok-old'}), 'grok-old', 'xAI'),
            ('gemini', None, (404, {'error': {'code': 404, 'status': 'NOT_FOUND', 'message':
                                              'models/gemini-old is not found for API version '
                                              'v1beta'}}), 'gemini-old', 'Google Gemini'),
            ('openai-compatible', None, (404, b''), 'local-x', 'OpenAI-compatible server'),
        )
        for provider, _x, item, model, label in cases:
            if provider != 'openai-compatible':
                self.e.set_key(provider)
            self.e.provider.requests.clear()
            self.e.provider.script = [item]
            ev = self.run_req(provider, model=model)[3]
            msg = ev[-1]['message']
            self.assertEqual(ev[-1]['type'], 'error', ev)
            self.assertIn("Model '%s' isn't available from %s; choose another in Provider…"
                          % (model, label), msg)
            self.assertEqual(len(self.e.provider.requests), 1, provider)
        self.assertIn('check the base URL', msg)

    def test_other_400_is_not_a_model_error(self):
        self.e.set_key('openai')
        self.e.provider.script = [(400, {'error': {'message': 'messages: field required'}})]
        msg = self.run_req('openai')[3][-1]['message']
        self.assertNotIn("isn't available", msg)
        self.assertIn('HTTP 400', msg)

    # 2. JSON-escaped secrets --------------------------------------------------

    def test_key_echoed_inside_json_is_redacted(self):
        # The key and the token come back inside a tool argument, so they
        # reach stdout inside a JSON string.
        self.e.set_key('anthropic')
        token = self.e.bridge.token
        self.e.provider.script = [anthropic_tool_use('t', 'echo', {'a': 1, 'k': KEY,
                                                                   'nested': {'t': token}}),
                                  anthropic_text('end')]
        p, out, err, ev = self.run_req()
        self.assertIn('[redacted]', out)
        self.assert_no_secrets(out, err)
        self.assertNotIn(KEY, json.dumps(self.e.backend.calls))

    # 3. size caps --------------------------------------------------------------

    def test_oversized_answer_is_refused(self):
        self.e.set_key('anthropic')
        big = b'{"content": [{"type": "text", "text": "' + b'a' * (33 * 1024 * 1024) + b'"}]}'
        self.e.provider.script = [(200, big)]
        p, out, err, ev = self.run_req()
        self.assertEqual(ev[-1]['type'], 'error', out[:300])
        self.assertIn('larger than 32 MB', ev[-1]['message'])
        self.assertEqual(len(self.e.provider.requests), 1)
        self.assertLess(len(out), 64 * 1024)

    def test_huge_text_and_arguments_are_clipped(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [anthropic_tool_use('t', 'echo', {'a': 1, 'pad': 'p' * 300000},
                                                     'w' * 400000),
                                  anthropic_text('z' * 2000000)]
        p, out, err, ev = self.run_req()
        self.assertEqual(ev[-1]['subtype'], 'success', out[-500:])
        for line in out.splitlines():
            self.assertLess(len(line.encode()), 1024 * 1024)
        self.assertIn('[truncated: 297600 more characters not shown]',
                      ev[1]['message']['content'][0]['text'])
        self.assertIn('_not_shown', ev[2]['message']['content'][0]['input'])
        last = ev[-2]['message']['content'][0]['text']
        self.assertTrue(last.endswith('[truncated: %d more characters not shown]'
                                      % (2000000 - 100 * 1024)), last[-80:])
        # The tool itself still got its full arguments.
        self.assertEqual(len(self.e.backend.calls[0][1]['pad']), 300000)
        self.assertEqual(ev[-1]['result'], '')

    # 4. at most 32 tool calls per turn ------------------------------------------

    def check_cap(self, ev, provider):
        self.assertEqual(len(self.e.backend.calls), 32, provider)
        self.assertEqual([a['a'] for _n, a in self.e.backend.calls], list(range(32)))
        shown = [b for x in ev if x['type'] == 'assistant' for b in x['message']['content']
                 if b['type'] == 'tool_use']
        self.assertEqual(len(shown), 32)
        self.assertIn('asked for 40 tool calls in one turn; only the first 32 ran.',
                      ' '.join(self.notices(ev)))
        self.assertEqual(ev[-1]['subtype'], 'success')

    def test_tool_call_cap_anthropic(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [anthropic_many_calls(40), anthropic_text('ok')]
        ev = self.run_req()[3]
        self.check_cap(ev, 'anthropic')
        blocks = self.e.provider.requests[1]['json']['messages'][-1]['content']
        self.assertEqual([b['tool_use_id'] for b in blocks], ['tu_%d' % i for i in range(40)])
        self.assertEqual([b['is_error'] for b in blocks], [False] * 32 + [True] * 8)
        self.assertIn('at most 32 tool calls', blocks[-1]['content'][0]['text'])

    def test_tool_call_cap_openai(self):
        self.e.set_key('openai')
        self.e.provider.script = [openai_many_calls(40), openai_text('ok')]
        ev = self.run_req('openai')[3]
        self.check_cap(ev, 'openai')
        tool_msgs = [m for m in self.e.provider.requests[1]['json']['messages']
                     if m['role'] == 'tool']
        self.assertEqual([m['tool_call_id'] for m in tool_msgs],
                         ['call_%d' % i for i in range(40)])
        self.assertIn('at most 32 tool calls', tool_msgs[-1]['content'])
        self.assertNotIn('at most 32', tool_msgs[31]['content'])

    def test_tool_call_cap_gemini(self):
        self.e.set_key('gemini')
        self.e.provider.script = [gemini_many_calls(40), gemini_text('ok')]
        ev = self.run_req('gemini')[3]
        self.check_cap(ev, 'gemini')
        parts = self.e.provider.requests[1]['json']['contents'][-1]['parts']
        frs = [p['functionResponse'] for p in parts if 'functionResponse' in p]
        self.assertEqual(len(frs), 40)
        self.assertIn('at most 32 tool calls', json.dumps(frs[-1]))
        self.assertNotIn('at most 32', json.dumps(frs[31]))

    # 6. stop reasons ---------------------------------------------------------------

    def test_stop_reason_notices(self):
        cases = (('anthropic', anthropic_text('Half an ans'), 'max_tokens',
                  'The answer from Anthropic was cut off at the output limit '
                  '(stop_reason: max_tokens).'),
                 ('anthropic', anthropic_text('No.'), 'refusal',
                  'Anthropic stopped the answer early (stop_reason: refusal).'),
                 ('openai', openai_text('Half'), 'length',
                  'The answer from OpenAI was cut off at the output limit '
                  '(finish_reason: length).'),
                 ('openai', openai_text(''), 'content_filter',
                  'OpenAI stopped the answer early (finish_reason: content_filter).'),
                 ('gemini', gemini_text('Half'), 'MAX_TOKENS',
                  'The answer from Google Gemini was cut off at the output limit '
                  '(finishReason: MAX_TOKENS).'),
                 ('gemini', gemini_text(''), 'SAFETY',
                  'Google Gemini stopped the answer early (finishReason: SAFETY).'))
        for provider in ('anthropic', 'openai', 'gemini'):
            self.e.set_key(provider)
        for provider, item, value, want in cases:
            self.e.provider.script = [with_stop(item, provider, value)]
            ev = self.run_req(provider)[3]
            self.assertEqual(self.notices(ev), [want], (provider, value))
            self.assertEqual(ev[-1]['subtype'], 'success')
        # Normal stops make no notice.
        for provider, item in (('anthropic', anthropic_text('x')), ('openai', openai_text('x')),
                               ('gemini', with_stop(gemini_text('x'), 'gemini', 'STOP'))):
            self.e.provider.script = [item]
            self.assertEqual(self.notices(self.run_req(provider)[3]), [], provider)

    def test_openai_refusal_notice(self):
        self.e.set_key('openai')
        self.e.provider.script = [(200, {'choices': [{'finish_reason': 'stop', 'message': {
            'role': 'assistant', 'content': None, 'refusal': 'I cannot help with that.'}}]})]
        ev = self.run_req('openai')[3]
        self.assertEqual(self.notices(ev), ['OpenAI declined: I cannot help with that.'])

    def test_truncated_tool_calls_do_not_run(self):
        for provider, item in (('anthropic', anthropic_many_calls(2, 'max_tokens')),
                               ('openai', openai_many_calls(2, 'length')),
                               ('gemini', gemini_many_calls(2, 'MAX_TOKENS'))):
            self.e.set_key(provider)
            self.e.provider.requests.clear()
            self.e.provider.script = [item, (500, {'error': {'message': 'not reached'}})]
            p, out, err, ev = self.run_req(provider)
            self.assertEqual(self.e.backend.calls, [], provider)
            self.assertEqual(len(self.e.provider.requests), 1, provider)
            final = ev[-1]
            self.assertEqual((final['type'], final['subtype'], final['is_error']),
                             ('result', 'error_truncated', True), out)
            self.assertIn('cut off', final['result'])
            # The saved history answers every call, so the next message
            # in the session is valid for the provider.
            sid = final['session_id']
            path = os.path.join(self.e.gimpdir, 'agent-assistant', 'sessions', sid + '.json')
            with open(path) as f:
                saved = f.read()
            self.assertEqual(saved.count('Not run: the answer was cut off'), 2, provider)

    # 7. stale server.json -----------------------------------------------------------

    def test_stale_server_json_gets_no_token(self):
        if os.name != 'posix':
            self.skipTest('pid check is POSIX only')
        self.e.set_key('anthropic')
        dead = subprocess.Popen([sys.executable, '-c', 'pass'])
        dead.wait()
        path = os.path.join(self.e.gimpdir, 'gaimp-mcp', 'server.json')
        with open(path) as f:
            info = json.load(f)
        info['pid'] = dead.pid
        with open(path, 'w') as f:
            json.dump(info, f)
        p, out, err, ev = self.run_req()
        self.assertEqual(ev[-1]['type'], 'error')
        self.assertIn('left over from a GAIMP that has quit', ev[-1]['message'])
        self.assertEqual(self.e.provider.requests, [])
        self.assertEqual(self.e.backend.calls, [])

    # 8. small items -------------------------------------------------------------

    def test_bad_timeout_env_uses_default(self):
        self.e.set_key('anthropic')
        for value in ('abc', '-5', 'nan', '0'):
            self.e.provider.script = [anthropic_text('ok')]
            p, out, err, ev = self.run_req(extra_env={'GAIMP_ASSISTANT_TIMEOUT': value})
            self.assertEqual(ev[-1]['subtype'], 'success', (value, out, err))
            self.assertIn('ignoring GAIMP_ASSISTANT_TIMEOUT', err)
            self.assertIn('using 300', err)
            self.assertNotIn('Traceback', err)

    def test_gemini_empty_answer_is_not_sent_back_empty(self):
        self.e.set_key('gemini')
        self.e.provider.script = [(200, {'candidates': [{'content': {
            'role': 'model', 'parts': [{'text': ''}]}, 'finishReason': 'STOP'}]})]
        ev = self.run_req('gemini')[3]
        sid = ev[0]['session_id']
        self.e.provider.script = [gemini_text('second')]
        self.run_req('gemini', session_id=sid, prompt='again')
        contents = self.e.provider.requests[-1]['json']['contents']
        self.assertEqual(contents[1], {'role': 'model', 'parts': [{'text': '(no answer)'}]})
        self.assertNotIn({'text': ''}, [p for c in contents for p in c['parts']])

class ReviewTwoTests(Base):
    """One test (or more) per item of the second PR #10 review."""

    run_req = ReviewFixTests.run_req
    notices = ReviewFixTests.notices

    # 1. every emitted line stays under the dock's 1 MiB limit ------------------

    def assert_lines_fit(self, out):
        lines = out.splitlines()
        self.assertTrue(lines)
        for line in lines:
            self.assertLess(len(line.encode('utf-8')), 1024 * 1024, line[:200])
            json.loads(line)

    def test_every_line_fits_big_results(self):
        self.e.set_key('anthropic')

        def big(name, args, settings, record=None):
            # 100 KiB characters (all the model gets of one result), about
            # 250 KB once escaped; 32 of them used to share one line.
            return [{'type': 'text', 'text': '\u00e9"\\\U0001F600' * 25000}], None
        self.e.backend.call_tool = big
        self.e.provider.script = [anthropic_many_calls(32), anthropic_text('\U0001F600' * 300000)]
        p, out, err, ev = self.run_req()
        self.assertEqual(ev[-1]['subtype'], 'success', out[-500:])
        self.assert_lines_fit(out)
        self.assertNotIn('left out an event too large', out)
        # One user event per tool result, and all 32 are shown.
        results = [b for x in ev if x['type'] == 'user' for b in x['message']['content']]
        self.assertEqual(len(results), 32)
        # The model still got every result in full.
        sent = self.e.provider.requests[1]['json']['messages'][-1]['content']
        self.assertEqual(len(sent), 32)
        for b in sent:
            self.assertEqual(b['content'][0]['text'], '\u00e9"\\\U0001F600' * 25000)

    def test_every_line_fits_big_assistant_turn(self):
        self.e.set_key('openai')
        text = '\U0001F600"' * 120000
        tcs = [{'id': 'call_%d' % i, 'type': 'function', 'function': {
            'name': 'echo', 'arguments': json.dumps({'a': i, 'pad': '\u00e9\\' * 9000})}}
            for i in range(32)]
        self.e.provider.script = [
            (200, {'choices': [{'finish_reason': 'tool_calls', 'message': {
                'role': 'assistant', 'content': text, 'tool_calls': tcs}}]}),
            openai_text('ok')]
        p, out, err, ev = self.run_req('openai')
        self.assertEqual(ev[-1]['subtype'], 'success', out[-500:])
        self.assert_lines_fit(out)
        self.assertEqual(len(self.e.backend.calls), 32)
        self.assertEqual(len(self.e.backend.calls[5][1]['pad']), 18000)

    def test_emit_backstop(self):
        mod = load_helper()
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            mod.emit({'type': 'assistant', 'message': {'content': [
                {'type': 'text', 'text': 'x' * (2 * 1024 * 1024)}]}})
        line = buf.getvalue()
        self.assertLess(len(line.encode()), 1024)
        self.assertIn('left out an event too large', line)

    def test_clip_counts_escaped_bytes(self):
        mod = load_helper()
        for ch in ('\U0001F600', '"', '\\', '\x01', '\u00e9'):
            shown = mod.clip(ch * 300000)
            self.assertLessEqual(len(json.dumps(shown, ensure_ascii=False).encode()),
                                 mod.EMIT_BLOCK_BUDGET + 200, repr(ch))
            self.assertIn('[truncated:', shown)

    # 2. redact before truncating ------------------------------------------------

    def test_key_near_error_cut_does_not_leak(self):
        self.e.set_key('openai')
        msg = 'x' * (300 - len(KEY) + 3) + KEY
        self.e.provider.script = [(401, {'error': {'message': msg}})]
        p, out, err, ev = self.run_req('openai')
        self.assertEqual(ev[-1]['type'], 'error', out)
        self.assertIn('rejected the API key', ev[-1]['message'])
        for k in range(8, len(KEY) + 1):
            self.assertNotIn(KEY[:k], out + err, k)
        self.assert_no_secrets(out, err)

    def test_token_straddling_clip_does_not_leak(self):
        self.e.set_key('anthropic')
        tok = self.e.bridge.token

        def tokecho(name, args, settings, record=None):
            return [{'type': 'text', 'text': 'z' * (100 * 1024 - len(tok) + 4) + tok}], None
        self.e.backend.call_tool = tokecho
        self.e.provider.script = [anthropic_tool_use('tu_1', 'echo', {'a': 1}),
                                  anthropic_text('ok')]
        p, out, err, ev = self.run_req()
        self.assertEqual(ev[-1]['subtype'], 'success', out[-500:])
        for k in range(8, len(tok) + 1):
            self.assertNotIn(tok[:k], out + err, k)
        self.assert_no_secrets(out, err)

    def test_cut_and_scrub_tail(self):
        mod = load_helper()
        secret = 'abcdefghijklmnopqrstuvwxyz0123'
        mod.add_secret(secret)
        # Whole secret across the limit: redacted first, then cut.
        self.assertNotIn('abcdefgh', mod.cut('x' * 10 + secret, 20))
        # Only a prefix of the secret in the input at the cut boundary.
        self.assertEqual(mod.cut('x' * 10 + secret[:15], 20), 'x' * 10 + '[redacted]')
        self.assertEqual(mod.scrub_tail('hello ' + secret[:8]), 'hello [redacted]')
        # Short shared prefixes (under 8 characters) are left alone.
        self.assertEqual(mod.scrub_tail('hello abcdefg'), 'hello abcdefg')
        self.assertEqual(mod.cut('short', 300), 'short')
        shown = mod.clip('q' * (100 * 1024 - 10) + secret[:20], 100 * 1024)
        self.assertNotIn('abcdefgh', shown)
        self.assertIn('[redacted]', shown)

    # 3. huge pid -------------------------------------------------------------------

    def test_huge_pid_gets_no_token(self):
        if os.name != 'posix':
            self.skipTest('pid check is POSIX only')
        self.e.set_key('anthropic')
        path = os.path.join(self.e.gimpdir, 'gaimp-mcp', 'server.json')
        with open(path) as f:
            info = json.load(f)
        for bad in (2 ** 40, 2 ** 31, 1.5, 'garbage', 0, None):
            info['pid'] = bad
            with open(path, 'w') as f:
                json.dump(info, f)
            p, out, err, ev = self.run_req()
            self.assertNotIn('Traceback', err)
            self.assertEqual(ev[-1]['type'], 'error', (bad, out))
            self.assertIn('left over from a GAIMP that has quit', ev[-1]['message'])
            self.assertEqual(self.e.provider.requests, [])
            self.assertEqual(self.e.backend.calls, [])

    # 4. error mapping -------------------------------------------------------------

    def final_message(self, ev):
        return ev[-1].get('message') or ev[-1].get('result') or ''

    def test_404_keeps_base_url_hint(self):
        for body in ({'error': 'Unexpected endpoint or method. (POST /chat/completions)'},
                     b'404 page not found', {'detail': 'Not Found'}):
            self.e.provider.script = [(404, body)]
            ev = self.run_req('openai-compatible', model='m-1')[3]
            msg = self.final_message(ev)
            self.assertIn('m-1', msg, body)
            self.assertIn('check the base URL', msg, body)

    def test_404_naming_model_drops_hint(self):
        self.e.set_key('openai')
        self.e.provider.script = [(404, {'error': {
            'message': 'The model `m-1` does not exist', 'code': 'model_not_found'}})]
        msg = self.final_message(self.run_req('openai', model='m-1')[3])
        self.assertIn('m-1', msg)
        self.assertNotIn('check the base URL', msg)

    def test_400_not_about_missing_model(self):
        self.e.set_key('openai')
        for text in ('The model produced invalid content. Consider modifying your prompt.',
                     'max_tokens is too large for this model',
                     'Invalid value for temperature: the model supports 0 to 2'):
            self.e.provider.script = [(400, {'error': {'message': text}})]
            msg = self.final_message(self.run_req('openai', model='m-1')[3])
            self.assertNotIn("isn't available", msg, text)
            self.assertIn('HTTP 400', msg, text)

    def test_model_named_unit(self):
        mod = load_helper()
        m = mod.model_missing
        yes = (b'{"error": {"message": "The model grok-nope does not exist"}}',
               b'{"error": {"message": "model \\"x\\" not found"}}',
               b'{"error": {"message": "Unknown model: x"}}',
               b'{"error": {"code": "model_not_found", "message": "nope"}}')
        no = (b'{"error": {"message": "The model produced invalid content."}}',
              b'{"error": {"message": "max_tokens too large for model"}}',
              b'{"error": {"message": "This model is overloaded, not found a slot"}}',
              b'not json at all')
        for raw in yes:
            self.assertTrue(m(400, raw), raw)
        for raw in no[:2] + no[3:]:
            self.assertFalse(m(400, raw), raw)
        self.assertTrue(m(404, b''))
        self.assertFalse(mod.model_named(b'{"error": "Unexpected endpoint or method."}'))
        self.assertTrue(mod.model_named(b'{"error": {"code": "model_not_found"}}'))

    # 5. truncated OpenAI tool calls go back with "{}" -----------------------------

    def test_openai_truncated_history_has_empty_arguments(self):
        self.e.set_key('openai')
        item = (200, {'choices': [{'finish_reason': 'length', 'message': {
            'role': 'assistant', 'content': None, 'tool_calls': [
                {'id': 'call_t', 'type': 'function',
                 'function': {'name': 'echo', 'arguments': '{"a": 1, "pad": "unfinis'}}]}}]})
        self.e.provider.script = [item]
        ev = self.run_req('openai')[3]
        self.assertEqual(self.e.backend.calls, [])
        sid = ev[-1]['session_id']
        self.e.provider.script = [openai_text('ok')]
        self.run_req('openai', session_id=sid, prompt='again')
        msgs = self.e.provider.requests[-1]['json']['messages']
        calls = [tc for x in msgs for tc in x.get('tool_calls') or []]
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0]['function']['arguments'], '{}')
        self.assertNotIn('unfinis', self.e.provider.requests[-1]['raw'].decode())

    def test_openai_complete_arguments_kept_in_history(self):
        self.e.set_key('openai')
        self.e.provider.script = [openai_tool_call('call_1', 'echo', '{"a": 1}'), openai_text('ok')]
        self.run_req('openai')
        msgs = self.e.provider.requests[-1]['json']['messages']
        calls = [tc for x in msgs for tc in x.get('tool_calls') or []]
        self.assertEqual(calls[0]['function']['arguments'], '{"a": 1}')



class ErrorTests(Base):
    def run_req(self, provider='anthropic', **kw):
        req = {'mode': 'run', 'provider': provider, 'base_url': self.e.provider.url,
               'prompt': 'hello'}
        req.update(kw)
        return self.e.run(req)

    def only_error(self, ev):
        errors = [x for x in ev if x['type'] == 'error']
        self.assertEqual(len(errors), 1, ev)
        self.assertFalse([x for x in ev if x['type'] == 'result'])
        return errors[0]['message']

    def test_401(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [(401, {'type': 'error', 'error': {
            'type': 'authentication_error', 'message': 'invalid x-api-key'}})]
        p, out, err, ev = self.run_req()
        self.assertEqual(p.returncode, 0)
        msg = self.only_error(ev)
        self.assertIn('Anthropic rejected the API key (HTTP 401) (invalid x-api-key)', msg)
        self.assertEqual(len(self.e.provider.requests), 1)
        self.assert_no_secrets(out, err)

    def test_403_openai(self):
        self.e.set_key('openai')
        self.e.provider.script = [(403, {'error': {'message': 'forbidden'}})]
        msg = self.only_error(self.run_req('openai')[3])
        self.assertIn('OpenAI rejected the API key (HTTP 403)', msg)

    def test_429_retries_then_gives_up(self):
        self.e.set_key('openai')
        self.e.provider.default = (429, {'error': {'message': 'slow down'}}, {'Retry-After': '0'})
        msg = self.only_error(self.run_req('openai')[3])
        self.assertIn('rate limiting', msg)
        self.assertEqual(len(self.e.provider.requests), 3)

    def test_429_then_success(self):
        self.e.set_key('gemini')
        self.e.provider.script = [(429, {'error': {'message': 'quota'}}, {'Retry-After': '0'}),
                                  gemini_text('ok')]
        ev = self.run_req('gemini')[3]
        self.assertEqual(ev[-1]['subtype'], 'success')

    def test_5xx(self):
        self.e.set_key('anthropic')
        self.e.provider.default = (503, b'<html>upstream down</html>', {'Retry-After': '0'})
        msg = self.only_error(self.run_req()[3])
        self.assertIn('server error (HTTP 503)', msg)
        self.assertEqual(len(self.e.provider.requests), 3)

    def test_malformed_json(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [(200, b'{"content": [ oops')]
        msg = self.only_error(self.run_req()[3])
        self.assertIn('not valid JSON', msg)

    def test_wrong_shape(self):
        self.e.set_key('openai')
        self.e.provider.script = [(200, {'choices': []})]
        self.assertIn('without a message', self.only_error(self.run_req('openai')[3]))
        self.e.set_key('gemini')
        self.e.provider.script = [(200, {'promptFeedback': {'blockReason': 'SAFETY'}})]
        self.assertIn('blocked: SAFETY', self.only_error(self.run_req('gemini')[3]))

    def test_unreachable(self):
        self.e.set_key('anthropic')
        s = socket.socket()
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
        s.close()
        msg = self.only_error(self.run_req(base_url='http://127.0.0.1:%d' % port)[3])
        self.assertIn('Cannot reach Anthropic', msg)

    def test_redirect_not_followed(self):
        self.e.set_key('anthropic')
        other = FakeProvider()
        try:
            self.e.provider.script = [(307, b'', {'Location': other.url + '/v1/messages'})]
            msg = self.only_error(self.run_req()[3])
            self.assertIn('HTTP 307', msg)
            self.assertEqual(other.requests, [])
        finally:
            other.close()

    def test_no_key(self):
        msg = self.only_error(self.run_req()[3])
        self.assertIn('No API key is set for Anthropic', msg)
        self.assertEqual(self.e.provider.requests, [])

    def test_plain_http_key_refused_for_remote_host(self):
        self.e.set_key('openai-compatible')
        msg = self.only_error(self.run_req('openai-compatible', model='m',
                                           base_url='http://gpu-box.invalid:8080/v1')[3])
        self.assertIn('plain http://', msg)
        msg = self.only_error(self.run_req('openai-compatible', model='m',
                                           base_url='https://u:p@example.invalid/v1')[3])
        self.assertIn('credentials', msg)
        msg = self.only_error(self.run_req('openai-compatible', model='m',
                                           base_url='file:///etc/passwd')[3])
        self.assertIn('http://', msg)

    def test_bridge_not_running(self):
        self.e.set_key('anthropic')
        self.e.bridge.stop()
        self.assertFalse(os.path.exists(os.path.join(self.e.gimpdir, 'gaimp-mcp',
                                                     'server.json')))
        self.e.bridge = None
        ev = self.run_req()[3]
        self.assertIn('bridge is not running', ev[-1]['message'])
        self.assertEqual(self.e.provider.requests, [])

    def test_bad_requests(self):
        for body, needle in ((b'not json\n', 'not valid JSON'), (b'[1]\n', 'not a JSON object')):
            p = subprocess.run([sys.executable, '-I', helper_path()], input=body,
                               capture_output=True, env=self.e.env(), timeout=30)
            ev = json.loads(p.stdout)
            self.assertEqual(ev['type'], 'error')
            self.assertIn(needle, ev['message'])
        for req, needle in (({'mode': 'nope'}, 'Unknown mode'),
                            ({'mode': 'run', 'provider': 'evil'}, 'Unknown provider'),
                            ({'mode': 'run', 'provider': 'anthropic', 'prompt': ''}, 'empty'),
                            ({'mode': 'run', 'provider': 'anthropic',
                              'prompt': 'x' * (64 * 1024 + 1)}, 'too long')):
            ev = self.e.run(req)[3]
            self.assertIn(needle, ev[0]['message'])

    def test_stop_kills_helper_mid_request(self):
        self.e.set_key('anthropic')
        self.e.provider.default = (200, {'content': []}, {}, 30)
        req = {'mode': 'run', 'provider': 'anthropic', 'base_url': self.e.provider.url,
               'prompt': 'slow', 'config_dir': self.e.gimpdir}
        proc = subprocess.Popen([sys.executable, '-I', helper_path()], stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                env=self.e.env())
        proc.stdin.write((json.dumps(req) + '\n').encode())
        proc.stdin.close()
        first = json.loads(proc.stdout.readline())
        self.assertEqual(first['type'], 'system')
        deadline = time.monotonic() + 20
        while not self.e.provider.requests and time.monotonic() < deadline:
            time.sleep(0.05)
        t0 = time.monotonic()
        proc.send_signal(signal.SIGTERM)
        proc.wait(10)
        self.assertLess(time.monotonic() - t0, 5)
        proc.stdout.close()
        proc.stderr.close()


class TestModeTests(Base):
    def test_ok_and_model_check(self):
        self.e.set_key('anthropic')
        self.e.provider.script = [(200, {'data': [{'id': 'claude-sonnet-5-6'}]}),
                                  (200, {'data': [{'id': 'other'}]})]
        req = {'mode': 'test', 'provider': 'anthropic', 'base_url': self.e.provider.url}
        ev = self.e.run(req)[3]
        self.assertEqual(ev, [{'type': 'test', 'ok': True, 'message':
                               'Connected to Anthropic. Model claude-sonnet-5-6 is available.'}])
        self.assertEqual(self.e.provider.requests[0]['method'], 'GET')
        self.assertTrue(self.e.provider.requests[0]['path'].startswith('/v1/models'))
        ev = self.e.run(req)[3]
        self.assertIn('not in its model list', ev[0]['message'])

    def test_gemini_and_openai_paths(self):
        self.e.set_key('gemini')
        self.e.set_key('openai')
        self.e.provider.script = [(200, {'models': [{'name': 'models/gemini-3.8-flash'}]}),
                                  (200, {'data': [{'id': 'gpt-6.3-astra'}]})]
        ev = self.e.run({'mode': 'test', 'provider': 'gemini',
                         'base_url': self.e.provider.url})[3]
        self.assertTrue(ev[0]['ok'], ev)
        ev = self.e.run({'mode': 'test', 'provider': 'openai',
                         'base_url': self.e.provider.url})[3]
        self.assertTrue(ev[0]['ok'], ev)
        self.assertEqual([r['path'].split('?')[0] for r in self.e.provider.requests],
                         ['/v1beta/models', '/models'])

    def test_401(self):
        self.e.set_key('xai')
        self.e.provider.script = [(401, {'error': 'Incorrect API key provided'})]
        p, out, err, ev = self.e.run({'mode': 'test', 'provider': 'xai',
                                      'base_url': self.e.provider.url})
        self.assertEqual(ev[0]['type'], 'error')
        self.assertIn('xAI rejected the API key (HTTP 401) (Incorrect API key provided)',
                      ev[0]['message'])
        self.assertNotIn(KEY, out + err)


class SecretToolKeyringTests(Base):
    keyring = 'secret-tool'

    def keys(self, *providers):
        ev = self.e.run({'mode': 'has-key', 'providers': list(providers)})[3]
        return {x['provider']: x['set'] for x in ev}

    def test_set_has_clear(self):
        self.assertEqual(self.keys('anthropic', 'openai'), {'anthropic': False, 'openai': False})
        self.e.set_key('anthropic')
        self.assertEqual(self.keys('anthropic', 'openai'), {'anthropic': True, 'openai': False})
        with open(self.e.store) as f:
            stored = json.load(f)
        self.assertEqual(stored, {'service|gaimp-assistant|provider|anthropic': KEY})
        ev = self.e.run({'mode': 'clear-key', 'provider': 'anthropic'})[3]
        self.assertEqual(ev, [{'type': 'key', 'provider': 'anthropic', 'set': False}])
        self.assertEqual(self.keys('anthropic'), {'anthropic': False})
        # The key went over stdin, never argv.
        with open(self.e.argv_log) as f:
            self.assertNotIn(KEY, f.read())

    def test_has_key_output_never_contains_key(self):
        self.e.set_key('openai')
        p, out, err, ev = self.e.run({'mode': 'has-key', 'providers': ['openai']})
        self.assertNotIn(KEY, out + err)

    def test_bad_keys_rejected(self):
        for bad in ('', '   ', 'has space inside', 'line\nbreak', 'x' * 5000, 'clé',
                    'short', 'sk-with"quote-0123', 'sk-with\\backslash-0123',
                    'sk-tab\tinside-0123'):
            ev = self.e.run({'mode': 'set-key', 'provider': 'openai', 'key': bad})[3]
            self.assertEqual(ev[0]['type'], 'error', bad)
        self.assertFalse(os.path.exists(self.e.store))

    def test_broken_keyring_refuses(self):
        p, out, err, ev = self.e.run({'mode': 'set-key', 'provider': 'openai', 'key': KEY},
                                     extra_env={'FAKE_KEYRING_BROKEN': '1'})
        self.assertEqual(ev[0]['type'], 'error')
        self.assertIn('No system keyring is available', ev[0]['message'])
        self.assertIn('never stores keys in plain text', ev[0]['message'])
        self.assertNotIn(KEY, out + err)
        self.assertFalse(os.path.exists(self.e.store))
        self.assert_nothing_written_with_key()

    def assert_nothing_written_with_key(self):
        for base, _dirs, files in os.walk(self.e.root):
            for name in files:
                with open(os.path.join(base, name), 'rb') as f:
                    self.assertNotIn(KEY.encode(), f.read(), name)

    def test_missing_secret_tool_refuses(self):
        os.unlink(os.path.join(self.e.bindir, 'secret-tool'))
        ev = self.e.run({'mode': 'set-key', 'provider': 'gemini', 'key': KEY})[3]
        self.assertIn('secret-tool', ev[0]['message'])
        self.assertIn('No system keyring', ev[0]['message'])
        self.assert_nothing_written_with_key()

    def test_none_refuses(self):
        ev = self.e.run({'mode': 'has-key', 'providers': ['openai']},
                        extra_env={'GAIMP_ASSISTANT_KEYRING': 'none'})[3]
        self.assertIn('No system keyring', ev[0]['message'])

    def test_unknown_provider(self):
        ev = self.e.run({'mode': 'has-key', 'providers': ['openai', '../x']})[3]
        self.assertEqual(ev[0]['type'], 'error')


class MacKeyringTests(SecretToolKeyringTests):
    """The macOS backend against a fake `security` program."""

    keyring = 'security'

    def test_set_has_clear(self):
        self.assertEqual(self.keys('anthropic'), {'anthropic': False})
        self.e.set_key('anthropic')
        self.assertEqual(self.keys('anthropic', 'xai'), {'anthropic': True, 'xai': False})
        with open(self.e.store) as f:
            self.assertEqual(json.load(f), {'gaimp-assistant|anthropic': KEY})
        self.e.run({'mode': 'clear-key', 'provider': 'anthropic'})
        self.assertEqual(self.keys('anthropic'), {'anthropic': False})
        with open(self.e.argv_log) as f:
            log = f.read()
        self.assertNotIn(KEY, log)
        self.assertIn('["-i"]', log)

    def test_key_with_quotes_is_refused(self):
        # Quotes and backslashes are not allowed in keys, so the
        # `security -i` command line never needs escaping.
        for key in ('ab"c-0123456789', 'ab\\c-0123456789'):
            p, out, err, ev = self.e.run({'mode': 'set-key', 'provider': 'openai', 'key': key})
            self.assertEqual(ev[0]['type'], 'error', key)
            self.assertIn('quotes, backslashes', ev[0]['message'])
            self.assertNotIn(key, out + err)
        self.assertFalse(os.path.exists(self.e.store))
        if os.path.exists(self.e.argv_log):
            with open(self.e.argv_log) as f:
                self.assertEqual(f.read(), '')

    def test_key_with_single_quote_round_trips(self):
        key = "ab'c-0123456789"
        self.e.set_key('openai', key)
        with open(self.e.store) as f:
            self.assertEqual(json.load(f), {'gaimp-assistant|openai': key})

    def test_readback_mismatch_refuses(self):
        p, out, err, ev = self.e.run({'mode': 'set-key', 'provider': 'openai', 'key': KEY},
                                     extra_env={'FAKE_SECURITY_MANGLE': '1'})
        self.assertEqual(ev[0]['type'], 'error', out)
        self.assertIn('did not store the key as given', ev[0]['message'])
        self.assertIn('a different value', ev[0]['message'])
        self.assertNotIn(KEY, out + err)
        # And the read-back went through find-generic-password, not argv.
        with open(self.e.argv_log) as f:
            log = f.read()
        self.assertIn('find-generic-password', log)
        self.assertNotIn(KEY, log)
        # The bad entry is removed again, and the message does not claim
        # there is no keyring.
        self.assertFalse(ev[0]['message'].startswith('No system keyring'), ev[0]['message'])
        self.assertIn('removed it again', ev[0]['message'])
        self.assertIn('delete-generic-password', log)
        with open(self.e.store) as f:
            self.assertEqual([k for k in json.load(f) if 'openai' in k], [])

    def test_broken_keyring_refuses(self):
        os.unlink(os.path.join(self.e.bindir, 'security'))
        ev = self.e.run({'mode': 'set-key', 'provider': 'openai', 'key': KEY})[3]
        self.assertIn('No system keyring', ev[0]['message'])
        self.assert_nothing_written_with_key()

    def test_missing_secret_tool_refuses(self):
        pass  # not this backend


class FakeAdvapi:
    """advapi32 stand-in that speaks the ctypes structures for real."""

    def __init__(self, mod):
        self.mod = mod
        self.store = {}
        self.err = 0
        self.freed = 0
        self._keep = []

    def CredWriteW(self, pcred, flags):
        cred = pcred._obj
        assert cred.Type == 1 and flags == 0
        self.store[cred.TargetName] = __import__('ctypes').string_at(
            cred.CredentialBlob, cred.CredentialBlobSize)
        return 1

    def CredReadW(self, target, ctype, flags, ppcred):
        import ctypes
        if target not in self.store:
            self.err = 1168
            return 0
        data = self.store[target]
        buf = (ctypes.c_ubyte * len(data)).from_buffer_copy(data)
        cred = self.mod._CREDENTIALW()
        cred.CredentialBlobSize = len(data)
        cred.CredentialBlob = ctypes.cast(buf, ctypes.POINTER(ctypes.c_ubyte))
        self._keep.append((buf, cred))
        ppcred._obj.contents = cred
        return 1

    def CredDeleteW(self, target, ctype, flags):
        if self.store.pop(target, None) is None:
            self.err = 1168
            return 0
        return 1

    def CredFree(self, p):
        self.freed += 1


class WindowsKeyringTests(unittest.TestCase):
    def test_roundtrip_with_fake_advapi(self):
        mod = load_helper()
        api = FakeAdvapi(mod)
        ring = mod.WindowsKeyring(advapi=api, last_error=lambda: api.err)
        self.assertIsNone(ring.get('openai'))
        ring.set('openai', KEY)
        self.assertEqual(api.store, {'gaimp-assistant/openai': KEY.encode()})
        self.assertEqual(ring.get('openai'), KEY)
        self.assertEqual(api.freed, 1)
        ring.delete('openai')
        ring.delete('openai')        # not found is fine
        self.assertIsNone(ring.get('openai'))

    def test_read_error_refuses(self):
        mod = load_helper()
        api = FakeAdvapi(mod)
        api.CredReadW = lambda *a: 0
        api.err = 5
        ring = mod.WindowsKeyring(advapi=api, last_error=lambda: api.err)
        with self.assertRaises(mod.KeyringUnavailable):
            ring.get('openai')


class UnitTests(unittest.TestCase):
    def setUp(self):
        self.mod = load_helper()

    def test_gemini_schema(self):
        g = self.mod.gemini_schema
        self.assertEqual(g({'type': 'object', 'properties': {}}), {'type': 'OBJECT'})
        self.assertEqual(g({'anyOf': [{'type': 'null'}, {'type': 'number', 'minimum': 0}]}),
                         {'type': 'NUMBER', 'minimum': 0})
        self.assertEqual(g({'type': 'array', 'items': {'type': 'string', 'format': 'uri'}}),
                         {'type': 'ARRAY', 'items': {'type': 'STRING'}})
        self.assertEqual(g({'type': 'object', 'properties': {'a': {'type': 'integer'}},
                            'required': ['a', 'gone'], '$schema': 'x'}),
                         {'type': 'OBJECT', 'properties': {'a': {'type': 'INTEGER'}},
                          'required': ['a']})

    def test_loopback(self):
        self.assertTrue(self.mod.is_loopback('127.0.0.1'))
        self.assertTrue(self.mod.is_loopback('[::1]'))
        self.assertTrue(self.mod.is_loopback('localhost'))
        self.assertFalse(self.mod.is_loopback('10.0.0.1'))
        self.assertFalse(self.mod.is_loopback('localhost.example.com'))

    def test_redact(self):
        self.mod.add_secret('abcdef-secret')
        self.assertEqual(self.mod.redact('x abcdef-secret y'), 'x [redacted] y')

    def test_redact_json_escaped_forms(self):
        secret = 'tok-é\u2028-0123'
        self.mod.add_secret(secret)
        for text in (json.dumps({'s': secret}), json.dumps({'s': secret}, ensure_ascii=False),
                     secret):
            self.assertNotIn('0123', self.mod.redact(text), text)
            self.assertIn('[redacted]', self.mod.redact(text))

    def test_valid_key_charset(self):
        F = self.mod.Failure
        self.assertEqual(self.mod.valid_key('  sk-abc-0123456789  '), 'sk-abc-0123456789')
        for bad in ('sk"0123456789', 'sk\\0123456789', 'sk 0123456789', 'short', 'sk-é-0123456'):
            with self.assertRaises(F, msg=bad):
                self.mod.valid_key(bad)

    def test_provider_timeout(self):
        t = self.mod.provider_timeout
        self.assertEqual(t(None), 300.0)
        self.assertEqual(t(''), 300.0)
        self.assertEqual(t('12.5'), 12.5)
        self.assertEqual(t('99999'), 3600.0)
        for bad in ('abc', '-1', '0', 'nan', 'inf'):
            self.assertEqual(t(bad), 300.0, bad)

    def test_read_capped(self):
        import io
        self.assertEqual(self.mod.read_capped(io.BytesIO(b'x' * 10), 10, 'X'), b'x' * 10)
        with self.assertRaises(self.mod.ProviderError) as cm:
            self.mod.read_capped(io.BytesIO(b'x' * (2 * 1024 * 1024 + 1)), 2 * 1024 * 1024, 'X')
        self.assertIn('X sent an answer larger than 2 MB', str(cm.exception))

    def test_model_missing(self):
        m = self.mod.model_missing
        self.assertTrue(m(404, b''))
        self.assertTrue(m(400, b'{"error": {"code": "model_not_found"}}'))
        self.assertTrue(m(400, b'{"error": {"message": "model \\"x\\" not found"}}'))
        self.assertFalse(m(400, b'{"error": {"message": "max_tokens too large"}}'))
        self.assertFalse(m(500, b'{"error": {"message": "oops"}}'))

    def test_pid_dead(self):
        d = self.mod.pid_dead
        self.assertFalse(d(os.getpid()))
        # Missing, not a positive int, or too big for the OS: treated as gone
        # (no token sent), never an exception.
        for odd in (None, True, 'x', 0, -1, 1.5, 2 ** 31, 2 ** 40, 2 ** 64, 10 ** 30):
            self.assertEqual(d(odd), os.name == 'posix', odd)
        if os.name == 'posix':
            p = subprocess.Popen([sys.executable, '-c', 'pass'])
            p.wait()
            self.assertTrue(d(p.pid))

    def test_defaults_match_the_dock(self):
        # The dock (app/widgets/gimpagentassistantstream.c) shows these
        # defaults; they must be the ones the helper uses.
        stream = os.path.join(os.path.dirname(os.path.dirname(SRC)),
                              'app', 'widgets', 'gimpagentassistantstream.c')
        with open(stream, encoding='utf-8') as f:
            text = f.read()
        found = re.findall(r'DIRECT \("[^"]+", N_\("[^"]+"\),\s*'
                           r'"([^"]+)", (NULL|"[^"]+"), (TRUE|FALSE), (TRUE|FALSE)\)',
                           text)
        self.assertEqual(sorted(p for p, *_ in found), sorted(self.mod.PROVIDERS))
        self.assertEqual({p: m.strip('"') for p, m, *_ in found if m != 'NULL'},
                         {'anthropic': 'claude-sonnet-5-6', 'openai': 'gpt-6.3-astra',
                          'xai': 'grok-4.7', 'gemini': 'gemini-3.8-flash'})
        for provider, model, key, base in found:
            cls = self.mod.PROVIDERS[provider]
            self.assertEqual(cls.default_model, '' if model == 'NULL' else model.strip('"'),
                             provider)
            self.assertEqual(cls.needs_key, key == 'TRUE', provider)


if __name__ == '__main__':
    unittest.main()
