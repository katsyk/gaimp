# Driving GAIMP from an agent

GAIMP ships `gaimp-mcp`, a [Model Context Protocol](https://modelcontextprotocol.io)
(MCP) server that lets outside agents (Claude Code, Codex, Grok Build,
Antigravity, Gemini CLI and anything else that speaks MCP) open images, edit
them, look at the result and export it, inside a running GAIMP. Every change
an agent makes is one ordinary undo step, so the human at the canvas can see
it and undo it.

It has two parts:

| Part | Where | What it does |
| --- | --- | --- |
| The bridge | `plug-ins/gaimp-mcp/` (installed in the plug-in folder) | A persistent Python 3 plug-in that GAIMP starts automatically (`extension-gaimp-mcp`). It serves MCP over Streamable HTTP on `http://127.0.0.1:39217/mcp` and runs every request on the plug-in's main thread. |
| The shim | `gaimp-mcp` (installed next to `gaimp-3.3` in `bin/`) | A stdio MCP server for clients that launch a command. It finds the running bridge through `server.json` and forwards to it. If GAIMP is not running it starts `gaimp-console-3.3 -i` headless, keeps it alive while the client is connected and stops it on exit. |

Most clients should use the shim: it needs no token handling and works
whether or not GAIMP is already open.

## Quick start

1. Install GAIMP (or build it, see `AGENTS.md`). Check that `gaimp-mcp` is
   on `PATH`: `gaimp-mcp --help`.
2. Start GAIMP, or don't: the shim starts a headless one when needed.
3. Point your client at the `gaimp-mcp` command (per-client snippets below).
   This repository already has project configs for Claude Code, Codex,
   Grok Build and Antigravity at its root.
4. Ask the agent to, say, "make a 512×512 image, draw a red square in the
   middle and show me". It should call `new_image`, `select_rect`,
   `fill_selection` and `render_view`.

### Using a development build

Run the shim from an install prefix (`meson install`, optionally with
`DESTDIR`) so it can find `gaimp-console-3.3` next to itself, or tell it
which binary to launch:

```sh
export GAIMP_MCP_GAIMP=/path/to/prefix/bin/gaimp-console-3.3
export GAIMP_MCP_COMMAND=/path/to/prefix/bin/gaimp-mcp   # used by .mcp.json
```

`.mcp.json` runs `${GAIMP_MCP_COMMAND:-gaimp-mcp}`, so Claude Code picks up a
development shim from that variable. The TOML and Antigravity configs cannot
expand variables; edit `command` there, or put the shim on `PATH`.

## Client setup

The easiest way to connect an installed agent is **Edit → Preferences → AI
Agents → Connect an Agent** in GAIMP (see below). Each client also has its
own page with setup, verification and troubleshooting:

| Client | Page | What Connect does |
| --- | --- | --- |
| Claude Code | [claude-code.md](claude-code.md) | runs `claude mcp add --scope user gaimp -- <shim>` |
| Codex | [codex.md](codex.md) | merges `[mcp_servers.gaimp]` into `~/.codex/config.toml` |
| Grok Build | [grok-build.md](grok-build.md) | merges `[mcp_servers.gaimp]` into `~/.grok/config.toml` |
| Antigravity | [antigravity.md](antigravity.md) | merges into `~/.gemini/config/mcp_config.json` |
| Gemini CLI | [gemini-cli.md](gemini-cli.md) | merges into `~/.gemini/settings.json` |
| Grok (app) | [grok-bot.md](grok-bot.md) | nothing; shows a remote-only snippet |
| xAI API | [xai-api.md](xai-api.md) | nothing; shows a remote-only snippet |

The snippets below launch the shim over stdio. The repository's copies are
at the repo root and are for working on GAIMP itself.

### Claude Code

Project scope, `.mcp.json` (also read by Grok Build):

```json
{
  "mcpServers": {
    "gaimp": {
      "type": "stdio",
      "command": "${GAIMP_MCP_COMMAND:-gaimp-mcp}",
      "args": [],
      "env": {}
    }
  }
}
```

Claude Code asks before using a project server the first time. To add it for
yourself instead: `claude mcp add --transport stdio gaimp -- gaimp-mcp`.
Talking to a bridge directly over HTTP also works:
`claude mcp add --transport http gaimp http://127.0.0.1:39217/mcp --header "Authorization: Bearer <token>"`
(the token is in the config folder, see below).

### Codex

Project scope, `.codex/config.toml` (Codex reads it in trusted projects), or
`~/.codex/config.toml`:

```toml
[mcp_servers.gaimp]
command = "gaimp-mcp"
args = []
startup_timeout_sec = 120
tool_timeout_sec = 120
```

The longer startup timeout covers a cold headless GAIMP start. Or:
`codex mcp add gaimp -- gaimp-mcp`.

### Grok Build

Grok Build reads `.mcp.json` (above) and its own `.grok/config.toml`:

```toml
[mcp_servers.gaimp]
command = "gaimp-mcp"
args = []
startup_timeout_sec = 120
```

### Antigravity

Project scope, `.agents/mcp_config.json`; global scope,
`~/.gemini/config/mcp_config.json`:

```json
{
  "mcpServers": {
    "gaimp": {
      "command": "gaimp-mcp",
      "args": [],
      "env": {}
    }
  }
}
```

### Gemini CLI

Add to `.gemini/settings.json` (project) or `~/.gemini/settings.json`:

```json
{
  "mcpServers": {
    "gaimp": {
      "command": "gaimp-mcp",
      "timeout": 120000
    }
  }
}
```

### Grok (app) custom connectors

Grok's connectors call a public HTTPS MCP URL from Grok's servers; they
cannot launch a local command. To use one you must deliberately expose the
bridge:

1. In `settings.json` (below) set `"allow_remote": true` and, if the tunnel
   does not connect over loopback, a `"bind"` address. The bridge refuses a
   non-loopback bind without `allow_remote`.
2. Put a tunnel that you control in front of `http://127.0.0.1:39217/mcp`,
   following Grok's tunneling guide.
3. Give the connector the tunnel URL and the bearer token as an
   `Authorization: Bearer <token>` header, if the connector form supports
   custom headers.

This puts your desktop's image editor on the internet behind a single
token. Use `"permission": "read-only"` or `"edit"`, never `"full"`, and turn
it off when you are done. Whether Grok connectors can send a static bearer
header has not been verified; if they cannot, do not use this route.

## Configuration

Everything lives in `<GAIMP config dir>/gaimp-mcp/`, normally
`~/.config/GAIMP/3.3/gaimp-mcp/` on Linux (`GIMP3_DIRECTORY` overrides the
config dir):

| File | Purpose |
| --- | --- |
| `settings.json` | Optional settings, written by you or by **Edit → Preferences → AI Agents** (atomically, mode `0600`). Read once when the bridge starts; changes take effect after restarting GAIMP. |
| `token` | Bearer token, created with `secrets` on first start, mode `0600`. To rotate it, use **Regenerate Token** in Preferences → AI Agents (or create an empty `token.regenerate`, or delete `token`); the new token is made at the next start. A `token.regenerate` marker is left alone while another GAIMP's bridge is still running, so a second instance cannot pull the token from under it. |
| `server.json` | Written at start (`0600`), removed on exit: `url`, `port`, `host`, `pid`, `token_file`, protocol version. Clients and the shim read it. |
| `activity.jsonl` | One JSON line per tool call (see below). |
| `headless.log` | Output of a GAIMP the shim started. |
| `launch.lock`, `shim-users.lock`, `shim-launched.json` | Shim coordination (see "The shim"). |

`settings.json` keys (all optional):

| Key | Default | Meaning |
| --- | --- | --- |
| `enabled` | `true` | `false` stops the bridge from starting. |
| `port` | `39217` | TCP port. If it is taken a free port is used; `server.json` has the real one. |
| `bind` | `"127.0.0.1"` | Listen address. Non-loopback addresses are refused unless `allow_remote` is true. |
| `allow_remote` | `false` | Opt-in for a non-loopback `bind`. |
| `allowed_hosts` | `[]` | With `allow_remote`: extra `Host` header values to accept (`name`, `name:port`, IPv6 literals), for example a tunnel's host name. The loopback names and the bound address are always accepted. |
| `allowed_origins` | `[]` | Extra `Origin` values (for example a local web client) to accept besides `localhost`/`127.0.0.1`/`[::1]`. |
| `permission` | `"edit"` | `"read-only"`, `"edit"` or `"full"`, see below. |
| `export_dirs` | `[]` | Absolute folders (and their subfolders) where `edit` may write files and open images, besides the folder the user opened an image from. |
| `open_dirs` | `[]` | Extra absolute folders (and their subfolders) `open_image` may read from at `edit`. Nothing can be written there unless it is also in `export_dirs`. |
| `call_timeout` | `60` | Seconds a tool call may take (1–3600). |

With no `settings.json` the defaults above apply. **A `settings.json` that
exists but cannot be used fails closed:** if it cannot be read, is not
strict JSON (below), or has any known key with an invalid value, the bridge
does not start, and GAIMP's output says why. It does not fall back to the
defaults, because the file may have been written to turn the bridge off or
down. Preferences → AI Agents shows the same warning, and the Agent
Activity dock says "settings.json is not valid". Pressing OK in Preferences
leaves the file exactly as it is unless you opened the AI Agents page and
changed something there; only then is it replaced by a valid file, and your
version is first kept as `settings.json.bak` (mode `0600`).

Strict JSON means RFC 8259 and UTF-8, with nothing more. Both the bridge and
the Preferences page refuse:

* a byte order mark, bytes that are not UTF-8, NUL, and whitespace other
  than space, tab, LF and CR;
* comments, single-quoted strings, trailing commas, and more than one value
  (`{"a": 1}{"b": 2}`);
* raw control characters in strings, escapes other than the standard ones,
  lone or reversed UTF-16 surrogates and `\u0000`;
* `NaN`, `Infinity` and numbers too large for a double (`1e400`);
* duplicate keys, nesting deeper than 512, and a top level that is not an
  object.

`plug-ins/gaimp-mcp/tests/strict-json-corpus.json` lists accepted and
refused files. The Python tests and the C tests (`app/tests/test-agent-bridge.c`)
both run it, so the two parsers cannot drift apart.

Environment variables:

| Variable | Read by | Meaning |
| --- | --- | --- |
| `GAIMP_MCP_DISABLE=1` | bridge | Don't start the bridge. |
| `GAIMP_MCP_PORT` | bridge | Override `port` (`0` = any free port). |
| `GAIMP_MCP_GAIMP` | shim | GAIMP binary to launch when none is running. |
| `GAIMP_MCP_NO_LAUNCH=1` | shim | Never launch GAIMP; fail if none is running. |
| `GAIMP_MCP_START_TIMEOUT` | shim | Seconds to wait for a launched GAIMP (default 90). |
| `GAIMP_MCP_COMMAND` | `.mcp.json` | Shim path for Claude Code / Grok Build. |

## Security model

* **Loopback only by default.** The bridge binds `127.0.0.1`. Any other
  address needs `allow_remote: true`.
* **Bearer token.** Every request needs `Authorization: Bearer <token>`;
  missing or wrong tokens get HTTP 401. The token is created atomically
  (`O_EXCL`, so two GAIMPs starting at once agree on one token). The token
  file and `server.json` are `0600`, and an existing token file with wider
  permissions is reset to `0600` (with `fchmod` on the opened file, never by
  name), so other local users cannot read them. A token file that is not a
  regular file is removed and a new token is made; a garbage file left by a
  writer that died half-way is replaced once it is more than 2 seconds old.
* **DNS-rebinding protection.** As the MCP transport spec requires, a request
  with an `Origin` header that is not a local origin (or listed in
  `allowed_origins`) gets 403. The `Host` header is always checked: it must
  be a loopback name with the bridge's port, the bound address (with
  `allow_remote`), or an entry of `allowed_hosts`.
