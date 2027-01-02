"""Regression test for scripts/ci/stress.sh input validation (#2143).

STRESS_TESTS is word-split and each token is handed to `make` and used in
log paths. A token that is not a test name must be rejected before any
build runs, with a message naming it."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

_REPO = Path(__file__).resolve().parents[2]
_STRESS = _REPO / "scripts" / "ci" / "stress.sh"


class StressInputTests(unittest.TestCase):
    def run_stress(self, tests: str) -> tuple[int, str]:
        env = dict(os.environ, STRESS_TESTS=tests)
        proc = subprocess.run(["bash", str(_STRESS), "1"], env=env,
                              cwd=str(_REPO), capture_output=True,
                              text=True, timeout=120)
        return proc.returncode, proc.stdout + proc.stderr

    def test_rejects_token_that_is_not_a_test_name(self):
        rc, out = self.run_stress("test_reactor_drain_chunk ../../evil")
        self.assertNotEqual(rc, 0, msg=out[-300:])
        self.assertIn("invalid test name '../../evil'", out,
                      msg=f"stress.sh did not reject the token: {out[-300:]!r}")


if __name__ == "__main__":
    unittest.main()
