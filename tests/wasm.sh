#!/bin/sh
# wasm.sh BUILD_DIR: builds the core for WASM32 and runs its tests under Node. Needs Emscripten.
set -eu
src=$(cd "$(dirname "$0")/.." && pwd)
emcmake cmake -S "$src" -B "$1" -DCMAKE_BUILD_TYPE=Release
cmake --build "$1" --parallel 4 --target chora_tests
ctest --test-dir "$1" --output-on-failure
