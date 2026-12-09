#!/usr/bin/env python3
"""Turn Wii U load addresses from the UDP log ([hang] frames, native frames) into functions.

  python wiiu/tools/symbolize.py <InstallCafeExceptionHandlers load address> addr...

The load address is in the log line "InstallCafeExceptionHandlers loaded at 0x...".
Addresses outside the game's code (Cafe OS, guest) are listed as such.
"""
import os
import subprocess
import sys

DEVKITPPC = os.environ.get("DEVKITPPC", "C:/devkitPro/opt/devkitpro/devkitPPC")
ELF = os.path.join(os.path.dirname(__file__), "..", "..", "build-wiiu-game", "WiiCompiled.elf")


def tool(name):
    return os.path.join(DEVKITPPC, "bin", "powerpc-eabi-" + name)


def main():
    loaded = int(sys.argv[1], 16)
    nm = subprocess.run([tool("nm"), "-C", ELF], capture_output=True, text=True).stdout
    linked = next(int(line.split()[0], 16) for line in nm.splitlines()
                  if "InstallCafeExceptionHandlers()" in line)
    offset = loaded - linked
    addresses = [int(a, 16) for a in sys.argv[2:]]
    inside = [a for a in addresses if 0x02000000 <= a - offset < 0x10000000]
    names = {}
    if inside:
        # A saved LR points after the call: look up the call itself.
        out = subprocess.run([tool("addr2line"), "-f", "-C", "-e", ELF] +
                             [hex(a - offset - 4) for a in inside], capture_output=True, text=True).stdout
        lines = out.splitlines()
        for i, a in enumerate(inside):
            names[a] = lines[2 * i]
    for a in addresses:
        print(f"{a:08x}  {names.get(a, '(outside the game: Cafe OS or guest)')[:140]}")


if __name__ == "__main__":
    main()
