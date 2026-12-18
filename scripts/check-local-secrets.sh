#!/usr/bin/env bash
# Block local-only facts and credentials from entering git.
#
#   scripts/check-local-secrets.sh --staged     # pre-commit (default)
#   scripts/check-local-secrets.sh <paths...>   # explicit files
#
# Literal strings to block live in .local/secret-patterns (gitignored), one
# per line. Generic credential shapes are always blocked.
set -uo pipefail

ROOT="$(git rev-parse --show-toplevel 2>/dev/null)" || {
    echo "secret-check: not inside a git repository" >&2
    exit 2
}
cd "$ROOT"

staged=1
if [ "${1:-}" = "--staged" ] || [ $# -eq 0 ]; then
    mapfile -t files < <(git diff --cached --name-only --diff-filter=ACMR)
else
    staged=0
    files=("$@")
fi

if [ "${#files[@]}" -eq 0 ]; then
    echo "secret-check: nothing staged"
    exit 0
fi

fail=0

# 1. Local-only paths must never be staged, even with -f.
for f in "${files[@]}"; do
    case "$f" in
        AGENTS.local.md|.local/*|*.local|*.local.md)
            echo "BLOCKED local-only path: $f" >&2
            fail=1
            ;;
    esac
done

# 2. Added lines only (context/removed lines are irrelevant); $@ = extra pathspecs.
added_lines() {
    local d paths
    if [ "$#" -gt 0 ]; then
        paths=("$@")
    else
        paths=("${files[@]}")
    fi
    if [ "$staged" = 1 ]; then d="$(git diff --cached -U0 -- "${paths[@]}" 2>/dev/null)"
    else d="$(git diff -U0 -- "${paths[@]}" 2>/dev/null)"; fi
    printf '%s\n' "$d" | grep '^+' | grep -v '^+++' || true
}
added="$(added_lines)"

# Translation tables (an i18n/ directory) are UI text: a label there may be
# called "password". Vendored upstream trees (third_party/) carry their own
# test keys and test scripts. Only the credential-word shape skips them; a
# key, a token, an sshpass(1) call and the local literal list are checked
# everywhere.
code="$(added_lines ':(exclude,glob)**/i18n/**' ':(exclude,glob)**/third_party/**')"
tables="$(added_lines ':(glob)**/i18n/**')"

# 3. Literal patterns from the local, gitignored list.
if [ -f .local/secret-patterns ]; then
    while IFS= read -r pat; do
        [ -z "$pat" ] && continue
        case "$pat" in \#*) continue ;; esac
        if printf '%s\n' "$added" | grep -Fq -e "$pat"; then
            echo "BLOCKED: a local secret pattern appears in the staged diff (value redacted)" >&2
            fail=1
        fi
    done < .local/secret-patterns
fi

# 4. Generic credential shapes (placeholders such as <...> or `<...>` are allowed).
generic_cred='(^|[^A-Za-z0-9_])(password|passwd|passphrase|psk)[[:space:]]*[:=][[:space:]]*[^<`[:space:]#]'
generic_rest='(BEGIN [A-Z0-9 ]*PRIVATE KEY|wpa_passphrase[[:space:]]|(^|[^A-Za-z0-9_])sshpass[[:space:]]|ghp_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|AKIA[0-9A-Z]{16}|xox[baprs]-[A-Za-z0-9-]{10,})'
generic="(${generic_cred}|${generic_rest})"
# ...but code shapes are not secrets (app phase carries C credential
# handling): a credential param annotated with a whole-word type name,
# or assigned a C/code expression (empty literal, NULL, a function call
# or array access) is legitimate; real leaks are non-empty literals and
# still match below. JS shapes join the exemption (bench 2026-11-17):
# `psk=$("cpsk").value` (DOM read) and `{ssid:ssid,psk:psk}` (value is
# the bare key word itself, JS shorthand) are code, not secrets. A
# non-keyword identifier value (psk: <something-else>) is still blocked.
# TypeScript shapes join the exemption: `password: string,` (type annotation),
# `password === X` (a comparison, not an assignment), `row?.password` /
# `obj.password` (a property read) and `psk: AP_PSK }` (an upper-case constant; a
# literal would sit on the line that defines it) are code as well.
annot='(password|passwd|passphrase|psk)[[:space:]]*[:=][[:space:]]*((str|int|bool|float|bytes|dict|list|tuple|set|None|Optional|Any|string)[[:space:]]*[,)=]|""[,;)]?|NULL[,;)]?|\==*[[:space:]]*[^"'\''=\`[:space:]]|[A-Za-z_][A-Za-z0-9_]*[.?;([]|[A-Z][A-Z0-9]*_[A-Z0-9_]*[[:space:]]*[,});]|(\$\(|document\.|window\.)|(psk|password|passwd|passphrase)[[:space:]]*[,;}])'
hits="$(printf '%s\n' "$code" | grep -E -- "$generic" | grep -Ev -- "$annot" || true)"
hits="${hits}$(printf '%s\n' "$tables" | grep -E -- "$generic_rest" || true)"
if [ -n "$hits" ]; then
    echo "BLOCKED: credential-shaped text in the staged diff (value redacted)" >&2
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    cat >&2 <<'EOF'

Move the value to AGENTS.local.md or .local/ (both gitignored), keep a
placeholder in the tracked file, then re-stage. Do not use --no-verify.
EOF
    exit 1
fi

echo "secret-check: PASS (${#files[@]} file(s))"
