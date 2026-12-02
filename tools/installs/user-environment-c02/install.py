#!/usr/bin/env python3
"""Install User Environment C02, English (ND 210518C02) with ND's own installer.

    python3 tools/installs/user-environment-c02/install.py SOURCE.IMG RESULT.IMG

The installer is UE-INSTALL-C01:PROG on the language floppy 210518C02-EN-01D, a command
processor (XCOM) that runs the command file UE-INSTAL-EN-C02:COM from the same floppy.
It copies the files from the three 1.2 Mbyte floppies 210518C02-EN-01D, -XX-01D and
-XX-02D to user USER-ENVIRONMENT, patches its settings into the programs, loads and dumps
the UE programs reentrant (UE-LOAD:MODE), starts the profile server (@UE-FUNC-C START)
and enables UE on the terminals (UE-ENABLE:MODE). Every question and its answer below is
from a real screen of a run on lane 2 (nd100x, SINTRAN III VSX/500 L).

Needs on the pack: XMSG running (the FORTRAN500/COBOL500 lane-2 packs start XMSG M00 at
boot). ND's own text names XMSG as a prerequisite (product sheet ND-895256, D07).

At its end the installer says: "You must update your HENT-MODE and LOAD-MODE job files.
Insert in the HENT-MODE file: @MODE (USER-ENVIRONMENT)UE-LOAD:MODE,, and @MODE
(USER-ENVIRONMENT)UE-ENABLE:MODE,, ... Insert in the LOAD-MODE file (behind the point where
you start XMSG): @UE-FUNC-C START (NOT @RT UEXPS !!)". These packs have no HENT-MODE
file; their boot job is (SYSTEM)LOAD-MODE:BATC. The script puts "@UE-FUNC-C START" into
LOAD-MODE:BATC right after the XMSG start (with ndtool, while no emulator has the pack
open). The HENT-MODE lines are not added: after a second boot UE's log-in screen came up on
the console without them (the reentrant UE programs and the enabled terminal are kept on
the pack), measured 2026-12-02.

The check after the install: the UE programs in LIST-REENTRANT. After a second boot:
"UE P.server is started" from LOAD-MODE:BATC, and ESC on the console gives UE's log-in
screen (terminal type, then "Enter your name"). The check does NOT log in: the first UE
log-in as SYSTEM defines SYSTEM's UE password, and that is left to the user of the pack.

SOURCE.IMG is never opened by the emulator; only a run that passes every check is moved
to RESULT.IMG. The floppies come from the software archive, checked by md5.
"""

import os
import re
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from install_common import (COMMAND_PROMPT, INSTALL_FAILED, Regex, State, When,  # noqa: E402
                            arguments, deliver, enter_floppy, floppy, logged_in, machine,
                            prepare, run_dialogue)

# The three C02 floppies in the archive (catalog/floppies.json, product ND-210518 C02).
FLOPPIES = {"210518C02-EN-01D": "c339bde88a55217fd71d5cf62e744eb5",
            "210518C02-XX-01D": "abb222a0b256ad8927bf9b23c7992037",
            "210518C02-XX-02D": "a4ee8563f54800d37923bd9e2933e19d"}
FIRST = "210518C02-EN-01D"
INSTALLER = "(%s:FLOPPY-USER)UE-INSTALL-C01" % FIRST


def q(text):
    """A question of the command file: "^ASK ANS <text> @:" (its YESNO and GETPAR) or
    "^ASK ANSI <text>:" (GETPARI)."""
    return re.escape(text) + r"\s*@?:"


WORK = {}


def insert_floppy(vm, m):
    """'Insert floppy <name> in floppy station 1 unit 0 and type "CR".': put a copy of
    that floppy in unit 0, then Return."""
    # The installer names the floppy by its directory name as SINTRAN entered it:
    # "210518C02-EN" for 210518C02-EN-01D, "210518C02-XX-01" for 210518C02-XX-01D
    # (screens of 2026-12-02).
    name = {"210518C02-EN": "210518C02-EN-01D", "210518C02-XX-01": "210518C02-XX-01D",
            "210518C02-XX-02": "210518C02-XX-02D"}.get(m.group(1), m.group(1))
    if name not in FLOPPIES:
        raise SystemExit("the installer asks for floppy %s, which this script does not know" % name)
    copy = os.path.join(WORK["dir"], name + ".img")
    if not os.path.exists(copy):
        shutil.copyfile(floppy(FLOPPIES[name]), copy)
    vm.mount(0, copy)
    return ""


