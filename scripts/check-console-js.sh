#!/usr/bin/env bash
# node --check the <script> blocks of each static page (real files, each
# checked in isolation — concatenating pages would collide on globals).
#   scripts/check-console-js.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
for f in console.html term.html; do
	P="$ROOT/packages/regoggles-console-debug/files/$f"
	[ -f "$P" ] || continue
	OUT="$(mktemp /tmp/js.XXXXXX.js)"
	trap 'rm -f "$OUT"' EXIT
	python3 - "$P" "$OUT" <<'PY'
import re, sys
page, out = sys.argv[1], sys.argv[2]
js = "\n\n".join(re.findall(r"<script>(.*?)</script>",
                            open(page, encoding="utf-8").read(), re.S))
open(out, "w").write(js)
PY
	node --check "$OUT"
	echo "  $f: JS OK ($(wc -c <"$OUT") bytes)"
done
echo "console-js: PASS"
