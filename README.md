# WolknerProtocol

> Live-state editor for **Suzerain** by Torpor Games. Read and write any of the game's 17,000+ story variables while you play. Cross-platform native — Linux + Windows. Built in C++20 with Qt6.

<p align="center">
  <img src="resources/icons/serge.png" alt="Serge Wolkner" width="160">
</p>

<p align="center">
  <i>Named for the President's quietest, most loyal driver.</i>
</p>

---

## What this is

A native desktop tool that attaches to a running `Suzerain.exe` process, finds the game's live Lua variable table in its IL2CPP heap, and lets you read or rewrite any value through a polished GUI. No save-file editing, no game restarts — values change in real time, both directions.

It is **not** a generic memory scanner. The tool understands Suzerain's data model (since 4.0, the game's own story runtime on the MoonSharp Lua interpreter) and follows the same chain of objects the game uses, so values stay accurate even when Suzerain swaps out the underlying objects mid-play.

<p align="center">
  <img src="resources/demo.gif" alt="WolknerProtocol demo" width="900">
</p>

## Features

- **17,000+ live variables** found in about a second — every flag (`true`/`false`), counter, opinion, resource and text value the game tracks, for every campaign
- **1 Hz polling** — the table and the hero strip tick automatically as the game changes values
- **Editable in place** — double-click any value, type a new number (or `true`/`false`), hit Enter
- **Campaign-aware hero strip** — Sordland shows Budget · Wealth; Rizia shows Authority · Budget · Energy. It follows the campaign you're playing until you pick one yourself
- **Smart filter** — search by name (`budget`, `opinion`, `unrest`) or by value (`=5`, `>10`, `!=0`, `<=15`, `=true`)
- **Manual sort** — click a column to sort, rows hold their position afterwards (live updates never reshuffle the table)
- **Frameless window** — custom drag, minimise, close. Rounded corners, dark slate palette, fade-in animation, sliding mode toggle
- **Self-healing memory tracking** — turn changes, new campaigns and loaded saves (where the game builds a new Lua engine) are followed automatically; an edit made right after one lands in the table the game is using

## How it works

This was the interesting part. Brief tour:

1. **Reverse-engineered Suzerain's data model** with [Cpp2IL](https://github.com/SamboyCoding/Cpp2IL), which dumps IL2CPP metadata into readable C# pseudocode. Since 4.0 the game runs its story on its own runtime with [MoonSharp](https://www.moonsharp.org/) as the Lua interpreter. Every story variable is one entry of a single Lua table, the global `Variable`, keyed by its full name (`Variable["BaseGame.GovernmentBudget"]`).
2. **Anchored on something that never moves.** IL2CPP keeps a class's static fields in one block for the life of the process. The tool finds the `VeinsRuntimeManager` class by its name, takes its static block, and from the `_lua` field follows `LuaEngine → Script → globals → Variable`. That takes well under a second.
3. **Tracked each variable by its table entry.** A MoonSharp table keeps its entries in a linked list; each entry (`LinkedListNode<TablePair>`) stays put while its key is in the table, and holds the current key and value `DynValue`s. Every assignment the game makes puts a new value object in the entry, so the tool reads through the entry each time: `entry → DynValue → number, flag or text`.
4. **Re-checked the whole chain once a second.** Starting a campaign or loading a save makes the game build a new Lua engine and table. Each refresh follows the chain from the static anchor down; when a link has changed it re-reads every variable by name from the new table, and an entry that left the table or whose key no longer spells its name triggers the same re-read. All values are read in two batched reads (about 8 ms for 17,000 variables).
5. **Never changes what the game shares.** Many entries point at the same value object: every `true` is one shared object, and a read-only number or text is a constant of compiled Lua code, which may run again. Those are never modified. A number is written in place only when its object is writable and belongs to that variable alone (the usual case once the game has done arithmetic on it). Otherwise the entry is pointed at an object that already holds the wanted value and that the game keeps alive: the shared `true`/`false`, or a constant in the live engine's compiled code, re-checked right before the write. If no such object exists, the edit is refused with a message. Every write re-checks the chain first, so it lands in the live table.

The result: a small native binary that tracks every variable of the running game and keeps working across turns, new campaigns and loaded saves.

The command-line `wolkner-cli` (built alongside) uses the same scanner: `list [text]`, `get NAME…`, `set NAME VALUE…`, and `session NAME…`, which stays attached, prints every change and every re-anchoring, and takes `get`/`set` commands on stdin.

## Build

### Linux (native)

Requires Qt6 (≥ 6.2), CMake 3.20+, GCC 11+ or Clang 13+.

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
sudo setcap cap_sys_ptrace+ep build/wolknerprotocol   # one-time, lets it ptrace
./build/wolknerprotocol             # or ./build/wolknerprotocol --attach
```

### Windows (cross-compile from Linux)

The repo ships a CMake toolchain file for `mingw-w64`. Pull Qt for both targets via [`aqtinstall`](https://github.com/miurahr/aqtinstall):

```bash
sudo apt install mingw-w64 zip
python3 -m venv ~/aqt-env
~/aqt-env/bin/pip install aqtinstall
~/aqt-env/bin/aqt install-qt windows desktop 6.5.3 win64_mingw -O ~/qt-win
~/aqt-env/bin/aqt install-qt linux   desktop 6.5.3 gcc_64      -O ~/qt-host

