#!/usr/bin/env python3
"""End-to-end tests for ForkFS Revision Service client (Phase 1 + Phase 3).

Spins up an in-process spec-compliant Revision Service HTTP v1 mock server
(including FFPK0001 pack verification, FFIN0001 Merkle inventory generation,
CAS ref generations, idempotency replay, transient 503 retries, and read-only
pin fallback) and exercises real `forkfsd` CLI and RPC workflows across
multiple independent containers.
"""

import hashlib
import http.server
import json
import os
import shutil
import socketserver
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path


ZERO32 = b"\x00" * 32
PACK_CTX_DOMAIN = b"forkfs.revision-service.pack-ctx.v1\x00"
PACK_DIGEST_DOMAIN = b"forkfs.revision-service.pack.v1\x00"
INV_NODE_DOMAIN = b"forkfs.revision-service.inventory.v1\x00"
TOKEN = "test-secret-token-42"


def sha256(data: bytes) -> bytes:
    return hashlib.sha256(data).digest()


def forkfs_object_id(payload: bytes) -> bytes:
    return sha256(b"forkfs.object.v0" + struct.pack("<HHQ", 4, 0, len(payload)) + payload)


def pack_context_hash(repo_hex: str, scope_kind: str, scope_id: str) -> bytes:
    repo_bytes = bytes.fromhex(repo_hex)
    return sha256(
        PACK_CTX_DOMAIN
        + repo_bytes
        + scope_kind.encode("utf-8")
        + b"\x00"
        + scope_id.encode("utf-8")
    )


def decode_and_verify_pack(body: bytes, expected_ctx: bytes):
    if len(body) < 48 + 32:
        raise ValueError("pack too short")
    if body[:8] != b"FFPK0001":
        raise ValueError("bad pack magic")
    ctx = body[8:40]
    if ctx != expected_ctx:
        raise ValueError("pack context mismatch")
    count, flags = struct.unpack_from("<II", body, 40)
    if flags != 0:
        raise ValueError("nonzero pack flags")
    digest_expected = sha256(PACK_DIGEST_DOMAIN + body[:-32])
    if body[-32:] != digest_expected:
        raise ValueError("pack digest mismatch")

    pos = 48
    end = len(body) - 32
    records = []
    prev_oid = None
    for _ in range(count):
        if pos + 36 > end:
            raise ValueError("truncated record header")
        oid = body[pos : pos + 32]
        plen = struct.unpack_from("<I", body, pos + 32)[0]
        pos += 36
        if pos + plen > end:
            raise ValueError("truncated record payload")
        payload = body[pos : pos + plen]
        pos += plen
        if forkfs_object_id(payload) != oid:
            raise ValueError("record payload hash mismatch")
        if prev_oid is not None and oid <= prev_oid:
            raise ValueError("record object_ids not strictly sorted")
        prev_oid = oid
        records.append((oid, payload))
    if pos != end:
        raise ValueError("trailing pack bytes")
    return records


def encode_pack(ctx: bytes, records):
    records = sorted(records, key=lambda r: r[0])
    out = bytearray()
    out += b"FFPK0001"
    out += ctx
    out += struct.pack("<II", len(records), 0)
    for oid, payload in records:
        out += oid
        out += struct.pack("<I", len(payload))
        out += payload
    out += sha256(PACK_DIGEST_DOMAIN + bytes(out))
    return bytes(out)


def build_inventory_tree(objects_map, leaf_limit=8):
    """Build verified FFIN0001 Merkle inventory nodes (using small leaf_limit to exercise branch nodes)."""
    items = sorted(objects_map.items(), key=lambda kv: kv[0])
    nodes = {}

    def build(prefix: str, subset):
        sub_count = len(subset)
        sub_bytes = sum(plen for _, plen in subset)
        if len(subset) <= leaf_limit or len(prefix) >= 64:
            raw = bytearray()
            raw += b"FFIN0001"
            raw.append(0)  # leaf
            raw.append(len(prefix))
            raw += prefix.encode("ascii")
            raw += struct.pack("<QQ", sub_count, sub_bytes)
            raw += struct.pack("<I", len(subset))
            for oid, plen in subset:
                raw += oid
                raw += struct.pack("<I", plen)
            raw_b = bytes(raw)
            h = sha256(INV_NODE_DOMAIN + raw_b)
            nodes[h.hex()] = raw_b
            return h

        buckets = [[] for _ in range(16)]
        depth = len(prefix)
        for oid, plen in subset:
            nibble = int(oid.hex()[depth], 16)
            buckets[nibble].append((oid, plen))

        bitmap = 0
        child_hashes = []
        for nib in range(16):
            if buckets[nib]:
                bitmap |= 1 << nib
                child_hashes.append(build(prefix + f"{nib:x}", buckets[nib]))

        raw = bytearray()
        raw += b"FFIN0001"
        raw.append(1)  # branch
        raw.append(len(prefix))
        raw += prefix.encode("ascii")
        raw += struct.pack("<QQ", sub_count, sub_bytes)
        raw += struct.pack("<H", bitmap)
        for ch in child_hashes:
            raw += ch
        raw_b = bytes(raw)
        h = sha256(INV_NODE_DOMAIN + raw_b)
        nodes[h.hex()] = raw_b
        return h

    root_hash = build("", items)
    return root_hash, nodes


class MockRevisionServiceState:
    def __init__(self):
        self.lock = threading.Lock()
        self.objects = {}  # repo -> {oid_hex: bytes}
        self.uploads = {}  # (repo, upload_id) -> dict
        self.revisions = {}  # (repo, rev_hex) -> dict
        self.inventory_nodes = {}  # (repo, rev_hex) -> {node_hex: bytes}
        self.refs = {}  # (repo, ref_name) -> dict
        self.reflogs = {}  # (repo, ref_name) -> list[dict]
        self.receipts_by_id = {}  # (repo, receipt_id) -> dict
        self.receipts_by_req = {}  # (repo, ref_name, request_id) -> dict
        self.upload_idempotency = {}  # (repo, ikey) -> upload_id
        self.pack_idempotency = {}  # (repo, uid, ikey) -> body_sha256
        self.cas_idempotency = {}  # (repo, ref_name, ikey) -> response dict
        self.pins = {}  # (repo, pin_id) -> list[rev_hex]
        self.counter = 0
        self.read_only = False
        self.inject_503_once = False
        self.delay_next_refs_s = 0.0
        self.fail_next_commit_422 = False
        self.short_lease_s = 0
        self.inject_pin_expired_once = False
        self.inject_pitr_410_once = False
        self.fail_pack_remaining = 0
        self.drop_cas_after_commit_remaining = 0
        self.async_commit_polls = 0
        self.max_object_bytes = 262144
        self.max_pack_records = 1024
        self.max_pack_payload_bytes = 16 * 1024 * 1024
        self.max_missing_query_ids = 4096
        self.max_pin_revisions = 64
        self.capabilities_calls = 0
        self.missing_calls = 0
        self.upload_pack_calls = 0
        self.uploads_aborted = 0
        self.batch_get_calls = 0
        self.async_status_polls = 0
        self.upload_renewals = 0
        self.pin_renewals = 0
        self.pins_created = 0
        self.pins_released = 0

    def lease_expiry_iso(self) -> str:
        ttl = self.short_lease_s if self.short_lease_s > 0 else 900
        return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() + ttl))

    def next_id(self, prefix: str) -> str:
        self.counter += 1
        return f"{prefix}_{self.counter}"


class MockRevisionHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _send_json(self, status: int, obj):
        body = json.dumps(obj).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def _send_binary(self, status: int, ctype: str, body: bytes):
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def _send_error_json(self, status: int, code: str, message: str, retryable: bool = False, details=None):
        err = {"code": code, "message": message, "retryable": retryable}
        if details is not None:
            err["details"] = details
        self._send_json(status, {"error": err})

    def _check_auth(self) -> bool:
        auth = self.headers.get("Authorization", "")
        if auth != f"Bearer {TOKEN}":
            self._send_error_json(401, "UNAUTHORIZED", "invalid bearer token", False)
            return False
        return True

    def _read_body(self) -> bytes:
        cl = int(self.headers.get("Content-Length", "0"))
        return self.rfile.read(cl) if cl > 0 else b""

    def _parse_repo_path(self):
        parsed = urllib.parse.urlsplit(self.path)
        parts = parsed.path.split("/")
        # /v1/repositories/{repo}/...
        if len(parts) < 5 or parts[1] != "v1" or parts[2] != "repositories":
            return None, None, None
        repo = parts[3]
        rest = "/".join(parts[4:])
        qs = urllib.parse.parse_qs(parsed.query)
        return repo, rest, qs

    def do_GET(self):
        if not self._check_auth():
            return
        st: MockRevisionServiceState = self.server.state
        repo, rest, qs = self._parse_repo_path()
        if not repo:
            self._send_error_json(404, "NOT_FOUND", "bad path")
            return

        delay_s = 0.0
        with st.lock:
            if rest == "refs" and st.delay_next_refs_s > 0.0:
                delay_s = st.delay_next_refs_s
                st.delay_next_refs_s = 0.0
        if delay_s > 0.0:
            time.sleep(delay_s)

        with st.lock:
            if st.inject_503_once:
                st.inject_503_once = False
                self._send_error_json(503, "TRANSIENT_OVERLOAD", "try again", retryable=True)
                return

            if rest == "capabilities":
                st.capabilities_calls += 1
                self._send_json(
                    200,
                    {
                        "protocol": "forkfs.revision-service/1",
                        "repository_id": repo,
                        "profiles": ["revision-closure/1"],
                        "codecs": {
                            "revisions": ["FFREV001"],
                            "manifests": ["FFTREE01"],
                            "tree_nodes": ["FFTRNO01"],
                            "inodes": ["FFINOD01", "FFINOD02", "FFINOD03", "FFINOD04", "FFINOD05"],
                            "packs": ["FFPK0001"],
                            "inventory": ["FFIN0001"],
                        },
                        "limits": {
                            "max_object_bytes": str(st.max_object_bytes),
                            "max_pack_records": str(st.max_pack_records),
                            "max_pack_payload_bytes": str(st.max_pack_payload_bytes),
                            "max_missing_query_ids": str(st.max_missing_query_ids),
                            "max_pin_revisions": str(st.max_pin_revisions),
                            "default_lease_seconds": str(st.short_lease_s if st.short_lease_s > 0 else 900),
                            "max_lease_seconds": "3600",
                            "max_upload_lifetime_seconds": "86400",
                            "idempotency_ttl_seconds": "2592000",
                        },
                        "durability_class": "service-committed",
                        "gc_mode": "dry-run-only",
                        "storage": {
                            "state": "ready",
                            "mode": "read_only" if st.read_only else "read_write",
                            "mount_generation": "1",
                            "server_incarnation": "1",
                        },
                    },
                )
                return

            if rest.startswith("uploads/") and "/" not in rest[len("uploads/") :]:
                uid = urllib.parse.unquote(rest[len("uploads/") :])
                upl = st.uploads.get((repo, uid))
                if not upl:
                    self._send_error_json(404, "NOT_FOUND", "upload not found")
                    return
                st.async_status_polls += 1
                rem = upl.get("verifying_polls_left", 0)
                if rem > 0:
                    upl["verifying_polls_left"] = rem - 1
                    self._send_json(
                        200,
                        {
                            "upload_id": uid,
                            "revision_id": upl["revision_id"],
                            "state": "verifying",
                            "expires_at": st.lease_expiry_iso(),
                        },
                    )
                    return
                upl["state"] = "committed"
                meta = st.revisions[(repo, upl["revision_id"])]
                self._send_json(
                    200,
                    {
                        "upload_id": uid,
                        "revision_id": upl["revision_id"],
                        "state": "committed",
                        "revision": meta,
                    },
                )
                return

            if rest == "refs":
                prefix = qs.get("prefix", [""])[0]
                out = []
                for (r, name), ref in sorted(st.refs.items()):
                    if r == repo and name.startswith(prefix):
                        out.append(ref)
                self._send_json(200, {"refs": out})
                return

            if rest.startswith("refs/"):
                tail = rest[len("refs/") :]
                if tail.endswith(":log"):
                    name = urllib.parse.unquote(tail[:-4])
                    entries = st.reflogs.get((repo, name), [])
                    if not entries:
                        self._send_error_json(404, "NOT_FOUND", "ref log not found")
                        return
                    limit = int(qs.get("limit", ["64"])[0])
                    since = qs.get("since", [""])[0]
                    until = qs.get("until", [""])[0]
                    start_idx = int(qs.get("cursor", [str(len(entries))])[0])
                    items = []
                    next_cur = None
                    for idx in range(start_idx, 0, -1):
                        e = entries[idx - 1]
                        if until and e["timestamp"] > until:
                            continue
                        if since and e["timestamp"] < since:
                            break
                        if len(items) == limit:
                            next_cur = str(idx)
                            break
                        items.append(e)
                    self._send_json(200, {"ref": name, "items": items, "next_cursor": next_cur})
                    return
                name = urllib.parse.unquote(tail)
                at_ts = qs.get("at", [""])[0]
                if at_ts:
                    if st.inject_pitr_410_once:
                        st.inject_pitr_410_once = False
                        self._send_error_json(410, "REVISION_EXPIRED", "revision at timestamp was reclaimed by GC")
                        return
                    entries = st.reflogs.get((repo, name), [])
                    for e in reversed(entries):
                        if e["timestamp"] <= at_ts:
                            if e["action"] == "delete":
                                self._send_error_json(404, "NOT_FOUND", "ref deleted before timestamp")
                                return
                            self._send_json(
                                200,
                                {
                                    "name": name,
                                    "revision_id": e["revision_id"],
                                    "manifest_id": e["manifest_id"],
                                    "generation": e["generation"],
                                    "updated_at": e["timestamp"],
                                    "publisher": e["publisher"],
                                    "durability": "durable_replicated",
                                    "resolved_at": at_ts,
                                    "as_of": e["timestamp"],
                                    "receipt_id": e["receipt_id"],
                                },
                            )
                            return
                    self._send_error_json(404, "NOT_FOUND", "no ref state at timestamp")
                    return
                ref = st.refs.get((repo, name))
                if not ref:
                    self._send_error_json(404, "NOT_FOUND", "ref not found")
                    return
                self._send_json(200, ref)
                return

            if rest == "receipts":
                ref_name = qs.get("ref", [""])[0]
                req_id = qs.get("request_id", [""])[0]
                rc = st.receipts_by_req.get((repo, ref_name, req_id))
                if not rc:
                    self._send_error_json(404, "NOT_FOUND", "receipt not found")
                    return
                self._send_json(200, rc)
                return

            if rest.startswith("receipts/"):
                rid = urllib.parse.unquote(rest[len("receipts/") :])
                rc = st.receipts_by_id.get((repo, rid))
                if not rc:
                    self._send_error_json(404, "NOT_FOUND", "receipt not found")
                    return
                self._send_json(200, rc)
                return

            if rest.startswith("revisions/"):
                sub = rest[len("revisions/") :]
                if "/" not in sub:
                    meta = st.revisions.get((repo, sub))
                    if not meta:
                        self._send_error_json(404, "NOT_FOUND", "revision not found")
                        return
                    self._send_json(200, meta)
                    return

                rev_hex, tail = sub.split("/", 1)
                if tail == "ancestry":
                    if (repo, rev_hex) not in st.revisions:
                        self._send_error_json(404, "NOT_FOUND", "revision not found")
                        return
                    limit = int(qs.get("limit", ["100"])[0])
                    cur = qs.get("cursor", [rev_hex])[0]
                    items = []
                    seen = set()
                    while len(items) < limit and cur and cur != ZERO32.hex():
                        if cur in seen:
                            break
                        seen.add(cur)
                        meta = st.revisions.get((repo, cur))
                        if not meta:
                            break
                        items.append(meta)
                        cur = meta["parent_revision_id"] or ""
                    next_cur = cur if (cur and cur != ZERO32.hex() and (repo, cur) in st.revisions) else None
                    self._send_json(200, {"items": items, "next_cursor": next_cur})
                    return

                if tail.startswith("inventory/"):
                    node_hex = tail[len("inventory/") :]
                    nodes = st.inventory_nodes.get((repo, rev_hex), {})
                    raw = nodes.get(node_hex)
                    if raw is None:
                        self._send_error_json(404, "NOT_FOUND", "inventory node not found")
                        return
                    self._send_binary(200, "application/vnd.forkfs.inventory.v1", raw)
                    return

        self._send_error_json(404, "NOT_FOUND", f"unknown GET route: {rest}")

    def do_POST(self):
        if not self._check_auth():
            return
        st: MockRevisionServiceState = self.server.state
        repo, rest, _ = self._parse_repo_path()
        if not repo:
            self._send_error_json(404, "NOT_FOUND", "bad path")
            return
        body = self._read_body()

        delay_s = 0.0
        with st.lock:
            if rest == "refs" and st.delay_next_refs_s > 0.0:
                delay_s = st.delay_next_refs_s
                st.delay_next_refs_s = 0.0
        if delay_s > 0.0:
            time.sleep(delay_s)

        with st.lock:
            if st.inject_503_once:
                st.inject_503_once = False
                self._send_error_json(503, "TRANSIENT_OVERLOAD", "try again", retryable=True)
                return

            # POST /uploads
            if rest == "uploads":
                if st.read_only:
                    self._send_error_json(503, "STORAGE_READ_ONLY", "read only", retryable=False)
                    return
                req = json.loads(body)
                ikey = self.headers.get("Idempotency-Key", "")
                if ikey and (repo, ikey) in st.upload_idempotency:
                    uid = st.upload_idempotency[(repo, ikey)]
                    self._send_json(201, {"upload_id": uid})
                    return
                uid = st.next_id("upl")
                st.uploads[(repo, uid)] = {"revision_id": req["revision_id"], "staged": {}}
                if ikey:
                    st.upload_idempotency[(repo, ikey)] = uid
                self._send_json(201, {"upload_id": uid, "expires_at": st.lease_expiry_iso()})
                return

            # POST /uploads/{id}/renew
            if rest.startswith("uploads/") and rest.endswith("/renew"):
                uid = urllib.parse.unquote(rest[len("uploads/") : -len("/renew")])
                if (repo, uid) not in st.uploads:
                    self._send_error_json(404, "NOT_FOUND", "upload not found")
                    return
                req = json.loads(body) if body else {}
                ls = req.get("lease_seconds")
                if not isinstance(ls, str) or not ls.isdigit() or int(ls) <= 0 or int(ls) > 3600:
                    self._send_error_json(400, "INVALID_ARGUMENT", "valid u64 string lease_seconds required")
                    return
                st.upload_renewals += 1
                self._send_json(200, {"upload_id": uid, "expires_at": st.lease_expiry_iso()})
                return

            # POST /uploads/{id}/objects:missing
            if rest.startswith("uploads/") and rest.endswith("/objects:missing"):
                uid = urllib.parse.unquote(rest[len("uploads/") : -len("/objects:missing")])
                if (repo, uid) not in st.uploads:
                    self._send_error_json(404, "NOT_FOUND", "upload not found")
                    return
                req = json.loads(body)
                if len(req["object_ids"]) > st.max_missing_query_ids:
                    self._send_error_json(400, "LIMIT_EXCEEDED", "too many object_ids for objects:missing")
                    return
                st.missing_calls += 1
                repo_objs = st.objects.setdefault(repo, {})
                staged = st.uploads[(repo, uid)]["staged"]
                missing = [
                    oid for oid in req["object_ids"] if oid not in repo_objs and oid not in staged
                ]
                self._send_json(200, {"missing_object_ids": missing})
                return

            # POST /uploads/{id}/packs
            if rest.startswith("uploads/") and rest.endswith("/packs"):
                uid = urllib.parse.unquote(rest[len("uploads/") : -len("/packs")])
                upl = st.uploads.get((repo, uid))
                if not upl:
                    self._send_error_json(404, "NOT_FOUND", "upload not found")
                    return
                if st.fail_pack_remaining > 0:
                    st.fail_pack_remaining -= 1
                    self._send_error_json(503, "TRANSIENT_PACK_ERROR", "injected pack failure", retryable=True)
                    return
                ikey = self.headers.get("Idempotency-Key", "")
                body_hash = sha256(body)
                if ikey:
                    prev_hash = st.pack_idempotency.get((repo, uid, ikey))
                    if prev_hash is not None and prev_hash != body_hash:
                        self._send_error_json(409, "IDEMPOTENCY_CONFLICT", "same pack key with different body")
                        return
                    st.pack_idempotency[(repo, uid, ikey)] = body_hash
                ctx = pack_context_hash(repo, "upload", uid)
                recs = decode_and_verify_pack(body, ctx)
                total_payload = sum(len(p) for _, p in recs)
                if len(recs) > st.max_pack_records or total_payload > st.max_pack_payload_bytes:
                    self._send_error_json(413, "LIMIT_EXCEEDED", "upload pack exceeds negotiated limits")
                    return
                st.upload_pack_calls += 1
                for oid, payload in recs:
                    upl["staged"][oid.hex()] = payload
                self._send_json(200, {"accepted": len(recs)})
                return

            # POST /uploads/{id}:commit
            if rest.startswith("uploads/") and rest.endswith(":commit"):
                if st.fail_next_commit_422:
                    st.fail_next_commit_422 = False
                    self._send_error_json(422, "SIMULATED_COMMIT_FAIL", "injected failure before retry", retryable=False)
                    return
                uid = urllib.parse.unquote(rest[len("uploads/") : -len(":commit")])
                upl = st.uploads.get((repo, uid))
                if not upl:
                    self._send_error_json(404, "NOT_FOUND", "upload not found")
                    return
                req = json.loads(body)
                repo_objs = st.objects.setdefault(repo, {})
                repo_objs.update(upl["staged"])

                rev_hex = upl["revision_id"]
                rev_raw = repo_objs.get(rev_hex)
                if not rev_raw or len(rev_raw) != 80 or rev_raw[:8] != b"FFREV001":
                    self._send_error_json(422, "INVALID_REVISION", "bad FFREV001")
                    return
                man_id = rev_raw[8:40]
                par_id = rev_raw[40:72]
                src_seq = struct.unpack_from("<Q", rev_raw, 72)[0]
                if par_id != ZERO32 and (repo, par_id.hex()) not in st.revisions:
                    self._send_error_json(409, "MISSING_PARENT", "parent revision must be uploaded first")
                    return

                # Walk closure
                closure = {bytes.fromhex(rev_hex): len(rev_raw)}
                man_raw = repo_objs[man_id.hex()]
                assert len(man_raw) == 40 and man_raw[:8] == b"FFTREE01"
                closure[man_id] = len(man_raw)
                root_node = man_raw[8:40]
                stack = [root_node] if root_node != ZERO32 else []
                expanded_nodes = set()
                while stack:
                    nid = stack.pop()
                    if nid in expanded_nodes:
                        continue
                    expanded_nodes.add(nid)
                    nb = repo_objs[nid.hex()]
                    assert nb[:8] == b"FFTRNO01"
                    closure[nid] = len(nb)
                    val_id = nb[12:44]
                    left_id = nb[44:76]
                    right_id = nb[76:108]
                    if val_id != ZERO32 and val_id not in closure:
                        closure[val_id] = len(repo_objs[val_id.hex()])
                    if right_id != ZERO32:
                        stack.append(right_id)
                    if left_id != ZERO32:
                        stack.append(left_id)

                total_bytes = sum(closure.values())
                if str(len(closure)) != req["expected_object_count"] or str(total_bytes) != req["expected_payload_bytes"]:
                    self._send_error_json(422, "CLOSURE_MISMATCH", "closure summary mismatch")
                    return

                inv_root, inv_nodes = build_inventory_tree(closure, leaf_limit=8)
                st.inventory_nodes[(repo, rev_hex)] = inv_nodes
                meta = {
                    "revision_id": rev_hex,
                    "manifest_id": man_id.hex(),
                    "parent_revision_id": None if par_id == ZERO32 else par_id.hex(),
                    "source_sequence": str(src_seq),
                    "object_count": str(len(closure)),
                    "payload_bytes": str(total_bytes),
                    "inventory_root": inv_root.hex(),
                    "verified_at": "2026-12-13T00:00:00Z",
                }
                st.revisions[(repo, rev_hex)] = meta
                if st.async_commit_polls > 0:
                    upl["state"] = "verifying"
                    upl["verifying_polls_left"] = st.async_commit_polls
                    self._send_json(
                        202,
                        {
                            "upload_id": uid,
                            "revision_id": rev_hex,
                            "state": "verifying",
                            "expires_at": st.lease_expiry_iso(),
                        },
                    )
                    return
                upl["state"] = "committed"
                self._send_json(200, meta)
                return

            # POST /refs/{ref}:cas
            if rest.startswith("refs/") and rest.endswith(":cas"):
                if st.read_only:
                    self._send_error_json(503, "STORAGE_READ_ONLY", "read only", retryable=False)
                    return
                ref_name = urllib.parse.unquote(rest[len("refs/") : -len(":cas")])
                req = json.loads(body)
                ikey = self.headers.get("Idempotency-Key", "")
                if ikey and (repo, ref_name, ikey) in st.cas_idempotency:
                    if st.drop_cas_after_commit_remaining > 0:
                        st.drop_cas_after_commit_remaining -= 1
                        self._send_error_json(
                            503, "TRANSIENT_CAS_DROP", "simulated lost CAS response", retryable=True
                        )
                        return
                    self._send_json(200, st.cas_idempotency[(repo, ref_name, ikey)])
                    return

                cur = st.refs.get((repo, ref_name))
                cur_gen = int(cur["generation"]) if cur else None
                exp = req.get("expected_generation")
                exp_gen = None if exp is None else int(exp)
                if cur_gen != exp_gen:
                    self._send_error_json(
                        409,
                        "REF_CONFLICT",
                        f"expected generation {exp_gen}, actual {cur_gen}",
                        retryable=False,
                        details={"current_ref": cur} if cur else None,
                    )
                    return

                rev_hex = req["revision_id"]
                meta = st.revisions.get((repo, rev_hex))
                if not meta:
                    self._send_error_json(404, "NOT_FOUND", "revision not uploaded")
                    return

                new_gen = 1 if cur_gen is None else cur_gen + 1
                ts_sec = min(59, new_gen * 10)
                ts_str = f"2026-12-13T00:00:{ts_sec:02d}Z"
                ref_obj = {
                    "name": ref_name,
                    "revision_id": rev_hex,
                    "manifest_id": meta["manifest_id"],
                    "generation": str(new_gen),
                    "updated_at": ts_str,
                    "publisher": "mock-client",
                    "durability": "durable_replicated",
                }
                receipt = {
                    "receipt_id": st.next_id("rcpt"),
                    "request_id": ikey if ikey else st.next_id("req"),
                    "repository_id": repo,
                    "ref": ref_name,
                    "revision_id": rev_hex,
                    "manifest_id": meta["manifest_id"],
                    "inventory_root": meta["inventory_root"],
                    "generation": str(new_gen),
                    "durability": "durable_replicated",
                    "committed_at": ts_str,
                }
                st.refs[(repo, ref_name)] = ref_obj
                st.reflogs.setdefault((repo, ref_name), []).append(
                    {
                        "generation": str(new_gen),
                        "action": "cas",
                        "revision_id": rev_hex,
                        "manifest_id": meta["manifest_id"],
                        "previous_revision_id": cur["revision_id"] if cur else None,
                        "publisher": "mock-client",
                        "timestamp": ts_str,
                        "receipt_id": receipt["receipt_id"],
                        "available": True,
                    }
                )
                st.receipts_by_id[(repo, receipt["receipt_id"])] = receipt
                st.receipts_by_req[(repo, ref_name, receipt["request_id"])] = receipt
                resp_obj = {"ref": ref_obj, "receipt": receipt}
                if ikey:
                    st.cas_idempotency[(repo, ref_name, ikey)] = resp_obj
                if st.drop_cas_after_commit_remaining > 0:
                    st.drop_cas_after_commit_remaining -= 1
                    self._send_error_json(
                        503, "TRANSIENT_CAS_DROP", "simulated lost CAS response", retryable=True
                    )
                    return
                self._send_json(200, resp_obj)
                return

            # POST /pins
            if rest == "pins":
                if st.read_only:
                    self._send_error_json(503, "STORAGE_READ_ONLY", "mount is read-only", retryable=False)
                    return
                req = json.loads(body)
                ttl = req.get("ttl_seconds")
                if not isinstance(ttl, str) or not ttl.isdigit() or int(ttl) <= 0 or int(ttl) > 3600:
                    self._send_error_json(400, "INVALID_ARGUMENT", "valid u64 string ttl_seconds required")
                    return
                reason = req.get("reason", "mount_ro")
                if reason not in ("mount_ro", "fork_lazy", "hydrate", "export"):
                    self._send_error_json(400, "INVALID_ARGUMENT", "unsupported pin reason")
                    return
                pid = st.next_id("pin")
                revs = [s["revision_id"] for s in req["selectors"]]
                if len(revs) > st.max_pin_revisions:
                    self._send_error_json(400, "LIMIT_EXCEEDED", "pin selector count exceeds negotiated limit")
                    return
                st.pins[(repo, pid)] = revs
                st.pins_created += 1
                self._send_json(201, {"pin_id": pid, "expires_at": st.lease_expiry_iso()})
                return

            # POST /pins/{id}/renew
            if rest.startswith("pins/") and rest.endswith("/renew"):
                pid = urllib.parse.unquote(rest[len("pins/") : -len("/renew")])
                if (repo, pid) not in st.pins:
                    self._send_error_json(404, "NOT_FOUND", "pin not found")
                    return
                req = json.loads(body) if body else {}
                ttl = req.get("ttl_seconds")
                if not isinstance(ttl, str) or not ttl.isdigit() or int(ttl) <= 0 or int(ttl) > 3600:
                    self._send_error_json(400, "INVALID_ARGUMENT", "valid u64 string ttl_seconds required")
                    return
                st.pin_renewals += 1
                self._send_json(200, {"pin_id": pid, "expires_at": st.lease_expiry_iso()})
                return

            # POST /objects:batch-get
            if rest == "objects:batch-get":
                req = json.loads(body)
                scope = req["scope"]
                if "pin_id" in scope:
                    scope_kind, scope_id = "pin", scope["pin_id"]
                    if st.inject_pin_expired_once:
                        st.inject_pin_expired_once = False
                        self._send_error_json(410, "PIN_EXPIRED", "simulated pin expiry", retryable=False)
                        return
                    if (repo, scope_id) not in st.pins:
                        self._send_error_json(404, "NOT_FOUND", "pin not found")
                        return
                else:
                    scope_kind, scope_id = "revision", scope["revision_id"]
                    if (repo, scope_id) not in st.revisions:
                        self._send_error_json(404, "NOT_FOUND", "revision not found")
                        return

                repo_objs = st.objects.get(repo, {})
                if len(req["object_ids"]) > st.max_pack_records:
                    self._send_error_json(400, "LIMIT_EXCEEDED", "batch-get record count exceeds negotiated limit")
                    return
                recs = []
                total_payload = 0
                for oid_hex in req["object_ids"]:
                    payload = repo_objs.get(oid_hex)
                    if payload is None:
                        self._send_error_json(404, "NOT_FOUND", f"object missing: {oid_hex}")
                        return
                    total_payload += len(payload)
                    recs.append((bytes.fromhex(oid_hex), payload))
                if total_payload > st.max_pack_payload_bytes:
                    self._send_error_json(413, "LIMIT_EXCEEDED", "batch-get payload exceeds negotiated limit")
                    return
                st.batch_get_calls += 1
                ctx = pack_context_hash(repo, scope_kind, scope_id)
                self._send_binary(200, "application/vnd.forkfs.pack.v1", encode_pack(ctx, recs))
                return

        self._send_error_json(404, "NOT_FOUND", f"unknown POST route: {rest}")

    def do_DELETE(self):
        if not self._check_auth():
            return
        st: MockRevisionServiceState = self.server.state
        repo, rest, _ = self._parse_repo_path()
        if not repo:
            self._send_error_json(404, "NOT_FOUND", "bad path")
            return
        with st.lock:
            if rest.startswith("pins/"):
                pid = urllib.parse.unquote(rest[len("pins/") :])
                st.pins.pop((repo, pid), None)
                st.pins_released += 1
                self.send_response(204)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            if rest.startswith("uploads/"):
                uid = urllib.parse.unquote(rest[len("uploads/") :])
                upl = st.uploads.get((repo, uid))
                if upl:
                    upl["state"] = "cancelled"
                st.uploads_aborted += 1
                self.send_response(204)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
        self._send_error_json(404, "NOT_FOUND", f"unknown DELETE route: {rest}")


class ReusableTCPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    allow_reuse_address = True
    daemon_threads = True


def run(cmd, env=None, expect_ok=True):
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    if expect_ok and res.returncode != 0:
        raise AssertionError(
            f"command failed ({res.returncode}): {cmd}\nstdout: {res.stdout!r}\nstderr: {res.stderr!r}"
        )
    if not expect_ok and res.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {cmd}\nstdout: {res.stdout!r}")
    return res


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} /path/to/forkfsd", file=sys.stderr)
        return 2
    forkfsd = sys.argv[1]

    state = MockRevisionServiceState()
    server = ReusableTCPServer(("127.0.0.1", 0), MockRevisionHandler)
    server.state = state
    port = server.server_address[1]
    endpoint = f"http://127.0.0.1:{port}"
    srv_thread = threading.Thread(target=server.serve_forever, daemon=True)
    srv_thread.start()

    tmp = Path(tempfile.mkdtemp(prefix="forkfs_rev_e2e_"))
    try:
        repo_a = str(tmp / "machine_a")
        repo_b = str(tmp / "machine_b")
        repo_c = str(tmp / "machine_c")
        shared_repo_id = "0123456789abcdef0123456789abcdef"

        # 1. Initialize Container A and build rich multi-generation history
        run([forkfsd, "init", repo_a])
        run([forkfsd, "fs-init", repo_a])
        run([forkfsd, "fs-mkdir", repo_a, "/docs"])

        f_hello = tmp / "hello.txt"
        f_hello.write_bytes(b"hello revision service v1\n")
        run([forkfsd, "fs-write", repo_a, "/docs/hello.txt", str(f_hello)])

        f_chunked = tmp / "chunked.bin"
        chunked_data = bytes((i * 31) & 0xFF for i in range(180 * 1024))
        f_chunked.write_bytes(chunked_data)
        run([forkfsd, "fs-write", repo_a, "/chunked.bin", str(f_chunked)])

        # Sparse / hole-punched file
        run([forkfsd, "fs-punch-hole", repo_a, "/chunked.bin", "65536", "4096"])
        expected_chunked = run([forkfsd, "fs-cat", repo_a, "/chunked.bin"]).stdout

        # Symlink, hardlink, xattr
        run([forkfsd, "fs-symlink", repo_a, "/docs/hello.txt", "/docs/hello.link"])
        run([forkfsd, "fs-link", repo_a, "/docs/hello.txt", "/docs/hello.hard"])
        f_xattr = tmp / "xattr.bin"
        f_xattr.write_bytes(b"meta-value-v1")
        run([forkfsd, "fs-xattr-set", repo_a, "/docs/hello.txt", "user.origin", "upsert", str(f_xattr)])

        v1_id = json.loads(run([forkfsd, "fs-snapshot", repo_a, "v1"]).stdout)["revision_id"]

        # Modify for v2
        f_hello2 = tmp / "hello2.txt"
        f_hello2.write_bytes(b"hello revision service v2 updated\n")
        run([forkfsd, "fs-write", repo_a, "/docs/hello.txt", str(f_hello2)])
        run([forkfsd, "fs-write", repo_a, "/docs/added.txt", str(f_hello)])
        v2_id = json.loads(run([forkfsd, "fs-snapshot", repo_a, "v2"]).stdout)["revision_id"]

        # 2. Publish v2 from Machine A (with transient 503 injection to test retry!)
        state.inject_503_once = True
        pub_out = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish",
                    repo_a,
                    "v2",
                    "main",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                ]
            ).stdout
        )
        assert pub_out["uploaded_revisions"] == "2", pub_out
        assert pub_out["skipped_revisions"] == "0", pub_out
        assert pub_out["ref"]["generation"] == "1", pub_out
        assert pub_out["ref"]["revision_id"] == v2_id, pub_out
        assert pub_out["receipt"]["generation"] == "1", pub_out

        # 3. Verify 409 REF_CONFLICT on stale expected_generation
        conflict = run(
            [
                forkfsd,
                "fs-publish",
                repo_a,
                "v2",
                "main",
                "--endpoint",
                endpoint,
                "--repo-id",
                shared_repo_id,
                "--token",
                TOKEN,
                "--expected-generation",
                "99",
            ],
            expect_ok=False,
        )
        assert b"REF_CONFLICT" in conflict.stderr, conflict.stderr

        # 4. Snapshot v3, publish with expected_generation=1 and fixed idempotency key
        f_v3 = tmp / "v3.txt"
        f_v3.write_bytes(b"generation three payload\n")
        run([forkfsd, "fs-write", repo_a, "/docs/v3.txt", str(f_v3)])
        v3_id = json.loads(run([forkfsd, "fs-snapshot", repo_a, "v3"]).stdout)["revision_id"]

        pub3_cmd = [
            forkfsd,
            "fs-publish",
            repo_a,
            "v3",
            "main",
            "--endpoint",
            endpoint,
            "--repo-id",
            shared_repo_id,
            "--token",
            TOKEN,
            "--expected-generation",
            "1",
            "--idempotency-key",
            "fixed-key-gen2",
        ]
        pub3 = json.loads(run(pub3_cmd).stdout)
        assert pub3["uploaded_revisions"] == "1", pub3
        assert pub3["skipped_revisions"] == "2", pub3
        assert pub3["ref"]["generation"] == "2", pub3

        # Idempotent replay of exact same publish succeeds and returns identical receipt!
        pub3_replay = json.loads(run(pub3_cmd).stdout)
        assert pub3_replay["receipt"]["receipt_id"] == pub3["receipt"]["receipt_id"], pub3_replay

        # 5. fs-remote-refs
        refs_out = json.loads(
            run(
                [
                    forkfsd,
                    "fs-remote-refs",
                    repo_a,
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                    "--prefix",
                    "ma",
                ]
            ).stdout
        )
        assert len(refs_out["refs"]) == 1 and refs_out["refs"][0]["name"] == "main", refs_out
        assert refs_out["refs"][0]["revision_id"] == v3_id, refs_out

        # 6. Cross-machine pull into brand-new empty Container B (not even fs-init'd!)
        run([forkfsd, "init", repo_b])
        pull_out = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_b,
                    "main",
                    "remote-v3",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                    "--fork",
                    "work",
                ]
            ).stdout
        )
        assert pull_out["revision_id"] == v3_id, pull_out
        assert pull_out["ancestors_hydrated"] == "2", pull_out
        assert pull_out["forked_world"] == "work", pull_out
        assert state.pins_created == 1 and state.pins_released == 1, (
            state.pins_created,
            state.pins_released,
        )

        # Verify Machine B filesystem fidelity byte-for-byte
        run([forkfsd, "fs-check", repo_b, "--world", "work"])
        assert run([forkfsd, "fs-cat", repo_b, "/docs/hello.txt", "--world", "work"]).stdout == f_hello2.read_bytes()
        assert run([forkfsd, "fs-cat", repo_b, "/docs/v3.txt", "--world", "work"]).stdout == f_v3.read_bytes()
        assert run([forkfsd, "fs-cat", repo_b, "/chunked.bin", "--world", "work"]).stdout == expected_chunked
        assert run([forkfsd, "fs-readlink", repo_b, "/docs/hello.link", "--world", "work"]).stdout == b"/docs/hello.txt"
        assert (
            run([forkfsd, "fs-xattr-get", repo_b, "/docs/hello.txt", "user.origin", "--world", "work"]).stdout
            == b"meta-value-v1"
        )
        st_hard = json.loads(run([forkfsd, "fs-stat", repo_b, "/docs/hello.hard", "--world", "work"]).stdout)
        assert st_hard["links"] == 2, st_hard

        # Verify complete ancestry history and diff work locally on Machine B!
        hist_b = json.loads(run([forkfsd, "fs-history", repo_b, "remote-v3"]).stdout)
        hist_ids = [item["revision_id"] for item in hist_b["entries"]]
        assert hist_ids == [v3_id, v2_id, v1_id], hist_ids

        # Hydrating ancestor v1 on Machine B should reuse 100% of objects locally!
        hyd_b_v1 = json.loads(
            run(
                [
                    forkfsd,
                    "fs-hydrate",
                    repo_b,
                    v1_id,
                    "remote-v1",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                ]
            ).stdout
        )
        assert hyd_b_v1["hydrated_objects"] == "0", hyd_b_v1
        assert int(hyd_b_v1["reused_local_objects"]) > 0, hyd_b_v1

        diff_b = json.loads(run([forkfsd, "fs-diff", repo_b, "remote-v1", "remote-v3"]).stdout)
        diff_paths = {entry["path"] for entry in diff_b["changes"]}
        assert "/docs/v3.txt" in diff_paths and "/docs/added.txt" in diff_paths, diff_paths

        # Confirm forked world is writable on Machine B, AND verify cross-repository
        # pull -> fork -> snapshot (with smaller local source_sequence) -> publish back works!
        run([forkfsd, "fs-write", repo_b, "/local_edit.txt", str(f_v3), "--world", "work"])
        assert run([forkfsd, "fs-cat", repo_b, "/local_edit.txt", "--world", "work"]).stdout == f_v3.read_bytes()
        b_v1_id = json.loads(run([forkfsd, "fs-snapshot", repo_b, "b-v1", "--world", "work"]).stdout)["revision_id"]
        hist_b_local = json.loads(run([forkfsd, "fs-history", repo_b, "b-v1"]).stdout)
        assert [e["revision_id"] for e in hist_b_local["entries"]] == [b_v1_id, v3_id, v2_id, v1_id], hist_b_local
        pub_b = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish",
                    repo_b,
                    "b-v1",
                    "main",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                    "--expected-generation",
                    "2",
                ]
            ).stdout
        )
        assert pub_b["ref"]["revision_id"] == b_v1_id and pub_b["ref"]["generation"] == "3", pub_b

        # Verify interrupted multi-pack publish retry with same --idempotency-key does NOT hit
        # 409 IDEMPOTENCY_CONFLICT (pack keys are content-derived, not pack_idx-derived).
        f_extra = tmp / "extra.txt"
        f_extra.write_bytes(b"pack retry test payload\n")
        run([forkfsd, "fs-write", repo_b, "/retry_pack.txt", str(f_extra), "--world", "work"])
        b_v2_id = json.loads(run([forkfsd, "fs-snapshot", repo_b, "b-v2", "--world", "work"]).stdout)["revision_id"]
        # Pre-stage one object into a resumed upload session and simulate retry with same key:
        pub_b2_cmd = [
            forkfsd,
            "fs-publish",
            repo_b,
            "b-v2",
            "retry-ref",
            "--endpoint",
            endpoint,
            "--repo-id",
            shared_repo_id,
            "--token",
            TOKEN,
            "--idempotency-key",
            "stable-pack-retry-key",
        ]
        # Fail first commit with 422, then add a tiny missing object removal simulation by clearing 1 staged obj
        # so the retry uploads a DIFFERENT subset of objects under the exact same upload_id & --idempotency-key!
        state.fail_next_commit_422 = True
        run(pub_b2_cmd, expect_ok=False)
        with state.lock:
            uid_retry = next(u for (r, u), d in state.uploads.items() if r == shared_repo_id and d["revision_id"] == b_v2_id)
            # Drop one staged object so the retry fetches a smaller, different missing subset into the same upload_id!
            first_key = next(iter(state.uploads[(shared_repo_id, uid_retry)]["staged"]))
            del state.uploads[(shared_repo_id, uid_retry)]["staged"][first_key]
        pub_b2_ok = json.loads(run(pub_b2_cmd).stdout)
        assert pub_b2_ok["ref"]["revision_id"] == b_v2_id, pub_b2_ok

        # Verify proactive upload lease renewal, proactive pin lease renewal, and 410 PIN_EXPIRED recovery!
        f_lease = tmp / "lease.txt"
        f_lease.write_bytes(b"lease renewal verification payload\n")
        run([forkfsd, "fs-write", repo_b, "/lease.txt", str(f_lease), "--world", "work"])
        b_v3_id = json.loads(run([forkfsd, "fs-snapshot", repo_b, "b-v3", "--world", "work"]).stdout)["revision_id"]
        state.short_lease_s = 1  # triggers immediate proactive renewal during upload & pull
        pub_lease = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish",
                    repo_b,
                    "b-v3",
                    "lease-ref",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                ]
            ).stdout
        )
        assert pub_lease["ref"]["revision_id"] == b_v3_id, pub_lease
        assert state.upload_renewals >= 1, f"expected proactive upload lease renewal, got {state.upload_renewals}"

        repo_d = str(tmp / "machine_d")
        run([forkfsd, "init", repo_d])
        state.inject_pin_expired_once = True
        pull_lease = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_d,
                    "lease-ref",
                    "pulled-lease",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                    "--fork",
                    "lease-work",
                ]
            ).stdout
        )
        state.short_lease_s = 0
        assert pull_lease["revision_id"] == b_v3_id, pull_lease
        assert state.pin_renewals >= 1, f"expected proactive pin lease renewal, got {state.pin_renewals}"
        assert run([forkfsd, "fs-cat", repo_d, "/lease.txt", "--world", "lease-work"]).stdout == f_lease.read_bytes()

        # Verify capability negotiation with tight server limits (small packs, missing queries, and 1 rev/pin)
        # AND async 202 Accepted commit verification with lease renewal!
        f_tight1 = tmp / "tight1.bin"
        f_tight2 = tmp / "tight2.bin"
        f_tight1.write_bytes(bytes((i * 17) & 0xFF for i in range(180 * 1024)))
        f_tight2.write_bytes(bytes((i * 29) & 0xFF for i in range(180 * 1024)))
        run([forkfsd, "fs-write", repo_b, "/tight1.bin", str(f_tight1), "--world", "work"])
        run([forkfsd, "fs-write", repo_b, "/tight2.bin", str(f_tight2), "--world", "work"])
        b_v4_id = json.loads(run([forkfsd, "fs-snapshot", repo_b, "b-v4", "--world", "work"]).stdout)["revision_id"]

        state.max_pack_records = 2
        state.max_pack_payload_bytes = 262144  # 256 KiB (< 360 KiB total data, forces payload-size split too)
        state.max_missing_query_ids = 3
        state.max_pin_revisions = 1
        state.async_commit_polls = 3
        state.short_lease_s = 1
        prev_missing = state.missing_calls
        prev_packs = state.upload_pack_calls
        prev_polls = state.async_status_polls
        prev_up_renew = state.upload_renewals
        pub_tight = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish",
                    repo_b,
                    "b-v4",
                    "tight-ref",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                ]
            ).stdout
        )
        assert pub_tight["ref"]["revision_id"] == b_v4_id, pub_tight
        assert state.missing_calls - prev_missing >= 2, "expected chunked objects:missing under small limit"
        assert state.upload_pack_calls - prev_packs >= 2, "expected multi-pack upload under small limits"
        assert state.async_status_polls - prev_polls >= 3, "expected async 202 verification polling"
        assert state.upload_renewals - prev_up_renew >= 1, "expected upload lease renewal during async verify"

        repo_e = str(tmp / "machine_e")
        run([forkfsd, "init", repo_e])
        prev_pins = state.pins_created
        prev_bg = state.batch_get_calls
        pull_tight = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_e,
                    "tight-ref",
                    "pulled-tight",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token",
                    TOKEN,
                    "--fork",
                    "tight-work",
                ]
            ).stdout
        )
        assert pull_tight["revision_id"] == b_v4_id, pull_tight
        assert state.pins_created - prev_pins >= 2, "expected pin slicing under max_pin_revisions=1"
        assert state.batch_get_calls - prev_bg >= 4, "expected chunked batch-get under small limits"
        assert run([forkfsd, "fs-cat", repo_e, "/tight1.bin", "--world", "tight-work"]).stdout == f_tight1.read_bytes()
        assert run([forkfsd, "fs-cat", repo_e, "/tight2.bin", "--world", "tight-work"]).stdout == f_tight2.read_bytes()

        # Restore default limits for subsequent tests
        state.max_pack_records = 1024
        state.max_pack_payload_bytes = 16 * 1024 * 1024
        state.max_missing_query_ids = 4096
        state.max_pin_revisions = 64
        state.async_commit_polls = 0
        state.short_lease_s = 0

        # 7. fs-hydrate by explicit revision ID against a READ-ONLY Revision Service + --token-env
        state.read_only = True
        run([forkfsd, "init", repo_c])
        env_tok = os.environ.copy()
        env_tok["MY_REV_SECRET"] = TOKEN
        hyd_out = json.loads(
            run(
                [
                    forkfsd,
                    "fs-hydrate",
                    repo_c,
                    v1_id,
                    "hydrated-v1",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token-env",
                    "MY_REV_SECRET",
                    "--fork",
                    "ro-work",
                ],
                env=env_tok,
            ).stdout
        )
        assert hyd_out["revision_id"] == v1_id, hyd_out
        assert hyd_out["ancestors_hydrated"] == "0", hyd_out
        assert run([forkfsd, "fs-cat", repo_c, "/docs/hello.txt", "--world", "ro-work"]).stdout == f_hello.read_bytes()
        state.read_only = False

        # 8. Online RPC publish & pull (`forkfsd serve --rpc` + `forkfsd request`) alongside GC
        sock_dir = tmp / "run"
        sock_dir.mkdir(mode=0o700)
        sock_a = str(sock_dir / "a.sock")
        sock_c = str(sock_dir / "c.sock")

        proc_a = subprocess.Popen(
            [forkfsd, "serve", repo_a, "--socket", sock_a, "--rpc"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        proc_c = subprocess.Popen(
            [forkfsd, "serve", repo_c, "--socket", sock_c, "--rpc"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            for p, sp in ((proc_a, sock_a), (proc_c, sock_c)):
                greeting = p.stdout.readline()
                assert greeting, f"forkfsd serve failed to start for {sp}: {p.stderr.read()!r}"

            # Reject --token-env over RPC
            bad_env = run(
                [
                    forkfsd,
                    "request",
                    sock_a,
                    "fs-remote-refs",
                    "--endpoint",
                    endpoint,
                    "--repo-id",
                    shared_repo_id,
                    "--token-env",
                    "HOME",
                ],
                expect_ok=False,
            )
            assert b"--token-env" in bad_env.stderr, bad_env.stderr

            # Verify async RPC dispatch: while a slow remote fs-remote-refs (1.5s) is in flight,
            # ordinary local RPCs (status) must complete immediately (< 0.5s) without blocking!
            state.delay_next_refs_s = 1.5
            slow_res = {}
            def run_slow():
                slow_res["out"] = run(
                    [
                        forkfsd,
                        "request",
                        sock_a,
                        "fs-remote-refs",
                        "--endpoint",
                        endpoint,
                        "--repo-id",
                        shared_repo_id,
                        "--token",
                        TOKEN,
                    ]
                ).stdout
            t_slow = threading.Thread(target=run_slow)
            t_slow.start()
            time.sleep(0.2)
            t0 = time.monotonic()
            st_fast = json.loads(run([forkfsd, "request", sock_a, "status"]).stdout)
            dt_fast = time.monotonic() - t0
            assert st_fast["state"] == "leveldb" and dt_fast < 0.6, f"RPC loop blocked during remote call: {dt_fast:.2f}s"
            t_slow.join(timeout=10)
            assert not t_slow.is_alive() and "refs" in json.loads(slow_res["out"]), slow_res

            # Create v4 over RPC and publish over RPC
            f_v4 = tmp / "v4.txt"
            f_v4.write_bytes(b"rpc online publish v4\n")
            run([forkfsd, "request", sock_a, "fs-write", "/docs/v4.txt", str(f_v4)])
            v4_id = json.loads(run([forkfsd, "request", sock_a, "fs-snapshot", "v4"]).stdout)["revision_id"]
            rpc_pub = json.loads(
                run(
                    [
                        forkfsd,
                        "request",
                        sock_a,
                        "fs-publish",
                        "v4",
                        "rpc-branch",
                        "--endpoint",
                        endpoint,
                        "--repo-id",
                        shared_repo_id,
                        "--token",
                        TOKEN,
                    ]
                ).stdout
            )
            assert rpc_pub["ref"]["revision_id"] == v4_id, rpc_pub

            # Pull over RPC into Machine C while running online GC!
            rpc_pull = json.loads(
                run(
                    [
                        forkfsd,
                        "request",
                        sock_c,
                        "fs-pull",
                        "rpc-branch",
                        "rpc-v4",
                        "--endpoint",
                        endpoint,
                        "--repo-id",
                        shared_repo_id,
                        "--token",
                        TOKEN,
                        "--fork",
                        "rpc-work",
                    ]
                ).stdout
            )
            assert rpc_pull["revision_id"] == v4_id, rpc_pull
            assert int(rpc_pull["reused_local_objects"]) > 0, rpc_pull
            run([forkfsd, "request", sock_c, "gc-run"])
            run([forkfsd, "request", sock_c, "fs-check", "--world", "rpc-work"])
            assert (
                run([forkfsd, "request", sock_c, "fs-cat", "/docs/v4.txt", "--world", "rpc-work"]).stdout
                == f_v4.read_bytes()
            )

            # 9. Named remotes, inspection commands, and zero-hydration remote read (CLI + RPC)!
            r_set = json.loads(
                run(
                    [
                        forkfsd,
                        "request",
                        sock_c,
                        "fs-remote-set",
                        "origin",
                        endpoint,
                        "--repo-id",
                        shared_repo_id,
                    ]
                ).stdout
            )
            assert r_set["name"] == "origin" and r_set["repository_id"] == shared_repo_id, r_set
            r_list = json.loads(run([forkfsd, "request", sock_c, "fs-remote-list"]).stdout)
            assert len(r_list["remotes"]) == 1 and r_list["remotes"][0]["name"] == "origin", r_list

            st_caps = json.loads(
                run([forkfsd, "request", sock_c, "fs-remote-status", "--remote", "origin", "--token", TOKEN]).stdout
            )
            assert st_caps["protocol"] == "forkfs.revision-service/1" and st_caps["storage"]["state"] == "ready"

            ls_rpc = run(
                [forkfsd, "request", sock_c, "fs-remote-ls", "rpc-branch", "/docs", "--remote", "origin", "--token", TOKEN]
            ).stdout.decode().splitlines()
            assert "v4.txt" in ls_rpc, ls_rpc

            cat_rpc = run(
                [forkfsd, "request", sock_c, "fs-remote-cat", "rpc-branch", "/docs/v4.txt", "--remote", "origin", "--token", TOKEN]
            ).stdout
            assert cat_rpc == f_v4.read_bytes(), cat_rpc

            rcpt_rpc = json.loads(
                run(
                    [
                        forkfsd,
                        "request",
                        sock_c,
                        "fs-remote-receipt",
                        "--receipt-id",
                        rpc_pub["receipt"]["receipt_id"],
                        "--remote",
                        "origin",
                        "--token",
                        TOKEN,
                    ]
                ).stdout
            )
            assert rcpt_rpc["revision_id"] == v4_id, rcpt_rpc
        finally:
            for p in (proc_a, proc_c):
                p.terminate()
                p.wait(timeout=10)

        # 10. Zero-hydration CLI inspection on a completely empty fresh container (0 local revisions!)
        repo_zero = str(tmp / "repo_zero")
        run([forkfsd, "init", repo_zero])
        run([forkfsd, "fs-remote-set", repo_zero, "upstream", endpoint, "--repo-id", shared_repo_id])

        env_tok2 = os.environ.copy()
        env_tok2["FORKFS_REVISION_TOKEN"] = TOKEN

        hist1 = json.loads(
            run(
                [forkfsd, "fs-remote-history", repo_zero, "main", "--remote", "upstream", "--limit", "1"],
                env=env_tok2,
            ).stdout
        )
        assert len(hist1["items"]) == 1 and hist1["next_cursor"], hist1
        hist2 = json.loads(
            run(
                [
                    forkfsd,
                    "fs-remote-history",
                    repo_zero,
                    "main",
                    "--remote",
                    "upstream",
                    "--limit",
                    "10",
                    "--cursor",
                    hist1["next_cursor"],
                ],
                env=env_tok2,
            ).stdout
        )
        assert len(hist2["items"]) >= 1, hist2

        # Zero-hydration ls / stat / cat (including --offset/--length and read-only fallback)
        state.read_only = True
        st_zero = json.loads(
            run(
                [forkfsd, "fs-remote-stat", repo_zero, "rpc-branch", "/docs/v4.txt", "--remote", "upstream"],
                env=env_tok2,
            ).stdout
        )
        assert st_zero["size"] == str(len(f_v4.read_bytes())) and st_zero["directory"] is False, st_zero
        cat_slice = run(
            [
                forkfsd,
                "fs-remote-cat",
                repo_zero,
                "rpc-branch",
                "/docs/v4.txt",
                "--offset",
                "4",
                "--length",
                "6",
                "--remote",
                "upstream",
            ],
            env=env_tok2,
        ).stdout
        assert cat_slice == b"online", cat_slice
        state.read_only = False

        # Verify repo_zero still has ZERO local revisions!
        assert run([forkfsd, "fs-revisions", repo_zero]).stdout == b""

        # Receipt lookup by --ref + --request-id
        rcpt_by_req = json.loads(
            run(
                [
                    forkfsd,
                    "fs-remote-receipt",
                    repo_zero,
                    "--ref",
                    "rpc-branch",
                    "--request-id",
                    rpc_pub["receipt"]["request_id"],
                    "--remote",
                    "upstream",
                ],
                env=env_tok2,
            ).stdout
        )
        assert rcpt_by_req["receipt_id"] == rpc_pub["receipt"]["receipt_id"], rcpt_by_req

        # Rich 409 REF_CONFLICT message reports current_ref generation + revision_id
        conflict_res = run(
            [
                forkfsd,
                "fs-publish",
                repo_a,
                "v1",
                "rpc-branch",
                "--endpoint",
                endpoint,
                "--repo-id",
                shared_repo_id,
                "--expected-generation",
                "999",
            ],
            env=env_tok2,
            expect_ok=False,
        )
        assert b"REF_CONFLICT" in conflict_res.stderr and b"current_ref generation=1" in conflict_res.stderr, conflict_res.stderr

        # 11. Point-in-time recovery (fs-remote-reflog + --at <RFC3339> on pull/ls/stat/cat/history)
        rl1 = json.loads(
            run(
                [forkfsd, "fs-remote-reflog", repo_zero, "main", "--remote", "upstream", "--limit", "1"],
                env=env_tok2,
            ).stdout
        )
        assert len(rl1["items"]) == 1 and rl1["next_cursor"], rl1
        rl2 = json.loads(
            run(
                [
                    forkfsd,
                    "fs-remote-reflog",
                    repo_zero,
                    "main",
                    "--remote",
                    "upstream",
                    "--limit",
                    "1",
                    "--cursor",
                    rl1["next_cursor"],
                ],
                env=env_tok2,
            ).stdout
        )
        assert len(rl2["items"]) == 1 and rl2["items"][0]["generation"] != rl1["items"][0]["generation"], rl2

        rl_all = json.loads(
            run(
                [forkfsd, "fs-remote-reflog", repo_zero, "main", "--remote", "upstream"],
                env=env_tok2,
            ).stdout
        )
        assert len(rl_all["items"]) >= 2, rl_all
        oldest_entry = rl_all["items"][-1]
        newest_entry = rl_all["items"][0]
        t_oldest = oldest_entry["timestamp"]
        t_newest = newest_entry["timestamp"]
        assert oldest_entry["revision_id"] == v2_id, oldest_entry

        # --since / --until window filter and since > until rejection
        rl_win = json.loads(
            run(
                [
                    forkfsd,
                    "fs-remote-reflog",
                    repo_zero,
                    "main",
                    "--since",
                    t_oldest,
                    "--until",
                    t_oldest,
                    "--remote",
                    "upstream",
                ],
                env=env_tok2,
            ).stdout
        )
        assert len(rl_win["items"]) == 1 and rl_win["items"][0]["revision_id"] == v2_id, rl_win
        run(
            [
                forkfsd,
                "fs-remote-reflog",
                repo_zero,
                "main",
                "--since",
                t_newest,
                "--until",
                t_oldest,
                "--remote",
                "upstream",
            ],
            env=env_tok2,
            expect_ok=False,
        )

        # Zero-hydration ls / stat / cat / history of main AS OF T1 (v2), even though main later advanced!
        ls_at_v2 = run(
            [forkfsd, "fs-remote-ls", repo_zero, "main", "/docs", "--at", t_oldest, "--remote", "upstream"],
            env=env_tok2,
        ).stdout.decode().splitlines()
        assert "hello.txt" in ls_at_v2, ls_at_v2
        st_at_v2 = json.loads(
            run(
                [forkfsd, "fs-remote-stat", repo_zero, "main", "/docs/hello.txt", "--at", t_oldest, "--remote", "upstream"],
                env=env_tok2,
            ).stdout
        )
        assert st_at_v2["revision_id"] == v2_id and st_at_v2["size"] == str(len(f_hello2.read_bytes())), st_at_v2
        cat_at_v2 = run(
            [forkfsd, "fs-remote-cat", repo_zero, "main", "/docs/hello.txt", "--at", t_oldest, "--remote", "upstream"],
            env=env_tok2,
        ).stdout
        assert cat_at_v2 == f_hello2.read_bytes(), cat_at_v2

        hist_at_v2 = json.loads(
            run(
                [forkfsd, "fs-remote-history", repo_zero, "main", "--at", t_oldest, "--remote", "upstream"],
                env=env_tok2,
            ).stdout
        )
        assert hist_at_v2["tip_revision_id"] == v2_id and len(hist_at_v2["items"]) == 2, hist_at_v2

        # 410 REVISION_EXPIRED must propagate clearly (not silently become 404)
        state.inject_pitr_410_once = True
        exp_res = run(
            [forkfsd, "fs-remote-cat", repo_zero, "main", "/docs/hello.txt", "--at", t_oldest, "--remote", "upstream"],
            env=env_tok2,
            expect_ok=False,
        )
        assert b"REVISION_EXPIRED" in exp_res.stderr, exp_res.stderr

        # Reject invalid calendar/malformed --at and combining --by-id + --at
        for bad_ts in ("not-a-timestamp", "2026-02-31T00:00:00Z", "2026-12-14T00:00:00GARBAGEZ", "2026-12-14T-0:00:00Z"):
            run(
                [forkfsd, "fs-remote-cat", repo_zero, "main", "/docs/hello.txt", "--at", bad_ts, "--remote", "upstream"],
                env=env_tok2,
                expect_ok=False,
            )
        run(
            [forkfsd, "fs-remote-cat", repo_zero, v2_id, "/docs/hello.txt", "--by-id", "--at", t_oldest, "--remote", "upstream"],
            env=env_tok2,
            expect_ok=False,
        )

        # Full point-in-time restore via fs-pull --at <T1> --fork pitr-v2!
        pitr_pull = json.loads(
            run(
                [
                    forkfsd,
                    "fs-pull",
                    repo_zero,
                    "main",
                    "pitr-rev-v2",
                    "--at",
                    t_oldest,
                    "--remote",
                    "upstream",
                    "--fork",
                    "pitr-v2",
                ],
                env=env_tok2,
            ).stdout
        )
        assert pitr_pull["revision_id"] == v2_id and pitr_pull["forked_world"] == "pitr-v2", pitr_pull
        assert run([forkfsd, "fs-cat", repo_zero, "/docs/hello.txt", "--world", "pitr-v2"]).stdout == f_hello2.read_bytes()

        # Remove remote + verify check & gc cleanly
        rm_out = json.loads(run([forkfsd, "fs-remote-remove", repo_zero, "upstream"]).stdout)
        assert rm_out["removed"] is True
        assert json.loads(run([forkfsd, "fs-remote-list", repo_zero]).stdout)["remotes"] == []
        run([forkfsd, "check", repo_zero])
        run([forkfsd, "gc", repo_zero])

        # --- Native HTTPS/TLS end-to-end verification ---
        tls_dir = tmp / "tls"
        tls_dir.mkdir()
        ca_key = tls_dir / "ca.key"
        ca_crt = tls_dir / "ca.crt"
        other_ca_key = tls_dir / "other_ca.key"
        other_ca_crt = tls_dir / "other_ca.crt"
        srv_key = tls_dir / "srv.key"
        srv_csr = tls_dir / "srv.csr"
        srv_crt = tls_dir / "srv.crt"
        ext_cfg = tls_dir / "ext.cnf"
        ext_cfg.write_text(
            "basicConstraints=CA:FALSE\n"
            "keyUsage=digitalSignature,keyEncipherment\n"
            "extendedKeyUsage=serverAuth\n"
            "subjectAltName=IP:127.0.0.1,DNS:localhost\n"
        )
        run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
             "-keyout", str(ca_key), "-out", str(ca_crt),
             "-subj", "/CN=ForkFS Test CA", "-days", "1"])
        run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
             "-keyout", str(other_ca_key), "-out", str(other_ca_crt),
             "-subj", "/CN=ForkFS Untrusted CA", "-days", "1"])
        run(["openssl", "req", "-newkey", "rsa:2048", "-nodes",
             "-keyout", str(srv_key), "-out", str(srv_csr),
             "-subj", "/CN=localhost"])
        run(["openssl", "x509", "-req", "-in", str(srv_csr),
             "-CA", str(ca_crt), "-CAkey", str(ca_key), "-CAcreateserial",
             "-out", str(srv_crt), "-days", "1", "-extfile", str(ext_cfg)])

        tls_server = ReusableTCPServer(("127.0.0.1", 0), MockRevisionHandler)
        tls_server.state = state
        ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ssl_ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ssl_ctx.load_cert_chain(certfile=str(srv_crt), keyfile=str(srv_key))
        tls_server.socket = ssl_ctx.wrap_socket(tls_server.socket, server_side=True)
        tls_port = tls_server.server_address[1]
        tls_endpoint = f"https://127.0.0.1:{tls_port}"
        tls_thread = threading.Thread(target=tls_server.serve_forever, daemon=True)
        tls_thread.start()
        try:
            # Named remote accepts https:// endpoint
            set_tls = json.loads(
                run([forkfsd, "fs-remote-set", repo_zero, "tls-up", tls_endpoint, "--repo-id", shared_repo_id]).stdout
            )
            assert set_tls["endpoint"] == tls_endpoint, set_tls

            # Fail closed without --ca-cert (self-signed CA not in system roots)
            untrusted_res = run(
                [forkfsd, "fs-remote-status", repo_zero, "--remote", "tls-up"],
                env=env_tok2,
                expect_ok=False,
            )
            assert untrusted_res.returncode != 0

            # Fail closed with a different untrusted CA bundle
            wrong_ca_res = run(
                [forkfsd, "fs-remote-status", repo_zero, "--remote", "tls-up", "--ca-cert", str(other_ca_crt)],
                env=env_tok2,
                expect_ok=False,
            )
            assert wrong_ca_res.returncode != 0

            # Succeed with --ca-cert on fs-remote-status, fs-remote-cat, and fs-pull
            tls_status = json.loads(
                run(
                    [forkfsd, "fs-remote-status", repo_zero, "--remote", "tls-up", "--ca-cert", str(ca_crt)],
                    env=env_tok2,
                ).stdout
            )
            assert tls_status["protocol"] == "forkfs.revision-service/1", tls_status
            assert tls_status["storage"]["state"] == "ready", tls_status

            env_tls = dict(env_tok2)
            env_tls["FORKFS_CA_CERT"] = str(ca_crt)
            tls_cat = run(
                [forkfsd, "fs-remote-cat", repo_zero, "main", "/docs/hello.txt", "--remote", "tls-up"],
                env=env_tls,
            ).stdout
            assert tls_cat == f_hello2.read_bytes(), tls_cat

            # Also verify DNS hostname SAN ("localhost") over HTTPS
            tls_host_ep = f"https://localhost:{tls_port}"
            tls_pull_repo = tmp / "repo_tls_pull"
            run([forkfsd, "init", str(tls_pull_repo)])
            tls_pull = json.loads(
                run(
                    [
                        forkfsd,
                        "fs-pull",
                        str(tls_pull_repo),
                        "main",
                        "tls-v3",
                        "--endpoint",
                        tls_host_ep,
                        "--repo-id",
                        shared_repo_id,
                        "--token",
                        TOKEN,
                        "--ca-cert",
                        str(ca_crt),
                        "--fork",
                        "tls-work",
                    ]
                ).stdout
            )
            assert tls_pull["revision_id"] == newest_entry["revision_id"], tls_pull
            assert run([forkfsd, "fs-cat", str(tls_pull_repo), "/docs/v3.txt", "--world", "tls-work"]).stdout == f_v3.read_bytes()

            # Verify fs-publish over HTTPS as well
            tls_pub = json.loads(
                run(
                    [
                        forkfsd,
                        "fs-publish",
                        str(tls_pull_repo),
                        "tls-v3",
                        "tls-published",
                        "--endpoint",
                        tls_host_ep,
                        "--repo-id",
                        shared_repo_id,
                        "--token",
                        TOKEN,
                        "--ca-cert",
                        str(ca_crt),
                    ]
                ).stdout
            )
            assert tls_pub["ref"]["name"] == "tls-published" and tls_pub["ref"]["revision_id"] == newest_entry["revision_id"], tls_pub

            # Verify hostname/IP SAN mismatch fails closed even when signed by the trusted CA!
            bad_san_cfg = tls_dir / "bad_san.cnf"
            bad_san_cfg.write_text(
                "basicConstraints=CA:FALSE\n"
                "keyUsage=digitalSignature,keyEncipherment\n"
                "extendedKeyUsage=serverAuth\n"
                "subjectAltName=DNS:wrong-host.example\n"
            )
            bad_key = tls_dir / "bad.key"
            bad_csr = tls_dir / "bad.csr"
            bad_crt = tls_dir / "bad.crt"
            run(["openssl", "req", "-newkey", "rsa:2048", "-nodes",
                 "-keyout", str(bad_key), "-out", str(bad_csr),
                 "-subj", "/CN=wrong-host.example"])
            run(["openssl", "x509", "-req", "-in", str(bad_csr),
                 "-CA", str(ca_crt), "-CAkey", str(ca_key), "-CAcreateserial",
                 "-out", str(bad_crt), "-days", "1", "-extfile", str(bad_san_cfg)])
            bad_tls_server = ReusableTCPServer(("127.0.0.1", 0), MockRevisionHandler)
            bad_tls_server.state = state
            bad_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            bad_ctx.minimum_version = ssl.TLSVersion.TLSv1_2
            bad_ctx.load_cert_chain(certfile=str(bad_crt), keyfile=str(bad_key))
            bad_tls_server.socket = bad_ctx.wrap_socket(bad_tls_server.socket, server_side=True)
            bad_port = bad_tls_server.server_address[1]
            threading.Thread(target=bad_tls_server.serve_forever, daemon=True).start()
            try:
                mismatch_res = run(
                    [
                        forkfsd,
                        "fs-remote-status",
                        repo_zero,
                        "--endpoint",
                        f"https://127.0.0.1:{bad_port}",
                        "--repo-id",
                        shared_repo_id,
                        "--token",
                        TOKEN,
                        "--ca-cert",
                        str(ca_crt),
                    ],
                    expect_ok=False,
                )
                assert mismatch_res.returncode != 0
            finally:
                bad_tls_server.shutdown()
                bad_tls_server.server_close()
        finally:
            tls_server.shutdown()
            tls_server.server_close()

        # 20. Persistent publish_job state machine: list/status/receipts, crash-resume reconciliation,
        #     GC survival under publish_pin, cancel aborting remote upload, and 409 pin release
        run([forkfsd, "fs-remote-set", repo_a, "origin", endpoint, "--repo-id", shared_repo_id])
        env_tok_a = dict(os.environ, FORKFS_TEST_TOK=TOKEN)

        # Previous publishes on repo_a should already have persisted jobs and receipts
        pub_list = json.loads(run([forkfsd, "fs-publish-list", repo_a]).stdout)
        assert len(pub_list["jobs"]) >= 1 and pub_list["active_publish_pins"] == "0", pub_list
        pub_rcpts = json.loads(run([forkfsd, "fs-publish-receipts", repo_a]).stdout)
        assert len(pub_rcpts["receipts"]) >= 1, pub_rcpts
        first_done = next(j for j in pub_list["jobs"] if j["state"] == "REMOTE_PUBLISHED")
        first_status = json.loads(run([forkfsd, "fs-publish-status", repo_a, first_done["job_id"]]).stdout)
        assert first_status["state"] == "REMOTE_PUBLISHED" and "receipt" in first_status, first_status

        # (a) Simulate CAS response loss after server commit on a new revision -> pin survives forget+gc -> resume reconciles!
        f_res = tmp / "resume.txt"
        f_res.write_bytes(b"resumable-publish-payload")
        run([forkfsd, "fs-write", repo_a, "/docs/resume.txt", str(f_res)])
        run([forkfsd, "fs-snapshot", repo_a, "v-resume"])
        state.drop_cas_after_commit_remaining = 6
        drop_res = run(
            [
                forkfsd,
                "fs-publish",
                repo_a,
                "v-resume",
                "resume-branch",
                "--remote",
                "origin",
                "--token-env",
                "FORKFS_TEST_TOK",
                "--idempotency-key",
                "e2e-resume-reconcile-key",
            ],
            env=env_tok_a,
            expect_ok=False,
        )
        assert b"TRANSIENT_CAS_DROP" in drop_res.stderr, drop_res.stderr
        state.drop_cas_after_commit_remaining = 0

        jobs_after_drop = json.loads(run([forkfsd, "fs-publish-list", repo_a]).stdout)
        assert jobs_after_drop["active_publish_pins"] == "1", jobs_after_drop
        failed_job = next(j for j in jobs_after_drop["jobs"] if j["idempotency_key"] == "e2e-resume-reconcile-key")
        assert failed_job["state"] == "FAILED" and failed_job.get("publish_pin_id"), failed_job

        # Forget local revision label & run GC + check; persistent publish_pin keeps revision objects alive!
        run([forkfsd, "fs-forget-revision", repo_a, "v-resume"])
        run([forkfsd, "gc", repo_a])
        run([forkfsd, "check", repo_a])

        packs_before_resume = state.upload_pack_calls
        resumed = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish-resume",
                    repo_a,
                    failed_job["job_id"],
                    "--token-env",
                    "FORKFS_TEST_TOK",
                ],
                env=env_tok_a,
            ).stdout
        )
        assert resumed["job_id"] == failed_job["job_id"], resumed
        assert resumed["uploaded_revisions"] == "0" and state.upload_pack_calls == packs_before_resume, resumed
        assert resumed["receipt"]["request_id"] == "e2e-resume-reconcile-key", resumed
        status_after_resume = json.loads(run([forkfsd, "fs-publish-status", repo_a, failed_job["job_id"]]).stdout)
        assert status_after_resume["state"] == "REMOTE_PUBLISHED" and "receipt" in status_after_resume
        assert json.loads(run([forkfsd, "fs-publish-list", repo_a]).stdout)["active_publish_pins"] == "0"

        # (b) Simulate mid-upload failure -> fs-publish-cancel aborts upload and releases pin
        f_can = tmp / "cancel.txt"
        f_can.write_bytes(b"cancel-publish-payload")
        run([forkfsd, "fs-write", repo_a, "/docs/cancel.txt", str(f_can)])
        run([forkfsd, "fs-snapshot", repo_a, "v-cancel"])
        state.fail_pack_remaining = 6
        fail_pack_res = run(
            [
                forkfsd,
                "fs-publish",
                repo_a,
                "v-cancel",
                "cancel-branch",
                "--remote",
                "origin",
                "--token-env",
                "FORKFS_TEST_TOK",
                "--idempotency-key",
                "e2e-cancel-job-key",
            ],
            env=env_tok_a,
            expect_ok=False,
        )
        assert b"TRANSIENT_PACK_ERROR" in fail_pack_res.stderr, fail_pack_res.stderr
        state.fail_pack_remaining = 0

        jobs_after_pack_fail = json.loads(run([forkfsd, "fs-publish-list", repo_a]).stdout)
        assert jobs_after_pack_fail["active_publish_pins"] == "1", jobs_after_pack_fail
        cancel_job = next(j for j in jobs_after_pack_fail["jobs"] if j["idempotency_key"] == "e2e-cancel-job-key")
        assert cancel_job["state"] == "FAILED" and cancel_job.get("active_upload_id"), cancel_job

        aborted_before = state.uploads_aborted
        cancelled = json.loads(
            run(
                [
                    forkfsd,
                    "fs-publish-cancel",
                    repo_a,
                    cancel_job["job_id"],
                    "--token-env",
                    "FORKFS_TEST_TOK",
                ],
                env=env_tok_a,
            ).stdout
        )
        assert cancelled["state"] == "CANCELLED" and not cancelled.get("publish_pin_id"), cancelled
        assert state.uploads_aborted == aborted_before + 1
        assert json.loads(run([forkfsd, "fs-publish-list", repo_a]).stdout)["active_publish_pins"] == "0"

        # (c) Non-retryable 409 REF_CONFLICT immediately releases publish_pin
        conf_res = run(
            [
                forkfsd,
                "fs-publish",
                repo_a,
                "v-cancel",
                "resume-branch",
                "--expected-generation",
                "999",
                "--remote",
                "origin",
                "--token-env",
                "FORKFS_TEST_TOK",
                "--idempotency-key",
                "e2e-conflict-job-key",
            ],
            env=env_tok_a,
            expect_ok=False,
        )
        assert b"REF_CONFLICT" in conf_res.stderr, conf_res.stderr
        jobs_after_conf = json.loads(run([forkfsd, "fs-publish-list", repo_a]).stdout)
        assert jobs_after_conf["active_publish_pins"] == "0", jobs_after_conf
        conf_job = next(j for j in jobs_after_conf["jobs"] if j["idempotency_key"] == "e2e-conflict-job-key")
        assert conf_job["state"] == "FAILED" and not conf_job.get("publish_pin_id"), conf_job

        run([forkfsd, "check", repo_a])
        run([forkfsd, "gc", repo_a])

        print("revision_service_e2e: ALL PASSED")
        return 0
    finally:
        server.shutdown()
        server.server_close()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
