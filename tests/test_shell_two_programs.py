#!/usr/bin/env python3
"""nd100x --shell comes back to its prompt when a program has ended, with the keys typed ahead.

Under SINTRAN III VSX/500 L on nd100x (lane 2, 2026-12-02) the lines typed while a program runs
stay in the terminal's input buffer: a program that read none of them left both commands
(DATCL, TIME-USED) to the @ prompt; one that read one byte (1B, "D") left "ATCL" as the command.
Until then nd100x ended after the first program, so the second command of a scripted run was
never read.

The programs are one-bank :PROG files written here (docs/PROG-FILE-FORMAT.md: start, restart,
first and last address, then 177777B and 0; the words from byte 512). The emulator is ND100X_EXE
(set by CTest) or the build/bin/nd100x next to this repository."""

import os
import struct
import subprocess
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x")

# Reads one byte from the terminal (1B), writes it (2B), 0B.
READS_ONE = [0o171001, 0o153001, 0o124001, 0o171001, 0o153002, 0o124001, 0o153000]
# Counts a word round some times, so the keys typed ahead come off standard input while it
# runs; writes "A" (2B), 0B. From lane-2 probe TWOA (counts in the two last words).
COUNTS = [0o170760, 0o004014, 0o170400, 0o004013, 0o040012, 0o124377, 0o040007, 0o124373,
          0o171001, 0o170501, 0o153002, 0o124001, 0o153000, 0, 0]
# Writes "Q", CR, LF (2B each), 0B: a program whose last line is ended, as PLANC's OUTPUT with $.
LINE = [0o171001, 0o170521, 0o153002, 0o124001, 0o171001, 0o170415, 0o153002, 0o124001,
        0o171001, 0o170412, 0o153002, 0o124001, 0o153000]
# MON 377B: not carried out, the shell stops the program by name.
STOPS = [0o153377, 0o153000]
# The calls of lane-2 probe MONOV (nd-lang docs/measurements/terminal-numbers-2026-12-02.md,
# section 9) in their ND-100 form: A the address of the list of the parameters' addresses, back
# at P+1, the status in A. 52B of 1, mode 1 (A 0 on lane 2): writes A+101B. 122B of 1, output
# part, wait flag 1, from a program at the console, the shell's only terminal (A 0 on lane 2,
# section 5: 177777B came only at another terminal): writes A+102B. So "AB" when both answer as
# measured. Then reads one byte (1B) and writes it: on lane 2 an a typed after 52B mode 1 gave
# 101B.
CAPITALS = [0o170440, 0o153052, 0o172501, 0o171001, 0o153002, 0o124001,
            0o170450, 0o153122, 0o172502, 0o171001, 0o153002, 0o124001,
            0o171001, 0o153001, 0o124001, 0o171001, 0o153002, 0o124001, 0o153000]
CAPITALS += [0] * (0o40 - len(CAPITALS))
CAPITALS += [0o42, 0o43, 1, 1, 0, 0, 0, 0]   # 40B: list of 52B; device 1, mode 1
CAPITALS += [0o53, 0o54, 0o55, 1, 1, 1]      # 50B: list of 122B; device 1, output part, wait flag 1
# Reads one byte (1B) and writes "0" or "1", its bit 7: SHA SHR 7, AAA 60B, 2B. SINTRAN III gives a program the
# byte with its even-parity bit: on lane 2 DMAC-1915E read HELP CR as 110B 305B 314B 120B 215B (nd-lang
# docs/measurements/lane-b-round7-2026-12-14.md section 1), the shell gave 110B 105B 114B 120B 015B.
PARITY_BIT = [0o171001, 0o153001, 0o124001, 0o154471, 0o172460, 0o171001, 0o153002, 0o124001, 0o153000]


def prog(words):
    head = struct.pack(">6H", 0, 0, 0, len(words) - 1, 0o177777, 0)
    body = head.ljust(512, b"\0") + struct.pack(">%dH" % len(words), *words)
    return body.ljust(2048, b"\0")