cmake -B build-win \
    -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-mingw-w64.cmake \
    -DCMAKE_PREFIX_PATH=$HOME/qt-win/6.5.3/mingw_64 \
    -DQT_HOST_PATH=$HOME/qt-host/6.5.3/gcc_64 \
    -DCMAKE_BUILD_TYPE=Release
cmake --build build-win -j$(nproc)
```

Bundle the runtime DLLs alongside the .exe (Qt6Core/Gui/Widgets, the MinGW runtime, and the `platforms/qwindows.dll` plugin) — see `dist-win/` in the release artifacts for the layout.

### Windows (native)

Install Qt6 + MinGW via the Qt online installer, then:

```cmd
cmake -B build -G "MinGW Makefiles" -DCMAKE_PREFIX_PATH=C:/Qt/6.5.3/mingw_64
cmake --build build -j
windeployqt build\wolknerprotocol.exe
```

## Usage

1. Launch Suzerain (Steam works fine, native or Proton).
2. Get past the main menu — load a save or start a new campaign.
3. Run WolknerProtocol.
4. Click **Attach** (or start it with `--attach`). Finding the variables takes about a second.
5. Toggle **Sordland** ↔ **Rizia** to focus the hero strip on the relevant resources for your campaign.
6. Double-click any value — in the hero strip or in the variable table — to edit it.

The status bar shows `◆ Connected · PID … · N variables`, and says so when the tool has followed the game to a new Lua engine or table. Refresh forces a full re-scan; it should never be needed.

## Caveats

- **Single-player only.** Suzerain has no multiplayer or anti-cheat. This tool exists for personal enjoyment of a story-driven game; please don't repurpose it for online cheating elsewhere.
- **Defender will probably flag the Windows binary** as a HackTool. Whitelist the folder if you trust it. Linux package managers leave it alone.
- **Linux requires either `cap_sys_ptrace` on the binary or running as root** — the kernel's default `ptrace_scope=1` policy blocks reading other processes' memory otherwise.
- **Tested against Suzerain 4.0.0.1.218** (Unity 6, IL2CPP, MoonSharp) on Linux through Proton, in Sordland and Rizia campaigns (test runs had the Suzerain Story Kit installed; the variable table it reads is the game's own). Suzerain 3.x used a different Lua runtime; for it, use WolknerProtocol 1.0.0. A game update that renames `VeinsRuntimeManager` or reorders MoonSharp's fields would need the offsets in `Scanner.h` re-checked; if the class can't be found, the tool falls back to finding the `Variable` table by its key string.
- **Some edits are refused, by design.** The tool doesn't create objects in the game's memory. When a variable's value is a constant of the game's compiled code (most numbers right after loading a save, and any value a script assigned directly), it can only be set to a value that already exists as a constant in the running engine's code (about 60 distinct numbers in a Rizia game, mostly small whole numbers) or after the game has changed that variable itself. Otherwise the status bar says so, e.g. *Can't set Education to 205 yet: the game has no 205 to point at. Let the game change Education once, then try again.* Text can only be set to a text the game's scripts contain.
- **The game may overwrite edits.** Values the game recomputes (modifiers, totals) go back to the computed value at its next update, and a resource set beyond its range can be reset by the game (Rizia's Energy set above its maximum of 15 went to 0 in testing).

## Repo layout

```
suzerain-qt/
├── CMakeLists.txt
├── cmake/
│   └── toolchain-mingw-w64.cmake     ← Linux→Windows cross-compile recipe
├── resources/
│   ├── fonts.qrc                     ← Qt resource manifest
│   ├── fonts/                        ← Embedded Inter + JetBrains Mono
│   ├── icons/serge.png / serge.ico   ← Window/taskbar/.exe icons
│   └── wolknerprotocol.rc            ← Win32 resource file (icon + version)
└── src/
    ├── main.cpp                      ← QApplication + global QSS theme
    ├── MainWindow.{cpp,h}            ← Frameless GUI, hero strip, table, animations
    ├── ProcessMem.{cpp,h}            ← Cross-platform memory backend (batched reads)
    ├── Scanner.{cpp,h}               ← Finds, follows and edits the live Lua Variable table
    └── test_cli.cpp                  ← wolkner-cli: the scanner from the command line
```

## Credits

- **Game**: [Suzerain](https://torporgames.com/) by Torpor Games.
- **Serge Wolkner portrait**: [Suzerain Wiki](https://suzerain.wiki.gg/wiki/Serge_Wolkner).
- **Fonts**: [JetBrains Mono](https://github.com/JetBrains/JetBrainsMono) (OFL), [Inter](https://github.com/rsms/inter) (OFL).
- **IL2CPP dumping**: [Cpp2IL](https://github.com/SamboyCoding/Cpp2IL) by SamboyCoding.
- Built by [wleeaf](https://wleeaf.dev).

## License

MIT — see [LICENSE](LICENSE).

This project is not affiliated with or endorsed by Torpor Games. Suzerain is the property of Torpor Games.
