#!/usr/bin/env python3
"""One-shot TCP receiver: accept one connection and write it to a file.

    python apkrecv.py [port] [outfile]
Device side:
    cat /system_ext/lib64/libhyper_os_flutter.so | toybox nc <pc-ip> <port>
"""
import os
import socket
import sys
from pathlib import Path

DEFAULT_OUT = Path("build/apk/pulled.bin")
BIND = os.environ.get("APKRECV_BIND", "0.0.0.0")


def main() -> None:
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8790
    out = Path(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_OUT
    out.parent.mkdir(parents=True, exist_ok=True)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((BIND, port))
    srv.listen(1)
    print(f"waiting on {BIND}:{port} -> {out}", flush=True)
    conn, addr = srv.accept()
    with conn, out.open("wb") as fh:
        total = 0
        while True:
            chunk = conn.recv(1 << 20)
            if not chunk:
                break
            fh.write(chunk)
            total += len(chunk)
    print(f"received {total} bytes from {addr[0]} -> {out}", flush=True)


if __name__ == "__main__":
    main()
