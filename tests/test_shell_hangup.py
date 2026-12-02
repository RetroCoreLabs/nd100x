#!/usr/bin/env python3
"""The terminal of nd100x --shell is closed (SIGHUP): at the prompt, and while a program computes
without end. The shell must come to its own end, where the session's files and reservations are
given back; nothing of that may run inside the signal handler.

Standard input is a pseudo-terminal that is closed as a window is (the kernel sends SIGHUP);
standard output is a file, so that what nd100x prints afterwards can be read. The emulator is
ND100X_EXE (set by CTest) or the build/bin/nd100x next to this repository."""

import os
import pty
import signal
import struct
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x")


def prog(words):
    head = struct.pack(">6H", 0, 0, 0, len(words) - 1, 0o177777, 0)
    body = head.ljust(512, b"\0") + struct.pack(">%dH" % len(words), *words)
    return body.ljust(2048, b"\0")


class ShellHangup(unittest.TestCase):
    def run_and_close(self, typed, wait_for):
        with tempfile.TemporaryDirectory() as root:
            os.mkdir(os.path.join(root, "SYSTEM"))
            with open(os.path.join(root, "LOOP.PROG"), "wb") as f:
                f.write(prog([0o124000]))  # JMP *
            out_path = os.path.join(root, "out.txt")
            exe = os.path.abspath(EXE)
            pid, fd = pty.fork()
            if pid == 0:
                out = os.open(out_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
                os.dup2(out, 1)
                os.dup2(out, 2)
                os.chdir(root)
                os.execv(exe, [exe, "--shell", "--nd100-root=" + root])
            end = time.time() + 20
            text = b""
            sent = False
            while time.time() < end and wait_for not in text:
                if os.path.exists(out_path):
                    with open(out_path, "rb") as f:
                        text = f.read()
                if not sent and b"Type 'HELP'" in text:
                    time.sleep(0.2)
                    os.write(fd, typed)
                    sent = True
                time.sleep(0.05)
            time.sleep(0.5)
            os.close(fd)
            status = None
            for _ in range(200):
                got, st = os.waitpid(pid, os.WNOHANG)
                if got:
                    status = st
                    break
                time.sleep(0.1)
            else:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
            with open(out_path, "rb") as f:
                text = f.read()
            return status, text.decode("latin-1")

    def check(self, typed, wait_for):
        status, text = self.run_and_close(typed, wait_for)
        self.assertIn(wait_for.decode(), text)
        self.assertEqual(status, 0, text)
        self.assertNotIn("Caught signal", text)
        return text

    def test_at_the_prompt(self):
        self.assertIn("Shell exited.", self.check(b"RADIX\r", b"Radix: octal"))

    def test_while_a_program_computes(self):
        self.assertIn("Number of instructions run", self.check(b"RUN-PROGRAM LOOP\r", b"handing control"))


if __name__ == "__main__":
    unittest.main()
