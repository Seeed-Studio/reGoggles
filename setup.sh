#!/bin/bash
# reGoggles overlay for the pristine Tina SDK (regoggles board, EVT2 hardware, rv64).
#
# Layers this repo onto build/tina-v861 (a symlink to tina-sdk/tina-v861):
#   board config + SPL + OpenWrt target + RTOS, then our text patches,
#   then regenerates OpenWrt's .config from the target defconfig.
#
# The SDK is never edited by hand and never committed. No application feed
# is installed in this phase.
#
# Usage:
#   ./setup.sh             restore SDK base + overlay + patches
#   ./setup.sh --sync      same (the fast path mp calls)
#   ./setup.sh --restore-base  reset the SDK to the recorded vendor base
#   ./setup.sh --unlink    alias for --restore-base
#   ./setup.sh --defconfig regenerate OpenWrt .config from the target defconfig
#   ./setup.sh --cleanup   delete SDK build artifacts (overlay kept)
#   ./setup.sh --reset     clear local build state and old patch stamps
#   ./setup.sh build [--with-mcu | --no-mcu]
#                          the whole image in one non-interactive run:
#                          optional MCU build + base restore + overlay +
#                          lunch + make + pre-pack + pack + verify
#                          (MCU builds run by default when the host has both
#                          arm-none-eabi-gcc and PlatformIO; --no-mcu uses
#                          firmware-bundle as-is)
#                          (artifact out/v861/regoggles/openwrt/
#                           v881m3-wb2_linux_regoggles_uart0.img, log teed to
#                          .regoggles-state/build.log; the swu comes from
#                          scripts/build-swu.sh)
#   ./setup.sh --pre-pack  after make, before pack: kernel modules into the
#                          rootfs + re-cut rootfs.img + verify (mp and build do it)
#
# Source mode (inside a lunched SDK shell) defines mp:
#   source <repo-root>/setup.sh
#   mp

set -euo pipefail

# ── source mode ──────────────────────────────────────────────────────────
if [[ "${BASH_SOURCE[0]}" != "${0}" ]]; then
    _REGS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    mp() {
        "$_REGS_DIR/setup.sh" --sync || return $?
        ( cd "${TINA_TOPDIR:-$_REGS_DIR/build/tina-v861}" && make "$@" &&
          "$_REGS_DIR/setup.sh" --pre-pack && pack "$@" )
    }
    echo "reGoggles: mp = overlay sync + make + modules->rootfs + pack"
    return 0 2>/dev/null || true
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SDK_DIR="${REGS_SDK_DIR:-$SCRIPT_DIR/build/tina-v861}"
STATE_DIR="$SCRIPT_DIR/.regoggles-state"
CHIP="v861"
BOARD="regoggles"
MODE="${1:-setup}"

die() { echo "ERROR: $*" >&2; exit 1; }
need_sdk() { [ -d "$SDK_DIR" ] || die "SDK not found at $SDK_DIR (set REGS_SDK_DIR or fetch it first)."; }
note() { echo "  $*"; }

if [ "$#" -gt 0 ]; then
    shift
fi
WITH_MCU="${REGOOGLES_REBUILD_MCU:-auto}"
while [ "$#" -gt 0 ]; do
    case "$1" in
        --with-mcu) WITH_MCU=1 ;;
        --no-mcu)   WITH_MCU=0 ;;
        *)          die "unknown option: $1" ;;
    esac
    shift
done
case "$MODE" in
    --with-mcu|--no-mcu)
        die "$MODE is only valid after 'build': run './setup.sh build $MODE'"
        ;;
esac

restore_sdk_base() {
    need_sdk
    if [ ! -f "$SDK_DIR/.regoggles-sdk-base.json" ]; then
        echo "  [sdk-base] no snapshot found; recording vendor-patched HEADs"
        python3 "$SCRIPT_DIR/scripts/sdk_base.py" --sdk "$SDK_DIR" snapshot --from-heads \
            || die "cannot record SDK base; run scripts/sdk-vendor-patches.sh --apply on a clean SDK first"
    fi
    python3 "$SCRIPT_DIR/scripts/sdk_base.py" --sdk "$SDK_DIR" restore
}

rsync_dir() {
    local src="$1" dst="$2"
    [ -d "$src" ] || { note "[skip] missing dir: $src"; return 0; }
    mkdir -p "$dst"
    rsync -a --exclude='.git' "$src/" "$dst/"
}
# our board files are mirrored: a file removed from the repo must disappear
# from the SDK too (plain rsync never deletes — S46stream lived on for weeks,
# and the renamed usbnet init stayed next to S80usbnet)
rsync_dir_mirror() {
    local src="$1" dst="$2"
    [ -d "$src" ] || { note "[skip] missing dir: $src"; return 0; }
    mkdir -p "$dst"
    rsync -a --delete --exclude='.git' "$src/" "$dst/"
}

