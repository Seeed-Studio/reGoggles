#!/usr/bin/env bash
# Manage the vendor patch sets on the Tina SDK checkout.
#
#   scripts/sdk-vendor-patches.sh --check    # report state (default)
#   scripts/sdk-vendor-patches.sh --apply    # apply whatever is missing
#   scripts/sdk-vendor-patches.sh --record   # write the state record
#
# The SDK is vendor content: this script edits it in place (git am), never
# the repository. Bundles live in tina-sdk/patches/ (gitignored).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${REGS_SDK_DIR:-$ROOT/build/tina-v861}"
PATCHES="${VENDOR_PATCH_DIR:-$ROOT/tina-sdk/patches}"
STATE="$ROOT/.regoggles-state"
BRANCH="product-ipc-v861-tina-stable"

die() { echo "ERROR: $*" >&2; exit 1; }
note() { echo "  $*"; }

[ -d "$SDK/.repo" ] || die "SDK checkout not found at $SDK"
mkdir -p "$STATE"

REPO="$SDK/.repo/repo/repo"
[ -x "$REPO" ] || REPO="$(command -v repo || true)"
[ -n "$REPO" ] || die "no usable repo launcher"

manifest_commit() { git -C "$SDK/.repo/manifests" rev-parse HEAD 2>/dev/null; }
gp1_applied()      { git -C "$SDK/bsp" log --format=%s -100 2>/dev/null | grep -q 'GeneralPatch1 at'; }
spl_applied() {
    local zip="$PATCHES/spl-0001-修复关机后重新开机部分 GPIO 不可用-SDK1.1.zip" tmp p rc
    [ -f "$zip" ] || return 1
    tmp="$(mktemp -d)"
    unzip -q "$zip" -d "$tmp" 2>/dev/null || { rm -rf "$tmp"; return 1; }
    p="$(find "$tmp" -name '*.patch' | head -1)"
    [ -n "$p" ] || { rm -rf "$tmp"; return 1; }
    git -C "$SDK/brandy/brandy-2.0/spl" apply --reverse --check "$p" >/dev/null 2>&1
    rc=$?
    rm -rf "$tmp"
    return $rc
}
buildfix_present() { grep -q 'Check if patch system is enabled before requiring Git' "$SDK/build/aw_patch.sh" 2>/dev/null; }

ensure_branch() {
    local detached
    detached="$("$REPO" forall -c 'git rev-parse --abbrev-ref HEAD' 2>/dev/null | grep -c '^HEAD$' || true)"
    if [ "${detached:-0}" -gt 0 ]; then
        echo "creating local branch $BRANCH in detached projects..."
        "$REPO" start "$BRANCH" --all
    fi
}

check() {
    local want actual
    want="$(sed -n 's/^SDK_MANIFEST_COMMIT=//p' "$ROOT/sdk-version.txt" | head -1)"
    actual="$(manifest_commit)"
    [ -n "$want" ] || die "sdk-version.txt has no SDK_MANIFEST_COMMIT"
    [ "$want" = "$actual" ] || die "manifest mismatch: want ${want:0:12}, got ${actual:0:12}"
    note "[ok] manifest ${actual:0:12}"
    if gp1_applied; then note "[ok] GeneralPatch1 applied"; else note "[--] GeneralPatch1 missing"; fi
    if spl_applied; then note "[ok] SPL standby patch applied"; else note "[--] SPL standby patch missing"; fi
    if buildfix_present; then note "[ok] build fix present"; else note "[--] build fix missing"; fi
}

apply_gp1() {
    local tar="$PATCHES/V861SDK1.1_GeneralPatch1.tar.gz" log="$STATE/generalpatch1.log"
    if gp1_applied; then note "[skip] GeneralPatch1 already applied"; return 0; fi
    [ -f "$tar" ] || die "missing $tar"
    ensure_branch
    rm -rf "$SDK/V861SDK1.1_GeneralPatch1"
    tar -xzf "$tar" -C "$SDK"
    ( cd "$SDK/V861SDK1.1_GeneralPatch1" && ./git_am_patch.sh ) 2>&1 | tee "$log"
    if ! grep -q 'git am patch fail repos: 0' "$log"; then
        die "GeneralPatch1 had failures — see $log (extracted tree kept for inspection)"
    fi
    rm -rf "$SDK/V861SDK1.1_GeneralPatch1"
}

apply_spl() {
    local zip="$PATCHES/spl-0001-修复关机后重新开机部分 GPIO 不可用-SDK1.1.zip" p tmp
    if spl_applied; then note "[skip] SPL standby patch already applied"; return 0; fi
    [ -f "$zip" ] || die "missing $zip"
    tmp="$(mktemp -d)"
    unzip -q "$zip" -d "$tmp"
    p="$(find "$tmp" -name '*.patch' | head -1)"
    [ -n "$p" ] || die "no .patch inside $zip"
    git -C "$SDK/brandy/brandy-2.0/spl" am -3 --keep-cr "$p" || die "SPL patch failed"
    rm -rf "$tmp"
}

apply_buildfix() {
    local zip="$PATCHES/修复删除 SDK .git 后编译失败问题.zip" p tmp
    if buildfix_present; then note "[skip] build fix already present in GeneralPatch1"; return 0; fi
    [ -f "$zip" ] || die "missing $zip"
    tmp="$(mktemp -d)"
    unzip -q "$zip" -d "$tmp"
    p="$(find "$tmp" -name '*.patch' | head -1)"
    [ -n "$p" ] || die "no .patch inside $zip"
    git -C "$SDK/build" am -3 --keep-cr "$p" || die "build fix failed"
    rm -rf "$tmp"
}

record() {
    {
        echo "# vendor patch state"
        echo "date=$(date -u +%FT%TZ)"
        echo "manifest=$(manifest_commit)"
        echo "release=$(sed -n 's/^SDK_RELEASE=//p' "$ROOT/sdk-version.txt" | head -1)"
        echo "branch=$BRANCH"
        echo "generalpatch1=$(gp1_applied && echo applied || echo missing)"
        echo "spl_standby=$(spl_applied && echo applied || echo missing)"
        echo "build_fix=$(buildfix_present && echo present || echo missing)"
        echo ""
        sha256sum "$PATCHES"/*.tar.gz "$PATCHES"/*.zip 2>/dev/null || true
    } > "$STATE/vendor-patches.txt"
    note "[record] $STATE/vendor-patches.txt"
    "$REPO" manifest -r -o "$STATE/sdk-manifest-pinned.xml" 2>/dev/null || true
}

case "${1:---check}" in
    --check)  check ;;
    --apply)  check; apply_gp1; apply_spl; apply_buildfix; record ;;
    --record) record ;;
    *) die "usage: $0 [--check|--apply|--record]" ;;
esac