#!/usr/bin/env bash
# Build the HTML documentation site (VitePress; docs/ is the project root).
#
#   scripts/build-docs.sh             build into docs/.vitepress/dist (a dead link fails the build)
#   scripts/build-docs.sh serve        live preview with hot reload (edits, no install)
#   scripts/build-docs.sh preview [port] serve the built site (default port 8088, all interfaces)
#   scripts/build-docs.sh diagrams     regenerate every diagram (docs/diagrams/*.py) into docs/public/diagrams/
#
# Page addresses have no ".html" (clean URLs): a plain static file server does
# not resolve them — use `preview`, or any host that does.
#
# Dependencies are declared in docs/package.json and installed into
# docs/node_modules on first use (needs node and npm).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DOCS="$ROOT/docs"
MODE="${1:-build}"

cd "$ROOT"
case "$MODE" in
    build|serve|preview|diagrams) ;;
    *) echo "usage: $0 [build|serve|preview|diagrams]" >&2; exit 2 ;;
esac
if [ "$MODE" = diagrams ]; then
    sh docs/diagrams/build.sh
    exit 0
fi

if [ ! -x "$DOCS/node_modules/.bin/vitepress" ] || \
   [ "$DOCS/package-lock.json" -nt "$DOCS/node_modules/.package-lock.json" ]; then
    echo "docs: installing the documentation toolchain into $DOCS/node_modules"
    (cd "$DOCS" && npm ci --no-audit --no-fund) || (cd "$DOCS" && npm install --no-audit --no-fund)
fi

if [ "$MODE" = serve ]; then
    exec "$DOCS/node_modules/.bin/vitepress" dev "$DOCS"
fi
if [ "$MODE" = preview ]; then
    [ -f "$DOCS/.vitepress/dist/index.html" ] || { echo "docs: nothing built yet — run scripts/build-docs.sh first" >&2; exit 1; }
    exec "$DOCS/node_modules/.bin/vitepress" preview "$DOCS" --host 0.0.0.0 --port "${2:-8088}"
fi
"$DOCS/node_modules/.bin/vitepress" build "$DOCS"
echo "docs: site in $DOCS/.vitepress/dist/index.html — scripts/build-docs.sh preview serves it"
