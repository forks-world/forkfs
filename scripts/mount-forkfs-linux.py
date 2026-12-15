#!/usr/bin/env python3
"""Foreground lifecycle launcher for forkfsd + forkfs-fuse on Linux.

Starts one resident forkfsd and one FUSE mount for a World or immutable revision,
prints a JSON readiness line once mounted, and cleanly unmounts + stops on SIGINT/SIGTERM.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time


def is_mounted(mnt: Path) -> bool:
    try:
        return os.stat(mnt).st_dev != os.stat(mnt.parent).st_dev
    except OSError:
        return False


def wait_file(path: Path, proc: subprocess.Popen, timeout: float = 10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"process exited early with code {proc.returncode}")
        if path.exists():
            return
        time.sleep(0.02)
    raise RuntimeError(f"timed out waiting for {path}")


def wait_mounted(mnt: Path, proc: subprocess.Popen, timeout: float = 10.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"forkfs-fuse exited early with code {proc.returncode}")
        if is_mounted(mnt):
            return
        time.sleep(0.02)
    raise RuntimeError(f"timed out waiting for mount at {mnt}")


def unmount(mnt: Path, lazy: bool = False) -> bool:
    if not is_mounted(mnt):
        return True
    cmd = ["fusermount3", "-u"]
    if lazy:
        cmd.append("-z")
    cmd.append(str(mnt))
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return r.returncode == 0 or not is_mounted(mnt)


def main() -> int:
    ap = argparse.ArgumentParser(description="Start forkfsd and mount a Linux FUSE volume")
    ap.add_argument("forkfsd", type=Path, help="Path to forkfsd binary")
    ap.add_argument("fuse_bin", type=Path, help="Path to forkfs-fuse binary")
    ap.add_argument("repository", type=Path, help="Path to forkfs repository directory")
    ap.add_argument("mountpoint", type=Path, help="Empty directory to mount on")
    ap.add_argument("--runtime", required=True, type=Path, help="Private 0700 runtime dir for Unix socket")
    group = ap.add_mutually_exclusive_group()
    group.add_argument("--world", default=None, help="World name to mount read-write (default: main)")
    group.add_argument("--revision", default=None, help="Immutable revision name to mount read-only")
    ap.add_argument("--initialize", action="store_true", help="Create a new repository and main World")
    ap.add_argument("--buffered", action="store_true", help="Enable buffered group-commit durability in forkfsd")
    ap.add_argument("--flush-ms", type=int, default=50, help="Periodic flush interval in ms for --buffered")
    ap.add_argument("--writeback", action="store_true", help="Enable FUSE_CAP_WRITEBACK_CACHE")
    ap.add_argument("--timeout", type=float, default=1.0, help="Kernel attr/entry cache timeout in seconds")
    args = ap.parse_args()

    repo = args.repository.resolve()
    mnt = args.mountpoint.resolve()
    runtime = args.runtime.resolve()
    if len({repo, mnt, runtime}) != 3:
        sys.stderr.write("mount-forkfs-linux: repository, mountpoint, and runtime must be distinct paths\n")
        return 2

    if args.initialize:
        if repo.exists():
            sys.stderr.write(f"mount-forkfs-linux: refusing --initialize on existing path {repo}\n")
            return 2
        subprocess.run([str(args.forkfsd), "init", str(repo)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(args.forkfsd), "fs-init", str(repo)], check=True, stdout=subprocess.DEVNULL)

    runtime.mkdir(parents=True, exist_ok=True)
    os.chmod(runtime, 0o700)
    mnt.mkdir(parents=True, exist_ok=True)
    if any(mnt.iterdir()):
        sys.stderr.write(f"mount-forkfs-linux: mountpoint {mnt} must be empty\n")
        return 2

    sock = runtime / "control.sock"
    if sock.exists():
        sys.stderr.write(f"mount-forkfs-linux: socket path {sock} already exists\n")
        return 2

    daemon_cmd = [str(args.forkfsd), "serve", str(repo), "--socket", str(sock), "--rpc"]
    if args.buffered:
        daemon_cmd += ["--buffered", "--flush-ms", str(args.flush_ms)]

    fuse_cmd = [str(args.fuse_bin), "--socket", str(sock), "--mount", str(mnt),
                "--timeout", str(args.timeout)]
    if args.revision is not None:
        fuse_cmd += ["--revision", args.revision]
    else:
        fuse_cmd += ["--world", args.world or "main"]
    if args.writeback and args.revision is None:
        fuse_cmd.append("--writeback")

    stopping = False

    def handle_sig(signum, frame):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    daemon = None
    fuse_proc = None
    try:
        daemon = subprocess.Popen(daemon_cmd, stdout=subprocess.DEVNULL)
        wait_file(sock, daemon)
        fuse_proc = subprocess.Popen(fuse_cmd, stdout=subprocess.DEVNULL)
        wait_mounted(mnt, fuse_proc)

        info = {
            "status": "mounted",
            "repository": str(repo),
            "mountpoint": str(mnt),
            "socket": str(sock),
            "view": args.revision if args.revision is not None else (args.world or "main"),
            "read_only": args.revision is not None,
            "buffered": args.buffered,
        }
        print(json.dumps(info), flush=True)

        while not stopping:
            if daemon.poll() is not None or fuse_proc.poll() is not None:
                break
            time.sleep(0.05)
    except Exception as exc:
        sys.stderr.write(f"mount-forkfs-linux: {exc}\n")
        return 1
    finally:
        if not unmount(mnt, lazy=False):
            unmount(mnt, lazy=True)
        if fuse_proc is not None and fuse_proc.poll() is None:
            fuse_proc.terminate()
            try:
                fuse_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                fuse_proc.kill()
                fuse_proc.wait()
        if daemon is not None and daemon.poll() is None:
            daemon.terminate()
            try:
                daemon.wait(timeout=5)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait()
        if sock.exists():
            try:
                sock.unlink()
            except OSError:
                pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
