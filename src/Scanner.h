#pragma once

#include "ProcessMem.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// Suzerain 4.0 keeps every story variable in one MoonSharp Lua table, the
// global `Variable`, keyed by the full name: Variable["BaseGame.Economy"].
// The Scanner finds that table in the game's IL2CPP heap, lists its entries,
// keeps them in step with the game, and reads and writes their values.
//
// Object layouts (IL2CPP, x64; MoonSharp 2.0 and .NET collections as shipped
// with Suzerain 4.0.0.1.218):
//   DynValue           +0x18 bool m_ReadOnly, +0x20 double m_Number,
//                      +0x28 object m_Object, +0x30 DataType m_Type
//   Table              +0x18 LinkedList<TablePair> m_Values, +0x38 Script m_Owner
//   LinkedList<T>      +0x10 head, +0x18 int count
//   LinkedListNode<T>  +0x10 list, +0x18 next, +0x20 prev,
//                      +0x28 TablePair { DynValue key; DynValue value; }
//   Script             +0x28 Table m_GlobalTable
//   LuaEngine          +0x10 Script _lua
//   System.String      +0x10 int length, +0x14 UTF-16 chars

enum class VarType : uint8_t { Nil, Bool, Number, String, Other };

struct VarValue {
    VarType type = VarType::Nil;
    double number = 0.0;   // Bool: 1 or 0
    std::string text;      // String only

    bool operator==(const VarValue& o) const {
        return type == o.type && number == o.number && text == o.text;
    }
    bool operator!=(const VarValue& o) const { return !(*this == o); }
};

struct WriteResult {
    bool ok = false;
    std::string message;   // why it failed, or how the value was written
};

class Scanner {
public:
    using ProgressFn = std::function<void(const std::string&)>;

    enum class Health {
        Ok,        // every cached anchor checked out
        Rebuilt,   // the game replaced or reshaped the table; re-read by name from the live one
        Lost,      // the anchors no longer lead anywhere; a full locate() is needed
    };

    explicit Scanner(ProcessMem& mem, ProgressFn progress = {});

    // Full heap scan: finds the live `Variable` table and the objects that own
    // it. Slow (seconds); safe to run on a worker thread. Returns false if the
    // table isn't there (game still at the main menu, or not Suzerain 4.x).
    bool locate();

    // Cheap check, run once per poll: follows the ownership chain from the most
    // stable anchor down to every entry, re-reads the entries by name if the
    // game swapped anything, then reads every value.
    Health refresh();

    bool located() const;
    uint64_t generation() const;            // bumps whenever the variable list changes
    std::vector<std::string> names() const; // sorted by name
    std::vector<VarValue> values() const;   // aligned with names()
    std::optional<VarValue> value(const std::string& name) const;

    // Writes a value of the variable's current type. Never mutates a value
    // object the game may share (see Scanner.cpp for the rules).
    WriteResult write(const std::string& name, const VarValue& v);

    // One line about what the last refresh() had to do (empty when nothing).
    std::string lastEvent() const;
    std::string describeAnchors() const;

    static std::string formatValue(const VarValue& v);
    // Parses text for a variable of the given type. Bool accepts true/false/1/0/yes/no/on/off.
    static std::optional<VarValue> parseValue(const std::string& text, VarType type);

private:
    struct Var {
        std::string name;
        uint64_t node = 0;      // LinkedListNode<TablePair>: stable while the key stays in the table
        uint64_t keyDv = 0;     // key DynValue (replaced on every set)
        uint64_t keyStr = 0;    // the System.String it holds
        uint64_t valueDv = 0;   // value DynValue (replaced on every set)
        bool readOnly = false;
        VarValue value;
    };

    struct Anchors {
        uint64_t root = 0;      // VeinsRuntimeManager's static slot holding the LuaEngine (0 if not found)
        uint64_t engine = 0;    // LuaEngine
        uint64_t script = 0;    // MoonSharp Script
        uint64_t globals = 0;   // Script.m_GlobalTable
        uint64_t varNode = 0;   // the globals' node for the key "Variable"
        uint64_t table = 0;     // the Variable table
        uint64_t list = 0;      // its m_Values linked list
        int32_t count = 0;
        uint64_t tableKlass = 0, nodeKlass = 0, dynKlass = 0;
    };

    struct DynRaw {
        uint64_t klass = 0;
        bool readOnly = false;
        double number = 0.0;
        uint64_t object = 0;
        int32_t type = -1;
    };

    // A constant of the live engine's compiled Lua code: Code[index] is the
    // Instruction `instr`, whose Value is the read-only DynValue `dv`.
    struct Literal { uint64_t instr = 0, dv = 0; uint32_t index = 0; };
    struct LiteralIndex {
        uint64_t script = 0, bytecode = 0;   // the Script and ByteCode it was read from
        uint64_t instrKlass = 0;             // Il2CppClass of Instruction, checked once by name
        uint32_t scanned = 0;                // Code[0, scanned) is indexed
        std::unordered_map<uint64_t, Literal> numbers;   // by the double's bits
        std::vector<Literal> strings;
        uint64_t trueDv = 0, falseDv = 0;    // DynValue.True / DynValue.False (static, permanent)
    };

    // Everything below expects mtx_ held (or runs on private state).
    Health refreshLocked();
    bool rebuildFrom(uint64_t table, Anchors& a, std::vector<Var>& vars, std::string& why);
    bool followChain(Anchors& a, std::string& why);
    uint64_t findStaticRoot(const std::vector<Region>& writable);
    std::optional<uint64_t> findKeyInTable(uint64_t table, const std::string& key, uint64_t* nodeOut);
    bool readDyn(uint64_t addr, DynRaw& out) const;
    std::optional<std::string> readString(uint64_t addr, int maxChars = 4096) const;
    std::string className(uint64_t obj) const;
    static VarValue toValue(const DynRaw& d);
    void reindex();
    void updateLiterals();
    bool literalLive(const Literal& l) const;

    std::vector<uint64_t> scanNeedle(const std::vector<Region>& regions, const std::vector<uint8_t>& needle);
    std::vector<uint64_t> scanValues(const std::vector<Region>& regions, std::vector<uint64_t> values);

    void report(const std::string& msg);

    ProcessMem& mem_;
    ProgressFn progress_;

    mutable std::mutex mtx_;
    Anchors a_;
    std::vector<Var> vars_;
    std::unordered_map<std::string, size_t> index_;
    std::unordered_map<uint64_t, std::string> strCache_;  // string object -> text (string values)
    uint64_t generation_ = 0;
    bool located_ = false;
    uint64_t rootSlot_ = 0;     // address of VeinsRuntimeManager._lua; never moves while the process lives
    std::string lastEvent_;
    LiteralIndex lit_;
};
