#!/usr/bin/env python3
# /// script
# requires-python = ">=3.10"
# dependencies = ["mcp>=2,<3"]
# ///
"""Host test of regoggles_mcp.py against a real glasses (takes one photo, deletes it)."""
import asyncio
import json
from contextlib import AsyncExitStack
import os
import sys
import tempfile

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client

SERVER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "regoggles_mcp.py")
FAILED = []


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + (f": {detail}" if detail and not ok else ""))
    if not ok:
        FAILED.append(name)


def text_of(res):
    return "\n".join(c.text for c in res.content if getattr(c, "type", "") == "text")


class Server:
    def __init__(self, *args):
        self.args = args

    async def __aenter__(self):
        params = StdioServerParameters(command="uv", args=["run", SERVER, *self.args], env=dict(os.environ))
        self._stack = AsyncExitStack()
        read, write = await self._stack.enter_async_context(stdio_client(params))
        session = await self._stack.enter_async_context(ClientSession(read, write))
        await session.initialize()
        return session

    async def __aexit__(self, *exc):
        return await self._stack.__aexit__(*exc)


async def main():
    if not os.environ.get("REGOGGLES_HOST"):
        sys.exit("REGOGGLES_HOST (and REGOGGLES_PW or REGOGGLES_TOKEN) must point at the glasses")
    tmp = tempfile.mkdtemp(prefix="regoggles-mcp-test-")
    async with Server() as s:
        tools = (await s.list_tools()).tools
        names = {t.name for t in tools}
        check("tools listed", len(names) > 100, str(len(names)))
        check("auth and the BLE-pipe method are not tools", not any(n.startswith("auth_") for n in names) and "bt_events" not in names)
        check("the download tool is there", "files_download" in names)
        gated = [t.name for t in tools if t.annotations and t.annotations.destructive_hint]
        check("destructive tools are marked", {"sys_poweroff", "sys_factory_reset", "ota_install_local", "files_delete"} <= set(gated), str(sorted(gated)))
        ro = [t.name for t in tools if t.annotations and t.annotations.read_only_hint]
        check("read tools are marked", {"sys_info", "camera_list", "files_list"} <= set(ro) and "capture_start" not in ro)
        schema = next(t for t in tools if t.name == "capture_start").input_schema
        check("argument types come from the manifest", schema["properties"]["types"].get("type") == "array"
              and schema["properties"]["duration_s"].get("type") in ("integer", "number")
              and "segment_s" in schema["properties"], json.dumps(schema)[:200])

        res = await s.call_tool("sys_info", {})
        info = json.loads(text_of(res))
        check("sys_info", not res.is_error and "serial" in info and "fw_version" in info, text_of(res)[:120])
        print("     device", info.get("model"), info.get("serial"), info.get("fw_version"))

        res = await s.call_tool("camera_list", {})
        cams = json.loads(text_of(res)).get("cameras", [])
        check("camera_list", not res.is_error and len(cams) == 2, text_of(res)[:120])

        res = await s.call_tool("sys_poweroff", {})
        check("a destructive method only describes itself", text_of(res).startswith("[gated]"), text_of(res)[:160])

        res = await s.call_tool("tof_start", {})
        check("a device refusal comes back as a tool error", res.is_error and "404" in text_of(res), text_of(res)[:160])

        res = await s.call_tool("camera_photo_capture", {"cam": 0})
        kinds = [getattr(c, "type", "") for c in res.content]
        check("photo returns text and a JPEG image", not res.is_error and "image" in kinds
              and next(c for c in res.content if getattr(c, "type", "") == "image").mime_type == "image/jpeg", str(kinds))
        photo = json.loads(text_of(res))
        check("photo is full resolution", photo.get("w", 0) >= 1920 and photo.get("bytes", 0) > 20000, text_of(res)[:160])
        session = photo.get("id")

        res = await s.call_tool("files_download", {"id": session, "name": photo.get("file"), "dest_dir": tmp})
        check("files_download saves the file", not res.is_error and os.path.getsize(os.path.join(tmp, f"{session}-{photo.get('file')}")) == photo.get("bytes"),
              text_of(res)[:160])

        res = await s.call_tool("log_tail", {"name": "media-pipeline", "lines": 5})
        check("log_tail", not res.is_error and len(json.loads(text_of(res)).get("lines", [])) <= 5, text_of(res)[:160])

    async with Server("--dry-run", "--objects", "camera,sys") as s:
        tools = (await s.list_tools()).tools
        check("--objects narrows the tool list", len(tools) == 31 and {t.name.split("_")[0] for t in tools} <= {"camera", "sys", "files"},
              str(len(tools)))
        res = await s.call_tool("sys_reboot", {"mode": "normal"})
        check("dry-run describes the call", text_of(res) == '[dry-run] would call regoggles.system sys.reboot with {"mode": "normal"}', text_of(res))

    async with Server("--allow-destructive", "--dry-run") as s:
        res = await s.call_tool("sys_poweroff", {})
        check("with --allow-destructive nothing is gated", text_of(res).startswith("[dry-run]"), text_of(res)[:160])

    async with Server("--allow-destructive", "--no-images") as s:
        res = await s.call_tool("files_delete", {"id": session})
        check("--allow-destructive runs the method (the test photo session is deleted)", not res.is_error and json.loads(text_of(res)).get("ok") is True,
              text_of(res)[:160])
        res = await s.call_tool("camera_photo_capture", {"cam": 1})
        photo = json.loads(text_of(res))
        check("--no-images returns the photo's description only", not res.is_error and len(res.content) == 1, text_of(res)[:160])
        res = await s.call_tool("files_delete", {"id": photo.get("id")})
        check("second test photo deleted", not res.is_error, text_of(res)[:160])

    viewer = os.environ.get("REGOGGLES_VIEWER_TOKEN")
    if viewer:
        saved = {k: os.environ.pop(k, None) for k in ("REGOGGLES_PW", "REGOGGLES_PW_FILE", "REGOGGLES_TOKEN")}
        os.environ["REGOGGLES_TOKEN"] = viewer
        try:
            async with Server() as s:
                tools = (await s.list_tools()).tools
                names = {t.name for t in tools}
                check("a viewer token gets only the read methods",
                      {"sys_info", "files_list", "capture_status"} <= names and not ({"sys_reboot", "capture_start", "files_delete", "camera_list"} & names)
                      and all(t.annotations and t.annotations.read_only_hint for t in tools if t.name != "files_download")
                      and "files_download" in names, str(sorted(names)))
        finally:
            os.environ.pop("REGOGGLES_TOKEN", None)
            for k, v in saved.items():
                if v is not None:
                    os.environ[k] = v

    async with Server() as s:
        res = await s.call_tool("sys_info", {})
        check("the glasses are still there", not res.is_error and json.loads(text_of(res)).get("serial") == info.get("serial"), text_of(res)[:120])

    print("%d failed" % len(FAILED) if FAILED else "all passed")
    return 1 if FAILED else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
