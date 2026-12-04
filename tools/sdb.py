#!/usr/bin/env python3
"""Sony Debug Bridge (SDB) client for Pilot."""

import argparse
import os
import socket
import sys
import time

try:
    from tqdm import tqdm
except ImportError:
    tqdm = None


class SimpleProgress:
    def __init__(self, total: int, desc: str):
        self.total = max(total, 1)
        self.desc = desc
        self.done = 0
        self.start = time.monotonic()

    def update(self, n: int):
        self.done += n
        elapsed = max(time.monotonic() - self.start, 1e-6)
        speed = self.done / elapsed / 1024.0
        pct = min(100.0, self.done * 100.0 / self.total)
        sys.stderr.write(f"\r{self.desc}: {pct:5.1f}% ({self.done}/{self.total} B, {speed:.1f} KB/s)")
        sys.stderr.flush()

    def __enter__(self):
        return self

    def __exit__(self, *args):
        sys.stderr.write("\n")
        sys.stderr.flush()


def make_progress(total: int, desc: str):
    if tqdm is not None:
        return tqdm(total=total, desc=desc, unit="B", unit_scale=True, unit_divisor=1024)
    return SimpleProgress(total, desc)


def recv_line(sock: socket.socket) -> str:
    buf = bytearray()
    while True:
        ch = sock.recv(1)
        if not ch:
            raise ConnectionError("connection closed")
        if ch == b"\n":
            return buf.decode("utf-8", errors="replace").rstrip("\r")
        buf.extend(ch)


def recv_exact(sock: socket.socket, n: int, progress=None) -> bytes:
    out = bytearray()
    while len(out) < n:
        chunk = sock.recv(min(65536, n - len(out)))
        if not chunk:
            raise ConnectionError("unexpected EOF")
        out.extend(chunk)
        if progress is not None:
            progress.update(len(chunk))
    return bytes(out)


def connect(host: str, port: int) -> socket.socket:
    return socket.create_connection((host, port), timeout=15)


def cmd_ping(args):
    with connect(args.host, args.port) as s:
        s.sendall(b"PING\n")
        print(recv_line(s))


def cmd_shell(args):
    command = " ".join(args.cmd)
    with connect(args.host, args.port) as s:
        s.sendall(f"SHELL {command}\n".encode("utf-8"))
        hdr = recv_line(s)
        if not hdr.startswith("OK "):
            print(hdr, file=sys.stderr)
            sys.exit(1)
        size = int(hdr[3:])
        data = recv_exact(s, size) if size > 0 else b""
        sys.stdout.buffer.write(data)


def cmd_pull(args):
    with connect(args.host, args.port) as s:
        s.sendall(f"GET {args.remote}\n".encode("utf-8"))
        hdr = recv_line(s)
        if not hdr.startswith("OK "):
            print(hdr, file=sys.stderr)
            sys.exit(1)
        size = int(hdr[3:])
        if size > 0:
            with make_progress(size, f"pull {os.path.basename(args.remote)}") as bar:
                data = recv_exact(s, size, bar)
        else:
            data = b""
        with open(args.local, "wb") as f:
            f.write(data)
        print(f"Pulled {size} bytes -> {args.local}")


def cmd_push(args):
    if not os.path.isfile(args.local):
        print(f"Local file not found: {args.local}", file=sys.stderr)
        sys.exit(1)
    size = os.path.getsize(args.local)
    with connect(args.host, args.port) as s:
        s.sendall(f"PUT {args.remote} {size}\n".encode("utf-8"))
        with open(args.local, "rb") as f, make_progress(size, f"push {os.path.basename(args.local)}") as bar:
            while True:
                chunk = f.read(65536)
                if not chunk:
                    break
                s.sendall(chunk)
                bar.update(len(chunk))
        resp = recv_line(s)
        if resp != "OK":
            print(resp, file=sys.stderr)
            sys.exit(1)
        print(f"Pushed {size} bytes -> {args.remote}")


def main():
    p = argparse.ArgumentParser(description="Sony Debug Bridge (SDB) client")
    p.add_argument("host", help="Camera IP address (e.g. 192.168.1.108)")
    p.add_argument("-p", "--port", type=int, default=5555, help="SDB port (default 5555)")
    sub = p.add_subparsers(dest="action", required=True)

    sp_ping = sub.add_parser("ping")
    sp_ping.set_defaults(func=cmd_ping)

    sp_shell = sub.add_parser("shell")
    sp_shell.add_argument("cmd", nargs=argparse.REMAINDER)
    sp_shell.set_defaults(func=cmd_shell)

    sp_pull = sub.add_parser("pull")
    sp_pull.add_argument("remote")
    sp_pull.add_argument("local")
    sp_pull.set_defaults(func=cmd_pull)

    sp_push = sub.add_parser("push")
    sp_push.add_argument("local")
    sp_push.add_argument("remote")
    sp_push.set_defaults(func=cmd_push)

    args = p.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
