#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# The debugger of nd100x over a real connection: a small ND-100 program with calls, a routine that
# calls itself and a skip return, driven by a plain DAP client over TCP.
#   dap_debugger.py <nd100x> [name of a test ... | --part 2/3]
import base64, json, os, shutil, socket, struct, subprocess, sys, tempfile, time

failed = 0

def check(ok, what, got=""):
    global failed
    print("%s: %s%s" % ("PASS" if ok else "FAIL", what, "" if ok else "\n    got %s" % (repr(got)[:600],)), flush=True)
    failed += not ok
    return ok

# ---- the program: address, instruction word, source line ----
# rec keeps its links on a stack of its own that X points into: the ND-100 has no stack.
MAIN, CALL_REC, CALL_LEAF, COUNT, CALL_SKIP, LOOP = 0, 2, 3, 4, 6, 8
LEAF, REC, REC_CALL, REC_BACK, SKIPS = 0o20, 0o30, 0o36, 0o37, 0o50
CNT, STACK = 0o60, 0o100
CALL_FIXED, FIXED = 0o11, 0o13
PROGRAM = [
    (0o00, 0o170400 + 0, 1),            # SAA 0
    (0o01, 0o171400 + STACK, 1),        # SAX STACK
    (0o02, 0o134000 + REC - 2, 2),      # JPL REC      (T holds the depth: set below at 11)
    (0o03, 0o134000 + LEAF - 3, 3),     # JPL LEAF
    (0o04, 0o040000 + CNT - 4, 4),      # MIN CNT      one round more
    (0o05, 0o170401, 4),                # SAA 1        (also what MIN skips at the wrap)
    (0o06, 0o134000 + SKIPS - 6, 5),    # JPL SKIPS
    (0o07, 0o124000, 5),                # JMP *        the word an error return would run
    (0o10, 0o171003, 6),                # SAT 3
    (0o11, 0o134000 + FIXED - 0o11, 6), # JPL FIXED
    (0o12, 0o124366, 6),                # JMP MAIN
    (0o13, 0o170407, 8),                # FIXED, SAA 7
    (0o14, 0o124376, 8),                # JMP 12       goes back with a jump to a fixed address
    (0o20, 0o170402, 10),               # LEAF, SAA 2
    (0o21, 0o170403, 11),               # SAA 3
    (0o22, 0o146142, 12),               # EXIT
    (0o30, 0o146145, 20),               # REC, COPY SL DA
    (0o31, 0o006000, 20),               # STA 0,X
    (0o32, 0o173401, 21),               # AAX 1
    (0o33, 0o173377, 21),               # AAT -1
    (0o34, 0o146165, 22),               # COPY ST DA
    (0o35, 0o131002, 22),               # JAZ REC_BACK
    (0o36, 0o134372, 23),               # JPL REC
    (0o37, 0o173777, 24),               # REC_BACK, AAX -1
    (0o40, 0o046000, 24),               # LDA 0,X
    (0o41, 0o146154, 25),               # COPY SA DL
    (0o42, 0o146142, 25),               # EXIT
    (0o50, 0o146145, 30),               # SKIPS, COPY SL DA
    (0o51, 0o172401, 30),               # AAA 1
    (0o52, 0o146152, 31),               # COPY SA DP   comes back one word after its link
]
DEPTH = 3 # what SAT gives; the first round runs with T = 0, see START

def write_program(tmp):
    words = [0] * 0o200
    for a, w, _ in PROGRAM:
        words[a] = w
    aout = os.path.join(tmp, "prog.out")
    start = 0o10 # SAT 3, JPL FIXED, JMP MAIN: the depth is set before the first round
    with open(aout, "wb") as f:
        f.write(struct.pack("<8H", 0o407, len(words), 0, 0, 0, start, 0, 0))
        f.write(struct.pack("<%dH" % len(words), *words))
    src = os.path.join(tmp, "prog.s")
    with open(src, "w") as f:
        f.write("".join("line %d\n" % n for n in range(1, 40)))
    mapfile = os.path.join(tmp, "prog.map")
    with open(mapfile, "w") as f:
        for a, _, line in PROGRAM:
            f.write("prog.s:%d -> %06o\n" % (line, a))
    return aout, src, mapfile

