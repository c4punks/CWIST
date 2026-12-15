#!/usr/bin/env python3
"""Fail CI when patches/lsquic/ does not apply cleanly to the pinned lsquic.

lib/lsquic is the official upstream lsquic release, unmodified. Fixes CWIST
needs that upstream has not released yet live in patches/lsquic/ as
`git format-patch` files, and the Makefile applies them to a copy of the
submodule at build time (see patches/README.md). This check keeps that
arrangement honest:

  * .gitmodules points lib/lsquic at the upstream repository, with no
    branch line;
  * lib/lsquic is checked out at the commit the superproject pins, and its
    tree is unmodified;
  * the patches are named 0001-*.patch, 0002-*.patch, ... with no gaps;
  * each patch carries the CWIST header (upstream status, why CWIST needs
    it, when to remove it) and no non-ASCII bytes;
  * the patches apply, in order, to an export of the pinned commit.

Needs git and an initialized lib/lsquic (nested submodules are not needed).

Usage: python3 scripts/ci/check_lsquic_patches.py [repo_root]
"""
from __future__ import annotations

import io
import os
import re
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

UPSTREAM_URL = "https://github.com/litespeedtech/lsquic.git"
SUBMODULE = "lib/lsquic"
PATCH_DIR = "patches/lsquic"
HEADER_FIELDS = ("CWIST patch header", "Upstream status:",
                 "Why CWIST needs it:", "Remove when:")
NAME_RE = re.compile(r"^(\d{4})-[A-Za-z0-9._-]+\.patch$")


def git(*args: str, cwd: Path, data: bytes | None = None) -> bytes:
    return subprocess.run(["git", *args], cwd=cwd, input=data, check=True,
                          stdout=subprocess.PIPE).stdout


def gitmodules_value(root: Path, key: str) -> str | None:
    res = subprocess.run(
        ["git", "config", "-f", ".gitmodules", f"submodule.{SUBMODULE}.{key}"],
        cwd=root, stdout=subprocess.PIPE, text=True)
    return res.stdout.strip() if res.returncode == 0 else None


def main() -> int:
    root = Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    errors: list[str] = []

    url = gitmodules_value(root, "url")
    if url != UPSTREAM_URL:
        errors.append(f".gitmodules: {SUBMODULE} url is {url!r}, expected "
                      f"{UPSTREAM_URL!r} (the official upstream)")
    branch = gitmodules_value(root, "branch")
    if branch is not None:
        errors.append(f".gitmodules: {SUBMODULE} has branch = {branch}; the "
                      "pin is a release commit, not a branch")

    # The index matches HEAD in CI and also covers a staged re-pin locally.
    pinned = git("ls-files", "-s", "--", SUBMODULE, cwd=root).decode().split()
    if len(pinned) < 2 or pinned[0] != "160000":
        print(f"error: {SUBMODULE} is not a submodule", file=sys.stderr)
        return 1
    pinned_rev = pinned[1]
    sub = root / SUBMODULE
    if not (sub / ".git").exists():
        print(f"error: {SUBMODULE} is not initialized; run "
              f"git submodule update --init {SUBMODULE}", file=sys.stderr)
        return 1
    head = git("rev-parse", "HEAD", cwd=sub).decode().strip()
    if head != pinned_rev:
        errors.append(f"{SUBMODULE} is at {head}, but the superproject pins "
                      f"{pinned_rev}")
    dirty = git("status", "--porcelain", "--untracked-files=no",
                "--ignore-submodules=all", cwd=sub).decode().strip()
    if dirty:
        errors.append(f"{SUBMODULE} has local changes; patches belong in "
                      f"{PATCH_DIR}/, not in the submodule:\n{dirty}")

    patches = sorted((root / PATCH_DIR).glob("*.patch"))
    for idx, patch in enumerate(patches, start=1):
        m = NAME_RE.match(patch.name)
        if not m or int(m.group(1)) != idx:
            errors.append(f"{patch.name}: expected a name starting with "
                          f"{idx:04d}- (git format-patch numbering, no gaps)")
        raw = patch.read_bytes()
        try:
            text = raw.decode("ascii")
        except UnicodeDecodeError:
            errors.append(f"{patch.name}: contains non-ASCII bytes")
            text = raw.decode("utf-8", "replace")
        notes = text.split("\ndiff --git ", 1)[0]
        for field in HEADER_FIELDS:
            if field not in notes:
                errors.append(f"{patch.name}: header is missing {field!r} "
                              "(see patches/README.md)")

    with tempfile.TemporaryDirectory(prefix="lsquic-patches-") as tmp:
        tree = Path(tmp) / "src"
        tree.mkdir()
        archive = git("archive", "--format=tar", pinned_rev, cwd=sub)
        with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
            if hasattr(tarfile, "data_filter"):
                tar.extractall(tree, filter="data")
            else:
                tar.extractall(tree)
        # Keep git apply from finding an enclosing repository.
        env = {**os.environ, "GIT_CEILING_DIRECTORIES": tmp}
        for patch in patches:
            res = subprocess.run(["git", "apply", "--check", str(patch)],
                                 cwd=tree, env=env,
                                 stderr=subprocess.PIPE, text=True)
            if res.returncode != 0:
                errors.append(f"{patch.name}: does not apply to {SUBMODULE} at "
                              f"{pinned_rev} after the patches before it:\n"
                              f"{res.stderr.strip()}")
                break
            subprocess.run(["git", "apply", str(patch)], cwd=tree, check=True,
                           env=env)

    if errors:
        for e in errors:
            print(f"error: {e}", file=sys.stderr)
        return 1
    print(f"ok: {len(patches)} lsquic patches apply to {SUBMODULE} at "
          f"{pinned_rev[:12]} ({UPSTREAM_URL})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
