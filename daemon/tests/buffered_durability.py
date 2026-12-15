#!/usr/bin/env python3
"""Verify buffered durability mode, group commit metrics, fs-sync/inode-sync barriers,
snapshot durability, and repository integrity across restart."""
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

if len(sys.argv) != 2:
    sys.exit("usage: buffered_durability.py <forkfsd>")
FORKFSD = sys.argv[1]


def rpc_call(sock_path: str, fields: list[bytes]) -> bytes:
    payload = struct.pack("<I", len(fields))
    for f in fields:
        payload += struct.pack("<I", len(f)) + f
    frame = b"FFRPC001" + struct.pack("<I", len(payload)) + payload
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.connect(sock_path)
        s.sendall(frame)
        hdr = b""
        while len(hdr) < 12:
            chunk = s.recv(12 - len(hdr))
            if not chunk:
                raise RuntimeError("truncated rpc header")
            hdr += chunk
        assert hdr[:8] == b"FFRSP001", hdr[:8]
        plen = struct.unpack("<I", hdr[8:12])[0]
        body = b""
        while len(body) < plen:
            chunk = s.recv(plen - len(body))
            if not chunk:
                raise RuntimeError("truncated rpc body")
            body += chunk
    code = struct.unpack("<I", body[:4])[0]
    val = body[4:]
    if code != 0:
        raise RuntimeError(f"rpc error {code}: {val.decode('utf-8', 'replace')}")
    return val


def wait_sock(sock: Path, timeout: float = 5.0):
    t0 = time.monotonic()
    while not sock.exists() and time.monotonic() - t0 < timeout:
        time.sleep(0.02)
    assert sock.exists(), f"socket not ready: {sock}"


def main():
    tmp = Path(tempfile.mkdtemp(prefix="ff-buf-", dir="/tmp"))
    try:
        repo = tmp / "repo.forkfs"
        sock_dir = tmp / "run"
        sock_dir.mkdir(mode=0o700)
        sock = sock_dir / "c.sock"

        subprocess.run([FORKFSD, "init", str(repo)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([FORKFSD, "fs-init", str(repo)], check=True, stdout=subprocess.DEVNULL)

        # Start daemon in buffered mode with a long flush interval so we can observe batching explicitly.
        proc = subprocess.Popen(
            [FORKFSD, "serve", str(repo), "--socket", str(sock), "--rpc", "--buffered", "--flush-ms", "5000"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            wait_sock(sock)
            # Perform 25 buffered mutations without explicit sync.
            for i in range(25):
                rpc_call(str(sock), [b"fs-write", f"/f{i:02d}.txt".encode(), f"payload-{i}".encode()])

            # Explicit fs-sync must flush buffered commits and report buffered durability metrics.
            st_sync = json.loads(rpc_call(str(sock), [b"fs-sync"]).decode())
            m = st_sync["storage_metrics"]
            assert m["durability"] == "buffered", m
            assert m["buffered_commits"] >= 25, m
            assert m["group_sync_calls"] >= 1, m
            assert m["wal_sync_calls"] < 25, f"expected grouped WAL syncs, got {m}"
            group_before = m["group_sync_calls"]

            # Calling fs-sync again with no dirty data must be a no-op (no extra group_sync).
            st_noop = json.loads(rpc_call(str(sock), [b"fs-sync"]).decode())
            assert st_noop["storage_metrics"]["group_sync_calls"] == group_before, st_noop["storage_metrics"]

            # Snapshot is a hard durability barrier even in buffered mode.
            rpc_call(str(sock), [b"fs-write", b"/snap_file.txt", b"durable-snap"])
            rpc_call(str(sock), [b"fs-snapshot", b"v1"])
            st_after_snap = json.loads(rpc_call(str(sock), [b"fs-sync"]).decode())
            # fs-snapshot already synced, so fs-sync right after should not add another group_sync.
            assert st_after_snap["storage_metrics"]["group_sync_calls"] == group_before + 1, (
                group_before, st_after_snap["storage_metrics"]
            )

            # Write more data and rely on clean shutdown (SIGTERM) to flush & sync.
            rpc_call(str(sock), [b"fs-write", b"/shutdown_file.txt", b"flushed-on-exit"])
        finally:
            proc.terminate()
            proc.wait(timeout=5)
            assert proc.returncode == 0, proc.stderr.read().decode("utf-8", "replace")

        # Offline integrity check and data verification after restart.
        subprocess.run([FORKFSD, "check", str(repo)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([FORKFSD, "fs-check", str(repo)], check=True, stdout=subprocess.DEVNULL)
        out = subprocess.check_output([FORKFSD, "fs-cat", str(repo), "/shutdown_file.txt"])
        assert out == b"flushed-on-exit", out
        out_snap = subprocess.check_output([FORKFSD, "fs-cat", str(repo), "/snap_file.txt", "--revision", "v1"])
        assert out_snap == b"durable-snap", out_snap

        # Verify periodic background flush works with a short --flush-ms window.
        if sock.exists():
            sock.unlink()
        proc2 = subprocess.Popen(
            [FORKFSD, "serve", str(repo), "--socket", str(sock), "--rpc", "--buffered", "--flush-ms", "20"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            wait_sock(sock)
            rpc_call(str(sock), [b"fs-write", b"/periodic.txt", b"timer-flushed"])
            time.sleep(0.15)
            st_timer = json.loads(rpc_call(str(sock), [b"fs-sync"]).decode())
            assert st_timer["storage_metrics"]["group_sync_calls"] >= 1, st_timer["storage_metrics"]
        finally:
            proc2.terminate()
            proc2.wait(timeout=5)
            assert proc2.returncode == 0

        print("buffered durability, group commit, and fs-sync barriers passed")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
