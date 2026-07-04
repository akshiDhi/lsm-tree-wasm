
// lsm_wasm.cpp — Enhanced LSM Tree with:
//   - std::vector (no fixed-size array limits)
//   - Tombstone deletes via del()
//   - Sorted SSTables (keys written in sorted order)
//   - Sparse index: min/max key per SSTable for fast range-reject
//   - Write-Ahead Log (WAL) for crash recovery
//   - Bloom filter (2-hash) per SSTable
//   - Live stats: writes, deletes, reads (memtable vs SSTable),
//     bloom-filter saves, compaction count

#include <string>
#include <fstream>
#include <sstream>
#include <iostream>
#include <vector>
#include <algorithm>
#include <emscripten/emscripten.h>

extern "C" {

// ─── Constants ────────────────────────────────────────────────────────────────
const int    BLOOM_SIZE       = 1024;
const int    DEFAULT_THRESHOLD = 4;
const std::string TOMBSTONE   = "__DEL__";
const std::string WAL_FILE    = "wal.log";

// ─── Memtable ─────────────────────────────────────────────────────────────────
// Stored as a vector of pairs so we can sort before flushing.
std::vector<std::pair<std::string,std::string>> memtable;
int memtable_threshold = DEFAULT_THRESHOLD;

// ─── SSTable metadata ─────────────────────────────────────────────────────────
struct SSTableMeta {
    std::string filename;
    std::string min_key;   // sparse index: smallest key in file
    std::string max_key;   // sparse index: largest key in file
    bool bloom[BLOOM_SIZE];
};

std::vector<SSTableMeta> sstables;
int sstable_counter = 0; // monotone counter for unique filenames

// ─── Stats ────────────────────────────────────────────────────────────────────
int stat_writes       = 0;  // total put() calls
int stat_deletes      = 0;  // total del() calls
int stat_reads_mem    = 0;  // get() resolved from memtable
int stat_reads_sst    = 0;  // get() resolved from an SSTable
int stat_not_found    = 0;  // get() returned NOTFOUND
int stat_bloom_saves  = 0;  // times bloom filter skipped a file read
int stat_compactions  = 0;  // compact_table() calls

// ─── Bloom filter helpers ─────────────────────────────────────────────────────
unsigned int bloom_hash1(const std::string& s) {
    unsigned int h = 5381;
    for (char c : s) h = ((h << 5) + h) + (unsigned char)c;
    return h % BLOOM_SIZE;
}

unsigned int bloom_hash2(const std::string& s) {
    unsigned int h = 0;
    for (char c : s) h = (unsigned char)c + (h << 6) + (h << 16) - h;
    return h % BLOOM_SIZE;
}

void bloom_set(bool* bloom, const std::string& key) {
    bloom[bloom_hash1(key)] = true;
    bloom[bloom_hash2(key)] = true;
}

bool bloom_check(const bool* bloom, const std::string& key) {
    return bloom[bloom_hash1(key)] && bloom[bloom_hash2(key)];
}

// ─── WAL ─────────────────────────────────────────────────────────────────────
// Each operation is appended so the memtable can be replayed after a crash.
void wal_append(const std::string& op, const std::string& key, const std::string& val) {
    std::ofstream f(WAL_FILE, std::ios::app);
    if (op == "PUT")
        f << "PUT " << key << "=" << val << "\n";
    else
        f << "DEL " << key << "\n";
}

void wal_clear() {
    std::ofstream f(WAL_FILE, std::ios::trunc);
    (void)f; // truncate
}

// Replay WAL into memtable on startup (or after reload).
// Returns number of entries recovered.
EMSCRIPTEN_KEEPALIVE
int recover_wal() {
    std::ifstream f(WAL_FILE);
    if (!f.is_open()) return 0;

    memtable.clear();
    std::string line;
    int count = 0;

    while (std::getline(f, line)) {
        if (line.substr(0, 4) == "PUT ") {
            std::string kv = line.substr(4);
            size_t eq = kv.find('=');
            if (eq == std::string::npos) continue;
            std::string k = kv.substr(0, eq);
            std::string v = kv.substr(eq + 1);
            // Upsert: remove existing entry for key then push
            memtable.erase(
                std::remove_if(memtable.begin(), memtable.end(),
                    [&](const auto& p){ return p.first == k; }),
                memtable.end());
            memtable.push_back({k, v});
            ++count;
        } else if (line.substr(0, 4) == "DEL ") {
            std::string k = line.substr(4);
            memtable.erase(
                std::remove_if(memtable.begin(), memtable.end(),
                    [&](const auto& p){ return p.first == k; }),
                memtable.end());
            memtable.push_back({k, TOMBSTONE});
            ++count;
        }
    }
    return count;
}

// ─── Memtable helpers ─────────────────────────────────────────────────────────
// Return index of key in memtable, or -1.
int mem_find(const std::string& key) {
    for (int i = (int)memtable.size() - 1; i >= 0; --i)
        if (memtable[i].first == key) return i;
    return -1;
}

// ─── Flush ────────────────────────────────────────────────────────────────────
// Sorts the memtable by key before writing so each SSTable is fully sorted.
// Builds bloom filter and records min/max key for the sparse index.
void do_flush() {
    if (memtable.empty()) return;

    // Sort by key
    std::sort(memtable.begin(), memtable.end(),
        [](const auto& a, const auto& b){ return a.first < b.first; });

    std::string filename = "sstable_" + std::to_string(sstable_counter++) + ".sst";
    std::ofstream out(filename);

    SSTableMeta meta;
    meta.filename = filename;
    std::fill(meta.bloom, meta.bloom + BLOOM_SIZE, false);

    for (size_t i = 0; i < memtable.size(); ++i) {
        const auto& [k, v] = memtable[i];
        out << k << "=" << v << "\n";
        bloom_set(meta.bloom, k);
        if (i == 0)                       meta.min_key = k;
        if (i == memtable.size() - 1)    meta.max_key = k;
    }

    sstables.push_back(meta);
    memtable.clear();
    wal_clear(); // WAL entries are now persisted in the SSTable
}

// ─── SSTable search ───────────────────────────────────────────────────────────
// 1. Bloom filter check (definitely-not test)
// 2. Sparse index range check (key must be in [min_key, max_key])
// 3. Linear scan of sorted file (could be binary search with byte offsets)
bool search_sstable(const SSTableMeta& meta, const std::string& key, std::string& value) {
    // Bloom filter
    if (!bloom_check(meta.bloom, key)) {
        ++stat_bloom_saves;
        return false;
    }

    // Sparse index range check — if key is outside [min, max] skip the file
    if (key < meta.min_key || key > meta.max_key) {
        ++stat_bloom_saves; // counting range-reject as a "saved" file read
        return false;
    }

    std::ifstream in(meta.filename);
    if (!in.is_open()) return false;

    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);

        // Since file is sorted: if we've passed the key, stop early
        if (k > key) break;

        if (k == key) {
            value = line.substr(eq + 1);
            return true;
        }
    }
    return false;
}

