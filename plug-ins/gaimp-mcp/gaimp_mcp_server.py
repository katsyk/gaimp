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

"""Transport half of the gaimp-mcp bridge.

Everything here is plain standard-library Python and never touches the
Gimp module, so it can run on HTTP worker threads and be unit-tested
without a running GAIMP:

  * settings.json / token / server.json / activity log in the config dir,
  * MCP Streamable HTTP transport (POST-only, JSON responses, no SSE),
  * JSON-RPC 2.0 framing and the MCP lifecycle/tools/resources methods,
  * bearer-token authentication, Host and Origin checks.

The image-editing work is delegated to a "backend" object (see
gaimp_mcp_tools.Backend) whose methods marshal onto the GAIMP main thread.
"""

import hmac
import http.server
import ipaddress
import json
import math
import os
import re
import secrets
import socket
import socketserver
import sys
import threading
import time
import urllib.parse
import uuid

SERVER_NAME = 'gaimp-mcp'
SERVER_TITLE = 'GAIMP'
SERVER_VERSION = '0.1.0'

# Newest first.  The 2026-07-28 revision drops initialize/sessions and is
# not implemented yet; clients speaking it fall back to 2025-11-25.
SUPPORTED_PROTOCOL_VERSIONS = ('2025-11-25', '2025-06-18', '2025-03-26')
LATEST_PROTOCOL_VERSION = SUPPORTED_PROTOCOL_VERSIONS[0]

DEFAULT_PORT = 39217
MCP_PATH = '/mcp'
MAX_BODY = 32 * 1024 * 1024

PERMISSION_LEVELS = ('read-only', 'edit', 'full')

DEFAULT_SETTINGS = {
    'enabled': True,
    'port': DEFAULT_PORT,
    'bind': '127.0.0.1',
    'allow_remote': False,
    'allowed_origins': [],
    'permission': 'edit',
    'export_dirs': [],
    'open_dirs': [],
    'allowed_hosts': [],
    'call_timeout': 60,
}

# Concurrent HTTP connections served at once; more get 503.
MAX_CONNECTIONS = 32
# Per-connection socket timeout (seconds) against slow or stalled clients.
SOCKET_TIMEOUT = 30
# Total time (seconds) a client gets to send one whole request (request
# line, headers and body), counted from the first byte it may send.  The
# socket timeout alone only bounds each recv(): a client trickling one byte
# every SOCKET_TIMEOUT - 1 seconds would hold its slot for ever.
REQUEST_DEADLINE = 30

# JSON-RPC error codes
PARSE_ERROR = -32700
INVALID_REQUEST = -32600
METHOD_NOT_FOUND = -32601
INVALID_PARAMS = -32602
INTERNAL_ERROR = -32603
RESOURCE_NOT_FOUND = -32002


class RpcError(Exception):
    """A JSON-RPC protocol error (as opposed to a tool execution error)."""

    def __init__(self, code, message, data=None):
        super().__init__(message)
        self.code = code
        self.message = message
        self.data = data


class ToolError(Exception):
    """A tool ran but failed; reported as a tool result with isError."""


# ---------------------------------------------------------------------------
# Config directory helpers


def config_dir(gimp_directory):
    return os.path.join(gimp_directory, 'gaimp-mcp')


def ensure_dir(path):
    os.makedirs(path, mode=0o700, exist_ok=True)
    try:
        os.chmod(path, 0o700)
    except OSError:
        pass


# Asking for a new token: Preferences > AI Agents creates this (empty)
# file; the next bridge start replaces the token and removes it.  The
# running bridge keeps the token it started with, so connected clients
# keep working until GAIMP restarts.
TOKEN_REGENERATE = 'token.regenerate'


def _pid_alive(pid):
    if not isinstance(pid, int) or isinstance(pid, bool) or pid <= 0:
        return False
    if pid == os.getpid():
        return False
    if os.name != 'posix':
        # No signal-0 probe here; server.json is removed on a clean exit,
        # so a leftover one is most likely stale.
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False
    return True


def other_bridge_running(directory):
    """True if server.json names another live GAIMP bridge process."""
    try:
        with open(os.path.join(directory, 'server.json'), 'r', encoding='utf-8') as f:
            info = json.load(f)
    except (OSError, ValueError):
        return False
    return isinstance(info, dict) and _pid_alive(info.get('pid'))


def _regenerate_token_if_asked(directory, path, warnings):
    marker = os.path.join(directory, TOKEN_REGENERATE)
    if not os.path.lexists(marker):
        return
    if other_bridge_running(directory):
        # Another GAIMP is serving with the current token; replacing it
        # now would lock its clients out.  Keep the request for later.
        warnings.append('a new token was requested but another GAIMP is running; '
                        'it will be replaced when that one has quit')
        return
    # Claim the request atomically, so concurrent starts replace the
    # token at most once.
    claimed = '%s.%d' % (marker, os.getpid())
    try:
        os.rename(marker, claimed)
    except OSError:
        return
    try:
        tmp = path + '.%d.tmp' % os.getpid()
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | _O_NOFOLLOW, 0o600)
        with os.fdopen(fd, 'w', encoding='ascii') as f:
            f.write(secrets.token_urlsafe(32) + '\n')
        os.replace(tmp, path)
        warnings.append('the access token was replaced as requested; '
                        'clients must read the new token file')
    except OSError as e:
        warnings.append('could not replace the access token (%s); keeping the old one'
                        % (e.strerror or e))
    finally:
        try:
            os.unlink(claimed)
        except OSError:
            pass