rsync_file() {
    local src="$1" dst="$2"
    [ -e "$src" ] || { note "[skip] missing file: $src"; return 0; }
    mkdir -p "$(dirname "$dst")"
    rsync -a --exclude='.git' "$src" "$dst"
}

# load_script_check <etc/init.d dir> — rcS's rc_load_script starts every
# whitespace-separated word of load_script.conf that names a file carrying
# the rc.common shebang, comment lines included, and rcS matches its own
# grep line: such a word is rcS restarting itself forever.
load_script_check() {
    local d="$1" w
    [ -f "$d/load_script.conf" ] || return 0
    for w in $(cat "$d/load_script.conf"); do
        [ -f "$d/$w" ] && grep -q '#!/bin/sh /etc/rc.common' "$d/$w" \
            && die "load_script.conf names an init script ($w): rc_load_script starts every word of this file"
    done
    return 0
}
# ── SDK baseline checks ──────────────────────────────────────────────────
# The PY32 bridge's protocol numbers live in three places — the MCU firmware
# (mcu/py32-i2c-proxy/src/py32_proto.h), the kernel driver's header and
# otad's — and an upgrade talks past the MCU when they drift: compare the
# values they share.
py32_proto_check() {
    local mcu="$SCRIPT_DIR/mcu/py32-i2c-proxy/src/py32_proto.h"
    [ -f "$mcu" ] || return 0
    local name a f b
    for name in PY32_HDR_SIZE PY32_PAGE_SIZE PY32_SLOT_A_BASE PY32_SLOT_B_BASE \
                PY32_SLOT_SIZE PY32_IMG_MAGIC PY32_CT_MAGIC PY32_CT_HDR_SIZE \
                PY32_BOOT_VERSION PY32_REG_FW_STATE PY32_REG_CMD PY32_REG_UID PY32_CMD_STAY_BOOT \
                PY32_CMD_CONFIRM PY32_CMD_ROLLBACK PY32_REG_OTA_STATE PY32_REG_OTA_ERROR \
                PY32_REG_OTA_OFFSET PY32_REG_OTA_SIZE PY32_REG_OTA_CMD PY32_REG_OTA_DATA \
                PY32_REG_OTA_CRC PY32_REG_OTA_BUFLEN PY32_OTA_CMD_BEGIN PY32_OTA_CMD_FINALIZE \
                PY32_OTA_CMD_ABORT PY32_OTA_CMD_ACTIVATE PY32_OTA_CMD_FLASH \
                PY32_T_FLASH_MS PY32_T_ERASE_MS PY32_T_STOP_US; do
        # "|| true": a header that lacks the define makes grep exit 1, and
        # under pipefail that would end the script without a word
        a=$(grep -E "^[[:space:]]*#define[[:space:]]+$name[[:space:]]" "$mcu" | head -1 | awk '{print $3}' | tr -d uU || true)
        [ -n "$a" ] || die "$mcu: $name not found"
        for f in "$SCRIPT_DIR/bsp/drivers/misc/py32-i2c-bridge/py32-i2c-bridge.h" \
                 "$SCRIPT_DIR/packages/regoggles-otad/src/py32_ota.h"; do
            b=$(grep -E "^[[:space:]]*#define[[:space:]]+$name[[:space:]]" "$f" 2>/dev/null | head -1 | awk '{print $3}' | tr -d uU || true)
            [ -n "$b" ] || continue
            [ "$((a))" = "$((b))" ] || die "$f: $name=$b but the firmware says $a"
        done
    done
}

pin_check() {
    local pinned actual
    pinned="$(sed -n 's/^SDK_MANIFEST_COMMIT=//p' "$SCRIPT_DIR/sdk-version.txt" 2>/dev/null | head -1)"
    [ -n "$pinned" ] || die "sdk-version.txt has no SDK_MANIFEST_COMMIT."
    actual="$(git -C "$SDK_DIR/.repo/manifests" rev-parse HEAD 2>/dev/null || true)"
    [ "$actual" = "$pinned" ] || die "SDK manifest mismatch: pinned ${pinned:0:12}, actual ${actual:0:12}."
    note "[pin] manifest ${pinned:0:12} OK"
}

vendor_patch_check() {
    # no pipe here: under pipefail a fast-exiting grep -q gets git killed by
    # SIGPIPE and the pipeline reports failure although the patch is present
    local subjects
    subjects="$(git -C "$SDK_DIR/bsp" log --format=%s -50 2>/dev/null)" || true
    [[ "$subjects" == *GeneralPatch1* ]] ||
        die "vendor GeneralPatch1 is not applied. Run: scripts/sdk-vendor-patches.sh --apply"
    note "[vendor] GeneralPatch1 present"
}

