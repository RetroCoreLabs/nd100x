#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# nd100x --dump FILE --dap PORT over TCP: the stop, what can be looked at, and an answer for every
# request that is refused.
#   dump_dap.py <nd100x> <test_dap_dump>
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
        self.s.settimeout(30)
        self.buf = b""
        self.seq = 0
        self.events = []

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
        self.seq += 1
        body = json.dumps({"seq": self.seq, "type": "request", "command": command, "arguments": arguments}).encode()
        self.s.sendall(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        while True:
            m = self.message()
            if m["type"] == "response" and m["request_seq"] == self.seq:
                return m
            if m["type"] == "event":
                self.events.append(m)

    def event(self, name):
        while True:
            for i, e in enumerate(self.events):
                if e["event"] == name:
                    return self.events.pop(i)
            m = self.message()
            if m["type"] == "event":
                self.events.append(m)

def main():
    nd100x, maker = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    tmp = tempfile.mkdtemp(prefix="nd100x_dump_")
    dump = os.path.join(tmp, "MEMFLT-001.DUMP")
    p = None
    try:
        made = subprocess.run([maker, "make", dump], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        check(made.returncode == 0, "the dump is made", made.stdout)
        r = subprocess.run([nd100x, "--dump", os.path.join(tmp, "NONE")], stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        check(r.returncode == 1 and b"cannot be opened" in r.stdout, "a file that is not there is refused", r.stdout)
        with socket.socket() as s:
            s.bind(("localhost", 0))
            port = s.getsockname()[1]
        p = subprocess.Popen([nd100x, "--dump", dump, "--dap", str(port)], cwd=tmp, stdin=subprocess.DEVNULL,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        c = Client(port, p)
        caps = c.ask("initialize", adapterID="nd100")["body"]
        for cap in ("supportsRestartRequest", "supportsSetVariable", "supportsWriteMemoryRequest",
                    "supportsInstructionBreakpoints", "supportsConditionalBreakpoints", "supportsDataBreakpoints"):
            check(not caps.get(cap), "not offered: " + cap, caps.get(cap))
        check(caps.get("supportsReadMemoryRequest") and caps.get("supportsDisassembleRequest"),
              "reading and disassembly are offered", caps)
        m = c.ask("attach")
        check(m["success"], "attach", m)
        stop = c.event("stopped")["body"]
        check(stop["reason"] == "exception" and "page fault at P=001001B" in stop.get("description", ""),
              "the stop is told with its text", stop)
        m = c.ask("stackTrace", threadId=1)
        check(m["success"] and len(m["body"]["stackFrames"]) == 1, "the stack", m)
        m = c.ask("scopes", frameId=0)
        check(m["success"] and len(m["body"]["scopes"]) >= 4, "the scopes", m)
        m = c.ask("evaluate", expression="X", context="watch")
        check(m["success"] and m["body"]["result"] == "150000B", "a register", m)
        m = c.ask("readMemory", memoryReference="0x200", count=8)
        check(m["success"] and m["body"]["data"] == "WANMANYA0AA=", "memory", m)
        m = c.ask("disassemble", memoryReference="0x201", instructionCount=1)
        check(m["success"] and "lda" in m["body"]["instructions"][0]["instruction"].lower(), "the instruction", m)

        refused = [("continue", {"threadId": 1}), ("next", {"threadId": 1}), ("stepIn", {"threadId": 1}),
                   ("stepOut", {"threadId": 1}), ("pause", {"threadId": 1}), ("restart", {}),
                   ("launch", {"program": "X"}),
                   ("setVariable", {"variablesReference": 1001, "name": "A", "value": "1"}),
                   ("writeMemory", {"memoryReference": "0x200", "data": "AAAA"})]
        for command, arguments in refused:
            c.events = []
            m = c.ask(command, **arguments)
            check(m["success"] is False, command + " is refused", m)
            if command != "pause":    # libdap: "already paused"
                said = "".join(e["body"]["output"] for e in c.events if e["event"] == "output")
                check("dump of a program that has ended" in said, command + ": the sentence", said)
        for command, arguments in (
                ("setBreakpoints", {"source": {"path": "X.NPL"}, "breakpoints": [{"line": 1}]}),
                ("setInstructionBreakpoints", {"breakpoints": [{"instructionReference": "0x200"}]}),
                ("setDataBreakpoints", {"breakpoints": [{"dataId": "V:0x200:1", "accessType": "write"}]})):
            m = c.ask(command, **arguments)
            bps = m.get("body", {}).get("breakpoints", [])
            check(len(bps) == 1 and not bps[0]["verified"] and "dump of a program" in bps[0].get("message", ""),
                  command + ": not verified, with the sentence", m)
        m = c.ask("evaluate", expression="X", context="watch")
        check(m["success"] and m["body"]["result"] == "150000B", "nothing has changed", m)
        check(p.poll() is None, "nd100x goes on")
        check(c.ask("disconnect")["success"], "disconnect")
        try:    # the server closes this line before it takes the next client
            while c.s.recv(4096):
                pass
        except ConnectionResetError:
            pass
        c.s.close()
        c = Client(port, p)
        c.ask("initialize", adapterID="nd100")
        check(c.ask("attach")["success"] and c.event("stopped")["body"]["reason"] == "exception",
              "a second client is told the stop too")
        c.s.close()
    finally:
        if p is not None and p.poll() is None:
            p.terminate()
            p.wait()
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if failed else 0

sys.exit(main())
