// wolkner-cli: the Scanner without the GUI, for checking it against a running game.
//
//   wolkner-cli list [TEXT]             every variable whose name contains TEXT, with its value
//   wolkner-cli get NAME...             values
//   wolkner-cli set NAME VALUE...       write (pairs)
//   wolkner-cli session [NAME...]       stay attached: refresh once a second, print every change
//                                       of the named variables and every re-anchoring; read
//                                       commands from stdin: get NAME | set NAME VALUE |
//                                       anchors | quit
#include "ProcessMem.h"
#include "Scanner.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

static std::string stamp() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    char b[16];
    std::strftime(b, sizeof(b), "%H:%M:%S", std::localtime(&t));
    return b;
}

static const char* typeName(VarType t) {
    switch (t) {
    case VarType::Bool: return "bool";
    case VarType::Number: return "number";
    case VarType::String: return "text";
    case VarType::Nil: return "nil";
    default: return "other";
    }
}

static void doSet(Scanner& s, const std::string& name, const std::string& text) {
    auto cur = s.value(name);
    if (!cur) { std::printf("%s set %s: no such variable\n", stamp().c_str(), name.c_str()); return; }
    auto v = Scanner::parseValue(text, cur->type);
    if (!v) { std::printf("%s set %s: '%s' is not a %s\n", stamp().c_str(), name.c_str(), text.c_str(), typeName(cur->type)); return; }
    auto t0 = std::chrono::steady_clock::now();
    auto r = s.write(name, *v);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%s set %s = %s: %s (%s, %.1f ms)\n", stamp().c_str(), name.c_str(), text.c_str(),
                r.ok ? "OK" : "FAILED", r.message.c_str(), ms);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::string cmd = argc > 1 ? argv[1] : "list";
    std::vector<std::string> args(argv + (argc > 1 ? 2 : 1), argv + argc);

    auto pid = ProcessMem::findPidByName("Suzerain.exe");
    if (!pid) { std::printf("Suzerain.exe not running\n"); return 1; }
    ProcessMem mem;
    if (!mem.attach(*pid)) { std::printf("attach failed: %s\n", mem.lastError().c_str()); return 2; }

    auto t0 = std::chrono::steady_clock::now();
    Scanner scanner(mem, [t0](const std::string& m) { std::printf("  %6.2fs %s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), m.c_str()); });
    if (!scanner.locate()) return 3;
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    auto names = scanner.names();
    auto values = scanner.values();
    int nb = 0, nn = 0, ns = 0;
    for (auto& v : values) { nb += v.type == VarType::Bool; nn += v.type == VarType::Number; ns += v.type == VarType::String; }
    std::printf("PID %d: %zu variables (%d true/false, %d numbers, %d text) in %.2f s\n%s\n", *pid, names.size(),
                nb, nn, ns, secs, scanner.describeAnchors().c_str());

    if (cmd == "list") {
        std::string f = args.empty() ? "" : args[0];
        for (size_t i = 0; i < names.size(); ++i)
            if (names[i].find(f) != std::string::npos)
                std::printf("%-70s %-6s %s\n", names[i].c_str(), typeName(values[i].type), Scanner::formatValue(values[i]).c_str());
        return 0;
    }
    if (cmd == "get") {
        for (auto& n : args) {
            auto v = scanner.value(n);
            std::printf("%-70s %s\n", n.c_str(), v ? Scanner::formatValue(*v).c_str() : "(no such variable)");
        }
        return 0;
    }
    if (cmd == "set") {
        for (size_t i = 0; i + 1 < args.size(); i += 2) doSet(scanner, args[i], args[i + 1]);
        return 0;
    }
    if (cmd != "session") { std::printf("unknown command %s\n", cmd.c_str()); return 4; }

    // session
    std::mutex qm;
    std::queue<std::string> lines;
    std::atomic<bool> eof(false);
    std::thread reader([&] {
        std::string line;
        while (std::getline(std::cin, line)) { std::lock_guard<std::mutex> g(qm); lines.push(line); }
        eof = true;
    });
    reader.detach();

    std::vector<std::string> watch = args;
    std::vector<std::string> last(watch.size());
    uint64_t gen = scanner.generation();
    std::string lastAnchors = scanner.describeAnchors();
    int ticks = 0;
    for (;;) {
        auto tick = std::chrono::steady_clock::now();
        auto h = scanner.refresh();
        auto ev = scanner.lastEvent();
        if (h == Scanner::Health::Lost) {
            std::printf("%s LOST: %s; re-scanning\n", stamp().c_str(), ev.c_str());
            if (!scanner.locate()) { std::printf("%s re-scan failed\n", stamp().c_str()); }
        } else if (h == Scanner::Health::Rebuilt) {
            std::printf("%s REBUILT: %s\n", stamp().c_str(), ev.c_str());
        }
        auto anchors = scanner.describeAnchors();
        if (anchors != lastAnchors) { std::printf("%s anchors now %s\n", stamp().c_str(), anchors.c_str()); lastAnchors = anchors; }
        if (scanner.generation() != gen) {
            gen = scanner.generation();
            std::printf("%s variable list changed: %zu variables\n", stamp().c_str(), scanner.names().size());
        }
        for (size_t i = 0; i < watch.size(); ++i) {
            auto v = scanner.value(watch[i]);
            std::string s = v ? Scanner::formatValue(*v) : "(missing)";
            if (s != last[i]) { std::printf("%s %s = %s\n", stamp().c_str(), watch[i].c_str(), s.c_str()); last[i] = s; }
        }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tick).count();
        if (++ticks % 60 == 1) std::printf("%s tick %d: refresh %.1f ms\n", stamp().c_str(), ticks, ms);

        // Commands, then sleep out the second.
        auto until = tick + std::chrono::seconds(1);
        do {
            std::string line;
            {
                std::lock_guard<std::mutex> g(qm);
                if (!lines.empty()) { line = lines.front(); lines.pop(); }
            }
            if (!line.empty()) {
                std::istringstream is(line);
                std::string c, n, rest;
                is >> c >> n;
                std::getline(is, rest);
                if (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
                if (c == "quit") return 0;
                if (c == "anchors") std::printf("%s %s\n", stamp().c_str(), scanner.describeAnchors().c_str());
                else if (c == "get") {
                    auto v = scanner.value(n);
                    std::printf("%s get %s = %s\n", stamp().c_str(), n.c_str(), v ? Scanner::formatValue(*v).c_str() : "(missing)");
                } else if (c == "set") doSet(scanner, n, rest);
                else std::printf("%s ? %s\n", stamp().c_str(), line.c_str());
                continue;
            }
            if (eof && lines.empty()) {} // keep polling even without stdin
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        } while (std::chrono::steady_clock::now() < until);
    }
}
