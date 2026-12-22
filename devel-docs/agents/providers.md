# Direct providers in the AI Assistant dock

You can use the AI Assistant dock ([assistant.md](assistant.md)) without
installing an agent CLI. Pick a **direct provider** in its **Agent** menu,
and GAIMP talks to the provider's API itself through a small helper
program, `gaimp-assistant`:

| Agent menu entry | Provider ID | API used | Default model | Key |
| --- | --- | --- | --- | --- |
| Anthropic API | `anthropic` | Messages API (`/v1/messages`) | `claude-sonnet-5-5` | needed |
| OpenAI API | `openai` | Chat Completions (`/v1/chat/completions`) | `gpt-5` | needed |
| xAI API | `xai` | OpenAI-compatible Chat Completions at `https://api.x.ai/v1` | `grok-4` | needed |
| Google Gemini API | `gemini` | `generateContent` (`/v1beta/models/<model>:generateContent`) | `gemini-2.5-flash` | needed |
| OpenAI-compatible server | `openai-compatible` | Chat Completions at a base URL you set | none, you set it | optional |

The OpenAI-compatible entry is meant for local servers such as Ollama
(`http://127.0.0.1:11434/v1`), llama.cpp's `llama-server`
(`http://127.0.0.1:8080/v1`) or LM Studio (`http://127.0.0.1:1234/v1`),
and for any hosted service that speaks the same API.

**How well this is tested:** the wire format of every provider was written
from its public documentation and is tested only against local fake
servers that answer in that format (see "Tests"). None of the five was
run against the real service while this was written. Report anything that
does not work.

## Setting up a provider

1. Windows → Dockable Dialogs → AI Assistant, then pick the provider in
   the **Agent** menu.
2. Press **Provider…**. The dialog has:
   * **API key**: shows "Set (••••••••)" or "Not set". Paste a key into
     **New key** and press **Save Key** to set or replace it, or press
     **Clear Key** to remove it. The entry is emptied as soon as you press
     Save Key. A saved key can never be shown again, not even masked to
     its last characters: GAIMP never reads it back.
   * **Model**: empty means the default in the table above (shown greyed
     out in the field). The OpenAI-compatible server has no default.
   * **Server URL** (OpenAI-compatible only): the base URL, ending in
     `/v1` for most servers.
   * **Send images** (OpenAI-compatible only): tick it if the model takes
     image input. The other providers always get images.
   * **Test Connection**: lists the provider's models with your key and
     says whether your model is among them. It does not run the model and
     costs nothing with the providers listed here.
3. **Close** saves the model, URL and "Send images" setting in
   `<GAIMP config dir>/agent-assistant/providers.json` (mode 0600). That
   file never holds a key.

The status line under the Agent menu says what is still missing (the
helper, the key, the model or the URL) and "Ready: …" once the provider can
be used.

## What a run does

* **Send** runs `gaimp-assistant` with no arguments and writes one JSON
  request line to its stdin: the provider, model, URL, prompt (with the
  same `[GAIMP context …]` line the CLIs get), the image ID and the
  session ID. The prompt is not on the command line, so other users
  cannot see it in `ps`.
* The helper reads the key from the system keyring, connects to the GAIMP
  MCP bridge on 127.0.0.1 (the bridge must be on), asks it for its tools
  (`tools/list`), and gives them to the model in the provider's tool
  format.
* Every tool call the model makes goes to the bridge, exactly like a call
  from an agent CLI: the bridge's permission level applies, an edit is one
  "Agent: <tool>" undo step (so **Undo last agent step** works), and the
  call is in the Agent Activity dock with the client
  `gaimp-assistant/<version>`.
* The helper feeds each result back and repeats until the model answers
  without a tool call, for at most 20 rounds. Then it stops with "The run
  failed (error_max_turns)".
* `render_view` images go back to the model as image content (Anthropic,
  OpenAI, xAI, Gemini, and the OpenAI-compatible server with **Send
  images** on). For other models the tool result gets a note in place
  of the picture ("[1 image(s) not shown: this model is set up without
  vision]").
