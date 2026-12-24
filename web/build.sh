#!/bin/sh
# build.sh OUT_DIR: builds chora.wasm. Run it in the emsdk image that CI pins; the same source gives the same bytes there.
set -eu
src=$(cd "$(dirname "$0")/.." && pwd)
export EM_CACHE=/tmp/emcache
cp -r /emsdk/upstream/emscripten/cache "$EM_CACHE"
emcmake cmake -S "$src" -B /tmp/chora-web -DCMAKE_BUILD_TYPE=Release -DCHORA_BUILD_TESTS=OFF >/dev/null
cmake --build /tmp/chora-web --parallel 4 --target chora_web
cp /tmp/chora-web/chora.wasm "$1/chora.wasm"
wc -c "$1/chora.wasm"
