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
