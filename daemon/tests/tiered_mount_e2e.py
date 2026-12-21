#!/usr/bin/env python3
"""E2E test for TieredRevisionService: fs-pull --lazy --fork, forkfsd serve --rpc --remote,
remote read-only revision views, Mode A writable lazy fork, offline cache-hit vs EIO miss,
and full hydration back to offline_complete=true."""

import importlib.util
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

# Reuse the mock server implementation from revision_service_e2e.py
E2E_DIR = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("rev_e2e", E2E_DIR / "revision_service_e2e.py")
rev_e2e = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rev_e2e)


def run(cmd, env=None, expect_ok=True):
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    if expect_ok and res.returncode != 0:
        raise AssertionError(
            f"command failed ({res.returncode}): {cmd}\nstdout: {res.stdout!r}\nstderr: {res.stderr!r}"
        )
    if not expect_ok and res.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {cmd}\nstdout: {res.stdout!r}")
    return res


def wait_for_socket(sock_path: Path, proc, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise AssertionError(f"forkfsd serve exited early ({proc.returncode}): {out!r} {err!r}")
        if sock_path.exists():
            return
        time.sleep(0.05)
    raise AssertionError("timed out waiting for forkfsd RPC socket")


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} /path/to/forkfsd", file=sys.stderr)
        return 2
    forkfsd = sys.argv[1]

    state = rev_e2e.MockRevisionServiceState()
    server = rev_e2e.ReusableTCPServer(("127.0.0.1", 0), rev_e2e.MockRevisionHandler)
    server.state = state
    port = server.server_address[1]
    endpoint = f"http://127.0.0.1:{port}"
    srv_thread = threading.Thread(target=server.serve_forever, daemon=True)
    srv_thread.start()

    tmp = Path(tempfile.mkdtemp(prefix="forkfs_tiered_e2e_"))
    daemon_proc = None
    try:
        repo_a = str(tmp / "machine_a")
        repo_b = str(tmp / "machine_b")
        sock = tmp / "forkfsd.sock"
        shared_repo_id = "0123456789abcdef0123456789abcdef"
        env_tok = dict(os.environ, FORKFS_TEST_TOK=rev_e2e.TOKEN)

        for r in (repo_a, repo_b):
            run([forkfsd, "init", r])
            run([forkfsd, "fs-init", r])
            run([forkfsd, "fs-remote-set", r, "origin", endpoint, "--repo-id", shared_repo_id])

        # 1. Machine A creates a 5-chunk (320 KiB) chunked file + inline file and publishes to remote 'main'
        chunk0 = b"0" * 65536
        chunk1 = b"1" * 65536
        chunk2 = b"2" * 65536
        chunk3 = b"3" * 65536
        chunk4 = b"4" * 65536
        f_empty = tmp / "empty.bin"
        f_empty.write_bytes(b"")
        f_small = tmp / "note.txt"
        f_small.write_bytes(b"hello-lazy-metadata")

        run([forkfsd, "fs-write", repo_a, "/big.bin", str(f_empty)])
        for idx, ch in enumerate((chunk0, chunk1, chunk2, chunk3, chunk4)):
            p = tmp / f"c{idx}.bin"
            p.write_bytes(ch)
            run([forkfsd, "fs-write-at", repo_a, "/big.bin", str(idx * 65536), str(p)])
        run([forkfsd, "fs-write", repo_a, "/note.txt", str(f_small)])
        run([forkfsd, "fs-snapshot", repo_a, "v1"])
        pub = json.loads(
            run(
                [forkfsd, "fs-publish", repo_a, "v1", "main", "--remote", "origin", "--token-env", "FORKFS_TEST_TOK"],
                env=env_tok,
            ).stdout
        )
        v1_id = pub["ref"]["revision_id"]

        # 2. Machine B performs Mode A lazy pull + writable fork!
        lazy_out = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_b,
                    "main",
                    "lazy-main",
                    "--lazy",
                    "--fork",
                    "work",
                    "--remote",
                    "origin",
                    "--token-env",
                    "FORKFS_TEST_TOK",
                ],
                env=env_tok,
            ).stdout
        )
        assert lazy_out["revision_id"] == v1_id, lazy_out
        assert lazy_out["forked_world"] == "work", lazy_out
        assert lazy_out["deferred_chunk_objects"] == "5" and lazy_out["offline_complete"] is False, lazy_out

        # Status & backings explicitly report offline_complete=false
        st_b = json.loads(run([forkfsd, "check", repo_b]).stdout)
        assert st_b["offline_complete"] is False and st_b["remote_backings"] == 1, st_b
        bk_b = json.loads(run([forkfsd, "fs-remote-backings", repo_b]).stdout)
        assert bk_b["offline_complete"] is False and len(bk_b["backings"]) == 1, bk_b

        # Without active TieredRevisionService attached, reading deferred chunk fails with REMOTE_UNAVAILABLE!
        unattached = run([forkfsd, "fs-read-at", repo_b, "/big.bin", "0", "16", "--world", "work"], expect_ok=False)
        assert b"REMOTE_UNAVAILABLE" in unattached.stderr, unattached.stderr

        # Metadata & inline file still work locally!
        assert run([forkfsd, "fs-cat", repo_b, "/note.txt", "--world", "work"]).stdout == b"hello-lazy-metadata"
        run([forkfsd, "check", repo_b])
        run([forkfsd, "gc", repo_b])

        # 3. Start forkfsd serve --rpc --remote origin (attaches TieredRevisionService!)
        daemon_proc = subprocess.Popen(
            [
                forkfsd,
                "serve",
                repo_b,
                "--socket",
                str(sock),
                "--rpc",
                "--remote",
                "origin",
                "--token-env",
                "FORKFS_TEST_TOK",
            ],
            env=env_tok,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        wait_for_socket(sock, daemon_proc)

        # Remote read-only revision view AND Mode A writable world lazily read chunk 0 over RPC!
        gets_before = state.batch_get_calls
        ro_c0 = run([forkfsd, "request", str(sock), "fs-read-at", "/big.bin", "0", "65536", "--revision", "lazy-main"]).stdout
        assert ro_c0 == chunk0
        assert state.batch_get_calls == gets_before + 1

        # Second read (on Mode A world) hits isolated ReadCache -> 0 new network fetches!
        work_c0 = run([forkfsd, "request", str(sock), "fs-read-at", "/big.bin", "0", "65536", "--world", "work"]).stdout
        assert work_c0 == chunk0
        assert state.batch_get_calls == gets_before + 1

        # Status over RPC shows tiered_remote_attached=true, remote_fetches >= 1, read_cache_hits >= 1
        rpc_status = json.loads(run([forkfsd, "request", str(sock), "status"]).stdout)
        assert rpc_status["tiered_remote_attached"] is True, rpc_status
        assert rpc_status["remote_fetches"] >= 1 and rpc_status["read_cache_hits"] >= 1, rpc_status

        # Write a local file into Mode A writable world over RPC
        f_local = tmp / "local.txt"
        f_local.write_bytes(b"written-locally-in-mode-a")
        run([forkfsd, "request", str(sock), "fs-write", "/local.txt", str(f_local), "--world", "work"])
        assert run([forkfsd, "request", str(sock), "fs-cat", "/local.txt", "--world", "work"]).stdout == b"written-locally-in-mode-a"

        # Publish a new v2 revision with a distinct chunk, then run fs-pull --lazy OVER RPC on the already-running daemon!
        chunk0_v2 = b"V" * 65536
        f_c0_v2 = tmp / "c0_v2.bin"
        f_c0_v2.write_bytes(chunk0_v2)
        run([forkfsd, "fs-write-at", repo_a, "/big.bin", "0", str(f_c0_v2)])
        run([forkfsd, "fs-snapshot", repo_a, "v2"])
        run(
            [
                forkfsd,
                "fs-publish",
                repo_a,
                "v2",
                "main",
                "--expected-generation",
                "1",
                "--remote",
                "origin",
                "--token-env",
                "FORKFS_TEST_TOK",
            ],
            env=env_tok,
        )
        rpc_lazy = json.loads(
            run(
                [
                    forkfsd,
                    "request",
                    str(sock),
                    "fs-pull",
                    "main",
                    "lazy-v2",
                    "--lazy",
                    "--fork",
                    "work-v2",
                    "--remote",
                    "origin",
                    "--token",
                    rev_e2e.TOKEN,
                ]
            ).stdout
        )
        assert rpc_lazy["offline_complete"] is False, rpc_lazy
        assert run([forkfsd, "request", str(sock), "fs-read-at", "/big.bin", "0", "65536", "--world", "work-v2"]).stdout == chunk0_v2

        # Stop remote server -> cached chunk 0 & local file STILL work, uncached chunk 2 fails with EIO!
        server.shutdown()
        server.server_close()

        assert run([forkfsd, "request", str(sock), "fs-read-at", "/big.bin", "0", "65536", "--world", "work"]).stdout == chunk0
        assert run([forkfsd, "request", str(sock), "fs-cat", "/local.txt", "--world", "work"]).stdout == b"written-locally-in-mode-a"
        miss = run(
            [forkfsd, "request", str(sock), "fs-read-at", "/big.bin", "131072", "65536", "--world", "work"],
            expect_ok=False,
        )
        assert b"REMOTE_UNAVAILABLE" in miss.stderr, miss.stderr

        # Stop forkfsd serve cleanly
        daemon_proc.send_signal(signal.SIGTERM)
        daemon_proc.wait(timeout=5)
        daemon_proc = None

        # Restart mock server on new port, update remote, hydrate lazy-main -> offline_complete becomes true!
        server2 = rev_e2e.ReusableTCPServer(("127.0.0.1", 0), rev_e2e.MockRevisionHandler)
        server2.state = state
        ep2 = f"http://127.0.0.1:{server2.server_address[1]}"
        t2 = threading.Thread(target=server2.serve_forever, daemon=True)
        t2.start()
        try:
            run([forkfsd, "fs-remote-set", repo_b, "origin", ep2, "--repo-id", shared_repo_id])
            run(
                [forkfsd, "fs-hydrate", repo_b, rpc_lazy["revision_id"], "lazy-v2", "--remote", "origin", "--token-env", "FORKFS_TEST_TOK"],
                env=env_tok,
            )
        finally:
            server2.shutdown()
            server2.server_close()

        st_done = json.loads(run([forkfsd, "check", repo_b]).stdout)
        assert st_done["offline_complete"] is True and st_done["remote_backings"] == 0, st_done
        assert run([forkfsd, "fs-cat", repo_b, "/big.bin", "--world", "work"]).stdout == chunk0 + chunk1 + chunk2 + chunk3 + chunk4
        run([forkfsd, "check", repo_b])
        run([forkfsd, "gc", repo_b])

        print("tiered_mount_e2e: ALL PASSED")
        return 0
    finally:
        if daemon_proc is not None and daemon_proc.poll() is None:
            daemon_proc.send_signal(signal.SIGTERM)
            try:
                daemon_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                daemon_proc.kill()
        try:
            server.shutdown()
            server.server_close()
        except Exception:
            pass
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
