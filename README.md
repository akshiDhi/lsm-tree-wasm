# LSM Tree — WASM

## What this is

A Log-Structured Merge (LSM) tree key-value store implemented in C++ and compiled to WebAssembly (WASM) via Emscripten. The engine runs entirely in the browser with an interactive visualizer.

## Architecture

```
┌─────────────┐
│  Browser UI │  HTML / Vanilla JS
└──────┬──────┘
       │ cwrap calls
┌──────▼──────┐
│  WASM Engine│  lsm_wasm.cpp → lsm.js + lsm.wasm
└─────────────┘
```

### C++ Engine (`lsm_wasm.cpp`)
- **Memtable** — in-memory write buffer (`std::vector`, sorted before flush)
- **SSTable flush** — sorted key-value files written to Emscripten virtual FS
- **Bloom filter** — 2-hash filter per SSTable to skip unnecessary disk reads
- **Sparse index** — min/max key per SSTable for range-reject before opening a file
- **Tombstone deletes** — `del()` writes a `__DEL__` sentinel; compaction purges them
- **Write-Ahead Log (WAL)** — every `put`/`del` appended to `wal.log`; recovered via `recover_wal()`
- **Leveled compaction** — merges all SSTables, drops tombstones, produces one sorted file
- **Configurable threshold** — `set_memtable_threshold(n)` exposed via WASM

### Exposed WASM API
| Function | Description |
|---|---|
| `put(key, value)` | Insert / update a key |
| `get(key)` | Lookup — memtable → SSTables newest-first |
| `del(key)` | Write tombstone marker |
| `flush_table()` | Force memtable → SSTable |
| `compact_table()` | Merge all SSTables, purge tombstones |
| `set_memtable_threshold(n)` | Change flush threshold at runtime |
| `recover_wal()` | Replay WAL into memtable |

## Running locally

```bash
# 1. Install Emscripten (first time only)
git clone https://github.com/emscripten-core/emsdk.git ~/emsdk
cd ~/emsdk && ./emsdk install latest && ./emsdk activate latest

# 2. Build
source ~/emsdk/emsdk_env.sh
cd lsm_project
emcc lsm_wasm.cpp -o lsm.js \
  -sEXPORTED_FUNCTIONS=_put,_get,_del,_flush_table,_compact_table,_get_stats,_get_memtable_size,_get_sstable_count,_set_memtable_threshold,_recover_wal \
  -sEXPORTED_RUNTIME_METHODS=ccall,cwrap \
  -sALLOW_MEMORY_GROWTH=1 -O2

# 3. Serve
python3 server.py
# Open http://localhost:8000/lsm2_wasm_connected.html
```

## Key concepts demonstrated

- **Write path**: `put` → memtable (+ WAL) → flush to SSTable when threshold reached
- **Read path**: memtable → SSTables newest-to-oldest, with bloom filter + sparse index to skip files
- **Compaction**: merges SSTables, resolves conflicts (newest wins), drops tombstones
- **WAL**: guarantees memtable durability between flushes

## Files

| File | Purpose |
|---|---|
| `lsm_wasm.cpp` | C++ LSM engine compiled to WASM |
| `lsm2_wasm_connected.html` | Interactive visualizer + WASM bindings |
| `lsm.js` | Emscripten JS glue (generated) |
| `lsm.wasm` | Compiled WebAssembly binary (generated) |
| `server.py` | Simple HTTP server with correct WASM MIME type |
| `build.sh` | Build command reference |
