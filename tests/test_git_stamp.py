#!/usr/bin/env python3
"""The commit a dump names (nd100_dump.c, VERS block) comes from cmake/git_stamp.cmake at build time.

1. In a scratch git repository: the stamp names the commit HEAD is at, and after a new commit it
   names the new one (a name taken when CMake was run stayed at the first commit: sintranx m32 named
   nd100x 4c60d59-dirty from a binary built at 3ee6d32).
2. A changed tracked file gives -dirty.
3. This build's own stamp (BUILT_STAMP) names the commit the source folder is at now.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

CMAKE = os.environ["CMAKE_EXE"]
SCRIPT = os.environ["STAMP_SCRIPT"]
FAILS = 0


def check(ok, what):
    global FAILS
    print(("PASS: " if ok else "FAIL: ") + what)
    if not ok:
        FAILS += 1


def git(repo, *args):
    return subprocess.run(["git", "-C", repo] + list(args), check=True, capture_output=True,
                          text=True).stdout.strip()


def describe_in(header):
    with open(header, encoding="utf-8") as f:
        m = re.search(r'#define ND100X_GIT_DESCRIBE "([^"]*)"', f.read())
    return m.group(1) if m else None


def stamp(repo, out):
    subprocess.run([CMAKE, "-DOUT=" + out, "-DSRC_DIR=" + repo, "-DVERSION=0.0.0", "-P", SCRIPT],
                   check=True, capture_output=True)
    return describe_in(out)


work = tempfile.mkdtemp(prefix="nd100x-stamp-")
try:
    repo = os.path.join(work, "repo")
    os.mkdir(repo)
    git(repo, "init", "-q")
    git(repo, "config", "user.email", "test@example.invalid")
    git(repo, "config", "user.name", "test")
    with open(os.path.join(repo, "a.txt"), "w") as f:
        f.write("1\n")
    git(repo, "add", "a.txt")
    git(repo, "commit", "-q", "-m", "one")
    first = git(repo, "rev-parse", "--short", "HEAD")
    out = os.path.join(work, "nd100x_version.h")
    name1 = stamp(repo, out)
    check(name1 == first, "the stamp names the commit HEAD is at (%s, got %s)" % (first, name1))

    with open(os.path.join(repo, "a.txt"), "w") as f:
        f.write("2\n")
    git(repo, "commit", "-q", "-am", "two")
    second = git(repo, "rev-parse", "--short", "HEAD")
    name2 = stamp(repo, out)
    check(name2 == second and name2 != name1,
          "after a new commit the stamp names it (%s, got %s; before %s)" % (second, name2, name1))

    with open(os.path.join(repo, "a.txt"), "w") as f:
        f.write("3\n")
    name3 = stamp(repo, out)
    check(name3 == second + "-dirty", "a changed tracked file gives -dirty (got %s)" % name3)
finally:
    shutil.rmtree(work)

built = os.environ.get("BUILT_STAMP", "")
if os.path.exists(built):
    now = subprocess.run(["git", "-C", os.environ["SRC_DIR"], "describe", "--always", "--dirty"],
                         capture_output=True, text=True).stdout.strip()
    got = describe_in(built)
    check(got == now, "this build's dump stamp names the source folder's commit now (%s, got %s)" % (now, got))
else:
    check(False, "this build's dump stamp exists (%s)" % built)

sys.exit(1 if FAILS else 0)
