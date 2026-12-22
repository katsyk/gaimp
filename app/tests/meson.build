apptests_links = [
  libappconfig,
  libappactions,
  libappdialogs,
  libappdisplay,
  libappgui,
  libappmenus,
  libapppropgui,
  libapptools,
  libappwidgets,
  libgimpbase,
  libgimpcolor,
  libgimpconfig,
  libgimpmath,
  libgimpmodule,
  libgimpthumb,
  libgimpwidgets,
]


libapptestutils_sources = [
  'gimp-app-test-utils.c',
  'gimp-test-session-utils.c',
]

libapptestutils = static_library('apptestutils',
  libapptestutils_sources,
  dependencies: libapp_dep,
  link_with: apptests_links,
)

apptests_links += libapptestutils

# TODO: we need to implement proper GUI unit testing, actually based on
# the real GIMP and simulating pointer clicks or keyboard inputs the
# proper way.
app_tests = [
  'core',
  'gimpidtable',
#'session-2-8-compatibility-multi-window',
#'session-2-8-compatibility-single-window',
#'single-window-mode',
#'tools',
#'ui',
  'xcf',
]

# Prevent parallel builds for the tests
# The tests must not be run in parallel or in a different order as specified

prio = 1000
foreach test_name : app_tests
  test_exe = executable(test_name,
    'test-@0@.c'.format(test_name),
    'tests.c',
    dependencies: [ libapp_dep, appstream ],
    link_with: apptests_links,
  )

  test(test_name,
    test_exe,
    env: [
      'GIMP_TESTING_ABS_TOP_SRCDIR='  + meson.project_source_root(),
      'GIMP_TESTING_ABS_TOP_BUILDDIR='+ meson.project_build_root(),
      'GIMP_TESTING_PLUGINDIRS='      + meson.project_build_root()/'plug-ins'/'common',
      'UI_TEST=yes',
    ],
    suite: 'app',
    timeout: 60,
    is_parallel : false,
    priority: prio,
  )

  prio = prio - 10

endforeach

# GAIMP: parsing and validation of the gaimp-mcp bridge files, on their
# own (no GTK, no core).
test_agent_bridge = executable('test-agent-bridge',
  'test-agent-bridge.c',
  files('../widgets/gimpagentbridge.c'),
  dependencies: [ glib, gio, json_glib ],
  include_directories: [ rootInclude, rootAppInclude ],
  c_args: '-DG_LOG_DOMAIN="Gimp-Tests"',
)

test('agent-bridge',
  test_agent_bridge,
  env: [
    'GAIMP_STRICT_JSON_CORPUS=' + meson.project_source_root() / 'plug-ins'
      / 'gaimp-mcp' / 'tests' / 'strict-json-corpus.json',
  ],
  suite: [ 'app', 'gaimp' ],
  timeout: 60,
)

# GAIMP: "Connect an Agent" config merging and client commands, against
# fixture files under a temporary HOME.
test_agent_connect = executable('test-agent-connect',
  'test-agent-connect.c',
  files('../widgets/gimpagentconnect.c', '../widgets/gimpagentbridge.c'),
  dependencies: [ glib, gio, json_glib ],
  include_directories: [ rootInclude, rootAppInclude ],
  c_args: '-DG_LOG_DOMAIN="Gimp-Tests"',
)

test('agent-connect',
  test_agent_connect,
  env: [
    'GAIMP_CONNECT_FIXTURES=' + meson.current_source_dir() / 'files'
      / 'agent-connect',
  ],
  suite: [ 'app', 'gaimp' ],
  timeout: 60,
)

# GAIMP: the AI Assistant's stream parsers (recorded and documented CLI
# output), command lines, and stopping a run.
test_agent_assistant = executable('test-agent-assistant',
  'test-agent-assistant.c',
  files('../widgets/gimpagentassistantstream.c',
        '../widgets/gimpagentconnect.c', '../widgets/gimpagentbridge.c'),
  dependencies: [ glib, gio, json_glib ],
  include_directories: [ rootInclude, rootAppInclude ],
  c_args: '-DG_LOG_DOMAIN="Gimp-Tests"',
)

test('agent-assistant',
  test_agent_assistant,
  env: [
    'GAIMP_ASSISTANT_FIXTURES=' + meson.current_source_dir() / 'files'
      / 'agent-assistant',
  ],
  suite: [ 'app', 'gaimp' ],
  timeout: 60,
)

## Newer Tests using GIMP directly ##

if not meson.can_run_host_binaries()
  warning('XCF loading unit testing disabled in cross-building or similar environments.')
  subdir_done()
endif

tests = [
  {
    'name': 'save-and-export',
  }
]

test_env=gimp_run_env
test_env.set('GIMP_TESTING_ABS_TOP_SRCDIR', meson.project_source_root())
test_env.set('GIMP_TESTING_ABS_TOP_BUILDDIR', meson.project_build_root())
test_env.append('GIMP_TESTING_PLUG_INS', 'common/file-png', separator: ':')

run_python_test = find_program(meson.project_source_root() / 'libgimp/tests/libgimp-run-python-test.py')
foreach testinfo : tests
  test_name = testinfo['name']
  basename = 'test-' + testinfo['name']

  py_test  = meson.current_source_dir() / basename + '.py'
  if testinfo.has_key('input')
    test(test_name, run_python_test,
         args: [ gimp_exe.full_path(), py_test, testinfo['input']],
         env: test_env,
         suite: ['app'],
         timeout: 90)
  else
    test(test_name, run_python_test,
         args: [ gimp_exe.full_path(), py_test ],
         env: test_env,
         suite: ['app'],
         timeout: 90)
  endif
endforeach
