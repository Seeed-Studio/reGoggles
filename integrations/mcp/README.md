# reGoggles MCP server

English | [简体中文](README.zh-CN.md)

Lets an LLM (Claude Code, Claude Desktop, or any MCP-capable client) call the glasses' capabilities directly: check status, read temperatures, take photos, record video, fetch files.
The server runs **on your computer** and uses the glasses' HTTP interface (the same path as the two consoles and the Python SDK); nothing needs to change on the glasses.

- The tool list is generated at startup from the glasses' `api.manifest`: **one tool per method**, named after the method with dots replaced by underscores (`camera.photo.capture` → `camera_photo_capture`). Parameters and types come from the manifest; descriptions come from a table inside this server.
- **Filtered by role**: each method is checked against the glasses with `auth.check`, and methods the account (root or another user logged in with a password, or an agent token from the token file) is not allowed to call do not appear in the tool list.
- **Account methods are not exposed** (`auth.*`: the server logs in itself, and password changes, pairing tokens and SSH keys are not handed to the model); `bt.events` only works on the Bluetooth pipe and is not exposed either.
- Methods that reboot, erase data, install firmware or switch a link off are marked destructive: **by default the server only replies with what it would do and does not run them**; start it with `--allow-destructive` to actually run them (the client will still ask the user to confirm based on the annotation). Read-only methods are marked with `readOnlyHint`.
- `camera_photo_capture` returns the photo directly as image content; an extra `files_download` tool saves session files (MP4, WAV, rgimu, photos) to the computer.

## Running

Requires [uv](https://docs.astral.sh/uv/) (dependencies are declared in the script header; `mcp` is installed automatically on the first run). The glasses must be reachable from this computer and **online at startup**.

```sh
REGOGGLES_HOST=<board-ip> REGOGGLES_PW=<password> \
    uv run integrations/mcp/regoggles_mcp.py
```

| Environment variable | Meaning |
|---|---|
| `REGOGGLES_HOST` | Address of the glasses (required). Port defaults to 80; `REGOGGLES_PORT` changes it |
| `REGOGGLES_PW` | Login password; alternatively `REGOGGLES_PW_FILE` points to a file containing a single line with the password (by default `~/.regoggles_pw` is used, permission 600). User name defaults to root; `REGOGGLES_USER` changes it |
| `REGOGGLES_TOKEN` | Use a long-lived token instead of a password (one line of the glasses' `/etc/regogglesd/tokens`; the role follows the token). If it is given, the password is ignored |

The token obtained at login is valid for 12 hours; once it expires the server logs in again with the password and retries once. When the server exits it logs out the session.

| Option | Effect |
|---|---|
| `--objects camera,sys` | Expose only these method prefixes (camera, sys, sensor, wifi, io, tof, ...). Default is all; with the root account that is more than 130 tools, so narrow it down if that is too many |
| `--allow-destructive` | Actually run destructive methods |
| `--dry-run` | Every call only replies with what would be called and sends nothing (to see what the model would do) |
| `--no-images` | Taking a photo only returns the description, not the image |
| `--max-result-kb 256` | Size limit for a single reply; anything larger is truncated (`REGOGGLES_MCP_MAX_RESULT_KB`) |

The server only writes logs to stderr (one line at startup: model, serial number, firmware, identity, number of tools).

## Client configuration

Claude Code:

```sh
claude mcp add regoggles -e REGOGGLES_HOST=<board-ip> -e REGOGGLES_PW=<password> \
    -- uv run <repo-path>/integrations/mcp/regoggles_mcp.py
```

Claude Desktop / other clients configured with JSON (`claude_desktop_config.json`):

```json
{
  "mcpServers": {
    "regoggles": {
      "command": "uv",
      "args": ["run", "<repo-path>/integrations/mcp/regoggles_mcp.py"],
      "env": {
        "REGOGGLES_HOST": "<board-ip>",
        "REGOGGLES_PW_FILE": "/home/<user>/.regoggles_pw"
      }
    }
  }
}
```

To try the tools by hand first, use [MCP Inspector](https://github.com/modelcontextprotocol/inspector):

```sh
REGOGGLES_HOST=<board-ip> REGOGGLES_PW=<password> \
    npx @modelcontextprotocol/inspector uv run integrations/mcp/regoggles_mcp.py
```

## Rules the model sees

The server includes instructions telling the model: results are the glasses' own JSON; `capture_start` is accepted immediately, so poll `capture_status` until `closed`; `files_list` lists sessions and `files_download` fetches files; 404 means the module is absent, 409 means busy (already recording, thermal level 3), 501 means not supported on this unit; check `sys_thermal` / `sys_temp` first to see whether the device is hot.

Calls the glasses refuse (wrong arguments, wrong state) are returned as tool errors, with the glasses' own message and the HTTP status code.

## Testing

`test_mcp.py` runs against real glasses: the tool list (count, account methods absent, read-only / destructive annotations, argument types), `sys_info`, `camera_list`, a destructive method only replying with the plan, a device 404 returned as an error, a photo returned as an image (full resolution), `files_download` saving to disk, `log_tail`, `--objects` narrowing, `--dry-run`, `--allow-destructive` actually running (deleting the test photos' sessions), `--no-images`, and the glasses still responding. It takes two photos and deletes their sessions.

```sh
REGOGGLES_HOST=<board-ip> REGOGGLES_PW=<password> uv run integrations/mcp/test_mcp.py
```

When `REGOGGLES_VIEWER_TOKEN=<a token with the viewer role>` is set, one more section is tested: a viewer token only gets the read-only methods (the token must be added to the glasses' token file beforehand and removed after the test).

## Not done yet

- No event subscription: to wait for something to finish, poll the status methods.
- The server cannot start when the glasses are offline (the tool list comes from the glasses).
- The table of method descriptions is maintained by hand in the server; a method newly added on the glasses that has no description is still exposed (treated as a "write", with only the method name as its description).
