import os
import queue
import subprocess
import sys
import threading
import time
import uuid
from contextlib import contextmanager


@contextmanager
def child(*args, **kwargs):
    with subprocess.Popen(args, stdin=subprocess.PIPE, text=True, **kwargs) as process:
        try:
            yield process
            if process.wait(timeout=5) != 0:
                raise subprocess.CalledProcessError(process.returncode, args)
        finally:
            if process.poll() is None:
                process.kill()


def read_status(stream, lines):
    for line in stream:
        lines.put(line.rstrip("\n"))
    lines.put(None)


def expect_line(lines, expected):
    deadline = time.monotonic() + 5
    last = None
    while True:
        try:
            last = lines.get(timeout=max(0, deadline - time.monotonic()))
        except queue.Empty:
            break
        if last is None or time.monotonic() >= deadline:
            break
        if last == expected:
            return
    raise AssertionError(f"expected {expected!r}, last service line was {last!r}")


def check_player_lights(service, client, env):
    # positive numbers are players, a negative number is a parked helper slot
    def layout(a, b, playing=False, second=2):
        slots = ["-"] * 4
        lights = []
        for player, connection in ((a, 1), (b, second)):
            slots[abs(player) - 1] = f"0,-1,0,{connection}" + (",p" if player < 0 else "")
            lights.append(str(0 if player < 0 else 0x10 << (player - 1)))
        return "\t".join(["v1", "0", "0", str(int(playing)), ",".join(lights), *slots])

    with child(service, env=dict(env, TEST_REMOTE_TWO="1", TEST_REMOTE_LEDS="1"),
               stdout=subprocess.PIPE, encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()

        def send(*commands):
            host.stdin.write("\n".join(commands) + "\n")
            host.stdin.flush()

        expect_line(lines, "players-v1")
        expect_line(lines, layout(1, 2))
        send("assign 0 2 0 1")
        expect_line(lines, layout(4, 2))
        send("assign 0 1 0 2")
        expect_line(lines, layout(2, 4))

        # reject partial, stale, duplicate and malformed commands before launch
        send("assign 1 0 0 0", "assign 2 2 0 0", "assign 1 42 0 0", "assign 1 2 0",
             "assign 1 2 0 0 0", "assign 4294967297 2 0 0", "assign 2 1 p0 0",
             "launch", "assign 2 1 0 0", "launch")
        expect_line(lines, "launched")
        expect_line(lines, "launched")
        with child(client, "assigned", env=env) as game:
            expect_line(lines, layout(2, 4, playing=True))
            send("assign 1 2 0 0", "launch")
            expect_line(lines, "busy")
            game.communicate("\n", timeout=5)
        expect_line(lines, layout(2, 4))
        send("ended", "assign 0 p1 0 2")
        expect_line(lines, layout(-2, 4))
        send("launch")
        expect_line(lines, "launched")
        subprocess.run([client, "parked"], env=env, check=True, timeout=5)
        expect_line(lines, layout(-2, 4))

        # restore the fourth player even if its device reconnects while a pad holds the slot
        send("ended", "launch 0 1 0 2")
        expect_line(lines, "launched")
        with child(client, "hotplug", env=env, stdout=subprocess.PIPE) as game:
            expect_line(lines, layout(2, 1, playing=True))
            # the service can report the new layout before the client has read it.
            if game.stdout.readline().strip() != "reserved":
                raise AssertionError("game did not see the reserved slot")
            send("disconnect 0")
            expect_line(lines, layout(2, 1, playing=True, second=3))
            game.communicate("\n", timeout=5)
        expect_line(lines, layout(2, 4, second=3))
        send("ended", "disconnect-id 2", "launch 0 1 0 2")
        expect_line(lines, "stale")
        send("launch 0 1 0 3")
        expect_line(lines, "launched")
        subprocess.run([client, "hotplug"], env=env, input="\n", text=True, check=True, timeout=5)
        expect_line(lines, layout(2, 4, second=3))
        host.stdin.close()

    # disconnect the first device immediately after a swap, before the launcher sees the new slots
    with child(service, env=dict(env, TEST_REMOTE_TWO="1"), stdout=subprocess.PIPE, encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()
        expect_line(lines, "v1\t0\t0\t0\t\t0,-1,0,1\t0,-1,0,2\t-\t-")
        host.stdin.write("assign 2 1 0 0\ndisconnect-id 1\n")
        host.stdin.flush()
        expect_line(lines, "v1\t0\t0\t0\t\t0,-1,0,2\t-\t-\t-")
        host.stdin.close()


def check_netplay_remote(service, client, env):
    with child(service, env=dict(env, TEST_REMOTE_TWO="1"), stdout=subprocess.PIPE, encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()

        def send(command):
            host.stdin.write(command + "\n")
            host.stdin.flush()

        def launch(command, mode):
            send(command)
            expect_line(lines, "launched")
            subprocess.run([client, mode], env=env, check=True, timeout=10)

        expect_line(lines, "netplay-v1")
        idle = "v1\t0\t0\t0\t\t{}\t{}\t-\t-"
        expect_line(lines, idle.format("0,-1,0,1", "0,-1,0,2"))
        for invalid in ("", " p2 1 0 0", " 0 1 2 0", " 3 1 0 0"):
            send("launch-netplay" + invalid)
            expect_line(lines, "stale")

        launch("launch-netplay 2 1 0 0", "netplay-reconnect")
        expect_line(lines, idle.format("0,-1,0,3", "0,-1,0,1"))
        send("ended")

        # lose the selected connection before the game even opens the channel
        send("launch-netplay 1 3 0 0")
        expect_line(lines, "launched")
        send("disconnect 0")
        # wait for a full rescan, so a dead handle cannot mask a slot takeover
        send("disconnect 1")
        missing = idle.format("-", "0,-1,0,4")
        expect_line(lines, missing)
        subprocess.run([client, "netplay-reserved"], env=env, check=True, timeout=5)
        expect_line(lines, missing)
        send("ended")
        launch("launch 0 4 0 0", "normal-reuse")
        host.stdin.close()


def main(service, client):
    env = os.environ.copy()
    env.pop("WIICOMPILED_REMOTE_SESSION", None)
    env.pop("WIICOMPILED_REMOTE_MANAGED", None)
    subprocess.run([client, "standalone"], env=env, check=True, timeout=5)

    env["WIICOMPILED_REMOTE_SESSION"] = uuid.uuid4().hex
    subprocess.run([client, "unavailable"], env=env, check=True, timeout=5)
    check_player_lights(service, client, env)
    check_netplay_remote(service, client, env)
    with child(service, env=dict(env, TEST_REMOTE_RECONNECT="1"), stdout=subprocess.PIPE, encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()
        # every connection has its own number, so a replaced remote can't pass for the old one
        attached = "v1\t1\t0\t0\t\t1,4,0,{}\t-\t-\t-"
        expect_line(lines, attached.format(1))
        for connection in (2, 3):
            host.stdin.write("disconnect 0\n")
            host.stdin.flush()
            expect_line(lines, "v1\t1\t0\t0\t\t-\t-\t-\t-")
            expect_line(lines, attached.format(connection))
        host.stdin.close()

    # a remote that comes back alone keeps its slot in a game, and is player one after it
    with child(service, env=dict(env, TEST_REMOTE_TWO="1"), stdout=subprocess.PIPE, encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()
        nobody, both, second, returned, first = (f"v1\t0\t0\t0\t\t{slots}\t-\t-" for slots in
                                                 ("-\t-", "0,-1,0,1\t0,-1,0,2", "-\t0,-1,0,2", "-\t0,-1,0,3", "0,-1,0,4\t-"))
        expect_line(lines, both)
        for command, expected in (("launch", "launched"), ("disconnect 0", second), ("disconnect 1", nobody),
                                  (None, returned), ("ended", None), ("disconnect 1", nobody), (None, first)):
            if command:
                host.stdin.write(command + "\n")
                host.stdin.flush()
            if expected:
                expect_line(lines, expected)
        host.stdin.close()

    # without power off a disconnected remote only sleeps, and is player one when it wakes up alone
    with child(service, env=dict(env, TEST_REMOTE_TWO="1", TEST_REMOTE_STAYS_ON="1"), stdout=subprocess.PIPE,
               encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()
        expect_line(lines, both)
        for command, expected in (("disconnect 0", second), ("disconnect 1", nobody)):
            host.stdin.write(command + "\n")
            host.stdin.flush()
            expect_line(lines, expected)
        promoted = second.replace("-\t0,-1,0,2", "0,-1,0,2\t-")
        expect_line(lines, promoted)
        # closing a game must not wake the remote the launcher disconnected
        for _ in range(2):
            host.stdin.write("launch\n")
            host.stdin.flush()
            expect_line(lines, "launched")
            subprocess.run([client, "only-first"], env=env, check=True, timeout=5)
            expect_line(lines, promoted)
            host.stdin.write("ended\n")
            host.stdin.flush()
        host.stdin.close()

    with child(service, env=env, stdout=subprocess.PIPE, encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()
        idle = "v1\t0\t0\t0\t\t1,4,0,1\t-\t-\t-"
        playing = "v1\t0\t0\t1\t\t1,3,1,1\t-\t-\t-"
        expect_line(lines, idle)
        for mode in ("close", "crash", "close", "launcher-exit"):
            host.stdin.write("launch\n")
            host.stdin.flush()
            expect_line(lines, "launched")
            with child(client, mode, env=env) as game:
                expect_line(lines, playing)
                if mode == "launcher-exit":
                    host.stdin.write("release\n")
                    host.stdin.close()
                    expect_line(lines, "busy")
                game.communicate("\n", timeout=5)
            if mode != "launcher-exit":
                expect_line(lines, idle)

    # launcher exits after starting a game but before the runtime connects
    with child(service, env=env, stdout=subprocess.PIPE, encoding="utf-8") as host:
        lines = queue.Queue()
        threading.Thread(target=read_status, args=(host.stdout, lines), daemon=True).start()
        expect_line(lines, idle)
        host.stdin.write("launch\n")
        host.stdin.close()
        for _ in range(2):
            time.sleep(0.1)
            subprocess.run([client, "launcher-exit"], env=env, input="\n", text=True, check=True, timeout=5)


if __name__ == "__main__":
    main(*sys.argv[1:])
