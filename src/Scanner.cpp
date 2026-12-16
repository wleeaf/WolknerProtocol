#include "Scanner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <thread>
#include <unordered_set>

namespace {

constexpr size_t CHUNK = 16 * 1024 * 1024;
// Leave most of the machine to the game and everything else running.
unsigned scanThreads() {
    unsigned hw = std::thread::hardware_concurrency();
    return std::clamp(hw / 2, 1u, 6u);
}

// MoonSharp.Interpreter.DataType
enum : int32_t { DT_Nil = 0, DT_Void = 1, DT_Boolean = 2, DT_Number = 3, DT_String = 4, DT_Table = 6 };

// Offsets, see Scanner.h.
constexpr uint64_t OBJ_KLASS = 0x00;
constexpr uint64_t KLASS_NAME = 0x10, KLASS_STATIC_FIELDS = 0xB8;
constexpr uint64_t VRM_STATIC_LUA = 0x40;     // VeinsRuntimeManager's static `_lua`
constexpr uint64_t STR_LENGTH = 0x10, STR_CHARS = 0x14;
constexpr uint64_t DV_READONLY = 0x18, DV_NUMBER = 0x20, DV_OBJECT = 0x28, DV_TYPE = 0x30, DV_SIZE = 0x34;
constexpr uint64_t DV_HASH = 0x14;
constexpr uint64_t TABLE_VALUES = 0x18, TABLE_OWNER = 0x38;
constexpr uint64_t LIST_HEAD = 0x10, LIST_COUNT = 0x18;
constexpr uint64_t NODE_LIST = 0x10, NODE_NEXT = 0x18, NODE_KEY = 0x28, NODE_VALUE = 0x30, NODE_SIZE = 0x38;
constexpr uint64_t SCRIPT_GLOBALS = 0x28, SCRIPT_BYTECODE = 0x18;
constexpr uint64_t BYTECODE_CODE = 0x18;                  // ByteCode.Code: List<Instruction>
constexpr uint64_t LISTT_ITEMS = 0x10, LISTT_SIZE = 0x18; // System.Collections.Generic.List<T>
constexpr uint64_t ARRAY_DATA = 0x20;                     // first element of an Il2CppArray
constexpr uint64_t INSTR_VALUE = 0x30;                    // Instruction.Value
constexpr uint64_t ENGINE_SCRIPT = 0x10;

constexpr int32_t kMaxVariables = 2'000'000;   // sanity bound on the table size
constexpr int32_t kMaxGlobals = 1 << 16;

bool plausiblePtr(uint64_t p) { return p >= 0x10000 && p < 0x0000800000000000ULL && (p & 7) == 0; }

std::vector<uint8_t> stringNeedle(const std::string& ascii) {
    // System.String: int32 length, then UTF-16LE chars.
    std::vector<uint8_t> out(4);
    int32_t n = (int32_t)ascii.size();
    std::memcpy(out.data(), &n, 4);
    for (char c : ascii) { out.push_back((uint8_t)c); out.push_back(0); }
    return out;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back((char)cp);
    else if (cp < 0x800) { out.push_back((char)(0xC0 | (cp >> 6))); out.push_back((char)(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

std::string utf16ToUtf8(const uint16_t* s, size_t n) {
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        appendUtf8(out, c);
    }
    return out;
}

// Splits regions into CHUNK-sized jobs so threads share big regions fairly.
struct Job { uint64_t start, size; };
std::vector<Job> makeJobs(const std::vector<Region>& regions, size_t overlap) {
    std::vector<Job> jobs;
    for (const auto& r : regions) {
        for (uint64_t a = r.start; a < r.end; a += CHUNK) {
            uint64_t n = std::min<uint64_t>(CHUNK + overlap, r.end - a);
            jobs.push_back({ a, n });
        }
    }
    return jobs;
}

template <class Fn>
void runJobs(const std::vector<Job>& jobs, Fn&& perJob) {
    std::atomic<size_t> next(0);
    std::vector<std::thread> workers;
    unsigned n = scanThreads();
    for (unsigned t = 0; t < n; ++t) {
        workers.emplace_back([&, t] {
            std::vector<uint8_t> buf;
            for (;;) {
                size_t i = next.fetch_add(1);
                if (i >= jobs.size()) break;
                perJob(t, jobs[i], buf);
            }
        });
    }
    for (auto& w : workers) w.join();
}

} // namespace

Scanner::Scanner(ProcessMem& mem, ProgressFn progress)
    : mem_(mem), progress_(std::move(progress)) {}

void Scanner::report(const std::string& msg) { if (progress_) progress_(msg); }

// ---------------------------------------------------------------------------
// Heap scans

std::vector<uint64_t> Scanner::scanNeedle(const std::vector<Region>& regions,
                                          const std::vector<uint8_t>& needle) {
    auto jobs = makeJobs(regions, needle.size() - 1);
    std::vector<std::vector<uint64_t>> per(scanThreads());
    runJobs(jobs, [&](unsigned t, const Job& j, std::vector<uint8_t>& buf) {
        buf.resize(j.size);
        if (!mem_.readInto(j.start, buf.data(), j.size)) return;
        auto it = buf.begin();
        std::boyer_moore_horspool_searcher search(needle.begin(), needle.end());
        for (;;) {
            auto [b, e] = search(it, buf.end());
            if (b == buf.end()) break;
            uint64_t at = j.start + (uint64_t)(b - buf.begin());
            // Jobs overlap by needle-1 bytes; a hit in the overlap belongs to the next job.
            if ((uint64_t)(b - buf.begin()) < CHUNK) per[t].push_back(at);
            it = b + 1;
        }
    });
    std::vector<uint64_t> out;
    for (auto& v : per) out.insert(out.end(), v.begin(), v.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<uint64_t> Scanner::scanValues(const std::vector<Region>& regions,
                                          std::vector<uint64_t> values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    if (values.empty()) return {};
    // A 2^22-bit filter in front of the binary search: almost every 8-byte word
    // of the heap is rejected by one bit test.
    constexpr uint64_t kBits = 1u << 22;
    std::vector<uint64_t> bloom(kBits / 64, 0);
    auto h = [](uint64_t v) { return ((v >> 3) * 0x9E3779B97F4A7C15ULL) >> (64 - 22); };
    for (uint64_t v : values) { uint64_t b = h(v); bloom[b >> 6] |= 1ULL << (b & 63); }
    const uint64_t lo = values.front(), hi = values.back();

    auto jobs = makeJobs(regions, 0);
    std::vector<std::vector<uint64_t>> per(scanThreads());
    runJobs(jobs, [&](unsigned t, const Job& j, std::vector<uint8_t>& buf) {
        buf.resize(j.size);
        if (!mem_.readInto(j.start, buf.data(), j.size)) return;
        size_t words = j.size / 8;
        const uint8_t* p = buf.data();
        for (size_t i = 0; i < words; ++i) {
            uint64_t v;
            std::memcpy(&v, p + i * 8, 8);
            if (v < lo || v > hi) continue;
            uint64_t b = h(v);
            if (!(bloom[b >> 6] & (1ULL << (b & 63)))) continue;
            if (std::binary_search(values.begin(), values.end(), v)) per[t].push_back(j.start + i * 8);
        }
    });
    std::vector<uint64_t> out;
    for (auto& v : per) out.insert(out.end(), v.begin(), v.end());
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------------------------------------------------------------------
// Object reads

std::string Scanner::className(uint64_t obj) const {
    uint64_t klass = 0, namePtr = 0;
    if (!plausiblePtr(obj) || !mem_.readInto(obj + OBJ_KLASS, &klass, 8)) return {};
    if (!plausiblePtr(klass) || !mem_.readInto(klass + KLASS_NAME, &namePtr, 8)) return {};
    if (namePtr < 0x10000 || namePtr >= 0x0000800000000000ULL) return {};
    char buf[64] = {};
    if (!mem_.readInto(namePtr, buf, sizeof(buf) - 1)) return {};
    buf[sizeof(buf) - 1] = 0;
    for (char* c = buf; *c; ++c) if ((unsigned char)*c < 0x20 || (unsigned char)*c > 0x7E) return {};
    return buf;
}

bool Scanner::readDyn(uint64_t addr, DynRaw& out) const {
    uint8_t b[DV_SIZE];
    if (!plausiblePtr(addr) || !mem_.readInto(addr, b, sizeof(b))) return false;
    std::memcpy(&out.klass, b + OBJ_KLASS, 8);
    out.readOnly = b[DV_READONLY] != 0;
    std::memcpy(&out.number, b + DV_NUMBER, 8);
    std::memcpy(&out.object, b + DV_OBJECT, 8);
    std::memcpy(&out.type, b + DV_TYPE, 4);
    return true;
}

std::optional<std::string> Scanner::readString(uint64_t addr, int maxChars) const {
    if (!plausiblePtr(addr)) return std::nullopt;
    int32_t len = 0;
    if (!mem_.readInto(addr + STR_LENGTH, &len, 4)) return std::nullopt;
    if (len < 0 || len > maxChars) return std::nullopt;
    std::vector<uint16_t> chars((size_t)len);
    if (len && !mem_.readInto(addr + STR_CHARS, chars.data(), (size_t)len * 2)) return std::nullopt;
    return utf16ToUtf8(chars.data(), chars.size());
}

VarValue Scanner::toValue(const DynRaw& d) {
    VarValue v;
    switch (d.type) {
    case DT_Nil: case DT_Void: v.type = VarType::Nil; break;
    case DT_Boolean: v.type = VarType::Bool; v.number = d.number != 0.0 ? 1.0 : 0.0; break;
    case DT_Number: v.type = VarType::Number; v.number = d.number; break;
    case DT_String: v.type = VarType::String; break;   // text filled in by the caller
    default: v.type = VarType::Other; break;
    }
    return v;
}

// Walks a table's entries looking for a string key. Used on the globals table
// (a few hundred entries), never on the big Variable table.
std::optional<uint64_t> Scanner::findKeyInTable(uint64_t table, const std::string& key, uint64_t* nodeOut) {
    uint64_t list = 0, head = 0;
    int32_t count = 0;
    if (!mem_.readInto(table + TABLE_VALUES, &list, 8) || !plausiblePtr(list)) return std::nullopt;
    if (!mem_.readInto(list + LIST_HEAD, &head, 8) || !mem_.readInto(list + LIST_COUNT, &count, 4)) return std::nullopt;
    if (count <= 0 || count > kMaxGlobals) return std::nullopt;
    uint64_t node = head;
    for (int32_t i = 0; i < count && plausiblePtr(node); ++i) {
        uint64_t n[NODE_SIZE / 8];
        if (!mem_.readInto(node, n, sizeof(n))) return std::nullopt;
        DynRaw k, v;
        if (readDyn(n[NODE_KEY / 8], k) && k.type == DT_String) {
            auto s = readString(k.object, (int)key.size());
            if (s && *s == key && readDyn(n[NODE_VALUE / 8], v)) {
                if (nodeOut) *nodeOut = node;
                if (v.type != DT_Table) return std::nullopt;
                return v.object;
            }
        }
        node = n[NODE_NEXT / 8];
        if (node == head) break;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Locating the table

// The anchor that never moves: VeinsRuntimeManager's static field `_lua`.
// IL2CPP keeps a class's static fields in one block that lives as long as the
// process; Il2CppClass points at it. The class is found by its name, which
// the class struct points into the metadata file's string table.
uint64_t Scanner::findStaticRoot(const std::vector<Region>& writable) {
    std::vector<Region> meta, readable;
    for (const auto& r : mem_.readableRegions()) {
        if (r.path.rfind("/dev/", 0) == 0) continue;
        readable.push_back(r);
        if (r.path.find("global-metadata.dat") != std::string::npos) meta.push_back(r);
    }
    const std::string cls = "VeinsRuntimeManager";
    std::vector<uint8_t> needle(1, 0);
    needle.insert(needle.end(), cls.begin(), cls.end());
    needle.push_back(0);
    auto hits = scanNeedle(meta.empty() ? readable : meta, needle);
    if (hits.empty() && !meta.empty()) hits = scanNeedle(readable, needle);
    std::vector<uint64_t> names;
    for (uint64_t h : hits) names.push_back(h + 1);
    if (names.empty()) return 0;

    uint64_t empty = 0;
    for (uint64_t p : scanValues(writable, names)) {
        uint64_t klass = p - KLASS_NAME;
        uint64_t fields[0x140 / 8];
        if (!mem_.readInto(klass, fields, sizeof(fields))) continue;
        // Any static slot of the class that holds a LuaEngine: this doesn't
        // depend on field offsets.
        for (uint64_t f : fields) {
            if (!plausiblePtr(f)) continue;
            uint64_t slots[0x80 / 8];
            if (!mem_.readInto(f, slots, sizeof(slots))) continue;
            for (int i = 0; i < 0x80 / 8; ++i)
                if (plausiblePtr(slots[i]) && className(slots[i]) == "LuaEngine") return f + (uint64_t)i * 8;
        }
        // While the game swaps engines (loading a save, starting a campaign)
        // `_lua` is briefly empty. The class is still the anchor: return the
        // slot by its known offset so the caller waits for the new engine
        // instead of falling back to a table of the engine being thrown away.
        uint64_t statics = fields[KLASS_STATIC_FIELDS / 8], lua = 1, nodes = 0;
        if (plausiblePtr(statics) && mem_.readInto(statics + VRM_STATIC_LUA, &lua, 8) && lua == 0
            && mem_.readInto(statics, &nodes, 8) && plausiblePtr(nodes) && !className(nodes).empty())
            empty = statics + VRM_STATIC_LUA;
    }
    return empty;
}

bool Scanner::locate() {
    mem_.refreshRegions();
    // The managed heap is anonymous memory. Device mappings (the GPU driver's)
    // are skipped: reading them is slow and pointless.
    std::vector<Region> regions;
    for (const auto& r : mem_.writableRegions())
        if (r.path.rfind("/dev/", 0) != 0) regions.push_back(r);

    Anchors a;
    report("Looking for the game's Lua engine...");
    // The static slot never moves, so once found it is reused: re-attaching
    // after the game swapped engines is then immediate.
    a.root = rootSlot_ ? rootSlot_ : findStaticRoot(regions);
    uint64_t engine = 0;
    if (a.root && mem_.readInto(a.root, &engine, 8) && engine) rootSlot_ = a.root;   // seen holding an engine
    if (a.root) {
        // Straight down the live chain: engine -> script -> globals -> Variable.
        std::string why;
        if (!followChain(a, why)) {
            report("The Lua engine isn't ready yet (" + why + "). Is the game past the main menu?");
            return false;
        }
    } else {
        // Fallback for a game build whose class layout differs: find the
        // globals' "Variable" entry by its key string. A table found this way
        // could belong to a Lua engine the game has just replaced; refresh()
        // notices when that one dies and the next locate() finds the new one.
        report("Looking for the Lua Variable table...");
        std::vector<uint64_t> strs;
        for (uint64_t hit : scanNeedle(regions, stringNeedle("Variable")))
            if (hit >= STR_LENGTH && ((hit - STR_LENGTH) & 7) == 0) strs.push_back(hit - STR_LENGTH);
        if (strs.empty()) { report("No Lua state found. Is the game past the main menu?"); return false; }
        report("Checking " + std::to_string(strs.size()) + " candidate keys...");

        struct Cand { uint64_t table, varNode, script, globals; int32_t count; };
        std::vector<Cand> cands;
        std::unordered_set<uint64_t> strSet(strs.begin(), strs.end());
        std::unordered_set<uint64_t> seenNodes;
        // Dictionary entries keyed by one of them: {hash, next, key, node}.
        for (uint64_t p : scanValues(regions, strs)) {
            uint64_t node = 0;
            if (!mem_.readInto(p + 8, &node, 8) || !plausiblePtr(node) || !seenNodes.insert(node).second) continue;
            uint64_t n[NODE_SIZE / 8];
            if (!mem_.readInto(node, n, sizeof(n))) continue;
            DynRaw k, v;
            if (!readDyn(n[NODE_KEY / 8], k) || k.type != DT_String) continue;
            if (!strSet.count(k.object)) { auto s = readString(k.object, 8); if (!s || *s != "Variable") continue; }
            if (!readDyn(n[NODE_VALUE / 8], v) || v.type != DT_Table || !plausiblePtr(v.object)) continue;
            // The table's owner script must hold this node in its globals.
            Cand c{ v.object, node, 0, 0, 0 };
            uint64_t list = 0, gvalues = 0;
            if (!mem_.readInto(c.table + TABLE_OWNER, &c.script, 8) || !plausiblePtr(c.script)) continue;
            if (!mem_.readInto(c.script + SCRIPT_GLOBALS, &c.globals, 8) || !plausiblePtr(c.globals)) continue;
            if (!mem_.readInto(c.globals + TABLE_VALUES, &gvalues, 8) || gvalues != n[NODE_LIST / 8]) continue;
            if (!mem_.readInto(c.table + TABLE_VALUES, &list, 8) || !mem_.readInto(list + LIST_COUNT, &c.count, 4)) continue;
            if (c.count <= 0 || c.count > kMaxVariables) continue;
            if (className(c.table) != "Table" || className(c.script) != "Script") continue;
            cands.push_back(c);
        }
        if (cands.empty()) { report("No Lua Variable table found. Is the game past the main menu?"); return false; }
        auto best = *std::max_element(cands.begin(), cands.end(),
                                      [](const Cand& x, const Cand& y) { return x.count < y.count; });
        a.table = best.table;
        a.script = best.script;
        a.globals = best.globals;
        a.varNode = best.varNode;
    }

    std::vector<Var> vars;
    std::string why;
    report("Reading variable names...");
    if (!rebuildFrom(a.table, a, vars, why)) { report("Variable table unreadable: " + why); return false; }

    size_t n = vars.size();
    {
        std::lock_guard<std::mutex> g(mtx_);
        a_ = a;
        vars_ = std::move(vars);
        reindex();
        ++generation_;
        located_ = true;
        lastEvent_.clear();
        if (refreshLocked() == Health::Lost) { report("The variable table changed while being read; try again."); return false; }
    }
    report("Found " + std::to_string(n) + " variables" + (a.root ? "." : " (without the engine anchor)."));
    return true;
}

// Reads every entry of a Variable table into `vars`, sorted by name.
bool Scanner::rebuildFrom(uint64_t table, Anchors& a, std::vector<Var>& vars, std::string& why) {
    uint64_t klass = 0, list = 0, head = 0;
    int32_t count = 0;
    if (!mem_.readInto(table + OBJ_KLASS, &klass, 8) || !mem_.readInto(table + TABLE_VALUES, &list, 8)
        || !plausiblePtr(list) || !mem_.readInto(list + LIST_HEAD, &head, 8)
        || !mem_.readInto(list + LIST_COUNT, &count, 4)) { why = "table unreadable"; return false; }
    if (count < 0 || count > kMaxVariables) { why = "implausible entry count"; return false; }

    std::vector<Var> out;
    out.reserve((size_t)count);
    std::unordered_map<uint64_t, int> nodeKlasses;
    uint64_t node = head;
    for (int32_t i = 0; i < count; ++i) {
        uint64_t n[NODE_SIZE / 8];
        if (!plausiblePtr(node) || !mem_.readInto(node, n, sizeof(n))) { why = "broken entry list"; return false; }
        if (n[NODE_LIST / 8] != list) { why = "entry list changed while reading"; return false; }
        nodeKlasses[n[0]]++;
        Var v;
        v.node = node;
        v.keyDv = n[NODE_KEY / 8];
        v.valueDv = n[NODE_VALUE / 8];
        out.push_back(std::move(v));
        node = n[NODE_NEXT / 8];
        if (node == head) break;
    }

    // Keys: DynValue -> System.String, batched.
    std::vector<DynRaw> keys(out.size());
    std::vector<std::array<uint8_t, DV_SIZE>> raw(out.size());
    std::vector<ProcessMem::ReadReq> reqs;
    reqs.reserve(out.size());
    for (size_t i = 0; i < out.size(); ++i) reqs.push_back({ out[i].keyDv, raw[i].data(), DV_SIZE });
    auto ok = mem_.readMany(reqs);
    std::unordered_map<uint64_t, int> dynKlasses;
    std::vector<Var> named;
    named.reserve(out.size());
    for (size_t i = 0; i < out.size(); ++i) {
        if (!ok[i]) continue;
        DynRaw k;
        std::memcpy(&k.klass, raw[i].data(), 8);
        std::memcpy(&k.object, raw[i].data() + DV_OBJECT, 8);
        std::memcpy(&k.type, raw[i].data() + DV_TYPE, 4);
        if (k.type != DT_String) continue;   // the game only uses string keys here
        dynKlasses[k.klass]++;
        auto name = readString(k.object, 512);
        if (!name || name->empty()) continue;
        out[i].keyStr = k.object;
        out[i].name = std::move(*name);
        named.push_back(std::move(out[i]));
    }
    if (named.empty()) { why = "no named entries"; return false; }
    std::sort(named.begin(), named.end(), [](const Var& x, const Var& y) { return x.name < y.name; });

    auto majority = [](const std::unordered_map<uint64_t, int>& m) {
        uint64_t best = 0; int n = -1;
        for (auto& [k, c] : m) if (c > n) { best = k; n = c; }
        return best;
    };
    a.table = table;
    a.list = list;
    a.count = count;
    a.tableKlass = klass;
    a.nodeKlass = majority(nodeKlasses);
    a.dynKlass = majority(dynKlasses);
    vars = std::move(named);
    return true;
}

void Scanner::reindex() {
    index_.clear();
    index_.reserve(vars_.size());
    for (size_t i = 0; i < vars_.size(); ++i) index_[vars_[i].name] = i;
}

// ---------------------------------------------------------------------------
// Keeping in step with the game

// Checks every link from the static anchor down to the Variable table. If the
// game swapped any of them (a new engine, script, or Variable table), follows
// the new chain and re-reads the variables by name. Returns false only when the
// chain is broken beyond repair.
bool Scanner::followChain(Anchors& a, std::string& why) {
    Anchors n = a;
    if (a.root) {
        if (!mem_.readInto(a.root, &n.engine, 8) || !plausiblePtr(n.engine)) { why = "Lua engine gone"; return false; }
    }
    if (n.engine) {
        if (!mem_.readInto(n.engine + ENGINE_SCRIPT, &n.script, 8) || !plausiblePtr(n.script)) { why = "Lua script gone"; return false; }
        if ((n.engine != a.engine || n.script != a.script)
            && (className(n.engine) != "LuaEngine" || className(n.script) != "Script")) { why = "Lua engine not ready"; return false; }
    }
    if (!mem_.readInto(n.script + SCRIPT_GLOBALS, &n.globals, 8) || !plausiblePtr(n.globals)) { why = "Lua globals gone"; return false; }

    // Is the globals' "Variable" node (still) pointing at our table?
    uint64_t table = 0;
    bool fast = false;
    if (n.globals == a.globals && n.varNode) {
        uint64_t nd[NODE_SIZE / 8];
        uint64_t gvalues = 0;
        DynRaw v;
        if (mem_.readInto(n.varNode, nd, sizeof(nd)) && mem_.readInto(n.globals + TABLE_VALUES, &gvalues, 8)
            && nd[NODE_LIST / 8] == gvalues && readDyn(nd[NODE_VALUE / 8], v) && v.type == DT_Table) {
            table = v.object;
            fast = true;
        }
    }
    if (!fast) {
        auto t = findKeyInTable(n.globals, "Variable", &n.varNode);
        if (!t) { why = "no Variable table in the Lua globals"; return false; }
        table = *t;
    }
    n.table = table;
    a = n;
    return true;
}

Scanner::Health Scanner::refresh() {
    std::lock_guard<std::mutex> g(mtx_);
    return refreshLocked();
}

Scanner::Health Scanner::refreshLocked() {
    if (!located_) return Health::Lost;
    Health health = Health::Ok;
    lastEvent_.clear();

    Anchors chain = a_;
    std::string why;
    if (!followChain(chain, why)) { located_ = false; lastEvent_ = "lost the Lua state: " + why; return Health::Lost; }

    // Rebuild by name when the table itself or its shape changed.
    auto rebuild = [&](const std::string& reason) -> bool {
        std::vector<Var> vars;
        std::string err;
        Anchors next = chain;
        if (!rebuildFrom(chain.table, next, vars, err)) {
            // Mid-update reads can tear; one retry, then give up for this tick.
            if (!rebuildFrom(chain.table, next, vars, err)) { lastEvent_ = "re-reading failed: " + err; return false; }
        }
        bool sameNames = vars.size() == vars_.size()
            && std::equal(vars.begin(), vars.end(), vars_.begin(), [](const Var& x, const Var& y) { return x.name == y.name; });
        a_ = next;
        chain = next;
        vars_ = std::move(vars);
        reindex();
        if (!sameNames) ++generation_;
        lastEvent_ = reason;
        health = Health::Rebuilt;
        return true;
    };

    uint64_t list = 0, klass = 0;
    int32_t count = 0;
    bool readable = mem_.readInto(chain.table + OBJ_KLASS, &klass, 8) && mem_.readInto(chain.table + TABLE_VALUES, &list, 8)
                    && plausiblePtr(list) && mem_.readInto(list + LIST_COUNT, &count, 4);
    if (!readable || klass != a_.tableKlass) { located_ = false; lastEvent_ = "Variable table unreadable"; return Health::Lost; }

    // If the table moved and can't be re-read yet (the game is mid-rebuild),
    // report Lost: the cached entries point at the old table, and nothing may
    // be read from or written to them until locate() has run again.
    auto lose = [&]() { located_ = false; return Health::Lost; };
    if (chain.engine != a_.engine || chain.script != a_.script)
        { if (!rebuild("the game restarted its Lua engine; re-read every variable by name")) return lose(); }
    else if (chain.table != a_.table)
        { if (!rebuild("the game replaced its Variable table; re-read every variable by name")) return lose(); }
    else if (list != a_.list || count != a_.count)
        { if (!rebuild("variables were added or removed; re-read the table")) return lose(); }
    else {
        a_.globals = chain.globals;
        a_.varNode = chain.varNode;
    }

    // Per-entry check plus the value pointers, in one batched read.
    for (int pass = 0; pass < 2; ++pass) {
        struct NodeRaw { uint64_t list, next, prev, key, value; };
        std::vector<NodeRaw> nodes(vars_.size());
        std::vector<ProcessMem::ReadReq> reqs;
        reqs.reserve(vars_.size());
        for (size_t i = 0; i < vars_.size(); ++i) reqs.push_back({ vars_[i].node + NODE_LIST, &nodes[i], sizeof(NodeRaw) });
        auto ok = mem_.readMany(reqs);
        bool stale = false;
        for (size_t i = 0; i < vars_.size() && !stale; ++i) {
            auto& v = vars_[i];
            if (!ok[i] || nodes[i].list != a_.list) { stale = true; break; }
            if (nodes[i].key != v.keyDv) {
                // Every set makes a new key DynValue; it must still spell the same name.
                DynRaw k;
                if (!readDyn(nodes[i].key, k) || k.type != DT_String) { stale = true; break; }
                if (k.object != v.keyStr) {
                    auto s = readString(k.object, 512);
                    if (!s || *s != v.name) { stale = true; break; }
                    v.keyStr = k.object;
                }
                v.keyDv = nodes[i].key;
            }
            v.valueDv = nodes[i].value;
        }
        if (!stale) break;
        if (pass == 1 || !rebuild("an entry moved; re-read the table by name")) return lose();
    }

    // Values.
    std::vector<std::array<uint8_t, DV_SIZE>> raw(vars_.size());
    std::vector<ProcessMem::ReadReq> reqs;
    reqs.reserve(vars_.size());
    for (size_t i = 0; i < vars_.size(); ++i) reqs.push_back({ vars_[i].valueDv, raw[i].data(), DV_SIZE });
    auto ok = mem_.readMany(reqs);
    for (size_t i = 0; i < vars_.size(); ++i) {
        auto& v = vars_[i];
        if (!ok[i]) { v.value = VarValue{ VarType::Other }; continue; }
        DynRaw d;
        std::memcpy(&d.klass, raw[i].data(), 8);
        d.readOnly = raw[i][DV_READONLY] != 0;
        std::memcpy(&d.number, raw[i].data() + DV_NUMBER, 8);
        std::memcpy(&d.object, raw[i].data() + DV_OBJECT, 8);
        std::memcpy(&d.type, raw[i].data() + DV_TYPE, 4);
        if (d.klass != a_.dynKlass) { v.value = VarValue{ VarType::Other }; continue; }
        VarValue val = toValue(d);
        if (val.type == VarType::String) {
            auto it = strCache_.find(d.object);
            if (it == strCache_.end()) {
                auto s = readString(d.object);
                it = strCache_.emplace(d.object, s.value_or(std::string())).first;
            }
            val.text = it->second;
        }
        v.readOnly = d.readOnly;
        v.value = std::move(val);
    }
    if (strCache_.size() > 50000) strCache_.clear();
    return health;
}

// ---------------------------------------------------------------------------
// Writing
//
// The game never changes a DynValue in place: every assignment stores a new
// one in the table entry. Many entries point at objects that aren't theirs
// alone: `true` and `false` are two shared objects, a value copied from
// another variable is shared with it, and a read-only value is a constant
// held by compiled Lua code (an Instruction of the Script's ByteCode). A
// constant must never be changed: that code may run again and would then
// assign the edited value, possibly to other variables.
//
// Pointing an entry at another object is a pointer write the game's
// incremental garbage collector doesn't see, so the object must stay alive
// on its own. The guarantee relied on: an object is used only if it is
//   - DynValue.True / DynValue.False (static fields, alive for the process), or
//   - the Value of an Instruction in the *live* Script's ByteCode.Code, which
//     the live Script keeps reachable (MoonSharp only appends to it).
// Literals are read from the live engine only (never by a heap scan, which
// can't tell a dead engine's constants from live ones), the index is dropped
// whenever the Script or its ByteCode changes, and right before the pointer
// is written the literal is re-checked: Code[index] is still the Instruction,
// its Value is still the object, and the object is still a read-only value
// equal to the one wanted. refreshLocked() has just re-followed the chain from
// the static anchor, so a_.script is the engine the game is using.
//
// So:
//   - Bool: point at DynValue.True / False.
//   - Number: write in place if the object is writable and no other variable
//     uses it (the usual case once the game has done arithmetic on it);
//     otherwise point at a live literal with exactly that value; otherwise
//     refuse.
//   - String: point at a live literal with that text; otherwise refuse.

void Scanner::updateLiterals() {
    uint64_t bc = 0;
    if (!mem_.readInto(a_.script + SCRIPT_BYTECODE, &bc, 8) || !plausiblePtr(bc)) bc = 0;
    if (lit_.script != a_.script || lit_.bytecode != bc) {
        lit_ = LiteralIndex{};
        lit_.script = a_.script;
        lit_.bytecode = bc;
        // DynValue's static block holds Void, Nil, True, False (after an int).
        uint64_t statics = 0, slots[0x40 / 8] = {};
        if (mem_.readInto(a_.dynKlass + KLASS_STATIC_FIELDS, &statics, 8) && plausiblePtr(statics)
            && mem_.readInto(statics, slots, sizeof(slots))) {
            for (uint64_t p : slots) {
                DynRaw d;
                if (!readDyn(p, d) || d.klass != a_.dynKlass || !d.readOnly || d.type != DT_Boolean) continue;
                (d.number != 0.0 ? lit_.trueDv : lit_.falseDv) = p;
            }
        }
    }
    if (!bc) return;
    uint64_t list = 0, items = 0;
    int32_t size = 0;
    if (!mem_.readInto(bc + BYTECODE_CODE, &list, 8) || !plausiblePtr(list)
        || !mem_.readInto(list + LISTT_ITEMS, &items, 8) || !plausiblePtr(items)
        || !mem_.readInto(list + LISTT_SIZE, &size, 4) || size < 0) return;
    if ((uint32_t)size < lit_.scanned) {   // not expected (append-only); start over
        lit_.numbers.clear(); lit_.strings.clear(); lit_.scanned = 0;
    }
    uint32_t from = lit_.scanned, to = (uint32_t)size;
    if (from == to) return;
    std::vector<uint64_t> instrs(to - from);
    if (!mem_.readInto(items + ARRAY_DATA + (uint64_t)from * 8, instrs.data(), instrs.size() * 8)) return;
    if (!lit_.instrKlass)
        for (uint64_t in : instrs)
            if (plausiblePtr(in) && className(in) == "Instruction") { mem_.readInto(in + OBJ_KLASS, &lit_.instrKlass, 8); break; }
    if (!lit_.instrKlass) return;

    std::vector<uint64_t> values(instrs.size(), 0);
    std::vector<ProcessMem::ReadReq> reqs;
    reqs.reserve(instrs.size());
    for (size_t i = 0; i < instrs.size(); ++i)
        reqs.push_back({ plausiblePtr(instrs[i]) ? instrs[i] + INSTR_VALUE : 0, &values[i], 8 });
    auto ok = mem_.readMany(reqs);
    std::vector<std::array<uint8_t, DV_SIZE>> raw(instrs.size());
    reqs.clear();
    for (size_t i = 0; i < instrs.size(); ++i)
        reqs.push_back({ (ok[i] && plausiblePtr(values[i])) ? values[i] : 0, raw[i].data(), DV_SIZE });
    auto ok2 = mem_.readMany(reqs);
    for (size_t i = 0; i < instrs.size(); ++i) {
        if (!ok[i] || !ok2[i] || !plausiblePtr(values[i])) continue;
        DynRaw d;
        std::memcpy(&d.klass, raw[i].data(), 8);
        d.readOnly = raw[i][DV_READONLY] != 0;
        std::memcpy(&d.number, raw[i].data() + DV_NUMBER, 8);
        std::memcpy(&d.type, raw[i].data() + DV_TYPE, 4);
        if (d.klass != a_.dynKlass || !d.readOnly) continue;
        Literal l{ instrs[i], values[i], from + (uint32_t)i };
        if (d.type == DT_Number) {
            double n = d.number == 0.0 ? 0.0 : d.number;   // -0 and 0 are the same value
            uint64_t bits;
            std::memcpy(&bits, &n, 8);
            lit_.numbers.emplace(bits, l);
        } else if (d.type == DT_String) {
            lit_.strings.push_back(l);
        }
    }
    lit_.scanned = to;
}

bool Scanner::literalLive(const Literal& l) const {
    uint64_t bc = 0, list = 0, items = 0, instr = 0, klass = 0, value = 0;
    int32_t size = 0;
    return lit_.script == a_.script
        && mem_.readInto(a_.script + SCRIPT_BYTECODE, &bc, 8) && bc == lit_.bytecode
        && mem_.readInto(bc + BYTECODE_CODE, &list, 8) && plausiblePtr(list)
        && mem_.readInto(list + LISTT_ITEMS, &items, 8) && plausiblePtr(items)
        && mem_.readInto(list + LISTT_SIZE, &size, 4) && l.index < (uint32_t)size
        && mem_.readInto(items + ARRAY_DATA + (uint64_t)l.index * 8, &instr, 8) && instr == l.instr
        && mem_.readInto(instr + OBJ_KLASS, &klass, 8) && klass == lit_.instrKlass
        && mem_.readInto(instr + INSTR_VALUE, &value, 8) && value == l.dv;
}

namespace {
std::string shortName(const std::string& name) {
    auto dot = name.rfind('.');
    return dot == std::string::npos ? name : name.substr(dot + 1);
}
}

WriteResult Scanner::write(const std::string& name, const VarValue& want) {
    std::lock_guard<std::mutex> g(mtx_);
    WriteResult r;
    if (refreshLocked() == Health::Lost) { r.message = "lost the game's Lua state; re-scanning"; return r; }
    auto it = index_.find(name);
    if (it == index_.end()) { r.message = "no variable " + name; return r; }
    Var& v = vars_[it->second];
    if (v.value.type != want.type) {
        r.message = "type mismatch: " + name + " holds a " +
            (v.value.type == VarType::Bool ? "true/false value" : v.value.type == VarType::Number ? "number" :
             v.value.type == VarType::String ? "text value" : "value Wolkner can't edit");
        return r;
    }
    if (v.value == want) { r.ok = true; r.message = "unchanged"; return r; }

    const std::string shown = formatValue(want), shortN = shortName(name);
    auto refuse = [&](const std::string& why, bool retry) {
        r.message = "Can't set " + shortN + " to " + shown + (retry ? " yet: " : ": ") + why
                  + (retry ? " Let the game change " + shortN + " once, then try again." : "");
        return r;
    };
    // Point the entry at `dv`, after checking it once more.
    auto pointAt = [&](uint64_t dv, const Literal* lit) -> bool {
        DynRaw d;
        if (lit && !literalLive(*lit)) return false;
        if (!readDyn(dv, d) || d.klass != a_.dynKlass || !d.readOnly) return false;
        VarValue got = toValue(d);
        if (got.type == VarType::String) got.text = readString(d.object).value_or(std::string());
        if (!(got == want)) return false;
        return mem_.write(v.node + NODE_VALUE, &dv, 8);
    };

    bool done = false;
    if (want.type == VarType::Bool) {
        updateLiterals();
        uint64_t dv = want.number != 0.0 ? lit_.trueDv : lit_.falseDv;
        if (!dv) return refuse("the game's shared " + shown + " wasn't found.", false);
        done = pointAt(dv, nullptr);
        r.message = "pointed at the game's shared " + shown;
    } else if (want.type == VarType::String) {
        updateLiterals();
        const Literal* found = nullptr;
        for (const auto& l : lit_.strings) {
            DynRaw d;
            if (!readDyn(l.dv, d)) continue;
            auto c = strCache_.find(d.object);
            if (c == strCache_.end()) c = strCache_.emplace(d.object, readString(d.object).value_or(std::string())).first;
            if (c->second == want.text) { found = &l; break; }
        }
        if (!found) return refuse("the game has no such text to point at (Wolkner can only use text the game's scripts contain).", false);
        done = pointAt(found->dv, found);
        r.message = "pointed at an existing \"" + want.text + "\"";
    } else if (want.type == VarType::Number) {
        int users = 0;
        for (const auto& x : vars_) users += x.valueDv == v.valueDv;
        if (!v.readOnly && users <= 1) {
            int32_t noHash = -1;   // DynValue caches its hash code; drop it
            done = mem_.write(v.valueDv + DV_NUMBER, &want.number, 8) && mem_.write(v.valueDv + DV_HASH, &noHash, 4);
            r.message = "written in place";
        } else {
            updateLiterals();
            double n = want.number == 0.0 ? 0.0 : want.number;
            uint64_t bits;
            std::memcpy(&bits, &n, 8);
            auto f = lit_.numbers.find(bits);
            if (f == lit_.numbers.end())
                return refuse(v.readOnly ? "the game has no " + shown + " to point at."
                                         : "its value is shared with another variable.", true);
            done = pointAt(f->second.dv, &f->second);
            if (!done) {
                // The code changed under us; re-read it once.
                lit_ = LiteralIndex{};
                updateLiterals();
                f = lit_.numbers.find(bits);
                if (f == lit_.numbers.end()) return refuse("the game has no " + shown + " to point at.", true);
                done = pointAt(f->second.dv, &f->second);
            }
            r.message = "pointed at the game's constant " + shown;
        }
    } else {
        r.message = "this value can't be edited";
        return r;
    }
    if (!done) { r.message = "write failed" + (mem_.lastError().empty() ? std::string() : ": " + mem_.lastError()); return r; }

    // Read it back through the table.
    refreshLocked();
    auto it2 = index_.find(name);
    if (it2 == index_.end() || vars_[it2->second].value != want) {
        r.message = "the game overwrote the value right away";
        return r;
    }
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------------------
// Accessors

bool Scanner::located() const { std::lock_guard<std::mutex> g(mtx_); return located_; }
uint64_t Scanner::generation() const { std::lock_guard<std::mutex> g(mtx_); return generation_; }
std::string Scanner::lastEvent() const { std::lock_guard<std::mutex> g(mtx_); return lastEvent_; }

std::vector<std::string> Scanner::names() const {
    std::lock_guard<std::mutex> g(mtx_);
    std::vector<std::string> out;
    out.reserve(vars_.size());
    for (const auto& v : vars_) out.push_back(v.name);
    return out;
}

std::vector<VarValue> Scanner::values() const {
    std::lock_guard<std::mutex> g(mtx_);
    std::vector<VarValue> out;
    out.reserve(vars_.size());
    for (const auto& v : vars_) out.push_back(v.value);
    return out;
}

std::optional<VarValue> Scanner::value(const std::string& name) const {
    std::lock_guard<std::mutex> g(mtx_);
    auto it = index_.find(name);
    if (it == index_.end()) return std::nullopt;
    return vars_[it->second].value;
}

std::string Scanner::describeAnchors() const {
    std::lock_guard<std::mutex> g(mtx_);
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "root 0x%llx engine 0x%llx script 0x%llx globals 0x%llx table 0x%llx list 0x%llx count %d",
                  (unsigned long long)a_.root, (unsigned long long)a_.engine, (unsigned long long)a_.script,
                  (unsigned long long)a_.globals, (unsigned long long)a_.table, (unsigned long long)a_.list, a_.count);
    std::string out = buf;
    if (lit_.script == a_.script && lit_.scanned)
        out += " | literals: " + std::to_string(lit_.scanned) + " instructions, " + std::to_string(lit_.numbers.size())
             + " distinct numbers, " + std::to_string(lit_.strings.size()) + " texts"
             + (lit_.trueDv && lit_.falseDv ? ", true/false found" : ", true/false NOT found");
    return out;
}

std::string Scanner::formatValue(const VarValue& v) {
    switch (v.type) {
    case VarType::Bool: return v.number != 0.0 ? "true" : "false";
    case VarType::Number: {
        if (std::isfinite(v.number) && v.number == std::trunc(v.number) && std::fabs(v.number) < 1e15) {
            char b[32]; std::snprintf(b, sizeof(b), "%lld", (long long)v.number); return b;
        }
        char b[64]; std::snprintf(b, sizeof(b), "%.10g", v.number); return b;
    }
    case VarType::String: return v.text;
    case VarType::Nil: return "nil";
    default: return "?";
    }
}

std::optional<VarValue> Scanner::parseValue(const std::string& text, VarType type) {
    std::string t = text;
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
    size_t s = 0;
    while (s < t.size() && (t[s] == ' ' || t[s] == '\t')) ++s;
    t = t.substr(s);
    VarValue v;
    v.type = type;
    if (type == VarType::Bool) {
        std::string l;
        for (char c : t) l.push_back((char)std::tolower((unsigned char)c));
        if (l == "true" || l == "1" || l == "yes" || l == "on") v.number = 1.0;
        else if (l == "false" || l == "0" || l == "no" || l == "off") v.number = 0.0;
        else return std::nullopt;
        return v;
    }
    if (type == VarType::Number) {
        if (t.empty()) return std::nullopt;
        char* end = nullptr;
        double d = std::strtod(t.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(d)) return std::nullopt;
        v.number = d;
        return v;
    }
    if (type == VarType::String) { v.text = text; return v; }
    return std::nullopt;
}
