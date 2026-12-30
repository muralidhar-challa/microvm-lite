#!/usr/bin/env bash
# Builds the programs of a Rust crate as WebAssembly for the VM, like build.sh
# does for C.
#
#   bash native/build-rust.sh CRATE_DIR OUT_DIR PROGRAM...
#
# Needs Emscripten, and Rust with the wasm32-unknown-emscripten target. No
# threads and no std::process::Command: see native in the README.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
CRATE="$1"
OUT="$2"
shift 2
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
${EMCC:-emcc} -O3 -w -c "$HERE/shim.c" -o "$TMP/shim.o"

FLAGS=(-C panic=abort)
# What build.sh does with -fsanitize-coverage.
FLAGS+=(-C passes=sancov-module -C llvm-args=-sanitizer-coverage-level=1 -C llvm-args=-sanitizer-coverage-trace-pc)
# rustc asks for JavaScript to go with it, which isn't used. finish.sh checks
# for undefined symbols.
for a in "$TMP/shim.o" -sSTANDALONE_WASM -sEXPORTED_FUNCTIONS=__start -sERROR_ON_UNDEFINED_SYMBOLS=0 \
  -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=20971520 -sSTACK_SIZE=8388608; do FLAGS+=(-C "link-arg=$a"); done
TARGET_DIR="${CARGO_TARGET_DIR:-$CRATE/target}"
( cd "$CRATE" && RUSTFLAGS="${FLAGS[*]}" cargo build --release --locked --target wasm32-unknown-emscripten )
for p in "$@"; do
  cp "$TARGET_DIR/wasm32-unknown-emscripten/release/$p.wasm" "$OUT/$p.wasm"
  bash "$HERE/finish.sh" "$OUT/$p.wasm" &
done
for p in "$@"; do wait -n; done
