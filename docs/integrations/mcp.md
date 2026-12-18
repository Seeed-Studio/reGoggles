# MCP

`integrations/mcp/` provides a Model Context Protocol server that exposes the
device's API to LLM and agent clients (Claude Code, Claude Desktop, or any MCP
client).

## Status

The MCP server is a **preview** integration in 0.1.0. It generates tools from
`api.manifest` and is smoke-tested against a device, but full tool coverage,
role filtering, and destructive-operation validation are ongoing; see
[Roadmap](/project/roadmap).

## How it works

The server runs on the host and talks to the device over the same HTTP API as
the console and Python SDK:

- one tool per device method (for example `camera.photo.capture` becomes
  `camera_photo_capture`), generated from `api.manifest` at startup;
- role filtering: each method is checked with `auth.check`, and methods the
  account cannot call are hidden; account methods (`auth.*`) and `bt.events`
  (which only works on the Bluetooth pipe) are never exposed;
- destructive methods (reboot, factory reset, OTA, etc.) are gated locally by
  default: the server returns a description of the call it would make and
  sends nothing to the device; they execute only with `--allow-destructive`;
- `camera_photo_capture` returns the image directly; `files_download` saves
  session files to the host.

## Run

Requires [uv](https://docs.astral.sh/uv/) and a reachable device:

```bash
REGOGGLES_HOST=<device-ip> REGOGGLES_PW=<password> \
  uv run integrations/mcp/regoggles_mcp.py
```

| Variable | Purpose |
| --- | --- |
| `REGOGGLES_HOST` | Device address (required; port defaults to 80) |
| `REGOGGLES_PW` / `REGOGGLES_PW_FILE` | Login password, or a file containing it |
| `REGOGGLES_TOKEN` | Long-lived device token instead of a password |
| `REGOGGLES_USER` | Login user (default `root`) |

Useful options include `--objects camera,sys` to limit the tool surface,
`--allow-destructive`, `--dry-run`, `--no-images`, and
`--max-result-kb 256`.

## Client configuration

Claude Code:

```bash
claude mcp add regoggles -e REGOGGLES_HOST=<device-ip> -e REGOGGLES_PW=<password> \
  -- uv run <repo>/integrations/mcp/regoggles_mcp.py
```

Claude Desktop and other JSON-configured clients:

```json
{
  "mcpServers": {
    "regoggles": {
      "command": "uv",
      "args": ["run", "<repo>/integrations/mcp/regoggles_mcp.py"],
      "env": {
        "REGOGGLES_HOST": "<device-ip>",
        "REGOGGLES_PW_FILE": "/home/<user>/.regoggles_pw"
      }
    }
  }
}
```

## Tests

The smoke test runs against a real device (takes and deletes two photos):

```bash
REGOGGLES_HOST=<device-ip> REGOGGLES_PW=<password> \
  uv run integrations/mcp/test_mcp.py
```

## Limitations

- Events are not subscribed; clients poll status methods.
- The server requires the device to be online at startup (the tool list comes
  from `api.manifest`).
- Method descriptions are maintained in the server; a new device method is
  still exposed, with a generic description.

See the [API](/api/) for the underlying object and method model.
