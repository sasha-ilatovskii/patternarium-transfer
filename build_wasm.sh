#!/bin/bash
# Build po32_transfer as WebAssembly for the web UI.
#
# Prerequisites — install Emscripten once:
#   brew install emscripten
# Or via emsdk:
#   git clone https://github.com/emscripten-core/emsdk.git ~/emsdk
#   ~/emsdk/emsdk install latest && ~/emsdk/emsdk activate latest
#   source ~/emsdk/emsdk_env.sh

set -e

if [ -z "${LIBPO32_DIR}" ]; then
  echo "error: LIBPO32_DIR is not set. Example: LIBPO32_DIR=/path/to/libpo32/core ./build_wasm.sh" >&2
  exit 1
fi
LIBPO32="${LIBPO32_DIR}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

emcc \
  "$LIBPO32/src/po32.c" \
  "$LIBPO32/src/po32_patch_import.c" \
  "$LIBPO32/src/po32_synth.c" \
  "$SCRIPT_DIR/main.c" \
  -I"$LIBPO32/include" \
  -I"$LIBPO32/src" \
  -O2 -lm \
  -s WASM=1 \
  -s EXPORTED_FUNCTIONS='["_po32_generate","_po32_get_sample_count","_po32_get_sample_rate","_po32_free_samples","_malloc","_free"]' \
  -s EXPORTED_RUNTIME_METHODS='["ccall","cwrap","HEAPF32"]' \
  -s ALLOW_MEMORY_GROWTH=1 \
  -s MODULARIZE=1 \
  -s EXPORT_NAME=Po32Module \
  -s NO_EXIT_RUNTIME=1 \
  -o "$SCRIPT_DIR/web/po32_transfer.js"

echo "Built: web/po32_transfer.js + web/po32_transfer.wasm"
echo ""
echo "Serve the web/ directory — e.g.:"
echo "  npx serve web/"
echo "  python3 -m http.server 8080 --directory web/"
