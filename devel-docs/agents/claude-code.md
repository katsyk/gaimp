# Connecting Claude Code

[Claude Code](https://code.claude.com/docs/en/mcp) launches local MCP
servers as commands, so it uses the `gaimp-mcp` stdio shim. No token goes
into its configuration: the shim reads the token from the GAIMP config
folder each time it starts.

Status: **tested** (Claude Code 2.1, Linux). See "End-to-end check" below.

## Setup

### From GAIMP

Edit → Preferences → AI Agents → Connect an Agent → **Claude Code** →
**Connect**. GAIMP shows the command it is about to run and runs it
directly (no shell), with a 30-second timeout:

```sh
claude mcp add --scope user gaimp -- /path/to/bin/gaimp-mcp
```

If GAIMP runs with a non-default config folder (`GIMP3_DIRECTORY` is set),
it adds `--env GIMP3_DIRECTORY=<folder>` so the shim finds the same bridge.
If a different `gaimp` entry already exists, GAIMP runs
`claude mcp remove --scope user gaimp` first (it asks before doing so).

**Disconnect** runs `claude mcp remove --scope user gaimp`.

Claude Code writes the entry to `~/.claude.json` (or
`$CLAUDE_CONFIG_DIR/.claude.json`); GAIMP only reads that file to show the
status and never edits it.

### By hand

```sh
claude mcp add --scope user gaimp -- gaimp-mcp
```

`--scope user` makes it available in every project. Without it, Claude Code
adds it to the current project only (`--scope local`). The repository's
`.mcp.json` is the project-scope version for working on GAIMP itself.

Talking to the bridge over HTTP also works, but then the token is stored in
Claude Code's config, so prefer the shim:

```sh
claude mcp add --transport http gaimp http://127.0.0.1:39217/mcp \
  --header "Authorization: Bearer $(cat ~/.config/GAIMP/3.3/gaimp-mcp/token)"
```

## Verify

```sh
claude mcp list
```

`gaimp` should show as connected. `claude mcp list` starts the shim to check
it, which starts a headless GAIMP if none is running (it is stopped again
when the check ends). Inside Claude Code, `/mcp` shows the server and its
tools.

## Troubleshooting

* **"MCP server gaimp already exists"**: an entry with that name exists in
  the scope you used. `claude mcp remove --scope user gaimp` (or
  `--scope local`/`--scope project`), then add it again. GAIMP's Connect
  does this for you.
* **Failed to connect**: run the shim by hand, `gaimp-mcp --help`, then
  `gaimp-mcp` and type nothing; `headless.log` in the
  `gaimp-mcp` config folder shows why a headless GAIMP did not start.
  A cold start can take a while; set `MCP_TIMEOUT=120000` for Claude Code if
  it gives up first.
* **"Conflicting scopes" in `claude mcp list`, or "Not checked (folder not
  trusted)"**: you ran `claude` inside the GAIMP source tree, whose
  `.mcp.json` also defines a project-scope `gaimp` server (for GAIMP
  developers). Run `claude` from another folder, or trust the folder and use
  whichever entry you want; the user-scope one points at this install.
* **Tools are refused**: the bridge's permission level (Preferences → AI
  Agents) limits what any agent may do.
* **The row in GAIMP says "It has a "gaimp" server that runs something
  else"**: the entry points at a different shim (an older install, or just
  `gaimp-mcp` on `PATH`). Connect replaces it with this install's shim.
  If it runs something that is not `gaimp-mcp` at all, GAIMP did not add
  it: Connect still replaces it (the `claude mcp remove` is listed before
  anything runs), but Disconnect leaves it alone and tells you to remove it
  with `claude mcp remove --scope user gaimp` yourself.

## Remove by hand

```sh
claude mcp remove --scope user gaimp
```

## End-to-end check

Run for the Phase 2 pull request with Claude Code 2.1.355 on Linux (arm64):
a container with the installed GAIMP, a throwaway `HOME`, and
`settings.json` set to `{"enabled": true, "permission": "edit",
"export_dirs": ["<out dir>"]}`. Steps:

1. `claude mcp add --scope user gaimp --env GIMP3_DIRECTORY=<cfg> -- <prefix>/bin/gaimp-mcp`
   (the same argv the Connect button runs).
2. `claude -p "Using the gaimp MCP tools only: create a 200x200 image, fill
   it red, add a 10px blue border, export to <out dir>/out.png"
   --allowedTools mcp__gaimp`.

The shim started a headless `gaimp-console` by itself. The agent called
`new_image`, `fill_selection`, `select_all`, `select_rect` (subtract),
`fill_selection`, `select_none`, `render_view` and `export_image`, and the
Agent Activity log recorded each call as `claude-code/2.1.355`. The exported
PNG was decoded and checked pixel by pixel: 200x200, a 10-pixel `#0000ff`
frame (7600 pixels) and `#ff0000` inside (32400 pixels), with no other
colours. The token did not appear in `~/.claude.json`.