class ShellTwoPrograms(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        os.mkdir(os.path.join(self.dir.name, "SYSTEM"))
        for name, words in (("READS", READS_ONE), ("COUNTS", COUNTS), ("STOPS", STOPS),
                            ("CAPS", CAPITALS), ("LINE", LINE), ("PARITY", PARITY_BIT)):
            with open(os.path.join(self.dir.name, name + ".PROG"), "wb") as f:
                f.write(prog(words))

    def tearDown(self):
        self.dir.cleanup()

    def run_shell(self, typed, *args, raw=False):
        r = subprocess.run([EXE, "--shell", "--nd100-root=" + self.dir.name] + list(args),
                           input=typed.encode("ascii"), stdout=subprocess.PIPE,
                           stderr=subprocess.DEVNULL, timeout=60, cwd=self.dir.name)
        out = r.stdout.decode("latin-1")
        if not raw:
            out = out.replace("\r", "")
        self.assertEqual(r.returncode, 0, out)
        return out

    def test_back_at_the_prompt_as_sintran(self):
        # SINTRAN III VSX/500 L on nd100x (lane 2) ends every program's output with CR LF and "@",
        # with no blank after it, also when the program ended its own last line: "98.750\r\n@"
        # after a last OUTPUT without $, "\r\n\r\n@" after one with $ (nd-lang
        # docs/measurements/shell-mode-oracle-2026-12-11.md section 6, probes RM01, FO1, FO2,
        # R8N14; the raw bytes in the SINTRAN lane's session log).
        out = self.run_shell("RUN-PROGRAM LINE\nRUN-PROGRAM COUNTS\nEXIT\n", raw=True)
        self.assertEqual(out.count("handing control to the ND-100"), 2, out)
        self.assertIn("Q\r\n\r\n@", out)
        self.assertIn("A\r\n@", out)
        self.assertNotIn("@ ", out)

    def test_an_empty_line_left_by_a_program_is_an_empty_command(self):
        # SINTRAN III VSX/500 L on nd100x (lane 2, 2026-12-11): a CR the program did not read
        # stays in the terminal's input buffer; the command processor takes it as an empty
        # command, echoes it as CR LF and prompts again with CR LF "@": "34\r\n@\r\n\r\n@"
        # (nd-lang probe NINB, INPUT I4 of "0034" CR), and the same "@\r\n\r\n@" for an empty
        # line typed at the prompt (lane2-commands.sh, raw session log). COUNTS runs long enough
        # for the empty line and EXIT to be typed ahead, as NINB's CR was.
        out = self.run_shell("RUN-PROGRAM COUNTS\n\nEXIT\n", raw=True)
        self.assertIn("A\r\n@\r\n\r\n@EXIT\r\n", out)

    def test_the_second_program_starts_when_the_first_has_read_its_input(self):
        out = self.run_shell("RUN-PROGRAM READS\nXRUN-PROGRAM READS\nYRADIX\nEXIT\n")
        self.assertEqual(out.count("handing control to the ND-100"), 2, out)
        self.assertIn("XX\n@", out)
        self.assertIn("YY\n@", out)
        self.assertIn("Radix: octal", out)
        self.assertIn("Shell exited.", out)

    def test_lines_typed_while_a_program_runs_are_the_next_commands(self):
        out = self.run_shell("RUN-PROGRAM COUNTS\nRUN-PROGRAM READS\nZRADIX\nEXIT\n")
        self.assertEqual(out.count("handing control to the ND-100"), 2, out)
        self.assertIn("A\n@RUN-PROGRAM READS\n", out)
        self.assertIn("ZZ\n@", out)
        self.assertIn("Radix: octal", out)

    def test_a_line_typed_ahead_and_not_ended_is_the_last_command(self):
        out = self.run_shell("RUN-PROGRAM COUNTS\nRADIX")
        self.assertIn("Radix: octal", out)

    def test_after_a_program_stopped_by_name(self):
        out = self.run_shell("RUN-PROGRAM STOPS\nRUN-PROGRAM READS\nXEXIT\n")
        self.assertEqual(out.count("handing control to the ND-100"), 2, out)
        self.assertIn("XX\n@", out)

    def test_a_script_goes_on_after_its_program(self):
        script = os.path.join(self.dir.name, "two.txt")
        with open(script, "w") as f:
            f.write("RUN-PROGRAM READS\n# the next one\nRUN-PROGRAM READS\nRADIX\nEXIT\n")
        out = self.run_shell("XY", "--script=" + script)
        self.assertEqual(out.count("handing control to the ND-100"), 2, out)
        self.assertIn("XX\n", out)
        self.assertIn("YY\n", out)
        self.assertIn("Radix: octal", out)

    def test_a_program_that_waits_for_a_key_uses_no_cpu_time(self):
        # 1B with nothing typed: SINTRAN suspends the program; here the MON is tried again until
        # the key comes, and those tries are not CPU time (seven instructions are 0 seconds).
        p = subprocess.Popen([EXE, "--shell", "--nd100-root=" + self.dir.name],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, cwd=self.dir.name)
        p.stdin.write(b"RUN-PROGRAM READS\n")
        p.stdin.flush()
        time.sleep(0.5)   # the key comes half a second later
        out, _ = p.communicate(b"XTIME-USED\nEXIT\n", timeout=60)
        out = out.decode("latin-1").replace("\r", "")
        self.assertIn("XX\n@", out)
        self.assertIn(" ND-100 CPU TIME USED IS    0 SECS\n", out)

    def test_the_scratch_file_is_under_the_root_and_not_in_the_working_folder(self):
        # The terminal's scratch file, (SCRATCH)SCRATCH01:DATA, opened as 100B (ndmonlib
        # mon_open_terminal_scratch_file), is a file of the SINTRAN root given by --nd100-root.
        # Run from another working folder: nothing may land there.
        with tempfile.TemporaryDirectory() as work:
            r = subprocess.run([EXE, "--shell", "--nd100-root=" + self.dir.name],
                               input=b"RUN-PROGRAM READS\nXEXIT\n", stdout=subprocess.PIPE,
                               stderr=subprocess.DEVNULL, timeout=60, cwd=work)
            self.assertEqual(r.returncode, 0)
            self.assertEqual(os.listdir(work), [])
        self.assertTrue(os.path.isfile(os.path.join(self.dir.name, "SCRATCH", "SCRATCH01.DATA")))

    def test_52B_mode_1_from_a_program_makes_the_typed_byte_a_capital(self):
        out = self.run_shell("RUN-PROGRAM CAPS\nqEXIT\n")
        self.assertIn("ABQ", out)
        self.assertNotIn("q", out.split("ABQ", 1)[1].split("@", 1)[0])

    def test_a_program_reads_the_typed_byte_with_its_even_parity_bit(self):
        # E is 105B (three one bits): 305B; H is 110B (two): 110B, bit 7 clear
        out = self.run_shell("RUN-PROGRAM PARITY\nE\nRUN-PROGRAM PARITY\nH\nEXIT\n")
        self.assertIn("E1", out)
        self.assertIn("H0", out)


if __name__ == "__main__":
    unittest.main()
