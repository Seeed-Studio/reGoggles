"""reGogglesd — device-side application layer: REST/WebSocket over ubus.

Gateway daemon exposing the seven regoggles.* ubus objects as HTTP
(`POST /v1/call` — the one control entry, session and manifest included)
plus a WebSocket event bridge
(`GET /v1/events`). Contract: docs/api/index.md.
"""
# the release version and this build's identity come from _build.py, which
# setup.sh generates at every build from the repo state (regoggles_version,
# git commit, build date); the fallback is only for a checkout that never
# went through the SDK build
try:
    from ._build import (REGOGGLES_VERSION as __version__, REGOGGLES_BUILD,
                         REGOGGLES_COMMIT, REGOGGLES_DIRTY)
except ImportError:  # pragma: no cover - host/dev runs
    __version__ = "dev"
    REGOGGLES_BUILD = ""
    REGOGGLES_COMMIT = ""
    REGOGGLES_DIRTY = "1"


def publish_version() -> None:
    """Say which build this gateway is, where sysd's sys.versions reads every
    service: /var/regoggles/version/<name> = "<version> <build> <commit>
    <dirty> <exe> <pid>" (the pid makes the record live: sysd ignores one
    left by an earlier start)."""
    import os
    import sys
    os.makedirs("/var/regoggles/version", 0o755, exist_ok=True)
    dirty = "1" if REGOGGLES_DIRTY == "1" else "0"
    with open("/var/regoggles/version/regogglesd", "w") as f:
        f.write(f"{__version__} {REGOGGLES_BUILD} {REGOGGLES_COMMIT} {dirty} {sys.executable} {os.getpid()}\n")
