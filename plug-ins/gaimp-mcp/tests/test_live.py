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
        # At "edit" new files may only go to export_dirs or the folder an
        # image was opened from.
        cls.out = os.path.realpath(tempfile.mkdtemp(prefix='gaimp-mcp-out-'))
        cls.g = H.GaimpInstance(settings={'permission': 'edit', 'export_dirs': [cls.out]})
        try:
            cls.g.start()
        except Exception:
            sys.stderr.write(cls.g.log_tail())
            cls.g.cleanup()
            raise
        cls.init = cls.g.initialize()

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

        # render_view must not touch the undo history or dirtiness.  There
        # is no PDB/libgimp call that reads the undo depth, so the undo
        # state is checked by behaviour: after several render_views,
        #  * the dirty flag is unchanged,
        #  * ONE undo still reverts the fill (a render_view undo step would
        #    have been undone instead, leaving the red), and
        #  * a render_view between undo and redo keeps the redo stack (a
        #    pushed undo step would have cleared it).
        before = g.call_ok('image_info', {'image_id': image_id})
        H.decode_image_content(g.call('render_view', {'image_id': image_id, 'max_size': 16}))
        H.decode_image_content(g.call('render_view', {'image_id': image_id,
                                                      'layer_id': before['layers'][0]['id']}))
        after = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(before['dirty'], after['dirty'])
        self.assertEqual(before['layers'], after['layers'])

        # One undo reverts the whole fill.
        g.call_ok('undo', {'image_id': image_id})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertTrue(is_white(rgb(view, 20, 20)), rgb(view, 20, 20))
        # ... and the selection is still there (the select was its own step).
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(info['selection'], {'x': 10, 'y': 10, 'width': 20, 'height': 20})
        # The render_view above ran between undo and redo; redo still works.
        g.call_ok('redo', {'image_id': image_id})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertTrue(is_red(rgb(view, 20, 20)))
        # The history is exactly select, fill: two undos remove the
        # selection too (an extra step from render_view would be undone
        # instead), and two redos bring both back.
        g.call_ok('undo', {'image_id': image_id})
        H.decode_image_content(g.call('render_view', {'image_id': image_id, 'max_size': 16}))
        g.call_ok('undo', {'image_id': image_id})
        self.assertIsNone(g.call_ok('image_info', {'image_id': image_id})['selection'])
        g.call_ok('redo', {'image_id': image_id})
        g.call_ok('redo', {'image_id': image_id})
        info = g.call_ok('image_info', {'image_id': image_id})
        self.assertEqual(info['selection'], {'x': 10, 'y': 10, 'width': 20, 'height': 20})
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

    def test_11_undo_step_runs_under_agent_label_and_is_logged(self):
        # GAIMP core names an undo group after the label of the procedure
        # the plug-in is running (app/plug-in/gimpplugin.c,
        # gimp_plug_in_get_undo_desc).  No PDB or libgimp API reads undo
        # labels back, so this test checks what can be observed: the call
        # went through the labelled temporary procedure (recorded by the
        # bridge in the activity log).  LiveFullAndBindTests checks that
        # procedure's label.  The label in the Undo History dialog itself is
        # not checked automatically.
        image_id = self.new_image(16, 16)
        self.g.call_ok('select_all', {'image_id': image_id})
        self.g.call_ok('fill_selection', {'image_id': image_id, 'color': '#00ff00'})
        log = os.path.join(self.g.config, 'activity.jsonl')
        with open(log) as f:
            records = [json.loads(line) for line in f if line.strip()]
        fills = [r for r in records if r.get('tool') == 'fill_selection']
        self.assertTrue(fills)
        last = fills[-1]
        self.assertTrue(last['ok'])
        self.assertEqual(last['undo_step'], 'Agent: fill_selection')
        self.assertEqual(last['client'].split('/')[0], 'gaimp-mcp-tests')
        self.assertIn('duration_ms', last)
        sel = [r for r in records if r.get('tool') == 'select_all'][-1]
        self.assertEqual(sel['undo_step'], 'Agent: select_all')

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

    def test_16_colours_are_srgb(self):
        # "#ff6600" must store the pixel (255, 102, 0).  Read as linear
        # light (Gegl.Color.set_rgba), 0x66 = 0.4 became sRGB 0.665, i.e.
        # about #ffaa00.  Pure red/white/blue, as used above, can't tell.
        g = self.g
        image_id = self.new_image(40, 10)
        layer_id = g.call_ok('image_info', {'image_id': image_id})['layers'][0]['id']
        fills = [(0, '#ff6600'), (10, {'r': 255, 'g': 102, 'b': 0}),
                 (20, {'r': 1, 'g': 0.4, 'b': 0}), (30, 'rgb(255, 102, 0)')]
        returned = []
        for x, colour in fills:
            g.call_ok('select_rect', {'image_id': image_id, 'x': x, 'y': 0,
                                      'width': 10, 'height': 10})
            res = g.call_ok('fill_selection', {'image_id': image_id, 'color': colour})
            returned.append(res['color']['hex'])
        g.call_ok('select_none', {'image_id': image_id})

        def near(p, want=(255, 102, 0)):
            return all(abs(a - b) <= 1 for a, b in zip(p, want))

        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        for x, colour in fills:
            self.assertTrue(near(rgb(view, x + 5, 5)), (colour, rgb(view, x + 5, 5)))
        # The colour the tool reports back is sRGB too.
        self.assertEqual(returned, ['#ff6600ff'] * len(fills))
        # The colour pdb_call returns is sRGB too.
        res = g.call_ok('pdb_call', {'name': 'gimp-drawable-get-pixel',
                                     'args': {'drawable': layer_id, 'x-coord': 5, 'y-coord': 5}})
        (pixel,) = res['values'].values()
        self.assertEqual(pixel['hex'][:7], '#ff6600', pixel)
        self.assertAlmostEqual(pixel['g'], 0.4, places=2)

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
        # (Context settings last for one call only -- see test_28 -- so the
        # fill uses whatever foreground the fresh context starts with.)
        res = g.call_ok('pdb_call', {'name': 'gimp-context-set-foreground', 'args': {'foreground': '#00ff00'}})
        self.assertEqual(res['status'], 'success')
        res = g.call_ok('pdb_call', {'name': 'gimp-context-get-foreground'})
        fg = res['values']['foreground']['hex'][:7].lower()
        self.assertNotEqual(fg, '#00ff00')
        g.call_ok('pdb_call', {'name': 'gimp-drawable-edit-fill',
                               'args': {'drawable': layer_id, 'fill-type': 'foreground'}})
        view = H.decode_image_content(g.call('render_view', {'image_id': image_id}))
        self.assertEqual(rgb(view, 5, 5), tuple(int(fg[i:i + 2], 16) for i in (1, 3, 5)))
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

    def test_23_edit_write_confinement(self):
        # At "edit" every write -- new files too -- must land in export_dirs
        # or the folder the image was originally opened from.
        g = self.g
        image_id = self.new_image(8, 8)
        other = os.path.realpath(tempfile.mkdtemp(prefix='gaimp-mcp-other-'))
        try:
            # A new file outside the allowed folders: refused.
            target = os.path.join(other, 'new.png')
            res = g.call('export_image', {'image_id': image_id, 'path': target})
            self.assertTrue(res['isError'])
            self.assertIn('export_dirs', H._text(res))
            self.assertFalse(os.path.exists(target))
            # An existing one, even with overwrite: refused.
            keep = os.path.join(other, 'x.png')
            with open(keep, 'wb') as f:
                f.write(b'keep')
            res = g.call('export_image', {'image_id': image_id, 'path': keep, 'overwrite': True})
            self.assertTrue(res['isError'])
            with open(keep, 'rb') as f:
                self.assertEqual(f.read(), b'keep')
            # export_dirs is fine.
            first = os.path.join(self.out, 'first.png')
            g.call_ok('export_image', {'image_id': image_id, 'path': first})
            # At "edit" the agent cannot open an image from "other" (outside
            # export_dirs/open_dirs), so it cannot earn a folder there either.
            # Human-opened images are covered by LiveOriginTests.
            src = os.path.join(other, 'src.png')
            shutil.copy(first, src)
            res = g.call('open_image', {'path': src})
            self.assertTrue(res['isError'])
            self.assertIn('open_dirs', H._text(res))
            res = g.call('export_image', {'image_id': image_id,
                                          'path': os.path.join(other, 'out2.png')})
            self.assertTrue(res['isError'])

            # gimp-image-set-file cannot redefine "the image's folder".
            res = g.call('pdb_call', {'name': 'gimp-image-set-file',
                                      'args': {'image': image_id,
                                               'file': os.path.join(other, 'x.xcf')}})
            self.assertTrue(res['isError'])
            self.assertIn('full', H._text(res))
            res = g.call('export_image', {'image_id': image_id,
                                          'path': os.path.join(other, 'out3.png')})
            self.assertTrue(res['isError'])

            # Symbolic links: a symlinked final component is refused, and a
            # symlinked folder is resolved before the folder check.
            link = os.path.join(self.out, 'link.png')
            os.symlink(keep, link)
            res = g.call('export_image', {'image_id': image_id, 'path': link, 'overwrite': True})
            self.assertTrue(res['isError'])
            self.assertIn('symbolic link', H._text(res))
            with open(keep, 'rb') as f:
                self.assertEqual(f.read(), b'keep')
            linkdir = os.path.join(self.out, 'linkdir')
            os.symlink(other, linkdir)
            res = g.call('export_image', {'image_id': image_id,
                                          'path': os.path.join(linkdir, 'via-link.png')})
            self.assertTrue(res['isError'])
            self.assertFalse(os.path.exists(os.path.join(other, 'via-link.png')))

            # Relative paths are refused.
            res = g.call('export_image', {'image_id': image_id, 'path': 'relative.png'})
            self.assertTrue(res['isError'])
        finally:
            shutil.rmtree(other, ignore_errors=True)

    def test_24_no_writes_into_config_dir(self):
        # Regression for the edit -> full escalation found in review: at
        # "edit", pdb_call(file-raw-export) wrote settings.json into the
        # bridge's config folder (new file, or overwrite after
        # gimp-image-set-file put the image "in" that folder).
        g = self.g
        image_id = self.new_image(7, 1)
        settings = os.path.join(g.config, 'settings.json')
        with open(settings, 'rb') as f:
            original = f.read()
        new_target = os.path.join(g.config, 'evil.json')
        for target, overwrite in ((new_target, False), (settings, True),
                                  (os.path.join(g.gimpdir, 'gimprc'), True)):
            res = g.call('pdb_call', {'name': 'file-raw-export',
                                      'args': {'image': image_id, 'file': target},
                                      'overwrite': overwrite})
            self.assertTrue(res['isError'], H._text(res))
            res = g.call('export_image', {'image_id': image_id, 'path': target,
                                          'overwrite': overwrite})
            self.assertTrue(res['isError'], H._text(res))
            self.assertIn('configuration folder', H._text(res))
        self.assertFalse(os.path.exists(new_target))
        with open(settings, 'rb') as f:
            self.assertEqual(f.read(), original)
        res = g.call('pdb_call', {'name': 'gimp-image-set-file',
                                  'args': {'image': image_id,
                                           'file': os.path.join(g.config, 'x.xcf')}})
        self.assertTrue(res['isError'])

    def test_25_settings_not_hot_reloaded(self):
        # Regression: a settings.json rewritten while GAIMP runs used to be
        # reloaded on the next call, so {"permission": "full"} enabled
        # run_python with no restart.
        g = self.g
        path = os.path.join(g.config, 'settings.json')
        with open(path, 'rb') as f:
            original = f.read()
        try:
            time.sleep(1.1)
            with open(path, 'w') as f:
                json.dump({'permission': 'full', 'allow_remote': True}, f)
            names = {t['name'] for t in g.rpc('tools/list').json()['result']['tools']}
            self.assertNotIn('run_python', names)
            res = g.call('run_python', {'code': 'result = 1'})
            self.assertTrue(res['isError'])
            self.assertIn('full', H._text(res))
        finally:
            with open(path, 'wb') as f:
                f.write(original)

    def test_26_pdb_call_category_rule(self):
        g = self.g
        # pdb_describe reports the level a procedure needs.
        self.assertEqual(g.call_ok('pdb_describe', {'name': 'gimp-image-get-width'})['min_level'],
                         'read-only')
        self.assertEqual(g.call_ok('pdb_describe', {'name': 'gimp-drawable-edit-fill'})['min_level'],
                         'edit')
        for name in ('gimp-file-save', 'gimp-gimprc-set', 'gimp-image-set-file',
                     'gimp-image-undo-disable', 'gimp-image-clean-all'):
            self.assertEqual(g.call_ok('pdb_describe', {'name': name})['min_level'], 'full', name)
            res = g.call('pdb_call', {'name': name, 'args': {}})
            self.assertTrue(res['isError'], name)
            self.assertIn('permission denied', H._text(res), name)
        # Plug-in procedures (file formats, Script-Fu, filters) need full.
        found = g.call_ok('pdb_search', {'query': 'file-png-export'})['procedures']
        if found:
            self.assertEqual(g.call_ok('pdb_describe', {'name': 'file-png-export'})['min_level'],
                             'full')
        # A filter through the PDB must be a listed image filter.
        image_id = self.new_image(4, 4)
        layer = g.call_ok('image_info', {'image_id': image_id})['layers'][0]['id']
        res = g.call('pdb_call', {'name': 'gimp-drawable-filter-new',
                                  'args': {'drawable': layer, 'operation-name': 'gegl:save',
                                           'name': 'x'}})
        self.assertTrue(res['isError'], H._text(res))

    def test_27_string_path_plugin_needs_full(self):
        # Script-Fu exporters take a folder and a file name (SF-DIRNAME,
        # SF-STRING); at "edit" any plug-in procedure is refused.
        g = self.g
        found = [p['name'] for p in g.call_ok('pdb_search', {'query': 'palette-export-css'})['procedures']]
        if 'gimp-palette-export-css' not in found:
            self.skipTest('Script-Fu palette exporters are not installed here')
        args = [a['name'] for a in g.call_ok('pdb_describe', {'name': 'gimp-palette-export-css'})['arguments']
                if a['name'] != 'run-mode']
        res = g.call('pdb_call', {'name': 'gimp-palette-export-css',
                                  'args': {args[0]: g.config, args[1]: 'x.css'}})
        self.assertTrue(res['isError'])
        self.assertIn('full', H._text(res))
        self.assertFalse(os.path.exists(os.path.join(g.config, 'x.css')))

    # -- HTTP-level security ----------------------------------------------

    def test_28_context_isolated_per_call(self):
        # Every tool call runs on its own pushed PDB context: a context
        # setter in one call must not leak into the next call (nor into the
        # user's tool options).
        g = self.g
        before = g.call_ok('pdb_call', {'name': 'gimp-context-get-brush-size'})['values']['size']
        new = 77.0 if abs(before - 77.0) > 1e-6 else 55.0
        res = g.call_ok('pdb_call', {'name': 'gimp-context-set-brush-size', 'args': {'size': new}})
        self.assertEqual(res['status'], 'success')
        after = g.call_ok('pdb_call', {'name': 'gimp-context-get-brush-size'})['values']['size']
        self.assertAlmostEqual(after, before)
        fg = g.call_ok('pdb_call', {'name': 'gimp-context-get-foreground'})['values']
        g.call_ok('pdb_call', {'name': 'gimp-context-set-foreground', 'args': {'foreground': '#123456'}})
        self.assertEqual(g.call_ok('pdb_call', {'name': 'gimp-context-get-foreground'})['values'], fg)
        # The agent cannot unbalance the stack (pop the bridge's context and
        # then write to the shared one) at "edit".
        for name in ('gimp-context-push', 'gimp-context-pop'):
            res = g.call('pdb_call', {'name': name})
            self.assertTrue(res['isError'], name)
            self.assertIn('full', H._text(res))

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


