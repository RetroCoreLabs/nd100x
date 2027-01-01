#!/usr/bin/env python3
r"""
record_gif.py - record a session in nd100x as a GIF for the README.

    python3 tools/record_gif.py start  docs/images/readme/start.gif
    python3 tools/record_gif.py floppy docs/images/readme/floppy.gif

The emulator really runs, on a COPY of images/SMD0.IMG.bz2, and everything on the screen is
what it printed. Three things are changed afterwards: the start of SINTRAN III is shown four
times as fast, a pause longer than --pause seconds is shortened to that, and the last screen is also shown first, so that a page which has not
started the animation yet shows a full screen and not an empty one.

Linux only: nd100x runs in a terminal of
its own (a pty) that no window shows, because the F12 menu needs a terminal.
Needs: pip install pillow pyte
"""

import argparse
import bz2
import fcntl
import os
import pty
import select
import shutil
import signal
import struct
import sys
import tempfile
import termios
import time

import pyte
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
PROGRAM = os.path.abspath(os.environ.get("ND100X_EXE") or os.path.join(HERE, "..", "build", "bin", "nd100x"))
DISK = os.path.join(HERE, "..", "images", "SMD0.IMG.bz2")
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
COLUMNS, LINES = 80, 24
SIZE, MARGIN = 16, 20
BACK, TEXT = (8, 20, 14), (110, 235, 140)          # green phosphor
F5, F12, ESC = "\x1b[15~", "\x1b[24~", "\x1b"


