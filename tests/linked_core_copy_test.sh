#!/bin/sh
# tools/linked_core_copy.py on a small core: the core and its copy in one
# program must share nothing. Needs Emscripten in the environment (emcc,
# em-config) and node, so piccolo's web workflow runs it, not CTest.
#
#   tests/linked_core_copy_test.sh [folder for its files]

set -eu

here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$(mktemp -d)}
mkdir -p "$work"

# What a core has: plain and static variables, one that a constructor fills,
# an inline function with a static (a COMDAT group, which the linker merges
# by name), a table of its functions, and libc.
cat > "$work/inline.h" <<'CODE'
#pragma once
inline int inline_count()
{
    static int count = 0;
    return ++count;
}
CODE
cat > "$work/one.cpp" <<'CODE'
#include <cstdlib>
#include "inline.h"
struct Filled { int value; Filled() { value = std::abs(-40); } };
static Filled filled;
static int runs = 0;
int shared_between_files = 0;
int second_file(int add);
extern "C" int core_run(int add) { runs++; filled.value++; return second_file(add) + inline_count(); }
extern "C" int core_runs() { return runs * 1000 + filled.value; }
CODE
cat > "$work/two.cpp" <<'CODE'
#include "inline.h"
extern int shared_between_files;
static int add_one(int value) { return value + 1; }
static int (*volatile table[])(int) = {add_one};
int second_file(int add) { inline_count(); shared_between_files += add; return table[0](shared_between_files) * 100; }
CODE
cat > "$work/main.cpp" <<'CODE'
#include <cstdio>
extern "C" int core_run(int add);
extern "C" int core_runs();
extern "C" int console2_core_run(int add);
extern "C" int console2_core_runs();
static int failures = 0;
static void check(int got, int wanted, const char* what)
{
    if (got != wanted) { std::printf("FAIL %s: %d, not %d\n", what, got, wanted); failures++; }
}
int main()
{
    // Each run: (the sum so far + 1) * 100, plus the inline function's count (two calls a run).
    check(core_run(5), 602, "console 1, first run");
    check(core_run(5), 1104, "console 1, second run");
    check(console2_core_run(7), 802, "console 2, first run");
    check(core_run(5), 1606, "console 1, third run");
    check(core_runs(), 3043, "console 1's static and constructed variables");
    check(console2_core_runs(), 1041, "console 2's");
    if (failures == 0) { std::printf("linked core copy: all checks passed\n"); }
    return failures;
}
CODE

for file in one two main; do
    emcc -O2 -c "$work/$file.cpp" -o "$work/$file.o"
done
"$(em-config LLVM_ROOT)/wasm-ld" -r "$work/one.o" "$work/two.o" -o "$work/core.o"
python3 "$here/../tools/linked_core_copy.py" "$work/core.o" console2_ "$work/core2.o"
emcc "$work/main.o" "$work/one.o" "$work/two.o" "$work/core2.o" -o "$work/test.js"
node "$work/test.js"