# ── our patches: strict apply against the restored SDK base ──────────────
apply_patch_dir() {
    local patch_dir="$1"
    [ -d "$patch_dir" ] || return 0
    local p bn
    while IFS= read -r p; do
        [ -n "$p" ] || continue
        bn=$(basename "$p")
        if patch -p1 --reverse --dry-run --fuzz=0 -d "$SDK_DIR" < "$p" >/dev/null 2>&1; then
            die "$bn is already applied; restore the SDK base before overlaying"
        fi
        patch -p1 --dry-run --batch --fuzz=0 -d "$SDK_DIR" < "$p" >/dev/null 2>&1 \
            || die "$bn does not apply cleanly to the restored SDK base"
        patch -p1 --batch --fuzz=0 -d "$SDK_DIR" < "$p"
        note "[apply] $bn"
    done < <(find "$patch_dir" -maxdepth 1 -type f -name '*.patch' -print | LC_ALL=C sort)
}

write_overlay_lock() {
    local lock="$STATE_DIR/overlay.lock"
    {
        printf 'source_branch=%s\n' "$(git -C "$SCRIPT_DIR" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"
        printf 'source_commit=%s\n' "$(git -C "$SCRIPT_DIR" rev-parse HEAD 2>/dev/null || echo unknown)"
        printf 'sdk_base_sha256=%s\n' "$(sha256sum "$SDK_DIR/.regoggles-sdk-base.json" | cut -d' ' -f1)"
        find "$SCRIPT_DIR/patches" -type f -name '*.patch' -print | LC_ALL=C sort | while IFS= read -r p; do
            sha256sum "$p"
        done
    } > "$lock"
}

build_mcu_bundle() {
    case "$WITH_MCU" in
        0|no|false)
            echo "### [0] MCU firmware: skipped (--no-mcu); using firmware-bundle" | tee -a "$LOG"
            return 0
            ;;
        1|yes|true)
            echo "### [0] MCU firmware (PY32 + SAMD21)"
            "$SCRIPT_DIR/scripts/build-mcu-firmware.sh" >> "$LOG" 2>&1 \
                || build_fail "mcu firmware" "$LOG"
            return 0
            ;;
        auto)
            if command -v arm-none-eabi-gcc >/dev/null 2>&1 && \
               { command -v pio >/dev/null 2>&1 || command -v platformio >/dev/null 2>&1; }; then
                echo "### [0] MCU firmware (PY32 + SAMD21)"
                "$SCRIPT_DIR/scripts/build-mcu-firmware.sh" >> "$LOG" 2>&1 \
                    || build_fail "mcu firmware" "$LOG"
            else
                echo "### [0] MCU firmware: host tools unavailable; using prebuilt firmware-bundle" | tee -a "$LOG"
            fi
            return 0
            ;;
        *)
            die "invalid REGOOGLES_REBUILD_MCU value: $WITH_MCU"
            ;;
    esac
}

regen_openwrt_defconfig() {
    local ow_tree="$SDK_DIR/openwrt/openwrt"
    local ow_defconf="$SDK_DIR/openwrt/target/$CHIP/$CHIP-$BOARD/defconfig"
    [ -f "$ow_tree/Config.in" ] && [ -f "$ow_defconf" ] || return 0
    if [ -z "${LICHEE_TOP_DIR:-}" ] && [ -f "$SDK_DIR/out/$CHIP/$BOARD/openwrt/.buildconfig" ]; then
        # shellcheck disable=SC1090
        source "$SDK_DIR/out/$CHIP/$BOARD/openwrt/.buildconfig"
    fi
    if [ -n "${LICHEE_TOP_DIR:-}" ]; then
        ( cd "$ow_tree" && cp "$ow_defconf" .config && make defconfig ) \
            >> "$STATE_DIR/defconfig.log" 2>&1 \
            || die "make defconfig failed — see $STATE_DIR/defconfig.log"
        note "[defconfig] .config regenerated"
    else
        echo "  [warn] no Tina env (LICHEE_TOP_DIR) — .config not regenerated;" >&2
        echo "  [warn] run once inside envsetup+lunch, then re-run ./setup.sh --sync." >&2
    fi
}

