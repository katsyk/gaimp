# AI Assistant dock

**Windows → Dockable Dialogs → AI Assistant** lets you ask an AI agent to
work on your images. It has two kinds of backend, both in its **Agent**
menu:

* **Agent CLIs** you already have, such as Claude Code ("bring your own
  agent"). GAIMP runs the CLI with your prompt and shows what the agent
  does. GAIMP stores no API key for these; the CLI signs in by itself.
* **Direct providers** (Anthropic API, OpenAI API, xAI API, Google Gemini
  API, and any OpenAI-compatible server such as Ollama): GAIMP's
  `gaimp-assistant` helper talks to the provider's API with a key you keep
  in the system keyring. See [providers.md](providers.md).

Either way the agent changes images through the GAIMP MCP bridge, the
same way it would from a terminal, so the bridge's permission level,
"Agent: <tool>" undo steps and the Agent Activity log apply. The rest of
this page is about the CLIs, except where it says otherwise.

## Before you start

For a direct provider, see [providers.md](providers.md#setting-up-a-provider)
instead. For an agent CLI:

1. Install the agent CLI and sign in to it as its own documentation says.
2. Connect it to GAIMP: Edit → Preferences → AI Agents → Connect an Agent →
   your CLI → **Connect** (see [mcp.md](mcp.md#connect-an-agent)).
3. Make sure the bridge is on (same Preferences page).

The dock lists every supported CLI in the **Agent** menu. One can be used
only when it is installed **and** connected to GAIMP. Otherwise the status
line says what is missing, and **Set Up…** opens Preferences → AI Agents.

## Using it

* Type what you want in the prompt box and press **Send** (or
  Ctrl+Enter).
* GAIMP puts one context line in front of your prompt so the agent knows
  what you are looking at, for example:

  ```
  [GAIMP context: active image ID 1 "photo.xcf", 1920x1080 px; selected layer IDs: 4, 7]
  ```

  The agent then uses the GAIMP tools (`list_images`, `fill_selection` and
  so on) to act. The context line contains IDs, names and sizes only.
* The view below shows the run as it streams: the agent's text, each tool
  call (tool name and a short form of its arguments), each tool result,
  errors, and a final summary (turns, cost and tokens when the CLI reports
  them).
* **Stop** ends the run (see "How the CLI is run").
* **Undo last agent step** undoes the image's last step, when that step
  is one an agent made. Every MCP tool call that changes an image is one
  undo step named "Agent: <tool>", so this is GAIMP's normal undo (Edit →
  Undo and the Undo History show the same steps). It works on the active
  image, or on the image the agent last changed. It is off while a run is
  going on, and when the image's last step is not an agent's. While a
  tool has unfinished work on the image (an open Free Select polygon, an
  uncommitted transform, a text being edited), the button does nothing
  and says "Finish or cancel the current tool first": it never commits
  or cancels your tool work for you. A tool that
  creates a new image (`new_image`) adds no undo step: close the image to
  get rid of it.
* **New conversation** forgets the conversation so far (see below).

**Ask AI Assistant…** in the Layers dialog's menu (right-click a layer)
and in the Image menu opens the dock with the prompt started, for
example `About layer "Background" (ID 2) in image "photo.xcf" (ID 1): `.
With a direct provider, the first request about that image also sends
the model a snapshot of it (see [providers.md](providers.md)).

### Conversations

With Claude Code, the next **Send** continues the same conversation
(`--resume <session id>`, using the session ID from the stream) until you
press **New conversation** or pick another agent. The other CLIs start a
new conversation on every Send, so put everything the agent needs in the
prompt.

The direct providers continue the conversation too: the helper keeps it
in a session file under `<GAIMP config dir>/agent-assistant/` (see
[providers.md](providers.md)).

## Supported agents

| Agent | Command GAIMP runs | Status |
| --- | --- | --- |
| Claude Code | `claude -p --output-format stream-json --verbose --allowedTools mcp__gaimp [--resume <id>] -- <prompt>` | tested with a real recording |
| Codex | `codex exec --json --skip-git-repo-check -- <prompt>` | parser tested with example output only |
| Grok Build | `grok --output-format streaming-json --single <prompt>` | parser tested with example output only |
| Gemini CLI | `gemini --output-format stream-json --prompt=<prompt>` | parser tested with example output only |
| Anthropic API, OpenAI API, xAI API, Google Gemini API, OpenAI-compatible server | `gaimp-assistant` (prompt on stdin, not in argv) | tested against local fake servers only, see [providers.md](providers.md) |

The prompt is always a single argument: after `--`, as the value of
`--prompt=`, or after `--single` (the prompt GAIMP sends always starts
with `[GAIMP context`; one that started with `-` would go in
`--single=<prompt>` instead). So a prompt that starts with `-`, or has
quotes, `$(...)` or newlines in it, can never be read as an option or run
as a command.

Because the prompt is a command-line argument, other users logged in to
the same computer can see it in the process list (`ps`) while the agent
runs. Do not put secrets in a prompt.

Each CLI's headless flags and its JSON-lines events come from its
documentation:

* Claude Code: [Run Claude Code programmatically](https://code.claude.com/docs/en/headless)
  and the [CLI reference](https://code.claude.com/docs/en/cli-reference)
  (`-p`, `--output-format stream-json`, which needs `--verbose`,
  `--allowedTools`, `--resume`).
* Codex: [Non-interactive mode](https://learn.chatgpt.com/docs/non-interactive-mode)
  (`codex exec --json`, `--skip-git-repo-check`), and the event types in
  [`codex-rs/exec/src/exec_events.rs`](https://github.com/openai/codex/blob/main/codex-rs/exec/src/exec_events.rs).
* Grok Build: [Headless mode](https://github.com/xai-org/grok-build/blob/main/crates/codegen/xai-grok-pager/docs/user-guide/14-headless-mode.md)
  and [headless scripting](https://docs.x.ai/build/cli/headless-scripting)
  (`--single`, `--output-format streaming-json`).
* Gemini CLI: [Headless mode](https://geminicli.com/docs/cli/headless)
  (`--prompt`, `--output-format stream-json`), and the event types in
  [`packages/core/src/output/types.ts`](https://github.com/google-gemini/gemini-cli/blob/main/packages/core/src/output/types.ts).

Events the dock does not know (a newer CLI version may add some) are
skipped, except that one whose type contains "error" is shown as an error.
So a newer CLI degrades to less detail, not to a broken view.

### Tool approval

Claude Code runs with `--allowedTools mcp__gaimp`, which lets it call the
GAIMP tools without asking. It does not let it use any other tool that
needs approval, such as shell commands or file edits. What the GAIMP tools
may do is still limited by the bridge's permission level (Preferences → AI
Agents).

GAIMP passes no approval flag to Codex, Grok Build or Gemini CLI. In
headless mode they apply their own configured approval policy, which may
refuse the GAIMP tool calls (the dock then shows the refusal as an error
row). To let them call the GAIMP tools, allow the `gaimp` MCP server in that
CLI's own configuration, as its documentation describes. GAIMP does not
change that configuration for you.

## How the CLI is run

* GAIMP finds the CLI the same way Connect an Agent does (`PATH`, then the
  usual install folders, if the folder and file belong to you or root and
  others cannot write to them).
* It runs it directly, never through a shell, in a new process group, with
  the same cleaned environment Connect an Agent uses (`PYTHONPATH`,
  `PYTHONHOME` and `GI_TYPELIB_PATH` removed, and library or data paths
  that point into a bundled GAIMP's own folder removed).
* The working folder is `<GAIMP config dir>/agent-assistant/` (created
  with mode 0700; GAIMP refuses to use it if it is a link or not yours).
  Files an agent writes "here" end up in that folder.
* The bridge token is never passed to the CLI: it is not in the arguments,
  the prompt or the environment, and it is never shown in the dock. The
  CLI reaches GAIMP through the MCP entry Connect an Agent added, and that
  entry's `gaimp-mcp` shim reads the token itself.
* The CLI's process group belongs to a small helper process GAIMP starts
  for each run: `/bin/sh` running a one-line script, with an empty
  environment, so it takes only a few hundred KB of memory and shows up
  as `sh` in the process list. The helper does nothing but wait; while it exists, the
  group's number cannot be given to anything else, so signals to the group
  reach only the CLI and what it started, even after the CLI has exited.
  If GAIMP crashes, the helper notices and kills the group.
* **Stop** sends SIGTERM to the whole group (the CLI and anything it
  started), then SIGKILL to the whole group one second later, whether or
  not the CLI has exited by then. Clicking Stop again before that sends
  SIGKILL at once. A run is stopped the same way after 30 minutes.
* When the CLI exits by itself, anything it left running in the group
  gets the same SIGTERM, then SIGKILL a second later. If something that
  left the group still holds the CLI's output open, the dock waits two
  seconds, stops the group, and stops reading two seconds after that.
* When the dock is closed or GAIMP quits during a run, GAIMP sends SIGTERM
  to the group, waits up to one second for the CLI to exit, then sends
  SIGKILL to the group before it goes on.
* Connect an Agent runs its commands the same way.
* Output is read as JSON lines without blocking the UI. A line longer than
  1 MiB, or one that is not a JSON object, shows as a single "Unparsed
  output" row with its start. The last few lines of the CLI's stderr are
  shown when it exits with an error.
* Every shown string is cleaned like in the Agent Activity dock: control
  characters become spaces, and bidirectional controls, zero-width
  characters and DEL/C1 controls become U+FFFD. Long text, arguments and
  results are shortened, and the view keeps at most the last 2000 rows.

## Limitations

* Codex, Grok Build and Gemini CLI were tested only with example streams
  written from their documentation, not with recordings of the real CLIs,
  and their approval settings are up to you (see "Tool approval").
* Of the CLIs, only Claude Code continues a conversation between Sends
  (the direct providers do too).
* The prompt is limited to 64 KiB.
* The dock does not show the agent's thinking, and does not show images
  that tools return (it shows `[image]` instead).
* One run at a time per dock.

## Tests

`app/tests/test-agent-assistant.c` (`meson test -C _build agent-assistant`)
feeds the recorded streams in `app/tests/files/agent-assistant/` through
each parser in pieces of 1 byte to 4 KiB and compares the rows with the
`.rows` files next to them. It also tests bad, cut-short and overlong
lines, NUL bytes and invalid UTF-8, the cleaning of bidirectional and
control characters, session IDs, the argument lists (including a prompt
that looks like options), and Stop against a fake CLI that ignores SIGTERM
and leaves a child process behind.

The direct providers' helper has its own tests; see
[providers.md](providers.md#tests).
