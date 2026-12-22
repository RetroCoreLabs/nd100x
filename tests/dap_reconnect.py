#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# nd100x --debugger-no-pause -p PORT: a client that leaves (with a disconnect request, or by just
# closing its socket) leaves the machine running, and the next client is answered.
# Before: the debugger thread of the booted machine ended with the first client and asked the CPU
# to shut down, and a client that closed its socket in an orderly way was never seen as gone
# (libdap took recv() 0 with an old EAGAIN as "no data yet"), so the next client's initialize was
# never answered (BUGS D1).
#   dap_reconnect.py <nd100x>
import json, os, shutil, socket, subprocess, sys, tempfile, time

failed = 0

def check(ok, what, got=""):
    global failed
    print("%s: %s%s" % ("PASS" if ok else "FAIL", what, "" if ok else "\n    got %r" % (got,)))
    failed += not ok

class Client:
    def __init__(self, port, p):
        end = time.time() + 30
        while True:
            try:
                self.s = socket.create_connection(("localhost", port), 1)
                break
            except OSError:
                if time.time() > end or p.poll() is not None:
                    raise
                time.sleep(0.05)
        self.s.settimeout(10)
        self.buf = b""
        self.seq = 0

    def message(self):
        while True:
            head = self.buf.find(b"\r\n\r\n")
            if head >= 0:
                n = int(self.buf[:head].split(b"Content-Length:")[1].split(b"\r\n")[0])
                if len(self.buf) >= head + 4 + n:
                    m = json.loads(self.buf[head + 4:head + 4 + n])
                    self.buf = self.buf[head + 4 + n:]
                    return m
            b = self.s.recv(65536)
            if not b:
                raise EOFError
            self.buf += b

    def ask(self, command, **arguments):
        """The response to the request, or None when none came in 10 s."""
        self.seq += 1
        body = json.dumps({"seq": self.seq, "type": "request", "command": command, "arguments": arguments}).encode()
        self.s.sendall(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        try:
            while True:
                m = self.message()
                if m["type"] == "response" and m["request_seq"] == self.seq:
                    return m
        except (socket.timeout, EOFError, OSError):
            return None

    def close(self):
        self.s.close()

def main():
    nd100x = os.path.abspath(sys.argv[1])
    tmp = tempfile.mkdtemp(prefix="nd100x_dap_reconnect_")
    p = None
    try:
        with socket.socket() as s:
            s.bind(("localhost", 0))
            port = s.getsockname()[1]
        # no disc image: the machine runs whatever is in memory, which is enough for the debugger
        log = open(os.path.join(tmp, "nd100x.txt"), "w")
        p = subprocess.Popen([nd100x, "--debugger-no-pause", "-p", str(port), "--log=dap:debug"], cwd=tmp,
                             stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)

        c = Client(port, p)
        m = c.ask("initialize", adapterID="nd100")
        check(m is not None and m["success"], "first client: initialize", m)
        m = c.ask("attach")
        check(m is not None and m["success"], "first client: attach", m)
        m = c.ask("disconnect", terminateDebuggee=False)
        check(m is not None and m["success"], "first client: disconnect without ending the machine", m)
        c.close()
        time.sleep(0.5)
        check(p.poll() is None, "the machine still runs after the first client left", p.poll())

        c = Client(port, p)
        m = c.ask("initialize", adapterID="nd100")
        check(m is not None and m["success"], "second client: initialize is answered", m)
        m = c.ask("attach")
        check(m is not None and m["success"], "second client: attach", m)
        # this client just goes: no disconnect request
        c.close()
        time.sleep(0.5)
        check(p.poll() is None, "the machine still runs after a client closed its socket", p.poll())

        c = Client(port, p)
        m = c.ask("initialize", adapterID="nd100")
        check(m is not None and m["success"], "third client: initialize is answered", m)
        m = c.ask("disconnect", terminateDebuggee=True)
        check(m is not None and m["success"], "third client: disconnect that ends the machine", m)
        c.close()
        try:
            p.wait(timeout=20)
        except subprocess.TimeoutExpired:
            pass
        check(p.poll() is not None, "terminateDebuggee ends the machine", p.poll())
    finally:
        if p is not None and p.poll() is None:
            p.terminate()
            p.wait()
        if failed:
            # what nd100x said, so that a failure can be read rather than guessed at
            try:
                with open(os.path.join(tmp, "nd100x.txt"), errors="replace") as f:
                    print("---- nd100x output (last 60 lines) ----")
                    print("".join(f.readlines()[-60:]))
            except OSError:
                pass
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if failed else 0

sys.exit(main())
