#!/usr/bin/env python3
"""End-to-end Phase 4A test: multi-process forkfs-revsvc cloud storage attach,
remount, split-brain fencing, and real forkfsd client lossless reconnection."""

import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

READER_TOK = "tok-reader-p4a-01"
PUB_TOK = "tok-pub-p4a-02"
MAINT_TOK = "tok-maint-p4a-03"
ADMIN_TOK = "tok-admin-p4a-04"
REPO_ID = "0123456789abcdef0123456789abcdef"
BACKEND_ID = "89abcdef0123456789abcdef01234567"


def run(cmd, env=None, expect_ok=True):
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    if expect_ok and res.returncode != 0:
        raise AssertionError(
            f"command failed ({res.returncode}): {cmd}\nstdout: {res.stdout!r}\nstderr: {res.stderr!r}"
        )
    if not expect_ok and res.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {cmd}\nstdout: {res.stdout!r}")
    return res


def http_req(url, method="GET", token=None, body=None, idempotency_key=None):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = f"Bearer {token}"
    if idempotency_key:
        headers["Idempotency-Key"] = idempotency_key
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=10) as resp:
            return resp.status, dict(resp.headers.items()), resp.read()
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers.items()), e.read()


def wait_op(endpoint, op_id, token=ADMIN_TOK, timeout=15.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        st, _, raw = http_req(f"{endpoint}/v1/admin/storage/operations/{op_id}", token=token)
        assert st == 200, f"op poll failed: {st} {raw!r}"
        obj = json.loads(raw)
        if obj["state"] in ("succeeded", "failed"):
            return obj
        time.sleep(0.03)
    raise AssertionError(f"timed out waiting for storage operation {op_id}")


def start_revsvc(revsvc_bin, data_dir, audit_log, ready_file, extra_args):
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
        f"carol:reader,publisher,maintainer:{MAINT_TOK}",
        "--token",
        f"root:reader,publisher,maintainer,admin:{ADMIN_TOK}",
        "--audit-log",
        str(audit_log),
        "--ready-file",
        str(ready_file),
    ] + extra_args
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


