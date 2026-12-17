#!/usr/bin/env python3
"""Check that flake.nix and flake.lock use the submodule pins of this tree.

The Nix package gets the vendored libraries as flake inputs, because a flake
fetched from GitHub has no submodules. This compares each input with the
gitlink of lib/<name> in the index, so a pin change cannot leave Nix behind.
"""
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# Submodules the default host build does not use.
UNUSED = {"lwip", "mbedtls"}


def main() -> int:
    out = subprocess.run(
        ["git", "ls-files", "-s", "lib"], cwd=ROOT, check=True, capture_output=True, text=True
    ).stdout
    pins = {}
    for line in out.splitlines():
        meta, path = line.split("\t")
        mode, rev, _ = meta.split()
        if mode == "160000":
            pins[path.removeprefix("lib/")] = rev

    flake = (ROOT / "flake.nix").read_text()
    nodes = json.loads((ROOT / "flake.lock").read_text())["nodes"]
    errors = []
    for name, rev in sorted(pins.items()):
        if name in UNUSED:
            continue
        m = re.search(rf'^    {re.escape(name)} = \{{.*?url = "([^"]+)"', flake, re.M | re.S)
        if not m or rev not in m.group(1):
            errors.append(f"flake.nix: input {name} is not at the submodule pin {rev}")
        locked = nodes.get(name, {}).get("locked", {}).get("rev")
        if locked != rev:
            errors.append(f"flake.lock: {name} is locked at {locked}, the submodule pin is {rev}")
    for e in errors:
        print(e, file=sys.stderr)
    if errors:
        print("Update the rev in flake.nix and run `nix flake lock`.", file=sys.stderr)
        return 1
    print(f"OK: {len(pins) - len(UNUSED & pins.keys())} flake inputs match the submodule pins.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
