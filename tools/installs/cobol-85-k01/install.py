#!/usr/bin/env python3
"""Install ND COBOL-85 K01 (ND 210177K01) for the ND-500/5000 from its floppy.

    python3 tools/installs/cobol-85-k01/install.py SOURCE.IMG RESULT.IMG

The floppy (210177K01-XX-01D) holds no installer and no install mode file: the compiler
is an old-format domain (COBOL-85-K01:PSEG/:DSEG/:LINK with its entry in the floppy's
DESCRIPTION-FILE:DESC) and the run-time library COBOL-85-LIB-K01:NRF. So this script uses
the way ND documents for moving a domain to another installation (ND-500 Loader Monitor,
ND-60.136.04, section 6.1.8 COPY-DOMAIN): the receiving user enters the Linkage-Loader,
which makes a description file if the user has none, and copies the domain with the
source prefixed by the floppy's directory and user. Then, as ND's COBOL manual starts the
compiler (ND-60.144.3, section 1.3.1: "@ND COBOL"), the domain is made the standard
domain COBOL in the ND-500 monitor. The library is copied with @COPY-FILE under its own
name.

Needs on the pack: the reentrant ND-500-MONITOR (tools/installs/nd500-monitor-reentrant)
and the LINKAGE-LOADER standard domain (tools/installs/linkage-loader-h02).
Everything goes to user SYSTEM.

State 2026-12-01: every install step runs and COBOL shows as an initialized standard
domain, but `@ND COBOL` then prints nothing (no banner, no `*`, waited over 10 minutes), so
the check fails and no RESULT.IMG is made (nd-lang BUGS.md P15).

SOURCE.IMG is never opened by the emulator; only a run that passes every check is moved
to RESULT.IMG. The floppy comes from the software archive, checked by md5.
"""

import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from install_common import (Regex, arguments, check_standard_domain, deliver,  # noqa: E402
                            enter_floppy, floppy, logged_in, machine, make_room, prepare,
                            require_reentrant, standard_domains, start_nd5000)

FLOPPY_MD5 = "6a774ca2eac376a4a060d5a375d6ad2c"     # archive entry 210177K01-XX-01D
SOURCE = "(210177K01-XX-01D:FLOPPY-USER)"
# COBOL-85-K01 :PSEG 130 + :DSEG 64 + :LINK 9 pages, COBOL-85-LIB-K01:NRF 142 pages,
# and a new DESCRIPTION-FILE:DESC (8 pages on the floppy).
PAGES = 400
NLL = Regex(r"Nll:")
MONITOR = Regex(r"ND-5000?:")
FAILED = r"NO SUCH|ILLEGAL|NO MORE PAGES|not found|NOT [A-Z]+ ACCESS|[Ee]rror"


def run(vm, text, until, timeout=300):
    out = vm.command(text, until=until, timeout=timeout)
    if re.search(FAILED, out):
        raise SystemExit("FAIL: %s:\n%s" % (text, out))
    return out


def install(vm):
    make_room(vm, "SYSTEM", PAGES)
    enter_floppy(vm, 0)
    run(vm, 'COPY-FILE "COBOL-85-LIB-K01:NRF",%sCOBOL-85-LIB-K01:NRF' % SOURCE,
        Regex(r"^@ ?$"))
    vm.sendline("ND-500-MONITOR")
    vm.expect(MONITOR, timeout=120)
    vm.sendline("LINKAGE-LOADER")
    vm.expect(NLL, timeout=300, abort=Regex(r"error|No such"))
    run(vm, 'COPY-DOMAIN %sCOBOL-85-K01,"COBOL-85-K01"' % SOURCE, NLL, timeout=900)
    vm.note(run(vm, "LIST-DOMAIN COBOL-85-K01", NLL))
    run(vm, "EXIT", MONITOR)
    run(vm, "DEFINE-STANDARD-DOMAIN COBOL,(SYSTEM)COBOL-85-K01", MONITOR)
    vm.command("EXIT", timeout=60)
    vm.eject(0)


def check(vm, what):
    """COBOL is a standard domain on (SYSTEM)COBOL-85-K01, and it starts: @ND COBOL
    prints the compiler's banner and its prompt *."""
    check_standard_domain(standard_domains(vm), "COBOL",
                          "(PACK-ONE:SYSTEM)COBOL-85-K01:PSEG", what)
    vm.sendline("ND COBOL")
    vm.expect(Regex(r"^\*"), timeout=300, abort=Regex(r"NO SUCH|error|ILLEGAL"))
    banner = vm.before()[-400:]
    vm.command("EXIT", timeout=60)
    m = re.search(r"COBOL[^\n]*", banner)
    vm.note("%s: COBOL standard domain, starts: %s" % (what, m.group(0) if m else "?"))
    return m.group(0).strip() if m else "?"


def main():
    a = arguments(__doc__)
    work, pack, ini = prepare(a, "install-cobol-85-k01-", floppy(FLOPPY_MD5))
    with machine(a.nd100x, ini, work, "install") as vm:
        logged_in(vm)
        require_reentrant(vm, ("ND-500-MONITOR", "LINKAGE-LOADER"))
        start_nd5000(vm)
        install(vm)
        first = check(vm, "after install")
    with machine(a.nd100x, ini, work, "reboot") as vm:
        logged_in(vm)
        start_nd5000(vm)
        second = check(vm, "after a second boot")
    deliver(pack, a.result)
    print("Result: %s   (logs and transcripts in %s)" % (a.result, work))
    print("PASS: COBOL-85 K01 installed and starts (%s); after a second boot: %s." % (first, second))


if __name__ == "__main__":
    main()
