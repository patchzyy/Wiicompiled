"""runs a program as if on the target pc: its number of threads and its memory. the clock is corrected
by whoever reads the times."""
import argparse
import os
import shutil
import subprocess
import sys


def limit_windows(mask, memory):
    import ctypes
    from ctypes import wintypes as w

    class Basic(ctypes.Structure):
        _fields_ = [("process_time", ctypes.c_int64), ("job_time", ctypes.c_int64), ("flags", w.DWORD),
                    ("least", ctypes.c_size_t), ("most", ctypes.c_size_t), ("active", w.DWORD),
                    ("affinity", ctypes.c_size_t), ("priority", w.DWORD), ("scheduling", w.DWORD)]

    class Extended(ctypes.Structure):
        _fields_ = [("basic", Basic), ("io", ctypes.c_uint64 * 6), ("process_memory", ctypes.c_size_t),
                    ("job_memory", ctypes.c_size_t), ("process_peak", ctypes.c_size_t), ("job_peak", ctypes.c_size_t)]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateJobObjectW.restype = kernel.GetCurrentProcess.restype = w.HANDLE
    kernel.SetInformationJobObject.argtypes = [w.HANDLE, ctypes.c_int, ctypes.c_void_p, w.DWORD]
    kernel.AssignProcessToJobObject.argtypes = [w.HANDLE, w.HANDLE]
    job = kernel.CreateJobObjectW(None, None)
    limits = Extended()
    limits.basic.flags, limits.basic.affinity, limits.job_memory = 0x10 | 0x200, mask, memory
    if not (job and kernel.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)) and
            kernel.AssignProcessToJobObject(job, kernel.GetCurrentProcess())):
        raise ctypes.WinError(ctypes.get_last_error())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--threads", type=int, required=True)
    parser.add_argument("--memory-gb", type=int, required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command or (os.cpu_count() or 0) < args.threads:
        print("simulate: no command, or this pc has fewer threads than the target", file=sys.stderr)
        return 125
    if os.name == "nt":
        limit_windows((1 << args.threads) - 1, args.memory_gb << 30)
    else:
        os.sched_setaffinity(0, range(args.threads))
        # a limit on addresses would stop programs that only reserve them
        scope = ["systemd-run", "--user", "--scope", "--quiet", "-p", f"MemoryMax={args.memory_gb}G",
                 "-p", "MemorySwapMax=0", "--"]
        if not shutil.which(scope[0]) or subprocess.call([*scope, "true"]):
            print("simulate: needs systemd-run --user to limit memory", file=sys.stderr)
            return 125
        command = [*scope, *command]
    return subprocess.call(command)


if __name__ == "__main__":
    sys.exit(main())