def read_or_create_token(directory, warnings=None):
    """Return the bearer token, creating a 0600 token file on first start.

    Creation is atomic (O_CREAT | O_EXCL): when several GAIMP instances
    start at once exactly one of them writes the token and the others read
    the winner's file, so every client ends up with the token the running
    bridge accepts.  An existing token file with looser permissions than
    0600 is tightened.  A pending TOKEN_REGENERATE request is honoured
    first, unless another bridge is still running.
    """
    ensure_dir(directory)
    path = os.path.join(directory, 'token')
    _regenerate_token_if_asked(directory, path, [] if warnings is None else warnings)
    # A file another GAIMP is writing right now is waited for; an empty or
    # garbage file is replaced once it is older than _STALE_TOKEN seconds,
    # which the deadline leaves room for.
    deadline = time.monotonic() + _STALE_TOKEN + 3.0
    while time.monotonic() < deadline:
        try:
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | _O_NOFOLLOW, 0o600)
        except FileExistsError:
            token = _read_token(path)
            if token is not None:
                return token, path
            if _token_is_stale(path):
                # Empty or garbage and not being written: replace it.
                try:
                    os.unlink(path)
                except FileNotFoundError:
                    pass
                continue
            time.sleep(0.05)  # another process is writing it right now
            continue
        token = secrets.token_urlsafe(32)
        with os.fdopen(fd, 'w', encoding='ascii') as f:
            f.write(token + '\n')
        return token, path
    raise OSError('could not create or read the token file %s' % path)


try:
    _O_NOFOLLOW = os.O_NOFOLLOW
except AttributeError:  # pragma: no cover - Windows
    _O_NOFOLLOW = 0


def _read_token(path):
    try:
        # O_NONBLOCK: a planted FIFO must not hang startup in open().
        fd = os.open(path, os.O_RDONLY | _O_NOFOLLOW | getattr(os, 'O_NONBLOCK', 0))
    except FileNotFoundError:
        return None
    except OSError:
        # ELOOP: a symlink (never trusted or followed).  Remove it so a
        # fresh token is created.
        try:
            if not stat_is_regular(os.lstat(path)):
                os.unlink(path)
        except OSError:
            pass
        return None
    with os.fdopen(fd, 'r', encoding='ascii') as f:
        st = os.fstat(f.fileno())
        if not stat_is_regular(st):
            try:
                os.unlink(path)
            except OSError:
                pass
            return None
        # Tighten the permissions of the file we actually opened (no
        # lstat-then-chmod race on the path).
        if os.name == 'posix' and (st.st_mode & 0o077):
            os.fchmod(f.fileno(), 0o600)
        try:
            token = f.read().strip()
        except UnicodeDecodeError:
            return None
    return token if len(token) >= 32 else None


_STALE_TOKEN = 2.0


def _token_is_stale(path):
    try:
        return time.time() - os.lstat(path).st_mtime > _STALE_TOKEN
    except OSError:
        return True


def stat_is_regular(st):
    import stat
    return stat.S_ISREG(st.st_mode)


def write_json_atomic(path, obj):
    tmp = path + '.%d.tmp' % os.getpid()
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, 'w', encoding='utf-8') as f:
        json.dump(obj, f, indent=2)
        f.write('\n')
    os.replace(tmp, path)


# Nesting deeper than this is refused, by both readers of the bridge files
# (app/widgets/gimpagentbridge.c has the same limit).
JSON_MAX_DEPTH = 512


def _refuse_constant(name):
    raise ValueError('%s is not JSON' % name)


def _strict_float(text):
    value = float(text)
    if value != value or value in (float('inf'), float('-inf')):
        raise ValueError('number out of range: %s' % text[:32])
    return value


def _strict_int(text):
    # The C reader converts every number to a double; refuse what it would.
    if float(text) in (float('inf'), float('-inf')):
        raise ValueError('number out of range: %s...' % text[:32])
    return int(text)


