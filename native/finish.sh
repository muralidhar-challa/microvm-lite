#!/usr/bin/env bash
# Last step of both build.sh and build-rust.sh: bash native/finish.sh X.wasm
# Checks that it can start, and makes it able to wait.
set -euo pipefail
OUT="$1"
WASM_OPT="${WASM_OPT:-$(dirname "$(readlink -f "$(command -v emcc)")")/../bin/wasm-opt}"

# Everything else it asks for has to be in shim.c. Without that it could not start.
node -e '
  const other = WebAssembly.Module.imports(new WebAssembly.Module(require("fs").readFileSync(process.argv[1])))
    .filter((i) => i.module !== "vm").map((i) => i.name);
  if (other.length) { console.error("not in shim.c: " + other.join(" ")); process.exit(1); }' "$OUT"

# Asyncify, by itself: the JavaScript that belongs to it is in mvl_native.js.
"$WASM_OPT" "$OUT" -o "$OUT" -O3 --asyncify \
  --enable-bulk-memory --enable-sign-ext --enable-mutable-globals \
  --enable-nontrapping-float-to-int --enable-exception-handling \
  --pass-arg=asyncify-imports@vm.sys,vm.tick
