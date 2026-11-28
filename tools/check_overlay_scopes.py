#!/usr/bin/env python3
"""Catch a block pasted into a place that cannot see the names it uses.

The overlay is Windows-only, so a wrong paste is only found by MSVC on the
owner's machine, and that already cost two build cycles:

  * round 7 - `e.weapon` with no field in `RenderEnt` (C2039); covered by
    tools/check_overlay_members.py;
  * round 8 - the radar blips for houses pasted into the car ESP block, where
    `plot()`, `cx`, `cy` and `radius` live in a sibling block
    (C3861 / C2065).

This lint covers the second case, deliberately narrowly. It is not a compiler:
it checks only the one declaration form whose block can be found exactly with
brace matching and whose name cannot also be declared with a type - a lambda:

  * `auto plot = [&](float x, float z, float& px, float& py) { ... };` - every
    use of `plot` must stay inside the block that declares it (the brace pair
    around the declaration).

A name that is also declared any other way anywhere in the file is skipped, and
so is a name declared as a lambda more than once, because brace matching alone
cannot tell those apart. That leaves exactly the reachable bug: a block pasted
into a sibling block, out of reach of the lambda it calls.

Checked against the real regression: on the commit that failed the owner's build
(73a9936) this reports `overlay_windows.cpp:2788: 'plot' ... used outside its
block`, which is the C3861 MSVC printed; on the fixed file it is silent.

Usage: check_overlay_scopes.py [path]   (default: the overlay source)
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_TARGET = ROOT / "nzl" / "src" / "overlay_windows.cpp"


def strip_noise(text: str) -> str:
    """Blank out comments and literals, keeping every offset and line intact."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
            continue
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            out.append("".join("\n" if ch == "\n" else " " for ch in text[i:end]))
            i = end
            continue
        if c in ('"', "'"):
            quote = c
            out.append(" ")
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    out.append(" ")
                    out.append(" ")
                    i += 2
                    continue
                if text[i] == quote:
                    out.append(" ")
                    i += 1
                    break
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def brace_spans(text: str) -> list[tuple[int, int]]:
    spans: list[tuple[int, int]] = []
    stack: list[int] = []
    for index, ch in enumerate(text):
        if ch == "{":
            stack.append(index)
        elif ch == "}" and stack:
            spans.append((stack.pop(), index))
    return spans


def enclosing_span(spans, position: int):
    """Smallest brace pair that contains position."""
    best = None
    for open_pos, close_pos in spans:
        if open_pos < position < close_pos:
            if best is None or (close_pos - open_pos) < (best[1] - best[0]):
                best = (open_pos, close_pos)
    return best


def body_span_after(spans, position: int):
    """The brace pair that opens at or after position (a loop body)."""
    candidates = [s for s in spans if s[0] >= position]
    return min(candidates, key=lambda s: s[0]) if candidates else None


def check(text: str, name: str) -> list[str]:
    spans = brace_spans(text)
    problems: list[str] = []

    # (variable, block start, block end)
    guards: list[tuple[str, int, int, str]] = []

    for match in re.finditer(r"\bauto\s*&?\s*([A-Za-z_]\w*)\s*=\s*\[", text):
        span = enclosing_span(spans, match.start())
        if not span:
            continue
        guards.append((match.group(1), span[0], span[1], "lambda"))

    # A name declared as something else as well (a plain local, a parameter, a
    # member) cannot be judged from brace matching alone, so it is left alone.
    other_declared = set()
    for match in re.finditer(
        r"\b(?:const\s+)?(?:int|float|double|bool|size_t|char|uint\d+_t|int\d+_t|long|auto|"
        r"std::\w+(?:<[^<>]*>)?|[A-Z]\w+(?:::\w+)*)\s*[&*]*\s*([A-Za-z_]\w*)\s*[=;(\[{,]",
        text,
    ):
        # `auto plot = [&](...)` is a lambda guard, not a plain declaration.
        tail = text[match.end():].lstrip()
        if tail.startswith("["):
            continue
        other_declared.add(match.group(1))

    by_name: dict[str, list[tuple[int, int, str]]] = {}
    for variable, block_start, block_end, kind in guards:
        by_name.setdefault(variable, []).append((block_start, block_end, kind))

    for variable, spans_for_name in sorted(by_name.items()):
        if variable in other_declared:
            continue
        # A name declared in two loops or lambdas cannot be judged by braces
        # alone (a use may belong to the other declaration), so only names with a
        # single declaration are checked. That is the case the lint exists for:
        # a block pasted where its own lambda is not visible.
        if len(spans_for_name) != 1:
            continue
        for use in re.finditer(r"(?<![\w.>:])" + re.escape(variable) + r"\b", text):
            position = use.start()
            if any(start <= position <= end for start, end, _ in spans_for_name):
                continue
            after = text[use.end():use.end() + 2]
            if after == "::":
                continue
            before = text[max(0, position - 2):position]
            if before.endswith(".") or before.endswith("->") or before.endswith("::"):
                continue
            line = text.count("\n", 0, position) + 1
            decl_line = text.count("\n", 0, spans_for_name[0][0]) + 1
            problems.append(
                f"{name}:{line}: '{variable}' (declared at line {decl_line}) "
                f"is used outside its block")
    return problems


def main() -> int:
    target = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_TARGET
    raw = target.read_text(encoding="utf-8")
    problems = check(strip_noise(raw), target.name)
    if problems:
        for problem in sorted(set(problems)):
            print("FAIL " + problem)
        return 1
    print(f"OVERLAY_SCOPES_OK ({target.name})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
