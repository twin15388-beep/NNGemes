#!/usr/bin/env python3
"""Check that every menu row is wired to the state it claims to control.

The overlay's menu is a table of `MenuOption` rows dispatched by `OptionId`, and
the three paths that make a row work are separate switches:
`option_value` (Toggle reads its state), `option_number` (Slider) and
`activate_option` (what a click does). Nothing ties them together, so a row can
be added or a case forgotten and the menu still compiles - the switch simply
never reflects the state.

That is not hypothetical: `Only visible targets` was toggled by
`activate_option` but never read by `option_value`, so it looked permanently off
however often the owner clicked it ("only visible не включается").

This lint reads the tables and the switches out of the source and reports:
  * a Toggle whose id is not read by `option_value`;
  * a Slider whose id is not read by `option_number`;
  * a Cycle whose id is not handled by `cycle_option`;
  * an Action whose id is not handled by `activate_option`;
  * an id used in a table but missing from `enum class OptionId`;
  * an id in the enum that no table uses (dead row, only reported as a note).
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TARGET = ROOT / "nzl" / "src" / "overlay_windows.cpp"


def switch_ids(source: str, signature: str) -> set[str]:
    start = source.index(signature)
    open_brace = source.index("{", start)
    depth = 0
    for index in range(open_brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return set(re.findall(r"OptionId::(\w+)", source[open_brace:index]))
    return set()


def main() -> int:
    source = TARGET.read_text(encoding="utf-8")

    enum_body = re.search(r"enum class OptionId \{(.*?)\};", source, re.S).group(1)
    enum_ids = {x.strip() for x in re.sub(r"\s+", " ", enum_body).split(",") if x.strip()}

    rows = re.findall(
        r"\{OptionId::(\w+),\s*\"[^\"]*\",\s*OptionKind::(\w+)", source)
    if not rows:
        print("FAIL no menu rows parsed - the table format changed")
        return 1

    toggles = {i for i, kind in rows if kind == "Toggle"}
    sliders = {i for i, kind in rows if kind == "Slider"}
    cycles = {i for i, kind in rows if kind == "Cycle"}
    actions = {i for i, kind in rows if kind == "Action"}

    read_values = switch_ids(source, "static bool option_value(")
    read_numbers = switch_ids(source, "static float option_number(")
    cycled = switch_ids(source, "static void cycle_option(")
    activated = switch_ids(source, "static void activate_option(")

    problems: list[str] = []
    unknown = sorted((toggles | sliders | cycles | actions) - enum_ids)
    for name in unknown:
        problems.append(f"menu row uses OptionId::{name}, which the enum does not declare")
    for name in sorted(toggles - read_values):
        problems.append(f"Toggle {name} is never read by option_value - the switch cannot show its state")
    for name in sorted(sliders - read_numbers):
        problems.append(f"Slider {name} is never read by option_number")
    for name in sorted(cycles - cycled):
        problems.append(f"Cycle {name} is never handled by cycle_option")
    for name in sorted(actions - activated):
        problems.append(f"Action {name} is never handled by activate_option")
    for name in sorted(toggles - activated):
        problems.append(f"Toggle {name} cannot be clicked: activate_option has no case for it")

    if problems:
        for problem in problems:
            print("FAIL " + problem)
        return 1

    unused = sorted(enum_ids - set(i for i, _ in rows))
    note = f"; unused in tables: {', '.join(unused)}" if unused else ""
    print(f"OVERLAY_OPTIONS_OK ({len(rows)} rows: {len(toggles)} toggle, {len(sliders)} slider, "
          f"{len(cycles)} cycle, {len(actions)} action{note})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
