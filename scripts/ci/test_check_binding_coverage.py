"""Regression tests for check_binding_coverage.py, on a synthetic repo layout
plus one run against this repository."""
from pathlib import Path
import tempfile
import unittest

import check_binding_coverage as cbc

REPO = Path(__file__).resolve().parents[2]

BASELINE = """# synthetic
== functions (3) ==
cw_a
cw_b
cw_port

== function signatures (3) ==
cw_a: void (void)

== experimental functions (1) ==
cw_exp

== experimental function signatures (1) ==
"""


class CheckBindingCoverageTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.write("docs/api/v4.0-api-baseline.txt", BASELINE)
        self.write("include/cwist/a.h", "#include <cwist/b.h>\nvoid cw_a(void);\n")
        self.write("include/cwist/b.h", "/* cw_port(void) is only mentioned here */\nint cw_b(int x);\n")
        self.write("include/cwist/exp.h", "void cw_exp(void);\n")
        self.write("include/cwist/port.h", "void cw_port(void);\n")
        self.write("bindings/d/source/cwist/c.c", "#include <cwist/a.h>\n#include <cwist/exp.h>\n")

    def write(self, rel: str, text: str):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def test_follows_includes_and_ignores_comments(self):
        self.assertEqual(cbc.reachable_functions(self.root, "d"), {"cw_a", "cw_b", "cw_exp"})

    def test_unreachable_function_must_be_listed(self):
        errors = cbc.check(self.root, "d")
        self.assertEqual(len(errors), 1)
        self.assertIn("cw_port", errors[0])
        self.write("bindings/d/api-unbound.txt", "cw_port: baremetal-port\n")
        self.assertEqual(cbc.check(self.root, "d"), [])

    def test_list_only_shrinks(self):
        self.write("bindings/d/api-unbound.txt",
                   "cw_port: baremetal-port\ncw_a: planned\ncw_gone: planned\ncw_b:\n")
        errors = "\n".join(cbc.check(self.root, "d"))
        self.assertIn("cw_a: now reachable", errors)
        self.assertIn("cw_gone: no longer in the API baseline", errors)
        self.assertIn("cw_b: listed in bindings/d/api-unbound.txt without a reason", errors)

    def test_this_repository_passes(self):
        for binding in cbc.BINDINGS:
            if (REPO / cbc.BINDINGS[binding][0]).exists() and (REPO / cbc.BINDINGS[binding][1]).exists():
                self.assertEqual(cbc.check(REPO, binding), [], binding)


if __name__ == "__main__":
    unittest.main()
