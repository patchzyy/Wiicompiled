#!/usr/bin/env python3
"""Reports a profile.bin written by the Wii U sampling profiler (runtime/src/platform/wiiu/profiler_wiiu.cpp).

    python wiiu/tools/profile_report.py profile.bin build-wiiu-game/WiiCompiled.elf [--thread NAME] [--top N]

Prints per core which threads ran, then for the busiest thread (or --thread) the functions
with the most samples: self (the program counter) and inclusive (anywhere on the sampled stack).
Addresses outside the game's .elf are Cafe OS (coreinit, gx2, ...) and are labelled by range.
"""
import argparse
import bisect
import collections
import os
import struct
import subprocess

DEVKITPPC_BIN = os.path.join(os.environ.get("DEVKITPRO", "C:/devkitPro/opt/devkitpro"), "devkitPPC", "bin")
MAX_FRAMES = 8


def read_sample(data, pos, version):
    words = struct.unpack_from(">%dI" % (4 + MAX_FRAMES), data, pos)
    thread, pc, lr, depth = words[:4]
    state = depth >> 16 if version >= 2 else 2
    depth &= 0xFF
    return thread, pc, lr, words[4:4 + min(depth, MAX_FRAMES)], state


def read_profile(path):
    data = open(path, "rb").read()
    magic, version = struct.unpack_from(">2I", data, 0)
    if magic != 0x57435046 or version not in (1, 2, 3):
        raise SystemExit("not a version 1-3 profile.bin")
    size = 4 * (4 + MAX_FRAMES)
    if version == 3:
        # One block per sampled thread: core, thread, name, count, dropped, samples.
        interval, ntargets = struct.unpack_from(">2I", data, 8)
        pos = 16
        names, samples, dropped = {}, [], []
        for _ in range(ntargets):
            core, tid = struct.unpack_from(">2I", data, pos)
            names[tid] = data[pos + 8:pos + 40].split(b"\0", 1)[0].decode("latin1") or "?"
            count, drop = struct.unpack_from(">2I", data, pos + 40)
            pos += 48
            dropped.append(drop)
            for _ in range(count):
                thread, pc, lr, frames, state = read_sample(data, pos, version)
                pos += size
                samples.append((core, thread, pc, lr, frames, state))
        return interval, 3, names, samples, dropped
    magic, version, interval, cores, nthreads = struct.unpack_from(">5I", data, 0)
    pos = 20
    names = {}
    for _ in range(nthreads):
        tid = struct.unpack_from(">I", data, pos)[0]
        name = data[pos + 4:pos + 36].split(b"\0", 1)[0].decode("latin1") or "?"
        names[tid] = name
        pos += 36
    samples = []  # (core, thread, pc, lr, frames, state)
    dropped = []
    size = 4 * (4 + MAX_FRAMES)
    # Version 2 samples one thread on one core (the header's core field); version 1 had a block per core.
    for core in ([cores] if version == 2 else range(cores)):
        count, drop = struct.unpack_from(">2I", data, pos)
        pos += 8
        dropped.append(drop)
        for _ in range(count):
            words = struct.unpack_from(">%dI" % (4 + MAX_FRAMES), data, pos)
            pos += size
            thread, pc, lr, depth = words[:4]
            state = depth >> 16 if version == 2 else 2
            depth &= 0xFF
            samples.append((core, thread, pc, lr, words[4:4 + min(depth, MAX_FRAMES)], state))
    return interval, cores, names, samples, dropped


class Symbols:
    def __init__(self, elf):
        nm = os.path.join(DEVKITPPC_BIN, "powerpc-eabi-nm")
        out = subprocess.run([nm, "-C", "-n", "--defined-only", elf], capture_output=True, text=True).stdout
        self.addrs, self.names = [], []
        for line in out.splitlines():
            parts = line.split(" ", 2)
            # Code only: the .rpx text segment, not the import stubs the linker puts at 0xC0000000.
            if len(parts) == 3 and parts[1] in "tTwW" and int(parts[0], 16) < 0x10000000:
                self.addrs.append(int(parts[0], 16))
                self.names.append(parts[2])
        self.end = self.addrs[-1] + 0x10000 if self.addrs else 0

    def name(self, address):
        if not self.addrs or address < self.addrs[0] or address > self.end:
            if 0x01000000 <= address < 0x02000000:
                return "[cafe os %07x]" % (address & 0xFFF0000)
            return "[%08x]" % (address & 0xFFFFF000)
        return self.names[bisect.bisect_right(self.addrs, address) - 1]


