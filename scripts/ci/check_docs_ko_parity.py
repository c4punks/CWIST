#!/usr/bin/env python3
"""Fail CI when an English doc and its Korean edition diverge in structure.

English is the base language of the docs. Every Markdown page under docs/
has a Korean edition that is a complete 1:1 translation (see
docs/maintaining.md "Docs language"). This check cannot read prose, so it
compares the parts of a page that a translation must not change:

  * the set of files: every English page has a Korean page and no Korean
    page exists without an English one;
  * headings: the same number of headings, at the same levels, in the same
    order;
  * fenced code blocks: the same number, each with the same info string
    (language) and the same number of lines;
  * tables: the same number of table rows.

It also rejects, anywhere in a Korean page, the characters the style rule
bans: em dashes (U+2014, U+2015) and emoji.

Mapping: docs/<path>.md pairs with docs/ko/<path>.md. Pages listed in
EXTRA_PAIRS live outside docs/ko/ for historical reasons. docs/doxygen/ is
generated output and is not checked.

Usage: python3 scripts/ci/check_docs_ko_parity.py [repo_root]
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

DOCS = "docs"
KO = "docs/ko"

# English page -> Korean page, for pairs that do not follow docs/ko/<path>.
EXTRA_PAIRS = {
    "docs/tutorial/cwist_tutorial.md": "docs/tutorial/korean/cwist_tutorial.md",
}

# Directories under docs/ that hold no English source pages.
SKIP_DIRS = ("docs/ko/", "docs/doxygen/")

FENCE = re.compile(r"^ {0,3}(`{3,}|~{3,})(.*)$")
HEADING = re.compile(r"^ {0,3}(#{1,6})(?:[ \t]+|$)")
TABLE_ROW = re.compile(r"^\s*\|")

EM_DASHES = {"\u2014": "em dash (U+2014)", "\u2015": "horizontal bar (U+2015)"}

# Code point ranges rendered as emoji: pictographs, dingbats, regional
# indicators, the emoji variation selector, and the zero-width joiner that
# only appears in emoji sequences in these pages.
EMOJI_RANGES = (
    (0x1F000, 0x1FAFF),
    (0x2600, 0x27BF),
    (0x2B50, 0x2B55),
    (0x1F1E6, 0x1F1FF),
    (0xFE0F, 0xFE0F),
    (0x200D, 0x200D),
)


def is_emoji(ch: str) -> bool:
    cp = ord(ch)
    return any(lo <= cp <= hi for lo, hi in EMOJI_RANGES)


class Outline:
    """The translation-invariant structure of one Markdown page."""

    def __init__(self, text: str):
        self.headings: list[tuple[int, int]] = []       # (level, line)
        self.code_blocks: list[tuple[str, int, int]] = []  # (info, lines, line)
        self.table_rows = 0
        fence = None  # (char, length, info, start_line, body_lines)
        for number, line in enumerate(text.splitlines(), 1):
            match = FENCE.match(line)
            if fence is not None:
                closes = (match and match.group(1)[0] == fence[0]
                          and len(match.group(1)) >= fence[1]
                          and not match.group(2).strip())
                if closes:
                    self.code_blocks.append((fence[2], fence[4], fence[3]))
                    fence = None
                else:
                    fence = fence[:4] + (fence[4] + 1,)
                continue
            if match:
                marker = match.group(1)
                fence = (marker[0], len(marker), match.group(2).strip(), number, 0)
                continue
            heading = HEADING.match(line)
            if heading:
                self.headings.append((len(heading.group(1)), number))
            elif TABLE_ROW.match(line):
                self.table_rows += 1
        if fence is not None:
            self.code_blocks.append((fence[2], fence[4], fence[3]))


def english_pages(root: Path) -> list[str]:
    pages = []
    for path in sorted((root / DOCS).rglob("*.md")):
        rel = path.relative_to(root).as_posix()
        if rel.startswith(SKIP_DIRS) or rel in EXTRA_PAIRS.values():
            continue
        pages.append(rel)
    return pages


def korean_path(english: str) -> str:
    if english in EXTRA_PAIRS:
        return EXTRA_PAIRS[english]
    return KO + english[len(DOCS):]


def korean_pages(root: Path) -> list[str]:
    pages = [p.relative_to(root).as_posix() for p in sorted((root / KO).rglob("*.md"))]
    pages += [p for p in EXTRA_PAIRS.values() if (root / p).is_file()]
    return pages


def compare(english: str, korean: str, en_text: str, ko_text: str) -> list[str]:
    problems = []
    en, ko = Outline(en_text), Outline(ko_text)

    en_levels = [level for level, _ in en.headings]
    ko_levels = [level for level, _ in ko.headings]
    if en_levels != ko_levels:
        detail = f"{len(en_levels)} headings in English, {len(ko_levels)} in Korean"
        for index, (a, b) in enumerate(zip(en_levels, ko_levels)):
            if a != b:
                detail = (f"heading {index + 1} is level {a} at {english}:"
                          f"{en.headings[index][1]} but level {b} at {korean}:"
                          f"{ko.headings[index][1]}")
                break
        problems.append(f"{korean}: headings differ from {english}: {detail}")

    if len(en.code_blocks) != len(ko.code_blocks):
        problems.append(f"{korean}: {len(ko.code_blocks)} code blocks, "
                        f"{english} has {len(en.code_blocks)}")
    else:
        for index, (a, b) in enumerate(zip(en.code_blocks, ko.code_blocks), 1):
            if a[0] != b[0]:
                problems.append(f"{korean}:{b[2]}: code block {index} is "
                                f"'{b[0]}', {english}:{a[2]} has '{a[0]}'")
            elif a[1] != b[1]:
                problems.append(f"{korean}:{b[2]}: code block {index} has "
                                f"{b[1]} lines, {english}:{a[2]} has {a[1]}")

    if en.table_rows != ko.table_rows:
        problems.append(f"{korean}: {ko.table_rows} table rows, "
                        f"{english} has {en.table_rows}")
    return problems


def banned_characters(korean: str, text: str) -> list[str]:
    problems = []
    for number, line in enumerate(text.splitlines(), 1):
        for ch in line:
            if ch in EM_DASHES:
                problems.append(f"{korean}:{number}: {EM_DASHES[ch]} in Korean text")
                break
        for ch in line:
            if is_emoji(ch):
                problems.append(f"{korean}:{number}: emoji U+{ord(ch):04X} in Korean text")
                break
    return problems


def check(root: Path) -> list[str]:
    problems = []
    expected = set()
    for english in english_pages(root):
        korean = korean_path(english)
        expected.add(korean)
        ko_file = root / korean
        if not ko_file.is_file():
            problems.append(f"{korean}: missing Korean edition of {english}")
            continue
        problems += compare(english, korean,
                            (root / english).read_text(encoding="utf-8"),
                            ko_file.read_text(encoding="utf-8"))
    for korean in korean_pages(root):
        if korean not in expected:
            problems.append(f"{korean}: Korean page with no English original")
        problems += banned_characters(korean, (root / korean).read_text(encoding="utf-8"))
    return problems


def main(argv: list[str]) -> int:
    root = Path(argv[1]) if len(argv) > 1 else Path(__file__).resolve().parents[2]
    problems = check(root)
    for problem in problems:
        print(f"check_docs_ko_parity: {problem}", file=sys.stderr)
    if problems:
        print(f"check_docs_ko_parity: FAIL ({len(problems)} problems). English is the "
              "base: change the English page first, then bring the Korean page to "
              "the same structure. See docs/maintaining.md \"Docs language\".",
              file=sys.stderr)
        return 1
    print(f"check_docs_ko_parity: OK ({len(english_pages(root))} page pairs)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
