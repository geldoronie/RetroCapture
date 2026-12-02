#!/usr/bin/env python3
"""Resolve the "main thread stack" lines the main-thread watchdog writes to
retrocapture.log on Windows ("#N retrocapture.exe+0x1234") into function
names, using the symbol table of the exact retrocapture.exe that produced
the log (the release installer ships it unstripped; extract it with
`7z x RetroCapture-<ver>-windows-x86_64-Setup.exe bin/retrocapture.exe`).

Usage: tools/resolve-windows-stack.py <retrocapture.exe> <retrocapture.log>
Needs binutils' nm and objdump with PE support (stock Linux binutils has it).
"""
import bisect
import re
import subprocess
import sys


def image_base(exe):
    out = subprocess.run(["objdump", "-p", exe], capture_output=True, text=True, check=True).stdout
    m = re.search(r"^ImageBase\s+([0-9a-fA-F]+)", out, re.M)
    return int(m.group(1), 16) if m else 0x400000


def load_symbols(exe):
    out = subprocess.run(["nm", "-C", "--defined-only", exe], capture_output=True, text=True, check=True).stdout
    syms = []
    for line in out.splitlines():
        parts = line.split(" ", 2)
        if len(parts) == 3 and parts[1] in ("T", "t"):
            try:
                syms.append((int(parts[0], 16), parts[2].strip()))
            except ValueError:
                pass
    syms.sort()
    return syms


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    exe, log = sys.argv[1], sys.argv[2]
    base = image_base(exe)
    syms = load_symbols(exe)
    addrs = [a for a, _ in syms]
    frame = re.compile(r"#(\d+)\s+retrocapture\.exe\+0x([0-9a-fA-F]+)")
    with open(log, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = frame.search(line)
            if not m:
                if "Main thread" in line or re.search(r"#\d+\s", line):
                    print(line.rstrip())
                continue
            # Return addresses point just past the call: look up pc - 1.
            pc = base + int(m.group(2), 16) - 1
            i = bisect.bisect_right(addrs, pc) - 1
            name = syms[i][1] if i >= 0 else "?"
            print(f"    #{m.group(1)} retrocapture.exe+0x{m.group(2)}  {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