def _no_duplicates(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise ValueError('duplicate key %r' % key)
        obj[key] = value
    return obj


def _check_strings(value):
    # Iterative: a deep document must not hit the recursion limit here.
    stack = [(value, 1)]
    while stack:
        value, depth = stack.pop()
        if isinstance(value, (dict, list)):
            if depth > JSON_MAX_DEPTH:
                raise ValueError('nested too deeply')
            items = value.items() if isinstance(value, dict) else ((None, v) for v in value)
            for key, item in items:
                if key is not None:
                    _check_string(key)
                stack.append((item, depth + 1))
        elif isinstance(value, str):
            _check_string(value)


_SURROGATE = re.compile('[\ud800-\udfff]')


def _check_string(text):
    if '\x00' in text:
        raise ValueError('NUL character in a string')
    if _SURROGATE.search(text):
        raise ValueError('lone surrogate in a string')


def strict_json_loads(data):
    """Parse @data (bytes) as strict JSON, the way gimpagentbridge.c does.

    The Preferences page and the bridge must agree on what a valid
    settings.json is, so both refuse: a byte order mark, bytes that are not
    UTF-8, NaN and Infinity, numbers too big for a double, lone surrogates
    and U+0000, duplicate keys, nesting deeper than JSON_MAX_DEPTH, and
    everything json.loads() already refuses (comments, single quotes, raw
    control characters, trailing commas, several values).  Raises
    ValueError for all of it.
    """
    if isinstance(data, str):
        data = data.encode('utf-8', 'surrogatepass')
    if data.startswith(b'\xef\xbb\xbf'):
        raise ValueError('byte order mark')
    try:
        text = data.decode('utf-8')
        value = json.loads(text, parse_constant=_refuse_constant,
                           parse_float=_strict_float, parse_int=_strict_int,
                           object_pairs_hook=_no_duplicates)
        _check_strings(value)
    except ValueError:
        raise
    except Exception as e:  # UnicodeDecodeError is a ValueError; RecursionError, ...
        raise ValueError('not valid JSON: %s' % e.__class__.__name__) from None
    return value


def is_loopback_host(host):
    if host in ('localhost', 'localhost.'):
        return True
    try:
        return ipaddress.ip_address(host.strip('[]')).is_loopback
    except ValueError:
        return False


class Settings:
    """settings.json in the bridge config dir, read ONCE at startup.

    Nothing is hot-reloaded: an agent that somehow managed to write this
    file must not be able to raise its own permission level (or turn on
    remote access) for the running bridge.  Changes take effect when GAIMP
    is restarted.
    """

    def __init__(self, directory):
        self.path = os.path.join(directory, 'settings.json')
        self._values = dict(DEFAULT_SETTINGS)
        self.warnings = []
        self._load()

    def _load(self):
        """Read and validate settings.json.

        No file: the defaults (the bridge is on, at 'edit').  A file that
        is there but cannot be used as a whole (unreadable, not strict JSON,
        or any known key with a bad value) FAILS CLOSED: the bridge stays
        off, because the user may have written it to turn the bridge off or
        down, and guessing otherwise would turn it back on.
        """
        values = dict(DEFAULT_SETTINGS)
        warnings = []
        self.invalid = False
        try:
            with open(self.path, 'rb') as f:
                data = f.read()
        except FileNotFoundError:
            data = None
        except Exception as e:
            data = None
            warnings.append('could not read %s: %s' % (self.path, e))
            self.invalid = True
        if data is not None:
            try:
                obj = strict_json_loads(data)
                if not isinstance(obj, dict):
                    raise ValueError('top level must be an object')
                for key, value in obj.items():
                    if key not in DEFAULT_SETTINGS:
                        continue
                    if self._valid(key, value):
                        values[key] = value
                    else:
                        warnings.append('invalid setting %s=%s' % (key, ascii(value)[:80]))
                        self.invalid = True
            except Exception as e:
                warnings.append('could not read %s: %s' % (self.path, e))
                self.invalid = True
        if self.invalid:
            values = dict(DEFAULT_SETTINGS)
            values['enabled'] = False
            warnings.append('settings.json is not valid: the bridge stays OFF until it is '
                            'fixed (Preferences > AI Agents writes a valid file)')
        self._values = values
        self.warnings = warnings

    @staticmethod
    def _valid(key, value):
        default = DEFAULT_SETTINGS[key]
        if isinstance(default, bool):
            ok = isinstance(value, bool)
        elif isinstance(default, int):
            ok = isinstance(value, int) and not isinstance(value, bool)
        elif isinstance(default, list):
            ok = isinstance(value, list) and all(isinstance(v, str) for v in value)
        else:
            ok = isinstance(value, str)
        if key == 'permission' and value not in PERMISSION_LEVELS:
            ok = False
        if key == 'port' and ok and not (0 <= value <= 65535):
            ok = False
        if key == 'call_timeout' and ok and not (1 <= value <= 3600):
            ok = False
        return ok

    def get(self, key):
        value = self._values[key]
        return list(value) if isinstance(value, list) else value

    def snapshot(self):
        return {k: (list(v) if isinstance(v, list) else v) for k, v in self._values.items()}


class ActivityLog:
    """Append-only JSONL log of every tool call (read by the Phase 1b dock)."""

    MAX_BYTES = 8 * 1024 * 1024

    def __init__(self, directory):
        self.path = os.path.join(directory, 'activity.jsonl')
        self._lock = threading.Lock()

    def write(self, record):
        """Append one record.  Never raises: a call is always logged, if
        need be as a minimal row saying its details could not be logged.
        """
        try:
            line = self._encode(record)
        except Exception as e:  # noqa: BLE001 - logging must not fail the call
            sys.stderr.write('gaimp-mcp: cannot encode activity record: %s\n' % ascii(e))
            line = self._encode_fallback(record)
        with self._lock:
            try:
                if os.path.exists(self.path) and os.path.getsize(self.path) > self.MAX_BYTES:
                    os.replace(self.path, self.path + '.1')
                fd = os.open(self.path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
                with os.fdopen(fd, 'a', encoding='ascii') as f:
                    f.write(line)
            except Exception as e:  # noqa: BLE001
                sys.stderr.write('gaimp-mcp: cannot write activity log: %s\n' % ascii(e))

    @staticmethod
    def _encode(record):
        # ASCII-only and strict: lone surrogates and NaN cannot reach the
        # file, so the dock's strict parser accepts every line we write.
        return json.dumps(_json_safe(record), ensure_ascii=True, allow_nan=False) + '\n'

    @staticmethod
    def _encode_fallback(record):
        def text(key):
            try:
                value = record.get(key)
                return None if value is None else _safe_text(str(value))[:200]
            except Exception:  # noqa: BLE001
                return None
        minimal = {'ts': text('ts') or time.strftime('%Y-%m-%dT%H:%M:%S%z'),
                   'client': text('client'), 'tool': text('tool'),
                   'permission': text('permission'), 'ok': record.get('ok') is True,
                   'args': '<unloggable arguments>'}
        if not minimal['ok']:
            minimal['error'] = text('error') or 'unloggable record'
        return json.dumps(minimal, ensure_ascii=True, allow_nan=False) + '\n'


_INT64_MIN = -2 ** 63
_INT64_MAX = 2 ** 63 - 1


def _safe_text(value):
    """Replace what the dock's strict parser refuses in a string: lone
    surrogates (which cannot be encoded) and U+0000 become U+FFFD.
    """
    return _SURROGATE.sub('\ufffd', value).replace('\x00', '\ufffd')


def _safe_int(value):
    """An int the dock reads as an int64; others become a (short) string,
    so the row stays readable and keeps its tool name.
    """
    if _INT64_MIN <= value <= _INT64_MAX:
        return value
    try:
        text = str(value)
    except ValueError:  # more digits than sys.get_int_max_str_digits()
        return '<integer of %d bits>' % value.bit_length()
    return text if len(text) <= 64 else text[:64] + '...(%d digits)' % len(text)


def _json_safe(value, depth=0):
    """A copy of value that strict JSON can encode and the dock accepts:
    lone surrogates and U+0000 become U+FFFD, integers outside int64 and
    non-finite numbers become strings, unknown types become str().
    """
    if depth > 16:
        return '...'
    if value is None or isinstance(value, bool):
        return value
    if isinstance(value, int):
        return _safe_int(value)
    if isinstance(value, float):
        return value if math.isfinite(value) else repr(value)
    if isinstance(value, str):
        return _safe_text(value)
    if isinstance(value, dict):
        return {_json_safe_key(k): _json_safe(v, depth + 1) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [_json_safe(v, depth + 1) for v in value]
    try:
        return _safe_text(str(value))
    except Exception:  # noqa: BLE001
        return '<unprintable>'


def _json_safe_key(key):
    if isinstance(key, int) and not isinstance(key, bool):
        key = _safe_int(key)
    try:
        return _safe_text(str(key))
    except Exception:  # noqa: BLE001
        return '<unprintable>'


def summarize_args(value, depth=0):
    """A compact, size-bounded copy of tool arguments for the activity log."""
    if depth > 4:
        return '...'
    if isinstance(value, str):
        return value if len(value) <= 200 else value[:200] + '...(%d chars)' % len(value)
    if isinstance(value, dict):
        return {str(k): summarize_args(v, depth + 1) for k, v in list(value.items())[:32]}
    if isinstance(value, list):
        items = [summarize_args(v, depth + 1) for v in value[:16]]
        if len(value) > 16:
            items.append('...(%d items)' % len(value))
        return items
    return value


# ---------------------------------------------------------------------------
# MCP protocol handling


class Session:
    def __init__(self, protocol_version, client_info):
        self.id = uuid.uuid4().hex
        self.protocol_version = protocol_version
        self.client_info = client_info or {}
        self.created = time.time()
        self.initialized = False

    @property
    def client_name(self):
        name = self.client_info.get('name') or 'unknown'
        version = self.client_info.get('version')
        return '%s/%s' % (name, version) if version else name


class McpCore:
    """JSON-RPC + MCP method dispatch, independent of the HTTP layer."""

    def __init__(self, backend, settings, log):
        self.backend = backend
        self.settings = settings
        self.log = log
        self.sessions = {}
        self._lock = threading.Lock()

    # sessions -------------------------------------------------------------

    def get_session(self, session_id):
        with self._lock:
            return self.sessions.get(session_id)

    def end_session(self, session_id):
        with self._lock:
            return self.sessions.pop(session_id, None) is not None

    # dispatch -------------------------------------------------------------

    def handle_message(self, msg, session, header_version=None):
        """Handle one JSON-RPC message.

        Returns (response_dict_or_None, new_session_or_None).
        """
        if not isinstance(msg, dict) or msg.get('jsonrpc') != '2.0':
            return self._error(None, INVALID_REQUEST, 'Invalid JSON-RPC 2.0 message'), None
        if 'method' not in msg:
            # A response from the client (we never send requests): ignore.
            return None, None
        method = msg.get('method')
        is_request = 'id' in msg
        req_id = msg.get('id')
        if is_request and (isinstance(req_id, bool) or
                           not (req_id is None or isinstance(req_id, (str, int)))):
            return self._error(None, INVALID_REQUEST, 'Invalid request id'), None
        if not isinstance(method, str):
            return self._error(req_id, INVALID_REQUEST, 'method must be a string'), None
        params = msg.get('params', {})
        if params is None:
            params = {}
        if not isinstance(params, dict):
            return self._error(req_id, INVALID_PARAMS, 'params must be an object'), None

        if not is_request:
            if method == 'notifications/initialized' and session is not None:
                session.initialized = True
            # Other notifications (cancelled, roots/list_changed, ...) are ignored.
            return None, None

        new_session = None
        try:
            if method == 'initialize':
                result, new_session = self._initialize(params)
            elif method == 'ping':
                result = {}
            elif method == 'tools/list':
                result = {'tools': self.backend.list_tools(self.settings.get('permission'))}
            elif method == 'tools/call':
                result = self._tools_call(params, session, header_version)
            elif method == 'resources/list':
                result = {'resources': self.backend.list_resources()}
            elif method == 'resources/templates/list':
                result = {'resourceTemplates': self.backend.list_resource_templates()}
            elif method == 'resources/read':
                result = self._resources_read(params, session)
            elif method == 'logging/setLevel':
                result = {}
            else:
                raise RpcError(METHOD_NOT_FOUND, 'Method not found: %s' % method)
        except RpcError as e:
            return self._error(req_id, e.code, e.message, e.data), None
        except Exception as e:  # pragma: no cover - defensive
            return self._error(req_id, INTERNAL_ERROR, 'Internal error: %s' % e), None
        return {'jsonrpc': '2.0', 'id': req_id, 'result': result}, new_session

    @staticmethod
    def _error(req_id, code, message, data=None):
        err = {'code': code, 'message': message}
        if data is not None:
            err['data'] = data
        return {'jsonrpc': '2.0', 'id': req_id, 'error': err}

    def _initialize(self, params):
        requested = params.get('protocolVersion')
        if requested in SUPPORTED_PROTOCOL_VERSIONS:
            version = requested
        else:
            version = LATEST_PROTOCOL_VERSION
        client_info = params.get('clientInfo')
        if not isinstance(client_info, dict):
            client_info = {}
        session = Session(version, client_info)
        with self._lock:
            # Keep the table bounded; drop the oldest sessions.
            if len(self.sessions) >= 256:
                for sid, _s in sorted(self.sessions.items(), key=lambda kv: kv[1].created)[:64]:
                    del self.sessions[sid]
            self.sessions[session.id] = session
        result = {
            'protocolVersion': version,
            'capabilities': {
                'tools': {'listChanged': False},
                'resources': {'subscribe': False, 'listChanged': False},
                'logging': {},
            },
            'serverInfo': {
                'name': SERVER_NAME,
                'title': SERVER_TITLE,
                'version': SERVER_VERSION,
            },
            'instructions': self.backend.instructions(),
        }
        return result, session

    def _tools_call(self, params, session, header_version):
        name = params.get('name')
        args = params.get('arguments', {})
        if args is None:
            args = {}
        if not isinstance(name, str):
            raise RpcError(INVALID_PARAMS, 'tools/call needs a string "name"')
        if not isinstance(args, dict):
            raise RpcError(INVALID_PARAMS, '"arguments" must be an object')
        settings = self.settings.snapshot()
        client = session.client_name if session else 'unknown'
        started = time.monotonic()
        try:
            logged_args = summarize_args(args)
        except Exception:  # noqa: BLE001 - never skip the log row
            logged_args = '<unloggable arguments>'
        record = {
            'ts': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
            'client': client,
            'session': session.id[:8] if session else None,
            'tool': name,
            'args': logged_args,
            'permission': settings['permission'],
        }
        try:
            if not self.backend.has_tool(name):
                raise RpcError(INVALID_PARAMS, 'Unknown tool: %s' % name)
            content, structured = self.backend.call_tool(name, args, settings, record=record)
            result = {'content': content, 'isError': False}
            version = (session.protocol_version if session else header_version) or LATEST_PROTOCOL_VERSION
            if structured is not None and version >= '2025-06-18':
                result['structuredContent'] = structured
            record['ok'] = True
            record['result'] = _summarize_content(content)
        except ToolError as e:
            result = {'content': [{'type': 'text', 'text': str(e)}], 'isError': True}
            record['ok'] = False
            record['error'] = str(e)
        except RpcError as e:
            record['ok'] = False
            record['error'] = e.message
            record['duration_ms'] = round((time.monotonic() - started) * 1000, 1)
            self.log.write(record)
            raise
        except Exception as e:
            result = {'content': [{'type': 'text', 'text': 'Internal error in %s: %s' % (name, e)}],
                      'isError': True}
            record['ok'] = False
            record['error'] = 'internal: %s' % e
        record['duration_ms'] = round((time.monotonic() - started) * 1000, 1)
        self.log.write(record)
        return result

    def _resources_read(self, params, session):
        uri = params.get('uri')
        if not isinstance(uri, str):
            raise RpcError(INVALID_PARAMS, 'resources/read needs a string "uri"')
        settings = self.settings.snapshot()
        started = time.monotonic()
        record = {
            'ts': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
            'client': session.client_name if session else 'unknown',
            'session': session.id[:8] if session else None,
            'tool': 'resources/read',
            'args': {'uri': uri},
            'permission': settings['permission'],
        }
        try:
            contents = self.backend.read_resource(uri, settings)
            record['ok'] = True
            return {'contents': contents}
        except ToolError as e:
            record['ok'] = False
            record['error'] = str(e)
            raise RpcError(RESOURCE_NOT_FOUND, str(e), {'uri': uri})
        finally:
            record['duration_ms'] = round((time.monotonic() - started) * 1000, 1)
            self.log.write(record)


def _summarize_content(content):
    out = []
    for item in content:
        kind = item.get('type')
        if kind == 'text':
            text = item.get('text', '')
            out.append(text if len(text) <= 300 else text[:300] + '...')
        else:
            out.append('<%s %s>' % (kind, item.get('mimeType', '')))
    return out


# ---------------------------------------------------------------------------
# HTTP transport


def _accepts_json(accept):
    """True unless an Accept header is present and rules out JSON.

    The bridge never streams (no SSE), so every POST is answered with
    application/json.  Clients are supposed to send
    "Accept: application/json, text/event-stream"; a missing header is
    tolerated, one that allows neither JSON nor a wildcard gets 406.
    """
    if accept is None or not accept.strip():
        return True
    for part in accept.split(','):
        media, _, params = part.strip().partition(';')
        media = media.strip().lower()
        q = 1.0
        for param in params.split(';'):
            k, _, v = param.strip().partition('=')
            if k.strip().lower() == 'q':
                try:
                    q = float(v)
                except ValueError:
                    q = 0.0
        if q > 0 and media in ('application/json', 'application/*', '*/*'):
            return True
    return False


class _Handler(http.server.BaseHTTPRequestHandler):
    server_version = 'gaimp-mcp/' + SERVER_VERSION
    protocol_version = 'HTTP/1.1'
    # Per-connection socket timeout: a client that stops sending mid-request
    # (slowloris) or idles on a keep-alive connection is dropped.
    timeout = SOCKET_TIMEOUT

    # The bridge owns the log; keep stderr quiet.
    def log_message(self, fmt, *args):
        if os.environ.get('GAIMP_MCP_DEBUG'):
            sys.stderr.write('gaimp-mcp: %s - %s\n' % (self.address_string(), fmt % args))

    @property
    def bridge(self):
        return self.server.bridge

    # Per-request read deadline ---------------------------------------------

    def _arm_deadline(self):
        self._disarm_deadline()
        timer = threading.Timer(REQUEST_DEADLINE, self._deadline_hit)
        timer.daemon = True
        self._deadline = timer
        timer.start()

    def _disarm_deadline(self):
        timer = getattr(self, '_deadline', None)
        if timer is not None:
            timer.cancel()
            self._deadline = None

    def _deadline_hit(self):
        # Wakes the handler thread blocked in recv() with EOF/an error, so
        # the connection is closed and its slot released.
        self.close_connection = True
        try:
            self.connection.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def handle_one_request(self):
        # The deadline covers reading the request line, the headers and the
        # body (do_POST disarms it once the body is in); it is armed again for
        # the next request on a keep-alive connection.
        self._arm_deadline()
        try:
            super().handle_one_request()
        except OSError:
            self.close_connection = True
        finally:
            self._disarm_deadline()

    def parse_request(self):
        ok = super().parse_request()
        if ok and self.command != 'POST':
            self._disarm_deadline()   # no body to wait for
        return ok

    def _send(self, status, body=None, headers=None):
        data = b''
        ctype = None
        if body is not None:
            data = json.dumps(body).encode('utf-8')
            ctype = 'application/json'
        self.send_response(status)
        if ctype:
            self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Cache-Control', 'no-store')
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if data and self.command != 'HEAD':
            self.wfile.write(data)

    def _send_error(self, status, code, message, headers=None):
        self._send(status, {'jsonrpc': '2.0', 'id': None,
                            'error': {'code': code, 'message': message}}, headers)

    def _check_common(self):
        """Path, Host, Origin and bearer checks.  Returns True if OK."""
        path = urllib.parse.urlsplit(self.path).path
        if path != MCP_PATH:
            self._send_error(404, INVALID_REQUEST, 'Not found; the MCP endpoint is %s' % MCP_PATH)
            return False
        bridge = self.bridge
        # DNS-rebinding protection: a browser page on an attacker domain that
        # resolves to 127.0.0.1 still sends its own Host and Origin.  The
        # Host check also applies in remote mode, against the bound address
        # plus the "allowed_hosts" setting.
        host = self.headers.get('Host', '')
        if host.lower() not in bridge.allowed_hosts:
            self._send_error(403, INVALID_REQUEST, 'Forbidden Host header')
            return False
        origin = self.headers.get('Origin')
        if origin is not None and origin.lower() not in bridge.allowed_origins():
            self._send_error(403, INVALID_REQUEST, 'Forbidden Origin')
            return False
        auth = self.headers.get('Authorization', '')
        scheme, _, token = auth.partition(' ')
        if scheme.lower() != 'bearer' or not hmac.compare_digest(token.strip().encode(), bridge.token.encode()):
            bridge.log.write({'ts': time.strftime('%Y-%m-%dT%H:%M:%S%z'), 'tool': None,
                              'event': 'auth_failed', 'peer': self.client_address[0],
                              'ok': False})
            self._send_error(401, INVALID_REQUEST, 'Missing or invalid bearer token',
                             {'WWW-Authenticate': 'Bearer realm="gaimp-mcp"'})
            return False
        return True

    def _check_protocol_header(self):
        version = self.headers.get('MCP-Protocol-Version')
        if version is not None and version not in SUPPORTED_PROTOCOL_VERSIONS:
            self._send_error(400, INVALID_REQUEST,
                             'Unsupported MCP-Protocol-Version %s; supported: %s'
                             % (version, ', '.join(SUPPORTED_PROTOCOL_VERSIONS)))
            return None, False
        return version, True

    def do_GET(self):
        if not self._check_common():
            return
        # No server-initiated messages: we do not offer an SSE stream.
        self._send(405, None, {'Allow': 'POST, DELETE'})

    def do_DELETE(self):
        if not self._check_common():
            return
        sid = self.headers.get('Mcp-Session-Id')
        if not sid:
            self._send_error(400, INVALID_REQUEST, 'Missing Mcp-Session-Id')
        elif self.bridge.core.end_session(sid):
            self._send(204)
        else:
            self._send_error(404, INVALID_REQUEST, 'Unknown session')

    def do_POST(self):
        if not self._check_common():
            return
        header_version, ok = self._check_protocol_header()
        if not ok:
            return
        if not _accepts_json(self.headers.get('Accept')):
            self._send_error(406, INVALID_REQUEST,
                             'This server only sends application/json responses; '
                             'the Accept header must allow application/json')
            return
        ctype = self.headers.get('Content-Type', '')
        if 'json' not in ctype.lower():
            self._send_error(415, INVALID_REQUEST, 'Content-Type must be application/json')
            return
        try:
            length = int(self.headers.get('Content-Length', ''))
        except ValueError:
            self._send_error(411, INVALID_REQUEST, 'Content-Length required')
            return
        if length < 0 or length > MAX_BODY:
            self._send_error(413, INVALID_REQUEST, 'Request body too large')
            return
        raw = self.rfile.read(length)
        self._disarm_deadline()
        if len(raw) < length:
            self.close_connection = True
            return
        try:
            msg = json.loads(raw.decode('utf-8'))
        except (UnicodeDecodeError, ValueError):
            self._send(400, {'jsonrpc': '2.0', 'id': None,
                             'error': {'code': PARSE_ERROR, 'message': 'Parse error'}})
            return
        if isinstance(msg, list):
            self._send(400, {'jsonrpc': '2.0', 'id': None,
                             'error': {'code': INVALID_REQUEST,
                                       'message': 'JSON-RPC batches are not supported'}})
            return

        core = self.bridge.core
        session = None
        sid = self.headers.get('Mcp-Session-Id')
        is_initialize = isinstance(msg, dict) and msg.get('method') == 'initialize'
        if not is_initialize:
            # Sessions are always issued, so every later message must carry
            # one (MCP 2025-06-18, "Session Management").
            if not sid:
                self._send_error(400, INVALID_REQUEST,
                                 'Missing Mcp-Session-Id header; call initialize first')
                return
            session = core.get_session(sid)
            if session is None:
                self._send_error(404, INVALID_REQUEST, 'Unknown or expired session; re-initialize')
                return

        response, new_session = core.handle_message(msg, session, header_version)
        if response is None:
            self._send(202)
            return
        headers = {}
        if new_session is not None:
            headers['Mcp-Session-Id'] = new_session.id
        status = 200
        if 'error' in response and response['error']['code'] in (INVALID_REQUEST, PARSE_ERROR) \
                and response.get('id') is None:
            status = 400
        self._send(status, response, headers)


class _HttpServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, handler, bridge, max_connections=None):
        self.bridge = bridge
        self._slots = threading.BoundedSemaphore(max_connections or MAX_CONNECTIONS)
        if ':' in addr[0]:
            self.address_family = socket.AF_INET6
        super().__init__(addr, handler)

    def process_request(self, request, client_address):
        # Cap the number of worker threads; refuse the excess right away
        # instead of letting idle connections pile up threads.
        if not self._slots.acquire(blocking=False):
            try:
                body = json.dumps({'jsonrpc': '2.0', 'id': None,
                                   'error': {'code': INTERNAL_ERROR,
                                             'message': 'Too many connections'}}).encode()
                request.settimeout(2)
                request.sendall(b'HTTP/1.1 503 Service Unavailable\r\n'
                                b'Content-Type: application/json\r\n'
                                b'Retry-After: 1\r\nConnection: close\r\n'
                                b'Content-Length: %d\r\n\r\n' % len(body) + body)
            except OSError:
                pass
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self._slots.release()
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._slots.release()


class BridgeServer:
    """Owns the HTTP server, token, settings, log and server.json."""

    def __init__(self, gimp_directory, backend, env=None):
        env = os.environ if env is None else env
        self.directory = config_dir(gimp_directory)
        ensure_dir(self.directory)
        self.settings = Settings(self.directory)
        self.log = ActivityLog(self.directory)
        self._token_warnings = []
        self.token, self.token_path = read_or_create_token(self.directory,
                                                           self._token_warnings)
        self.backend = backend
        self.core = McpCore(backend, self.settings, self.log)
        self.server_json = os.path.join(self.directory, 'server.json')
        self.env = env
        self.httpd = None
        self.thread = None
        self.warnings = []
        self.remote_enabled = False
        self.allowed_hosts = set()
        self.host = None
        self.port = None

    def allowed_origins(self):
        port = self.port
        origins = {'http://127.0.0.1:%d' % port, 'http://localhost:%d' % port,
                   'http://[::1]:%d' % port}
        origins.update(o.lower().rstrip('/') for o in self.settings.get('allowed_origins'))
        return origins

    def _compute_allowed_hosts(self, host, remote):
        port = self.port
        hosts = {'127.0.0.1:%d' % port, 'localhost:%d' % port, '[::1]:%d' % port}
        if remote:
            if host not in ('0.0.0.0', '::'):
                hosts.add(('[%s]:%d' if ':' in host else '%s:%d') % (host.lower(), port))
            for entry in self.settings.get('allowed_hosts'):
                entry = entry.strip().lower()
                if not entry:
                    continue
                if entry.startswith('['):
                    hosts.add(entry if ']:' in entry else '%s:%d' % (entry, port))
                elif entry.count(':') == 1:
                    hosts.add(entry)
                elif ':' in entry:  # bare IPv6 literal
                    hosts.add('[%s]:%d' % (entry, port))
                else:
                    hosts.add('%s:%d' % (entry, port))
        return hosts

    def _choose_bind(self):
        settings = self.settings.snapshot()
        host = settings['bind'] or '127.0.0.1'
        if not is_loopback_host(host) and not settings['allow_remote']:
            self.warnings.append('bind address %r is not loopback and allow_remote is false; '
                                 'refusing it and binding 127.0.0.1 instead' % host)
            host = '127.0.0.1'
        port = settings['port']
        env_port = self.env.get('GAIMP_MCP_PORT')
        if env_port:
            try:
                port = int(env_port)
                if not 0 <= port <= 65535:
                    raise ValueError
            except ValueError:
                self.warnings.append('ignoring invalid GAIMP_MCP_PORT=%r' % env_port)
                port = settings['port']
        return host, port, not is_loopback_host(host)

    def start(self):
        self.warnings.extend(self.settings.warnings)
        self.warnings.extend(self._token_warnings)
        host, port, remote = self._choose_bind()
        try:
            self.httpd = _HttpServer((host, port), _Handler, self)
        except OSError as e:
            if port == 0:
                raise
            self.warnings.append('port %d unavailable (%s); using a free port' % (port, e.strerror))
            self.httpd = _HttpServer((host, 0), _Handler, self)
        self.host = host
        self.port = self.httpd.server_address[1]
        self.remote_enabled = remote
        url_host = '[%s]' % host if ':' in host else host
        if host in ('0.0.0.0', '::'):
            url_host = '127.0.0.1'
        self.allowed_hosts = self._compute_allowed_hosts(host, remote)
        self.thread = threading.Thread(target=self.httpd.serve_forever, name='gaimp-mcp-http',
                                       kwargs={'poll_interval': 0.5}, daemon=True)
        self.thread.start()
        self.url = 'http://%s:%d%s' % (url_host, self.port, MCP_PATH)
        info = {
            'name': SERVER_NAME,
            'version': SERVER_VERSION,
            'url': self.url,
            'host': host,
            'port': self.port,
            'pid': os.getpid(),
            'token_file': self.token_path,
            'protocol_versions': list(SUPPORTED_PROTOCOL_VERSIONS),
            'permission': self.settings.get('permission'),
            'remote': remote,
            'started': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
            'warnings': self.warnings,
        }
        write_json_atomic(self.server_json, info)
        for w in self.warnings:
            sys.stderr.write('gaimp-mcp: warning: %s\n' % w)
        self.log.write({'ts': info['started'], 'event': 'started', 'url': self.url,
                        'tool': None, 'ok': True, 'warnings': self.warnings})
        return info

    def stop(self):
        if self.httpd is not None:
            self.httpd.shutdown()
            self.httpd.server_close()
            self.httpd = None
        # Only remove server.json if it still describes us.
        try:
            with open(self.server_json, 'r', encoding='utf-8') as f:
                info = json.load(f)
            if info.get('pid') == os.getpid():
                os.unlink(self.server_json)
        except (OSError, ValueError):
            pass