* **Ask AI Assistant…** (Layers dialog and Image menu): with a direct
  provider, the first request about that image also carries a snapshot.
  The helper calls `render_view` for the image (and layer) before the
  first model request and attaches the picture, if `render_view` is
  allowed at the bridge's permission level and the model takes images.
  A plain Send attaches a snapshot of the active image on the first turn
  of a conversation.
* The helper writes the same JSON-lines events as Claude Code's
  `stream-json` output, so the dock shows the run with the same rows:
  text, tool calls, tool results, errors and a summary with tokens.
* **Conversations:** the next Send continues the conversation until **New
  conversation**. The helper keeps the history (text and tool calls only,
  no images, no keys) in
  `<GAIMP config dir>/agent-assistant/sessions/<id>.json` (mode 0600). The
  file is deleted by nothing; remove the folder to forget old
  conversations.
* **Stop**, a second Stop, closing the dock, quitting GAIMP and a GAIMP
  crash end the helper exactly as they end a CLI: it runs in its own
  process group under the same keeper (see "How the CLI is run" in
  [assistant.md](assistant.md)). The provider sees a closed connection.

## Where the API key lives

Only in the system keyring:

| System | Keyring | How the helper uses it |
| --- | --- | --- |
| Linux and other freedesktop systems | Secret Service (GNOME Keyring, KWallet and others) through libsecret | the `secret-tool` program (package `libsecret-tools` on Debian and Ubuntu), attributes `service gaimp-assistant` and `provider <ID>`; the key is written to `secret-tool store` on stdin |
| macOS | the login Keychain | `/usr/bin/security`; service `gaimp-assistant`, account `<ID>`. The key is stored through `security -i` with the command on stdin, so it is never on a command line |
| Windows | Credential Manager | `CredReadW`, `CredWriteW` and `CredDeleteW` through ctypes, generic credential `gaimp-assistant/<ID>` for the current user |

If there is no keyring (no `secret-tool`, no Secret Service running, a
locked or refused keyring), GAIMP says so and refuses to store or use a
key. It never falls back to a file.

The key travels only this way: you paste it in the Provider dialog, GAIMP
puts it in a "set-key" request on the helper's stdin, and the helper
hands it to the keyring. On a run the helper reads it from the keyring
itself. GAIMP never has it again after Save Key. The key is never:

* in gimprc, `providers.json`, the session files or any other GAIMP file,
* on a command line or in an environment variable,
* in the dock, the Agent Activity log or `activity.jsonl`,
* in anything the helper prints. Every line it writes, and every request
  body it sends to the provider, is passed through a filter that replaces
  the key and the bridge token with `[redacted]`. So a tool result that
  happened to contain one would not leak it.

GAIMP wipes its own copies of the request with zeros when it is done with
them. It cannot wipe the text GTK keeps for the entry field or the copies
inside json-glib and Python. Those stay in memory until it is reused.

## The bridge token

The helper reads the bridge's address and token file from
`<GAIMP config dir>/gaimp-mcp/server.json` and the token file it names,
the same way the `gaimp-mcp` stdio shim does, and sends the token only to
the bridge on 127.0.0.1. GAIMP never passes the token to the helper. The
token is in the redaction filter, so it is never sent to a provider and
never printed.

## Network rules

* The Anthropic, OpenAI, xAI and Gemini endpoints are fixed `https://`
  URLs.
* For the OpenAI-compatible server, GAIMP refuses to send a key over plain
  `http://` to anything but the local machine (`127.0.0.1`, `::1`,
  `localhost`). It also refuses a URL with a user name or password in it.
* Redirects are never followed, so a key cannot be resent to another
  host.
* System proxy settings (`https_proxy` and so on) are used for the hosted
  providers, but never for the local machine.
* A 429 or 5xx answer is retried twice. GAIMP waits for the
  `Retry-After` time, but never more than 10 seconds.
* A provider request times out after 300 seconds, a tool call after 900.

## Errors

The dock shows a provider error as one error row, for example:

* "Anthropic rejected the API key (HTTP 401) (invalid x-api-key). Set a new
  key in Provider… and use Test connection." (also for 403)
* "… is rate limiting requests or the account is out of quota (HTTP 429)
  …"
* "… had a server error (HTTP 503) … Try again later."
* "… answered "not found" (HTTP 404) … Check the model name and the base
  URL."
