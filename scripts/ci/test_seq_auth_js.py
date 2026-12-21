import re
import subprocess
import tempfile
import unittest
from pathlib import Path


class SeqAuthJavaScriptTests(unittest.TestCase):
    def test_em_js_entropy_fallback_parses(self):
        source = Path(__file__).parents[2].joinpath("src/core/seq/seq_auth.c").read_text()
        match = re.search(r"EM_JS\(int, seq_auth_random_js,.*?\{(.*?)// clang-format on", source, re.S)
        self.assertIsNotNone(match)
        with tempfile.NamedTemporaryFile("w", suffix=".js") as script:
            script.write(match.group(1))
            script.flush()
            result = subprocess.run(["node", "--check", script.name], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_em_js_chunks_above_65536_bytes(self):
        source = Path(__file__).parents[2].joinpath("src/core/seq/seq_auth.c").read_text()
        match = re.search(r"EM_JS\(int, seq_auth_random_js,.*?\{(.*?)// clang-format on", source, re.S)
        self.assertIsNotNone(match)
        harness = (
            "const calls = [];\n"
            "const Module = { HEAPU8: new Uint8Array(150000) };\n"
            "const crypto = { getRandomValues(arr) {\n"
            "  if (arr.byteLength > 65536) throw new Error('QuotaExceededError');\n"
            "  calls.push(arr.byteLength);\n"
            "  arr.fill(0x5a);\n"
            "  return arr;\n"
            "} };\n"
            "function seq_auth_random_js(buf, len) {\n"
            + match.group(1)
            + "\n}\n"
            "const ok = seq_auth_random_js(16, 131073);\n"
            "if (ok !== 1) process.exit(2);\n"
            "if (JSON.stringify(calls) !== '[65536,65536,1]') process.exit(3);\n"
            "if (Module.HEAPU8[16] !== 0x5a || Module.HEAPU8[16 + 131072] !== 0x5a) process.exit(4);\n"
        )
        result = subprocess.run(["node", "-e", harness], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
