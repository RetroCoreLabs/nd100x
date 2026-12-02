"""Every boot type `nd100x --help` names is one --boot accepts."""

import os
import re
import subprocess
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x")


class BootTypes(unittest.TestCase):
    def run_exe(self, *args):
        return subprocess.run([os.path.abspath(EXE)] + list(args), stdin=subprocess.DEVNULL,
                              capture_output=True, text=True, timeout=30)

    def test_help_names_only_accepted_types(self):
        text = self.run_exe("--help").stdout
        listed = re.search(r"Boot type \(([^;)]*?)(?:smd/wd/scsi|\))", text, re.S).group(1)
        names = [n for n in re.split(r"[\s,]+", listed) if n] + ["smd", "wd", "scsi", "cdc"]
        self.assertIn("bpun", names)
        for name in names:
            # --show-config resolves the machine and ends without booting
            r = self.run_exe("--boot=" + name, "--show-config")
            self.assertNotIn("Invalid boot type", r.stdout + r.stderr, name)

    def test_unknown_type_is_refused(self):
        r = self.run_exe("--boot=nosuch", "--show-config")
        self.assertIn("Invalid boot type", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
