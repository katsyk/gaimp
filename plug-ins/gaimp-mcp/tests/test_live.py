"""End-to-end tests: a real headless GAIMP with the bridge.

Skipped when no GAIMP binary is available (see mcp_harness).
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mcp_harness as H  # noqa: E402
from mcp_harness import gaimp_mcp_png as png  # noqa: E402

RED = (255, 0, 0)


def rgb(decoded, x, y):
    return tuple(png.pixel(decoded, x, y)[:3])


def is_red(p):
    return p[0] > 240 and p[1] < 15 and p[2] < 15


def is_white(p):
    return min(p) > 240


@unittest.skipUnless(H.available(), 'no GAIMP binary (run via meson test or set GAIMP_MCP_TEST_GAIMP)')
class LiveEditTests(unittest.TestCase):
    """Default permission level (edit)."""

    @classmethod
    def setUpClass(cls):
        cls.g = H.GaimpInstance()
        try:
            cls.g.start()
        except Exception:
            sys.stderr.write(cls.g.log_tail())
            cls.g.cleanup()
            raise
        cls.init = cls.g.initialize()
        cls.out = tempfile.mkdtemp(prefix='gaimp-mcp-out-')

    @classmethod
    def tearDownClass(cls):
        if os.environ.get('GAIMP_MCP_TEST_VERBOSE'):
            sys.stderr.write(cls.g.log_tail(200))
        cls.g.cleanup()
        shutil.rmtree(cls.out, ignore_errors=True)

    def new_image(self, w=64, h=48):
        info = self.g.call_ok('new_image', {'width': w, 'height': h})
        self.assertEqual((info['width'], info['height']), (w, h))
        return info['id']

    # -- protocol ----------------------------------------------------------

    def test_00_initialize(self):
        r = self.init
        self.assertEqual(r['protocolVersion'], '2025-11-25')
        self.assertEqual(r['serverInfo']['name'], 'gaimp-mcp')
        self.assertIn('tools', r['capabilities'])
        self.assertIn('resources', r['capabilities'])
        self.assertIn('render_view', r['instructions'])
        self.assertTrue(self.g.session)

    def test_01_server_json_and_token(self):
        info = self.g.info
        self.assertEqual(info['host'], '127.0.0.1')
        self.assertFalse(info['remote'])
        mode = os.stat(info['token_file']).st_mode & 0o777
        self.assertEqual(mode, 0o600)
        self.assertGreaterEqual(len(self.g.token), 32)

    def test_02_tools_list(self):
        r = self.g.rpc('tools/list').json()['result']
        names = {t['name'] for t in r['tools']}
        for name in ('list_images', 'new_image', 'open_image', 'image_info', 'render_view',
                     'add_layer', 'delete_layer', 'set_layer_props', 'select_rect',
                     'select_ellipse', 'select_none', 'select_all', 'fill_selection',
                     'apply_filter', 'add_text_layer', 'scale_image', 'crop', 'undo', 'redo',
                     'export_image', 'pdb_search', 'pdb_describe', 'pdb_call'):
            self.assertIn(name, names)
        self.assertNotIn('run_python', names)       # full only
        for t in r['tools']:
            self.assertEqual(t['inputSchema']['type'], 'object')

    def test_03_ping_and_unknown_method(self):
        self.assertEqual(self.g.rpc('ping').json()['result'], {})
        err = self.g.rpc('no/such/method').json()['error']
        self.assertEqual(err['code'], -32601)

    def test_04_unknown_tool_and_bad_args(self):
        with self.assertRaises(H.RpcFailure) as cm:
            self.g.call('no_such_tool')
        self.assertEqual(cm.exception.error['code'], -32602)
        with self.assertRaises(H.RpcFailure):
            self.g.call('new_image', {'width': 10})           # missing height
        res = self.g.call('image_info', {'image_id': 999999})
        self.assertTrue(res['isError'])

    # -- the main scenario ------------------------------------------------

    def test_10_fill_render_undo_export(self):
        g = self.g
        image_id = self.new_image(64, 48)
        sel = g.call_ok('select_rect', {'image_id': image_id, 'x': 10, 'y': 10,
                                        'width': 20, 'height': 20})
        self.assertEqual(sel['selection'], {'x': 10, 'y': 10, 'width': 20, 'height': 20})
        g.call_ok('fill_selection', {'image_id': image_id, 'color': '#ff0000'})

        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertEqual(view[:2], (64, 48))
        self.assertTrue(is_red(rgb(view, 20, 20)), rgb(view, 20, 20))
        self.assertTrue(is_white(rgb(view, 2, 2)), rgb(view, 2, 2))
        self.assertTrue(is_white(rgb(view, 50, 40)), rgb(view, 50, 40))

        # render_view must not touch undo or dirtiness.
        before = g.call_ok('image_info', {'image_id': image_id})
        H.decode_image_content(g.call('render_view', {'image_id': image_id, 'max_size': 16}))
        after = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(before['dirty'], after['dirty'])

        # One undo reverts the whole fill.
        g.call_ok('undo', {'image_id': image_id})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertTrue(is_white(rgb(view, 20, 20)), rgb(view, 20, 20))
        # ... and the selection is still there (the select was its own step).
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(info['selection'], {'x': 10, 'y': 10, 'width': 20, 'height': 20})
        g.call_ok('redo', {'image_id': image_id})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertTrue(is_red(rgb(view, 20, 20)))

        path = os.path.join(self.out, 'out.png')
        res = g.call_ok('export_image', {'image_id': image_id, 'path': path})
        self.assertTrue(os.path.isfile(path))
        with open(path, 'rb') as f:
            data = f.read()
        self.assertEqual(data[:8], b'\x89PNG\r\n\x1a\n')
        self.assertEqual(res['bytes'], len(data))
        decoded = png.decode(data)
        self.assertTrue(is_red(rgb(decoded, 20, 20)))

        # Overwrite refused without overwrite: true.
        res = g.call('export_image', {'image_id': image_id, 'path': path})
        self.assertTrue(res['isError'])
        self.assertIn('overwrite', H._text(res))
        res = g.call('export_image', {'image_id': image_id, 'path': path, 'overwrite': True})
        self.assertFalse(res.get('isError'), H._text(res))

        # Re-open what we exported.
        opened = g.call_ok('open_image', {'path': path})
        self.assertEqual((opened['width'], opened['height']), (64, 48))

    def test_11_undo_label_is_agent_tool(self):
        image_id = self.new_image(16, 16)
        self.g.call_ok('select_all', {'image_id': image_id})
        self.g.call_ok('fill_selection', {'image_id': image_id, 'color': '#00ff00'})
        res = self.g.call_ok('pdb_call', {'name': 'gimp-image-undo-is-enabled',
                                          'args': {'image': image_id}})
        self.assertEqual(res['status'], 'success')
        # The undo step's label is only visible in the Undo History dialog;
        # the log records the tool instead.
        log = os.path.join(self.g.config, 'activity.jsonl')
        with open(log) as f:
            records = [json.loads(line) for line in f if line.strip()]
        fills = [r for r in records if r.get('tool') == 'fill_selection']
        self.assertTrue(fills)
        last = fills[-1]
        self.assertTrue(last['ok'])
        self.assertEqual(last['client'].split('/')[0], 'gaimp-mcp-tests')
        self.assertIn('duration_ms', last)

    def test_12_layers(self):
        g = self.g
        image_id = self.new_image(40, 30)
        layer = g.call_ok('add_layer', {'image_id': image_id, 'name': 'Agent layer',
                                        'fill': 'black', 'width': 10, 'height': 10,
                                        'offset_x': 5, 'offset_y': 6, 'opacity': 50})
        self.assertEqual(layer['name'], 'Agent layer')
        self.assertEqual((layer['offset_x'], layer['offset_y']), (5, 6))
        self.assertAlmostEqual(layer['opacity'], 50, places=1)
        props = g.call_ok('set_layer_props', {'layer_id': layer['id'], 'name': 'Renamed',
                                               'visible': False, 'offset_x': 1, 'mode': 'multiply'})
        self.assertEqual(props['name'], 'Renamed')
        self.assertFalse(props['visible'])
        self.assertEqual(props['offset_x'], 1)
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual([l['name'] for l in info['layers']][0], 'Renamed')
        g.call_ok('delete_layer', {'layer_id': layer['id']})
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(len(info['layers']), 1)
        g.call_ok('undo', {'image_id': image_id})
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(len(info['layers']), 2)

    def test_13_select_ellipse_none_all(self):
        g = self.g
        image_id = self.new_image(50, 50)
        g.call_ok('select_ellipse', {'image_id': image_id, 'x': 0, 'y': 0, 'width': 50, 'height': 50})
        g.call_ok('fill_selection', {'image_id': image_id, 'color': {'r': 0, 'g': 0, 'b': 1}})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertEqual(rgb(view, 25, 25)[2], 255)
        self.assertTrue(is_white(rgb(view, 1, 1)), rgb(view, 1, 1))     # corner outside ellipse
        sel = g.call_ok('select_none', {'image_id': image_id})
        self.assertIsNone(sel['selection'])
        sel = g.call_ok('select_all', {'image_id': image_id})
        self.assertEqual(sel['selection'], {'x': 0, 'y': 0, 'width': 50, 'height': 50})

    def test_14_filter_nondestructive(self):
        g = self.g
        image_id = self.new_image(32, 32)
        g.call_ok('select_rect', {'image_id': image_id, 'x': 0, 'y': 0, 'width': 16, 'height': 32})
        g.call_ok('fill_selection', {'image_id': image_id, 'color': '#000000'})
        g.call_ok('select_none', {'image_id': image_id})
        listing = g.call_ok('list_filters', {'query': 'gegl:invert-linear'})
        self.assertIn('gegl:invert-linear', listing['operations'])
        res = g.call_ok('apply_filter', {'image_id': image_id, 'operation': 'gegl:invert-linear'})
        self.assertIn('filter_id', res)
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(info['layers'][0]['filters'][0]['operation'], 'gegl:invert-linear')
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertTrue(is_white(rgb(view, 4, 4)), rgb(view, 4, 4))     # black inverted
        self.assertTrue(max(rgb(view, 28, 4)) < 15, rgb(view, 28, 4))   # white inverted
        res = g.call_ok('apply_filter', {'image_id': image_id, 'operation': 'gegl:gaussian-blur',
                                         'params': {'std-dev-x': 2.0, 'std-dev-y': 2.0}})
        self.assertIn('filter_id', res)
        res = g.call('apply_filter', {'image_id': image_id, 'operation': 'gegl:no-such-op'})
        self.assertTrue(res['isError'])

    def test_15_text_scale_crop(self):
        g = self.g
        image_id = self.new_image(100, 80)
        res = g.call('add_text_layer', {'image_id': image_id, 'text': 'Hi', 'x': 3, 'y': 4,
                                        'size': 20, 'color': '#123456'})
        self.assertFalse(res.get('isError'), H._text(res))
        layer = res['structuredContent']
        self.assertTrue(layer['text_layer'])
        self.assertEqual((layer['offset_x'], layer['offset_y']), (3, 4))
        img = g.call_ok('scale_image', {'image_id': image_id, 'width': 50})
        self.assertEqual((img['width'], img['height']), (50, 40))
        img = g.call_ok('crop', {'image_id': image_id, 'x': 5, 'y': 5, 'width': 20, 'height': 10})
        self.assertEqual((img['width'], img['height']), (20, 10))
        g.call_ok('undo', {'image_id': image_id})
        img = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual((img['width'], img['height']), (50, 40))

    def test_20_pdb_search_describe_call(self):
        g = self.g
        found = g.call_ok('pdb_search', {'query': 'image-get-width'})
        names = [p['name'] for p in found['procedures']]
        self.assertIn('gimp-image-get-width', names)
        desc = g.call_ok('pdb_describe', {'name': 'gimp-image-new'})
        self.assertEqual([a['name'] for a in desc['arguments']][:3], ['width', 'height', 'type'])
        self.assertIn('values', desc['arguments'][2])
        image_id = self.new_image(33, 22)
        res = g.call_ok('pdb_call', {'name': 'gimp-image-get-width', 'args': {'image': image_id}})
        self.assertEqual(res['values'], {'width': 33})
        # Create an image through the PDB with an enum by nick; the returned
        # object comes back as an id we can use with curated tools.
        res = g.call_ok('pdb_call', {'name': 'gimp-image-new',
                                     'args': {'width': 7, 'height': 9, 'type': 'rgb'}})
        new_id = res['values']['image']['id']
        info = g.call_ok('image_info', {'image_id': new_id})
        self.assertEqual((info['width'], info['height']), (7, 9))
        # Color + drawable arguments.
        layer_id = g.call_ok('image_info', {'image_id': image_id})['layers'][0]['id']
        g.call_ok('pdb_call', {'name': 'gimp-context-set-foreground', 'args': {'foreground': '#00ff00'}})
        res = g.call_ok('pdb_call', {'name': 'gimp-context-get-foreground'})
        self.assertEqual(res['values']['foreground']['hex'][:7].lower(), '#00ff00')
        g.call_ok('pdb_call', {'name': 'gimp-drawable-edit-fill',
                               'args': {'drawable': layer_id, 'fill-type': 'foreground'}})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertEqual(rgb(view, 5, 5), (0, 255, 0))
        g.call_ok('undo', {'image_id': image_id})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertTrue(is_white(rgb(view, 5, 5)))
        # Double-array argument: a triangle selection through the PDB.
        g.call_ok('pdb_call', {'name': 'gimp-image-select-polygon',
                               'args': {'image': image_id, 'operation': 'replace',
                                        'segs': [0.0, 0.0, 30.0, 0.0, 0.0, 20.0]}})
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(info['selection']['x'], 0)
        self.assertEqual(info['selection']['width'], 30)
        # Drawable-array argument.
        res = g.call_ok('pdb_call', {'name': 'gimp-image-set-selected-layers',
                                     'args': {'image': image_id, 'layers': [layer_id]}})
        self.assertEqual(res['status'], 'success')
        # Bad procedure / bad argument name are tool errors.
        self.assertTrue(g.call('pdb_call', {'name': 'no-such-proc'})['isError'])
        self.assertTrue(g.call('pdb_call', {'name': 'gimp-image-get-width',
                                            'args': {'nope': 1}})['isError'])
        # The bridge's own procedures are off limits.
        self.assertTrue(g.call('pdb_call', {'name': 'extension-gaimp-mcp'})['isError'])

    def test_21_run_python_needs_full(self):
        res = self.g.call('run_python', {'code': 'result = 1'})
        self.assertTrue(res['isError'])
        self.assertIn('full', H._text(res))

    def test_22_resources(self):
        g = self.g
        image_id = self.new_image(12, 12)
        r = g.rpc('resources/list').json()['result']
        uris = [x['uri'] for x in r['resources']]
        self.assertIn('gaimp://image/%d/composite.png' % image_id, uris)
        tmpl = g.rpc('resources/templates/list').json()['result']
        self.assertTrue(tmpl['resourceTemplates'])
        r = g.rpc('resources/read', {'uri': 'gaimp://image/%d/composite.png' % image_id}).json()
        contents = r['result']['contents'][0]
        self.assertEqual(contents['mimeType'], 'image/png')
        import base64
        decoded = png.decode(base64.b64decode(contents['blob']))
        self.assertEqual(decoded[:2], (12, 12))
        r = g.rpc('resources/read', {'uri': 'gaimp://image/999999/composite.png'}).json()
        self.assertEqual(r['error']['code'], -32002)

    def test_23_write_outside_image_dir_needs_full(self):
        # At edit level an export may create a new file anywhere, but
        # overwriting an existing file outside the image's own folder (or a
        # configured export_dirs folder) is refused even with overwrite: true.
        g = self.g
        image_id = self.new_image(8, 8)
        first = os.path.join(self.out, 'first.png')
        g.call_ok('export_image', {'image_id': image_id, 'path': first})
        g.call_ok('open_image', {'path': first})
        other = tempfile.mkdtemp(prefix='gaimp-mcp-other-')
        try:
            target = os.path.join(other, 'x.png')
            with open(target, 'wb') as f:
                f.write(b'keep')
            res = g.call('export_image', {'image_id': image_id, 'path': target, 'overwrite': True})
            self.assertTrue(res['isError'])
            with open(target, 'rb') as f:
                self.assertEqual(f.read(), b'keep')
        finally:
            shutil.rmtree(other, ignore_errors=True)
        res = g.call('export_image', {'image_id': image_id, 'path': 'relative.png'})
        self.assertTrue(res['isError'])

    # -- HTTP-level security ----------------------------------------------

    def test_30_auth(self):
        g = self.g
        r = g.rpc('ping', token=None)
        self.assertEqual(r.status, 401)
        self.assertIn('Bearer', r.headers.get('WWW-Authenticate', ''))
        r = g.rpc('ping', token='wrong-token')
        self.assertEqual(r.status, 401)
        r = g.rpc('ping', headers={'Authorization': 'Basic ' + g.token})
        self.assertEqual(r.status, 401)

    def test_31_origin_and_host(self):
        g = self.g
        r = g.rpc('ping', headers={'Origin': 'http://evil.example'})
        self.assertEqual(r.status, 403)
        r = g.rpc('ping', headers={'Origin': 'http://127.0.0.1:%d' % g.info['port']})
        self.assertEqual(r.status, 200)
        r = g.rpc('ping', headers={'Host': 'evil.example:%d' % g.info['port']})
        self.assertEqual(r.status, 403)

    def test_32_http_edge_cases(self):
        g = self.g
        self.assertEqual(g.http('GET').status, 405)
        self.assertEqual(g.http('POST', {'x': 1}, path='/other').status, 404)
        r = g.rpc('ping', headers={'MCP-Protocol-Version': '1999-01-01'})
        self.assertEqual(r.status, 400)
        r = g.rpc('ping', headers={'Mcp-Session-Id': 'not-a-session'})
        self.assertEqual(r.status, 404)
        r = g.http('POST', [{'jsonrpc': '2.0', 'id': 1, 'method': 'ping'}])
        self.assertEqual(r.status, 400)

    def test_33_concurrent_calls(self):
        # HTTP threads queue onto the one main thread; parallel clients must
        # all get answers.
        g = self.g
        image_id = self.new_image(20, 20)
        errors = []

        def worker():
            try:
                for _ in range(5):
                    g.call_ok('image_info', {'image_id': image_id})
            except Exception as e:      # pragma: no cover
                errors.append(e)
        threads = [threading.Thread(target=worker) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(60)
        self.assertEqual(errors, [])

    def test_99_session_delete(self):
        g = self.g
        sid = g.session
        r = g.http('DELETE')
        self.assertEqual(r.status, 204)
        r = g.rpc('ping')
        self.assertEqual(r.status, 404)
        g.session = None
        g.initialize()
        self.assertNotEqual(g.session, sid)


@unittest.skipUnless(H.available(), 'no GAIMP binary')
class LiveReadOnlyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.g = H.GaimpInstance(settings={'permission': 'read-only'})
        try:
            cls.g.start()
        except Exception:
            sys.stderr.write(cls.g.log_tail())
            cls.g.cleanup()
            raise
        cls.g.initialize()

    @classmethod
    def tearDownClass(cls):
        cls.g.cleanup()

    def test_read_only(self):
        g = self.g
        self.assertEqual(g.info['permission'], 'read-only')
        names = {t['name'] for t in g.rpc('tools/list').json()['result']['tools']}
        self.assertIn('render_view', names)
        self.assertNotIn('fill_selection', names)
        res = g.call('fill_selection', {'color': '#ff0000'})
        self.assertTrue(res['isError'])
        self.assertIn('read-only', H._text(res))
        res = g.call('new_image', {'width': 4, 'height': 4})
        self.assertTrue(res['isError'])
        # Mutating PDB procedures are refused, queries are fine.
        res = g.call('pdb_call', {'name': 'gimp-image-new',
                                  'args': {'width': 4, 'height': 4, 'type': 'rgb'}})
        self.assertTrue(res['isError'])
        self.assertEqual(g.call_ok('list_images')['images'], [])
        res = g.call('pdb_call', {'name': 'gimp-context-set-foreground', 'args': {'foreground': '#fff'}})
        self.assertTrue(res['isError'])
        res = g.call_ok('pdb_call', {'name': 'gimp-context-get-foreground'})
        self.assertEqual(res['status'], 'success')
        res = g.call_ok('pdb_call', {'name': 'gimp-get-images'})
        self.assertEqual(res['status'], 'success')


@unittest.skipUnless(H.available(), 'no GAIMP binary')
class LiveFullAndBindTests(unittest.TestCase):
    """permission: full, plus a non-loopback bind request without opt-in."""

    @classmethod
    def setUpClass(cls):
        cls.g = H.GaimpInstance(settings={'permission': 'full', 'bind': '0.0.0.0'})
        try:
            cls.g.start()
        except Exception:
            sys.stderr.write(cls.g.log_tail())
            cls.g.cleanup()
            raise
        cls.g.initialize()

    @classmethod
    def tearDownClass(cls):
        cls.g.cleanup()

    def test_non_loopback_refused_without_opt_in(self):
        info = self.g.info
        self.assertEqual(info['host'], '127.0.0.1')
        self.assertFalse(info['remote'])
        self.assertTrue(any('allow_remote' in w for w in info['warnings']), info['warnings'])

    def test_run_python(self):
        res = self.g.call_ok('run_python', {'code': 'print(Gimp.Image.get_by_id(-5))\nresult = 6 * 7'})
        self.assertEqual(res['result'], 42)
        self.assertEqual(res['stdout'].strip(), 'None')
        res = self.g.call('run_python', {'code': 'raise ValueError("boom")'})
        self.assertTrue(res['isError'])
        self.assertIn('boom', H._text(res))

    def test_overwrite_anywhere_at_full(self):
        other = tempfile.mkdtemp(prefix='gaimp-mcp-full-')
        try:
            image_id = self.g.call_ok('new_image', {'width': 4, 'height': 4})['id']
            target = os.path.join(other, 'x.png')
            with open(target, 'wb') as f:
                f.write(b'old')
            res = self.g.call('export_image', {'image_id': image_id, 'path': target})
            self.assertTrue(res['isError'])
            self.g.call_ok('export_image', {'image_id': image_id, 'path': target, 'overwrite': True})
            with open(target, 'rb') as f:
                self.assertEqual(f.read(8), b'\x89PNG\r\n\x1a\n')
        finally:
            shutil.rmtree(other, ignore_errors=True)


@unittest.skipUnless(H.available(), 'no GAIMP binary')
class LiveDisabledTests(unittest.TestCase):
    def test_env_disable(self):
        g = H.GaimpInstance(env={'GAIMP_MCP_DISABLE': '1'})
        try:
            g.logf = open(g.log_path, 'wb')
            g.proc = subprocess.Popen([g.binary, '-i'], env=g.env, cwd=g.tmp,
                                      stdin=subprocess.DEVNULL, stdout=g.logf,
                                      stderr=subprocess.STDOUT, start_new_session=True)
            # Wait for the disabled extension to report itself.
            deadline = time.monotonic() + H.START_TIMEOUT
            while time.monotonic() < deadline:
                if 'disabled' in g.log_tail():
                    break
                time.sleep(0.5)
            self.assertIn('disabled', g.log_tail())
            self.assertFalse(os.path.exists(os.path.join(g.config, 'server.json')))
        finally:
            g.cleanup()


@unittest.skipUnless(H.available() and H.shim_path() and os.path.exists(H.shim_path() or ''),
                     'no GAIMP binary or shim')
class ShimTests(unittest.TestCase):
    """The stdio shim launches GAIMP itself and forwards requests."""

    def test_shim_launches_and_forwards(self):
        g = H.GaimpInstance()           # only for its env / temp dirs
        env = dict(g.env)
        env['GAIMP_MCP_GAIMP'] = g.binary
        env['GAIMP_MCP_START_TIMEOUT'] = str(int(H.START_TIMEOUT))
        proc = subprocess.Popen([sys.executable, H.shim_path()], env=env, cwd=g.tmp,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=open(g.log_path, 'wb'))
        try:
            def send(msg):
                proc.stdin.write((json.dumps(msg) + '\n').encode())
                proc.stdin.flush()

            def recv():
                line = proc.stdout.readline()
                self.assertTrue(line, 'shim closed stdout; log:\n' + g.log_tail())
                return json.loads(line)

            send({'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
                  'params': {'protocolVersion': '2025-06-18', 'capabilities': {},
                             'clientInfo': {'name': 'shim-test', 'version': '1'}}})
            r = recv()
            self.assertEqual(r['id'], 1)
            self.assertEqual(r['result']['protocolVersion'], '2025-06-18')
            send({'jsonrpc': '2.0', 'method': 'notifications/initialized'})
            send({'jsonrpc': '2.0', 'id': 2, 'method': 'tools/call',
                  'params': {'name': 'new_image', 'arguments': {'width': 5, 'height': 6}}})
            r = recv()
            self.assertEqual(r['id'], 2)
            self.assertEqual(r['result']['structuredContent']['width'], 5)
            send({'jsonrpc': '2.0', 'id': 3, 'method': 'tools/list'})
            r = recv()
            self.assertTrue(r['result']['tools'])
            server_json = os.path.join(g.config, 'server.json')
            self.assertTrue(os.path.exists(server_json))
            proc.stdin.close()
            proc.wait(60)
            self.assertEqual(proc.returncode, 0)
            # The GAIMP the shim started is gone again.
            deadline = time.monotonic() + 30
            while os.path.exists(server_json) and time.monotonic() < deadline:
                time.sleep(0.3)
            self.assertFalse(os.path.exists(server_json))
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            g.cleanup()


if __name__ == '__main__':
    unittest.main()
