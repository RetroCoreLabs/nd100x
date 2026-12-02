#!/usr/bin/env python3
"""Install FORTRAN-500 K02 (ND 210190K02) with ND's own installer.

    python3 tools/installs/fortran-500-k02/install.py SOURCE.IMG RESULT.IMG

Needs on the pack: the reentrant ND-500-MONITOR (tools/installs/nd500-monitor-reentrant).
The installer's module 3 (check environment) refuses to go on without
(SYSTEM)EXCEPT-LIB-D:NRF (screen of 2026-12-02: "No  (SYSTEM)EXCEPT-LIB-D:NRF  !",
"The environment is NOT OK. You cannot COPY before environment is ok!"). That file is
ND's exception library, product 210511, which comes on its own floppy with no installer
(210511D02-XX-01D: EXCEPT-LIB-D02:NRF and EXCEPT-TPS-D02:NRF only). The script copies it
to SYSTEM from that floppy first, the way an operator would.

What the installer leaves (its own log, (SYSTEM)IN-FORT-XX-K02:LOGG, 2026-12-02):
FORTRAN-LIB-K02:NRF copied to SYSTEM with BACKUP-SYSTEM COPY; the domain copied to SYSTEM
with the Linkage-Loader's COPY-DOMAIN; four mode files IN-FORT-K02-04..01:MODE run; and
FORTRAN-500-K02 defined as a standard domain. It asks the operator to add the
DEFINE-STANDARD-DOMAIN to (SYSTEM)ND500-HENT:MODE; this script does not, and the
definition was still there after a second boot.

SOURCE.IMG is never opened by the emulator; only a run that passes every check is
moved to RESULT.IMG. The floppies come from the software archive, checked by md5.
"""

import os
import re
import shutil
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from install_common import (COMMAND_PROMPT, DELETE_CURRENT_Q, DELETE_PREVIOUS_Q,  # noqa: E402
                            PRESS_CR, Menu, Regex, State, When, arguments,
                            check_standard_domain, eject_floppy, enter_floppy, floppy,
                            install_product, standard_domains)

# The archive has two floppies named 210190K02-XX-01D. Their installer files
# (IN-FORT-XX-K02:PROG, :INIT, :RSRC) are byte-equal, so this dialogue fits both;
# FORTRAN-500-K02:PSEG and :LINK differ between them (compared 2026-12-02 with
# ndtool -x). --floppy picks one; the first is the default.
FLOPPIES = {"7cde7e41": "7cde7e416ca1ec59c9698dc06896d4a0",
            "f6dc51b1": "f6dc51b14ab849a88bf3eca129ded1c1"}
# The K01 floppy (210190K01-XX-01D) holds IN-FORT-XX-K01:PROG with the user and
# FORTRAN-TPS question texts but not "Select module" or "former revision" (a byte
# search of the floppy, 2026-12-02; its installer was not run), so this table is
# not known to fit it.
INSTALLER = "(210190K02-XX-01D:FLOPPY-USER)IN-FORT-XX-K02:PROG"

EXCEPT_FLOPPY = "210511D02-XX-01D"
EXCEPT_FLOPPY_MD5 = "a1ffea6503f22440d06217873f3c0039"
EXCEPT_FILE = "EXCEPT-LIB-D02:NRF"

# The screens, as seen on 2026-12-02 (transcripts in the work folder of each run).
# Main menu: "1 Get information, 2 Delete product files, 3 Check environment and
# resources, 4 Copy product files, 5 Exit program"; the default is the module the
# installer expects next, as in the Linkage-Loader framework (install_common.Menu).
SELECT = r">>Select module \(default:'(\d)'\):"
# Module 1.
USER_Q = r">>On which user do want to place the files of the product \(default:'SYSTEM'\):"
# "Do you want to install FORTRAN-TPS ?  The alternatives are: 1. No 2. Yes
# 3. Only the TPS version". 1: the TPS (transaction system) library is not wanted.
TPS_Q = r">>Give your choice \(1, 2 or 3\) \(default:'1'\):"
# Module 2, between the "previous" and the "current" question.
# Module 4: "Remove floppy 210190K--01D from station 1 unit 0." in a MESSAGE box,
# then the box's closing line of dashes, then Press CR (install_common.REMOVE_FLOPPY
# has no room for the dashes).
REMOVE_FLOPPY_BOX = r'Remove floppy \S+ from station 1 unit 0\.\s*-*\s*' + PRESS_CR
HENT_NOTE = (r"Remember to append these lines to the ND500-HENT file on user SYSTEM:.*?"
             r"DEFINE-STANDARD-DOMAIN FORTRAN-500-K02 \(SYSTEM\)FORTRAN-500-K02\s*-*\s*"
             + PRESS_CR)
SAVE_PARAMS_Q = r">>Do you want to save the installation parameters ?:"
FORMER_Q = r">>Do you want to delete former revision of the product ?:"


class FortMenu(Menu):
    """install_common.Menu with this installer's menu line."""

    def when(self):
        return When(SELECT, self.reply, self.goto)


