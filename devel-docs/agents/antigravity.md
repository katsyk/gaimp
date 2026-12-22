# Connecting Antigravity

[Antigravity](https://antigravity.google/docs/mcp) launches local MCP
servers from `mcp_config.json`, so it uses the `gaimp-mcp` stdio shim. No
token goes into its configuration.

Status: **not tested with a real Antigravity** (not installed on the
development machine). The config edit is covered by unit tests; see the
manual checklist below.

## Where the file is

* Global: `~/.gemini/config/mcp_config.json`. Older releases used
  `~/.gemini/antigravity/mcp_config.json`; GAIMP uses whichever exists, and
  the new path when both or neither do.
* Project: `.agents/mcp_config.json` (this repository has one).

## Setup

### From GAIMP

Edit → Preferences → AI Agents → Connect an Agent → **Antigravity** →
**Connect**. GAIMP shows the change, saves `mcp_config.json.bak` (`0600`),
and writes the file atomically with the `gaimp` entry under `mcpServers`:

```json
{
  "mcpServers": {
    "gaimp": {
      "command": "/path/to/bin/gaimp-mcp",
      "args": []
    }
  }
}
```

* Other servers and other top-level keys are kept, in order. The file is
  re-indented with two spaces.
* An existing `gaimp` entry keeps its other keys (such as `disabled`); its
  `serverUrl`/`url`/`headers` are dropped because it becomes a command
  entry.
* The file must be plain JSON. With comments, trailing commas or duplicate
  keys GAIMP refuses to rewrite it (that would lose the comments) and asks
  you to edit by hand.
* Connecting twice changes nothing.

**Disconnect** removes the `gaimp` entry.

### By hand

Add the entry above, or (if your Antigravity has it) `agy mcp add`.
In the app, the MCP store's "Manage MCP Servers" → "View raw config" opens
the same file.

## Verify

```sh
agy mcp list
```

In the app: the "…" menu at the top of the agent panel → MCP Servers →
Manage MCP Servers; refresh, and `gaimp` should list its tools.

## Troubleshooting

* Antigravity does not always pick up edits while running: refresh the MCP
  panel or restart it.
* `headless.log` in the `gaimp-mcp` config folder shows why a headless GAIMP
  did not start.

## Remove by hand

Delete the `gaimp` entry from `mcpServers`.

## Manual checklist (maintainer, on a machine with the client installed)

Before starting: in Preferences → AI Agents, add `/tmp` to **Export
Folders** and restart GAIMP. At the default `edit` level the bridge only
writes files into those folders.

1. Install Antigravity and open it once (it creates `~/.gemini/config`).
2. GAIMP → Preferences → AI Agents → Connect an Agent: the Antigravity row
   says "Not connected." and names the right file.
3. Connect; check the diff; accept. If `mcp_config.json` existed before,
   `mcp_config.json.bak` holds the old version.
4. The MCP panel shows `gaimp` and its tools.
5. Ask the agent to "create a 200x200 image, fill it red, add a 10px blue border, export it to /tmp/out.png"; open the file.
6. Connect again: nothing to change. Disconnect: the entry is gone, other servers are still there.
