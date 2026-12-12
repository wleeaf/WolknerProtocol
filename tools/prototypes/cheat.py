#!/usr/bin/env python3
"""
Suzerain runtime variable editor — metadata-aware.

Discovers every game variable stored as a Language.Lua.LuaNumber in the live
Lua environment (budget, personal wealth, HUD stat caps, counters, etc.) and
lets you list/get/set any of them. No narrowing, no guessing.

Run: sudo python3 cheat.py
Must launch Suzerain first and be past the main menu (so game state is loaded).

REPL commands:
  list [pattern]          show variables (optional substring filter)
  get <key>               read current value
  set <key> <number>      write a new value to the live LuaNumber
  refresh                 re-scan memory (use if discovery feels stale)
  help
  quit
"""

from __future__ import annotations

import os
import re
import struct
import sys
import time
from dataclasses import dataclass
from collections import Counter


MAPS_LINE = re.compile(r"([0-9a-f]+)-([0-9a-f]+)\s+(\S+)\s+\S+\s+\S+\s+\S+\s*(.*)")
SKIP_PATHS = {"[vvar]", "[vsyscall]", "[vdso]"}
CHUNK = 16 * 1024 * 1024
KEY_PREFIXES = ("BaseGame.", "RiziaDLC.", "GameCondition.", "SuzVar.")


@dataclass
class Region:
    start: int
    end: int
    perms: str
    path: str

    @property
    def size(self) -> int:
        return self.end - self.start


def find_pid(name: str = "Suzerain.exe") -> int | None:
    for e in os.listdir("/proc"):
        if not e.isdigit():
            continue
        try:
            with open(f"/proc/{e}/comm") as f:
                if f.read().strip() == name:
                    return int(e)
        except OSError:
            continue
    return None


def read_maps(pid: int) -> tuple[list[Region], list[Region]]:
    r_regions, w_regions = [], []
    with open(f"/proc/{pid}/maps") as f:
        for line in f:
            m = MAPS_LINE.match(line)
            if not m:
                continue
            s = int(m.group(1), 16)
            e = int(m.group(2), 16)
            perms = m.group(3)
            path = m.group(4).strip()
            if s >= e or path in SKIP_PATHS:
                continue
            reg = Region(s, e, perms, path)
            if "r" in perms:
                r_regions.append(reg)
            if "w" in perms:
                w_regions.append(reg)
    return r_regions, w_regions


class Mem:
    def __init__(self, pid: int):
        self.pid = pid
        self.fd = os.open(f"/proc/{pid}/mem", os.O_RDWR)

    def read(self, addr: int, n: int) -> bytes:
        try:
            os.lseek(self.fd, addr, 0)
            return os.read(self.fd, n)
        except OSError:
            return b""

    def write(self, addr: int, data: bytes) -> bool:
        try:
            os.lseek(self.fd, addr, 0)
            return os.write(self.fd, data) == len(data)
        except OSError:
            return False

    def close(self):
        try:
            os.close(self.fd)
        except OSError:
            pass

    def iter_chunks(self, region: Region, size: int = CHUNK):
        base, remaining = region.start, region.size
        while remaining > 0:
            try:
                os.lseek(self.fd, base, 0)
                data = os.read(self.fd, min(size, remaining))
            except OSError:
                return
            if not data:
                return
            yield base, data
            base += len(data)
            remaining -= len(data)

    def scan_bytes(self, needle: bytes, regions: list[Region]) -> list[int]:
        hits = []
        for r in regions:
            for base, data in self.iter_chunks(r):
                i = 0
                while True:
                    j = data.find(needle, i)
                    if j < 0:
                        break
                    hits.append(base + j)
                    i = j + 1
        return hits


def read_csharp_string(mem: Mem, addr: int, max_chars: int = 128) -> str | None:
    """Read an IL2CPP System.String at addr. Layout: [type_ptr(8)][monitor(8)][length(4)][UTF-16 chars]."""
    hdr = mem.read(addr, 20)
    if len(hdr) < 20:
        return None
    length = struct.unpack("<i", hdr[16:20])[0]
    if length < 0 or length > max_chars:
        return None
    raw = mem.read(addr + 20, length * 2)
    if len(raw) < length * 2:
        return None
    try:
        return raw.decode("utf-16-le")
    except Exception:
        return None


