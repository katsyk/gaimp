# Using GAIMP from the xAI API

The xAI API's remote MCP tool (`{"type": "mcp", "server_url": ...}` in the
Responses API, `xai_sdk.tools.mcp(...)` in Python) is called **from xAI's
servers**. Like the Grok app, it can only reach GAIMP through a public
HTTPS address, which exposes the image editor on your desktop behind one
bearer token. GAIMP never turns this on by itself; the AI Agents page only
shows the snippet (**Show Setup…** on the xAI API row).

Status: **not tested.** xAI documents the tool's `authorization` field
only as "a token that will be set in the Authorization header", without
saying whether it adds the `Bearer ` prefix, so passing `"Bearer " + token`
there could end up as `Bearer Bearer …`. The tool also takes extra headers
(`headers` in the REST API, `extra_headers` in `xai_sdk`), so the example
leaves `authorization` out and sets the whole
`Authorization: Bearer <token>` header itself, which is what GAIMP's bridge
expects. See xAI's remote MCP tools documentation
(<https://docs.grok.com/developers/tools/remote-mcp.md>).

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
               extra_headers={"Authorization": "Bearer " + token})],
)
chat.append(user("Create a 200x200 image, fill it red and show it to me."))
print(chat.sample().content)
```

with `GAIMP_TOKEN_FILE=<GAIMP config folder>/gaimp-mcp/token`. Use
`allowed_tool_names` to limit which GAIMP tools the model may call.

## Verify

The Agent Activity dock shows each call as it arrives. A wrong or missing
token shows up as an `auth_failed` row (HTTP `401`); a host name that is
not in Allowed Host Names gets HTTP `403 Forbidden Host header` and leaves
no row.

## Turn it off

Turn off **Accept remote connections**, restart GAIMP and stop the tunnel.
Regenerate the token if it was ever exposed.
