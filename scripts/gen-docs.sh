#!/usr/bin/env bash
# Generate SDK reference docs from docstrings (pdoc).
#
#   scripts/gen-docs.sh [outdir]     # default: .regoggles-state/sdk-docs
#
# Docstrings are the single source of truth for the Python API surface;
# generated HTML is an artifact (gitignored default) — regenerate on
# demand, publish when there is a place to publish. Host SDK modules
# (sdk/python) join the module list as they land.
# Requires: pip3 install --user pdoc
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/.regoggles-state/sdk-docs}"
cd "$ROOT/packages"
PYTHONPATH=regoggles/src exec python3 -m pdoc -o "$OUT" \
	regoggles regoggles.ubus_wire regoggles.client regoggles.ws
echo "sdk docs: $OUT/index.html"
