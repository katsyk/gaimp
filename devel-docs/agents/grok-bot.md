# Connecting Grok (the app, "Grok Bot")

Grok's custom connectors call MCP servers **from xAI's servers**, not from
your computer. They cannot launch the `gaimp-mcp` shim and cannot reach
`127.0.0.1`. The only way is to expose the bridge on a public HTTPS address,
which puts the image editor on your desktop on the internet behind one
bearer token.

GAIMP never does this by itself. The AI Agents page only shows the steps
(**Show Setup…** on the Grok Bot row); there is no Connect button.

Status: **not tested.** Whether the connector form accepts a static
`Authorization` header has not been verified. If it does not, do not use
this route (the bridge has no other authentication, and must not run
without its token).

## Setup

1. Preferences → AI Agents → Remote Connections: turn on **Accept remote
   connections** and add the tunnel's host name (for example
   `gaimp-example.trycloudflare.com`) to **Allowed Host Names**. Set the
   permission level to `read-only` or `edit`, never `full`. Restart GAIMP.
2. Run an HTTPS tunnel you control to `http://127.0.0.1:39217/mcp`, for
   example `cloudflared tunnel --url http://127.0.0.1:39217` or Tailscale
   Funnel. A tunnel client that connects over loopback needs no `bind`
   change.
3. In Grok: Connect apps → Add a custom connector → Remote HTTPS:
   * Server URL: `https://<your-tunnel-host>/mcp`
   * Header: `Authorization: Bearer <token>`, where `<token>` is the
     contents of `<GAIMP config folder>/gaimp-mcp/token`.

## Verify

From another machine: `curl -si https://<your-tunnel-host>/mcp` must answer
`401` without the header. Then the connector should list GAIMP's tools.

## Troubleshooting

* `403` with `Forbidden Host header`: the host name the tunnel forwards is
  not in Allowed Host Names (some tunnels rewrite `Host`; add the name the
  bridge actually receives). `Forbidden Origin` means the same for the
  `Origin` header.
* `401` (an `auth_failed` row in the Agent Activity dock): wrong token, or
  the token was regenerated (it changes only after a restart).

## Turn it off

Turn off **Accept remote connections**, restart GAIMP, stop the tunnel and
remove the connector. Regenerate the token if it was ever shared.
