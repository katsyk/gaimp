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

"""Run the gaimp-mcp test suite (stdlib unittest only)."""

import os
import sys
import unittest

sys.dont_write_bytecode = True

here = os.path.dirname(os.path.abspath(__file__))
suite = unittest.defaultTestLoader.discover(here, pattern='test_*.py', top_level_dir=here)
result = unittest.TextTestRunner(verbosity=2).run(suite)
# A skipped security test is a test that did not run: under meson (and so
# in CI) every test must run.  Set GAIMP_MCP_TEST_ALLOW_SKIPS=1 to accept
# skips, e.g. on a machine without a usable GAIMP build.
if result.skipped and not os.environ.get('GAIMP_MCP_TEST_ALLOW_SKIPS'):
    for test, reason in result.skipped:
        sys.stderr.write('SKIPPED (not allowed): %s: %s\n' % (test.id(), reason))
    sys.stderr.write('%d test(s) skipped; set GAIMP_MCP_TEST_ALLOW_SKIPS=1 to allow\n'
                     % len(result.skipped))
    sys.exit(1)
sys.exit(0 if result.wasSuccessful() else 1)
