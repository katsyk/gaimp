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

"""gaimp-mcp: Model Context Protocol bridge so outside agents can drive GAIMP.

This is a persistent extension: GAIMP runs it at startup, it serves MCP
over Streamable HTTP on 127.0.0.1 and executes tool calls on its own
main loop.  See devel-docs/agents/mcp.md.
"""

import os
import sys

import gi
gi.require_version('Gimp', '3.0')
from gi.repository import Gimp
from gi.repository import GLib

import gaimp_mcp_server
import gaimp_mcp_tools

EXTENSION_PROC = 'extension-gaimp-mcp'


def _undo_proc_name(tool):
    return gaimp_mcp_tools.TEMP_PROC_PREFIX + 'agent-' + tool.replace('_', '-')


class GaimpMcp(Gimp.PlugIn):

    def __init__(self):
        super().__init__()
        self.server = None
        self.loop = None
        self._pending = None
        self._undo_procs = {}
        # Undo label of the last run_undo_step ("Agent: <tool>"), or None
        # when it fell back to an unlabelled group.  Read by the backend
        # for the activity log.
        self.last_undo_label = None

    # GimpPlugIn virtual methods -----------------------------------------

    def do_set_i18n(self, procname):
        # No translations shipped yet; skip the catalog lookup (and its log noise).
        return False, None, None

    def do_query_procedures(self):
        return [EXTENSION_PROC]

    def do_create_procedure(self, name):
        if name != EXTENSION_PROC:
            return None
        procedure = Gimp.Procedure.new(self, name, Gimp.PDBProcType.PERSISTENT,
                                       self.run_extension, None)
        procedure.set_documentation('MCP bridge for AI agents',
                                    'Serves the Model Context Protocol on a loopback '
                                    'port so that coding agents can drive GAIMP. '
                                    'Set GAIMP_MCP_DISABLE=1 or "enabled": false in '
                                    'gaimp-mcp/settings.json to turn it off.',
                                    name)
        procedure.set_attribution('The GAIMP authors', 'The GAIMP authors', '2026')
        return procedure

    def do_quit(self):
        # libgimp calls exit() right after this, so atexit handlers never run.
        if self.server is not None:
            self.server.stop()
            self.server = None

    # extension ----------------------------------------------------------

    def run_extension(self, procedure, config, run_data):
        disabled = os.environ.get('GAIMP_MCP_DISABLE', '').strip().lower() in ('1', 'true', 'yes', 'on')
        directory = gaimp_mcp_server.config_dir(Gimp.directory())
        if not disabled:
            try:
                settings = gaimp_mcp_server.Settings(directory)
                if settings.invalid:
                    # Say loudly why the bridge is off.
                    for warning in settings.warnings:
                        sys.stderr.write('gaimp-mcp: %s\n' % warning)
                disabled = not settings.get('enabled')
            except Exception as e:
                # Fail closed, like an unreadable settings.json.
                sys.stderr.write('gaimp-mcp: cannot read the settings (%s); '
                                 'keeping the bridge off\n' % e)
                disabled = True
        if disabled:
            sys.stderr.write('gaimp-mcp: bridge disabled (GAIMP_MCP_DISABLE or settings.json)\n')
            procedure.persistent_ready()
            return procedure.new_return_values(Gimp.PDBStatusType.SUCCESS, None)

        # Errors of the procedures we call go back to the agent, not to
        # message dialogs in front of the user.
        self.set_pdb_error_handler(Gimp.PDBErrorHandler.PLUGIN)

        runner = gaimp_mcp_tools.MainThreadRunner()
        backend = gaimp_mcp_tools.Backend(self, runner)
        for tool in backend.tools.values():
            if tool.undo or tool.name == 'pdb_call':
                self._install_undo_proc(tool.name)
        try:
            self.server = gaimp_mcp_server.BridgeServer(Gimp.directory(), backend)
            self.server.start()
        except Exception as e:
            sys.stderr.write('gaimp-mcp: could not start: %s\n' % e)
            self.server = None
            procedure.persistent_ready()
            return procedure.new_return_values(Gimp.PDBStatusType.SUCCESS, None)

        procedure.persistent_ready()
        self.persistent_enable()
        self.loop = GLib.MainLoop()
        self._install_signal_handlers()
        try:
            self.loop.run()
        finally:
            if self.server is not None:
                self.server.stop()
        return procedure.new_return_values(Gimp.PDBStatusType.SUCCESS, None)

    def _install_signal_handlers(self):
        # A terminal or a launcher (the stdio shim) may signal the whole
        # process group; clean up server.json before going away.
        if not hasattr(GLib, 'unix_signal_add'):
            return
        import signal

        def on_signal(signum):
            if self.server is not None:
                self.server.stop()
                self.server = None
            if self.loop is not None:
                self.loop.quit()
            os._exit(0)

        for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            GLib.unix_signal_add(GLib.PRIORITY_HIGH, signum, on_signal, signum)

    # undo steps ---------------------------------------------------------
    #
    # GAIMP names an undo group after the label of the procedure the
    # plug-in is currently running.  To get "Agent: <tool>" in the undo
    # history we run every mutating tool from inside a small temporary
    # procedure carrying that label.

    def _install_undo_proc(self, tool):
        name = _undo_proc_name(tool)
        proc = Gimp.Procedure.new(self, name, Gimp.PDBProcType.TEMPORARY,
                                  self._run_undo_proc, None)
        proc.set_menu_label('Agent: %s' % tool.replace('_', '__'))
        proc.set_documentation('Internal to the gaimp-mcp bridge',
                               'Runs one agent tool call as a single undo step.', name)
        proc.set_attribution('The GAIMP authors', 'The GAIMP authors', '2026')
        self.add_temp_procedure(proc)
        self._undo_procs[tool] = proc

    def _run_undo_proc(self, procedure, config, run_data):
        job = self._pending
        self._pending = None
        if job is not None:
            image, fn, box = job
            image.undo_group_start()
            try:
                box['result'] = fn()
            except BaseException as e:  # noqa: B902 - re-raised by run_undo_step
                box['error'] = e
            finally:
                image.undo_group_end()
        return procedure.new_return_values(Gimp.PDBStatusType.SUCCESS, None)

    def run_undo_step(self, image, tool, fn):
        """Run fn() (main thread) so that it forms one undo step on image."""
        self.last_undo_label = None
        try:
            if tool in self._undo_procs and self._pending is None:
                box = {}
                self._pending = (image, fn, box)
                proc = Gimp.get_pdb().lookup_procedure(_undo_proc_name(tool))
                if proc is not None:
                    proc.run(proc.create_config())
                if self._pending is None and box:
                    self.last_undo_label = 'Agent: %s' % tool
                    if 'error' in box:
                        raise box['error']
                    return box.get('result')
                self._pending = None
            # Fallback: an unlabelled undo group.
            image.undo_group_start()
            try:
                return fn()
            finally:
                image.undo_group_end()
        finally:
            Gimp.displays_flush()

    def show_image(self, image):
        """Open a view on a new image when GAIMP has a user interface."""
        try:
            Gimp.Display.new(image)
            Gimp.displays_flush()
        except Exception:
            pass  # gaimp-console has no displays; that's fine


Gimp.main(GaimpMcp.__gtype__, sys.argv)
