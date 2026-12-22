#!/usr/bin/env python3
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

"""Unit tests of gaimp_mcp_tools.Backend.call_tool with a fake Gimp module.

They pin down how a call is wrapped in its own PDB context, so they need
neither GAIMP nor the real Gimp module and always run.
"""

import importlib.util
import io
import os
import sys
import types
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import gaimp_mcp_server as srv       # noqa: E402


def load_tools_with_fake_gi():
    """Import gaimp_mcp_tools under a private name against a fake gi, so
    nothing leaks into sys.modules for the other tests."""
    gimp = mock.MagicMock(name='Gimp')
    glib = mock.MagicMock(name='GLib')
    glib.Error = type('Error', (Exception,), {'message': ''})
    repo = types.ModuleType('gi.repository')
    repo.Gimp = gimp
    repo.Gegl = mock.MagicMock(name='Gegl')
    repo.GObject = mock.MagicMock(name='GObject')
    repo.GLib = glib
    repo.Gio = mock.MagicMock(name='Gio')
    gi = types.ModuleType('gi')
    gi.require_version = lambda *a: None
    gi.repository = repo
    path = os.path.join(os.path.dirname(HERE), 'gaimp_mcp_tools.py')
    with mock.patch.dict(sys.modules, {'gi': gi, 'gi.repository': repo}):
        spec = importlib.util.spec_from_file_location('gaimp_mcp_tools_fakegi', path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
    return mod, gimp


class InlineRunner:
    def run(self, work, timeout):
        return work()


class CallContextTests(unittest.TestCase):

    def setUp(self):
        self.tools, self.gimp = load_tools_with_fake_gi()
        self.events = []
        self.pushed = False

        def push():
            self.events.append('push')
            self.pushed = True
            return self.push_result

        def pop():
            self.events.append('pop')
            self.pushed = False
            if self.pop_raises:
                raise RuntimeError('pop failed')
            return True

        def get_images():
            self.events.append('note(pushed=%s)' % self.pushed)
            return []

        self.push_result = True
        self.pop_raises = False
        self.gimp.context_push.side_effect = push
        self.gimp.context_pop.side_effect = pop
        self.gimp.get_images.side_effect = get_images

        backend = self.tools.Backend.__new__(self.tools.Backend)
        backend.plugin = None
        backend.runner = InlineRunner()
        backend.tools = {}
        backend.origin_dirs = {}
        self.ran = []

        def handler(args, ctx):
            self.events.append('handler')
            self.ran.append(args)
            return {'ok': True}

        backend.tools['probe'] = self.tools.Tool('probe', 'Probe', 'test tool', {},
                                                 handler, level='read-only')
        self.backend = backend
        self.settings = {'permission': 'edit', 'call_timeout': 5}

    def test_failed_push_refuses_the_call(self):
        self.push_result = False
        with self.assertRaises(srv.ToolError) as cm:
            self.backend.call_tool('probe', {}, self.settings)
        self.assertIn('own PDB context', str(cm.exception))
        self.assertEqual(self.ran, [], 'handler must not run on the shared context')
        self.assertNotIn('pop', self.events, 'nothing pushed, so nothing to pop')

    def test_images_noted_before_pop(self):
        self.backend.call_tool('probe', {}, self.settings)
        self.assertEqual(self.events, ['note(pushed=False)', 'push', 'handler',
                                       'note(pushed=True)', 'pop'])

    def test_images_noted_even_if_pop_fails(self):
        self.pop_raises = True
        with self.assertRaises(RuntimeError):
            self.backend.call_tool('probe', {}, self.settings)
        self.assertIn('note(pushed=True)', self.events)

    def test_pop_runs_even_if_noting_fails(self):
        # Behaviour test (not a regression test for a past bug): a
        # failure while noting images must still pop the context.
        def handler(args, ctx):
            self.events.append('handler')
            self.gimp.get_images.side_effect = RuntimeError('list failed')
            return {}
        self.backend.tools['probe'].handler = handler
        with self.assertRaises(RuntimeError):
            self.backend.call_tool('probe', {}, self.settings)
        self.assertEqual(self.events[-1], 'pop')

    def test_handler_error_wins_over_noting_error(self):
        def handler(args, ctx):
            self.events.append('handler')
            self.gimp.get_images.side_effect = RuntimeError('list failed')
            raise srv.ToolError('handler failed')
        self.backend.tools['probe'].handler = handler
        err = io.StringIO()
        with mock.patch.object(sys, 'stderr', err):
            with self.assertRaises(srv.ToolError) as cm:
                self.backend.call_tool('probe', {}, self.settings)
        self.assertIn('handler failed', str(cm.exception))
        self.assertIn('noting images also failed', err.getvalue())
        self.assertEqual(self.events[-1], 'pop')


class ColourConventionTests(unittest.TestCase):
    """Colours are sRGB-encoded both ways.  Gegl.Color.set_rgba() and
    get_rgba() are linear light, which turned "#ff6600" into about
    "#ffaa00"; the bridge must use the *_with_space() variants."""

    def setUp(self):
        self.tools, _ = load_tools_with_fake_gi()
        # A fresh fake colour per Gegl.Color.new() call.
        self.tools.Gegl.Color.new.side_effect = lambda *a: mock.MagicMock(name='color')

    def _parsed(self, value):
        color = self.tools.parse_color(value)
        color.set_rgba.assert_not_called()
        color.set_rgba_with_space.assert_called_once()
        args = color.set_rgba_with_space.call_args[0]
        self.assertIsNone(args[4])                  # no space = sRGB
        return tuple(round(c, 6) for c in args[:4])

    def test_hex_is_srgb(self):
        self.assertEqual(self._parsed('#ff6600'), (1.0, 0.4, 0.0, 1.0))
        self.assertEqual(self._parsed('ff660080'), (1.0, 0.4, 0.0, round(128 / 255, 6)))

    def test_components_are_srgb(self):
        self.assertEqual(self._parsed({'r': 255, 'g': 102, 'b': 0}), (1.0, 0.4, 0.0, 1.0))
        self.assertEqual(self._parsed({'r': 1, 'g': 0.4, 'b': 0, 'a': 0.5}), (1.0, 0.4, 0.0, 0.5))

    def test_color_out_is_srgb(self):
        color = mock.MagicMock(name='color')
        color.get_rgba_with_space.return_value = (1.0, 0.4, 0.0, 1.0)
        out = self.tools.color_out(color)
        color.get_rgba.assert_not_called()
        color.get_rgba_with_space.assert_called_once_with(None)
        self.assertEqual(out['hex'], '#ff6600ff')
        self.assertEqual((out['r'], out['g'], out['b'], out['a']), (1.0, 0.4, 0.0, 1.0))


if __name__ == '__main__':
    unittest.main()
