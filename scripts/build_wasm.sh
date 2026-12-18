#!/usr/bin/env bash
# Build web/lab.wasm with wasi-sdk (https://github.com/WebAssembly/wasi-sdk).
#   WASI_SDK=/opt/wasi-sdk scripts/build_wasm.sh
set -euo pipefail
cd "$(dirname "$0")/.."
WASI_SDK=${WASI_SDK:-/opt/wasi-sdk}
CXX="$WASI_SDK/bin/clang++"
SRC=(
  src/api/wasm_exports.cpp src/api/session.cpp
  src/lab/lab.cpp src/lab/verify.cpp src/lab/scenarios.cpp
  third_party/kestrel/kestrel/engine/order_book.cpp
  third_party/kestrel/kestrel/engine/exchange.cpp
  third_party/kestrel/kestrel/raft/node.cpp
)
"$CXX" --target=wasm32-wasip1 --sysroot="$WASI_SDK/share/wasi-sysroot" \
  -std=c++20 -O2 -DNDEBUG -fno-exceptions \
  -Isrc -Ithird_party/kestrel -Ithird_party \
  -mexec-model=reactor -Wl,--strip-debug -Wl,-z,stack-size=1048576 \
  "${SRC[@]}" -o web/lab.wasm
ls -l web/lab.wasm