def dialogue():
    menu = FortMenu({1: "m1-user", 2: "m2-previous", 3: "menu", 4: "m4", 5: "m5"})
    return [
        # One MESSAGE box ("IN-FORT-XX-K02:LOGG will be created on user SYSTEM") and
        # its Press CR, then the menu.
        State("start", [When(PRESS_CR, "", "start"), menu.when()], timeout=300),
        menu.state(),
        State("m1-user", [When(USER_Q, "", "m1-tps")]),
        State("m1-tps", [When(TPS_Q, "1", "menu")]),
        # A first install: nothing to delete.
        State("m2-previous", [When(DELETE_PREVIOUS_Q, "N", "m2-former")]),
        State("m2-former", [When(FORMER_Q, "N", "m2-current")]),
        State("m2-current", [When(DELETE_CURRENT_Q, "N", "menu")]),
        # Module 3 asks nothing: "Checking...", then "The environment is OK." in a
        # MESSAGE box and back to the menu (or ENV_FAILED and the menu again on 3).
        # Module 4: MESSAGE boxes "Copy FORTRAN-LIB-K02:NRF to user SYSTEM", "Copy
        # domain FORTRAN-500-K02 to user SYSTEM", then the floppy box.
        State("m4", [When(REMOVE_FLOPPY_BOX, eject_floppy, "m4-after")], timeout=900),
        # Then "E N D  C O P Y", four mode files IN-FORT-K02-04..01:MODE, "Define
        # FORTRAN-500-K02 as a standard-domain", and a note to add to ND500-HENT
        # @ND-500-MONITOR / DEFINE-STANDARD-DOMAIN FORTRAN-500-K02 (SYSTEM)FORTRAN-500-K02,
        # ending in Press CR.
        State("m4-after", [When(HENT_NOTE, "", "menu")], timeout=1800),
        # Module 5: "I N S T A L L A T I O N - F I N I S H E D", then a question.
        # N: the parameters are not saved (the distribution floppy is out of the drive
        # and stays as it came from the archive).
        State("m5", [When(SAVE_PARAMS_Q, "N", "end")], timeout=300),
        State("end", [When(COMMAND_PROMPT, done=True)]),
    ]


# Module 3 says this when a file it needs is missing; the menu then comes back with
# default 3 and the run stops there as "module 3 did not finish".
ENV_FAILED = r"The environment is NOT OK"


def copy_except_lib(vm, work):
    """Copy EXCEPT_FILE to SYSTEM from its own floppy: mount it in unit 0,
    @ENTER-DIRECTORY, @COPY-FILE, @RELEASE-DIRECTORY, then put the installer floppy
    back in unit 0. Nothing is done when SYSTEM has an EXCEPT-LIB-D file already."""
    have = vm.command("LIST-FILES (SYSTEM)EXCEPT-LIB-D,,", timeout=60)
    if re.search(r"EXCEPT-LIB-D\d\d:NRF", have):
        vm.note("SYSTEM already has an EXCEPT-LIB-D library")
        return
    copy = os.path.join(work, EXCEPT_FLOPPY + ".img")
    shutil.copyfile(floppy(EXCEPT_FLOPPY_MD5), copy)
    vm.mount(0, copy)
    enter_floppy(vm, 0)
    out = vm.command('COPY-FILE "(SYSTEM)%s",(%s:FLOPPY-USER)%s'
                     % (EXCEPT_FILE, EXCEPT_FLOPPY, EXCEPT_FILE), timeout=300)
    vm.command("RELEASE-DIRECTORY %s" % EXCEPT_FLOPPY, timeout=60)
    vm.mount(0, os.path.join(work, "floppy0.img"))
    listed = vm.command("LIST-FILES (SYSTEM)EXCEPT-LIB-D,,", timeout=60)
    if re.search(r"NO |ILLEGAL|ERROR", out) or EXCEPT_FILE not in listed:
        raise SystemExit("FAIL: could not copy %s to SYSTEM:\n%s\n%s" % (EXCEPT_FILE, out, listed))
    vm.note("%s copied to SYSTEM from %s" % (EXCEPT_FILE, EXCEPT_FLOPPY))


def check(vm, what):
    """FORTRAN-500-K02 is a standard domain on (SYSTEM)FORTRAN-500-K02:PSEG (where
    module 4 put it; LIST-STANDARD-DOMAINS of 2026-12-02), and @FORTRAN-500-K02 runs
    the compiler to its FTN: prompt."""
    check_standard_domain(standard_domains(vm), "FORTRAN-500-K02",
                          "(PACK-ONE:SYSTEM)FORTRAN-500-K02:PSEG", what)
    vm.sendline("FORTRAN-500-K02")
    vm.expect(Regex(r"FTN:"), timeout=300, abort=Regex(r"NO SUCH|error|ERROR"))
    # The compiler's first line, seen 2026-12-02: "ND-500 ANSI 77 FORTRAN COMPILER - 210190K02"
    m = re.search(r"ND-500 ANSI 77 FORTRAN COMPILER - (\S+)", vm.before()[-800:])
    vm.command("EXIT", timeout=60)
    if not m:
        raise SystemExit("FAIL (%s): @FORTRAN-500-K02 printed no version line" % what)
    vm.note("%s: FORTRAN-500-K02 standard domain, runs, version %s" % (what, m.group(1)))
    return m.group(1)


def main():
    a = arguments(__doc__, lambda ap: ap.add_argument(
        "--floppy", choices=sorted(FLOPPIES), default="7cde7e41",
        help="which archive copy of 210190K02-XX-01D (first 8 digits of its md5)"))
    first, second = install_product(
        a, "install-fortran-500-k02-", floppy(FLOPPIES[a.floppy]), INSTALLER, dialogue, check,
        needs=("ND-500-MONITOR",), before=copy_except_lib)
    print("PASS: FORTRAN-500 K02 installed and runs (%s); after a second boot: %s."
          % (first, second))


if __name__ == "__main__":
    main()