// ─── Public API ───────────────────────────────────────────────────────────────

EMSCRIPTEN_KEEPALIVE
void put(const char* key, const char* value) {
    std::string k(key), v(value);
    ++stat_writes;

    wal_append("PUT", k, v);

    int idx = mem_find(k);
    if (idx != -1)
        memtable[idx].second = v;
    else
        memtable.push_back({k, v});

    if ((int)memtable.size() >= memtable_threshold)
        do_flush();
}

EMSCRIPTEN_KEEPALIVE
void del(const char* key) {
    std::string k(key);
    ++stat_deletes;

    wal_append("DEL", k, "");

    int idx = mem_find(k);
    if (idx != -1)
        memtable[idx].second = TOMBSTONE;
    else
        memtable.push_back({k, TOMBSTONE});

    if ((int)memtable.size() >= memtable_threshold)
        do_flush();
}

EMSCRIPTEN_KEEPALIVE
char* get(const char* key) {
    static std::string result;
    std::string k(key);

    // 1. Check memtable (most recent version)
    int idx = mem_find(k);
    if (idx != -1) {
        ++stat_reads_mem;
        if (memtable[idx].second == TOMBSTONE) {
            result = "NOTFOUND";
        } else {
            result = memtable[idx].second;
        }
        return (char*)result.c_str();
    }

    // 2. Search SSTables newest → oldest
    for (int i = (int)sstables.size() - 1; i >= 0; --i) {
        std::string val;
        if (search_sstable(sstables[i], k, val)) {
            ++stat_reads_sst;
            if (val == TOMBSTONE) {
                result = "NOTFOUND"; // key was deleted
            } else {
                result = val;
            }
            return (char*)result.c_str();
        }
    }

    ++stat_not_found;
    result = "NOTFOUND";
    return (char*)result.c_str();
}

