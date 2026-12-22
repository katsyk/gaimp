# Connecting Gemini CLI

[Gemini CLI](https://geminicli.com/docs/tools/mcp-server/) launches local MCP
servers from `settings.json`, so it uses the `gaimp-mcp` stdio shim. No token
goes into its configuration.

Status: **not tested with a real Gemini CLI** (not installed on the
development machine). The config edit is covered by unit tests; see the
manual checklist below.

## Setup

### From GAIMP

GAIMP lists Gemini CLI when `gemini` is on `PATH` or `~/.gemini/settings.json`
exists (Antigravity also creates `~/.gemini`, so the folder alone does not
count). **Connect** adds the `gaimp` entry to `mcpServers` in
`~/.gemini/settings.json`, with the same rules as for Antigravity (see
[antigravity.md](antigravity.md)): other settings kept, `.bak` backup,
atomic write, plain JSON only, idempotent. **Disconnect** removes it.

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

### By hand

Add the entry above, optionally with `"timeout": 120000` for slow starts, or:

```sh
gemini mcp add -s user gaimp gaimp-mcp
```

(without `-s user` it goes into the project's `.gemini/settings.json`).

## Verify

```sh
gemini mcp list
```

or `/mcp` inside a session.

## Troubleshooting

* Settings with comments: Gemini CLI accepts them, GAIMP will not rewrite
  such a file; add the entry by hand.
* `headless.log` in the `gaimp-mcp` config folder shows why a headless GAIMP
  did not start.

## Remove by hand

```sh
gemini mcp remove -s user gaimp
```

## Manual checklist (maintainer, on a machine with the client installed)

Before starting: in Preferences → AI Agents, add `/tmp` to **Export
Folders** and restart GAIMP. At the default `edit` level the bridge only
writes files into those folders.

1. Install Gemini CLI and run it once.
2. Connect from GAIMP; check the diff; `~/.gemini/settings.json.bak` holds
   the old version.
3. `gemini mcp list` shows `gaimp` connected.
4. Ask it to "create a 200x200 image, fill it red, add a 10px blue border, export it to /tmp/out.png"; open the file.
5. Connect again: nothing to change. Disconnect: entry gone, other settings intact.