* **Settings are not hot-reloaded.** `settings.json` is read once when the
  bridge starts. Writing it while GAIMP runs changes nothing until GAIMP is
  restarted, so an agent cannot raise its own permission level or turn on
  remote access. Agents can't write it anyway (next point).
* **The configuration folders are off limits.** At every level, including
  `full`, the bridge refuses any write whose resolved target is inside the
  GAIMP config folder (`gimprc`, plug-in settings, scripts) or the bridge's
  own `gaimp-mcp/` folder (token, settings). That covers `export_image`,
  file and folder arguments of `pdb_call`, and string arguments of
  `pdb_call` that name a path there. Input files there can't be opened
  either (the token lives there). `run_python` at `full` is not confined:
  it is arbitrary code.
* **Permission levels.** Set in `settings.json`; `tools/list` only shows the
  tools the level allows, `pdb_describe` reports each procedure's
  `min_level`, and refused calls say which level they need.
  * `read-only`: inspection only (`list_images`, `image_info`,
    `render_view`, `pdb_search`, `pdb_describe`, `list_filters`) and
    `pdb_call` of pure query procedures: built-in (core) procedures whose
    name has a query word (`get`, `is`, `has`, `list`, `query`, ...), no
    mutating word (`set`, `delete`, `save`, `export`, ...) and no file
    argument. Writing files is refused.
  * `edit` (default): all image tools. `pdb_call` is an allowlist by
    category: besides the read-only queries, only built-in procedures in
    the image, layer, drawable, item, channel, selection, path, text,
    group-layer, floating-selection and context families (`gimp-image-*`,
    `gimp-layer-*`, ..., `gimp-context-*`) that take no file argument.
    Within those families `gimp-image-set-file`, `gimp-image-clean-all`,
    the undo enable/disable/freeze/thaw/group procedures, and the
    path-import/export and colour-profile-from-file procedures need `full`.
    Every plug-in procedure (filters, file formats, Script-Fu,
    Python-Fu), every file load/save procedure, preferences (`gimprc`),
    the PDB itself, global resources (brushes, palettes, fonts, ...),
    clipboard buffers, displays, help and quit need `full`; anything not
    covered by the allowlist is denied. Every tool call runs on a PDB
    context the bridge pushes before and pops after the call. A pushed
    context gets its own copy of the paint options (the bridge's base
    context shares the user's), so `gimp-context-*` setters (brush size,
    colours, ...) never change the user's tool options and last for that
    one call only. `gimp-context-push`/`gimp-context-pop` themselves need
    `full`.
    `gimp-drawable-filter-new` at `edit` only accepts operations that
    `Gimp.DrawableFilter.operation_get_available()` lists (so not
    `gegl:save` and other file-writing GEGL operations).
  * `full`: also `run_python` (arbitrary Python inside GAIMP, equivalent to
    running code as you) and every PDB procedure except the bridge's own.
