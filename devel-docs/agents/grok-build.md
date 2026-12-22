# Connecting Grok Build

Grok Build (the `grok` CLI) launches local MCP servers from
`~/.grok/config.toml`, so it uses the `gaimp-mcp` stdio shim. No token goes
into its configuration. It also reads Claude Code's `.mcp.json` in a
project.

Status: **not tested with a real Grok Build** (not installed on the
development machine). The config edit is covered by unit tests; see the
manual checklist below.

## Setup

### From GAIMP

Edit → Preferences → AI Agents → Connect an Agent → **Grok Build** →
**Connect**. GAIMP edits `~/.grok/config.toml` the same way as for Codex
(see [codex.md](codex.md) for the rules: only `[mcp_servers.gaimp]` is
touched, other entries and comments are kept, `.bak` backup, atomic write,
idempotent):

```toml
# Added by GAIMP (Preferences > AI Agents > Connect an Agent).
[mcp_servers.gaimp]
command = "/path/to/bin/gaimp-mcp"
args = []
startup_timeout_sec = 120
```

GAIMP does not set `tool_timeout_sec`: Grok Build's own default (6000 s)
is already longer than any GAIMP call needs.

A gaimp table GAIMP wrote keeps its `tool_timeouts`, `env` variables
(inline or in an `[mcp_servers.gaimp.env]` table) and other keys, and a
switched-off one (`enabled = false`) is switched on; one that runs
something other than `gaimp-mcp` is replaced as a whole. **Disconnect** removes the table again, but only GAIMP's.

### By hand

Add the table above, or:

```sh
grok mcp add gaimp -- gaimp-mcp
```

and then raise `startup_timeout_sec` (default 30 s) in the file. The
repository's `.grok/config.toml` is the project-scope version.

## Verify

```sh
grok mcp list
grok mcp doctor gaimp
```

## Troubleshooting

* The server's stderr goes to `~/.grok/logs/mcp/gaimp.stderr.log`.
* `headless.log` in the `gaimp-mcp` config folder shows why a headless GAIMP
  did not start.
* `grok mcp enable gaimp` if it was disabled.

## Remove by hand

```sh
grok mcp remove gaimp
```

or delete the `[mcp_servers.gaimp]` table.

## Manual checklist (maintainer, on a machine with the client installed)

Before starting: in Preferences → AI Agents, add `/tmp` to **Export
Folders** and restart GAIMP. At the default `edit` level the bridge only
writes files into those folders.

1. Install Grok Build; `grok --version`.
2. GAIMP → Preferences → AI Agents → Connect an Agent: the Grok Build row says "Not connected.  Found …/grok".
3. Connect; check the diff; accept. `~/.grok/config.toml.bak` exists.
4. `grok mcp list` and `grok mcp doctor gaimp` pass.
5. Ask Grok Build to "create a 200x200 image, fill it red, add a 10px blue border, export it to /tmp/out.png"; open the file.
6. Connect again: nothing to change. Disconnect: `grok mcp list` no longer lists it.
