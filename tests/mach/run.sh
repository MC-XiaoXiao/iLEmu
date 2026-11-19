#!/usr/bin/env bash
set -euo pipefail
repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
out=${1:?usage: tests/mach/run.sh OUTPUT_DIRECTORY}
mkdir -p "$out"
cxx=${CXX:-c++}
flags=(-std=c++20 -O2 -UNDEBUG -pthread -I"$repo/src/mach/include" -I"$repo/src/foundation/include")
"$cxx" "${flags[@]}" "$repo/tests/mach/namespace.cpp" "$repo/src/mach/mach_namespace.cpp" -o "$out/mach-namespace-test"
"$out/mach-namespace-test"
"$cxx" "${flags[@]}" "$repo/tests/mach/routes.cpp" -o "$out/mach-routes-test"
"$out/mach-routes-test"
"$cxx" "${flags[@]}" "$repo/tests/mach/mqueue.cpp" -o "$out/mach-mqueue-test"
"$out/mach-mqueue-test"
"$cxx" "${flags[@]}" "$repo/tests/mach/ports.cpp" "$repo/src/mach/task_importance.cpp" -o "$out/mach-ports-test"
"$out/mach-ports-test"