def detect_luanumber_type_ptr(mem: Mem, w_regions: list[Region]) -> int | None:
    """Find the LuaNumber type pointer by clustering LuaNumber-shaped candidates.

    A LuaNumber object has [type_ptr(8)][monitor(8)][double value]. Any 8-byte
    aligned position holding a finite, non-zero, sane double preceded by a
    consistent type_ptr is a candidate. The most common type_ptr wins.
    """
    counts: Counter = Counter()
    seen = 0
    for r in w_regions:
        if seen > 80_000:
            break
        for base, data in mem.iter_chunks(r):
            if seen > 80_000:
                break
            # We look at positions where offset >= 16 (so we can read the preceding type_ptr).
            for off in range(16, len(data) - 7, 8):
                d = struct.unpack("<d", data[off:off + 8])[0]
                # A plausible LuaNumber value: a regular finite double in a game-state range.
                # (Most Suzerain variables are small ints stored as doubles.)
                if d != d or abs(d) > 1e6 or d == 0.0:
                    continue
                if d != int(d):
                    continue  # Suzerain uses integer-valued doubles
                tp = struct.unpack("<Q", data[off - 16:off - 8])[0]
                if tp < 0x100000 or tp > 0x00008000_00000000:
                    continue
                counts[tp] += 1
                seen += 1
    if not counts:
        return None
    return counts.most_common(1)[0][0]


class VariableEntry:
    __slots__ = ("name", "sys_str_addr", "entry_key_slot", "luanumber_addr")

    def __init__(self, name: str, sys_str_addr: int, entry_key_slot: int, luanumber_addr: int):
        self.name = name
        self.sys_str_addr = sys_str_addr
        self.entry_key_slot = entry_key_slot
        self.luanumber_addr = luanumber_addr

    def __repr__(self):
        return f"{self.name}@LuaNumber(0x{self.luanumber_addr:x})"


def enumerate_variables(mem: Mem, r_regions: list[Region], w_regions: list[Region],
                        luanumber_tp: int) -> dict[str, VariableEntry]:
    """Walk memory once; find dict entries where
       [key_ptr → System.String or LuaString with known prefix][value_ptr → LuaNumber]."""
    print(f"[.] enumerating game variables (this takes ~2 min)...")
    start = time.time()

    # Step 1: collect every System.String object in readable memory whose content starts
    # with one of our known key prefixes. Scan for each prefix encoded as UTF-16 and
    # back up to the string header.
    prefix_patterns = [p.encode("utf-16-le") for p in KEY_PREFIXES]
    sys_str_to_name: dict[int, str] = {}
    for pat in prefix_patterns:
        for hit in mem.scan_bytes(pat, r_regions):
            obj_start = hit - 20
            name = read_csharp_string(mem, obj_start)
            if name and any(name.startswith(p) for p in KEY_PREFIXES):
                sys_str_to_name[obj_start] = name

    print(f"[.] found {len(sys_str_to_name)} System.String objects with known prefixes")

    # Step 2: find LuaString wrappers. A LuaString has its Text field (ptr to System.String)
    # at offset +16. Scan for 8-byte aligned pointers that equal a known System.String
    # address; each such pointer position minus 16 is a LuaString object address.
    key_addr_to_name: dict[int, str] = dict(sys_str_to_name)
    sys_addr_set = set(sys_str_to_name.keys())
    for r in r_regions:
        for base, data in mem.iter_chunks(r):
            L = len(data) - (len(data) % 8)
            for i, (ptr,) in enumerate(struct.iter_unpack("<Q", data[:L])):
                if ptr in sys_addr_set:
                    # The LuaString object base is at this position - 16 IF this position
                    # is the Text field (offset +16 within LuaString). Validate by reading
                    # type_ptr at the candidate base — skip if clearly not an object.
                    lua_str_base = base + i*8 - 16
                    if lua_str_base < 0x1000:
                        continue
                    name = sys_str_to_name[ptr]
                    key_addr_to_name[lua_str_base] = name

    print(f"[.] total key addresses (System.String + LuaString): {len(key_addr_to_name)}")

    # Step 3: single pass through writable memory. For every 8-byte aligned position,
    # check if the preceding 8 bytes is one of our known key addresses. If yes, the
    # current 8 bytes is a value_ptr; verify it points to a LuaNumber.
    name_to_entry: dict[str, VariableEntry] = {}
    sys_str_set = set(key_addr_to_name.keys())

    for r in w_regions:
        for base, data in mem.iter_chunks(r):
            L = len(data) - (len(data) % 8)
            for i, (ptr,) in enumerate(struct.iter_unpack("<Q", data[:L])):
                if ptr < 0x100000:
                    continue
                # Does this position hold a pointer to a LuaNumber?
                # Quick reject: if it's not in a plausible heap range, skip.
                if ptr > 0x00008000_00000000:
                    continue
                # Read preceding 8 bytes for key_ptr.
                if i*8 < 8:
                    prev_bytes = mem.read(base + i*8 - 8, 8)
                    if len(prev_bytes) < 8:
                        continue
                    key_ptr = struct.unpack("<Q", prev_bytes)[0]
                else:
                    key_ptr = struct.unpack("<Q", data[i*8 - 8:i*8])[0]
                if key_ptr not in sys_str_set:
                    continue
                # Confirm the value_ptr points to a LuaNumber (type_ptr matches).
                hdr = mem.read(ptr, 8)
                if len(hdr) < 8:
                    continue
                if struct.unpack("<Q", hdr)[0] != luanumber_tp:
                    continue
                name = key_addr_to_name[key_ptr]
                # Prefer earliest-found; skip duplicates.
                if name not in name_to_entry:
                    name_to_entry[name] = VariableEntry(
                        name=name,
                        sys_str_addr=key_ptr,
                        entry_key_slot=base + i*8 - 8,
                        luanumber_addr=ptr,
                    )

    elapsed = time.time() - start
    print(f"[+] discovered {len(name_to_entry)} live numeric variables in {elapsed:.1f}s")
    return name_to_entry


