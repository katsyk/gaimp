# gaimp-mcp: MCP bridge so outside agents can drive GAIMP.
# A persistent Python plug-in (autostarted as extension-gaimp-mcp) plus the
# `gaimp-mcp` stdio shim that MCP clients launch and the `gaimp-assistant`
# helper the AI Assistant dock runs for direct API providers.

gaimp_mcp_plugindir = gimpplugindir / 'plug-ins' / 'gaimp-mcp'

install_data('gaimp-mcp.py',
             install_dir: gaimp_mcp_plugindir,
             install_mode: 'rwxr-xr-x')

install_data(['gaimp_mcp_server.py', 'gaimp_mcp_tools.py', 'gaimp_mcp_png.py'],
             install_dir: gaimp_mcp_plugindir,
             install_mode: 'rw-r--r--')

gaimp_mcp_shim_conf = configuration_data()
gaimp_mcp_shim_conf.set('GIMPDIR', gimpdir)
gaimp_mcp_shim_conf.set('GIMP_APP_VERSION', gimp_app_version)
gaimp_mcp_shim_conf.set('GIMP_CONSOLE', gimpconsole_exe_name)
gaimp_mcp_shim_conf.set('GIMP_VERSION', gimp_version)

gaimp_mcp_shim = configure_file(input: 'gaimp-mcp.in',
                                output: 'gaimp-mcp',
                                configuration: gaimp_mcp_shim_conf,
                                install: true,
                                install_dir: get_option('bindir'),
                                install_mode: 'rwxr-xr-x')

# `gaimp-assistant`: the direct-provider helper the AI Assistant dock runs
# (model loop over provider HTTP APIs, tools through the bridge above).
gaimp_assistant_helper = configure_file(input: 'gaimp-assistant.in',
                                        output: 'gaimp-assistant',
                                        configuration: gaimp_mcp_shim_conf,
                                        install: true,
                                        install_dir: get_option('bindir'),
                                        install_mode: 'rwxr-xr-x')
