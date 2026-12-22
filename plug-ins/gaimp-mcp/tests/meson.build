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

# gaimp-mcp tests: pure unit tests of the protocol layer, plus end-to-end
# tests against a headless in-build GAIMP (skipped if it cannot run here).

if not meson.can_run_host_binaries() or not have_gobject_introspection
  warning('gaimp-mcp tests disabled in cross-building or without introspection.')
  subdir_done()
endif

test('gaimp-mcp',
     python,
     args: [ meson.current_source_dir() / 'run_tests.py' ],
     env: gimp_run_env,
     depends: gimp_exe_depends,
     suite: [ 'gaimp-mcp', 'python3' ],
     is_parallel: false,
     timeout: 600)
