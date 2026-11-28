#!/usr/bin/env python3
"""Windows-vs-Linux type trap in the GDI sources.

`nzl_overlay.exe` cannot be compiled in the Linux sandbox, so the only feedback
loop is the owner's `NZL.bat build`. On Linux `LONG` is `int`, so
`std::max(rect.right - rect.left, 1)` picks `std::max<int>` and builds; on
Windows `LONG` is `long`, the two arguments have different types and MSVC stops
with C2672 + C2737 - which is exactly what happened on 2026-11-28.

This lint looks for `std::max` / `std::min` / `std::clamp` where a `RECT`
member (LONG) is mixed with a bare integer literal and no cast, i.e. the calls
that only compile on one of the two platforms.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TARGETS = [
    os.path.join(ROOT, "nzl", "src", "overlay_windows.cpp"),
    os.path.join(ROOT, "nzl", "src", "probe_windows.cpp"),
]
RECT_MEMBER = re.compile(r"\.(?:left|right|top|bottom)\b")
CALL = re.compile(r"std::(max|min|clamp)\s*\(")
INT_LITERAL = re.compile(r"^[-+]?\d+[uUlL]*$")


def split_args(text):
    """Split the argument list that starts right after the opening bracket."""
    args, depth, current, quote = [], 0, "", None
    for ch in text:
        if quote:
            current += ch
            if ch == quote:
                quote = None
            continue
        if ch in "\"'":
            quote = ch
            current += ch
            continue
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                args.append(current)
                return args, text.index(ch) + 1 if ch in text else 0
            depth -= 1
        if ch == "," and depth == 0:
            args.append(current)
            current = ""
            continue
        current += ch
    args.append(current)
    return args, len(text)


def check_line(path, number, line):
    problems = []
    for match in CALL.finditer(line):
        tail = line[match.end():]
        args, _ = split_args(tail)
        args = [a.strip() for a in args if a.strip()]
        if len(args) < 2:
            continue
        has_rect = any(RECT_MEMBER.search(a) for a in args)
        if not has_rect:
            continue
        if any("static_cast" in a for a in args):
            continue
        bare = [a for a in args if INT_LITERAL.match(a)]
        if bare:
            problems.append(
                "%s:%d: std::%s mixes a RECT member (LONG) with the literal %s - "
                "MSVC cannot deduce the type, add static_cast<int>"
                % (path, number, match.group(1), bare[0]))
    return problems


def check(path):
    problems = []
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for number, line in enumerate(handle, 1):
            if "std::" not in line:
                continue
            problems.extend(check_line(path, number, line.rstrip("\n")))
    return problems


def main():
    problems = []
    for path in TARGETS:
        try:
            problems.extend(check(path))
        except FileNotFoundError:
            problems.append("%s: missing" % path)
    for problem in problems:
        print("[WIN_TYPES] " + problem)
    if problems:
        return 1
    print("WIN_TYPES_OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
