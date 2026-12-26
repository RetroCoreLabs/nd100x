#!/usr/bin/env python3
"""Boot SINTRAN from images/SMD0.IMG.bz2 and log in as SYSTEM.

Started by tests/riscv/run_tests.sh, which sets ND100X_EXE to an nd100x running under
QEMU. The disc is unpacked into a temporary folder; the one in images/ is only read.
"""

import bz2
import os
import shutil
import sys
import tempfile
import time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
sys.path.insert(0, os.path.join(ROOT, "tools"))
from nd100x_expect import Nd100x  # noqa: E402

# Measured: 160 s for the v1.0.22 release binary under QEMU on a desktop PC. A Debug
# build has no optimisation and is slower, hence the wide margin.
BOOT_TIMEOUT = 1200


def main():
    start = time.time()
    with tempfile.TemporaryDirectory() as tmp:
        disc = os.path.join(tmp, "SMD0.IMG")
        with bz2.open(os.path.join(ROOT, "images", "SMD0.IMG.bz2")) as src, open(disc, "wb") as dst:
            shutil.copyfileobj(src, dst)
        with Nd100x(exe=os.environ["ND100X_EXE"], boot="smd", smd0=disc,
                    log_file=os.path.join(tmp, "emulator.log"), echo=False) as vm:
            vm.expect("RUNNING", timeout=BOOT_TIMEOUT)
            print("SINTRAN RUNNING after %.0f s" % (time.time() - start), flush=True)
            vm.escape()
            vm.login("SYSTEM")
            print("logged in as SYSTEM after %.0f s" % (time.time() - start))


if __name__ == "__main__":
    main()