EMSCRIPTEN_KEEPALIVE
void flush_table() { do_flush(); }

EMSCRIPTEN_KEEPALIVE
void compact_table() {
    if (sstables.size() <= 1) return;
    ++stat_compactions;

    // Merge all SSTables oldest→newest (newer value wins).
    // Tombstones are preserved so they can shadow older live values.
    // After merge, purge tombstones — they have no older files to shadow.
    std::vector<std::pair<std::string,std::string>> merged_vec;
    {
        // Use a map (sorted) to collect the latest value per key
        std::vector<std::pair<std::string,std::string>> flat;
        for (auto& meta : sstables) {
            std::ifstream in(meta.filename);
            std::string line;
            while (std::getline(in, line)) {
                size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                flat.push_back({line.substr(0, eq), line.substr(eq + 1)});
            }
        }

        // Walk in order; since SSTables are sorted, use a merge keeping latest
        // Simplest correct approach: build a map (key→value) replaying all entries
        std::vector<std::pair<std::string,std::string>> kv_map;
        for (auto& [k, v] : flat) {
            bool found = false;
            for (auto& p : kv_map) {
                if (p.first == k) { p.second = v; found = true; break; }
            }
            if (!found) kv_map.push_back({k, v});
        }

        // Sort, then drop tombstones (compaction removes deleted keys permanently)
        std::sort(kv_map.begin(), kv_map.end(),
            [](const auto& a, const auto& b){ return a.first < b.first; });

        for (auto& [k, v] : kv_map)
            if (v != TOMBSTONE)
                merged_vec.push_back({k, v});
    }

    // Write compacted SSTable
    std::string filename = "sstable_" + std::to_string(sstable_counter++) + ".sst";
    std::ofstream out(filename);

    SSTableMeta meta;
    meta.filename = filename;
    std::fill(meta.bloom, meta.bloom + BLOOM_SIZE, false);

    for (size_t i = 0; i < merged_vec.size(); ++i) {
        const auto& [k, v] = merged_vec[i];
        out << k << "=" << v << "\n";
        bloom_set(meta.bloom, k);
        if (i == 0)                          meta.min_key = k;
        if (i == merged_vec.size() - 1)     meta.max_key = k;
    }

    sstables.clear();
    sstables.push_back(meta);
}

// ─── Stats API ────────────────────────────────────────────────────────────────
// Returns a JSON string so JS can parse it easily.
EMSCRIPTEN_KEEPALIVE
char* get_stats() {
    static std::string buf;
    std::ostringstream ss;
    ss << "{"
       << "\"writes\":"      << stat_writes      << ","
       << "\"deletes\":"     << stat_deletes      << ","
       << "\"reads_mem\":"   << stat_reads_mem    << ","
       << "\"reads_sst\":"   << stat_reads_sst    << ","
       << "\"not_found\":"   << stat_not_found    << ","
       << "\"bloom_saves\":" << stat_bloom_saves  << ","
       << "\"compactions\":" << stat_compactions  << ","
       << "\"mem_size\":"    << memtable.size()   << ","
       << "\"sst_count\":"   << sstables.size()
       << "}";
    buf = ss.str();
    return (char*)buf.c_str();
}

EMSCRIPTEN_KEEPALIVE
int get_memtable_size() { return (int)memtable.size(); }

EMSCRIPTEN_KEEPALIVE
int get_sstable_count() { return (int)sstables.size(); }

EMSCRIPTEN_KEEPALIVE
void set_memtable_threshold(int t) {
    if (t >= 1) memtable_threshold = t;
}

} // extern "C"
