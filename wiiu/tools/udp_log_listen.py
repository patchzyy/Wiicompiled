"""Receive the Wii U build's console mirror (enabled by udp_log.txt next to the app).

The game broadcasts each log line on UDP port 4405 of the local network. This prints them and
appends them, time-stamped, to a log file (default: wiiu_udp.log next to this script).

    python wiiu/tools/udp_log_listen.py [--port 4405] [--out path]

Windows may ask once whether Python may receive on private networks; allow it there.
"""
import argparse
import datetime
import pathlib
import socket


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--port", type=int, default=4405)
    parser.add_argument("--out", type=pathlib.Path,
                        default=pathlib.Path(__file__).with_name("wiiu_udp.log"))
    args = parser.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("", args.port))
    print(f"listening on UDP {args.port}, writing {args.out}", flush=True)

    with args.out.open("a", encoding="utf-8", errors="replace") as out:
        while True:
            data, (host, _) = sock.recvfrom(4096)
            stamp = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
            for line in data.decode("utf-8", errors="replace").splitlines():
                text = f"[{stamp}] {line}"
                print(text, flush=True)
                out.write(text + "\n")
            out.flush()


if __name__ == "__main__":
    main()
