#!/usr/bin/env python3
"""SINTRAN validation run for the HDLC controller: two nd100x machines, XMSG over HDLC TCP.

Machine A boots SINTRAN K as system 100 and listens on the HDLC port. Machine B boots a
copy of the same disc changed to system 101 (ndtool --set-cpu 101, which also clears the
"directory entered" stamp) and connects to A. On both machines the script makes the TAD
service available, starts the XMSG link and declares the direct HDLC route (the system
names D100 and D101 are already on the K disc), and checks that each side shows a direct
route to the other. Then A runs CONNECT-TO D101, sends ESC, logs in on B as SYSTEM and types commands,
so real XMSG/TAD traffic crosses the link both ways.

Each machine's hdlc log (every IOX to the card, every DMA block, every level 12/13
interrupt) is written to OUT/a.log and OUT/b.log, the screens to OUT/a.txt and OUT/b.txt.
Run it on two builds and compare the logs to check a change to the HDLC card.

Usage:
    hdlc_xmsg_two_systems.py OUT_DIR [--exe ND100X] [--disc BIGDISK0-K-100.IMG] [--port 4799]

Needs: ndtool on PATH, the SINTRAN K disc BIGDISK0-K-100.IMG (not in the repository).
Exit code 0 when the remote login reached the remote command prompt, 1 otherwise.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from nd100x_expect import Nd100x, Regex  # noqa: E402

KEEP = r"hdlc|HDLC|IRQ"
LOG = "--log=*:warn,hdlc:debug"  # the wildcard must come first, or hdlc:debug is lost


def make_system_101(src, dest):
    """Copy the K disc and make the copy system 101."""
    shutil.copyfile(src, dest)
    subprocess.run(["ndtool", "--set-cpu", "101", dest], check=True)
    ident = subprocess.run(["ndtool", "--cpu-identity", dest], check=True,
                           capture_output=True, text=True).stdout
    if "CPU number        101" not in ident or "not entered" not in ident:
        raise SystemExit("ndtool did not make the disc system 101:\n" + ident)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--exe", default=None)
    ap.add_argument("--disc", default="BIGDISK0-K-100.IMG")
    ap.add_argument("--port", type=int, default=4799)
    args = ap.parse_args()

    out = os.path.abspath(args.out)
    os.makedirs(out, exist_ok=True)
    disc = os.path.abspath(args.disc)
    disc101 = os.path.join(out, "K-101.IMG")
    make_system_101(disc, disc101)

    def mk(name, smd0, hdlc):
        return Nd100x(exe=args.exe, boot="smd", smd0=smd0, cputype="ND100CX",
                      work_dir=os.path.join(out, name), log_file=os.path.join(out, name + ".log"),
                      log_keep=KEEP, echo=False, transcript=os.path.join(out, name + ".txt"),
                      extra_args=["--hdlc=" + hdlc, LOG])

    a = mk("a", disc, "1:%d" % args.port)
    b = None

    def idle(sec):
        t = time.time()
        while time.time() - t < sec:
            a.poll()
            b.poll()

    def say(vm, name, text):
        vm.note("=== " + text)
        vm.sendline(text)
        got = vm.settle(quiet=4, timeout=120)
        print("%s> %s\n%s" % (name, text, got))
        return got

    ok = False
    try:
        a.start()
        a.expect("RUNNING", timeout=300)
        b = mk("b", disc101, "1:127.0.0.1:%d" % args.port)
        b.start()
        b.expect("RUNNING", timeout=300)
        idle(60)  # start-up jobs
        for vm in (a, b):
            vm.note("=== LOGIN")
            vm.escape()
            vm.login("SYSTEM")
        for vm, name, peer in ((a, "a", "D101"), (b, "b", "D100")):
            say(vm, name, "START-TAD")
            say(vm, name, "TADA")
            say(vm, name, "SET-AVAIL")
            say(vm, name, "EXIT")
            say(vm, name, "XMSG-COMMAND")
            say(vm, name, "START-LINK,1360,,,-1,,")
            # The names D100 and D101 are already on the K disc (DEF-REMOTE answers
            # "Another port already has this name"), so they are not defined here.
            say(vm, name, "DEFINE-SYSTEM-ROUTE,,%s" % peer)  # asks "Via system?"
            say(vm, name, "")  # no via system = a direct line
        idle(30)
        routed = True
        for vm, name, peer_no in ((a, "a", "101"), (b, "b", "100")):
            say(vm, name, "LIST-LINK,,,,")
            info = say(vm, name, "LIST-ROUTING-INFO,,,,")
            if not re.search(r"%s\s+L: \*->%s\s" % (peer_no, peer_no), info):
                print("%s: no direct route to %s" % (name, peer_no))
                routed = False
            say(vm, name, "EXIT")
        if not routed:
            raise SystemExit("XMSG route to the peer is missing")
        say(a, "a", "CONNECT-TO D101")
        a.note("=== ESC")
        a.send("\x1b")  # a fresh SINTRAN line answers only after ESC
        print("a esc:", a.settle(quiet=6, timeout=120))
        say(a, "a", "SYSTEM")
        got = say(a, "a", "")
        ok = "OK" in got and "@" in got
        say(a, "a", "WHO-IS-ON")
        say(a, "a", "LOGOUT")
        idle(10)
    finally:
        for vm in (a, b):
            if vm:
                vm.close()
        if os.path.exists(disc101):
            os.remove(disc101)
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
