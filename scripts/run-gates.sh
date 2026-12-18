#!/usr/bin/env bash
# Mechanical gates for an outgoing change. Judgment lives in the skills.
set -uo pipefail
cd "$(dirname "$0")/.."

fail=0

for f in setup.sh scripts/*.sh .githooks/pre-commit; do
    [ -f "$f" ] || continue
    echo "── bash -n $f"
    bash -n "$f" || fail=1
done

if ! git diff --cached --quiet 2>/dev/null; then
    echo "── local-secret scan (staged)"
    scripts/check-local-secrets.sh --staged || fail=1
fi

if git diff --cached --name-only 2>/dev/null | grep -qE '^(tina-sdk|build|out)/'; then
    echo "ERROR: SDK/build output is staged — unstage it." >&2
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    echo "run-gates: FAIL" >&2
    exit 1
fi
echo "run-gates: PASS"