# ── build: the one-shot image build (what build-once.sh used to be) ──────
# Non-interactive from a clean shell: the overlay, the Tina env + lunch, make,
# the pre-pack module step, pack, then the artifact checks. Output is teed to
# the build log; a failure prints the log tail. The interactive form is `mp`
# (source this file) — same steps minus the final checks.
build_image() {
    LOG="$STATE_DIR/build.log"
    mkdir -p "$STATE_DIR"
    exec 0</dev/null   # never block on prompts (lunch chip selection)
    printf '\n=== setup.sh build %s ===\n' "$(date -Is)"
    build_mcu_bundle
    echo "### [0b] restore SDK base"
    restore_sdk_base >> "$LOG" 2>&1 || build_fail "SDK base restore" "$LOG"
    echo "### [1] overlay (no Tina env yet)"
    REGOOGLES_SKIP_RESTORE=1 "$SCRIPT_DIR/setup.sh" >> "$LOG" 2>&1 || build_fail "setup" "$LOG"
    echo "### [2] Tina env + lunch"
    (
        # envsetup.sh trips over -u/-o pipefail (pop_var_context): relax for it
        set +euo pipefail
        cd "$SDK_DIR" && source build/envsetup.sh && lunch v861-regoggles-tina
    ) >> "$LOG" 2>&1 || build_fail "envsetup/lunch" "$LOG"
    echo "### [3] regenerate the OpenWrt .config inside the env"
    "$SCRIPT_DIR/setup.sh" --defconfig >> "$LOG" 2>&1 || build_fail "defconfig" "$LOG"
    echo "### [4] make + pre-pack + pack"
    (
        set +euo pipefail
        cd "$SDK_DIR" && source build/envsetup.sh >/dev/null 2>&1 && lunch v861-regoggles-tina >/dev/null 2>&1
        make -j"$(nproc)" && "$SCRIPT_DIR/setup.sh" --pre-pack && pack
    ) >> "$LOG" 2>&1 || build_fail "make/pack" "$LOG"
    grep -q "pre-pack\] .* kernel modules in rootfs.img verified" "$LOG" \
        || build_fail "pre-pack verification line missing" "$LOG"
    echo "### [5] artifact + rv64"
    OUT="$SDK_DIR/out/$CHIP/$BOARD/openwrt"
    IMG="$OUT/v881m3-wb2_linux_regoggles_uart0.img"
    [ -f "$IMG" ] || build_fail "artifact-name (expected $IMG — a v861_*/evt name means the env was not lunched)" "$LOG"
    grep -q 'export LICHEE_ARCH=riscv64' "$OUT/.buildconfig" || build_fail "rv64 (LICHEE_ARCH)" "$LOG"
    VMLINUX="$(find "$SDK_DIR/out/$CHIP/$BOARD" -type f -name vmlinux -print -quit)"
    BUSYBOX="$(find "$SDK_DIR/out/$CHIP/$BOARD" -type f -name busybox -print -quit)"
    { [ -n "$VMLINUX" ] && LC_ALL=C readelf -h "$VMLINUX" 2>/dev/null | grep -q 'Class:.*ELF64'; } \
        || build_fail "rv64 (vmlinux ELF64)" "$LOG"
    { [ -n "$VMLINUX" ] && LC_ALL=C readelf -h "$VMLINUX" 2>/dev/null | grep -q 'Machine:.*RISC-V'; } \
        || build_fail "rv64 (vmlinux RISC-V)" "$LOG"
    { [ -n "$BUSYBOX" ] && LC_ALL=C readelf -h "$BUSYBOX" 2>/dev/null | grep -q 'Class:.*ELF64'; } \
        || build_fail "rv64 (busybox ELF64)" "$LOG"
    { [ -n "$BUSYBOX" ] && LC_ALL=C readelf -h "$BUSYBOX" 2>/dev/null | grep -q 'Machine:.*RISC-V'; } \
        || build_fail "rv64 (busybox RISC-V)" "$LOG"
    { [ -n "$BUSYBOX" ] && LC_ALL=C readelf -l "$BUSYBOX" 2>/dev/null | grep -q '/lib/ld-musl-riscv64.so.1'; } \
        || build_fail "musl ABI (busybox interpreter)" "$LOG"
    ls -lh --time-style=+"%F %T" "$IMG"
    echo "### BUILD OK  (log: $LOG)"
}

build_fail() {
    echo "### $1 FAILED"
    echo "--- log tail ($2) ---"
    tail -30 "$2"
    exit 1
}

if [ "$MODE" = "build" ] || [ "$MODE" = "--build" ]; then
    need_sdk
    build_image
    exit 0
fi

# ── restore base / unlink / cleanup / reset ──────────────────────────────
if [ "$MODE" = "--restore-base" ]; then
    restore_sdk_base
    exit 0
fi
if [ "$MODE" = "--unlink" ]; then
    need_sdk
    restore_sdk_base
    exit 0
fi
if [ "$MODE" = "--defconfig" ]; then
    need_sdk
    mkdir -p "$STATE_DIR"
    regen_openwrt_defconfig
    exit 0
fi
if [ "$MODE" = "--cleanup" ]; then
    need_sdk
    rm -rf "$SDK_DIR/out" "$SDK_DIR/openwrt/openwrt/tmp" \
           "$SDK_DIR/openwrt/openwrt/staging_dir" "$SDK_DIR/openwrt/openwrt/build_dir"
    echo "SDK build artifacts removed (overlay kept)."
    exit 0
