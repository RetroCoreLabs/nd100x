#!/usr/bin/env python3
"""SIGINT and SIGTERM end nd100x in order: at the shell's prompt (also with a line half typed, which
must not be carried out), while a program computes, in a machine without the shell, with the telnet
server, with the debugger. Nothing but a flag is set inside the signal handler: built with
ThreadSanitizer no "signal-unsafe call" may be reported (no report in any build). The terminal is as
it was before, the exit code is 0, the message names the signal. SIGABRT still ends as an abort,
with the terminal put back.

Standard input is a pseudo-terminal, the controlling one, so a typed Ctrl-C is the signal; standard
output is a file. The emulator is ND100X_EXE (set by CTest) or the build/bin/nd100x next to this
repository."""

import fcntl
import os
import pty
import signal
import socket
import struct
import subprocess
import tempfile
import termios
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x")


def prog(words):
    head = struct.pack(">6H", 0, 0, 0, len(words) - 1, 0o177777, 0)
    body = head.ljust(512, b"\0") + struct.pack(">%dH" % len(words), *words)
    return body.ljust(2048, b"\0")


def bpun(word):
    """A tape with one word at 0400, started there."""
    w = struct.pack(">H", word)
    return b"400/!" + b"\x01\x00" + b"\x00\x01" + w + w + b"\x00\x00"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class ShellSignal(unittest.TestCase):
    def run_one(self, args, typed, wait_for, end):
        """Starts nd100x, types, waits for wait_for in the output, calls end(pid, master)."""
        with tempfile.TemporaryDirectory() as root:
            os.mkdir(os.path.join(root, "SYSTEM"))
            with open(os.path.join(root, "LOOP.PROG"), "wb") as f:
                f.write(prog([0o124000]))  # JMP *
            with open(os.path.join(root, "TAPE.BPUN"), "wb") as f:
                f.write(bpun(0o124000))
            out_path = os.path.join(root, "out.txt")
            master, slave = pty.openpty()
            before = termios.tcgetattr(slave)

            def child():
                os.setsid()
                fcntl.ioctl(0, termios.TIOCSCTTY, 0)

            with open(out_path, "wb") as out:
                p = subprocess.Popen([os.path.abspath(EXE)] + args, stdin=slave, stdout=out,
                                     stderr=out, cwd=root, preexec_fn=child)
            text = b""
            limit = time.time() + 60
            sent = not typed
            while time.time() < limit and p.poll() is None:
                with open(out_path, "rb") as f:
                    text = f.read()
                if not sent and b"Type 'HELP'" in text:
                    time.sleep(0.5)
                    os.write(master, typed)
                    sent = True
                if sent and (wait_for in text):
                    break
                time.sleep(0.05)
            time.sleep(1.0)
            end(p.pid, master)
            try:
                status = p.wait(30)
            except subprocess.TimeoutExpired:
                os.kill(p.pid, signal.SIGKILL)
                p.wait()
                status = "still running"
            after = termios.tcgetattr(slave)
            os.close(master)
            os.close(slave)
            with open(out_path, "rb") as f:
                text = f.read().decode("latin-1")
            self.assertNotIn("ThreadSanitizer", text)
            self.assertNotIn("AddressSanitizer", text)
            self.assertEqual(before[:4], after[:4], "the terminal is not as it was\n" + text)
            return status, text

    def check(self, args, typed, wait_for, end, sig):
        status, text = self.run_one(args, typed, wait_for, end)
        self.assertIn(wait_for.decode(), text)
        self.assertEqual(status, 0, text)
        self.assertIn("Caught signal %d" % sig, text)
        return text

    SHELL = ["--shell", "--nd100-root=."]
    LOOP = ["--boot=bpun", "--image=TAPE.BPUN"]

    @staticmethod
    def ctrl_c(pid, master):
        os.write(master, b"\x03")

    @staticmethod
    def send(sig):
        return lambda pid, master: os.kill(pid, sig)

    def test_prompt_ctrl_c(self):
        text = self.check(self.SHELL, b"RADIX\r", b"Radix: octal", self.ctrl_c, 2)
        self.assertIn("Shell exited.", text)

    def test_prompt_sigterm(self):
        text = self.check(self.SHELL, b"RADIX\r", b"Radix: octal", self.send(signal.SIGTERM), 15)
        self.assertIn("Shell exited.", text)

    def test_prompt_half_typed_line(self):
        text = self.check(self.SHELL, b"RADIX\rRUN-PROGRAM LOOP", b"Radix: octal", self.ctrl_c, 2)
        self.assertNotIn("handing control", text)

    def test_hangup_half_typed_line(self):
        """The same for the hangup signal, which prints no message."""
        status, text = self.run_one(self.SHELL, b"RADIX\rRUN-PROGRAM LOOP", b"Radix: octal",
                                    self.send(signal.SIGHUP))
        self.assertEqual(status, 0, text)
        self.assertNotIn("handing control", text)

    def test_program_ctrl_c(self):
        text = self.check(self.SHELL, b"RUN-PROGRAM LOOP\r", b"handing control", self.ctrl_c, 2)
        self.assertIn("Number of instructions run", text)

    def test_machine_ctrl_c(self):
        text = self.check(self.LOOP, b"", b"", self.ctrl_c, 2)
        self.assertIn("Number of instructions run", text)

    def test_machine_sigterm_telnet(self):
        self.check(self.LOOP + ["--telnet=%d" % free_port()], b"", b"",
                   self.send(signal.SIGTERM), 15)

    def test_prompt_telnet(self):
        self.check(self.SHELL + ["--telnet=%d" % free_port()], b"RADIX\r", b"Radix: octal",
                   self.ctrl_c, 2)

    def test_prompt_debugger(self):
        self.check(self.SHELL + ["--debugger", "--debugger-no-pause", "--port=%d" % free_port()],
                   b"RADIX\r", b"Radix: octal", self.ctrl_c, 2)

    def test_machine_debugger_paused(self):
        self.check(self.LOOP + ["--debugger", "--port=%d" % free_port()], b"", b"",
                   self.ctrl_c, 2)

    def test_abort(self):
        status, text = self.run_one(self.LOOP, b"", b"", self.send(signal.SIGABRT))
        self.assertEqual(status, -signal.SIGABRT, text)


if __name__ == "__main__":
    unittest.main()