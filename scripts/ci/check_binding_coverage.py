#!/usr/bin/env python3
"""Fail CI when a language binding falls behind the public C API.

Every function in docs/api/v4.0-api-baseline.txt (guaranteed and
experimental sections) must be reachable from the binding's FFI entry
header, or be listed in the binding's api-unbound.txt with a reason. The
list may only shrink: a listed function that is reachable, or that is no
longer in the baseline, also fails, so the list never goes stale.

"Reachable" is computed without a compiler: the script follows the
`#include <cwist/...>` lines of the entry header through include/ and looks
for a declaration of each function in the headers it reached. The binding
jobs then check the same thing with their real toolchain (D ImportC, Zig
translate-c, Rust bindgen), which also catches declarations a translator
drops. The JavaScript binding is C and includes the headers directly, so its
compiler already checks every call.

Usage: python3 scripts/ci/check_binding_coverage.py {d,js,zig} [repo_root]
       python3 scripts/ci/check_binding_coverage.py --list {d,js,zig}
         (print the reachable function names, one per line)

The same rule holds one level up, for the idiomatic layer: every reachable
function must be called by the binding's wrapper sources, or be listed in
the binding's api-unwrapped.txt with a reason. A listed function that the
wrapper calls, that is unbound, or that left the baseline fails too.

api-unbound.txt and api-unwrapped.txt format: one `name: reason` per line;
`#` starts a comment. Reasons in use for api-unbound.txt: baremetal-port
(needs the lwIP/bare-metal port, not part of a hosted build), webtransport
(WebTransport is not bound).
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

BINDINGS = {
    "d": ("bindings/d/source/cwist/c.c", "bindings/d/api-unbound.txt"),
    "js": ("bindings/js/src/cwist.h", "bindings/js/api-unbound.txt"),
    "zig": ("bindings/zig/src/cwist.h", "bindings/zig/api-unbound.txt"),
}

# Wrapper sources: (directory, glob, files left out, how a C call is spelled).
WRAPPERS = {
    "d": ("bindings/d/source/cwist", "*.d", (),
          re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\b"), "bindings/d/api-unwrapped.txt"),
    "js": ("bindings/js/src", "*.[ch]", ("cwist.h",),
           re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\("), "bindings/js/api-unwrapped.txt"),
    "zig": ("bindings/zig/src", "*.zig", ("coverage.zig", "c_atomic.zig", "socket_test.zig"),
            re.compile(r"\bc(?:_atomic)?\.([A-Za-z_][A-Za-z0-9_]*)\b"),
            "bindings/zig/api-unwrapped.txt"),
}

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"](cwist/[^>"]+)[>"]', re.M)


def baseline_functions(root: Path) -> list[str]:
    text = (root / "docs/api/v4.0-api-baseline.txt").read_text()
    names: list[str] = []
    for section in ("functions", "experimental functions"):
        m = re.search(r"^== " + re.escape(section) + r" \(\d+\) ==\n(.*?)(?=^== |\Z)", text,
                      re.M | re.S)
        if not m:
            raise ValueError(f"baseline has no '{section}' section")
        names += [l.strip() for l in m.group(1).splitlines()
                  if l.strip() and not l.lstrip().startswith("#")]
    return names


def reachable_headers(root: Path, entry: Path) -> list[Path]:
    seen: set[Path] = set()
    todo = [entry]
    out: list[Path] = []
    while todo:
        path = todo.pop()
        if path in seen or not path.exists():
            continue
        seen.add(path)
        out.append(path)
        for inc in INCLUDE_RE.findall(path.read_text(errors="replace")):
            todo.append(root / "include" / inc)
    return out


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def reachable_functions(root: Path, binding: str) -> set[str]:
    entry, _ = BINDINGS[binding]
    text = "\n".join(strip_comments(p.read_text(errors="replace"))
                     for p in reachable_headers(root, root / entry))
    names = baseline_functions(root)
    return {n for n in names if re.search(r"\b" + re.escape(n) + r"\s*\(", text)}


def strip_strings(text: str) -> str:
    text = re.sub(r'"(?:\\.|[^"\\\n])*"', '""', text)
    return re.sub(r"'(?:\\.|[^'\\\n])*'", "''", text)


_ZIG_TEST_BLOCK_RE = re.compile(r'\btest\s+(?:""\s*|[A-Za-z_][A-Za-z0-9_]*\s*)?\{')
_D_UNITTEST_BLOCK_RE = re.compile(r"\bunittest\s*\{")


def strip_brace_blocks(text: str, header_re: re.Pattern[str]) -> str:
    """Remove brace-delimited blocks matching header_re (expects comments/strings stripped)."""
    out: list[str] = []
    pos = 0
    n = len(text)
    while pos < n:
        m = header_re.search(text, pos)
        if not m:
            out.append(text[pos:])
            break
        out.append(text[pos:m.start()])
        depth = 1
        i = m.end()
        while i < n and depth > 0:
            ch = text[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
            i += 1
        out.append(" ")
        pos = i
    return "".join(out)


def strip_test_blocks(text: str, binding: str) -> str:
    if binding == "zig":
        return strip_brace_blocks(text, _ZIG_TEST_BLOCK_RE)
    if binding == "d":
        return strip_brace_blocks(text, _D_UNITTEST_BLOCK_RE)
    return text


def wrapped_functions(root: Path, binding: str) -> set[str]:
    directory, glob, skip, call_re, _ = WRAPPERS[binding]
    names: set[str] = set()
    for path in sorted((root / directory).rglob(glob)):
        if path.name in skip or path.name.endswith("_test.zig"):
            continue
        cleaned = strip_test_blocks(strip_strings(strip_comments(path.read_text())), binding)
        names |= set(call_re.findall(cleaned))
    return names & set(baseline_functions(root))


def check_wrapped(root: Path, binding: str) -> list[str]:
    unwrapped_file = WRAPPERS[binding][4]
    names = baseline_functions(root)
    bound = reachable_functions(root, binding)
    wrapped = wrapped_functions(root, binding)
    unwrapped = read_unbound(root / unwrapped_file)
    errors = []
    for n in names:
        if n in bound and n not in wrapped and n not in unwrapped:
            errors.append(f"{n}: not called by the wrapper and not in {unwrapped_file}")
    for n, reason in sorted(unwrapped.items()):
        if not reason:
            errors.append(f"{n}: listed in {unwrapped_file} without a reason")
        if n in wrapped:
            errors.append(f"{n}: wrapped now; remove it from {unwrapped_file}")
        if n not in names:
            errors.append(f"{n}: no longer in the API baseline; remove it from {unwrapped_file}")
        elif n not in bound:
            errors.append(f"{n}: not bound; it belongs in {BINDINGS[binding][1]} only")
    return errors


def read_unbound(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    if not path.exists():
        return out
    for line in path.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        name, _, reason = line.partition(":")
        out[name.strip()] = reason.strip()
    return out


def check(root: Path, binding: str) -> list[str]:
    _, unbound_file = BINDINGS[binding]
    names = baseline_functions(root)
    bound = reachable_functions(root, binding)
    unbound = read_unbound(root / unbound_file)
    errors = []
    for n in names:
        if n not in bound and n not in unbound:
            errors.append(f"{n}: not reachable from {BINDINGS[binding][0]} and not in {unbound_file}")
    for n, reason in sorted(unbound.items()):
        if not reason:
            errors.append(f"{n}: listed in {unbound_file} without a reason")
        if n in bound:
            errors.append(f"{n}: now reachable; remove it from {unbound_file}")
        if n not in names:
            errors.append(f"{n}: no longer in the API baseline; remove it from {unbound_file}")
    return errors


def main(argv: list[str]) -> int:
    args = argv[1:]
    if args and args[0] == "--list":
        binding = args[1]
        root = Path(args[2]) if len(args) > 2 else Path(__file__).resolve().parents[2]
        for n in sorted(reachable_functions(root, binding)):
            print(n)
        return 0
    if not args or args[0] not in BINDINGS:
        print(__doc__)
        return 2
    binding = args[0]
    root = Path(args[1]) if len(args) > 1 else Path(__file__).resolve().parents[2]
    errors = check(root, binding) + check_wrapped(root, binding)
    total = len(baseline_functions(root))
    unbound = len(read_unbound(root / BINDINGS[binding][1]))
    unwrapped = len(read_unbound(root / WRAPPERS[binding][4]))
    if errors:
        print(f"{binding} binding coverage check failed:")
        for e in errors:
            print("  - " + e)
        return 1
    print(f"{binding} binding: {total - unbound}/{total} baseline functions reachable, "
          f"{unbound} listed as unbound; "
          f"{total - unbound - unwrapped} wrapped, {unwrapped} listed as raw only")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
