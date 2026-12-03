#!/usr/bin/env python3
"""Catch "member used but never declared" in the Windows-only overlay source.

The overlay needs GDI and MSVC, so the Linux sandbox cannot compile it - and the
owner's build then fails on something the local suites never see: C2039, a field
read from a struct that was never given that field (round 7: `e.weapon` while
`RenderEnt` had no `weapon`). This lint is the missing half of the compile check.

How it works, deliberately conservative:
  * structs declared in the file are parsed into a member set (multi-declarator
    lines such as `float hx = 0, hy = 0;` are split properly);
  * typed variables come from `Type name;` declarations and from range-for
    loops, whose body span is recorded so the same name can be a different type
    in another function;
  * a `name.field` access is only reported when the variable resolves to exactly
    one struct declared in this file and that struct lacks the field.

Anything ambiguous (a name used for two types, a Windows type such as RECT, a
container method) is skipped, so a green run means "no provable typo", and a red
one is a real build error.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TARGET = ROOT / "nzl" / "src" / "overlay_windows.cpp"

# Last resort when a container's declaration cannot be found: the snapshot
# vectors in Ctx, which are the only ones the renderer iterates.
CONTAINERS = {
    "render": "RenderEnt",
    "loot": "LootEnt",
    "cars": "CarEnt",
}

C_KEYWORDS = {
    "if", "for", "while", "switch", "return", "sizeof", "static_cast", "else",
    "reinterpret_cast", "const_cast", "decltype", "alignof", "new", "delete",
    "case", "do", "using", "typedef", "struct", "class", "enum", "throw",
}
# Names that appear on the left of `.` but are not variables of ours.
NOT_A_VARIABLE = {"std", "this", "g_ctx", "memcpy", "snprintf", "strlen", "std::"}


def strip_comments(text: str) -> str:
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in ('"', "'"):
            quote = c
            out.append(c)
            i += 1
            while i < n:
                out.append(text[i])
                if text[i] == "\\":
                    if i + 1 < n:
                        out.append(text[i + 1])
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                i += 1
            continue
        if text.startswith("//", i):
            while i < n and text[i] != "\n":
                i += 1
            continue
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def match_brace(text: str, open_index: int) -> int:
    depth = 0
    for i in range(open_index, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i
    return len(text) - 1


def struct_bodies(text: str) -> dict[str, str]:
    bodies: dict[str, str] = {}
    for match in re.finditer(r"\bstruct\s+([A-Z]\w*)\s*\{", text):
        start = match.end() - 1
        end = match_brace(text, start)
        bodies[match.group(1)] = text[start + 1 : end]
    return bodies


def split_top(text: str, sep: str) -> list[str]:
    parts, depth, current = [], 0, ""
    for ch in text:
        if ch in "(<[":
            depth += 1
        elif ch in ")>]":
            depth = max(0, depth - 1)
        if ch == sep and depth == 0:
            parts.append(current)
            current = ""
            continue
        current += ch
    parts.append(current)
    return parts


def declarator_name(part: str) -> str | None:
    part = part.strip()
    if not part:
        return None
    depth = 0
    for index, ch in enumerate(part):
        if ch in "(<[":
            depth += 1
        elif ch in ")>]":
            depth = max(0, depth - 1)
        elif ch == "=" and depth == 0:
            part = part[:index]
            break
        elif ch == "{" and depth == 0:
            part = part[:index]
            break
    if "(" in part or ")" in part:
        return None
    part = part.strip().rstrip(",;").strip()
    # Array declarators: `LootPath paths[kCount]` names the variable `paths`, not
    # `kCount`, so every trailing [...] group is dropped first.
    while part.endswith("]"):
        depth = 0
        for index in range(len(part) - 1, -1, -1):
            if part[index] == "]":
                depth += 1
            elif part[index] == "[":
                depth -= 1
                if depth == 0:
                    part = part[:index].strip()
                    break
        else:
            break
    words = re.findall(r"[A-Za-z_]\w*", part)
    if not words:
        return None
    name = words[-1]
    if name in C_KEYWORDS:
        return None
    return name


def members_of(body: str) -> set[str]:
    names: set[str] = set()
    depth = 0
    statement = ""
    for ch in body:
        if ch == "{":
            depth += 1
            if depth == 1:
                for part in split_top(statement, ","):
                    name = declarator_name(part)
                    if name:
                        names.add(name)
                statement = ""
            continue
        if ch == "}":
            depth = max(0, depth - 1)
            continue
        if depth == 0 and ch == ";":
            for part in split_top(statement, ","):
                name = declarator_name(part)
                if name:
                    names.add(name)
            statement = ""
            continue
        if depth == 0:
            statement += ch
    return names


def typed_declarations(text: str, known: set[str]) -> dict[str, set[str]]:
    """name -> set of types it is declared with, anywhere in the file."""
    found: dict[str, set[str]] = {}
    pattern = re.compile(
        r"\b([A-Z][\w:]*(?:\s*<[^;{}()]*>)?)\s*[*&\s]\s*([A-Za-z_]\w*)\s*[;=({]"
    )
    for match in pattern.finditer(text):
        type_name, name = match.group(1).strip(), match.group(2)
        if name in C_KEYWORDS:
            continue
        found.setdefault(name, set()).add(type_name)
    # `auto` hides the type from a lint, so a name declared with auto anywhere is
    # treated as ambiguous and skipped rather than guessed.
    for match in re.finditer(r"\bauto\s*&?\s*([A-Za-z_]\w*)\s*", text):
        found.setdefault(match.group(1), set()).add("<auto>")
    # Keep only names declared with a type this file defines, plus the "other
    # type" marker so a name reused for a Windows type stays ambiguous.
    for name, types in found.items():
        found[name] = {
            t for t in types
            if t == "<auto>" or t in known or t.startswith(("nzl::", "std::")) or t[0].isupper()
        }
    return found


def vector_elements(text: str, known: set[str]) -> dict[str, set[str]]:
    """name -> element types, from `std::vector<X> name` declarations."""
    found: dict[str, set[str]] = {}
    for match in re.finditer(r"std::vector<\s*([A-Z]\w*)\s*>\s*&?\s*([A-Za-z_]\w*)", text):
        element, name = match.group(1), match.group(2)
        if element in known:
            found.setdefault(name, set()).add(element)
    return found


def loop_scopes(text: str, known: set[str],
                elements: dict[str, set[str]]) -> list[tuple[int, int, dict[str, str]]]:
    """Range-for loops: (start, end, {variable: element type})."""
    scopes: list[tuple[int, int, dict[str, str]]] = []
    pattern = re.compile(
        r"for\s*\(\s*(?:const\s+)?auto\s*&?\s*([A-Za-z_]\w*)\s*:\s*([^;)]*)\)"
    )
    for match in pattern.finditer(text):
        variable = match.group(1)
        container = match.group(2).strip()
        last = re.findall(r"[A-Za-z_]\w*", container)
        if not last:
            continue
        candidates = elements.get(last[-1], set())
        # A bare local name (not `x.field`) is only trusted when the file agrees
        # on one element type for it.
        if len(candidates) != 1 and "." in container:
            fallback = CONTAINERS.get(last[-1])
            candidates = {fallback} if fallback else set()
        if len(candidates) != 1:
            continue
        element = next(iter(candidates))
        if element not in known:
            continue
        cursor = match.end()
        while cursor < len(text) and text[cursor] in " \t\r\n":
            cursor += 1
        if cursor < len(text) and text[cursor] == "{":
            end = match_brace(text, cursor)
        else:
            end = text.find(";", cursor)
            end = len(text) - 1 if end < 0 else end
        scopes.append((match.start(), end, {variable: element}))
    return scopes


def main() -> int:
    raw = TARGET.read_text(encoding="utf-8")
    text = strip_comments(raw)

    bodies = struct_bodies(text)
    members = {name: members_of(body) for name, body in bodies.items()}
    known = set(bodies)

    declarations = typed_declarations(text, known)
    scopes = loop_scopes(text, known, vector_elements(text, known))

    problems: list[str] = []
    checked = 0
    for match in re.finditer(r"(?<![\w.>])([A-Za-z_]\w*)\.([A-Za-z_]\w*)", text):
        variable, field = match.group(1), match.group(2)
        if variable in NOT_A_VARIABLE:
            continue
        position = match.start()
        inside = [s for s in scopes if s[0] <= position <= s[1] and variable in s[2]]
        if inside:
            # Innermost loop wins; a name reused for two element types is skipped.
            inside.sort(key=lambda s: s[1] - s[0])
            type_name = inside[0][2][variable]
            candidates = {type_name}
        else:
            candidates = {t for t in declarations.get(variable, set()) if t in known}
            if len(candidates) != 1:
                continue
            # Skip names that are also declared with a type outside this file.
            if len(declarations.get(variable, set())) != 1:
                continue
        type_name = next(iter(candidates))
        if field in members[type_name]:
            continue
        if field in {"size", "empty", "clear", "begin", "end", "data", "push_back",
                     "reserve", "resize", "c_str", "length", "substr", "find",
                     "append", "insert", "erase", "pop_back", "front", "back", "at",
                     "valid", "is_null"}:
            continue
        checked += 1
        line = text.count("\n", 0, position) + 1
        problems.append(f"{TARGET.name}:{line}: {variable}.{field} - "
                        f"{type_name} has no member '{field}'")

    if problems:
        for problem in sorted(set(problems)):
            print("FAIL " + problem)
        return 1
    total = sum(len(fields) for fields in members.values())
    print(f"OVERLAY_MEMBERS_OK ({len(members)} structs, {total} members, "
          f"{len(scopes)} loop scopes, {checked} suspicious accesses)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
