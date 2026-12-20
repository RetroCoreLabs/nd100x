#!/usr/bin/env python3
"""Compare the hdlc logs of two hdlc_xmsg_two_systems.py runs (for example before and after a
change to the HDLC card).

For each machine (a, b) it reports:
- IOX values and interrupt lines seen in one run and not in the other;
- lines whose count differs (start-up retries of the 4-byte link frames differ with boot timing);
- whether the received data frames (longer than 6 bytes) are the same, in the same order,
  with the hh.mm.ss clock text in them masked.

Usage: hdlc_compare_logs.py RUN_DIR_1 RUN_DIR_2
Exit code 0 when no value is unique to one run and the data frames are identical, else 1.
"""
import collections
import re
import sys

PAT = re.compile(r"(READ|WRITE)\s+IOX\+\S+\s+\S+\s+(=>|<=)\s+\S+|>>> IRQ \d+.*|IDENT level \d+"
                 r"|MarkBufferSent.*")
RX = re.compile(r"Received block \[[^\]]*\]: (.*)")
CLOCK = re.compile(r"0x3[0-9] 0x3[0-9] 0x2E 0x3[0-9] 0x3[0-9] 0x2E 0x3[0-9] 0x3[0-9]")


def load(path):
    counts, frames = collections.Counter(), []
    with open(path, encoding="latin-1") as f:
        for line in f:
            m = PAT.search(line)
            if m:
                counts[re.sub(r"\s+", " ", m.group(0))] += 1
            m = RX.search(line)
            if m:
                frames.append(CLOCK.sub("<time>", m.group(1)))
    return counts, frames


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    ok = True
    for vm in ("a", "b"):
        c1, f1 = load("%s/%s.log" % (sys.argv[1], vm))
        c2, f2 = load("%s/%s.log" % (sys.argv[2], vm))
        print("=== machine %s" % vm)
        only1, only2 = sorted(set(c1) - set(c2)), sorted(set(c2) - set(c1))
        print("only in run 1:", only1)
        print("only in run 2:", only2)
        for k in sorted(set(c1) | set(c2)):
            if c1[k] != c2[k]:
                print("  count differs: %-50s %5d %5d" % (k[:50], c1[k], c2[k]))
        d1 = [x for x in f1 if len(x.split()) > 6]
        d2 = [x for x in f2 if len(x.split()) > 6]
        same = d1 == d2
        print("frames received %d / %d, data frames %d / %d, data frames identical: %s"
              % (len(f1), len(f2), len(d1), len(d2), same))
        ok = ok and same and not only1 and not only2
    print("RESULT:", "SAME" if ok else "DIFFERENT")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
