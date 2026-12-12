#!/usr/bin/env python3
"""
Probe: does Suzerain keep its game state as a string-keyed dictionary in memory?

If the save file keys (SuzVar.GovernmentBudget etc.) appear as literal ASCII in
the running process, we can build a cheat that edits by key name — no metadata
dumping needed.

Run: sudo python3 probe.py
"""

from __future__ import annotations

import os
import re
import struct
import sys


KEYS = [
    b"SuzVar.GovernmentBudget",
    b"SuzVar.PersonalWealth",
    b"RiziaDLC.Resources_Budget",
    b"RiziaDLC.Resources_Authority",
    b"RiziaDLC.Resources_Energy",
]

# Known in-game values right now (from the user).
KNOWN_VALUES = {"budget": 9, "personal_wealth": 4}

CHUNK = 16 * 1024 * 1024
SKIP_PATHS = {"[vvar]", "[vsyscall]", "[vdso]"}
MAPS_LINE = re.compile(r"([0-9a-f]+)-([0-9a-f]+)\s+(\S+)\s+\S+\s+\S+\s+\S+\s*(.*)")


def find_pid(name: str = "Suzerain.exe") -> int | None:
    for e in os.listdir("/proc"):
        if not e.isdigit():
            continue
        try:
            with open(f"/proc/{e}/comm") as f:
                if f.read().strip() == name:
                    return int(e)
        except OSError:
            pass
    return None


def read_maps(pid: int):
    regions = []
    with open(f"/proc/{pid}/maps") as f:
        for line in f:
            m = MAPS_LINE.match(line)
            if not m:
                continue
            start = int(m.group(1), 16)
            end = int(m.group(2), 16)
            perms = m.group(3)
            path = m.group(4).strip()
            if "r" not in perms or start == end or path in SKIP_PATHS:
                continue
            regions.append((start, end, perms, path))
    return regions


def scan_string(mem_fd: int, regions, needle: bytes) -> list[tuple[int, str]]:
    hits = []
    for start, end, perms, path in regions:
        base = start
        remaining = end - start
        while remaining > 0:
            try:
                os.lseek(mem_fd, base, os.SEEK_SET)
                data = os.read(mem_fd, min(CHUNK, remaining))
            except OSError:
                break
            if not data:
                break
            i = 0
            while True:
                j = data.find(needle, i)
                if j < 0:
                    break
                hits.append((base + j, f"{perms} {path or 'anon'}"))
                i = j + 1
            base += len(data)
            remaining -= len(data)
    return hits


def read_window(mem_fd: int, addr: int, before: int = 64, after: int = 192) -> bytes:
    try:
        os.lseek(mem_fd, addr - before, os.SEEK_SET)
        return os.read(mem_fd, before + after)
    except OSError:
        return b""


def find_int32(data: bytes, target: int) -> list[int]:
    needle = struct.pack("<i", target)
    out = []
    i = 0
    while True:
        j = data.find(needle, i)
        if j < 0:
            break
        out.append(j)
        i = j + 1
    return out


def hexdump(data: bytes, base: int = 0, cols: int = 16) -> str:
    lines = []
    for off in range(0, len(data), cols):
        chunk = data[off:off + cols]
        hx = " ".join(f"{b:02x}" for b in chunk)
        asc = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{base + off:012x}  {hx:<{cols*3}}  {asc}")
    return "\n".join(lines)


def main():
    if os.geteuid() != 0:
        sys.exit("run as root: sudo python3 probe.py")

    pid = find_pid()
    if pid is None:
        sys.exit("Suzerain.exe not running")
    print(f"[+] PID {pid}")

    mem_fd = os.open(f"/proc/{pid}/mem", os.O_RDONLY)
    regions = read_maps(pid)
    total_mb = sum(e - s for s, e, *_ in regions) // (1024 * 1024)
    print(f"[+] {len(regions)} readable regions ({total_mb} MB)")
    print()

    for key in KEYS:
        print(f"=== {key.decode()} ===")
        hits = scan_string(mem_fd, regions, key)
        print(f"  {len(hits)} hits")
        # Show up to 3
        for addr, label in hits[:3]:
            print(f"  @ 0x{addr:x}  ({label})")
            window_before = 96
            window_after = 256
            data = read_window(mem_fd, addr, before=window_before, after=window_after)
            if not data:
                print("    (couldn't read window)")
                continue
            print(hexdump(data, base=addr - window_before))
            # Scan for nearby known values
            for vname, vval in KNOWN_VALUES.items():
                offsets = find_int32(data, vval)
                if offsets:
                    rel = [o - window_before for o in offsets]
                    print(f"    int32={vval} ({vname}) at relative offsets: {rel}")
            print()

    os.close(mem_fd)


if __name__ == "__main__":
    main()
