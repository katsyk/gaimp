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

"""Test harness for the gaimp-mcp bridge.

Starts a headless ``gaimp-console -i`` with a throw-away configuration
directory and talks to the bridge it autostarts.

Two ways to find GAIMP:

* in-build (``meson test``): ``GIMP_SELF_IN_BUILD`` and
  ``GIMP_GLOBAL_BUILD_ROOT`` come from the build's run environment.  The
  bridge sources and the file-png and file-raw-data plug-ins are copied
  into a private ``GIMP_TESTING_PLUGINDIRS`` directory, so only those load.
* installed: ``GAIMP_MCP_TEST_GAIMP=/prefix/bin/gaimp-console-3.3``; the
  installed plug-ins are used and only the configuration is temporary.

Only the Python standard library is used.
"""

import http.client
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
PLUGIN_SRC = os.path.dirname(HERE)
sys.path.insert(0, PLUGIN_SRC)

import gaimp_mcp_png  # noqa: E402

PLUGIN_FILES = ('gaimp-mcp.py', 'gaimp_mcp_server.py', 'gaimp_mcp_tools.py', 'gaimp_mcp_png.py')
START_TIMEOUT = float(os.environ.get('GAIMP_MCP_TEST_START_TIMEOUT', '120'))


class HttpResult:
    def __init__(self, status, headers, body):
        self.status = status
        self.headers = headers
        self.body = body

    def json(self):
        return json.loads(self.body.decode('utf-8')) if self.body else None


def _gaimp_binary():
    explicit = os.environ.get('GAIMP_MCP_TEST_GAIMP')
    if explicit:
        return explicit, False
    in_build = os.environ.get('GIMP_SELF_IN_BUILD')
    if in_build and os.environ.get('GIMP_GLOBAL_BUILD_ROOT'):
        return in_build, True
    return None, False


def available():
    binary, _ = _gaimp_binary()
    return bool(binary) and os.path.exists(binary)


def shim_path():
    """The configured stdio shim (build tree or install)."""
    explicit = os.environ.get('GAIMP_MCP_TEST_SHIM')
    if explicit:
        return explicit
    root = os.environ.get('GIMP_GLOBAL_BUILD_ROOT')
    if root:
        return os.path.join(root, 'plug-ins', 'gaimp-mcp', 'gaimp-mcp')
    binary, _ = _gaimp_binary()
    if binary:
        return os.path.join(os.path.dirname(binary), 'gaimp-mcp')
    return None