def get_value(mem: Mem, entry: VariableEntry) -> float:
    raw = mem.read(entry.luanumber_addr + 16, 8)
    if len(raw) < 8:
        return float("nan")
    return struct.unpack("<d", raw)[0]


def set_value(mem: Mem, entry: VariableEntry, new_val: float) -> bool:
    return mem.write(entry.luanumber_addr + 16, struct.pack("<d", float(new_val)))


def fmt_value(v: float) -> str:
    if v != v:
        return "NaN"
    return f"{int(v)}" if v == int(v) else f"{v}"


def repl():
    if os.geteuid() != 0:
        sys.exit("run as root: sudo python3 cheat.py")
    pid = find_pid()
    if pid is None:
        sys.exit("Suzerain.exe not running — launch the game first")
    print(f"[+] Suzerain PID {pid}")
    mem = Mem(pid)
    r_regions, w_regions = read_maps(pid)
    print(f"[+] {len(r_regions)} readable regions, {len(w_regions)} writable")

    print("[.] detecting LuaNumber type_ptr...")
    tp = detect_luanumber_type_ptr(mem, w_regions)
    if tp is None:
        mem.close()
        sys.exit("[-] could not detect LuaNumber class pointer")
    print(f"[+] LuaNumber type_ptr = 0x{tp:x}")

    catalog = enumerate_variables(mem, r_regions, w_regions, tp)
    if not catalog:
        mem.close()
        sys.exit("[-] no variables found — is the game past the main menu?")

    print("\ntype 'help' for commands, 'quit' to exit")
    while True:
        try:
            line = input("\n> ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if not line:
            continue
        parts = line.split(maxsplit=2)
        cmd = parts[0].lower()

        if cmd in ("quit", "exit", "q"):
            break

        elif cmd == "help":
            print(__doc__)

        elif cmd == "list":
            pattern = parts[1] if len(parts) > 1 else ""
            items = [(k, v) for k, v in catalog.items() if pattern.lower() in k.lower()]
            items.sort()
            print(f"  {len(items)} match{'es' if len(items) != 1 else ''}:")
            for name, entry in items[:200]:
                val = get_value(mem, entry)
                print(f"    {name:55s} = {fmt_value(val)}")
            if len(items) > 200:
                print(f"  ... (truncated; use 'list <pattern>' to filter)")

        elif cmd == "get" and len(parts) >= 2:
            name = parts[1]
            if name not in catalog:
                # try substring match
                matches = [k for k in catalog if name.lower() in k.lower()]
                if len(matches) == 1:
                    name = matches[0]
                elif len(matches) == 0:
                    print(f"[-] no variable named '{parts[1]}'")
                    continue
                else:
                    print(f"[-] ambiguous: {len(matches)} matches. be more specific.")
                    for m in matches[:10]:
                        print(f"    {m}")
                    continue
            print(f"  {name} = {fmt_value(get_value(mem, catalog[name]))}")

        elif cmd == "set" and len(parts) >= 3:
            name = parts[1]
            try:
                new_val = float(parts[2])
            except ValueError:
                print(f"[-] '{parts[2]}' is not a number")
                continue
            if name not in catalog:
                matches = [k for k in catalog if name.lower() in k.lower()]
                if len(matches) == 1:
                    name = matches[0]
                elif len(matches) == 0:
                    print(f"[-] no variable named '{parts[1]}'")
                    continue
                else:
                    print(f"[-] ambiguous: {len(matches)} matches. be more specific.")
                    continue
            entry = catalog[name]
            before = get_value(mem, entry)
            ok = set_value(mem, entry, new_val)
            after = get_value(mem, entry)
            if ok and after == new_val:
                print(f"  {name}: {fmt_value(before)} -> {fmt_value(after)}")
            else:
                print(f"[-] write failed (readback={fmt_value(after)})")

        elif cmd == "refresh":
            catalog = enumerate_variables(mem, r_regions, w_regions, tp)

        else:
            print("unknown command — 'help' for usage")

    mem.close()


if __name__ == "__main__":
    repl()
