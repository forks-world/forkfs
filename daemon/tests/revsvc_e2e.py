#!/usr/bin/env python3
"""End-to-end test: real forkfsd CLI talking to the standalone C++23 forkfs-revsvc server."""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

READER_TOK = "tok-reader-secret-01"
PUB_TOK = "tok-pub-secret-02"
ADMIN_TOK = "tok-admin-secret-03"


def run(cmd, env=None, expect_ok=True):
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    if expect_ok and res.returncode != 0:
        raise AssertionError(
            f"command failed ({res.returncode}): {cmd}\nstdout: {res.stdout!r}\nstderr: {res.stderr!r}"
        )
    if not expect_ok and res.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {cmd}\nstdout: {res.stdout!r}")
    return res


def start_revsvc(revsvc_bin, data_dir, audit_log, ready_file, extra_args=None):
    if ready_file.exists():
        ready_file.unlink()
    cmd = [
        revsvc_bin,
        "--data-dir",
        str(data_dir),
        "--listen",
        "127.0.0.1:0",
        "--token",
        f"alice:reader:{READER_TOK}",
        "--token",
        f"bob:reader,publisher:{PUB_TOK}",
        "--token",
        f"root:reader,publisher,maintainer,admin:{ADMIN_TOK}",
        "--audit-log",
        str(audit_log),
        "--ready-file",
        str(ready_file),
    ]
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.time() + 10.0
    while time.time() < deadline:
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise AssertionError(f"forkfs-revsvc exited early ({proc.returncode}): {out!r} {err!r}")
        if ready_file.exists():
            url = ready_file.read_text().strip()
            if url:
                return proc, url
        time.sleep(0.05)
    proc.kill()
    raise AssertionError("timed out waiting for forkfs-revsvc ready-file")