class GaimpInstance:
    """One headless GAIMP with the bridge running."""

    def __init__(self, settings=None, env=None, files=()):
        self.binary, self.in_build = _gaimp_binary()
        if not self.binary:
            raise RuntimeError('no GAIMP binary: set GAIMP_MCP_TEST_GAIMP or run via meson test')
        self.tmp = tempfile.mkdtemp(prefix='gaimp-mcp-test-')
        self.gimpdir = os.path.join(self.tmp, 'config')
        os.makedirs(os.path.join(self.gimpdir, 'gaimp-mcp'), mode=0o700)
        if settings is not None:
            with open(os.path.join(self.gimpdir, 'gaimp-mcp', 'settings.json'), 'w') as f:
                json.dump(settings, f)
        self.env = self.make_env(env)
        self.proc = None
        self.info = None
        self.token = None
        self.session = None
        self.protocol = None
        self._next_id = 0
        self.log_path = os.path.join(self.tmp, 'gaimp.log')
        # Opened on GAIMP's command line, i.e. by the human, not the agent.
        self.files = list(files)

    def make_env(self, extra=None):
        env = dict(os.environ)
        env['GIMP3_DIRECTORY'] = self.gimpdir
        env['XDG_CACHE_HOME'] = os.path.join(self.tmp, 'cache')
        env['HOME'] = env.get('HOME') or self.tmp
        env.pop('GAIMP_MCP_DISABLE', None)
        env.pop('GAIMP_MCP_PORT', None)
        env['GAIMP_MCP_PORT'] = '0'       # never collide with a real GAIMP
        if self.in_build:
            plugdir = os.path.join(self.tmp, 'plug-ins')
            dst = os.path.join(plugdir, 'gaimp-mcp')
            os.makedirs(dst)
            for name in PLUGIN_FILES:
                shutil.copy(os.path.join(PLUGIN_SRC, name), os.path.join(dst, name))
            os.chmod(os.path.join(dst, 'gaimp-mcp.py'), 0o755)
            root = env['GIMP_GLOBAL_BUILD_ROOT']
            # file-png for exports; file-raw-data for the write-policy
            # regression tests (its .pal sidecar, raw exports).
            for plug in ('file-png', 'file-raw-data'):
                exe = os.path.join(root, 'plug-ins', 'common', plug)
                if os.path.isfile(exe):
                    os.makedirs(os.path.join(plugdir, plug))
                    shutil.copy(exe, os.path.join(plugdir, plug, plug))
            self._add_script_fu(plugdir, root, env['GIMP_GLOBAL_SOURCE_ROOT'])
            # The script-fu binary links libgimp-scriptfu from the build tree.
            libsf = os.path.join(root, 'plug-ins', 'script-fu', 'libscriptfu')
            env['LD_LIBRARY_PATH'] = os.pathsep.join(
                [libsf] + [p for p in env.get('LD_LIBRARY_PATH', '').split(os.pathsep) if p])
            env['GIMP_TESTING_PLUGINDIRS'] = plugdir
            env.pop('GIMP_TESTING_PLUG_INS', None)
        if extra:
            for k, v in extra.items():
                if v is None:
                    env.pop(k, None)
                else:
                    env[k] = v
        return env

    def _add_script_fu(self, plugdir, build_root, source_root):
        """Script-Fu (extension-script-fu) with the palette exporters, so the
        tests of string folder/file arguments (SF-DIRNAME) run in the build
        tree too.  The scripts dir mirrors the installed layout: scripts at
        the top, init scripts in scriptfu-init/."""
        exe = os.path.join(build_root, 'plug-ins', 'script-fu', 'script-fu')
        src = os.path.join(source_root, 'plug-ins', 'script-fu', 'scripts')
        if not os.path.isfile(exe):
            raise RuntimeError('script-fu not built at %s' % exe)
        os.makedirs(os.path.join(plugdir, 'script-fu'))
        shutil.copy(exe, os.path.join(plugdir, 'script-fu', 'script-fu'))
        scripts = os.path.join(self.tmp, 'scripts')
        os.makedirs(os.path.join(scripts, 'scriptfu-init'))
        shutil.copy(os.path.join(src, 'palette-export.scm'), scripts)
        init = os.path.join(src, 'init')
        for name in os.listdir(init):
            if name.endswith('.scm'):
                shutil.copy(os.path.join(init, name), os.path.join(scripts, 'scriptfu-init'))
        # Script-Fu takes the second search-path entry as the system
        # scripts folder (script_fu_sys_init_directory), so give it a user
        # folder first, as the default ${gimp_dir}:${gimp_data_dir} does.
        user = os.path.join(self.tmp, 'user-scripts')
        os.makedirs(user)
        with open(os.path.join(self.gimpdir, 'gimprc'), 'a') as f:
            f.write('(script-fu-path "%s%s%s")\n' % (user, os.pathsep, scripts))

    @property
    def config(self):
        return os.path.join(self.gimpdir, 'gaimp-mcp')

    # -- lifecycle -------------------------------------------------------

    def start(self):
        self.logf = open(self.log_path, 'wb')
        self.proc = subprocess.Popen([self.binary, '-i'] + self.files, env=self.env, cwd=self.tmp,
                                     stdin=subprocess.DEVNULL, stdout=self.logf,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        self.info = wait_for_server(self.config, START_TIMEOUT, self.proc, self.log_path)
        with open(self.info['token_file']) as f:
            self.token = f.read().strip()
        return self

    def stop(self):
        if self.proc is not None and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(30)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
                self.proc.wait(10)
        if getattr(self, 'logf', None):
            self.logf.close()

    def cleanup(self):
        self.stop()
        if os.environ.get('GAIMP_MCP_TEST_KEEP'):
            sys.stderr.write('keeping %s\n' % self.tmp)
        else:
            shutil.rmtree(self.tmp, ignore_errors=True)

    def log_tail(self, n=60):
        try:
            with open(self.log_path, 'rb') as f:
                return b''.join(f.readlines()[-n:]).decode('utf-8', 'replace')
        except OSError:
            return ''

    # -- HTTP ----------------------------------------------------------------

    def http(self, method, body=None, headers=None, token=True, path='/mcp', timeout=120):
        h = {'Content-Type': 'application/json',
             'Accept': 'application/json, text/event-stream'}
        if token is True:
            h['Authorization'] = 'Bearer ' + self.token
        elif token:
            h['Authorization'] = 'Bearer ' + token
        if self.session:
            h['Mcp-Session-Id'] = self.session
        if self.protocol:
            h['MCP-Protocol-Version'] = self.protocol
        if headers:
            for k, v in headers.items():
                if v is None:
                    h.pop(k, None)
                else:
                    h[k] = v
        conn = http.client.HTTPConnection(self.info['host'], self.info['port'], timeout=timeout)
        data = json.dumps(body).encode() if body is not None else None
        conn.request(method, path, body=data, headers=h)
        resp = conn.getresponse()
        result = HttpResult(resp.status, dict(resp.getheaders()), resp.read())
        conn.close()
        return result

    def rpc(self, method, params=None, **kw):
        self._next_id += 1
        msg = {'jsonrpc': '2.0', 'id': self._next_id, 'method': method}
        if params is not None:
            msg['params'] = params
        return self.http('POST', msg, **kw)

    def initialize(self, version='2025-11-25'):
        r = self.rpc('initialize', {'protocolVersion': version, 'capabilities': {},
                                    'clientInfo': {'name': 'gaimp-mcp-tests', 'version': '1'}})
        if r.status != 200:
            raise AssertionError('initialize failed: %s %r' % (r.status, r.body))
        self.session = r.headers.get('Mcp-Session-Id')
        self.protocol = r.json()['result']['protocolVersion']
        n = self.http('POST', {'jsonrpc': '2.0', 'method': 'notifications/initialized'})
        if n.status != 202:
            raise AssertionError('initialized notification: %s' % n.status)
        return r.json()['result']

    def call(self, tool, args=None):
        """tools/call; returns the result dict (raises on JSON-RPC error)."""
        r = self.rpc('tools/call', {'name': tool, 'arguments': args or {}})
        body = r.json()
        if r.status != 200 or 'error' in body:
            raise RpcFailure(tool, r.status, body.get('error') if body else None)
        return body['result']

    def call_ok(self, tool, args=None):
        """tools/call that must succeed; returns structuredContent (or text)."""
        res = self.call(tool, args)
        if res.get('isError'):
            raise AssertionError('%s failed: %s' % (tool, _text(res)))
        if 'structuredContent' in res:
            return res['structuredContent']
        return res


class RpcFailure(AssertionError):
    def __init__(self, tool, status, error):
        super().__init__('%s: HTTP %s, %r' % (tool, status, error))
        self.status = status
        self.error = error


def _text(result):
    return ' '.join(c.get('text', '') for c in result.get('content', []) if c.get('type') == 'text')


def wait_for_server(config, timeout, proc=None, log_path=None):
    path = os.path.join(config, 'server.json')
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            tail = ''
            if log_path:
                with open(log_path, 'rb') as f:
                    tail = f.read()[-4000:].decode('utf-8', 'replace')
            raise RuntimeError('GAIMP exited (%s) before the bridge started:\n%s'
                               % (proc.returncode, tail))
        try:
            with open(path) as f:
                info = json.load(f)
            with socket.create_connection((info['host'], info['port']), timeout=2):
                return info
        except (OSError, ValueError, KeyError):
            time.sleep(0.3)
    raise RuntimeError('bridge did not write %s within %ss' % (path, timeout))


def decode_image_content(result):
    """Return the decoded PNG from the first image content block."""
    import base64
    for c in result.get('content', []):
        if c.get('type') == 'image':
            assert c.get('mimeType') == 'image/png', c.get('mimeType')
            return gaimp_mcp_png.decode(base64.b64decode(c['data']))
    raise AssertionError('no image content in %r' % ({k: v for k, v in result.items() if k != 'content'},))
