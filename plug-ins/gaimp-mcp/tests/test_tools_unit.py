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
        def handler(args, ctx):
            self.events.append('handler')
            self.gimp.get_images.side_effect = RuntimeError('list failed')
            return {}
        self.backend.tools['probe'].handler = handler
        with self.assertRaises(RuntimeError):
            self.backend.call_tool('probe', {}, self.settings)
        self.assertEqual(self.events[-1], 'pop')


if __name__ == '__main__':
    unittest.main()
