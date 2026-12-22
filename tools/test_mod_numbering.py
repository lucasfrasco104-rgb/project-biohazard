#!/usr/bin/env python3
"""Equivalent-logic test for ModManager patch numbering/registry.

There is no JDK on this host, so tools/TestModManager.java cannot
run here (CI / a JDK host proves the Java itself). This script
re-implements the same rules from the spec and checks the same
cases, so the numbering contract is still exercised locally.
It does NOT prove the Java compiles or behaves identically.
"""
import re
import sys

PREFIX = "re_chunk_000.pak.patch_"
SUFFIX = ".pak"
MIN_PATCH, MAX_PATCH = 2, 999


def parse_patch_number(name):
    if name is None:
        return -1
    n = name.lower()
    if not n.startswith(PREFIX) or not n.endswith(SUFFIX):
        return -1
    digits = n[len(PREFIX):-len(SUFFIX)]
    if not digits or len(digits) > 3 or not digits.isdigit():
        return -1
    return int(digits)


def next_patch_number(names):
    mx = max([parse_patch_number(n) for n in names] + [0])
    nxt = max(MIN_PATCH, mx + 1)
    return -1 if nxt > MAX_PATCH else nxt


def patch_file_name(n):
    return f"{PREFIX}{n:03d}{SUFFIX}"


def parse_registry(text):
    out, seen = [], set()
    for line in text.split("\n"):
        f = line.strip().split("\t", 3)
        if len(f) < 4:
            continue
        patch = f[0].strip()
        if parse_patch_number(patch) < 0:
            continue
        if patch.lower() in seen:
            continue
        try:
            size, date = int(f[1]), int(f[2])
        except ValueError:
            continue
        if size < 0:
            continue
        seen.add(patch.lower())  # only once the line is valid
        out.append((patch, size, date, f[3]))
    return out


failures = 0


def check(name, actual, expected):
    global failures
    ok = actual == expected
    print(("PASS " if ok else "FAIL ") + name
          + ("" if ok else f" expected=<{expected}> actual=<{actual}>"))
    if not ok:
        failures += 1


check("parse 001", parse_patch_number("re_chunk_000.pak.patch_001.pak"), 1)
check("parse case", parse_patch_number("RE_CHUNK_000.PAK.PATCH_007.PAK"), 7)
check("parse base", parse_patch_number("re_chunk_000.pak"), -1)
check("parse 4 digits",
      parse_patch_number("re_chunk_000.pak.patch_1000.pak"), -1)
check("next empty is 002", next_patch_number([]), 2)
check("next after 001", next_patch_number(
    ["re_chunk_000.pak", "re_chunk_000.pak.patch_001.pak"]), 2)
check("next after 002+005", next_patch_number([
    "re_chunk_000.pak.patch_002.pak",
    "re_chunk_000.pak.patch_005.pak", "other.pak"]), 6)
check("next full", next_patch_number(
    ["re_chunk_000.pak.patch_999.pak"]), -1)
check("name 2", patch_file_name(2), "re_chunk_000.pak.patch_002.pak")
check("invalid first line does not block valid dup", len(parse_registry(
    "re_chunk_000.pak.patch_002.pak\tNaN\t99\tbad.pak\n"
    "re_chunk_000.pak.patch_002.pak\t7\t99\tgood.pak\n")), 1)
check("registry parse keeps 1", len(parse_registry(
    "re_chunk_000.pak.patch_002.pak\t7\t99\tcool mod.pak\n"
    "evil.txt\t1\t1\tnope\ngarbage line\n"
    "re_chunk_000.pak.patch_002.pak\t7\t99\tdup.pak\n")), 1)

# The Java constants must match this contract.
src = open("android/app/src/main/java/ch/plum/re7recomp/ModManager.java").read()
check("java MIN_PATCH", bool(re.search(r"MIN_PATCH = 2;", src)), True)
check("java MAX_PATCH", bool(re.search(r"MAX_PATCH = 999;", src)), True)
check("java prefix", PREFIX in src, True)

if failures:
    print(f"{failures} FAILURES")
    sys.exit(1)
print("ALL OK")
