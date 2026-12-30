#!/usr/bin/env bash
# Builds a C program as WebAssembly for the VM (see blink/mvl_native.h).
#
#   bash native/build.sh OUT.wasm [compiler arguments and sources]
#
# Needs Emscripten: emcc, and the wasm-opt that comes with it (finish.sh).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$1"
shift
EMCC="${EMCC:-emcc}"

# trace-pc: a call at the start of every function, which is what lets a program
# be paused and stopped while it computes. See __sanitizer_cov_trace_pc().
# The stack is as large as on linux. Memory nobody touches costs nothing.
$EMCC -O3 -flto -fsanitize-coverage=func,trace-pc "$@" "$HERE/shim.c" -o "$OUT" \
  -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=20971520 \
  -sSTACK_SIZE=8388608 -sSUPPORT_LONGJMP=wasm -sERROR_ON_UNDEFINED_SYMBOLS=1

bash "$HERE/finish.sh" "$OUT"