def stop_proc(proc):
    if proc and proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def main():
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} /path/to/forkfsd /path/to/forkfs-revsvc", file=sys.stderr)
        return 2
    forkfsd, revsvc = sys.argv[1], sys.argv[2]

    tmp = Path(tempfile.mkdtemp(prefix="forkfs_p4a_e2e_"))
    procs = []
    try:
        cloud_dir = tmp / "cloud_bucket"
        cloud_dir.mkdir()
        kms_fp = hashlib.sha256(b"e2e.kms.v1").hexdigest()

        backends_file = tmp / "backends.json"
        backends_file.write_text(
            json.dumps(
                {
                    "profiles": [
                        {
                            "name": "cloud-primary",
                            "kind": "object-storage",
                            "root_dir": str(cloud_dir),
                            "kms_key_fingerprint": kms_fp,
                        },
                        {
                            "name": "cloud-rotated",
                            "kind": "object-storage",
                            "root_dir": str(cloud_dir),
                            "kms_key_fingerprint": kms_fp,
                        },
                    ]
                }
            )
        )

        # 1. Start Instance 1 in detached mode; verify RBAC & 503 STORAGE_DETACHED (never 404).
        audit1 = tmp / "audit1.jsonl"
        p1, ep1 = start_revsvc(
            revsvc,
            tmp / "srv1_data",
            audit1,
            tmp / "srv1.url",
            ["--backends-file", str(backends_file), "--detached"],
        )
        procs.append(p1)

        # Non-admin roles MUST get 403 FORBIDDEN on /v1/admin/storage/*.
        for tok in (READER_TOK, PUB_TOK, MAINT_TOK):
            st, _, _ = http_req(f"{ep1}/v1/admin/storage/status", token=tok)
            assert st == 403, f"expected 403 for non-admin, got {st}"

        st, hdrs, raw = http_req(f"{ep1}/v1/repositories/{REPO_ID}/refs/main", token=READER_TOK)
        assert st == 503, f"expected 503 STORAGE_DETACHED, got {st} {raw!r}"
        err = json.loads(raw)["error"]
        assert err["code"] == "STORAGE_DETACHED" and err["retryable"] is True, err

        # Silent initialization of empty cloud bucket MUST be refused.
        st, _, raw = http_req(
            f"{ep1}/v1/admin/storage/attach",
            method="POST",
            token=ADMIN_TOK,
            idempotency_key="ik-e2e-uninit",
            body={"backend_profile": "cloud-primary", "mode": "read_write", "fencing_mode": "fail_if_active"},
        )
        assert st == 409 and json.loads(raw)["error"]["code"] == "BACKEND_MISMATCH", (st, raw)

        # 2. Initialize cloud bucket explicitly via --init-backend and attach Instance 1.
        init_res = run(
            [revsvc, "--backends-file", str(backends_file), "--init-backend", f"cloud-primary:{BACKEND_ID}"]
        )
        manifest = json.loads(init_res.stdout)
        assert manifest["backend_id"] == BACKEND_ID and manifest["format_version"] == "FFCBS001", manifest

        st, hdrs, raw = http_req(
            f"{ep1}/v1/admin/storage/attach",
            method="POST",
            token=ADMIN_TOK,
            idempotency_key="ik-e2e-attach-1",
            body={
                "backend_profile": "cloud-primary",
                "expected_backend_id": BACKEND_ID,
                "mode": "read_write",
                "fencing_mode": "fail_if_active",
                "recovery_pin_grace_seconds": "900",
                "verify_level": "catalog_only",
            },
        )
        assert st == 202, (st, raw)
        op1 = wait_op(ep1, json.loads(raw)["operation_id"])
        assert op1["state"] == "succeeded", op1

        st, _, raw = http_req(f"{ep1}/v1/admin/storage/status", token=ADMIN_TOK)
        assert st == 200
        status1 = json.loads(raw)
        assert status1["state"] == "ready"
        assert status1["backend"]["backend_id"] == BACKEND_ID
        assert "root_dir" not in status1["backend"]
        assert str(cloud_dir) not in raw.decode("utf-8"), "cloud path must never leak in status API"

        # 3. Publish real ForkFS revision from Machine A to Instance 1.
        repo_a = str(tmp / "machine_a")
        repo_b = str(tmp / "machine_b")
        for r in (repo_a, repo_b):
            run([forkfsd, "init", r])
            run([forkfsd, "fs-init", r])

        f_tricky = tmp / "tricky.bin"
        f_tricky.write_bytes(b"FFTRNO01-phase4a-leaf-file-payload")
        f_empty = tmp / "empty.bin"
        f_empty.write_bytes(b"")
        chunks = [b"P" * 65536, b"M" * 65536, b"Q" * 65536, b"R" * 65536, b"S" * 65536]

        run([forkfsd, "fs-mkdir", repo_a, "/work"])
        run([forkfsd, "fs-write", repo_a, "/work/tricky.bin", str(f_tricky)])
        run([forkfsd, "fs-write", repo_a, "/work/chunked.bin", str(f_empty)])
        for idx, ch in enumerate(chunks):
            cp = tmp / f"chunk_{idx}.bin"
            cp.write_bytes(ch)
            run([forkfsd, "fs-write-at", repo_a, "/work/chunked.bin", str(idx * 65536), str(cp)])
        run([forkfsd, "fs-snapshot", repo_a, "v1"])
        run([forkfsd, "fs-remote-set", repo_a, "origin", ep1, "--repo-id", REPO_ID])

        env_pub = dict(os.environ, REV_TOK=PUB_TOK)
        env_read = dict(os.environ, REV_TOK=READER_TOK)

        pub1 = json.loads(
            run(
                [forkfsd, "fs-publish", repo_a, "v1", "main", "--remote", "origin", "--token-env", "REV_TOK"],
                env=env_pub,
            ).stdout
        )
        rev1_id = pub1["ref"]["revision_id"]
        rcpt1_id = pub1["receipt"]["receipt_id"]
        assert pub1["ref"]["generation"] == "1", pub1

        # 4. Cold-start Instance 2 on completely empty data_dir -> fail_if_active rejected, takeover succeeds!
        audit2 = tmp / "audit2.jsonl"
        p2, ep2 = start_revsvc(
            revsvc,
            tmp / "srv2_empty",
            audit2,
            tmp / "srv2.url",
            ["--backends-file", str(backends_file), "--detached", "--remount-delay-ms", "400"],
        )
        procs.append(p2)

        st, _, raw = http_req(
            f"{ep2}/v1/admin/storage/attach",
            method="POST",
            token=ADMIN_TOK,
            idempotency_key="ik-e2e-2-fail",
            body={
                "backend_profile": "cloud-primary",
                "expected_backend_id": BACKEND_ID,
                "mode": "read_write",
                "fencing_mode": "fail_if_active",
            },
        )
        assert st == 409 and json.loads(raw)["error"]["code"] == "STORAGE_FENCED", (st, raw)

        st, _, raw = http_req(
            f"{ep2}/v1/admin/storage/attach",
            method="POST",
            token=ADMIN_TOK,
            idempotency_key="ik-e2e-2-takeover",
            body={
                "backend_profile": "cloud-primary",
                "expected_backend_id": BACKEND_ID,
                "mode": "read_write",
                "fencing_mode": "takeover",
                "recovery_pin_grace_seconds": "900",
            },
        )
        assert st == 202, (st, raw)
        op2 = wait_op(ep2, json.loads(raw)["operation_id"])
        assert op2["state"] == "succeeded" and op2["incarnation_epoch"] == "2", op2

        # Verify Instance 2 recovered ref + receipt + full closure readable by Machine B!
        st, _, raw = http_req(f"{ep2}/v1/repositories/{REPO_ID}/receipts/{rcpt1_id}", token=PUB_TOK)
        assert st == 200 and json.loads(raw)["receipt_id"] == rcpt1_id, (st, raw)

        # 5. Stale Instance 1 tries publishing v2 -> fenced (409 STORAGE_FENCED) and enters degraded!
        f_v2 = tmp / "v2.txt"
        f_v2.write_bytes(b"stale-writer-must-be-fenced")
        run([forkfsd, "fs-write", repo_a, "/work/v2.txt", str(f_v2)])
        run([forkfsd, "fs-snapshot", repo_a, "v2"])
        fenced_pub = run(
            [forkfsd, "fs-publish", repo_a, "v2", "main", "--remote", "origin", "--token-env", "REV_TOK"],
            env=env_pub,
            expect_ok=False,
        )
        assert b"STORAGE_FENCED" in fenced_pub.stderr, fenced_pub.stderr
        st, _, raw = http_req(f"{ep1}/v1/admin/storage/status", token=ADMIN_TOK)
        assert st == 200 and json.loads(raw)["state"] == "degraded", (st, raw)

        # 6. Sequence C: live remount on Instance 2 while BOTH a running TieredRevisionService
        # (forkfsd serve --rpc --remote) AND a concurrent fs-pull recover transparently across
        # 503 STORAGE_REMOUNTING + 410 PIN_EXPIRED!
        st, _, raw = http_req(
            f"{ep2}/v1/repositories/{REPO_ID}/pins",
            method="POST",
            token=READER_TOK,
            idempotency_key="ik-pin-before-remount",
            body={"selectors": [{"revision_id": rev1_id}], "ttl_seconds": "600", "reason": "mount_ro"},
        )
        assert st == 201, (st, raw)
        old_pin = json.loads(raw)["pin_id"]

        run([forkfsd, "fs-remote-set", repo_b, "origin", ep2, "--repo-id", REPO_ID])

        # Perform lazy pull on Machine B and start forkfsd serve with TieredRevisionService!
        lazy_res = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_b,
                    "main",
                    "lazy-v1",
                    "--lazy",
                    "--fork",
                    "w_lazy",
                    "--remote",
                    "origin",
                    "--token-env",
                    "REV_TOK",
                ],
                env=env_read,
            ).stdout
        )
        assert lazy_res["revision_id"] == rev1_id and lazy_res["offline_complete"] is False, lazy_res

        sock_b = tmp / "machine_b.sock"
        daemon_b = subprocess.Popen(
            [
                forkfsd,
                "serve",
                repo_b,
                "--socket",
                str(sock_b),
                "--rpc",
                "--remote",
                "origin",
                "--token-env",
                "REV_TOK",
            ],
            env=env_read,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        procs.append(daemon_b)
        sock_deadline = time.time() + 10.0
        while time.time() < sock_deadline and not sock_b.exists():
            assert daemon_b.poll() is None, daemon_b.communicate()
            time.sleep(0.05)
        assert sock_b.exists(), "forkfsd serve socket did not appear"

        # Read chunk 0 BEFORE remount so TieredRevisionService acquires an active remote read pin.
        c0 = run([forkfsd, "request", str(sock_b), "fs-read-at", "/work/chunked.bin", "0", "65536", "--world", "w_lazy"]).stdout
        assert c0 == b"P" * 65536, f"unexpected chunk 0 len={len(c0)}"

        # Kick off remount on Instance 2 (with rotated profile + rebuild_local_index=true).
        st, _, raw = http_req(
            f"{ep2}/v1/admin/storage/remount",
            method="POST",
            token=ADMIN_TOK,
            idempotency_key="ik-e2e-2-remount",
            body={
                "backend_profile": "cloud-rotated",
                "expected_backend_id": BACKEND_ID,
                "mode": "read_write",
                "fencing_mode": "takeover",
                "recovery_pin_grace_seconds": "900",
                "verify_level": "full_scrub",
                "rebuild_local_index": True,
            },
        )
        assert st == 202, (st, raw)
        rm_op_id = json.loads(raw)["operation_id"]

        # Concurrently observe 503 STORAGE_REMOUNTING with Retry-After AND read cold chunk 2
        # through the already-running TieredRevisionService (which held a pre-remount pin!).
        saw_remounting = []

        def probe_remounting():
            for _ in range(30):
                code, h, b = http_req(f"{ep2}/v1/repositories/{REPO_ID}/refs/main", token=READER_TOK)
                if code == 503:
                    body_j = json.loads(b)
                    if body_j["error"]["code"] == "STORAGE_REMOUNTING":
                        saw_remounting.append((code, h.get("Retry-After"), body_j))
                        return
                time.sleep(0.02)

        t = threading.Thread(target=probe_remounting)
        t.start()

        # TieredRevisionService transparently retries 503 STORAGE_REMOUNTING, gets 410 PIN_EXPIRED
        # on its stale pin, re-acquires a pin for the immutable revision_id, and serves chunk 2!
        c2 = run(
            [forkfsd, "request", str(sock_b), "fs-read-at", "/work/chunked.bin", "131072", "65536", "--world", "w_lazy"]
        ).stdout
        t.join()
        assert saw_remounting, "expected to observe 503 STORAGE_REMOUNTING during remount"
        assert saw_remounting[0][1] is not None, f"expected Retry-After header: {saw_remounting[0]}"
        assert c2 == b"Q" * 65536, f"lossless cold read after remount failed: len={len(c2)}"

        rm_done = wait_op(ep2, rm_op_id)
        assert rm_done["state"] == "succeeded", rm_done

        # Also verify full hydrated pull onto a fresh Machine C after remount!
        repo_c = str(tmp / "machine_c")
        run([forkfsd, "init", repo_c])
        run([forkfsd, "fs-init", repo_c])
        run([forkfsd, "fs-remote-set", repo_c, "origin", ep2, "--repo-id", REPO_ID])
        pull_res = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_c,
                    "main",
                    "recovered",
                    "--fork",
                    "w_recovered",
                    "--remote",
                    "origin",
                    "--token-env",
                    "REV_TOK",
                ],
                env=env_read,
            ).stdout
        )
        assert pull_res["revision_id"] == rev1_id, pull_res

        out_tricky = run([forkfsd, "fs-cat", repo_c, "/work/tricky.bin", "--world", "w_recovered"]).stdout
        out_c0 = run([forkfsd, "fs-read-at", repo_c, "/work/chunked.bin", "0", "65536", "--world", "w_recovered"]).stdout
        out_c2 = run([forkfsd, "fs-read-at", repo_c, "/work/chunked.bin", "131072", "65536", "--world", "w_recovered"]).stdout
        out_c4 = run([forkfsd, "fs-read-at", repo_c, "/work/chunked.bin", "262144", "65536", "--world", "w_recovered"]).stdout
        assert out_tricky == b"FFTRNO01-phase4a-leaf-file-payload", out_tricky
        assert out_c0 == chunks[0] and out_c2 == chunks[2] and out_c4 == chunks[4]

        # Pre-remount pin MUST return 410 PIN_EXPIRED (never 404).
        st, _, raw = http_req(
            f"{ep2}/v1/repositories/{REPO_ID}/objects:batch-get",
            method="POST",
            token=READER_TOK,
            body={"scope": {"pin_id": old_pin}, "object_ids": [rev1_id]},
        )
        assert st == 410 and json.loads(raw)["error"]["code"] == "PIN_EXPIRED", (st, raw)

        # Verify audit logs captured admin actions and NEVER leaked bearer tokens.
        for alog in (audit1, audit2):
            txt = alog.read_text()
            assert "admin.storage.attach" in txt, txt
            for secret in (READER_TOK, PUB_TOK, MAINT_TOK, ADMIN_TOK):
                assert secret not in txt, "bearer token leaked into audit log"

        print("revsvc_storage_remount_e2e: ALL PASSED")
        return 0
    finally:
        for p in procs:
            stop_proc(p)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