class Client:
    def __init__(self, port, p, rcvbuf=0):
        end = time.time() + 30
        while True:
            try:
                self.s = socket.socket()
                if rcvbuf:
                    self.s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
                self.s.settimeout(1)
                self.s.connect(("127.0.0.1", port))
                break
            except OSError:
                self.s.close()
                if time.time() > end or p.poll() is not None:
                    raise
                time.sleep(0.05)
        self.buf = b""
        self.seq = 0
        self.log = []      # every message, in the order it came
        self.seen = 0      # the events before this index are taken

    def pump(self, timeout):
        """Read one message into the log; None when none came in time."""
        end = time.time() + timeout
        while True:
            head = self.buf.find(b"\r\n\r\n")
            if head >= 0:
                n = int(self.buf[:head].split(b"Content-Length:")[1].split(b"\r\n")[0])
                if len(self.buf) >= head + 4 + n:
                    m = json.loads(self.buf[head + 4:head + 4 + n])
                    self.buf = self.buf[head + 4 + n:]
                    m["at"] = time.time()
                    self.log.append(m)
                    return m
            left = end - time.time()
            if left <= 0:
                return None
            self.s.settimeout(left)
            try:
                b = self.s.recv(65536)
            except socket.timeout:
                return None
            except OSError:
                b = b""
            if not b:
                return None
            self.buf += b

    def send(self, command, **arguments):
        self.seq += 1
        body = json.dumps({"seq": self.seq, "type": "request", "command": command, "arguments": arguments}).encode()
        self.s.sendall(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        return self.seq

    def answer(self, seq, timeout=8):
        end = time.time() + timeout
        for m in self.log:
            if m["type"] == "response" and m["request_seq"] == seq:
                return m
        while time.time() < end:
            m = self.pump(end - time.time())
            if m is None:
                break
            if m["type"] == "response" and m["request_seq"] == seq:
                return m
        return {"success": None, "message": "no answer", "body": {}}

    def ask(self, command, **arguments):
        return self.answer(self.send(command, **arguments))

    def event(self, name, timeout=5):
        """The next event of that name that has not been taken yet, or None."""
        end = time.time() + timeout
        while True:
            while self.seen < len(self.log):
                m = self.log[self.seen]
                self.seen += 1
                if m["type"] == "event" and m["event"] == name:
                    return m
            left = end - time.time()
            if left <= 0:
                return None
            self.pump(left)

    def stopped(self, timeout=5):
        m = self.event("stopped", timeout)
        return m["body"] if m else None

    def drain(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            self.pump(end - time.time())

    # -- the machine --
    def word(self, address):
        m = self.ask("readMemory", memoryReference="0x%x" % address, count=2)
        d = base64.b64decode(m.get("body", {}).get("data", "") or "")
        return struct.unpack(">H", d)[0] if len(d) == 2 else None

    def reg(self, name):
        m = self.ask("evaluate", expression=name, context="watch")
        text = str(m.get("body", {}).get("result", ""))
        for t in text.replace("(", " ").replace(")", " ").split():
            try:
                return int(t, 16) if t.lower().startswith("0x") else int(t, 8) if t.startswith("0") else int(t)
            except ValueError:
                pass
        return text

    def pc(self):
        m = self.ask("stackTrace", threadId=1, startFrame=0, levels=20)
        f = m.get("body", {}).get("stackFrames") or [{}]
        return int(str(f[0].get("instructionPointerReference", "-1")), 0)

    def breakpoints(self, *addresses, **more):
        return self.ask("setInstructionBreakpoints", breakpoints=[
            dict(instructionReference="0x%x" % a, **more) for a in addresses])

    def runs(self, seconds=0.3):
        """How far the program's round counter moved meanwhile."""
        a = self.word(CNT)
        self.drain(seconds)
        b = self.word(CNT)
        return None if a is None or b is None else (b - a) & 0xFFFF

class Machine:
    def __init__(self, nd100x, *options):
        self.tmp = tempfile.mkdtemp(prefix="nd100x_dap_debugger_")
        self.aout, self.src, self.map = write_program(self.tmp)
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        self.log = open(os.path.join(self.tmp, "nd100x.txt"), "w")
        options = [o.replace("PROGRAM", self.aout) for o in (options or ["--debugger"])]
        self.p = subprocess.Popen([nd100x, "-p", str(self.port)] + options, cwd=self.tmp,
                                  stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT)

    def client(self, **k):
        return Client(self.port, self.p, **k)

    def launched(self, stop=True, configured=True, lines=True):
        """A client that has launched the program."""
        c = self.client()
        c.init = c.ask("initialize", adapterID="nd100")
        c.launch = c.ask("launch", program=self.aout, stopOnEntry=stop,
                         **(dict(sourceFile=self.src, mapFile=self.map) if lines else {}))
        if configured:
            c.ask("configurationDone")
        if stop:
            c.entry = c.stopped()
            c.drain(0.1) # a second stop for the entry is looked for in one_stop_at_entry only
            c.seen = len(c.log)
        return c

    def close(self):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait()
        self.log.close()
        shutil.rmtree(self.tmp, ignore_errors=True)

def refused(r):
    text = str(r.get("message")).lower()
    return r["success"] is False and ("running" in text or "not stopped" in text)

TESTS = []
def test(*options):
    def add(f):
        TESTS.append((f, options))
        return f
    return add

ATTACH = ("--debugger-no-pause", "--boot=aout", "--image=PROGRAM")

@test()
def order_of_the_first_messages(m):
    c = m.client()
    c.drain(0.5)
    check(c.log == [], "nothing is sent before the client's initialize", c.log)
    r = c.ask("initialize", adapterID="nd100")
    check(r["success"], "initialize is answered", r)
    c.drain(0.5)
    kinds = [x.get("event") or "response" for x in c.log]
    check(kinds[:2] == ["response", "initialized"], "the response comes first, then the initialized event", kinds)

@test()
def launch_waits_for_configuration_done(m):
    c = m.launched(stop=False, configured=False)
    check(c.launch["success"], "launch is answered", c.launch)
    c.drain(0.3)
    check(c.word(CNT) == 0, "launched: nothing runs before configurationDone", c.word(CNT))
    c.breakpoints(LEAF)
    c.ask("configurationDone")
    s = c.stopped()
    check(s is not None and c.word(CNT) == 0, "a breakpoint set in between is hit in the first round", (s, c.word(CNT)))

@test()
def configuration_done_before_launch(m):
    c = m.client()
    c.ask("initialize", adapterID="nd100")
    r = c.ask("configurationDone")
    check(r["success"], "configurationDone before the launch is answered", r)
    r = c.ask("launch", program=m.aout, stopOnEntry=False)
    check(r["success"] and c.runs() > 0, "the launch then starts the program at once", r)

@test()
def one_stop_at_entry(m):
    c = m.launched(stop=True)
    check(c.entry and c.entry["reason"] == "entry", "stopOnEntry gives a stop with reason entry", c.entry)
    c.drain(0.5)
    n = [x["body"]["reason"] for x in c.log if x["type"] == "event" and x["event"] == "stopped"]
    check(n == ["entry"], "there is one stopped event", n)
    check(c.runs() == 0, "the program is held at its entry")

@test()
def step_while_running(m):
    c = m.launched(stop=False)
    for command in ("next", "stepIn", "stepOut"):
        r = c.ask(command, threadId=1)
        check(refused(r),
              "%s while the program runs is refused and says so" % command, r)
    check(c.stopped(0.3) is None and c.runs() > 0, "the program runs on")
    r = c.ask("pause", threadId=1)
    check(r["success"] and (c.stopped() or {}).get("reason") == "pause", "and it can be paused", r)

@test(*ATTACH)
def attach_does_not_pause(m):
    c = m.client()
    c.ask("initialize", adapterID="nd100")
    r = c.ask("attach")
    check(r["success"], "attach to a running machine", r)
    c.ask("configurationDone")
    check(c.stopped(0.3) is None and c.runs() > 0, "the machine runs on")
    r = c.ask("next", threadId=1)
    check(refused(r), "a step is refused", r)
    r = c.ask("pause", threadId=1)
    check(r["success"] and (c.stopped() or {}).get("reason") == "pause", "a pause works", r)
    check(c.runs() == 0, "the machine is held")

@test(*ATTACH)
def attach_then_step_at_once(m):
    # The requests come in one packet: the answer to the step may not depend on what the debugger's
    # own loop has looked at in between.
    c = m.client()
    c.ask("initialize", adapterID="nd100")
    c.send("attach")
    r = c.answer(c.send("next", threadId=1))
    check(refused(r), "attach and next in one go: refused", r)
    r = c.answer(c.send("pause", threadId=1))
    check(r["success"], "attach and pause in one go: paused", r)

@test()
def step_after_a_pause(m):
    c = m.launched(stop=False, lines=False)
    for n in range(5):
        c.drain(0.05)
        r = c.ask("pause", threadId=1)
        s = c.stopped()
        ok = r["success"] and s is not None
        for i in range(12):
            r = c.ask("next", threadId=1, granularity="instruction")
            s = c.stopped()
            ok = ok and r["success"] and s is not None and s["reason"] == "step"
            if not ok:
                break
        check(ok, "pause %d: twelve steps over, each ends with a stop" % (n + 1), (r, s))
        if not ok:
            return
        c.ask("continue", threadId=1)
    c.breakpoints(LEAF + 1)
    c.stopped()
    c.breakpoints()
    c.ask("continue", threadId=1)
    c.drain(0.05)
    # stepped until inside the leaf after a pause, then out of it
    c.ask("pause", threadId=1)
    c.stopped()
    for i in range(100):
        if LEAF <= c.pc() < LEAF + 3:
            break
        c.ask("stepIn", threadId=1, granularity="instruction")
        c.stopped()
    r = c.ask("stepOut", threadId=1)
    s = c.stopped()
    check(r["success"] and s is not None and s["reason"] == "step" and c.pc() == CALL_LEAF + 1,
          "step out after a pause comes back after the call", (r, s, c.pc()))

@test()
def step_out_with_no_call(m):
    c = m.launched(stop=True)
    r = c.ask("stepOut", threadId=1)
    check(r["success"] is False and "call" in str(r.get("message")).lower(), "at the entry: a clear error", r)
    check(c.stopped(0.3) is None and c.runs() == 0, "no stopped event, and nothing has run")
    c.breakpoints(COUNT)
    c.ask("continue", threadId=1)
    c.stopped()
    r = c.ask("stepOut", threadId=1)
    check(r["success"] is False and "call" in str(r.get("message")).lower(),
          "in the main program after two calls have come back: a clear error", r)
    check(c.stopped(0.3) is None and c.runs() == 0, "no stopped event, and nothing has run")
    r = c.ask("next", threadId=1)
    check(r["success"] and (c.stopped() or {}).get("reason") == "step", "a step still works after it", r)

@test()
def a_breakpoint_holds(m):
    c = m.launched(stop=True)
    c.breakpoints(LEAF)
    c.ask("continue", threadId=1)
    s = c.stopped()
    check(s is not None and "breakpoint" in s["reason"], "stopped at the breakpoint", s)
    a = c.word(CNT)
    c.breakpoints()
    c.drain(0.5)
    check(c.pc() == LEAF and c.word(CNT) == a, "held after the breakpoint is removed", (c.pc(), a, c.word(CNT)))
    check(c.stopped(0.2) is None, "no second stopped event")
    c.ask("continue", threadId=1)
    check(c.runs() > 0, "continue starts it again")

@test()
def step_over_a_routine_that_calls_itself(m):
    c = m.launched(stop=True, lines=False)
    c.breakpoints(REC_CALL)
    c.ask("continue", threadId=1)
    c.stopped()
    c.breakpoints()
    x = c.reg("X")
    r = c.ask("next", threadId=1)
    s = c.stopped()
    check(c.pc() == REC_BACK and c.reg("X") == x, "step over ends in the frame it started in",
          ("X before %s after %s" % (x, c.reg("X")), oct(c.pc()), r))
    check(s is not None and s["reason"] == "step", "its reason is step", s)

@test()
def step_out_of_a_routine_that_calls_itself(m):
    c = m.launched(stop=True, lines=False)
    c.breakpoints(REC)
    c.ask("continue", threadId=1)
    c.stopped()
    c.ask("continue", threadId=1)
    c.stopped()
    c.breakpoints()
    # in the second REC, before it calls the third: its caller has X one lower than at its own call
    x = c.reg("X")
    r = c.ask("stepOut", threadId=1)
    s = c.stopped()
    check(c.pc() == REC_BACK and c.reg("X") == x, "step out ends in the caller, not in a deeper call",
          ("X at entry %s after %s" % (x, c.reg("X")), oct(c.pc()), r))
    check(s is not None and s["reason"] == "step", "its reason is step", s)
    r = c.ask("stepOut", threadId=1)
    c.stopped()
    check(c.pc() == CALL_LEAF, "a second step out ends in the main program", (oct(c.pc()), r))

@test()
def step_over_a_skip_return(m):
    c = m.launched(stop=True, lines=False)
    c.breakpoints(CALL_SKIP)
    c.ask("continue", threadId=1)
    c.stopped()
    c.breakpoints()
    c.ask("next", threadId=1)
    s = c.stopped()
    check(s is not None and s["reason"] == "step" and c.pc() == CALL_SKIP + 2,
          "a routine that comes back one word after its link", (s, oct(c.pc())))

@test()
def step_over_a_return_with_a_plain_jump(m):
    c = m.launched(stop=True, lines=False)
    c.breakpoints(CALL_FIXED)
    c.ask("continue", threadId=1)
    c.stopped()
    c.breakpoints()
    c.ask("next", threadId=1)
    s = c.stopped()
    check(s is not None and s["reason"] == "step" and c.pc() == CALL_FIXED + 1,
          "a routine that comes back with a JMP to a fixed address", (s, oct(c.pc())))

@test()
def a_breakpoint_inside_a_step_over(m):
    c = m.launched(stop=True, lines=False)
    c.breakpoints(CALL_REC)
    c.ask("continue", threadId=1)
    c.stopped()
    c.breakpoints(REC_BACK + 1)
    c.ask("next", threadId=1)
    s = c.stopped()
    check(s is not None and "breakpoint" in s["reason"] and c.pc() == REC_BACK + 1,
          "the user's breakpoint in the called routine stops the step", (s, oct(c.pc())))
    c.breakpoints()
    c.ask("continue", threadId=1)
    check(c.stopped(0.4) is None, "nothing of the step is left behind")

@test()
def step_by_line(m):
    c = m.launched(stop=True)
    c.breakpoints(COUNT)
    c.ask("continue", threadId=1)
    c.stopped()
    c.breakpoints()
    r = c.ask("next", threadId=1)
    c.stopped()
    check(c.pc() == CALL_SKIP, "without a granularity: one source line, two instructions", (oct(c.pc()), r))
    c.ask("next", threadId=1, granularity="statement")
    c.stopped()
    check(c.pc() == CALL_SKIP + 2, "statement: the line with the call", oct(c.pc()))
    c.ask("next", threadId=1, granularity="instruction")
    c.stopped()
    check(c.pc() == CALL_SKIP + 3, "instruction: one instruction of the line", oct(c.pc()))
    c.ask("next", threadId=1, granularity="line")
    s = c.stopped()
    check(c.pc() == MAIN and s["reason"] == "step", "line: the rest of the line", (oct(c.pc()), s))
    c.ask("next", threadId=1)
    c.stopped()
    c.ask("stepIn", threadId=1)
    c.stopped()
    check(c.pc() == REC, "step in enters the routine", oct(c.pc()))

@test()
def step_with_no_lines(m):
    c = m.launched(stop=True, lines=False)
    c.ask("next", threadId=1)
    s = c.stopped()
    check(c.pc() == 0o11 and s["reason"] == "step", "no line information: one instruction", (oct(c.pc()), s))

@test()
def hit_conditions(m):
    for text, rounds in (("3", 2), ("== 2", 1), (">= 4", 3), ("> 4", 4), ("% 5", 4)):
        c = m.launched(stop=True)
        r = c.breakpoints(LEAF, hitCondition=text)
        c.ask("continue", threadId=1)
        s = c.stopped(2)
        check(s is not None and c.word(CNT) == rounds, "instruction breakpoint, hit condition %r: stops in round %d" % (text, rounds + 1),
              (s, c.word(CNT), r["body"]))
        c.ask("disconnect", terminateDebuggee=False)
        c.s.close()
    c = m.launched(stop=True)
    c.ask("setBreakpoints", source={"path": m.src}, breakpoints=[{"line": 10, "hitCondition": "3"}])
    c.ask("continue", threadId=1)
    s = c.stopped(2)
    check(s is not None and c.word(CNT) == 2, "source breakpoint, hit condition 3", (s, c.word(CNT)))
    c.breakpoints(LEAF + 1, condition="A == 2", hitCondition="2")
    c.ask("setBreakpoints", source={"path": m.src}, breakpoints=[])
    c.ask("continue", threadId=1)
    s = c.stopped(2)
    check(s is not None and c.word(CNT) == 3, "a condition and a hit condition together", (s, c.word(CNT)))
    r = c.breakpoints(LEAF, hitCondition="often")
    b = r["body"]["breakpoints"][0]
    check(b["verified"] is False and b.get("message"), "a hit condition that cannot be read is refused with a message", r)

@test()
def conditions_that_cannot_be_read(m):
    c = m.launched(stop=True)
    b = c.breakpoints(LEAF, condition="A eq 2")["body"]["breakpoints"][0]
    check(b["verified"] is False and b.get("message"), "instruction breakpoint: refused with a message", b)
    b = c.ask("setBreakpoints", source={"path": m.src}, breakpoints=[{"line": 10, "condition": "A eq 2"}])["body"]["breakpoints"][0]
    check(b["verified"] is False and b.get("message"), "source breakpoint: refused with a message", b)
    r = c.ask("setDataBreakpoints", breakpoints=[{"dataId": "V:%o" % CNT, "accessType": "write", "condition": "A == 2"}])
    b = r["body"]["breakpoints"][0]
    check(b["verified"] is False and b.get("message"), "a watch with a condition: refused with a message", b)

@test()
def capabilities(m):
    c = m.launched(stop=True)
    caps = c.init["body"]
    commands = {
        "supportsConfigurationDoneRequest": "configurationDone", "supportsSetVariable": "setVariable",
        "supportsCompletionsRequest": "completions", "supportsModulesRequest": "modules",
        "supportsExceptionInfoRequest": "exceptionInfo", "supportsLoadedSourcesRequest": "loadedSources",
        "supportsTerminateThreadsRequest": "terminateThreads", "supportsSetExpression": "setExpression",
        "supportsDataBreakpoints": "setDataBreakpoints", "supportsReadMemoryRequest": "readMemory",
        "supportsWriteMemoryRequest": "writeMemory", "supportsDisassembleRequest": "disassemble",
        "supportsCancelRequest": "cancel", "supportsBreakpointLocationsRequest": "breakpointLocations",
        "supportsInstructionBreakpoints": "setInstructionBreakpoints",
        "supportsFunctionBreakpoints": "setFunctionBreakpoints", "supportsStepBack": "stepBack",
        "supportsRestartFrame": "restartFrame", "supportsGotoTargetsRequest": "gotoTargets",
        "supportsStepInTargetsRequest": "stepInTargets"}
    good = {
        "setVariable": dict(variablesReference=0, name="?", value="0"), "setDataBreakpoints": dict(breakpoints=[]),
        "readMemory": dict(memoryReference="0x0", count=2),
        "writeMemory": dict(memoryReference="0x7000", data=base64.b64encode(b"\0\1").decode()),
        "disassemble": dict(memoryReference="0x0", instructionCount=1),
        "setInstructionBreakpoints": dict(breakpoints=[]), "setFunctionBreakpoints": dict(breakpoints=[]),
        "exceptionInfo": dict(threadId=1)}
    for name, command in sorted(commands.items()):
        r = c.ask(command, **good.get(command, {}))
        works = r["success"] is True or (command == "setVariable" and "nsupported" not in str(r.get("message")))
        check(bool(caps.get(name)) == works, "%s is %s and the request %s" % (name, caps.get(name), "works" if works else "does not"), r)
    # an exception filter that is offered must stop the program at an exception; none is offered
    check(caps.get("exceptionBreakpointFilters", []) == [], "no exception filters are offered: nd100x stops at none",
          caps.get("exceptionBreakpointFilters"))
    r = c.ask("evaluate", expression="A", context="hover")
    check(bool(caps.get("supportsEvaluateForHovers")) == bool(r["success"]), "evaluate for hovers", r)

@test()
def data_breakpoint_info(m):
    c = m.launched(stop=True)
    b = c.ask("dataBreakpointInfo", name="NO_SUCH_NAME")["body"]
    check("dataId" in b and b["dataId"] is None and b.get("description"), "a name that does not exist: dataId null", b)
    b = c.ask("dataBreakpointInfo", name="0x%x" % CNT)["body"]
    check(b.get("dataId"), "an address: a dataId", b)
    r = c.ask("setDataBreakpoints", breakpoints=[{"dataId": b["dataId"], "accessType": "write"}])
    c.ask("continue", threadId=1)
    s = c.stopped()
    check(s is not None and "data" in s["reason"] and c.word(CNT) == 1, "and the watch stops at the write", (s, r))

@test()
def addresses_in_every_form(m):
    c = m.launched(stop=True)
    def watch(data_id):
        b = c.ask("setDataBreakpoints", breakpoints=[{"dataId": data_id, "accessType": "write"}])["body"]["breakpoints"][0]
        return b["verified"]
    def data_id(name):
        return c.ask("dataBreakpointInfo", name=name)["body"]["dataId"]
    for text in ("phys:71446B", "phys:071446", "P:0x7326", "phys:29478", "phys:29478D", "phys:D29478"):
        check(data_id(text) == "P:071446", "a physical watch on %s" % text, data_id(text))
    check(data_id("virt:60B@1") == "V:000060@1", "a virtual watch with a level", data_id("virt:60B@1"))
    check(data_id("phys:213426B") == "P:213426", "an address with no 0 in front", data_id("phys:213426B"))
    check(data_id("phys:8B") is None, "8B is not a number", data_id("phys:8B"))
    for text in ("phys:71446B", "P:71446", "P:0x7326"):
        check(watch(text), "setDataBreakpoints takes %s" % text)
    check(not watch("phys:"), "setDataBreakpoints refuses a dataId with no address")
    # the same word by each request: the watch stops at the write to it
    for text in ("phys:%oB" % CNT, "phys:%d" % CNT, "P:%o" % CNT):
        before = c.word(CNT)
        check(watch(text), "a watch on %s" % text)
        c.ask("continue", threadId=1)
        s = c.stopped()
        check(s is not None and "data" in s["reason"] and c.word(CNT) == before + 1, "stops at the write: %s" % text, s)
    for text in ("2B", "2", "02", "2D", "0x2", "phys:2B"):
        r = c.ask("readMemory", memoryReference=text, count=2)
        check(base64.b64decode(r["body"]["data"]) == struct.pack(">H", dict((a, w) for a, w, _ in PROGRAM)[2]),
              "readMemory of %s" % text, r)
    for text, number in (("100B", 0o100), ("100D", 100), ("0x1B", 0x1B), ("60B + 1", 0o61)):
        r = c.ask("evaluate", expression="%s == %d" % (text, number), context="watch")
        check(r["success"] and r["body"]["result"].strip("B").lstrip("0") == "1", "%s in an expression" % text, r)

@test()
def one_answer_each(m):
    c = m.launched(stop=True)
    c.breakpoints(LEAF)
    n = c.send("restart")
    c.drain(1)
    a = [x for x in c.log if x["type"] == "response" and x["request_seq"] == n]
    check(len(a) == 1 and a[0]["success"], "restart is answered once", a)
    s = c.stopped(1)
    check(s and s["reason"] == "entry" and c.word(CNT) == 0, "and the program is at its entry again", s)
    c.ask("continue", threadId=1)
    s = c.stopped()
    check(s and "breakpoint" in s["reason"], "with its breakpoints", s)
    n = c.send("terminate")
    c.drain(0.5)
    a = [x for x in c.log if x["type"] == "response" and x["request_seq"] == n]
    check(len(a) == 1 and a[0]["success"], "terminate is answered once", a)
    e = [x["event"] for x in c.log if x["type"] == "event" and x["event"] in ("exited", "terminated")]
    check(e == ["exited", "terminated"], "one exited and one terminated event", e)
    n = c.send("disconnect", terminateDebuggee=False)
    c.drain(1)
    a = [x for x in c.log if x["type"] == "response" and x["request_seq"] == n]
    check(len(a) == 1 and a[0]["success"], "disconnect is answered once", a)
    seqs = [x["seq"] for x in c.log]
    check(len(set(seqs)) == len(seqs), "no sequence number is used twice", [x for x in seqs if seqs.count(x) > 1])

@test()
def log_points_are_limited(m):
    c = m.launched(stop=True)
    c.ask("setBreakpoints", source={"path": m.src}, breakpoints=[{"line": 10, "logMessage": "round {A}"}])
    c.ask("continue", threadId=1)
    c.drain(3)
    check(c.runs() > 0, "the program runs on")
    text = "".join(x["body"]["output"] for x in c.log if x["type"] == "event" and x["event"] == "output")
    lines = [x for x in text.split("\n") if x.startswith("round ")]
    told = [x for x in text.split("\n") if "left out" in x]
    check(50 <= len(lines) <= 500, "about a hundred lines a second in 3 s", len(lines))
    check(1 <= len(told) <= 6, "one line a second tells how many were left out", told[:8])
    r = c.ask("pause", threadId=1)
    check(r["success"], "a pause is answered", r)

@test()
def a_client_that_does_not_read(m):
    # Answers of 8 MB that nobody reads, more than the sockets hold: the machine must go on, which is
    # seen afterwards in the counter, and the answers must then all come, in order.
    c = m.launched(stop=False)
    c.drain(0.2)
    seqs = [c.send("readMemory", memoryReference="0x0", count=60000) for _ in range(100)]
    a = time.time()
    time.sleep(1)
    r = c.answer(seqs[-1], 15)
    check(r["success"], "all requests are answered when the client reads again", r.get("message"))
    got = [x["request_seq"] for x in c.log if x["type"] == "response" and x["request_seq"] in seqs]
    check(got == seqs, "every answer once and in order", len(got))
    check(c.runs() > 0, "the program runs")

@test()
def requests_while_running(m):
    c = m.launched(stop=False)
    c.drain(0.2)
    before = max(1, c.runs(0.5))
    for n in range(100):
        c.send("readMemory", memoryReference="0x0", count=2)
        c.send("stackTrace", threadId=1)
        c.breakpoints(0o7777 if n & 1 else 0o7776)
    lost = 0
    for n in range(20):
        if c.runs(0.02) == 0:
            lost += 1
    check(lost == 0, "the program runs on after every request", "%d of 20 looks saw it stand still" % lost)
    check(m.p.poll() is None, "nd100x still runs", m.p.poll())

def main():
    nd100x = os.path.abspath(sys.argv[1])
    names = sys.argv[2:]
    part, parts = 0, 1
    if names[:1] == ["--part"]:
        part, parts = [int(x) for x in names[1].split("/")]
        names = []
    unknown = set(names) - {f.__name__ for f, _ in TESTS}
    if unknown:
        sys.exit("no such test: %s" % ", ".join(sorted(unknown)))
    for n, (f, options) in enumerate(TESTS):
        if (names and f.__name__ not in names) or n % parts != part % parts:
            continue
        print("-- %s" % f.__name__, flush=True)
        before = failed
        m = Machine(nd100x, *options)
        try:
            f(m)
        except (OSError, TypeError, KeyError, ValueError, IndexError) as e:
            check(False, "%s ran to its end" % f.__name__, "%s: %s" % (type(e).__name__, e))
        finally:
            if m.p.poll() is not None:
                print("    nd100x has ended with %s" % m.p.poll())
            if failed > before:
                m.log.flush()
                with open(m.log.name, errors="replace") as t:
                    print("---- nd100x said (last 15 lines) ----\n" + "".join(t.readlines()[-15:]))
            m.close()
    print("%d failed" % failed)
    return 1 if failed else 0

sys.exit(main())
