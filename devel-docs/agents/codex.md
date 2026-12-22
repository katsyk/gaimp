# Connecting Codex

[Codex CLI](https://developers.openai.com/codex/mcp) launches local MCP
servers from `config.toml`, so it uses the `gaimp-mcp` stdio shim. No token
goes into its configuration.

Status: **not tested with a real Codex** (not installed on the development
machine). The config edit is covered by unit tests; see the manual checklist
below.

## Setup

### From GAIMP

Edit → Preferences → AI Agents → Connect an Agent → **Codex** → **Connect**.
GAIMP edits `~/.codex/config.toml` (or `$CODEX_HOME/config.toml`) itself
rather than running `codex mcp add`, so that it can keep the timeouts. It
shows the change first and adds or updates only the `[mcp_servers.gaimp]`
table:

```toml
# Added by GAIMP (Preferences > AI Agents > Connect an Agent).
[mcp_servers.gaimp]
command = "/path/to/bin/gaimp-mcp"
args = []
startup_timeout_sec = 120
tool_timeout_sec = 120
```

* Everything else in the file, comments included, is kept byte for byte.
* If a `[mcp_servers.gaimp]` table GAIMP wrote exists, only `command` and
  `args` are replaced, `enabled` is set to `true` if present, and
  `GIMP3_DIRECTORY` is set in `env` (inline, or in an
  `[mcp_servers.gaimp.env]` table); other keys (your own timeouts, other
  `env` variables, sub-tables) stay. A
  `gaimp` table that runs something other than `gaimp-mcp` is replaced as a
  whole, and Disconnect leaves it alone.
* Connecting twice changes nothing.
* The previous file is saved as `config.toml.bak` (mode `0600`; an older
  `.bak` is kept as `config.toml.bak.1`) and the new
  one written atomically. If the file changed while the dialog was open,
  nothing is written.
* GAIMP refuses to edit, and asks you to do it by hand, when the gaimp
  entry is written in a form it does not edit (an inline table under
  `[mcp_servers]`, dotted keys, `[[mcp_servers]]`, the table twice), when
  the file is not readable TOML, or when it is a symlink.
* With a non-default config folder it adds
  `env = { GIMP3_DIRECTORY = "<folder>" }`.

**Disconnect** removes that table (and GAIMP's comment line) again, with the
same backup.

### By hand

Add the table above to `~/.codex/config.toml`, or run:

```sh
codex mcp add gaimp -- gaimp-mcp
```

and add the two timeout lines afterwards: Codex's default startup timeout
(10 s) is too short for a cold headless GAIMP. The repository's
`.codex/config.toml` is the project-scope version (Codex reads it in trusted
projects).

## Verify

```sh
codex mcp list
```

In a Codex session, `/mcp` lists the server and its tools.

## Troubleshooting

* **Startup timed out**: raise `startup_timeout_sec`; check `headless.log` in
  the `gaimp-mcp` config folder.
* **The row says "GAIMP cannot edit this: Line N could not be read as
  TOML"** (or "Line N defines the "gaimp" server in a way GAIMP does
  not edit"): GAIMP leaves the file alone. Fix that line, or add the table by
  hand from **Show Setup…**. `config.toml.bak` holds the last version GAIMP
  replaced.
* **Server shows as disabled**: `enabled = false` in the table is yours and
  GAIMP keeps it.

## Remove by hand

```sh
codex mcp remove gaimp
```

or delete the `[mcp_servers.gaimp]` table.

## Manual checklist (maintainer, on a machine with the client installed)

Before starting: in Preferences → AI Agents, add `/tmp` to **Export
Folders** and restart GAIMP. At the default `edit` level the bridge only
writes files into those folders.

1. Install Codex CLI; `codex --version`.
2. GAIMP → Preferences → AI Agents → Connect an Agent: the Codex row says "Not connected.  Found …/codex".
3. Connect; check the diff shown, accept. `~/.codex/config.toml.bak` exists.
4. `codex mcp list` shows `gaimp`.
5. `codex exec "create a 200x200 image, fill it red, add a 10px blue border, export it to /tmp/out.png"`; open `/tmp/out.png`.
6. Connect again: GAIMP says nothing needs changing.
7. Disconnect; `codex mcp list` no longer shows it; the rest of the file is unchanged (`diff` against the `.bak` from step 3's original).