def remove_floppy(vm, m):
    vm.eject(0)
    return ""


INSERT = r'Insert floppy (\S+) in floppy station 1 unit 0 and type "CR"\.'
REMOVE = r'Type "CR" and remove floppy \S+ from station 1 unit 0'


def dialogue():
    floppies = [When(INSERT, insert_floppy, "copy"), When(REMOVE, remove_floppy, "copy")]
    return [
        # The console has no terminal type on these packs, so the command file asks for
        # one ("Unknown terminal type. Some terminal types: ... 53 - Tandberg-TDV2200/9-ND
        # NOTIS ..."), then sets it with @SET-TERMINAL-TYPE. 53: the NOTIS terminal of
        # its own list, which the ND office programs (WP-500) are made for.
        State("start", [When(r"Terminal type:", "53", "banner")], timeout=300),
        State("banner", [When(q('Type "return" to continue'), "", "ab")], timeout=300),
        State("ab", [When(q("Select A or B  (default: A) ?"), "A", "goon")]),
        State("goon", [When(q("Do you want to go on with the installation procedure (default: Yes)?"),
                            "Y", "menued")]),
        State("menued", [When(q("Do you want to install the Menu Editor (default: Yes)?"), "Y", "lib")]),
        State("lib", [When(q("Do you want to install the UE program library (default: Yes)?"),
                           "Y", "fix")]),
        State("fix", [When(q("Do you want the Profile Server segment to be fixed (default: No)?"),
                           "N", "attempts")]),
        State("attempts", [When(q("Type a number from 1 to 63 (or 9999)  (default: 7)?"), "", "reset")]),
        State("reset", [When(q("If no auto reset is wanted, then type: 9999 (default: 20 min.)"),
                             "", "passw")]),
        State("passw", [When(q("Do you want this option (default: No)?"), "N", "adp")]),
        # SINTRAN K or later: UE-CH-LAMU tests the ADP segment. On these packs: "You have
        # got the adp segment on your machine, but it is not switched on." N: go on
        # without it (yes stops the installer for an S3-CONFIG change and a cold start).
        State("adp", [When(q("Do you want to stop and do the reconfiguration (default: Yes) ?"),
                           "N", "integr")], timeout=600),
        State("integr", [When(q("Do you want these functions, press ? for more info (default: Yes)?"),
                              "Y", "clock")], timeout=600),
        State("clock", [When(q("Do you want this function (default: Yes)?"), "Y", "dir")]),
        State("dir", [When(q("type the name of the directory, else type RETURN"), "", "space")],
              timeout=600),
        # The new user has 0 pages: "1230 more pages must be given to SINTRAN user
        # PACK-ONE:USER-ENVIRONMENT. You may give SINTRAN commands prefixed by @, here.
        # ( Hint:  @GIVE-USER-SPACE PACK-ONE:USER-ENVIRONMENT 1230 )". The installer's
        # own hint is typed, then Return when it asks again.
        State("space", [When(r"\( Hint:  (@GIVE-USER-SPACE \S+ \d+) \)\s*Type RETURN when finished @:",
                             lambda vm, m: m.group(1), "spacedone")], timeout=600),
        State("spacedone", [When(q("Type RETURN when finished"), "", "copy")], timeout=600),
        # Copy, then the :CONF files dumped into the programs ('Type "return" to
        # continue.'), UE-LOAD:MODE and UE-ENABLE:MODE written ("This is terminal number:
        # 1D."), then DO_IT ('Type "return" when you have read this.'), which loads and
        # dumps UE reentrant, starts the profile server and enables the terminals.
        State("copy", floppies + [When(q('Type "return" to continue.'), "", "enable")],
              timeout=1800),
        State("enable", [When(q("Do you want to enable UE on all of the terminals (default: Yes)?"),
                              "Y", "readdo")], timeout=1800),
        State("readdo", [When(q('Type "return" when you have read this.'), "", "read1")],
              timeout=1800),
        State("read1", [When(q('Type "return" when you have read this'), "", "read2")], timeout=1800),
        State("read2", [When(q('Type "return" when you have read this'), "", "end"),
                        When(COMMAND_PROMPT, done=True)], timeout=600),
        State("end", [When(COMMAND_PROMPT, done=True)], timeout=600),
    ]


