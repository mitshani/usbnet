#!/usr/bin/env python3
"""Bidirectional random-data TCP throughput and SHA-256 integrity verifier."""
import argparse
import hashlib
import os
import socket
import tempfile
import time

BLOCK = 4 * 1024 * 1024


def recv_file(sock, f, size):
    h = hashlib.sha256()
    left = size
    while left:
        data = sock.recv(min(left, BLOCK))
        if not data:
            raise IOError(f"EOF with {left} bytes remaining")
        f.write(data)
        h.update(data)
        left -= len(data)
    f.flush()
    f.seek(0)
    return h.hexdigest()


def send_file(sock, f, size):
    if sock.sendfile(f, count=size) != size:
        raise IOError("short sendfile")


def run_server(bind, peer, port, size):
    with socket.socket() as srv:
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((bind, port))
        srv.listen(1)
        print(f"LISTENING {bind}:{srv.getsockname()[1]}", flush=True)
        conn, addr = srv.accept()
        if peer and addr[0] != peer:
            raise RuntimeError(f"Unexpected peer {addr[0]} (expected {peer})")
        with conn, tempfile.TemporaryFile() as tmp:
            conn.settimeout(120)
            t0 = time.monotonic()
            sha = recv_file(conn, tmp, size)
            dt_rx = time.monotonic() - t0
            print(f"RX {size/1e6:.1f} MB in {dt_rx:.2f}s = {size/dt_rx/1e6:.1f} MB/s ({size*8/dt_rx/1e9:.2f} Gbps) sha256={sha}", flush=True)
            t1 = time.monotonic()
            send_file(conn, tmp, size)
            dt_tx = time.monotonic() - t1
            print(f"TX {size/1e6:.1f} MB in {dt_tx:.2f}s = {size/dt_tx/1e6:.1f} MB/s ({size*8/dt_tx/1e9:.2f} Gbps)", flush=True)


def run_client(bind, peer, port, size):
    with tempfile.TemporaryFile() as src, tempfile.TemporaryFile() as ret:
        h = hashlib.sha256()
        left = size
        while left:
            chunk = os.urandom(min(left, BLOCK))
            src.write(chunk)
            h.update(chunk)
            left -= len(chunk)
        src.seek(0)
        src_sha = h.hexdigest()

        with socket.create_connection((peer, port), timeout=120, source_address=(bind, 0)) as sock:
            t0 = time.monotonic()
            send_file(sock, src, size)
            dt_tx = time.monotonic() - t0
            print(f"OUT {size/1e6:.1f} MB in {dt_tx:.2f}s = {size/dt_tx/1e6:.1f} MB/s ({size*8/dt_tx/1e9:.2f} Gbps)", flush=True)
            t1 = time.monotonic()
            ret_sha = recv_file(sock, ret, size)
            dt_rx = time.monotonic() - t1
            print(f"IN  {size/1e6:.1f} MB in {dt_rx:.2f}s = {size/dt_rx/1e6:.1f} MB/s ({size*8/dt_rx/1e9:.2f} Gbps)", flush=True)

        print(f"source   {src_sha}\nreturned {ret_sha}")
        if src_sha != ret_sha:
            raise SystemExit("FAIL: SHA-256 mismatch!")
        print("PASS: SHA-256 verified")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("role", choices=["server", "client"])
    p.add_argument("--bind", required=True)
    p.add_argument("--peer", required=True)
    p.add_argument("--port", type=int, default=0)
    p.add_argument("--size-mb", type=int, default=512)
    args = p.parse_args()
    size = args.size_mb * 1024 * 1024
    if args.role == "server":
        run_server(args.bind, args.peer, args.port, size)
    else:
        if not args.port:
            raise SystemExit("--port is required for client mode")
        run_client(args.bind, args.peer, args.port, size)


if __name__ == "__main__":
    main()