fi
if [ "$MODE" = "--reset" ]; then
    rm -rf "$STATE_DIR"
    echo "Cleared $STATE_DIR (patches re-evaluated next run)."
    exit 0
fi

# ── pre-pack: kernel modules into the rootfs, re-cut the squashfs, verify ─
# Tina's mkkernel.sh runs modules_install into the STAGING root, but the
# rootfs squashfs is cut from the build_dir root, whose /lib/modules was
# filled only at the first build: every image before 2026-12-04 shipped the
# first build's vin_v4l2/sc1220iot/vl53l9/wq7036 .ko (the bench's overlay
# copies hid it). Sync, re-cut with OpenWrt's own Image/mkfs/squashfs
# options (pack links openwrt/rootfs.img as rootfs.fex), then refuse to
# pack an image whose modules differ from what this build produced.
if [ "$MODE" = "--pre-pack" ]; then
    need_sdk
    OWRT="$SDK_DIR/out/$CHIP/$BOARD/openwrt"
    TDIR="$OWRT/build_dir/target/root-$CHIP-$BOARD"
    SDIR="$OWRT/staging_dir/target/root-$CHIP-$BOARD"
    MKFS="$(command -v mksquashfs)"   # the SDK's mksquashfs4 has no lz4
    KVER="$(ls "$SDIR/lib/modules" | head -1)"
    [ -d "$TDIR" ] && [ -d "$SDIR/lib/modules/$KVER" ] && [ -x "$MKFS" ] \
        || die "pre-pack: no build yet (run make first)"
    rsync -a "$SDIR/lib/modules/" "$TDIR/lib/modules/"
    # opkg's database: Tina unpacks the packages into the rootfs without
    # recording them, so /usr/lib/opkg/status was empty — no way to see which
    # version of which package is installed, and nothing for an opkg-installed
    # ipk to differ from. Write the stanzas from the built .ipk files (a package
    # counts as installed when its files are in the rootfs).
    STATUS="$TDIR/usr/lib/opkg/status"
    INFO="$TDIR/usr/lib/opkg/info"
    mkdir -p "$TDIR/usr/lib/opkg/info"
    : > "$STATUS"
    rm -f "$INFO"/*.control "$INFO"/*.list   # a renamed package leaves its old ledger behind
    NOW="$(date +%s)"
    for ipk in "$OWRT/staging_dir/packages/$CHIP-$BOARD/"*.ipk; do
        [ -f "$ipk" ] || continue
        ctl="$(tar -xzOf "$ipk" ./control.tar.gz 2>/dev/null | tar -xzOf - ./control 2>/dev/null)" \
            || continue
        name="$(printf '%s\n' "$ctl" | sed -n 's/^Package: *//p')"
        # || true: a package with directories only (no file to look up) and
        # a grep cut short by head are not errors under pipefail
        files="$(tar -xzOf "$ipk" ./data.tar.gz 2>/dev/null | tar -tzf - 2>/dev/null | grep -v '/$' | sed 's#^\./##' || true)"
        first="$(printf '%s\n' "$files" | head -1)"
        [ -n "$first" ] && [ -e "$TDIR/$first" ] || continue
        printf '%s\nStatus: install user installed\nInstalled-Time: %s\n\n' \
            "$(printf '%s\n' "$ctl" | grep -v '^Status:\|^Installed-Time:')" "$NOW" >> "$STATUS"
        # what opkg keeps per package: its control stanza and file list, so
        # "opkg files <pkg>" knows what the image shipped
        printf '%s\n' "$ctl" > "$INFO/$name.control"
        printf '%s\n' "$files" > "$INFO/$name.list"
    done
    # init scripts this repo no longer ships: Tina unpacks base-files from an
    # ipk that is not rebuilt because a file was deleted upstream, so the
    # stale copy stays in the rootfs and in the package's file list
    for legacy in etc/init.d/S46stream; do    # started a vendor rtsp_stream that is not in the image
        rm -f "$TDIR/$legacy"
        for lst in "$INFO"/*.list; do
            [ -f "$lst" ] && sed -i "\#^$legacy\$#d" "$lst"
        done
    done
    load_script_check "$TDIR/etc/init.d"
    # firmware the image ships for the device's own chips (companion, MCU
    # modules): gitignored firmware-bundle/ with a MANIFEST, one line per
    # target — "<target> <version> <rootfs path> <sha256>" — written by
    # scripts/firmware-bundle.sh. The device offers the file when a chip runs
    # another version (ota.wq.status → bundled, update_available).
    BUNDLE="$SCRIPT_DIR/firmware-bundle"
    if [ -f "$BUNDLE/MANIFEST" ]; then
        rm -rf "$TDIR/usr/share/regoggles/firmware"    # only what the manifest lists
        mkdir -p "$TDIR/usr/share/regoggles/firmware"
        : > "$TDIR/etc/regoggles/bundled-firmware"
        while read -r b_tgt b_ver b_path b_sha _b_rest; do
            [ -n "${b_sha:-}" ] || continue
            [ "$(sha256sum "$BUNDLE/$(basename "$b_path")" | cut -d' ' -f1)" = "$b_sha" ] \
                || die "pre-pack: bundled $b_tgt firmware does not match the manifest sha256"
            cp "$BUNDLE/$(basename "$b_path")" "$TDIR/$b_path"
            printf '%s %s %s %s\n' "$b_tgt" "$b_ver" "$b_path" "$b_sha" >> "$TDIR/etc/regoggles/bundled-firmware"
        done < "$BUNDLE/MANIFEST"
        note "[pre-pack] bundled firmware: $(wc -l < "$TDIR/etc/regoggles/bundled-firmware") target(s)"
    fi
    # the kernel modules' srcversions as built: sys.versions compares the
    # loaded modules (/sys/module) and the files under /lib/modules with it
    MODS="$TDIR/etc/regoggles/module-versions"
    : > "$MODS"
    for ko in "$TDIR/lib/modules/$KVER/"*.ko; do
        printf '%s %s\n' "$(basename "$ko" .ko)" "$(modinfo -F srcversion "$ko" 2>/dev/null)" >> "$MODS"
    done
    # our Python files get this build's time as mtime: the package files carry
    # the SDK epoch, and an unchanged byte count between two images would let
    # a .pyc left in the overlay (mtime + size is all CPython checks) run the
    # PREVIOUS image's code after an A/B update
    BD="$(sed -n 's/^REGOOGLES_BUILD_DATE=//p' "$TDIR/etc/regoggles_version" | head -1)"   # YYYYMMDDTHHMMSSZ
    BUILD_EPOCH="$(date -u -d "${BD:0:4}-${BD:4:2}-${BD:6:2} ${BD:9:2}:${BD:11:2}:${BD:13:2}Z" +%s 2>/dev/null || date +%s)"
    find "$TDIR/usr/lib/python3.10/site-packages/regoggles" \
         "$TDIR/usr/lib/python3.10/site-packages/regogglesd" -name '*.py' \
         -exec touch -d "@$BUILD_EPOCH" {} + 2>/dev/null
    note "[pre-pack] opkg status: $(grep -c '^Package:' "$STATUS") packages ($(ls "$INFO" | grep -c '\.list$') with file lists); $(wc -l < "$MODS") kernel modules"
    # lz4, not xz: rootfs pages are evicted and faulted back under the recording's memory pressure; xz cost milliseconds per block in the faulting thread
    fakeroot "$MKFS" "$TDIR" "$OWRT/rootfs.img" \
        -nopad -noappend -root-owned -comp lz4 -Xhc -b 256k \
        -p '/dev d 755 0 0' -p '/dev/console c 600 0 0 5 1' \
        -processors "$(nproc)" -no-progress > /dev/null
    CHK="$(mktemp -d)"
    unsquashfs -q -d "$CHK" -f -n "$OWRT/rootfs.img" "lib/modules/$KVER" >/dev/null 2>&1 \
        || { rm -rf "$CHK"; die "pre-pack: cannot read lib/modules from rootfs.img"; }
    for ko in "$SDIR/lib/modules/$KVER/"*.ko; do
        cmp -s "$CHK/lib/modules/$KVER/$(basename "$ko")" "$ko" \
            || { rm -rf "$CHK"; die "pre-pack: stale module in rootfs.img: $(basename "$ko")"; }
    done
    rm -rf "$CHK"
    echo "  [pre-pack] $(ls "$SDIR/lib/modules/$KVER/"*.ko | wc -l) kernel modules in rootfs.img verified"
    exit 0
fi

# ── normal overlay ───────────────────────────────────────────────────────
need_sdk
mkdir -p "$STATE_DIR"
exec 9>"$STATE_DIR/setup.lock"
flock -n 9 || die "another setup.sh is running."

echo "=== reGoggles overlay ($MODE) ==="
echo "SDK:     $SDK_DIR"
echo "Project: $SCRIPT_DIR"
echo ""

if [ "${REGOOGLES_SKIP_RESTORE:-0}" != "1" ]; then
    restore_sdk_base
fi

pin_check
vendor_patch_check

echo "[1/6] board config..."
DEV_DST="$SDK_DIR/device/config/chips/$CHIP/configs/$BOARD"
rsync_dir "$SCRIPT_DIR/device/configs/$BOARD" "$DEV_DST"
for d in bin ramdisk; do
    [ -e "$SDK_DIR/device/config/chips/$CHIP/$d" ] && \
        ln -sfn "$SDK_DIR/device/config/chips/$CHIP/$d" "$DEV_DST/$d"
done
[ -e "$DEV_DST/linux-6.6-xuantie/board.dts" ] && \
    ln -sfn "$DEV_DST/linux-6.6-xuantie/board.dts" "$DEV_DST/board.dts"

echo "[2/6] BSP drivers..."
rsync_dir "$SCRIPT_DIR/bsp/drivers" "$SDK_DIR/bsp/drivers"

# our OpenWrt packages (owner-approved bench/debug additions, e.g. dropbear)
echo "[2b/6] our OpenWrt packages..."
rsync_dir "$SCRIPT_DIR/packages" "$SDK_DIR/openwrt/package/regoggles"

echo "[2c/6] platform overlays..."
rsync_dir "$SCRIPT_DIR/platform" "$SDK_DIR/platform"

echo "[3/6] SPL + U-Boot..."
rsync_file "$SCRIPT_DIR/spl/cfg_${BOARD}_custom.mk" \
    "$SDK_DIR/brandy/brandy-2.0/spl/board/sun252iw1p1/cfg_${BOARD}_custom.mk"
UBOOT_DEFCONF="$SDK_DIR/brandy/brandy-2.0/u-boot-bsp/configs/sun252iw1p1_v861_defconfig"
UBOOT_FRAG="$SCRIPT_DIR/device/configs/$BOARD/uboot-config-fragment"
if [ -f "$UBOOT_FRAG" ] && [ -f "$UBOOT_DEFCONF" ]; then
    while IFS= read -r line; do
        case "$line" in ""|\#*) continue;; esac
        grep -qF "$line" "$UBOOT_DEFCONF" || echo "$line" >> "$UBOOT_DEFCONF"
    done < "$UBOOT_FRAG"
    note "[uboot] config fragment applied"
fi

echo "[4/6] OpenWrt target..."
OW_SRC="$SCRIPT_DIR/openwrt/target/$CHIP/$CHIP-$BOARD"
rsync_dir_mirror "$OW_SRC/busybox-init-base-files" "$SDK_DIR/openwrt/target/$CHIP/$CHIP-$BOARD/busybox-init-base-files"
rsync_dir "$OW_SRC" "$SDK_DIR/openwrt/target/$CHIP/$CHIP-$BOARD"
rsync_dir_mirror "$OW_SRC/busybox-init-base-files" "$SDK_DIR/openwrt/openwrt/target/linux/$CHIP-$BOARD/busybox-init-base-files"
rsync_dir "$OW_SRC" "$SDK_DIR/openwrt/openwrt/target/linux/$CHIP-$BOARD"
load_script_check "$OW_SRC/busybox-init-base-files/etc/init.d"
    py32_proto_check
diff -u <(grep -v '^#' "$SCRIPT_DIR/device/configs/regoggles/env.cfg") \
        <(grep -v '^#' "$OW_SRC/busybox-init-base-files/etc/regoggles/env.cfg") >/dev/null \
    || die "device/configs/regoggles/env.cfg and busybox-init-base-files/etc/regoggles/env.cfg differ"

# stamp this image's build identity into the SDK copy (repo file stays clean):
# the version file carries the release version; the build date, the git
# commit and the dirty flag distinguish every build of it (see
# docs/reference/versioning.md). The same values go into build_info.h
# (every C service) and regogglesd/_build.py, so each service can say which
# build it is and sys.versions can compare it with the image.
BUILD_DATE="$(date -u +%Y%m%dT%H%M%SZ)"
GIT_BRANCH="$(git -C "$SCRIPT_DIR" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"
GIT_HASH="$(git -C "$SCRIPT_DIR" rev-parse --short HEAD 2>/dev/null || echo unknown)"
# untracked files (a document dropped at the root) do not make the source dirty
if [ -n "$(git -C "$SCRIPT_DIR" status --porcelain --untracked-files=no 2>/dev/null)" ]; then GIT_DIRTY=1; else GIT_DIRTY=0; fi
REG_VERSION="$(sed -n 's/^REGOOGLES_VERSION=//p' "$OW_SRC/busybox-init-base-files/etc/regoggles_version" | head -1)"
VER_DST="$SDK_DIR/openwrt/target/$CHIP/$CHIP-$BOARD/busybox-init-base-files/etc/regoggles_version"
if [ -f "$VER_DST" ]; then
    sed -i "/^REGOOGLES_\(GIT_BRANCH\|GIT_HASH\|GIT_DIRTY\|BUILD_DATE\)=/d" "$VER_DST"
    printf 'REGOOGLES_GIT_BRANCH=%s\nREGOOGLES_GIT_HASH=%s\nREGOOGLES_GIT_DIRTY=%s\nREGOOGLES_BUILD_DATE=%s\n' \
        "$GIT_BRANCH" "$GIT_HASH" "$GIT_DIRTY" "$BUILD_DATE" >> "$VER_DST"
fi
REG_INC="$SDK_DIR/openwrt/package/regoggles/regoggles/include"
mkdir -p "$REG_INC"
cat > "$REG_INC/build_info.h" <<EOF2
/* generated by setup.sh from the repo state — do not edit */
#pragma once
#define REGOGGLES_VERSION "$REG_VERSION"
#define REGOGGLES_BUILD   "$BUILD_DATE"
#define REGOGGLES_COMMIT  "$GIT_HASH"
#define REGOGGLES_DIRTY   "$GIT_DIRTY"
EOF2
# every package's PKG_VERSION comes from here (the Makefiles include it).
# build_info.h is also a file dependency of every package: it changes with
# every build, so an incremental build recompiles them all and every binary
# carries the image's build stamp (sys.versions compares the two).
printf '# generated by setup.sh from regoggles_version — do not edit\nREGOGGLES_PKG_VERSION := %s\nPKG_FILE_DEPENDS += $(CURDIR)/../regoggles/include/build_info.h\n' \
    "$REG_VERSION" > "$SDK_DIR/openwrt/package/regoggles/regoggles/version.mk"
