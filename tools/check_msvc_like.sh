#!/usr/bin/env bash
# MSVC-only build errors, caught on the Linux host.
#
# WHY: round 25 shipped `char upper[strlen(kOldSha) + 1];` in
# nzl/tests/test_build_key.cpp. gcc accepts it (and even folds strlen into a
# constant, so -Wvla stays silent), the Linux ctest suite stayed green - and the
# owner's MSVC build stopped on it:
#
#   test_build_key.cpp(69,30): error C2131: выражение не определяется константой
#
# The host suites are the only feedback loop before his machine, so the
# compiler that is available here must be asked the question MSVC asks. Clang
# (shipped inside zig, which tools/check_overlay_compile.sh already uses) says
# exactly the right thing:
#
#   warning: variable length arrays in C++ are a Clang extension [-Wvla-cxx-extension]
#   note: non-constexpr function 'strlen' cannot be used in a constant expression
#
# so every test TU and every portable header is compiled here with that warning
# promoted to an error. This does not replace MSVC; it removes one class of
# "green here, red there".
#
#   ZIG=/path/to/zig tools/check_msvc_like.sh
#
# Zig is optional: without it the script says SKIPPED and exits 0, so the gate
# stays usable on a machine that only has a POSIX compiler.
set -u
cd "$(dirname "$0")/.." || exit 1

ZIG="${ZIG:-$(command -v zig || true)}"
if [ -z "$ZIG" ] && [ -x /tmp/zigvenv/lib/python3.11/site-packages/ziglang/zig ]; then
  ZIG=/tmp/zigvenv/lib/python3.11/site-packages/ziglang/zig
fi
if [ -z "$ZIG" ] && python3 -c "import ziglang" 2>/dev/null; then
  ZIG="$(python3 -c 'import ziglang,os;print(os.path.join(os.path.dirname(ziglang.__file__),"zig"))')"
fi
if [ -z "$ZIG" ] || [ ! -x "$ZIG" ]; then
  echo "MSVC_LIKE_SKIPPED (no zig/clang; install ziglang or set ZIG)"
  exit 0
fi

# -Wvla-cxx-extension is the one that matters: MSVC's C2131. The rest are cheap
# and are the mistakes that have actually reached the owner's build before.
# -c -o: zig cannot write its own object for -fsyntax-only in some sandboxes,
# and a cache failure must not read as a compiler error.
# -Wshadow is MSVC's C4456: a local declaration hiding another one. On the
# owner's build 2026-12-02 that warning appeared in test_pipeline.cpp; with
# /W4 plus warnings-as-errors it becomes a build stop, so it is caught here.
FLAGS="-std=c++20 -c -o /tmp/nzl_msvclike.o -Werror=vla-cxx-extension -Werror=return-type -Wshadow -Werror=shadow"
fail=0
n=0

for unit in nzl/tests/*.cpp; do
  n=$((n + 1))
  # Every test TU includes only the portable headers; no Windows SDK here.
  if ! out=$("$ZIG" c++ $FLAGS -I nzl/include -I nzl/client "$unit" 2>&1); then
    echo "FAIL $unit"
    printf '%s\n' "$out" | grep -v 'unused during compilation' | head -30
    fail=1
  fi
done

# The portable headers are included by BOTH the host tests and the Windows
# translation units, so a mistake there is the same class of bug. Compiling the
# tests above already pulls in na_*.h, game_profile.h and chain.h; this loop
# catches a header that no test includes yet.
for header in nzl/include/nzl/na_*.h nzl/include/nzl/nzl_version.h; do
  [ -f "$header" ] || continue
  n=$((n + 1))
  printf '#include "%s"\nint main() { return 0; }\n' "${header#nzl/include/}" > /tmp/nzl_hdr_probe.cpp
  if ! out=$("$ZIG" c++ $FLAGS -I nzl/include /tmp/nzl_hdr_probe.cpp 2>&1); then
    echo "FAIL $header (standalone include)"
    printf '%s\n' "$out" | grep -v 'unused during compilation' | head -20
    fail=1
  fi
done

if [ "$fail" -eq 0 ]; then
  echo "MSVC_LIKE_OK ($n translation units; VLA and shadowing as errors)"
fi
exit "$fail"
