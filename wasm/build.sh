#!/usr/bin/env bash
# Builds the engine for the browser: site/src/engine/wasm/cadi.js (ES module) and cadi.wasm.
#
# Needs Emscripten (em++) and the Boost headers. Set BOOST_INCLUDE to the directory that
# contains boost/json.hpp if it is not in one of the usual places.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="$root/site/src/engine/wasm"
work="$root/build-wasm"

command -v em++ >/dev/null || { echo "em++ not found; install and activate Emscripten" >&2; exit 1; }

boost_include="${BOOST_INCLUDE:-}"
if [ -z "$boost_include" ]; then
  for dir in /opt/homebrew/include /usr/local/include /usr/include; do
    if [ -f "$dir/boost/json.hpp" ]; then boost_include="$dir"; break; fi
  done
fi
if [ ! -f "$boost_include/boost/json.hpp" ]; then
  echo "Boost headers not found; set BOOST_INCLUDE to the directory containing boost/json.hpp" >&2
  exit 1
fi

# Expose only the boost directory, not everything next to it (system headers would clash
# with Emscripten's).
mkdir -p "$work/boost-include" "$out"
ln -sfn "$boost_include/boost" "$work/boost-include/boost"
printf '*\n' > "$out/.gitignore"

# The page uses the engine without threads (Options::inline_background).
em++ -std=c++20 -Os -fexceptions -DNDEBUG -Wall -Wextra -Wno-unused-parameter \
  -I"$root" -isystem "$work/boost-include" \
  "$root"/lsm/*.cpp "$root/sim/sim_disk.cpp" "$root/wasm/boost_json.cpp" "$root/wasm/bindings.cpp" \
  -lembind \
  -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createCadi \
  -sENVIRONMENT=web,worker,node -sSINGLE_FILE=0 \
  -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=33554432 \
  -sDISABLE_EXCEPTION_CATCHING=0 -sFORCE_FILESYSTEM=1 \
  --closure 1 \
  -o "$out/cadi.js"

cat > "$out/cadi.d.ts" <<'DTS'
// Written by wasm/build.sh. The methods of the embind class are typed in ../index.ts.
export interface CadiModule {
  Engine: new () => unknown
}
export interface CadiModuleOptions {
  locateFile?: (path: string, prefix: string) => string
}
export default function createCadi(options?: CadiModuleOptions): Promise<CadiModule>
DTS

wasm_size=$(wc -c < "$out/cadi.wasm")
gz_size=$(gzip -9 -c "$out/cadi.wasm" | wc -c)
js_gz=$(gzip -9 -c "$out/cadi.js" | wc -c)
echo "cadi.wasm: $wasm_size bytes ($gz_size gzipped); cadi.js: $(wc -c < "$out/cadi.js") bytes ($js_gz gzipped)"