class Machine:
    """nd100x in a terminal of its own. Remembers when each piece of output came."""

    def __init__(self, disk):
        self.events = []
        self.seen = ""
        self.started = 0                            # events until SINTRAN III was running
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            # this terminal type draws the boxes of the menu in a way pyte understands
            os.environ["TERM"] = "screen-256color"
            os.chdir(os.path.dirname(disk))
            os.execv(PROGRAM, [PROGRAM, "--boot=smd", "--smd0=" + os.path.basename(disk)])
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", LINES, COLUMNS, 0, 0))

    def close(self):
        try:
            os.kill(self.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        os.waitpid(self.pid, 0)
        os.close(self.fd)

    def wait(self, seconds, word=None):
        """Collect output for `seconds`, or until `word` has been printed."""
        end = time.time() + seconds
        while time.time() < end:
            if word and word in self.seen:
                self.seen = self.seen[self.seen.index(word) + len(word):]
                return
            if select.select([self.fd], [], [], 0.02)[0]:
                text = os.read(self.fd, 65536).decode("latin-1")
                self.events.append((time.time(), text))
                self.seen += text
        if word:
            raise SystemExit("never saw %r, only %r" % (word, self.seen[-400:]))

    def until(self, word, timeout=60):
        self.wait(timeout, word)

    def press(self, keys, pause=0.0):
        """Send keys in one go, and forget the output seen before them."""
        self.seen = ""
        os.write(self.fd, keys.encode("latin-1"))
        self.wait(pause)

    def type(self, text, delay=0.05):
        """Type like a person: one key at a time."""
        self.seen = ""
        for key in text:
            os.write(self.fd, key.encode("latin-1"))
            self.wait(delay)

    def login(self, user):
        self.until("RUNNING")
        self.started = len(self.events)
        self.wait(2.5)
        self.press(ESC)
        self.until("ENTER")
        # name and empty password in one write: SINTRAN drops keys typed in between
        self.press(user + "\r\r")
        self.until("@")
        self.wait(0.8)


def start(vm):
    """Start SINTRAN III, log in, and write a BASIC program that draws a curve."""
    vm.login("SYSTEM")
    vm.type("BASIC\r")
    vm.until("READY")
    for line in ("10 FOR I=0 TO 16", '20 PRINT TAB(30+25*SIN(I/2.6));"*"', "30 NEXT I", "40 END"):
        vm.type(line + "\r")
        vm.wait(0.3)
    vm.wait(0.6)
    vm.type("RUN\r")
    vm.wait(4)


def floppy(vm):
    """Find a floppy with games in the catalogue, insert it, and play Dungeon from it."""
    vm.login("GAMES")
    del vm.events[:-1]                              # begin at the prompt
    vm.started = 0
    vm.press(F12, 1.2)
    vm.press("1", 1.5)
    vm.type("games", 0.15)
    vm.wait(0.5)
    vm.press("\r", 1.5)
    vm.press(F5, 1.5)
    vm.press("\r", 4)
    vm.press(ESC, 1.5)
    vm.type("ENTER-DIRECTORY GAMES,FLOPPY-DISC-1,0\r", 0.02)
    vm.until("@")
    for name in ("DINDX", "DTEXT"):
        vm.type('COPY-FILE "%s:DAT" (GAMES:GAMES)%s:DAT\r' % (name, name), 0.01)
        vm.until("@")
    vm.type("(GAMES:GAMES)DUNGEON\r")
    vm.until("here.")
    vm.wait(1.2)
    vm.type("OPEN MAILBOX\r")
    vm.until("leaflet.")
    vm.wait(1)


SESSIONS = {"start": start, "floppy": floppy}
NAMED = {"black": (0, 0, 0), "red": (205, 60, 60), "green": (60, 180, 90), "brown": (220, 180, 60),
         "blue": (40, 80, 170), "magenta": (170, 80, 170), "cyan": (70, 180, 190), "white": (225, 230, 225)}


def colour(name, default):
    if name == "default":
        return default
    if name in NAMED:
        return NAMED[name]
    try:
        return tuple(int(name[i:i + 2], 16) for i in (0, 2, 4))
    except ValueError:
        return default


def draw(screen, font, cell):
    image = Image.new("RGB", (cell[0] * COLUMNS + 2 * MARGIN, cell[1] * LINES + 2 * MARGIN), BACK)
    pen = ImageDraw.Draw(image)
    for y in range(LINES):
        for x in range(COLUMNS):
            c = screen.buffer[y][x]
            fore, back = colour(c.fg, TEXT), colour(c.bg, BACK)
            if c.reverse:
                fore, back = back, fore
            left, top = MARGIN + x * cell[0], MARGIN + y * cell[1]
            if back != BACK:
                pen.rectangle((left, top, left + cell[0] - 1, top + cell[1] - 1), fill=back)
            if c.data != " ":
                pen.text((left, top), c.data, font=font, fill=fore)
    if not screen.cursor.hidden:
        x, y = MARGIN + screen.cursor.x * cell[0], MARGIN + screen.cursor.y * cell[1]
        pen.rectangle((x, y + 1, x + cell[0] - 1, y + cell[1] - 1), fill=TEXT)
    return image


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("session", choices=sorted(SESSIONS))
    p.add_argument("out")
    p.add_argument("--pause", type=float, default=0.7, help="longest pause kept, in seconds")
    a = p.parse_args()

    work = tempfile.mkdtemp(prefix="nd100x-gif-")
    try:
        disk = os.path.join(work, "SMD0.IMG")
        with bz2.open(DISK) as src, open(disk, "wb") as dst:
            shutil.copyfileobj(src, dst)
        vm = Machine(disk)
        try:
            SESSIONS[a.session](vm)
        finally:
            vm.close()
    finally:
        shutil.rmtree(work, ignore_errors=True)

    font = ImageFont.truetype(FONT, SIZE)
    cell = (round(font.getlength("M")), SIZE + 3)
    screen = pyte.Screen(COLUMNS, LINES)
    stream = pyte.Stream(screen)
    stream.use_utf8 = False                         # lets the box characters through
    frames, times, shown = [], [], 0.0
    for k, (when, text) in enumerate(vm.events):
        stream.feed(text)
        wait = vm.events[k + 1][0] - when if k + 1 < len(vm.events) else 0
        shown += min(wait, a.pause) / (4 if k < vm.started else 1)
        # output that came within 1/16 second belongs to one frame
        if shown >= 0.06:
            frames.append(draw(screen, font, cell))
            times.append(shown)
            shown = 0.0
    last = draw(screen, font, cell)
    frames = [last] + frames + [last]
    times = [1.2] + times + [2.5]
    # one palette for all frames, made from a strip that holds a few of them
    strip = Image.new("RGB", (last.width, last.height * 6))
    for n in range(6):
        strip.paste(frames[n * (len(frames) - 1) // 5], (0, n * last.height))
    shades = strip.quantize(32, dither=Image.Dither.NONE)
    frames = [f.quantize(palette=shades, dither=Image.Dither.NONE) for f in frames]
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    frames[0].save(a.out, save_all=True, append_images=frames[1:], loop=0, optimize=True,
                   duration=[max(20, round(t * 1000)) for t in times])
    print("%s: %d frames, %.1f s, %d kB, %dx%d" % (a.out, len(frames), sum(times),
          os.path.getsize(a.out) // 1024, last.width, last.height))


if __name__ == "__main__":
    sys.exit(main())
