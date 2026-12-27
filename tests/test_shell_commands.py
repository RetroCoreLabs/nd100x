#!/usr/bin/env python3
"""The SINTRAN III commands of nd100x --shell are ndmonlib's (mon_command_line.h).

Questions and texts as measured on SINTRAN III VSX/500 L (nd-lang
docs/measurements/sintran-command-lines-2026-12-02.md). The shell has no log-in: the user is SYSTEM.
The emulator is ND100X_EXE (set by CTest) or the build/bin/nd100x next to this repository."""

import os
import struct
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x")

USERS = """{"users": [
 {"name": "SYSTEM", "directory_index": 0, "user_index": 0, "ndfs": {"pages_reserved": 100, "pages_used": 0}}]}"""
# Reads one byte from device 0 (1B, the command line), writes it to the terminal (2B), 0B.
ARG = [0o171000, 0o153001, 0o124001, 0o171001, 0o153002, 0o124001, 0o153000]


def prog(words):
    head = struct.pack(">6H", 0, 0, 0, len(words) - 1, 0o177777, 0)
    return (head.ljust(512, b"\0") + struct.pack(">%dH" % len(words), *words)).ljust(2048, b"\0")


class ShellCommands(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        os.mkdir(os.path.join(self.dir.name, "SYSTEM"))
        with open(os.path.join(self.dir.name, "USERS.JSON"), "w") as f:
            f.write(USERS)
        with open(os.path.join(self.dir.name, "SYSTEM", "ARGP.PROG"), "wb") as f:
            f.write(prog(ARG))

    def tearDown(self):
        self.dir.cleanup()

    def shell(self, typed, *args):
        r = subprocess.run([EXE, "--shell", "--nd100-root=" + self.dir.name] + list(args),
                           input=typed.encode("ascii"), stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=60, cwd=self.dir.name)
        out = r.stdout.decode("latin-1").replace("\r", "")
        self.assertEqual(r.returncode, 0, out)
        return out

    def test_list_files(self):
        out = self.shell("CREATE-FILE A:DATA,0\nLIST-FILES ,TERMINAL\nLIST-FILES :PROG,TERMINAL\nEXIT\n")
        self.assertIn("SYSTEM)A:DATA;1\n", out)
        self.assertEqual(out.count("SYSTEM)ARGP:PROG;1\n"), 2, out)

    def test_a_question_takes_the_next_line(self):
        out = self.shell("CREATE-FILE B:DATA\n0\nLIST-FILES B,TERMINAL\nCREATE-FILE C:DATA\nX\nEXIT\n")
        self.assertIn("NUMBER OF PAGES: ", out)
        self.assertIn("SYSTEM)B:DATA;1\n", out)
        self.assertIn("NOT DECIMAL NUMBER\n", out)

    def test_a_question_takes_the_next_line_of_a_script(self):
        script = os.path.join(self.dir.name, "c.txt")
        with open(script, "w") as f:
            f.write("CREATE-FILE B:DATA\n0\nLIST-FILES B,TERMINAL\nEXIT\n")
        out = self.shell("", "--script=" + script)
        self.assertIn("NUMBER OF PAGES: 0\n", out)
        self.assertIn("SYSTEM)B:DATA;1\n", out)

    def test_the_input_ends_at_a_question(self):
        self.shell("CREATE-FILE B:DATA\n")
        self.assertFalse(os.path.exists(os.path.join(self.dir.name, "SYSTEM", "B.DATA")))

    def test_short_forms(self):
        out = self.shell("LIST\nRADIX\nEX\nRAD DECIMAL\nEXIT\n")
        self.assertEqual(out.count("AMBIGUOUS COMMAND\n"), 2, out)
        self.assertIn("Radix: decimal", out)

    def test_not_carried_out_by_name(self):
        # STOP-SPOOLING is not built in ndmonlib: the shell names it and does nothing
        out = self.shell("STOP-SPOOLING\nEXIT\n")
        self.assertIn("STOP-SPOOLING: not carried out", out)

    def test_an_answer_the_shell_does_not_carry_out_is_named(self):
        # HOLD gives ndmonlib's MON_COMMAND_WAIT (9), which --shell does not carry out (BUGS.md, "Shell:
        # LOAD-BINARY refused with an empty reason"; LOAD-BINARY gives 10 and RT-LOADER 8 the same way):
        # the shell names the answer's number, never an empty "not carried out ()"
        out = self.shell("HOLD 1,1\nEXIT\n")
        self.assertIn("HOLD: not carried out (ndmonlib answer 9", out)
        self.assertNotIn("not carried out ()", out)

    def test_set_available(self):
        # SET-AVAILABLE prints an empty line (lane 2, SYSTEM on terminal 1: nd-lang
        # docs/measurements/operator-available-schedule-2026-12-09.md section 2); ndmonlib 5cbb3a6
        out = self.shell("SET-AVAILABLE\nEXIT\n")
        self.assertIn("@\n@Exiting shell.", out)
        self.assertNotIn("not carried out", out)

    def mode_file(self, name, text):
        with open(os.path.join(self.dir.name, "SYSTEM", name + ".MODE"), "w", newline="") as f:
            f.write(text)

    def test_mode_runs_a_job_as_sintran_does(self):
        # MODE is ndmonlib's (mon_mode.h), as SINTRAN III runs it on lane 2 (nd-lang
        # docs/measurements/sintran-command-lines-2026-12-02.md section 3); the cases of nd500x's
        # test shell_mode_answer. The lines have their @ and end in CR, or CR LF.
        for eol in ("\r", "\r\n"):
            # the command on the line, the output file on the next; then a command. The answer to a
            # question in a job is a command line of the job: it has its @, which is not part of the
            # answer (lane 2: NDInsight sintran-segment-carver L-VSX-500 re/command-processor/MODE-BATCH
            # TEST-VECTORS.md vector Q1; nd-lang sintran-command-lines-2026-12-02.md MP3)
            self.mode_file("M1", "@HELP DATCL" + eol + "@TERMINAL" + eol + "@LIST-USERS ,TERMINAL" + eol)
            out = self.shell("MODE M1,TERMINAL\nEXIT\n")
            self.assertIn("OUTPUT FILE: @TERMINAL", out)
            self.assertIn("          DATCL", out)
            self.assertIn("@LIST-USERS ,TERMINAL", out)
            # an answer without @: ILLEGAL COMMAND, the job is aborted (vector Q1)
            self.mode_file("M0", "@HELP DATCL" + eol + "TERMINAL" + eol + "@LIST-USERS ,TERMINAL" + eol)
            out = self.shell("MODE M0,TERMINAL\nEXIT\n")
            self.assertIn("OUTPUT FILE: TERMINAL", out)
            self.assertNotIn("          DATCL", out)
            self.assertIn("ILLEGAL COMMAND\n *** BATCH JOB ABORTED ***", out)
            self.assertNotIn("@LIST-USERS ,TERMINAL", out)
            # the file ends before the answer: not carried out, said by name; EXIT is the keyboard's
            self.mode_file("M2", "@HELP DATCL" + eol)
            out = self.shell("MODE M2,TERMINAL\nEXIT\n")
            self.assertNotIn("          DATCL", out)
            self.assertIn("not carried out", out)
            # a line without @ aborts the job; the output goes to the file, the lines echoed there
            self.mode_file("M3", "@CC X" + eol + "@LIST-USERS ,TERMINAL" + eol + "LIST-USERS" + eol
                           + "@CC NOT RUN" + eol)
            out = self.shell("MODE M3,\"OUT3\"\nEXIT\n")
            with open(os.path.join(self.dir.name, "SYSTEM", "OUT3.SYMB"), "rb") as f:
                # the job's output file has even parity in bit 7, as on lane 2 (nd-lang
                # sintran-command-lines-2026-12-02.md section 3); bit 7 taken off to read it
                job = bytes(b & 0x7F for b in f.read()).decode("ascii")
            self.assertIn("@LIST-USERS ,TERMINAL", job)
            self.assertIn("ILLEGAL COMMAND", job)
            self.assertIn("BATCH JOB ABORTED", job)
            self.assertNotIn("NOT RUN", job)
            self.assertNotIn("PACK-ONE:SYSTEM", out)
        # a program started from the job reads the job's next line (1B of the terminal). CR line ends
        # only: with CR LF, ndmonlib ef060a9 gives the program the LF after the CR of the line that
        # started it (A 12B), and what SINTRAN III gives a program there was not measured; told to
        # the ndmonlib side.
        with open(os.path.join(self.dir.name, "SYSTEM", "READS.PROG"), "wb") as f:
            f.write(prog([0o171001, 0o153001, 0o124001, 0o171001, 0o153002, 0o124001, 0o153000]))
        self.mode_file("M4", "@READS\rQ\r@CC DONE\r")
        out = self.shell("MODE M4,TERMINAL\nEXIT\n")
        self.assertRegex(out, r"(?s)@READS.*Q.*@CC DONE")
        self.assertNotIn("not carried out", out)
        self.assertNotIn("BATCH JOB ABORTED", out)

    def test_original_speed(self):
        # Programs run at full speed; --original-speed (the same as -Z / --throttle) holds the CPU
        # to an ND-100's speed, 0.5275 MHz or the value given
        out = self.shell("EXIT\n", "--original-speed=1")
        self.assertIn("CPU throttle: target 1.000 MHz", out)
        r = subprocess.run([EXE, "--help"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        self.assertIn("--original-speed[=MHZ]", r.stdout.decode("latin-1"))

    def test_time_used(self):
        # TIME-USED is an ndmonlib command (from a87d4bb); with no program run, no CPU time
        out = self.shell("TIME-USED\nEXIT\n")
        self.assertIn(" ND-100 CPU TIME USED IS    0 SECS\n", out)

    def test_terminal_type(self):
        out = self.shell("SET-TERMINAL-TYPE,,53\nGET-TERMINAL-TYPE ,\nEXIT\n")
        self.assertIn("TERMINAL TYPE:      53\n", out)

    def test_help(self):
        out = self.shell("HELP CREATE-F,TERMINAL\nEXIT\n")
        self.assertIn("          CREATE-FRIEND\n          CREATE-FILE\n", out)
        self.assertIn("nd100x's own commands:\n  RUN-PROGRAM", out)

    def test_a_program_by_name(self):
        out = self.shell("ARGP\nRECOVER ARGP Q\nARGP,Z\nNOPE\nEXIT\n")
        self.assertEqual(out.count("handing control to the ND-100"), 3, out)
        self.assertIn('"NOPE"\nNO SUCH FILE NAME\n', out)

    def test_logout_ends_the_shell(self):
        out = self.shell("LOGOUT\nRADIX\n")
        self.assertIn("--EXIT--\n", out)
        self.assertNotIn("Radix:", out)


if __name__ == "__main__":
    unittest.main()
