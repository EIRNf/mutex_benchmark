"""The quick store-buffer models of tests/models/tso_models.py."""

import contextlib
import io
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent / "models"))
import tso_models


class TsoModels(unittest.TestCase):
    def test_models_give_the_expected_results(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(tso_models.run(tso_models.MODELS), [])


if __name__ == "__main__":
    unittest.main()