def unslide(address, slide):
    # Cafe OS code (0x01000000-0x02000000) and data are not part of the .rpx and stay where they are.
    return address - slide if address >= 0x02000000 + slide else address


def guess_slide(samples, symbols):
    """Picks the slide under which most program counters fall inside the ELF's code."""
    pcs = [s[2] for s in samples[:2000] if s[2] >= 0x02000000]
    if not pcs or not symbols.addrs:
        return 0
    def hits(slide):
        return sum(symbols.addrs[0] <= pc - slide <= symbols.end for pc in pcs)
    return max((0, 0x0A000000), key=hits)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("profile")
    parser.add_argument("elf")
    parser.add_argument("--thread", help="thread name to report (default: busiest non-idle)")
    parser.add_argument("--top", type=int, default=40)
    parser.add_argument("--slide", type=lambda v: int(v, 0), default=None,
                        help="load address minus link address of the code (default: guess; Aroma on hardware loads "
                             "the .rpx 0x0A000000 above its link address, Cemu at it)")
    args = parser.parse_args()

    interval, cores, names, samples, dropped = read_profile(args.profile)
    symbols = Symbols(args.elf)
    slide = args.slide if args.slide is not None else guess_slide(samples, symbols)
    if slide:
        print("code slide %#x" % slide)
        samples = [(core, thread, unslide(pc, slide), unslide(lr, slide), [unslide(a, slide) for a in frames], state)
                   for core, thread, pc, lr, frames, state in samples]
    print("interval %u us, %u samples, dropped per core %s" % (interval, len(samples), dropped))

    per_core = collections.defaultdict(collections.Counter)
    for core, thread, *_ in samples:
        per_core[core][thread] += 1
    for core in sorted(per_core):
        total = sum(per_core[core].values())
        top = ", ".join("%s %.0f%%" % (names.get(t, "?"), 100.0 * n / total) for t, n in per_core[core].most_common(6))
        print("core %u (%u samples): %s" % (core, total, top))

    by_thread = collections.Counter(thread for _, thread, *_ in samples)
    if args.thread:
        chosen = [t for t, n in names.items() if n == args.thread]
    else:
        chosen = [max(by_thread, key=lambda t: by_thread[t] if "Idle" not in names.get(t, "") else -1)]
        if len(names) <= 3:  # version 3 samples a few chosen threads: report each of them
            chosen = [t for t, _ in by_thread.most_common()]
    state_names = {1: "ready (preempted)", 2: "running", 4: "waiting", 8: "moribund"}
    for thread in chosen:
        everything = [s for s in samples if s[1] == thread]
        if not everything:
            continue
        states = collections.Counter(s[5] for s in everything)
        print("\nthread states: " + ", ".join("%s %.1f%%" % (state_names.get(k, str(k)), 100.0 * n / len(everything))
                                             for k, n in states.most_common()))
        for label, mine in (("busy", [s for s in everything if s[5] in (1, 2)]),
                            ("waiting", [s for s in everything if s[5] not in (1, 2)])):
            report(label, mine, len(everything), names.get(thread, "?"), thread, interval, symbols, args.top)


def report(label, mine, total, name_of_thread, thread, interval, symbols, top):
    if not mine:
        return
    print("\n== thread '%s' (%08x), %s: %u samples (%.1f%% of all), %.1f s" % (
        name_of_thread, thread, label, len(mine), 100.0 * len(mine) / total, len(mine) * interval / 1e6))
    self_time = collections.Counter(symbols.name(pc) for _, _, pc, _, _, _ in mine)
    inclusive = collections.Counter()
    for _, _, pc, lr, frames, _ in mine:
        seen = {symbols.name(pc)}
        seen.update(symbols.name(a) for a in frames)
        inclusive.update(seen)
    print("-- self")
    for name, n in self_time.most_common(top):
        print("%6.1f%%  %s" % (100.0 * n / len(mine), name[:120]))
    print("-- inclusive")
    for name, n in inclusive.most_common(top):
        print("%6.1f%%  %s" % (100.0 * n / len(mine), name[:120]))


if __name__ == "__main__":
    main()