* "… sent an answer that is not valid JSON."
* "Cannot reach … at 127.0.0.1:11434: Connection refused"
* "The GAIMP MCP bridge is not running …"

The text in brackets is the provider's own error message, cut to 300
characters and cleaned like every other row. The helper never prints a
Python traceback.

## The helper protocol

`gaimp-assistant` (installed next to `gaimp-mcp`, in GAIMP's `bin`
folder) reads one JSON object on one line from stdin, at most 1 MiB:

```
{"mode": "run" | "test" | "has-key" | "set-key" | "clear-key",
 "provider": "anthropic", "model": "…", "base_url": "…", "vision": true,
 "config_dir": "…", "session_id": "<32 hex>", "image_id": 1, "layer_id": 2,
 "snapshot": true, "prompt": "…", "max_turns": 20,
 "providers": ["anthropic", …],   // has-key only
 "key": "…"}                      // set-key only
```

It writes JSON lines to stdout:

```
{"type":"system","subtype":"init","session_id":"…","model":"Anthropic · claude-…"}
{"type":"assistant","message":{"content":[{"type":"text","text":"…"},
  {"type":"tool_use","id":"…","name":"…","input":{…}}]}}
{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"…",
  "content":"…","is_error":false}]}}
{"type":"result","subtype":"success","is_error":false,"num_turns":2,
 "duration_ms":…,"usage":{"input_tokens":…,"output_tokens":…},"session_id":"…"}
{"type":"error","message":"…"}                  // a failure, safe to show
{"type":"key","provider":"anthropic","set":true} // the key modes
{"type":"test","ok":true,"message":"…"}         // test
```

The exit status is 0 after a handled failure (an `error` event was
written) and 1 after an unexpected one. The dock adds no "exited with
status" row when an error was already shown. `max_turns` is capped at 50.

`GAIMP_ASSISTANT_KEYRING` (`secret-tool`, `security`, `wincred` or `none`)
picks a keyring backend. It is meant for tests; `none` behaves like a
system without a keyring.

## Limitations

* **Tested only against fakes.** Anthropic, OpenAI, xAI, Gemini and the
  OpenAI-compatible servers (Ollama, llama.cpp, LM Studio) were not run
  against the real services. Model names change; set the model in
  Provider… if the default is refused.
* The macOS Keychain and Windows Credential Manager code was tested only
  against fakes of `security` and of `advapi32` on Linux. The
  `secret-tool` code was tested against a fake `secret-tool`, never
  against a real Secret Service.
* libsecret is used through `secret-tool` only, not through the GI
  `Secret` bindings.
* On Windows there is no keeper process: Stop ends the helper process
  itself (the helper starts no child processes there), but a GAIMP crash
  may leave the helper running until its current request ends. None of
  this, nor finding `python.exe`, was tested on Windows.
* No streaming: text appears per model turn, not word by word.
* OpenAI uses Chat Completions, not the Responses API.
* The dock does not show the images that tools return.
* The helper keeps at most 4 MiB of history per conversation and drops
  the oldest turns beyond that.

## Tests

`plug-ins/gaimp-mcp/tests/test_assistant.py` (part of
`meson test -C _build gaimp-mcp`) runs the real helper against:

* a real GAIMP MCP bridge in the test process with a fake tool backend
  (`echo`, `render_view`, a failing tool), so tool calls, undo-group
  names, permission levels and `activity.jsonl` are the bridge's own;
* a fake provider server (`http.server` on 127.0.0.1) that speaks the
  Anthropic, OpenAI/xAI/OpenAI-compatible and Gemini wire formats,
  including tool calls, images, 401, 403, 429 with `Retry-After`, 503
  retries, and malformed JSON;
* fake `secret-tool` and `security` programs on an isolated `PATH`, and a
  fake `advapi32` for the Windows code. The real user keyring is never
  used.

After each run the tests check that the key and the bridge token appear
nowhere: not in stdout, stderr, the session file, `activity.jsonl`, or any
request the fake provider received (apart from the key in the provider's
own auth header).

`app/tests/test-agent-assistant.c` tests the request lines GAIMP builds
(the prompt and the key are never in argv) and the parsing of the
helper's answers. A unit test in `test_assistant.py` checks that the
dock's list of providers, default models and "needs a key" flags match
the helper's.
