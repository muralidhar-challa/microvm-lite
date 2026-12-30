#!/usr/bin/env bash
# Builds a C program as WebAssembly for the VM (see blink/mvl_native.h).
#
#   bash native/build.sh OUT.wasm [compiler arguments and sources]
#
# Needs Emscripten: emcc, and the wasm-opt that comes with it.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$1"
shift
EMCC="${EMCC:-emcc}"
WASM_OPT="${WASM_OPT:-$(dirname "$(readlink -f "$(command -v emcc)")")/../bin/wasm-opt}"

# trace-pc: a call at the start of every function, which is what lets a program
# be paused and stopped while it computes. See __sanitizer_cov_trace_pc().
$EMCC -O3 -flto -fsanitize-coverage=func,trace-pc "$@" "$HERE/shim.c" -o "$OUT" \
  -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=20971520 \
  -sSTACK_SIZE=8388608 -sSUPPORT_LONGJMP=wasm -sERROR_ON_UNDEFINED_SYMBOLS=1

# The stack is as large as on linux. Memory nobody touches costs nothing.
#
# Asyncify, by itself: the JavaScript that belongs to it is in mvl_native.js.
# Everything else it asks for has to be in shim.c. Without that it could not start.
node -e '
  const other = WebAssembly.Module.imports(new WebAssembly.Module(require("fs").readFileSync(process.argv[1])))
    .filter((i) => i.module !== "vm").map((i) => i.name);
  if (other.length) { console.error("not in shim.c: " + other.join(" ")); process.exit(1); }' "$OUT"

"$WASM_OPT" "$OUT" -o "$OUT" -O3 --asyncify \
  --enable-bulk-memory --enable-sign-ext --enable-mutable-globals \
  --enable-nontrapping-float-to-int --enable-exception-handling \
  --pass-arg=asyncify-imports@vm.sys,vm.tick
