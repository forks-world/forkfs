#!/usr/bin/env python3
"""End-to-end Linux libfuse3 mount test for forkfs-fuse + forkfsd (--buffered)."""
import errno
import fcntl
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time

if len(sys.argv) != 4:
    sys.exit("usage: fuse_mount_test.py <forkfsd> <forkfs-fuse> <mount-forkfs-linux.py>")
FORKFSD, FUSE_BIN, LAUNCHER = sys.argv[1], sys.argv[2], sys.argv[3]


def start_mount(repo: Path, mnt: Path, runtime: Path, extra_args: list[str]):
    proc = subprocess.Popen(
        [sys.executable, LAUNCHER, FORKFSD, FUSE_BIN, str(repo), str(mnt),
         "--runtime", str(runtime), *extra_args],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    line = proc.stdout.readline()
    if not line:
        err = proc.stderr.read()
        proc.wait(timeout=5)
        raise RuntimeError(f"launcher failed ({proc.returncode}): {err}")
    info = json.loads(line)
    assert info["status"] == "mounted", info
    return proc, info


def stop_mount(proc: subprocess.Popen):
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    assert proc.returncode == 0, f"launcher exit {proc.returncode}: {proc.stderr.read()}"


def main():
    tmp = Path(tempfile.mkdtemp(prefix="ff-fuse-", dir="/tmp"))
    try:
        repo = tmp / "repo.forkfs"
        mnt = tmp / "mnt"
        runtime = tmp / "run"

        # 1. Mount main World read-write with --buffered --writeback
        proc, info = start_mount(repo, mnt, runtime, ["--initialize", "--world", "main", "--buffered"])
        sock = info["socket"]
        try:
            # Basic file & large (>256 KiB) binary I/O
            big = bytes([(i * 31) & 0xFF for i in range(600 * 1024)])
            (mnt / "dir").mkdir(mode=0o750)
            (mnt / "dir/big.bin").write_bytes(big)
            assert (mnt / "dir/big.bin").read_bytes() == big

            # Truncate, chmod, utime
            os.truncate(mnt / "dir/big.bin", 1024)
            assert (mnt / "dir/big.bin").stat().st_size == 1024
            os.chmod(mnt / "dir/big.bin", 0o640)
            assert stat.S_IMODE((mnt / "dir/big.bin").stat().st_mode) == 0o640
            os.utime(mnt / "dir/big.bin", ns=(1700000000_000000000, 1700000001_000000000))
            assert (mnt / "dir/big.bin").stat().st_mtime_ns == 1700000001_000000000

            # Open-unlink semantics
            ou = mnt / "open_unlink.txt"
            fd = os.open(ou, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
            try:
                os.write(fd, b"alive-after-unlink")
                os.unlink(ou)
                assert not ou.exists()
                assert os.pread(fd, 64, 0) == b"alive-after-unlink"
                os.pwrite(fd, b"ALIVE", 0)
                assert os.pread(fd, 5, 0) == b"ALIVE"
            finally:
                os.close(fd)

            # Rename, hardlink, symlink, FIFO
            (mnt / "a.txt").write_bytes(b"alpha")
            os.link(mnt / "a.txt", mnt / "a_link.txt")
            assert (mnt / "a_link.txt").read_bytes() == b"alpha"
            assert (mnt / "a.txt").stat().st_nlink == 2
            os.rename(mnt / "a.txt", mnt / "b.txt")
            assert not (mnt / "a.txt").exists()
            assert (mnt / "b.txt").read_bytes() == b"alpha"

            os.symlink("b.txt", mnt / "sym")
            assert os.readlink(mnt / "sym") == "b.txt"
            assert (mnt / "sym").read_bytes() == b"alpha"

            os.mkfifo(mnt / "pipe", 0o600)
            assert stat.S_ISFIFO((mnt / "pipe").lstat().st_mode)

            # Extended attributes
            os.setxattr(mnt / "b.txt", "user.test", b"val1", os.XATTR_CREATE)
            assert os.getxattr(mnt / "b.txt", "user.test") == b"val1"
            assert "user.test" in os.listxattr(mnt / "b.txt")
            os.setxattr(mnt / "b.txt", "user.test", b"val2", os.XATTR_REPLACE)
            assert os.getxattr(mnt / "b.txt", "user.test") == b"val2"
            os.removexattr(mnt / "b.txt", "user.test")
            assert "user.test" not in os.listxattr(mnt / "b.txt")

            # fsync durability barrier + flock
            fd2 = os.open(mnt / "b.txt", os.O_RDWR)
            try:
                fcntl.flock(fd2, fcntl.LOCK_EX | fcntl.LOCK_NB)
                os.pwrite(fd2, b"BETA!", 0)
                os.fsync(fd2)
                fcntl.flock(fd2, fcntl.LOCK_UN)
            finally:
                os.close(fd2)

            # Live snapshot + fork while mounted!
            subprocess.run([FORKFSD, "request", sock, "fs-snapshot", "snap1"], check=True, stdout=subprocess.DEVNULL)
            subprocess.run([FORKFSD, "request", sock, "fs-fork", "snap1", "work"], check=True, stdout=subprocess.DEVNULL)
            (mnt / "b.txt").write_bytes(b"post-snap")

            # statvfs works
            sv = os.statvfs(mnt)
            assert sv.f_bsize > 0
        finally:
            stop_mount(proc)

        # 2. Mount immutable revision read-only and verify snapshot isolation + EROFS
        mnt_ro = tmp / "mnt_ro"
        rt_ro = tmp / "run_ro"
        proc_ro, _ = start_mount(repo, mnt_ro, rt_ro, ["--revision", "snap1"])
        try:
            assert (mnt_ro / "b.txt").read_bytes() == b"BETA!"
            try:
                (mnt_ro / "should_fail").write_bytes(b"no")
                raise AssertionError("expected EROFS on revision mount")
            except OSError as exc:
                assert exc.errno == errno.EROFS, exc
        finally:
            stop_mount(proc_ro)

        # 3. Offline integrity check
        subprocess.run([FORKFSD, "check", str(repo)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([FORKFSD, "fs-check", str(repo)], check=True, stdout=subprocess.DEVNULL)
        print("Linux libfuse3 mount integration test passed")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
