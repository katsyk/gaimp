# Using GAIMP from the xAI API

The xAI API's remote MCP tool (`{"type": "mcp", "server_url": ...}` in the
Responses API, `xai_sdk.tools.mcp(...)` in Python) is called **from xAI's
servers**. Like the Grok app, it can only reach GAIMP through a public
HTTPS address, which exposes the image editor on your desktop behind one
bearer token. GAIMP never turns this on by itself; the AI Agents page only
shows the snippet (**Show Setup…** on the xAI API row).

Status: **not tested.** xAI documents `authorization` only as "a token
that will be set in the Authorization header"; it does not say whether it
adds the `Bearer ` prefix. GAIMP's bridge accepts only
`Authorization: Bearer <token>`, so the example passes `"Bearer " + token`.
If the Agent Activity dock shows `auth_failed` rows, try the bare token.

## Setup

1. Expose the bridge exactly as in [grok-bot.md](grok-bot.md), steps 1-2
   (remote connections on, tunnel host in Allowed Host Names, a tunnel to
   `127.0.0.1:39217`, permission `read-only` or `edit`).
2. Pass it as a tool, reading the token from the file at run time rather
   than pasting it into code:

```python
import os, pathlib
from xai_sdk import Client
from xai_sdk.chat import user
from xai_sdk.tools import mcp

token = pathlib.Path(os.environ["GAIMP_TOKEN_FILE"]).read_text().strip()

client = Client(api_key=os.environ["XAI_API_KEY"])
chat = client.chat.create(
    model="grok-4.7",
    tools=[mcp(server_url="https://<your-tunnel-host>/mcp",
               server_label="gaimp",
               authorization="Bearer " + token)],
)
chat.append(user("Create a 200x200 image, fill it red and show it to me."))
print(chat.sample().content)
```

with `GAIMP_TOKEN_FILE=<GAIMP config folder>/gaimp-mcp/token`. Use
`allowed_tools` to limit which GAIMP tools the model may call.

## Verify

The Agent Activity dock shows each call as it arrives. A wrong or missing
token shows up as an `auth_failed` row (HTTP `401`); a host name that is
not in Allowed Host Names gets HTTP `403 Forbidden Host header` and leaves
no row.

## Turn it off

Turn off **Accept remote connections**, restart GAIMP and stop the tunnel.
Regenerate the token if it was ever exposed.
