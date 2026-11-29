#!/usr/bin/env bash
# Compile the Windows-only translation units on the build host, so a C++ error in
# the overlay is caught here instead of on the owner's machine.
#
# The owner builds with MSVC; this sandbox has no MSVC, and for a long time that
# meant the overlay was only checked by text lints - which is how a C2039
# (RenderEnt::weapon) and a C3861 (lambda block scope) reached a release build.
# zig ships clang with the MinGW headers, so `zig c++ -target x86_64-windows-gnu`
# parses windows.h and the GDI layer for real.
#
#   python3 -m venv /tmp/zigvenv && /tmp/zigvenv/bin/pip install ziglang
#   ZIG=/tmp/zigvenv/lib/python3.11/site-packages/ziglang/zig tools/check_overlay_compile.sh
#
# Zig is optional: without it the script says SKIPPED and exits 0, so the gate
# stays usable on a machine that only has a POSIX compiler.
set -u
cd "$(dirname "$0")/.." || exit 1
ZIG="${ZIG:-$(command -v zig || true)}"
if [ -z "$ZIG" ] && [ -x /tmp/zigvenv/lib/python3.11/site-packages/ziglang/zig ]; then
  ZIG=/tmp/zigvenv/lib/python3.11/site-packages/ziglang/zig
fi
if [ -z "$ZIG" ] || [ ! -x "$ZIG" ]; then
  echo "OVERLAY_COMPILE_SKIPPED (no zig; install ziglang or set ZIG)"
  exit 0
fi
fail=0
# The same build tag the CMake build injects, so "build=dev" never sneaks back.
TAG="$(git rev-parse --short HEAD 2>/dev/null || echo dev)-$(date -u +%Y%m%d)"
for unit in overlay_windows probe_windows main_windows driver_memory_windows; do
  if ! out=$("$ZIG" c++ -target x86_64-windows-gnu -std=c++20 -Wall -Wextra \
        -DNZL_BUILD_TAG="\"$TAG\"" \
        -c -o /tmp/nzl_check_$unit.o -I nzl/include -I nzl/client \
        "nzl/src/$unit.cpp" 2>&1); then
    echo "FAIL $unit.cpp"
    printf '%s\n' "$out" | grep -v 'unused during compilation' | head -40
    fail=1
  fi
done
for unit in sc_client; do
  if ! out=$("$ZIG" c++ -target x86_64-windows-gnu -std=c++20 -Wall -Wextra \
        -c -o /tmp/nzl_check_$unit.o -I nzl/include -I nzl/client \
        "nzl/client/$unit.cpp" 2>&1); then
    echo "FAIL $unit.cpp"
    printf '%s\n' "$out" | grep -v 'unused during compilation' | head -40
    fail=1
  fi
done
[ "$fail" -eq 0 ] && echo "OVERLAY_COMPILE_OK (overlay, probe, studio, driver memory, client)"
exit "$fail"
