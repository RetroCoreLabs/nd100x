#!/usr/bin/env python3
"""Unit test for the verdict of tools/tpe_autorun.py: what TPE reports is not a PASS.

Run:  python3 tests/test_tpe_autorun.py        (standard library only, no emulator)
CTest registers it as tpe_autorun_unit.
"""

import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))

from tpe_autorun import classify  # noqa: E402

END = "\r\nSKP   === End of test ===\r\n=== End of run ===\r\n"


class Verdict(unittest.TestCase):
    def test_clean(self):
        self.assertEqual(classify("IOX-error\r\nError indicator (z)\r\nPARITY  ERROR  DETECTION" + END), ("PASS", ""))

    def test_no_clock(self):
        line = "** ERROR **: NO CLOCK INTERRUPT DURING CPU-CYCLE MEASUREMENT"
        self.assertEqual(classify(line + END), ("FAIL", line))

    def test_three_stars(self):
        self.assertEqual(classify("*** ERROR *** LDA" + END), ("FAIL", "*** ERROR *** LDA"))

    def test_initialization(self):
        text = "".join("*** TPE initialization error ***\r\nImpossible to clear IDENT on level %2d\r\n" % n for n in (8, 9))
        self.assertEqual(
            classify(text + END),
            ("FAIL", "Impossible to clear IDENT on level  8; Impossible to clear IDENT on level  9"),
        )


if __name__ == "__main__":
    unittest.main()
