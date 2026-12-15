"""Regression tests for check_docs_ko_parity.py, on synthetic doc trees plus
one run against this repository."""
from pathlib import Path
import tempfile
import unittest

import check_docs_ko_parity as parity

REPO = Path(__file__).resolve().parents[2]

EN_PAGE = """# Title

Intro.

## Usage

```c
/* comment */
int x = 1;
```

| a | b |
|---|---|
| 1 | 2 |

### Detail
"""

KO_PAGE = """# 제목

소개.

## 사용법

```c
/* 주석 */
int x = 1;
```

| a | b |
|---|---|
| 1 | 2 |

### 세부 사항
"""


class CheckDocsKoParityTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.write("docs/page.md", EN_PAGE)
        self.write("docs/ko/page.md", KO_PAGE)

    def write(self, rel: str, text: str):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def problems(self) -> list[str]:
        return parity.check(self.root)

    def test_matching_pair_passes(self):
        self.assertEqual(self.problems(), [])

    def test_missing_korean_page_is_reported(self):
        self.write("docs/sub/new.md", "# New\n")
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("docs/ko/sub/new.md: missing Korean edition", problems[0])

    def test_korean_page_without_english_is_reported(self):
        self.write("docs/ko/orphan.md", "# 고아\n")
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("docs/ko/orphan.md: Korean page with no English original", problems[0])

    def test_generated_output_is_not_a_page(self):
        self.write("docs/doxygen/html/page.md", "# Generated\n")
        self.assertEqual(self.problems(), [])

    def test_extra_pair_outside_ko_tree(self):
        self.write("docs/tutorial/cwist_tutorial.md", "# T\n\n## A\n")
        self.assertIn("docs/tutorial/korean/cwist_tutorial.md: missing Korean edition",
                      self.problems()[0])
        self.write("docs/tutorial/korean/cwist_tutorial.md", "# T\n\n## A\n")
        self.assertEqual(self.problems(), [])

    def test_missing_heading_is_reported(self):
        self.write("docs/ko/page.md", KO_PAGE.replace("### 세부 사항\n", ""))
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("3 headings in English, 2 in Korean", problems[0])

    def test_heading_level_order_is_reported(self):
        self.write("docs/ko/page.md", KO_PAGE.replace("## 사용법", "### 사용법"))
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("heading 2 is level 2", problems[0])

    def test_heading_inside_code_block_is_not_a_heading(self):
        self.write("docs/page.md", EN_PAGE.replace("/* comment */", "# not a heading"))
        self.assertEqual(self.problems(), [])

    def test_dropped_code_block_is_reported(self):
        start = KO_PAGE.index("```c")
        end = KO_PAGE.index("```\n", start + 3) + 4
        self.write("docs/ko/page.md", KO_PAGE[:start] + KO_PAGE[end:])
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("0 code blocks", problems[0])

    def test_code_block_language_and_length_are_reported(self):
        self.write("docs/ko/page.md", KO_PAGE.replace("```c", "```sh", 1))
        self.assertIn("code block 1 is 'sh'", self.problems()[0])
        self.write("docs/ko/page.md", KO_PAGE.replace("int x = 1;\n", ""))
        self.assertIn("code block 1 has 1 lines", self.problems()[0])

    def test_table_row_count_is_reported(self):
        self.write("docs/ko/page.md", KO_PAGE.replace("| 1 | 2 |\n", ""))
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("2 table rows", problems[0])

    def test_em_dash_in_korean_is_reported(self):
        self.write("docs/ko/page.md", KO_PAGE.replace("소개.", "소개 — 설명."))
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("docs/ko/page.md:3: em dash", problems[0])

    def test_emoji_in_korean_is_reported(self):
        self.write("docs/ko/page.md", KO_PAGE.replace("소개.", "소개 \U0001F680"))
        problems = self.problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("emoji U+1F680", problems[0])

    def test_em_dash_in_english_is_not_this_checks_business(self):
        self.write("docs/page.md", EN_PAGE.replace("Intro.", "Intro — more."))
        self.assertEqual(self.problems(), [])

    def test_repository_docs_are_in_parity(self):
        self.assertEqual(parity.check(REPO), [])


if __name__ == "__main__":
    unittest.main()