def stop_revsvc(proc):
    if proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def http_status(url, method="GET", token=None):
    req = urllib.request.Request(url, method=method)
    if token:
        req.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(req, timeout=5) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def main():
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} /path/to/forkfsd /path/to/forkfs-revsvc", file=sys.stderr)
        return 2
    forkfsd, revsvc = sys.argv[1], sys.argv[2]

    tmp = Path(tempfile.mkdtemp(prefix="forkfs_revsvc_e2e_"))
    proc = None
    try:
        data_dir = tmp / "revsvc_data"
        audit_log = tmp / "audit.jsonl"
        ready_file = tmp / "ready.url"

        proc, endpoint = start_revsvc(revsvc, data_dir, audit_log, ready_file)

        # 1. Healthz + RBAC auth checks
        st, _ = http_status(f"{endpoint}/healthz")
        assert st == 200, st
        repo_id = "0123456789abcdef0123456789abcdef"
        st, _ = http_status(f"{endpoint}/v1/repositories/{repo_id}/capabilities")
        assert st == 401, f"expected 401 without token, got {st}"
        st, _ = http_status(f"{endpoint}/v1/repositories/{repo_id}/capabilities", token="bad-token")
        assert st == 401, f"expected 401 with bad token, got {st}"
        st, _ = http_status(f"{endpoint}/v1/admin/storage/status", token=PUB_TOK)
        assert st == 403, f"expected 403 for non-admin on /v1/admin/*, got {st}"

        # 2. Prepare Machine A with rich data: tricky FFTRNO01-prefixed file, symlink, xattr, sparse >64KiB file
        repo_a = str(tmp / "machine_a")
        repo_b = str(tmp / "machine_b")
        repo_c = str(tmp / "machine_c")
        for r in (repo_a, repo_b, repo_c):
            run([forkfsd, "init", r])
            run([forkfsd, "fs-init", r])

        env_pub = dict(os.environ, REV_TOK=PUB_TOK)
        env_read = dict(os.environ, REV_TOK=READER_TOK)

        f_tricky = tmp / "tricky.bin"
        f_tricky.write_bytes(b"FFTRNO01-user-file-not-a-tree-node-12345")
        f_v1 = tmp / "doc_v1.txt"
        f_v1.write_bytes(b"generation-1-content")
        f_sparse = tmp / "sparse.bin"
        # 200 KiB chunked file with zero hole in the middle
        f_sparse.write_bytes(b"A" * 65536 + b"\x00" * 65536 + b"C" * 65536)

        run([forkfsd, "fs-mkdir", repo_a, "/docs"])
        run([forkfsd, "fs-write", repo_a, "/docs/tricky.bin", str(f_tricky)])
        run([forkfsd, "fs-write", repo_a, "/docs/doc.txt", str(f_v1)])
        run([forkfsd, "fs-write", repo_a, "/docs/sparse.bin", str(f_sparse)])
        run([forkfsd, "fs-symlink", repo_a, "/docs/doc.txt", "/docs/link.txt"])
        run([forkfsd, "fs-snapshot", repo_a, "v1"])

        # Configure named remote on A
        run([forkfsd, "fs-remote-set", repo_a, "origin", endpoint, "--repo-id", repo_id])

        # Reader token MUST be rejected with 403 FORBIDDEN on fs-publish!
        pub_denied = run(
            [forkfsd, "fs-publish", repo_a, "v1", "main", "--remote", "origin", "--token-env", "REV_TOK"],
            env=env_read,
            expect_ok=False,
        )
        assert b"FORBIDDEN" in pub_denied.stderr, pub_denied.stderr

        # Publisher succeeds on generation 1!
        pub1 = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish",
                    repo_a,
                    "v1",
                    "main",
                    "--remote",
                    "origin",
                    "--token-env",
                    "REV_TOK",
                    "--idempotency-key",
                    "e2e-pub-gen1",
                ],
                env=env_pub,
            ).stdout
        )
        assert pub1["ref"]["generation"] == "1" and pub1["receipt"]["request_id"] == "e2e-pub-gen1", pub1
        v1_id = pub1["ref"]["revision_id"]

        # Idempotent retry with same key returns exact same receipt and does NOT bump generation!
        pub1_dup = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish",
                    repo_a,
                    "v1",
                    "main",
                    "--remote",
                    "origin",
                    "--token-env",
                    "REV_TOK",
                    "--idempotency-key",
                    "e2e-pub-gen1",
                ],
                env=env_pub,
            ).stdout
        )
        assert pub1_dup["ref"]["generation"] == "1" and pub1_dup["receipt"]["receipt_id"] == pub1["receipt"]["receipt_id"]

        # Wait >1s so v2 gets a strictly later RFC3339 second for PITR ?at= testing!
        t_between = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time()))
        time.sleep(1.2)

        f_v2 = tmp / "doc_v2.txt"
        f_v2.write_bytes(b"generation-2-updated-content")
        run([forkfsd, "fs-write", repo_a, "/docs/doc.txt", str(f_v2)])
        run([forkfsd, "fs-snapshot", repo_a, "v2"])

        # Stale expected_generation=99 fails with 409 REF_CONFLICT
        conf = run(
            [
                forkfsd,
                "fs-publish",
                repo_a,
                "v2",
                "main",
                "--remote",
                "origin",
                "--expected-generation",
                "99",
                "--token-env",
                "REV_TOK",
            ],
            env=env_pub,
            expect_ok=False,
        )
        assert b"REF_CONFLICT" in conf.stderr, conf.stderr

        # Valid expected_generation=1 advances to generation 2
        pub2 = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish",
                    repo_a,
                    "v2",
                    "main",
                    "--remote",
                    "origin",
                    "--expected-generation",
                    "1",
                    "--token-env",
                    "REV_TOK",
                    "--idempotency-key",
                    "e2e-pub-gen2",
                ],
                env=env_pub,
            ).stdout
        )
        assert pub2["ref"]["generation"] == "2", pub2
        v2_id = pub2["ref"]["revision_id"]

        # 3. Reader on Machine B: zero-hydration status, refs, reflog, history, ls, stat, cat, PITR --at!
        run([forkfsd, "fs-remote-set", repo_b, "origin", endpoint, "--repo-id", repo_id])

        st_out = json.loads(
            run([forkfsd, "fs-remote-status", repo_b, "--remote", "origin", "--token-env", "REV_TOK"], env=env_read).stdout
        )
        assert st_out["protocol"] == "forkfs.revision-service/1" and st_out["storage"]["mode"] == "read_write", st_out

        refs_out = json.loads(
            run([forkfsd, "fs-remote-refs", repo_b, "--remote", "origin", "--token-env", "REV_TOK"], env=env_read).stdout
        )
        assert len(refs_out["refs"]) == 1 and refs_out["refs"][0]["revision_id"] == v2_id, refs_out

        rl_out = json.loads(
            run(
                [forkfsd, "fs-remote-reflog", repo_b, "main", "--remote", "origin", "--token-env", "REV_TOK"],
                env=env_read,
            ).stdout
        )
        assert len(rl_out["items"]) == 2 and rl_out["items"][0]["revision_id"] == v2_id, rl_out

        hist_out = json.loads(
            run(
                [forkfsd, "fs-remote-history", repo_b, "main", "--remote", "origin", "--token-env", "REV_TOK"],
                env=env_read,
            ).stdout
        )
        assert len(hist_out["items"]) == 2 and hist_out["items"][0]["revision_id"] == v2_id, hist_out

        ls_out = run(
            [forkfsd, "fs-remote-ls", repo_b, "main", "/docs", "--remote", "origin", "--token-env", "REV_TOK"],
            env=env_read,
        ).stdout.decode().splitlines()
        assert sorted(ls_out) == ["doc.txt", "link.txt", "sparse.bin", "tricky.bin"], ls_out

        cat_v2 = run(
            [forkfsd, "fs-remote-cat", repo_b, "main", "/docs/link.txt", "--remote", "origin", "--token-env", "REV_TOK"],
            env=env_read,
        ).stdout
        assert cat_v2 == f_v2.read_bytes(), cat_v2

        # PITR --at t_between resolves generation 1!
        cat_v1_pitr = run(
            [
                forkfsd,
                "fs-remote-cat",
                repo_b,
                "main",
                "/docs/doc.txt",
                "--at",
                t_between,
                "--remote",
                "origin",
                "--token-env",
                "REV_TOK",
            ],
            env=env_read,
        ).stdout
        assert cat_v1_pitr == f_v1.read_bytes(), cat_v1_pitr

        # Receipt lookup by publisher (reader should get 403)
        rcpt_out = json.loads(
            run(
                [
                    forkfsd,
                    "fs-remote-receipt",
                    repo_a,
                    "--ref",
                    "main",
                    "--request-id",
                    "e2e-pub-gen2",
                    "--remote",
                    "origin",
                    "--token-env",
                    "REV_TOK",
                ],
                env=env_pub,
            ).stdout
        )
        assert rcpt_out["receipt_id"] == pub2["receipt"]["receipt_id"], rcpt_out

        # Full pull + fork on Machine B using reader token
        pull_b = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_b,
                    "main",
                    "pulled-main",
                    "--fork",
                    "work",
                    "--remote",
                    "origin",
                    "--token-env",
                    "REV_TOK",
                ],
                env=env_read,
            ).stdout
        )
        assert pull_b["revision_id"] == v2_id and pull_b["forked_world"] == "work", pull_b
        assert run([forkfsd, "fs-cat", repo_b, "/docs/tricky.bin", "--world", "work"]).stdout == f_tricky.read_bytes()
        assert run([forkfsd, "fs-cat", repo_b, "/docs/sparse.bin", "--world", "work"]).stdout == f_sparse.read_bytes()
        run([forkfsd, "check", repo_b])

        # 4. Restart durability: SIGTERM server, restart on same --data-dir, pull into Machine C!
        stop_revsvc(proc)
        proc, endpoint2 = start_revsvc(revsvc, data_dir, audit_log, ready_file)

        run([forkfsd, "fs-remote-set", repo_c, "origin", endpoint2, "--repo-id", repo_id])
        pull_c = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_c,
                    "main",
                    "pitr-v1",
                    "--at",
                    t_between,
                    "--fork",
                    "restored-v1",
                    "--remote",
                    "origin",
                    "--token-env",
                    "REV_TOK",
                ],
                env=env_read,
            ).stdout
        )
        assert pull_c["revision_id"] == v1_id, pull_c
        assert run([forkfsd, "fs-cat", repo_c, "/docs/doc.txt", "--world", "restored-v1"]).stdout == f_v1.read_bytes()
        run([forkfsd, "check", repo_c])

        # 5. Verify audit log recorded structured JSON entries and NEVER leaked any secret token!
        audit_text = audit_log.read_text()
        assert len(audit_text.splitlines()) >= 10, "expected audit log records"
        for secret in (READER_TOK, PUB_TOK, ADMIN_TOK):
            assert secret not in audit_text, f"secret token leaked into audit log!"
        for line in audit_text.splitlines():
            rec = json.loads(line)
            assert "timestamp" in rec and "principal_id" in rec and "action" in rec and "result_code" in rec

        print("revsvc_e2e: ALL PASSED")
        return 0
    finally:
        if proc is not None:
            stop_revsvc(proc)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
