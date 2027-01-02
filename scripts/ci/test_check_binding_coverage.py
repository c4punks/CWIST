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

    def test_unwrapped_function_must_be_listed(self):
        self.write("bindings/d/source/cwist/package.d",
                   'void f() { cw_a(); } // cw_b()\nstring s = "cw_exp failed";\n')
        self.assertEqual(cbc.wrapped_functions(self.root, "d"), {"cw_a"})
        errors = "\n".join(cbc.check_wrapped(self.root, "d"))
        self.assertIn("cw_b: not called by the wrapper", errors)
        self.assertIn("cw_exp: not called by the wrapper", errors)
        self.assertNotIn("cw_port", errors)
        self.write("bindings/d/api-unwrapped.txt", "cw_b: raw only\ncw_exp: raw only\n")
        self.assertEqual(cbc.check_wrapped(self.root, "d"), [])

    def test_unwrapped_list_only_shrinks(self):
        self.write("bindings/d/source/cwist/package.d", "void f() { cw_a(); cw_b(1); }\n")
        self.write("bindings/d/api-unwrapped.txt",
                   "cw_a: raw only\ncw_exp:\ncw_port: raw only\ncw_gone: raw only\n")
        errors = "\n".join(cbc.check_wrapped(self.root, "d"))
        self.assertIn("cw_a: wrapped now", errors)
        self.assertIn("cw_exp: listed in bindings/d/api-unwrapped.txt without a reason", errors)
        self.assertIn("cw_port: not bound", errors)
        self.assertIn("cw_gone: no longer in the API baseline", errors)

    def test_zig_wrapper_calls_go_through_the_c_module(self):
        self.write("bindings/zig/src/cwist.h", "#include <cwist/a.h>\n")
        self.write("bindings/zig/src/cwist.zig", "fn f() void { c.cw_a(); cw_b(); }\n")
        self.write("bindings/zig/src/coverage.zig", "const x = c.cw_b;\n")
        self.write("bindings/zig/src/socket_test.zig", "const y = c.cw_b;\n")
        self.assertEqual(cbc.wrapped_functions(self.root, "zig"), {"cw_a"})

    def test_js_wrapper_is_the_c_addon(self):
        self.write("bindings/js/src/cwist.h", "#include <cwist/a.h>\n")
        self.write("bindings/js/src/addon.c",
                   '#include "cwist.h"\nvoid f(void) { cw_a (); } /* cw_b(1) */\n'
                   'const char *s = "cw_b(1) failed";\n')
        self.write("bindings/js/index.js", "native.cw_b(1);\n")
        self.assertEqual(cbc.reachable_functions(self.root, "js"), {"cw_a", "cw_b"})
        self.assertEqual(cbc.wrapped_functions(self.root, "js"), {"cw_a"})

    def test_this_repository_passes(self):
        for binding in cbc.BINDINGS:
            if (REPO / cbc.BINDINGS[binding][0]).exists() and (REPO / cbc.BINDINGS[binding][1]).exists():
                self.assertEqual(cbc.check(REPO, binding), [], binding)
                self.assertEqual(cbc.check_wrapped(REPO, binding), [], binding)


if __name__ == "__main__":
    unittest.main()
