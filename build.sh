#!/bin/bash
# Build script for Emscripten (run inside the project folder).
# Requires emscripten (emcc) in PATH — install via: https://emscripten.org/docs/getting_started/downloads.html

emcc lsm_wasm.cpp -o lsm.js \
  -sEXPORTED_FUNCTIONS=_put,_get,_del,_flush_table,_compact_table,_get_stats,_get_memtable_size,_get_sstable_count,_set_memtable_threshold,_recover_wal \
  -sEXPORTED_RUNTIME_METHODS=ccall,cwrap \
  -sALLOW_MEMORY_GROWTH=1 \
  -O2

echo "Build complete. Serve lsm.js + lsm.wasm + lsm2_wasm_connected.html via: python3 server.py"
