#!/usr/bin/env bash
# speed-compare.sh - is a build of nd100x slower than another one?
#
# Usage: speed-compare.sh <work folder> <build directory before> <build directory after> [rounds]
#
# Runs each program on one core, one round of every program at a time: before, after, before again
# (default 20 rounds). The second "before" gives the noise: what two runs of the same build differ by.
# Reports the median user time per instruction (ns). The instruction counts must be the same in every
# run. The work folder is the caller's: an empty one, which keeps the numbers of every run.
#
# Programs (bin/speed_run and bin/nd100x of the build directories):
#   loop     5.5 million instructions, no monitor call in them
#   compile  a PLANC-100 compile, when SPEED_PLANC100 (the :PROG) and SPEED_SOURCE (a PLANC source,
#            CR LF line ends) name files
#   boot     the first SPEED_BOOT_INSTR (default 100000000) instructions of the machine of SPEED_INI,
#            when that is set: run in the folder of the .ini, with private copies of its packs
# SPEED_CORE (default 2) is the core.
set -u -o pipefail
[ $# -ge 3 ] || { sed -n "2,19p" "$0"; exit 2; }
WORK="$1" BEFORE="$2" AFTER="$3" ROUNDS="${4:-20}"
[ -d "$WORK" ] || { echo "no folder $WORK"; exit 2; }
CORE="${SPEED_CORE:-2}" BOOT_INSTR="${SPEED_BOOT_INSTR:-100000000}"

PROGRAMS="loop"
if [ -f "${SPEED_SOURCE:-}" ] && [ -f "${SPEED_PLANC100:-}" ]; then
    PROGRAMS="$PROGRAMS compile"
    mkdir -p "$WORK/root/GUEST" "$WORK/root/SYSTEM" "$WORK/root/SCRATCH"
    echo '{ "users": [ { "name": "GUEST", "directory_index": 0, "user_index": 9 } ] }' > "$WORK/root/USERS.JSON"
    cp "$SPEED_SOURCE" "$WORK/root/GUEST/SPEED.PLNC"
    cp "$SPEED_PLANC100" "$WORK/PLANC100.PROG"
    : > "$WORK/root/GUEST/SPEED.LIST"
    : > "$WORK/root/GUEST/SPEED.BRF"
fi
[ -f "${SPEED_INI:-}" ] && PROGRAMS="$PROGRAMS boot"

one() { # build directory, program
    case "$2" in
    loop) (cd "$WORK" && taskset -c "$CORE" "$1/bin/speed_run" loop | tail -n 1) ;;
    compile) (cd "$WORK" && taskset -c "$CORE" "$1/bin/speed_run" "$WORK/root" GUEST "$WORK/PLANC100.PROG" \
        'COMPILE SPEED,SPEED:LIST,SPEED:BRF\rEXIT\r' | tail -n 1) ;;
    boot) (cd "$(dirname "$SPEED_INI")" &&
        /usr/bin/time -f '%U' -o "$WORK/time" taskset -c "$CORE" "$1/bin/nd100x" --pipe --boot=smd \
            --config "$(basename "$SPEED_INI")" --rtc=ticks --host-cpu=full --max-instr="$BOOT_INSTR" \
            < /dev/null > /dev/null
        echo "$BOOT_INSTR $(tail -n 1 "$WORK/time")") ;;
    esac
}

for ((i = 0; i < ROUNDS; i++)); do
    for p in $PROGRAMS; do
        for w in before after again; do
            if [ "$w" = after ]; then dir="$AFTER"; else dir="$BEFORE"; fi
            one "$dir" "$p" >> "$WORK/$p.$w" 2>> "$WORK/log" ||
                { echo "$p ($w) failed"; tail -n 5 "$WORK/log"; exit 1; }
        done
    done
done

STATUS=0
for p in $PROGRAMS; do
    python3 - "$WORK" "$p" <<'PY' || STATUS=1
import statistics, sys
work, p = sys.argv[1:]
def read(w):
    rows = [l.split() for l in open(f"{work}/{p}.{w}")]
    return [int(r[0]) for r in rows], [float(r[1]) * 1e9 / int(r[0]) for r in rows]
steps = set()
m = {}
for w in ("before", "after", "again"):
    s, t = read(w)
    steps |= set(s)
    m[w] = statistics.median(t)
    print(f"{p:8} {w:7} median {m[w]:.3f} ns an instruction, lowest {min(t):.3f}, highest {max(t):.3f}")
noise = abs(m["again"] - m["before"])
diff = m["after"] - (m["before"] + m["again"]) / 2
print(f"{p:8} noise {100 * noise / m['before']:.2f} %, after against before {100 * diff / m['before']:+.2f} %,"
      f" instructions {'equal: %d' % steps.pop() if len(steps) == 1 else 'DIFFER: %s' % sorted(steps)}")
PY
done
exit $STATUS
