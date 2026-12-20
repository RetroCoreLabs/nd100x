#!/usr/bin/env python3
"""SINTRAN validation run for the HDLC controller: two nd100x machines, XMSG over HDLC TCP.

Machine A boots SINTRAN K as system 100 and listens on the HDLC port. Machine B boots a
copy of the same disc changed to system 101 (ndtool --set-cpu 101, which also clears the
"directory entered" stamp) and connects to A. On both machines the script makes the TAD
service available, starts the XMSG link and declares the direct HDLC route (the system
names D100 and D101 are already on the K disc), and checks that each side shows a direct
route to the other. Then, from A over XMSG remote file access: LIST-FILES on B, COPY-FILE of a
400-line test file from A to B and back again under a new name, then COPY TERMINAL of the
returned file on A: every line must come back as sent, in order. Last, A runs CONNECT-TO
D101, sends ESC, logs in on B as SYSTEM and types commands.

After the run the script takes the two new files out of the disc image files with ndtool;
each must hold exactly the lines that were sent.

Both machines run on copies of the disc in OUT_DIR, so the original image is never written.
nd100x opens those copies itself (no work_dir), so the files ndtool reads afterwards are the
ones SINTRAN wrote. With work_dir the expect library would make a second copy, nd100x would
write that one, close() would delete it, and ndtool would read an image nobody wrote
(BUGS.md H5).

Each machine's hdlc log (every IOX to the card, every DMA block, every level 12/13
interrupt) is written to OUT/a.log and OUT/b.log, the screens to OUT/a.txt and OUT/b.txt.
Run it on two builds and compare the logs to check a change to the HDLC card.

Usage:
    hdlc_xmsg_two_systems.py OUT_DIR [--exe ND100X] [--disc BIGDISK0-K-100.IMG] [--port 4799]

Needs: ndtool on PATH, the SINTRAN K disc BIGDISK0-K-100.IMG (not in the repository).
Exit code 0 when the remote listing, both file copies and the remote login all worked.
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


TEST_FILE = "HDLCTEST:SYMB"


def test_text():
    """About 20 KB of numbered text lines, so a lost or repeated block shows."""
    rows = []
    for i in range(400):
        rows.append("HDLC XMSG FILE TRANSFER TEST LINE %05d ABCDEFGHIJKLMNOPQRSTUVWXYZ\r\n" % i)
    return "".join(rows).encode("ascii")


def extract(image, name, outdir):
    """Take SYSTEM/<name> out of a disc image (parity stripped) and return its bytes."""
    os.makedirs(outdir, exist_ok=True)
    subprocess.run(["ndtool", "-x", "-p", "-o", outdir, "-F", "SYSTEM/" + name, image],
                   check=True, capture_output=True, text=True)
    for root, _dirs, files in os.walk(outdir):
        for f in files:
            if f.upper() == name.replace(":", ".").upper():  # ndtool writes NAME.TYPE
                return open(os.path.join(root, f), "rb").read()
    return None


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
    disc100 = os.path.join(out, "K-100.IMG")
    disc101 = os.path.join(out, "K-101.IMG")
    shutil.copyfile(disc, disc100)
    make_system_101(disc, disc101)
    want = test_text()
    host_test = os.path.join(out, TEST_FILE.replace(":", "."))
    open(host_test, "wb").write(want)
    subprocess.run(["ndtool", "-p", "-f", "--put", host_test, "SYSTEM/" + TEST_FILE, disc100],
                   check=True)

    def mk(name, smd0, hdlc):
        # No work_dir: nd100x must write smd0 itself, the file checked after the run (H5).
        return Nd100x(exe=args.exe, boot="smd", smd0=smd0, cputype="ND100CX",
                      log_file=os.path.join(out, name + ".log"),
                      log_keep=KEEP, echo=False, transcript=os.path.join(out, name + ".txt"),
                      extra_args=["--hdlc=" + hdlc, LOG])

    a = mk("a", disc100, "1:%d" % args.port)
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

    def run(vm, name, text, timeout=900):
        """Type a command and wait for SINTRAN's next @ prompt: a remote file copy
        can stay silent far longer than settle()'s quiet time."""
        vm.note("=== " + text)
        start = len(vm.before())
        vm.sendline(text)
        vm.expect(Regex(r"\n@"), timeout=timeout)
        vm.settle(quiet=2, timeout=60)
        got = vm.before()[start:]  # everything the command printed, prompt included
        print("%s> %s\n%s" % (name, text, got))
        return got

    ok = False
    files_ok = False
    keep = False  # a failed file check keeps both disc images in OUT_DIR to look at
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
        files_ok = True
        got = run(a, "a", "LIST-FILES D101(SYSTEM).,,")
        if "D101." not in got:
            print("a: remote LIST-FILES shows no D101 file")
            files_ok = False
        # A -> B: create HDLCW on B from A's test file
        run(a, "a", 'COPY-FILE D101(SYSTEM)."HDLCW:SYMB",%s' % TEST_FILE)
        got = run(a, "a", "LIST-FILES D101(SYSTEM).HDLCW,,")
        if "HDLCW:SYMB" not in got:
            print("a: HDLCW:SYMB not listed on D101 after the copy")
            files_ok = False
        # B -> A: create HDLCR on A from B's new file
        run(a, "a", 'COPY-FILE "HDLCR:SYMB",D101(SYSTEM).HDLCW:SYMB')
        # The file has now gone A -> B -> A over XMSG. SINTRAN on A prints it, and
        # every line must come back as sent, in order, none lost or repeated.
        shown = run(a, "a", "COPY TERMINAL,HDLCR:SYMB")  # COPY-FILE takes disc files only
        sent = want.decode("ascii").split("\r\n")[:-1]
        back = [ln.strip() for ln in shown.replace("\r", "").split("\n")
                if ln.startswith("HDLC XMSG FILE TRANSFER TEST LINE")]
        if back == sent:
            print("a: HDLCR:SYMB printed by SINTRAN: %d lines, same as sent" % len(back))
        else:
            print("a: HDLCR:SYMB differs: %d lines back, %d sent" % (len(back), len(sent)))
            for i in range(min(len(back), len(sent))):
                if back[i] != sent[i]:
                    print("  first difference at line %d: %r" % (i, back[i]))
                    break
            files_ok = False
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
    try:
        if ok and files_ok:
            on_b = extract(disc101, "HDLCW:SYMB", os.path.join(out, "x101"))
            on_a = extract(disc100, "HDLCR:SYMB", os.path.join(out, "x100"))
            for where, data in (("B HDLCW:SYMB", on_b), ("A HDLCR:SYMB", on_a)):
                if data is None:
                    print("%s: not in the disc image file" % where)
                    files_ok = False
                    continue
                same = data.rstrip(b"\0") == want
                print("%s: %d bytes, %s" % (where, len(data), "same as sent" if same else "DIFFERENT"))
                if not same:
                    files_ok = False
        if not files_ok:
            keep = True  # look at the images by hand; they stay in OUT_DIR
            for img in (disc100, disc101):
                print("files in %s:" % img)
                r = subprocess.run(["ndtool", "-t", "-F", "SYSTEM/HDLC*", img],
                                   capture_output=True, text=True)
                print(r.stdout + r.stderr)
    finally:
        for f in ((host_test,) if keep else (disc100, disc101, host_test)):
            if os.path.exists(f):
                os.remove(f)
        for d in ("x100", "x101"):
            shutil.rmtree(os.path.join(out, d), ignore_errors=True)
    print("remote login:", "ok" if ok else "FAILED")
    print("remote files:", "ok" if files_ok else "FAILED")
    ok = ok and files_ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
