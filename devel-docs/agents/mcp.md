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

All snippets launch the shim over stdio. The repository's copies are at the
repo root.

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
tool_timeout_sec = 120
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
| `settings.json` | Optional settings, written by you (re-read when it changes; `port`/`bind` need a restart). |
| `token` | Bearer token, created with `secrets` on first start, mode `0600`. Delete it to rotate. |
| `server.json` | Written at start (`0600`), removed on exit: `url`, `port`, `host`, `pid`, `token_file`, protocol version. Clients and the shim read it. |
| `activity.jsonl` | One JSON line per tool call (see below). |

`settings.json` keys (all optional):

| Key | Default | Meaning |
| --- | --- | --- |
| `enabled` | `true` | `false` stops the bridge from starting. |
| `port` | `39217` | TCP port. If it is taken a free port is used; `server.json` has the real one. |
| `bind` | `"127.0.0.1"` | Listen address. Non-loopback addresses are refused unless `allow_remote` is true. |
| `allow_remote` | `false` | Opt-in for a non-loopback `bind`. |
| `allowed_origins` | `[]` | Extra `Origin` values (for example a local web client) to accept besides `localhost`/`127.0.0.1`/`[::1]`. |
| `permission` | `"edit"` | `"read-only"`, `"edit"` or `"full"`, see below. |
| `export_dirs` | `[]` | Folders where `edit` may overwrite existing files. |
| `call_timeout` | `60` | Seconds a tool call may take (1–3600). |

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
  missing or wrong tokens get HTTP 401. The token file and `server.json` are
  `0600`, so other local users cannot read them.
* **DNS-rebinding protection.** As the MCP transport spec requires, a request
  with an `Origin` header that is not a local origin (or listed in
  `allowed_origins`) gets 403, and the `Host` header must name the
  loopback address and port the bridge listens on.
* **Permission levels.** Set in `settings.json`; `tools/list` only shows what
  the level allows, and refused calls say which level they need.
  * `read-only`: inspection only (`list_images`, `image_info`,
    `render_view`, `pdb_search`, `pdb_describe`, `list_filters`) and
    `pdb_call` of pure query procedures: built-in procedures whose name has a
    query word (`get`, `is`, `has`, `list`, `query`, ...) and no mutating
    word (`set`, `delete`, `save`, `export`, ...). Anything else is denied,
    including every plug-in procedure, because a name alone cannot prove a
    plug-in has no side effects.
  * `edit` (default): all image tools and any `pdb_call`, except the
    procedures that run arbitrary code or change GAIMP itself
    (`python-fu-eval`, the Script-Fu console/eval/server, `gimp-quit`,
    `gimp-gimprc-set`, PDB data/temp-procedure and plug-in management),
    which need `full`.
  * `full`: also `run_python` (arbitrary Python inside GAIMP, equivalent to
    running code as you) and the procedures above.
* **File writes.** `export_image` and `pdb_call` file arguments that a
  procedure writes need absolute paths. New files may be created at `edit`.
  An existing file is never replaced unless the call passes
  `overwrite: true`; at `edit` it must also be next to the image's own file
  or in `export_dirs`, anywhere else needs `full`. `read-only` cannot write
  files.
* **Undo.** Each editing call is a single undo group named
  `Agent: <tool>` (for example `Agent: fill_selection`) in the Undo History,
  so the user can review and revert any agent step. `pdb_call` is grouped
  the same way when one of its arguments is an image or item; `run_python`
  is not grouped (its code may touch any image). `undo`/`redo` are tools
  too and step through agent and human steps alike.
* **Activity log.** `activity.jsonl` gets one line per call: time, client
  name/version (from `initialize`), session, tool, a size-bounded summary of
  the arguments, `ok`/error and duration. Phase 1b's Agent Activity dock
  will read it.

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

## Protocol

* MCP over Streamable HTTP, POST `/mcp`, JSON responses (no SSE stream;
  GET returns 405). Protocol versions 2025-11-25, 2025-06-18 and 2025-03-26
  are negotiated; `structuredContent` is only sent from 2025-06-18 on.
  `initialize` returns an `Mcp-Session-Id`; DELETE ends the session.
* Methods: `initialize`, `notifications/initialized`, `ping`, `tools/list`,
  `tools/call`, `resources/list`, `resources/read`. Tool failures are
  returned as `isError` results so the agent can read them; protocol errors
  are JSON-RPC errors.
* The `initialize` result carries `instructions`, a short usage guide for
  the agent.
* Threading: HTTP threads only parse and queue. All `Gimp`/PDB work runs on
  the plug-in's main loop (an idle source), one call at a time, with the
  result handed back to the waiting HTTP thread; a call that exceeds
  `call_timeout` returns an error to the client.

## Limitations (Phase 1a)

* Settings are a JSON file; the Preferences page and the Agent Activity dock
  are Phase 1b.
* No server-to-client notifications, progress or cancellation; a timed-out
  call keeps running in GAIMP until it finishes.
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
