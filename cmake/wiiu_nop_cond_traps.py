#!/usr/bin/env python3
"""Replace conditional trap instructions (tw/twi with TO != 31) in a PowerPC ELF with nop.

Cemu 2.6 hangs a thread that executes a conditional trap, even one whose
condition is false. Our own code is built with -fno-if-conversion so GCC does not
emit them, but prebuilt libraries (libcafeglsl.a, for one) still contain them.
A conditional trap only fires on undefined behaviour, so on hardware a nop is
equivalent for a correct program. Unconditional traps (__builtin_trap) are kept.

Usage: wiiu_nop_cond_traps.py <file.elf>   (patched in place)
"""
import struct
import sys

SHT_PROGBITS = 1
SHF_EXECINSTR = 0x4
NOP = 0x60000000


def is_cond_trap(word: int) -> bool:
    op = word >> 26
    to = (word >> 21) & 0x1F
    if op == 3:  # twi
        return to != 31 and to != 0
    if op == 31 and ((word >> 1) & 0x3FF) == 4:  # tw
        return to != 31 and to != 0
    return False


def main() -> int:
    path = sys.argv[1]
    with open(path, "rb") as f:
        data = bytearray(f.read())
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 2:
        print(f"{path}: not a 32-bit big-endian ELF", file=sys.stderr)
        return 1
    shoff, = struct.unpack_from(">I", data, 0x20)
    shentsize, shnum = struct.unpack_from(">HH", data, 0x2E)
    patched = 0
    for i in range(shnum):
        base = shoff + i * shentsize
        _, sh_type, sh_flags, _, sh_offset, sh_size = struct.unpack_from(">IIIIII", data, base)
        if sh_type != SHT_PROGBITS or not (sh_flags & SHF_EXECINSTR):
            continue
        for off in range(sh_offset, sh_offset + sh_size - 3, 4):
            word, = struct.unpack_from(">I", data, off)
            if is_cond_trap(word):
                struct.pack_into(">I", data, off, NOP)
                patched += 1
    if patched:
        with open(path, "wb") as f:
            f.write(data)
    print(f"{path}: {patched} conditional trap(s) replaced with nop")
    return 0


if __name__ == "__main__":
    sys.exit(main())
