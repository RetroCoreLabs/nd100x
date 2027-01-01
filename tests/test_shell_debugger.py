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

"continue" from the debugger starts the held program, and a step runs one instruction of it. The
shell's prompt gives way, as after RUN-PROGRAM of a program that starts by itself, and comes back
when the program has ended.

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


def held_bpun(*words):
    """A tape with the words from 0400 on and the action word 1: loaded, P = 0400, not started."""
    return (b"400/!" + struct.pack(">HH", 0o400, len(words)) + struct.pack(">%dH" % len(words), *words)
            + struct.pack(">HH", sum(words) & 0xFFFF, 1))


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
    def held(self, *words):
        """Start the shell, hold the program at its start and attach a client."""
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        os.mkdir(os.path.join(root.name, "SYSTEM"))
        with open(os.path.join(root.name, "HELD.BPUN"), "wb") as f:
            f.write(held_bpun(*words))
        self.out_path = os.path.join(root.name, "out.txt")
        port = free_port()
        self.master, slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        with open(self.out_path, "wb") as out:
            self.p = subprocess.Popen([os.path.abspath(EXE), "--shell", "--nd100-root=.", "--debugger",
                                       "--debugger-no-pause", "--port=%d" % port],
                                      stdin=slave, stdout=out, stderr=out, cwd=root.name,
                                      start_new_session=True)
        os.close(slave)
        self.addCleanup(self.end)
        self.wait_for("Type 'HELP'")
        os.write(self.master, b"RUN-PROGRAM HELD\r")
        self.wait_for("CPU held")
        self.c = Client(port, self.p)
        self.addCleanup(self.c.close)
        for command, arguments in (("initialize", {"adapterID": "nd100"}), ("attach", {}),
                                   ("configurationDone", {})):
            self.ask(command, **arguments)

    def end(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()

    def text(self):
        with open(self.out_path, "rb") as f:
            return f.read().decode("latin-1")

    def wait_for(self, what, times=1):
        limit = time.time() + 30
        while self.text().count(what) < times and time.time() < limit and self.p.poll() is None:
            time.sleep(0.05)
        self.assertGreaterEqual(self.text().count(what), times, self.text())

    def ask(self, command, **arguments):
        seconds, m = self.c.ask(command, **arguments)
        self.assertIsNotNone(m, "%s: no answer\n%s" % (command, self.text()))
        self.assertTrue(m["success"], "%s: %r\n%s" % (command, m, self.text()))
        self.assertLess(seconds, ANSWER_SECONDS, "%s took %.1f s" % (command, seconds))
        return m

    def register(self, name):
        return self.ask("evaluate", expression=name, context="watch")["body"]["result"]

    def leave(self):
        """The shell takes a line once the debugger has let go, and ends."""
        self.c.ask("disconnect", terminateDebuggee=False)
        os.write(self.master, b"EXIT\r")
        self.p.wait(30)
        self.assertEqual(self.p.returncode, 0, self.text())

    def test_requests_at_the_prompt_after_a_held_program(self):
        self.held(0o124000)  # JMP *
        m = self.ask("readMemory", memoryReference="0400", count=2)
        # the word RUN-PROGRAM put at 0400 (JMP * = 124000B), as bytes high first
        self.assertEqual(m["body"]["data"], "qAA=", m)
        self.leave()

    def test_continue_starts_the_held_program(self):
        self.held(0o170407, 0o153000)  # SAA 7; MON 0, the program's end
        prompts = self.text().count("@")
        self.ask("continue", threadId=1)
        self.wait_for("@", prompts + 1)  # the program has ended: the prompt is back
        self.leave()

    def test_step_in_the_held_program(self):
        self.held(0o170407, 0o170410, 0o124000)  # SAA 7; SAA 10; JMP *
        self.ask("stepIn", threadId=1)
        limit = time.time() + 5
        while "000401" not in self.register("PC") and time.time() < limit:
            time.sleep(0.05)
        self.assertIn("000401", self.register("PC"))
        self.assertIn("000007", self.register("A"))

    def test_continue_with_no_program_is_refused(self):
        self.held(0o153000)  # MON 0
        prompts = self.text().count("@")
        self.ask("continue", threadId=1)
        self.wait_for("@", prompts + 1)
        _, m = self.c.ask("continue", threadId=1)
        self.assertFalse(m["success"], m)
        self.leave()


if __name__ == "__main__":
    unittest.main()
