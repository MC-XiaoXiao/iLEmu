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
"$cxx" "${flags[@]}" "$repo/tests/mach/receive_wait.cpp" -o "$out/mach-receive-queue-test"
"$out/mach-receive-queue-test"