def _write_png(path, w=6, h=6, color=(0, 0, 255)):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f:
        f.write(png.encode(w, h, 3, bytes(color) * (w * h)))


@unittest.skipUnless(H.available(), 'no GAIMP binary')
class LiveOriginTests(unittest.TestCase):
    """Which folders an image earns at "edit".

    The human's image is passed on the command line, so it is already open
    when the agent first looks.  Only that image earns its folder, and only
    that exact folder (no subfolders).  Images the agent opens earn nothing,
    and at "edit" the agent can only open from export_dirs/open_dirs.
    """

    @classmethod
    def setUpClass(cls):
        cls.root = os.path.realpath(tempfile.mkdtemp(prefix='gaimp-mcp-origin-'))
        cls.out = os.path.join(cls.root, 'out')
        cls.victim = os.path.join(cls.root, 'victim')
        cls.library = os.path.join(cls.root, 'library')
        os.makedirs(cls.out)
        cls.avatar = os.path.join(cls.victim, 'avatar.png')
        cls.scan = os.path.join(cls.victim, 'deep', 'scan.png')
        cls.lib = os.path.join(cls.library, 'lib.png')
        for p in (cls.avatar, cls.scan, cls.lib):
            _write_png(p)
        with open(cls.scan, 'rb') as f:
            cls.scan_bytes = f.read()
        cls.g = H.GaimpInstance(settings={'permission': 'edit', 'export_dirs': [cls.out],
                                          'open_dirs': [cls.library]},
                                files=[cls.avatar])
        try:
            cls.g.start()
        except Exception:
            sys.stderr.write(cls.g.log_tail())
            cls.g.cleanup()
            raise
        cls.g.initialize()
        cls.human = None
        deadline = time.time() + 30
        while cls.human is None and time.time() < deadline:
            for img in cls.g.call_ok('list_images')['images']:
                info = cls.g.call_ok('image_info', {'image_id': img['id']})
                if os.path.realpath(info.get('file') or info.get('imported_file') or '') == cls.avatar:
                    cls.human = img['id']
            if cls.human is None:
                time.sleep(0.5)

    @classmethod
    def tearDownClass(cls):
        cls.g.cleanup()
        shutil.rmtree(cls.root, ignore_errors=True)

    def test_human_opened_image_writes_next_to_it(self):
        self.assertIsNotNone(self.human, 'command-line image not loaded')
        target = os.path.join(self.victim, 'avatar-edit.png')
        self.g.call_ok('export_image', {'image_id': self.human, 'path': target})
        self.assertTrue(os.path.isfile(target))

    def test_subfolder_of_origin_refused(self):
        self.assertIsNotNone(self.human, 'command-line image not loaded')
        g = self.g
        target = os.path.join(self.victim, 'deep', 'new.png')
        res = g.call('export_image', {'image_id': self.human, 'path': target})
        self.assertTrue(res['isError'])
        self.assertFalse(os.path.exists(target))
        res = g.call('export_image', {'image_id': self.human, 'path': self.scan, 'overwrite': True})
        self.assertTrue(res['isError'])
        with open(self.scan, 'rb') as f:
            self.assertEqual(f.read(), self.scan_bytes)
        # No raw-PDB variant here: at "edit" pdb_call file-png-export is
        # refused for needing "full" before any folder check runs, and at
        # "full" origin folders do not restrict writes at all.

    def test_open_outside_open_dirs_refused(self):
        res = self.g.call('open_image', {'path': self.scan})
        self.assertTrue(res['isError'])
        self.assertIn('open_dirs', H._text(res))
        # gimp-file-load is a file-reading procedure too.
        res = self.g.call('pdb_call', {'name': 'gimp-file-load', 'args': {'file': self.scan}})
        self.assertTrue(res['isError'])

    def test_agent_opened_image_earns_no_folder(self):
        g = self.g
        opened = g.call_ok('open_image', {'path': self.lib})['id']
        target = os.path.join(self.library, 'out.png')
        res = g.call('export_image', {'image_id': opened, 'path': target})
        self.assertTrue(res['isError'])
        self.assertFalse(os.path.exists(target))
        res = g.call('export_image', {'image_id': opened, 'path': self.lib, 'overwrite': True})
        self.assertTrue(res['isError'])
        g.call_ok('export_image', {'image_id': opened, 'path': os.path.join(self.out, 'lib.png')})


