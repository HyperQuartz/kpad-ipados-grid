#!/usr/bin/env python3
"""One-shot TCP file server for pushing a module zip to the tablet.

Usage: python tools/fileserve.py <file> [port]

Every connection receives the whole file and is then closed. The tablet runs:
    toybox nc <pc-ip> 8769 > /sdcard/Download/<name>.zip
"""
import os
import socket
import sys
from pathlib import Path

PORT = 8769
# LAN address the tablet dials; override with FILESERVE_BIND if needed.
BIND = os.environ.get("FILESERVE_BIND", "0.0.0.0")


def main() -> None:
    if len(sys.argv) < 2:
        sys.exit("usage: fileserve.py <file> [port]")
    path = Path(sys.argv[1]).resolve()
    port = int(sys.argv[2]) if len(sys.argv) > 2 else PORT
    data = path.read_bytes()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((BIND, port))
    srv.listen(4)
    print(f"serving {path.name} ({len(data)} bytes) on {BIND}:{port}", flush=True)

    while True:
        conn, addr = srv.accept()
        with conn:
            conn.sendall(data)
        print(f"sent {len(data)} bytes to {addr[0]}", flush=True)


if __name__ == "__main__":
    main()
