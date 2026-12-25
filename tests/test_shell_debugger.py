#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The debugger works while the shell waits at its prompt.

RUN-PROGRAM of a :BPUN that does not start by itself (a non-zero action word) loads it, sets P to
its start and holds the CPU; the shell goes back to its prompt and says "Use the debugger to run
it". While the shell waits there for a line, no thread runs the CPU loop (machine_run), and that
loop was the only place that gave the CPU to a debugger request. So attach, configurationDone and
readMemory each waited the full 10 s of cmd_wait_for_debugger and failed ("Attach failed").

The shell's wait for a line is now marked as a wait in which the debugger may have the CPU
(cpu_debugger_wait_begin / cpu_debugger_wait_end, the mark the monitor-call input wait already
uses), so each request is answered at once, and the next command line waits until the debugger
has let go of the CPU.

Standard input is a pseudo-terminal, as a person at the shell has. The emulator is ND100X_EXE (set
by CTest) or the build/bin/nd100x next to this repository."""

import json
import os
import pty
import socket
import struct
import subprocess
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x")

# Far below the 10 s a request waited before it failed; far above what an answer takes.
ANSWER_SECONDS = 3.0


def held_bpun(word):
    """A tape with one word at 0400 and the action word 1: loaded, P = 0400, not started."""
    w = struct.pack(">H", word)
    return b"400/!" + b"\x01\x00" + b"\x00\x01" + w + w + b"\x00\x01"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Client:
    def __init__(self, port, p):
        end = time.time() + 30
        while True:
            try:
                self.s = socket.create_connection(("127.0.0.1", port), 1)
                break
            except OSError:
                if time.time() > end or p.poll() is not None:
                    raise
                time.sleep(0.05)
        self.s.settimeout(20)
        self.buf = b""
        self.seq = 0

    def ask(self, command, **arguments):
        """(seconds, response), or (seconds, None) when no response came in 20 s."""
        self.seq += 1
        body = json.dumps({"seq": self.seq, "type": "request", "command": command,
                           "arguments": arguments}).encode()
        start = time.time()
        self.s.sendall(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        try:
            while True:
                head = self.buf.find(b"\r\n\r\n")
                if head >= 0:
                    n = int(self.buf[:head].split(b"Content-Length:")[1].split(b"\r\n")[0])
                    if len(self.buf) >= head + 4 + n:
                        m = json.loads(self.buf[head + 4:head + 4 + n])
                        self.buf = self.buf[head + 4 + n:]
                        if m["type"] == "response" and m["request_seq"] == self.seq:
                            return time.time() - start, m
                        continue
                b = self.s.recv(65536)
                if not b:
                    return time.time() - start, None
                self.buf += b
        except (socket.timeout, OSError):
            return time.time() - start, None

    def close(self):
        self.s.close()


class ShellDebugger(unittest.TestCase):
    def test_requests_at_the_prompt_after_a_held_program(self):
        with tempfile.TemporaryDirectory() as root:
            os.mkdir(os.path.join(root, "SYSTEM"))
            with open(os.path.join(root, "HELD.BPUN"), "wb") as f:
                f.write(held_bpun(0o124000))  # JMP *
            out_path = os.path.join(root, "out.txt")
            port = free_port()
            master, slave = pty.openpty()
            with open(out_path, "wb") as out:
                p = subprocess.Popen([os.path.abspath(EXE), "--shell", "--nd100-root=.", "--debugger",
                                      "--debugger-no-pause", "--port=%d" % port],
                                     stdin=slave, stdout=out, stderr=out, cwd=root, start_new_session=True)

            def text():
                with open(out_path, "rb") as f:
                    return f.read().decode("latin-1")

            def wait_for(what):
                limit = time.time() + 30
                while what not in text() and time.time() < limit and p.poll() is None:
                    time.sleep(0.05)
                self.assertIn(what, text())

            c = None
            try:
                wait_for("Type 'HELP'")
                os.write(master, b"RUN-PROGRAM HELD\r")
                wait_for("CPU held")
                c = Client(port, p)
                for command, arguments in (("initialize", {"adapterID": "nd100"}), ("attach", {}),
                                           ("configurationDone", {}),
                                           ("readMemory", {"memoryReference": "0400", "count": 2})):
                    seconds, m = c.ask(command, **arguments)
                    self.assertIsNotNone(m, "%s: no answer\n%s" % (command, text()))
                    self.assertTrue(m["success"], "%s: %r\n%s" % (command, m, text()))
                    self.assertLess(seconds, ANSWER_SECONDS, "%s took %.1f s" % (command, seconds))
                # the word RUN-PROGRAM put at 0400 (JMP * = 124000B), as bytes high first
                self.assertEqual(m["body"]["data"], "qAA=", m)
                # the shell still takes a line once the debugger has let go
                c.ask("disconnect", terminateDebuggee=False)
                c.close()
                c = None
                os.write(master, b"EXIT\r")
                p.wait(30)
            finally:
                if c is not None:
                    c.close()
                if p.poll() is None:
                    p.kill()
                    p.wait()
                os.close(master)
                os.close(slave)
            self.assertEqual(p.returncode, 0, text())


if __name__ == "__main__":
    unittest.main()
