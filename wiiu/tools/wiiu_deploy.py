#!/usr/bin/env python3
"""Put a build on a Wii U running Aroma and start it, over the LAN.

Needs the ftpiiu plugin (FTP, port 21, anonymous) for file transfer and the
wiiload plugin (port 4299) to start an .rpx. Game data stays where the SD
folder put it; only the files named here are sent.

  python wiiu/tools/wiiu_deploy.py --host 192.168.0.149 probe
  python wiiu/tools/wiiu_deploy.py --host ... upload build-wiiu-game/WiiCompiled.rpx
  python wiiu/tools/wiiu_deploy.py --host ... put local.txt wiiu/apps/Wiicompiled/autoinput.txt
  python wiiu/tools/wiiu_deploy.py --host ... rm wiiu/apps/Wiicompiled/autoinput.txt
  python wiiu/tools/wiiu_deploy.py --host ... launch build-wiiu-game/WiiCompiled.rpx
  python wiiu/tools/wiiu_deploy.py --host ... logs wiiu/tools/wiiu_logs
"""
import argparse
import ftplib
import os
import socket
import struct
import sys

SD_ROOT = "/fs/vol/external01"
APP_DIR = "wiiu/apps/Wiicompiled"
WIILOAD_PORT = 4299


def ftp_connect(host):
    ftp = ftplib.FTP()
    ftp.connect(host, 21, timeout=15)
    ftp.login()
    return ftp


def sd_path(relative):
    return SD_ROOT + "/" + relative.strip("/")


def put(host, local, remote):
    ftp = ftp_connect(host)
    size = os.path.getsize(local)
    sent = 0

    def progress(block):
        nonlocal sent
        sent += len(block)
        print(f"\r  {sent * 100 // max(size, 1):3d}% of {size // 1024} KiB", end="", flush=True)

    with open(local, "rb") as f:
        ftp.storbinary("STOR " + sd_path(remote), f, blocksize=64 * 1024, callback=progress)
    print()
    ftp.quit()
    print(f"uploaded {local} -> sd:/{remote}")


def remove(host, remote):
    ftp = ftp_connect(host)
    try:
        ftp.delete(sd_path(remote))
        print(f"removed sd:/{remote}")
    except ftplib.error_perm as error:
        print(f"not removed: {error}")
    ftp.quit()


def fetch_logs(host, out_dir):
    ftp = ftp_connect(host)
    base = sd_path(APP_DIR + "/Logs")
    try:
        runs = [name for name in ftp.nlst(base) if not name.endswith((".", ".."))]
    except ftplib.error_perm:
        print("no Logs folder on the SD card")
        return
    for run in runs:
        run_name = run.rstrip("/").split("/")[-1]
        target = os.path.join(out_dir, run_name)
        if os.path.isdir(target):
            continue
        os.makedirs(target, exist_ok=True)
        for name in ftp.nlst(base + "/" + run_name):
            file_name = name.rstrip("/").split("/")[-1]
            if file_name in (".", ".."):
                continue
            with open(os.path.join(target, file_name), "wb") as f:
                ftp.retrbinary("RETR " + base + "/" + run_name + "/" + file_name, f.write)
        print(f"fetched {run_name}")
    ftp.quit()


def launch(host, rpx):
    """wiiload: an 8-byte header (version in bytes 4-5), the size, then the file.

    Sent uncompressed: the Aroma plugin's compressed path writes the inflated file over its
    own input. It detects the format (.rpx/.wuhb) from the data and sends nothing back."""
    with open(rpx, "rb") as f:
        data = f.read()
    header = b"HAXX" + bytes([0, 4, 0, 0]) + struct.pack(">I", len(data))
    with socket.create_connection((host, WIILOAD_PORT), timeout=300) as sock:
        sock.sendall(header)
        view = memoryview(data)
        step = 1024 * 1024
        for offset in range(0, len(view), step):
            sock.sendall(view[offset:offset + step])
            done = min(offset + step, len(view))
            if done * 10 // len(view) != offset * 10 // len(view):
                print(f"  {done * 100 // len(view)}%", flush=True)
    print(f"sent {rpx} ({len(data) // 1024} KiB) to wiiload")


def probe(host):
    # Only FTP: the wiiload plugin serves one connection at a time without a timeout, so a
    # bare connect to it (and close) leaves it waiting for a header that never comes, and
    # the next launch hangs until the console restarts.
    try:
        socket.create_connection((host, 21), timeout=3).close()
        print("ftpiiu (port 21): open")
    except OSError as error:
        print(f"ftpiiu (port 21): {error}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", required=True)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("probe")
    upload = sub.add_parser("upload", help="replace the game's .rpx on the SD card")
    upload.add_argument("rpx")
    put_cmd = sub.add_parser("put")
    put_cmd.add_argument("local")
    put_cmd.add_argument("remote", help="path below the SD root")
    rm_cmd = sub.add_parser("rm")
    rm_cmd.add_argument("remote")
    launch_cmd = sub.add_parser("launch")
    launch_cmd.add_argument("rpx")
    logs = sub.add_parser("logs")
    logs.add_argument("out_dir")
    args = parser.parse_args()

    if args.command == "probe":
        probe(args.host)
    elif args.command == "upload":
        put(args.host, args.rpx, APP_DIR + "/WiiCompiled.rpx")
    elif args.command == "put":
        put(args.host, args.local, args.remote)
    elif args.command == "rm":
        remove(args.host, args.remote)
    elif args.command == "launch":
        launch(args.host, args.rpx)
    elif args.command == "logs":
        fetch_logs(args.host, args.out_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
