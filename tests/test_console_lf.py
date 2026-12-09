#!/usr/bin/env python3
"""A line feed typed on the local console: CR to the guest by default, LF with --console-lf=lf.

The local console front end turns every LF (012) typed into CR (015) before it is queued to the
terminal card; --console-lf=lf (or [runtime] console_lf = lf in the INI) passes it on as 012.
The command line wins over the INI. Each run is a --pipe run with no boot device: stdin holds
"A\n", ND100X_INPUT_TRACE records every byte (K = read from the keyboard, Q = queued to the
terminal card), and the run stops after a short --max-instr. The emulator is ND100X_EXE (set by
CTest) or the build/bin/nd100x next to this repository."""

import os
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x")


class ConsoleLf(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.dir.cleanup()

    def queued(self, ini_runtime, *args):
        """The bytes queued to the terminal card (Q lines) for the keys "A" LF, as octal text."""
        ini = os.path.join(self.dir.name, "machine.ini")
        with open(ini, "w") as f:
            f.write("[boot]\ndevice = none\n[runtime]\n" + ini_runtime)
        trace = os.path.join(self.dir.name, "input.trace")
        env = dict(os.environ, ND100X_INPUT_TRACE=trace)
        subprocess.run([EXE, "--config=" + ini, "--pipe", "--max-instr=2000000"] + list(args),
                       input=b"A\n", stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=60, cwd=self.dir.name, env=env, check=True)
        with open(trace) as f:
            lines = [ln.split() for ln in f]
        # The keyboard read both bytes as typed.
        self.assertEqual([ln[2] for ln in lines if ln[0] == "K"], ["101", "012"])
        return [ln[2] for ln in lines if ln[0] == "Q"]

    def test_default_lf_becomes_cr(self):
        self.assertEqual(self.queued(""), ["101", "015"])

    def test_cli_lf_passes_lf(self):
        self.assertEqual(self.queued("", "--console-lf=lf"), ["101", "012"])

    def test_cli_cr_is_the_default(self):
        self.assertEqual(self.queued("", "--console-lf=cr"), ["101", "015"])

    def test_ini_lf_passes_lf(self):
        self.assertEqual(self.queued("console_lf = lf\n"), ["101", "012"])

    def test_cli_wins_over_ini(self):
        self.assertEqual(self.queued("console_lf = lf\n", "--console-lf=cr"), ["101", "015"])
        self.assertEqual(self.queued("console_lf = cr\n", "--console-lf=lf"), ["101", "012"])

    def test_bad_value_is_refused(self):
        r = subprocess.run([EXE, "--console-lf=xx", "--max-instr=1"], stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60,
                           cwd=self.dir.name)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("console-lf", r.stdout.decode("latin-1"))


if __name__ == "__main__":
    unittest.main()
