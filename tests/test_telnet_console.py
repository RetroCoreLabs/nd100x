#!/usr/bin/env python3
"""The console over telnet (--telnet-console, [runtime] telnet_console), for a machine with no screen.

nd100x runs the instruction test program (images/INSTRUCTION-B.BPUN) with stdin at /dev/null. The
program prints its heading on the console and waits for a command. The test connects as a telnet
client and checks: the menu, that Enter never picks the console, that text printed before anybody
connected is delivered, that typing reaches the program, and that the console can be taken again
after a dropped connection. The emulator is ND100X_EXE (set by CTest) or the build/bin/nd100x next to
this repository."""

import os
import socket
import subprocess
import tempfile
import time
import unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
EXE = os.environ.get("ND100X_EXE") or os.path.join(ROOT, "build", "bin", "nd100x")
IMAGE = os.path.abspath(os.path.join(ROOT, "images", "INSTRUCTION-B.BPUN"))
HEADING = b"gives you a list of the commands."  # the last line before the program's > prompt
ALL = [b"Console", b"Terminal 36", b"Terminal 37", b"Terminal 38", b"Terminal 39",
       b"Terminal 48", b"Terminal 49", b"Terminal 50"]


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Client:
    """One telnet client; read_until() collects text up to a wanted piece."""

    def __init__(self, port, timeout=30):
        end = time.time() + timeout
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
                return
            except OSError:
                if time.time() > end:
                    raise
                time.sleep(0.1)

    def read_until(self, wanted, timeout=30):
        data = b""
        end = time.time() + timeout
        self.sock.settimeout(0.5)
        while wanted not in data:
            if time.time() > end:
                raise AssertionError("no %r in %r" % (wanted, data))
            try:
                part = self.sock.recv(4096)
            except socket.timeout:
                continue
            if not part:
                raise AssertionError("closed before %r: %r" % (wanted, data))
            data += part
        return data

    def send(self, data):
        self.sock.sendall(data)

    def close(self):
        self.sock.close()


class TelnetConsole(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.port = free_port()
        self.proc = None
        self.clients = []

    def tearDown(self):
        for c in self.clients:
            c.close()
        if self.proc:
            self.proc.terminate()
            self.proc.wait(timeout=30)
        self.dir.cleanup()

    def start(self, *args):
        self.screen = os.path.join(self.dir.name, "screen.txt")
        with open(self.screen, "wb") as out:
            self.proc = subprocess.Popen([EXE, "--boot=bpun", "--image=" + IMAGE] + list(args),
                                         stdin=subprocess.DEVNULL, stdout=out,
                                         stderr=subprocess.DEVNULL, cwd=self.dir.name)

    def connect(self):
        c = Client(self.port)
        self.clients.append(c)
        return c, c.read_until(b"to quit: ")

    def test_menu_offers_every_terminal(self):
        self.start("--telnet=%d" % self.port, "--telnet-console")
        _, menu = self.connect()
        for i, name in enumerate(ALL):
            self.assertIn(b"  %d) %s\r\n" % (i + 1, name), menu)

    def test_without_the_option_no_console(self):
        self.start("--telnet=%d" % self.port)
        _, menu = self.connect()
        self.assertNotIn(b"Console", menu)
        self.assertIn(b"  1) Terminal 39\r\n", menu)

    def test_ini_setting(self):
        ini = os.path.join(self.dir.name, "machine.ini")
        with open(ini, "w") as f:
            f.write("[terminals]\nenabled = 5,6\n[boot]\ndevice = none\n"
                    "[runtime]\ntelnet = %d\ntelnet_console = on\n" % self.port)
        self.proc = subprocess.Popen([EXE, "--config=" + ini], stdin=subprocess.DEVNULL,
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                     cwd=self.dir.name)
        _, menu = self.connect()
        self.assertIn(b"  1) Console\r\n", menu)

    def test_enter_never_picks_the_console(self):
        self.start("--telnet=%d" % self.port, "--telnet-console")
        for name in ALL[1:]:
            c, menu = self.connect()
            self.assertIn(b"ENTER for next available", menu)
            c.send(b"\r\n")
            c.read_until(b"Connected to " + name)
        # Only the console is left: Enter is not offered and does nothing, 1 still works.
        c, menu = self.connect()
        self.assertNotIn(b"ENTER", menu)
        c.send(b"\r\n")
        time.sleep(0.5)
        c.send(b"1")
        c.read_until(b"Connected to Console")

    def test_console_text_typing_and_reconnect(self):
        self.start("--telnet=%d" % self.port, "--telnet-console")
        end = time.time() + 60  # the program prints its heading with nobody connected
        text = b""
        while HEADING not in text:
            self.assertLess(time.time(), end, "no heading on the console: %r" % text)
            time.sleep(0.2)
            with open(self.screen, "rb") as f:
                text = f.read()
        c, _ = self.connect()
        c.send(b"1\r\n")  # a client that sends whole lines: the 1 counts, not the Enter after it
        c.read_until(b"Connected to Console")
        c.read_until(HEADING)
        c.send(b"HELP\r")
        c.read_until(b"Command: ")
        c.close()
        time.sleep(1)  # the server looks at each line every 50 ms
        c, menu = self.connect()
        self.assertIn(b"  1) Console\r\n", menu)
        c.send(b"1")
        c.read_until(b"Connected to Console")
        c.send(b"X\r")  # the program is still in the same HELP question
        c.read_until(b"X")

    def test_port_in_use_stops_with_an_error(self):
        with socket.socket() as s:
            s.bind(("0.0.0.0", 0))
            s.listen(1)
            r = subprocess.run([EXE, "--boot=bpun", "--image=" + IMAGE, "--telnet-console",
                                "--telnet=%d" % s.getsockname()[1]], stdin=subprocess.DEVNULL,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=60,
                               cwd=self.dir.name)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn(b"telnet server cannot start", r.stderr)


if __name__ == "__main__":
    unittest.main()