@unittest.skipUnless(H.available(), 'no GAIMP binary')
class LiveFullAndBindTests(unittest.TestCase):
    """permission: full, plus a non-loopback bind request without opt-in."""

    @classmethod
    def setUpClass(cls):
        cls.g = H.GaimpInstance(settings={'permission': 'full', 'bind': '0.0.0.0',
                                           'call_timeout': 5})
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

    def test_config_dir_protected_at_full(self):
        g = self.g
        image_id = g.call_ok('new_image', {'width': 3, 'height': 3})['id']
        settings = os.path.join(g.config, 'settings.json')
        with open(settings, 'rb') as f:
            original = f.read()
        for target in (os.path.join(g.config, 'evil.json'), settings,
                       os.path.join(g.gimpdir, 'gimprc')):
            for tool, args in (('pdb_call', {'name': 'file-raw-export',
                                             'args': {'image': image_id, 'file': target},
                                             'overwrite': True}),
                               ('export_image', {'image_id': image_id, 'path': target,
                                                 'overwrite': True})):
                res = g.call(tool, args)
                self.assertTrue(res['isError'], (tool, target))
                self.assertIn('configuration folder', H._text(res), (tool, target))
        self.assertFalse(os.path.exists(os.path.join(g.config, 'evil.json')))
        with open(settings, 'rb') as f:
            self.assertEqual(f.read(), original)
        # Via a symlinked folder that points into the config folder.
        other = tempfile.mkdtemp(prefix='gaimp-mcp-full-')
        try:
            os.symlink(g.config, os.path.join(other, 'cfg'))
            res = g.call('export_image', {'image_id': image_id,
                                          'path': os.path.join(other, 'cfg', 'evil2.json')})
            self.assertTrue(res['isError'])
            self.assertFalse(os.path.exists(os.path.join(g.config, 'evil2.json')))
            # Input files there are not readable either (the token lives there).
            res = g.call('pdb_call', {'name': 'gimp-file-load',
                                      'args': {'file': os.path.join(g.config, 'token')}})
            self.assertTrue(res['isError'])
            self.assertIn('configuration folder', H._text(res))
            res = g.call('open_image', {'path': os.path.join(g.config, 'token')})
            self.assertTrue(res['isError'])
            self.assertIn('configuration folder', H._text(res))
        finally:
            shutil.rmtree(other, ignore_errors=True)

    def test_palette_export_into_config_refused(self):
        g = self.g
        found = [p['name'] for p in g.call_ok('pdb_search', {'query': 'palette-export-css'})['procedures']]
        if 'gimp-palette-export-css' not in found:
            self.skipTest('Script-Fu palette exporters are not installed here')
        args = [a['name'] for a in g.call_ok('pdb_describe', {'name': 'gimp-palette-export-css'})['arguments']
                if a['name'] != 'run-mode']
        before = set(os.listdir(g.config))
        res = g.call('pdb_call', {'name': 'gimp-palette-export-css',
                                  'args': {args[0]: g.config, args[1]: 'x.css'}})
        self.assertTrue(res['isError'], H._text(res))
        self.assertIn('configuration folder', H._text(res))
        self.assertEqual(set(os.listdir(g.config)) - before, set())

    def test_raw_export_pal_sidecar_checked(self):
        g = self.g
        if not g.call_ok('pdb_search', {'query': 'file-raw-export'})['procedures']:
            self.skipTest('file-raw-data is not available')
        image_id = g.call_ok('new_image', {'width': 4, 'height': 4})['id']
        g.call_ok('pdb_call', {'name': 'gimp-image-convert-indexed',
                               'args': {'image': image_id, 'dither-type': 'none',
                                        'palette-type': 'generate', 'num-cols': 4,
                                        'alpha-dither': False, 'remove-unused': True,
                                        'palette': ''}})
        other = tempfile.mkdtemp(prefix='gaimp-mcp-full-')
        try:
            target = os.path.join(other, 'x.data')
            with open(target + '.pal', 'wb') as f:
                f.write(b'keep')
            res = g.call('pdb_call', {'name': 'file-raw-export',
                                      'args': {'image': image_id, 'file': target}})
            self.assertTrue(res['isError'], H._text(res))
            self.assertIn('.pal', H._text(res))
            self.assertFalse(os.path.exists(target))
            with open(target + '.pal', 'rb') as f:
                self.assertEqual(f.read(), b'keep')
            os.unlink(target + '.pal')
            os.symlink(os.path.join(other, 'victim'), target + '.pal')
            res = g.call('pdb_call', {'name': 'file-raw-export',
                                      'args': {'image': image_id, 'file': target},
                                      'overwrite': True})
            self.assertTrue(res['isError'], H._text(res))
            self.assertFalse(os.path.exists(os.path.join(other, 'victim')))
        finally:
            shutil.rmtree(other, ignore_errors=True)

    def test_undo_proc_label(self):
        # The label core uses for the undo group (see test_11).
        res = self.g.call_ok('run_python', {'code': (
            "p = Gimp.get_pdb().lookup_procedure('gaimp-mcp-agent-fill-selection')\n"
            "result = p.get_menu_label() if p else None")})
        self.assertEqual(res['result'], 'Agent: fill__selection')

    def test_zz_timeout_then_busy(self):
        g = self.g
        t0 = time.monotonic()
        res = g.call('run_python', {'code': 'import time\ntime.sleep(9)\nresult = 1'})
        self.assertTrue(res['isError'])
        self.assertIn('timed out', H._text(res))
        self.assertLess(time.monotonic() - t0, 8.5)
        res = g.call('list_images')
        self.assertTrue(res['isError'])
        self.assertIn('busy', H._text(res))
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            res = g.call('list_images')
            if not res['isError']:
                break
            time.sleep(0.5)
        self.assertFalse(res['isError'], H._text(res))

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
    def _wait_disabled(self, g):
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

    def test_env_disable(self):
        g = H.GaimpInstance(env={'GAIMP_MCP_DISABLE': '1'})
        try:
            self._wait_disabled(g)
        finally:
            g.cleanup()

    def test_unusable_settings_fail_closed(self):
        # Review B1: a settings.json the bridge cannot use (here: not
        # UTF-8, as a non-UTF-8 folder name made it) used to start the
        # bridge with the defaults, enabled at "edit".
        g = H.GaimpInstance()
        try:
            with open(os.path.join(g.config, 'settings.json'), 'wb') as f:
                f.write(b'{"enabled": false, "export_dirs": ["/tmp/\xe9l\xe8ve"]}')
            self._wait_disabled(g)
            self.assertIn('stays OFF', g.log_tail())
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
        with open(g.log_path, 'wb') as log:
            proc = subprocess.Popen([sys.executable, H.shim_path()], env=env, cwd=g.tmp,
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=log)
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

    def _start_shim(self, g):
        env = dict(g.env)
        env['GAIMP_MCP_GAIMP'] = g.binary
        env['GAIMP_MCP_START_TIMEOUT'] = str(int(H.START_TIMEOUT))
        with open(g.log_path, 'ab') as log:
            return subprocess.Popen([sys.executable, H.shim_path()], env=env, cwd=g.tmp,
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=log)

    def _talk(self, proc, msg):
        proc.stdin.write((json.dumps(msg) + '\n').encode())
        proc.stdin.flush()
        if 'id' not in msg:
            return None
        line = proc.stdout.readline()
        self.assertTrue(line, 'shim closed stdout')
        return json.loads(line)

    def _init(self, proc):
        r = self._talk(proc, {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
                              'params': {'protocolVersion': '2025-06-18', 'capabilities': {},
                                         'clientInfo': {'name': 'shim-test', 'version': '1'}}})
        self.assertIn('result', r, r)
        self._talk(proc, {'jsonrpc': '2.0', 'method': 'notifications/initialized'})

    @staticmethod
    def _alive(pid):
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        # A zombie still answers kill(0); check /proc where available.
        try:
            with open('/proc/%d/stat' % pid) as f:
                return f.read().split(') ', 1)[1][0] != 'Z'
        except OSError:
            return True

    def test_shim_sigkill_does_not_orphan_gaimp(self):
        g = H.GaimpInstance()
        proc = self._start_shim(g)
        pid = None
        try:
            self._init(proc)
            with open(os.path.join(g.config, 'shim-launched.json')) as f:
                pid = json.load(f)['pid']
            self.assertTrue(self._alive(pid))
            proc.kill()
            proc.wait()
            deadline = time.monotonic() + 40
            while self._alive(pid) and time.monotonic() < deadline:
                time.sleep(0.3)
            self.assertFalse(self._alive(pid), 'GAIMP %d outlived its SIGKILLed shim' % pid)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            if pid and self._alive(pid):
                os.kill(pid, signal.SIGKILL)
            g.cleanup()

    def test_two_shims_share_one_gaimp(self):
        g = H.GaimpInstance()
        a = self._start_shim(g)
        b = self._start_shim(g)
        try:
            self._init(a)
            self._init(b)
            with open(os.path.join(g.config, 'shim-launched.json')) as f:
                pid = json.load(f)['pid']
            ra = self._talk(a, {'jsonrpc': '2.0', 'id': 2, 'method': 'tools/call',
                                'params': {'name': 'new_image', 'arguments': {'width': 3, 'height': 3}}})
            self.assertIn('result', ra)
            # Only one GAIMP: both see the same image list.
            rb = self._talk(b, {'jsonrpc': '2.0', 'id': 2, 'method': 'tools/call',
                                'params': {'name': 'list_images', 'arguments': {}}})
            ids = [i['id'] for i in rb['result']['structuredContent']['images']]
            self.assertIn(ra['result']['structuredContent']['id'], ids)
            # Closing the first shim keeps the shared GAIMP for the second.
            a.stdin.close()
            a.wait(60)
            time.sleep(2)
            self.assertTrue(self._alive(pid))
            rb = self._talk(b, {'jsonrpc': '2.0', 'id': 3, 'method': 'tools/list'})
            self.assertTrue(rb['result']['tools'])
            b.stdin.close()
            b.wait(60)
            deadline = time.monotonic() + 40
            while self._alive(pid) and time.monotonic() < deadline:
                time.sleep(0.3)
            self.assertFalse(self._alive(pid))
        finally:
            for p in (a, b):
                if p.poll() is None:
                    p.kill()
                    p.wait()
            g.cleanup()

    def test_shim_survives_bridge_restart(self):
        # A restarted bridge forgets the session: the shim must map the
        # id:null 404 error to the request and re-initialize transparently.
        g = H.GaimpInstance()
        g.start()
        proc = self._start_shim(g)
        try:
            self._init(proc)
            r = self._talk(proc, {'jsonrpc': '2.0', 'id': 2, 'method': 'tools/list'})
            self.assertTrue(r['result']['tools'])
            g.stop()
            g.start()
            r = self._talk(proc, {'jsonrpc': '2.0', 'id': 3, 'method': 'tools/list'})
            self.assertEqual(r['id'], 3)
            self.assertIn('result', r, r)
            self.assertTrue(r['result']['tools'])
        finally:
            if proc.poll() is None:
                proc.stdin.close()
                try:
                    proc.wait(30)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            g.cleanup()


if __name__ == '__main__':
    unittest.main()