# The command file's own abort text ("UE installation procedure is aborted.") and the
# failure lines every install script stops on.
FAILED = r"installation procedure is aborted|" + INSTALL_FAILED

# The reentrant subsystems (USER-ENVIRONMENT)UE-LOAD:MODE makes (HD00_imaged.img's C02
# install has the same six).
REENTRANT = ("UE-LOGIN-C", "UE-RUN-C", "UE-FUNC-C", "UE-PMAN-C", "UE-ME-C", "UE-MENU-C")


def check_reentrant(vm):
    out = vm.command("LIST-REENTRANT", timeout=60)
    missing = [n for n in REENTRANT if not re.search(r"\b%s\b" % re.escape(n), out)]
    if missing:
        raise SystemExit("FAIL: not reentrant after the install: %s\n%s" % (", ".join(missing), out))
    vm.note("reentrant: %s" % ", ".join(REENTRANT))


LOAD_MODE = "SYSTEM/LOAD-MODE:BATC"
XMSG_STARTED = b"@HOLD 3 2\r\n"   # the line after @START-XMSG / @EXIT in LOAD-MODE:BATC
UE_START = b"@UE-FUNC-C START\r\n"


def add_ue_start(pack, work):
    """Put @UE-FUNC-C START into (SYSTEM)LOAD-MODE:BATC right after the XMSG start, as
    the installer's closing text asks. The file's bytes are kept as they are (some
    characters carry the parity bit), the new line is plain ASCII with CR LF like the
    others."""
    d = os.path.join(work, "load-mode")
    os.makedirs(d, exist_ok=True)
    subprocess.run(["ndtool", "-x", LOAD_MODE, pack], cwd=d, check=True,
                   stdout=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
    raw = open(os.path.join(d, "LOAD-MODE.BATC"), "rb").read()
    plain = bytes(b & 0x7f for b in raw)
    if UE_START in plain:
        return
    at = plain.find(XMSG_STARTED)
    if at < 0 or b"@START-XMSG" not in plain[:at]:
        raise SystemExit("LOAD-MODE:BATC has no XMSG start where expected:\n%s" % plain.decode())
    at += len(XMSG_STARTED)
    new = os.path.join(d, "LOAD-MODE.BATC.new")
    with open(new, "wb") as f:
        f.write(raw[:at] + UE_START + raw[at:])
    subprocess.run(["ndtool", "--overwrite", "--put", new, LOAD_MODE, pack], check=True,
                   stdout=subprocess.DEVNULL, stdin=subprocess.DEVNULL)


def check_after_boot(vm):
    """The profile server started by LOAD-MODE:BATC, then ESC gives UE's log-in screen
    (screens of 2026-12-02: "Security check ...", then either "This terminal type is
    unknown" / "Terminal type?" or the list "Available terminal types are: ..." / "What is
    your terminal type?" - both seen, the second when ESC came right after the profile
    server start - then the USER ENVIRONMENT box with "Enter your name     :")."""
    vm.expect("RUNNING", timeout=600)
    vm.expect("UE P.server is started", timeout=600)
    # ESC right after that line gave "Error location: UE profile server not available /
    # Status : The User Environment system is not running" (2026-12-02); the rest of
    # LOAD-MODE:BATC runs first. Its last console report is the MTAD server's.
    vm.expect("MTAD server initiated and started", timeout=600)
    vm.send("\x1b")
    vm.expect(Regex(r"[Tt]erminal type\?"), timeout=300)
    vm.sendline("53")
    vm.expect("Enter your name", timeout=300)
    vm.note("after a second boot: UE log-in screen on the console")


def main():
    a = arguments(__doc__)
    work, pack, ini = prepare(a, "install-user-environment-c02-", floppy(FLOPPIES[FIRST]))
    WORK["dir"] = work
    with machine(a.nd100x, ini, work, "install") as vm:
        logged_in(vm)
        enter_floppy(vm, 0)
        vm.sendline(INSTALLER)
        run_dialogue(vm, dialogue(), fail=FAILED, silence=a.silence, total=a.total)
        check_reentrant(vm)
    add_ue_start(pack, work)
    with machine(a.nd100x, ini, work, "reboot") as vm:
        check_after_boot(vm)
    deliver(pack, a.result)
    print("Result: %s   (logs and transcripts in %s)" % (a.result, work))
    print("PASS: User Environment C02 installed; UE log-in screen after a second boot.")


if __name__ == "__main__":
    main()
