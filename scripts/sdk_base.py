#!/usr/bin/env python3
"""Snapshot and restore the pinned vendor-patched Tina SDK base.

The SDK is a collection of git repositories under .repo/project.list.  A
snapshot records the exact HEAD commit of every project after the vendor
patch sets have been applied.  Restore returns the whole SDK to that source
state, removes overlay-owned files outside git repositories, and leaves
ignored build output in place.

On an existing overlay checkout whose HEADs are still the vendor-patched
base but whose worktrees are dirty, bootstrap the snapshot with
`snapshot --from-heads` and then `restore` to clean the worktrees.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK_NAME = ".regoggles-sdk-base.json"

# Paths created by the reGoggles overlay that live outside a git project, or
# that we want removed explicitly even when a project reset would catch them.
OVERLAY_PATHS = (
    "device/config/chips/v861/configs/regoggles",
    "openwrt/package/regoggles",
    "openwrt/target/v861/v861-regoggles",
    "openwrt/openwrt/target/linux/v861-regoggles",
    "platform/allwinner/vision/libAWIspApi/isp_mpp/isp_v861/libisp/isp_cfg/SENSOR_H/sc1220iot",
    "rtos/board/v861_e907/regoggles",
    "rtos/lichee/rtos/projects/v861_e907/regoggles",
    "brandy/brandy-2.0/spl/board/sun252iw1p1/cfg_regoggles_custom.mk",
)


class SdkError(RuntimeError):
    pass


def sdk_path(value: str | None) -> Path:
    if value:
        return Path(value).resolve()
    return Path(os.environ.get("REGS_SDK_DIR", ROOT / "build" / "tina-v861")).resolve()


def run_git(repo: Path, *args: str) -> str:
    result = subprocess.run(
        ["git", "-C", str(repo), *args],
        check=False,
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip()
        raise SdkError(f"git -C {repo} {' '.join(args)} failed: {detail}")
    return result.stdout.strip()


def read_contract() -> tuple[str, str, str]:
    path = ROOT / "sdk-version.txt"
    if not path.is_file():
        raise SdkError(f"missing {path}")
    values: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        values[key.strip()] = value.strip()
    manifest = values.get("SDK_MANIFEST_COMMIT", "")
    release = values.get("SDK_RELEASE", "")
    if not manifest:
        raise SdkError("sdk-version.txt has no SDK_MANIFEST_COMMIT")
    return manifest, release, hashlib.sha256(path.read_bytes()).hexdigest()


def manifest_head(sdk: Path) -> str:
    manifests = sdk / ".repo" / "manifests"
    if not manifests.is_dir():
        raise SdkError(f"not a repo-managed SDK: {manifests} is missing")
    return run_git(manifests, "rev-parse", "HEAD")


def project_paths(sdk: Path) -> list[str]:
    listing = sdk / ".repo" / "project.list"
    if not listing.is_file():
        raise SdkError(f"missing project list: {listing}")
    paths = [
        line.strip()
        for line in listing.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ]
    if not paths:
        raise SdkError(f"empty project list: {listing}")
    return sorted(dict.fromkeys(paths))


def project_state(sdk: Path, rel: str) -> dict[str, str]:
    repo = sdk / rel
    if not repo.is_dir():
        raise SdkError(f"project directory missing: {repo}")
    head = run_git(repo, "rev-parse", "HEAD")
    tree = run_git(repo, "rev-parse", "HEAD^{tree}")
    subject = run_git(repo, "log", "-1", "--format=%s", "HEAD")
    status = run_git(repo, "status", "--porcelain", "--untracked-files=normal")
    return {
        "commit": head,
        "tree": tree,
        "subject": subject,
        "status": status,
    }


def load_lock(sdk: Path) -> dict:
    path = sdk / LOCK_NAME
    if not path.is_file():
        raise SdkError(
            f"no SDK base snapshot at {path}; on a clean vendor-patched SDK "
            "run `python3 scripts/sdk_base.py snapshot` first (or "
            "`snapshot --from-heads` on an overlay checkout whose HEADs are "
            "the vendor-patched base)"
        )
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise SdkError(f"invalid SDK base snapshot {path}: {exc}") from exc
    if data.get("schema") != 1 or not isinstance(data.get("projects"), dict):
        raise SdkError(f"unsupported SDK base snapshot format: {path}")
    return data


def check_contract_and_manifest(sdk: Path, lock: dict | None = None) -> None:
    manifest, release, contract_sha = read_contract()
    actual = manifest_head(sdk)
    if actual != manifest:
        raise SdkError(
            f"SDK manifest mismatch: pinned {manifest[:12]}, actual {actual[:12]}"
        )
    if lock is not None:
        if lock.get("manifest_commit") != manifest:
            raise SdkError(
                "SDK base snapshot was captured for a different manifest commit"
            )
        if lock.get("sdk_release") != release:
            raise SdkError(
                "SDK base snapshot was captured for a different SDK release"
            )
        if lock.get("contract_sha256") != contract_sha:
            raise SdkError(
                "sdk-version.txt changed since the SDK base snapshot; "
                "refresh the snapshot from a clean vendor-patched SDK"
            )


def remove_overlay_paths(sdk: Path) -> None:
    for relative in OVERLAY_PATHS:
        path = sdk / relative
        if path.is_symlink() or path.is_file():
            path.unlink()
        elif path.is_dir():
            shutil.rmtree(path)


def remove_patch_stamps() -> None:
    state = ROOT / ".regoggles-state"
    if not state.is_dir():
        return
    for path in state.glob("*.patch-stamp"):
        path.unlink()


def command_snapshot(args: argparse.Namespace) -> int:
    sdk = sdk_path(args.sdk)
    manifest, release, contract_sha = read_contract()
    actual = manifest_head(sdk)
    if actual != manifest:
        raise SdkError(
            f"SDK manifest mismatch: pinned {manifest[:12]}, actual {actual[:12]}"
        )

    projects: dict[str, dict[str, str]] = {}
    dirty: list[str] = []
    unusual: list[str] = []
    for rel in project_paths(sdk):
        state = project_state(sdk, rel)
        projects[rel] = {
            "commit": state["commit"],
            "tree": state["tree"],
            "subject": state["subject"],
        }
        if state["status"]:
            dirty.append(rel)
        subject = state["subject"]
        if "GeneralPatch1" not in subject and not subject.endswith(" release"):
            unusual.append(f"{rel}: {subject}")

    if args.from_heads:
        # Bootstrap an overlay checkout: the worktrees carry overlay/patch
        # edits, but each HEAD is the committed vendor-patched base.
        if unusual and not args.force:
            raise SdkError(
                "refusing to snapshot --from-heads: HEAD subjects are not the "
                "vendor-patched base (first: "
                + "; ".join(unusual[:3])
                + "). Use --force to override."
            )
    elif (dirty or unusual) and not args.force:
        details: list[str] = []
        if dirty:
            details.append(
                f"{len(dirty)} project worktrees are dirty "
                f"(first: {', '.join(dirty[:3])})"
            )
        if unusual:
            details.append(
                "unexpected HEAD subjects (first: "
                + "; ".join(unusual[:3])
                + ")"
            )
        raise SdkError(
            "refusing to snapshot an unclean SDK base: "
            + "; ".join(details)
            + ". Restore a clean vendor-patched SDK or pass --force to record its HEADs."
        )

    lock = {
        "schema": 1,
        "captured_at": datetime.datetime.now(datetime.timezone.utc)
        .replace(microsecond=0)
        .isoformat(),
        "manifest_commit": manifest,
        "sdk_release": release,
        "contract_sha256": contract_sha,
        "projects": projects,
    }
    lock_path = sdk / LOCK_NAME
    tmp = lock_path.with_suffix(lock_path.suffix + ".tmp")
    tmp.write_text(json.dumps(lock, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(tmp, lock_path)
    print(f"SDK base snapshot: {lock_path}")
    print(f"  manifest: {manifest[:12]}")
    print(f"  projects: {len(projects)}")
    if dirty and not args.from_heads:
        print(f"  note: captured HEADs with {len(dirty)} dirty worktrees (--force)")
    elif dirty and args.from_heads:
        print(
            f"  note: recorded vendor HEADs; {len(dirty)} worktrees will be "
            "cleaned by `restore`"
        )
    return 0


def command_verify(args: argparse.Namespace) -> int:
    sdk = sdk_path(args.sdk)
    lock = load_lock(sdk)
    check_contract_and_manifest(sdk, lock)
    projects = lock["projects"]
    paths = project_paths(sdk)
    missing = sorted(set(projects) - set(paths))
    extra = sorted(set(paths) - set(projects))
    if missing or extra:
        raise SdkError(
            f"SDK project list differs from the base snapshot "
            f"(missing={missing[:3]}, new={extra[:3]})"
        )

    mismatches: list[str] = []
    dirty: list[str] = []
    for rel in paths:
        expected = projects[rel]["commit"]
        state = project_state(sdk, rel)
        if state["commit"] != expected:
            mismatches.append(f"{rel}: {state['commit'][:12]} != {expected[:12]}")
        elif args.clean and state["status"]:
            dirty.append(rel)

    if mismatches or dirty:
        details = []
        if mismatches:
            details.append(f"{len(mismatches)} commits differ (first: {mismatches[0]})")
        if dirty:
            details.append(f"{len(dirty)} dirty worktrees (first: {dirty[0]})")
        raise SdkError("SDK is not at the recorded base: " + "; ".join(details))

    print(
        f"SDK base OK: {manifest_head(sdk)[:12]} ({len(paths)} projects, "
        f"clean={args.clean})"
    )
    return 0


def command_restore(args: argparse.Namespace) -> int:
    sdk = sdk_path(args.sdk)
    lock = load_lock(sdk)
    check_contract_and_manifest(sdk, lock)
    remove_overlay_paths(sdk)
    remove_patch_stamps()

    projects = lock["projects"]
    paths = project_paths(sdk)
    missing = sorted(set(projects) - set(paths))
    extra = sorted(set(paths) - set(projects))
    if missing or extra:
        raise SdkError(
            f"SDK project list differs from the base snapshot "
            f"(missing={missing[:3]}, new={extra[:3]})"
        )

    for rel in paths:
        repo = sdk / rel
        expected = projects[rel]["commit"]
        run_git(repo, "reset", "--hard", expected)
        run_git(repo, "clean", "-fd")

    # Verify the result after all repositories have been restored.
    for rel in paths:
        state = project_state(sdk, rel)
        expected = projects[rel]["commit"]
        if state["commit"] != expected:
            raise SdkError(
                f"{rel}: restore ended at {state['commit'][:12]}, expected {expected[:12]}"
            )
        if state["status"]:
            raise SdkError(f"{rel}: worktree is still dirty after restore")

    print(
        f"SDK base restored: {manifest_head(sdk)[:12]} "
        f"({len(paths)} projects, overlay removed)"
    )
    return 0


def command_status(args: argparse.Namespace) -> int:
    sdk = sdk_path(args.sdk)
    lock = load_lock(sdk)
    check_contract_and_manifest(sdk, lock)
    paths = project_paths(sdk)
    mismatches = 0
    dirty = 0
    for rel in paths:
        state = project_state(sdk, rel)
        if state["commit"] != lock["projects"].get(rel, {}).get("commit"):
            mismatches += 1
        if state["status"]:
            dirty += 1
    print(
        f"sdk={sdk}\n"
        f"manifest={lock['manifest_commit']}\n"
        f"projects={len(paths)} mismatches={mismatches} dirty={dirty}"
    )
    return 1 if mismatches or dirty else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", help="SDK checkout path")
    sub = parser.add_subparsers(dest="command", required=True)

    snapshot = sub.add_parser("snapshot", help="capture current HEADs as the SDK base")
    snapshot.add_argument(
        "--force",
        action="store_true",
        help="allow snapshotting dirty worktrees or non-vendor commit subjects",
    )
    snapshot.add_argument(
        "--from-heads",
        action="store_true",
        help=(
            "bootstrap from vendor-patched HEADs even when worktrees are "
            "dirty; require every HEAD subject to be a vendor base commit"
        ),
    )
    snapshot.set_defaults(func=command_snapshot)

    verify = sub.add_parser("verify", help="check the SDK against the base snapshot")
    verify.add_argument(
        "--clean",
        action="store_true",
        help="also require every project worktree to be clean",
    )
    verify.set_defaults(func=command_verify)

    restore = sub.add_parser("restore", help="restore the SDK to the base snapshot")
    restore.set_defaults(func=command_restore)

    status = sub.add_parser("status", help="show base and working tree status")
    status.set_defaults(func=command_status)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SdkError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        sys.exit(1)