* **File writes.**
  * Paths must be absolute local paths. Parent folders are resolved once,
    and the resolved path is what gets written. A symbolic link as the
    final component (or as a sidecar such as `file-raw-export`'s `.pal`) is
    refused. An existing file, or sidecar, is never replaced unless the call
    passes `overwrite: true`.
  * At `edit`, writes (new files too) must land in a folder listed in
    `export_dirs` (or a subfolder of one), or in the exact folder (not a
    subfolder) the user opened the image from.
  * Only images that were already open when an agent call started (opened
    by the user) earn such a folder. It is taken from the image's file when
    the bridge first sees the image, and later changes to the image's file
    name (`gimp-image-set-file`, which needs `full` anyway, or an export)
    never widen it. Images the agent creates or opens (`new_image`,
    `open_image`, any image that appears during an agent call) have no such
    folder and can only be exported to `export_dirs` at `edit`.
  * At `edit`, `open_image` only reads from `export_dirs` and `open_dirs`
    (and their subfolders); otherwise `open_image` plus `render_view`
    would let an agent read any image the user can read. At `full` it opens
    any file outside the configuration folders. Images the user opened
    are always readable through `render_view`.
  * At `full`, writes may go anywhere outside the configuration folders.
    PDB arguments that name a folder to write into (Script-Fu
    `SF-DIRNAME`) need `full`.
  * Residual risk: the check and the write are separate steps, so a local
    process that swaps a parent folder for a symlink between them could
    still redirect a write. The bridge does not defend against other
    processes of the same user.
* **Undo.** Each editing call runs inside a temporary procedure labelled
  `Agent: <tool>` (for example `Agent: fill_selection`), and GAIMP names the
  resulting undo group after the running procedure's label. So the Undo
  History shows one `Agent: <tool>` step per call, and the user can review
  and revert any agent step. GAIMP has no API to read undo labels back. The
  tests check that the procedure carries the label and that one `undo`
  reverts exactly one call; the activity log records the label as
  `undo_step`. `pdb_call` is grouped the same way when one of its arguments
  is an image or item; `run_python` is not grouped (its code may touch any
  image). `undo`/`redo` are tools too and step through agent and human
  steps alike. `render_view` takes no undo step and leaves the image clean.
* **Activity log.** `activity.jsonl` gets one line per call: time, client
  name/version (from `initialize`), session, tool, a size-bounded summary of
  the arguments, `ok`/error, the undo step label and duration. The Agent
  Activity dock shows it (see below). Lines are ASCII-only strict JSON:
  lone surrogates and U+0000 become U+FFFD, and non-finite numbers and
  integers outside the 64-bit range become strings, so every row keeps its
  tool name. If
  the arguments or the whole record cannot be logged, the call still gets a
  row, with `<unloggable arguments>` in place of the arguments.

## Tools

| Tool | Level | What it does |
| --- | --- | --- |
| `list_images` | read-only | Open images with ids, names, files, sizes. |
| `image_info(image_id)` | read-only | Size, mode, precision, resolution, layer tree (ids, names, visibility, opacity, offsets, filters), selection bounds, dirty flag. |
| `render_view(image_id, layer_id?, max_size=1024)` | read-only | PNG of the composite (or one layer) as MCP `image` content, from the core's projection (`gimp_image_get_thumbnail_data`, at most 1024 px). The image, its undo history and dirty flag are untouched. |
| `list_filters(query?)` | read-only | GEGL operation names for `apply_filter`; with one match, its parameters. |
| `pdb_search(query, limit?)` | read-only | Search procedure names and blurbs. |
| `pdb_describe(name)` | read-only | Arguments and return values with types, defaults, ranges and choices. |
| `pdb_call(name, args, overwrite?)` | read-only for queries, else edit/full | Call any PDB procedure (see conversions below). |
| `new_image(width, height, mode?, fill?, name?)` | edit | New image with one background layer; opened in a view when GAIMP has a user interface. |
| `open_image(path)` | edit | Load a file. |
| `add_layer(image_id, ...)` | edit | New raster layer (size, offsets, fill, opacity, mode, parent group, position). |
| `delete_layer(layer_id)` | edit | Remove a layer. |
| `set_layer_props(layer_id, ...)` | edit | Name, visibility, opacity, offsets, mode. |
| `select_rect` / `select_ellipse(image_id, x, y, width, height, operation?)` | edit | Selections (`replace`, `add`, `subtract`, `intersect`). |
| `select_none` / `select_all(image_id)` | edit | Clear / select everything. |
| `fill_selection(image_id, color, drawable_id?)` | edit | Fill the selection (or the whole drawable) with a colour. |
| `apply_filter(operation, params, drawable_id?, merge?)` | edit | Non-destructive `Gimp.DrawableFilter`; `merge: true` bakes it in. |
| `add_text_layer(image_id, text, x?, y?, font?, size?, color?)` | edit | Text layer. |
| `scale_image(image_id, width?, height?, interpolation?)` | edit | Scale, keeping aspect ratio if one side is missing. |
| `crop(image_id, x, y, width, height)` | edit | Crop the canvas. |
| `undo` / `redo(image_id)` | edit | Step the undo history. |
| `export_image(image_id, path, overwrite?)` | edit | Export a flattened copy; format from the extension. |
| `run_python(code)` | full | Run Python in the bridge with `Gimp`, `Gegl`, `GLib`, `Gio` imported; returns printed output and `result`. |

Where a tool takes `image_id` it may be left out when exactly one image is
open; drawable tools default to the image's selected drawable.

Resource: `gaimp://image/{id}/composite.png`, the same PNG as `render_view`,
listed for each open image by `resources/list`.

`pdb_call` converts JSON arguments by the procedure's parameter types: numbers
and booleans as is; enums by nick, name or integer; images, layers,
drawables, channels, paths and other items by integer id; colours as
`"#rrggbb[aa]"`, `{"r", "g", "b", "a"}` in 0–1, or a CSS colour name; files as
absolute paths; arrays of ints, floats, colours or items as JSON arrays.
`run-mode` defaults to non-interactive. Return values come back the same way
(items as `{"id", "type", "name"}`).

**Colours are sRGB.** Every colour an agent passes to a tool or to
`pdb_call`, and every colour the bridge returns, is sRGB-encoded
(non-linear), the way CSS, colour pickers and HTML hex codes are: `"#ff6600"`,
`{"r": 255, "g": 102, "b": 0}` and `{"r": 1, "g": 0.4, "b": 0}` are all the
same orange, and filling an 8-bit sRGB image with it stores the pixel
(255, 102, 0). Returned colours are `{"hex": "#rrggbbaa", "r", "g", "b",
"a"}`, with the components also sRGB-encoded, in 0–1. Components are never
linear light. (Before this was fixed, the bridge read them as linear, so
`#ff6600` came out as about `#ffaa00`.)

## Protocol

* MCP over Streamable HTTP, POST `/mcp`, JSON responses (no SSE stream;
  GET returns 405). Protocol versions 2025-11-25, 2025-06-18 and 2025-03-26
  are negotiated; `structuredContent` is only sent from 2025-06-18 on.
  `initialize` returns an `Mcp-Session-Id`; every later request must send it
  (400 without one, 404 for an unknown or ended session, after which the
  client re-initializes). DELETE ends the session. JSON-RPC batches are
  rejected. Requests whose `Accept` header allows neither
  `application/json` nor a wildcard get 406 (the bridge never answers with
  SSE, so `text/event-stream` alone is not enough).
* Methods: `initialize`, `notifications/initialized`, `ping`, `tools/list`,
  `tools/call`, `resources/list`, `resources/read`. Tool failures are
  returned as `isError` results so the agent can read them; protocol errors
  are JSON-RPC errors.
* The `initialize` result carries `instructions`, a short usage guide for
  the agent.
* Threading: HTTP threads only parse and queue. All `Gimp`/PDB work runs on
  the plug-in's main loop (an idle source), one call at a time, with the
  result handed back to the waiting HTTP thread. A call that exceeds
  `call_timeout` returns a "timed out" error; GAIMP cannot interrupt it, so
  until it finishes every new call gets a "busy" error instead of queueing
  behind it.
* At most 32 connections are served at once (more get 503). Each
  connection has a 30-second socket timeout, and each request must arrive
  whole (request line, headers and body) within 30 seconds of the
  connection becoming ready for it, so neither a stalled client nor one
  trickling a byte at a time can hold a worker forever.

## In GAIMP

### Agent Activity dock

**Windows → Dockable Dialogs → Agent Activity** lists the calls agents make,
newest at the top: time, client, tool, a short form of the arguments, the
result or error, and the undo step label. It tails `activity.jsonl` with a
file monitor (plus a slow poll while it is visible, for file systems without
change notification) and reads only what was appended, in a worker thread,
so a busy log never blocks the UI. It follows the bridge's rotation to
`activity.jsonl.1` and copes with the file being truncated or removed. On
first open it reads at most the last 1 MiB of the log, and it keeps at most
the last 1000 rows.

Hover over a row for its full details, including the undo step, since the
Undo column is easily cut off in a narrow dock.

A line that is not a valid record shows as an **unreadable entry** row (with
the start of the line), and a line over 256 KiB as **entry too long**, so a
damaged or hostile log cannot hide calls. Every shown field (time, client,
tool, arguments, result, undo step and the tooltip) is cleaned first:
control characters become spaces, and bidirectional controls (U+202A–202E,
U+2066–2069, U+200E/F, U+061C), zero-width characters (U+200B–200D, U+FEFF)
and DEL/C1 controls (U+007F–009F) become U+FFFD, so a client name or
argument cannot reorder or hide text in the dock.

* **Clear view** empties the list. The log file is not touched.
* **Open log folder** opens `<GAIMP config dir>/gaimp-mcp/` in the file
  manager.
* The status line shows whether the bridge is running (from `server.json`
  and a check that its process still exists), its port and permission level,
  and whether it accepts remote connections. When the bridge is off it says
  why: turned off in Preferences, or `settings.json` not valid.

### AI Assistant dock

**Windows → Dockable Dialogs → AI Assistant** runs an agent CLI that is
connected to GAIMP (Claude Code, Codex, Grok Build or Gemini CLI), or
talks to a provider API directly (Anthropic, OpenAI, xAI, Gemini or an
OpenAI-compatible server, with the key in the system keyring), on a
prompt and shows its output as it streams, with Stop and an "Undo last
agent step" button. See [assistant.md](assistant.md) and
[providers.md](providers.md).

### Preferences → AI Agents

A page for `settings.json`: whether the bridge starts, its permission level,
the port, the export and open folders, and remote access with its allowed
host names. It uses the same keys and the same strict JSON parser and
validation as the bridge. If the existing file cannot be used, the page says
so and shows the bridge as off, which is what the bridge does (see
Configuration). Keys the page does not edit (`bind`, `allowed_origins`,
`call_timeout`, unknown keys) are written back unchanged. Folders the
bridge would ignore (relative ones, or ones inside the GAIMP configuration
folder) are marked. Choosing `full` or allowing remote connections shows a
warning. Folder and host names must be valid UTF-8 (a folder whose name is
not is refused with a message). The file is written only when something on
the page was changed (pressing OK on another page never touches it),
atomically (the folder is synced after the rename on POSIX) and with mode
`0600`. An unusable file is replaced only if the page was shown and edited,
and is first copied to `settings.json.bak` (`0600`; a symlinked
`settings.json` is not followed and needs no copy, since the save replaces
the link and not its target). If that copy cannot be made, nothing is
written and an error is shown.

The bridge reads its settings only at startup, on purpose, so the page
always says that changes take effect after restarting GAIMP. Nothing is
reloaded live.

* **Copy Connection Info** copies the bridge URL, the path of the token file
  and a Claude Code example to the clipboard. It never copies the token
  itself.
* **Regenerate Token…** asks for confirmation, then creates
  `token.regenerate`. The running bridge keeps the old token. The new one is
  made the next time GAIMP starts, and clients must then read it again.

#### Connect an Agent

One row per client (Claude Code, Codex, Grok Build, Antigravity, Gemini
CLI, Grok app, xAI API). Each row says whether the client was found (its
command on `PATH`, or its settings folder) and whether it already has a
`gaimp` server, and whether that server runs this install's shim. Unlike
the rest of the page, these buttons act right away, not on OK.

* **Connect** adds a `gaimp` server that runs the `gaimp-mcp` stdio shim
  (with `GIMP3_DIRECTORY` set when GAIMP uses a non-default config folder).
  The shim finds the bridge and reads the token itself, so **the token is
  never written into any client's settings**.
  * Claude Code: GAIMP shows the `claude mcp add --scope user …` command,
    then runs it directly with an argument list (no shell) and a 30-second
    timeout; on failure it shows the command's error output. A `gaimp`
    entry that runs something else is removed first (`claude mcp remove`),
    shown in the command list before anything runs.
  * Codex, Grok Build, Antigravity, Gemini CLI: GAIMP edits the config file
    as text, changing only the `gaimp` entry and keeping every other entry
    and comment. It shows a diff first; on confirmation it copies the
    original to `<file>.bak` (mode `0600`; an older `.bak` is kept as
    `.bak.1`) and writes the new file atomically: a temporary file in the
    same folder, synced, then renamed over the original, so a failed write
    leaves the original untouched. In JSON files only the bytes of the
    `gaimp` member (or of a new `mcpServers` object) change; numbers,
    escapes and indentation elsewhere are kept as they were. A UTF-8 BOM is
    accepted and kept. In a `gaimp` entry GAIMP wrote before (it runs a
    `gaimp-mcp` shim) only `command` and `args` are replaced and
    `GIMP3_DIRECTORY` is set in `env`; your other keys and `env` variables
    stay. A `gaimp` entry that runs something else is replaced as a whole,
    so none of its keys (`enabled = false`, `disabled`, `cwd`, ...) linger.
    Connecting again when nothing would change does nothing. A file GAIMP cannot edit with certainty (a symbolic link, JSON
    with comments, `gaimp` defined as an inline or dotted TOML table or
    twice, ...) is left alone; the row says why and **Show Setup…** has the
    snippet to add by hand.
* **Disconnect** removes only the `gaimp` entry, the same way (`claude mcp
  remove --scope user gaimp` for Claude Code), and only when it runs a
  `gaimp-mcp` shim. A `gaimp` entry that runs something else was not added
  by GAIMP; GAIMP leaves it and says to remove it in that client.
* Client commands run with GAIMP's own `PYTHONPATH`, `PYTHONHOME` and
  `GI_TYPELIB_PATH` removed, and with variables that point into a bundled
  GAIMP install (`LD_LIBRARY_PATH`, `DYLD_*`, GTK and GIO module paths, ...)
  removed. They run in their own process group; on timeout the whole
  group is stopped (`SIGTERM`, then `SIGKILL`) and the row says "Timed
  out.". Besides `PATH`, GAIMP looks for client commands in
  `~/.local/bin`, `~/.npm-global/bin`, `~/.bun/bin`, `~/.volta/bin`,
  `/opt/homebrew/bin` and `/usr/local/bin` (`%APPDATA%\npm` on Windows),
  which a desktop launcher's `PATH` often lacks; on POSIX a command found
  there must be a regular file owned by you or root and not writable by
  group or others.
* **Show Setup…** shows the command or snippet to do it by hand. For the
  Grok app and the xAI API this is the only button: they run in the cloud
  and need **Accept remote connections** plus a public HTTPS tunnel, which
  GAIMP never turns on by itself. The token is never shown, only the path
  of its file.
* **Check Again** re-reads every client's status.

The logic lives in `app/widgets/gimpagentconnect.c`, tested by
`app/tests/test-agent-connect.c` against the fixtures in
`app/tests/files/agent-connect/` with a temporary `HOME`.

## The shim

* It finds the bridge through `server.json`. If none answers, it takes
  `launch.lock`, checks again (another shim may have just started one),
  and only then starts `gaimp-console-3.3 -i` under a small supervisor
  process. The supervisor's output and GAIMP's go to `headless.log`.
* Every shim holds a shared lock on `shim-users.lock` while it runs. The
  supervisor stops the GAIMP it launched once no shim holds that lock any
  more, including when shims were killed with SIGKILL (the kernel drops
  their locks). On Linux GAIMP also gets `PR_SET_PDEATHSIG`, so it cannot
  outlive the supervisor. Shims never stop a GAIMP they did not launch (a
  shim whose launch never came up stops only the process recorded in
  `shim-launched.json`). On Windows there is no supervisor: the shim that
  started GAIMP stops it when it exits.
* If the bridge goes away or forgets the session (GAIMP restarted), the shim
  re-reads `server.json`, re-initializes with the client's original
  `initialize` parameters and retries the request once. Errors the bridge
  sends with `id: null` are returned to the client under the id of the
  request that caused them.

## Limitations

* Settings and a regenerated token take effect only after restarting GAIMP.
* The `token.regenerate` marker is checked when the bridge starts. If two
  GAIMPs start at the same moment, both may see no running bridge and the
  token can be replaced while the other one is starting; the slower one then
  serves a token that is no longer in the file until it is restarted.
* Allowing remote connections in Preferences only sets `allow_remote` and
  `allowed_hosts`. The listen address (`bind`) must still be changed in
  `settings.json` by hand, and the page does not check that the host names
  match a tunnel or address that actually reaches this machine.
* The Agent Activity dock shows the log; it cannot undo a call or stop an
  agent (use Edit → Undo, or turn the bridge off and restart).
* No server-to-client notifications, progress or cancellation; a timed-out
  call keeps running in GAIMP until it finishes (and the bridge is "busy"
  meanwhile).
* There is no API to read undo-step labels or the undo depth back, so the
  `Agent: <tool>` label is set but only verified indirectly (see Security
  model).
* `undo`/`redo` cannot tell whether there was anything to undo or redo:
  GAIMP reports success either way.
* `pdb_call` cannot pass argument types without a JSON mapping (for example
  `GBytes`, parasites, some boxed types); use `run_python` at `full`.
* Interactive procedures run non-interactively; a dialog-only procedure may
  fail.

## Tests

`plug-ins/gaimp-mcp/tests/` runs under `meson test --suite gaimp-mcp` (and
so in CI): protocol unit tests without GAIMP, and a live suite that starts
headless `gaimp-console-3.3 -i` from the build tree and drives it over HTTP
and through the shim. Set `GAIMP_MCP_TEST_GAIMP` to run the live suite
against an installed binary.