mkdir -p "$SDK_DIR/openwrt/package/regoggles/regogglesd/src/regogglesd"
cat > "$SDK_DIR/openwrt/package/regoggles/regogglesd/src/regogglesd/_build.py" <<EOF2
# generated by setup.sh from the repo state — do not edit
REGOGGLES_VERSION = "$REG_VERSION"
REGOGGLES_BUILD = "$BUILD_DATE"
REGOGGLES_COMMIT = "$GIT_HASH"
REGOGGLES_DIRTY = "$GIT_DIRTY"
EOF2
note "[build] $REG_VERSION $BUILD_DATE $GIT_HASH dirty=$GIT_DIRTY"

# Seed the chip-silkscreen answers (v861-common/v861_select_lunch_hook.sh)
# so a non-interactive `lunch` does not stop at the chip/voltage prompts:
# on empty stdin the hook falls back to the last selection recorded in
# .buildconfig_chip. Values: SUPPORT_CHIP from lunch_menu.mk; the V881M3-WB2
# has exactly one sys-voltage option (0.92V). Never overwrite an existing
# selection — an interactive lunch may have recorded a different one.
CHIP_CFG="$SDK_DIR/.buildconfig_chip"
if [ ! -f "$CHIP_CFG" ] && [ -f "$OW_SRC/lunch_menu.mk" ]; then
    chip_model="$(sed -n 's/^SUPPORT_CHIP:="\([^"]*\)".*/\1/p' "$OW_SRC/lunch_menu.mk" | head -1)"
    if [ -n "$chip_model" ]; then
        { echo "SELECT_CHIP_VER:=$chip_model"; echo "SELECT_CHIP_VF:=0.92V"; } > "$CHIP_CFG"
        note "[lunch] seeded $CHIP_CFG (SELECT_CHIP_VER:=$chip_model)"
    fi
fi

# The repo defconfig is the single source of truth (Tina writes it back on build).
cp -f "$OW_SRC/defconfig" "$SDK_DIR/openwrt/target/$CHIP/$CHIP-$BOARD/defconfig"

echo "[5/6] RTOS..."
rsync_dir "$SCRIPT_DIR/rtos/board/${CHIP}_e907/$BOARD" \
         "$SDK_DIR/rtos/board/${CHIP}_e907/$BOARD"
rsync_dir "$SCRIPT_DIR/rtos/projects/${CHIP}_e907/$BOARD" \
         "$SDK_DIR/rtos/lichee/rtos/projects/${CHIP}_e907/$BOARD"
RTOS_GEN="$SDK_DIR/rtos/lichee/rtos/projects/gen-projects-config.sh"
if [ -x "$RTOS_GEN" ]; then
    "$RTOS_GEN" "$SDK_DIR/rtos/lichee/rtos/projects"
    note "[rtos] project config regenerated"
fi

echo "[6/6] our patches..."
apply_patch_dir "$SCRIPT_DIR/patches/brandy"
apply_patch_dir "$SCRIPT_DIR/patches/bsp"
apply_patch_dir "$SCRIPT_DIR/patches/openwrt"
apply_patch_dir "$SCRIPT_DIR/patches/platform"
apply_patch_dir "$SCRIPT_DIR/patches/rtos"
apply_patch_dir "$SCRIPT_DIR/patches/kernel"
write_overlay_lock

# ── defconfig -> .config ─────────────────────────────────────────────────
# Tina never regenerates OpenWrt's .config from the target defconfig; do it
# explicitly. Needs the lunched env; bootstrap from .buildconfig when present.
regen_openwrt_defconfig

echo ""
echo "=== overlay complete ==="
