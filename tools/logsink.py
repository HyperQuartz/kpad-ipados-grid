#!/usr/bin/env python3
"""TCP sink for the KPad grid probe.

Listens on 0.0.0.0:8768 and appends each connection's payload to
build/probe_report.txt with a timestamp header.
"""
import datetime
import socket
import sys
from pathlib import Path

HOST = "0.0.0.0"
PORT = 8768
ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "probe_report.txt"


def main() -> None:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, PORT))
    srv.listen(4)
    print(f"listening on {HOST}:{PORT} -> {OUT}", flush=True)
    while True:
        conn, addr = srv.accept()
        with conn:
            chunks = []
            while True:
                data = conn.recv(65536)
                if not data:
                    break
                chunks.append(data)
        payload = b"".join(chunks).decode("utf-8", "replace")
        stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        with OUT.open("a", encoding="utf-8") as fh:
            fh.write(f"\n===== {stamp} from {addr[0]} ({len(payload)} bytes) =====\n")
            fh.write(payload)
        print(f"report from {addr[0]}: {len(payload)} bytes", flush=True)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(0)
