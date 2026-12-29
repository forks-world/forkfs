#include "container.h"
#include "journal.h"
#include "namespace.h"
#include "revision_service.h"
#include "revision_wire.h"
#include "revsvc/auth.h"
#include "revsvc/backend.h"
#include "revsvc/store.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace forkfs;
using namespace forkfs::revsvc;

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "CHECK FAILED: " << msg << "\n";
        std::exit(1);
    }
}

Bytes to_bytes(std::string_view s) {
    return Bytes(reinterpret_cast<const unsigned char*>(s.data()),
                 reinterpret_cast<const unsigned char*>(s.data() + s.size()));
}

void store_le32(unsigned char* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<unsigned char>((v >> (8 * i)) & 0xff);
}

void store_le64(unsigned char* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<unsigned char>((v >> (8 * i)) & 0xff);
}

void test_canonical_hash_and_inventory_builder() {
    for (const Bytes& sample : {Bytes{}, to_bytes("hello"), Bytes(4096, 0xAB), Bytes(100000, 0x5A)}) {
        check(rev_canonical_object_id(sample) == Journal::object_id(sample),
              "rev_canonical_object_id matches Journal::object_id exactly");
    }

    // Build multi-level FFIN0001 tree with leaf_limit = 4 across 30 entries and verify every node!
    std::vector<RevInventoryEntry> entries;
    for (int i = 0; i < 30; ++i) {
        Bytes p = to_bytes("entry-" + forkfs::to_string(i));
        entries.push_back({rev_canonical_object_id(p), static_cast<uint32_t>(p.size())});
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& a, const auto& b) { return a.object_id < b.object_id; });

    auto tree = rev_build_inventory_tree(entries, 4);
    check(tree.nodes.size() > 1, "inventory tree splits into branch + leaves");
    auto root_v = rev_decode_and_verify_inventory_node(tree.nodes.at(tree.root_hash), tree.root_hash);
    check(root_v.ok && root_v.node.is_branch && root_v.node.subtree_object_count == 30,
          "inventory root branch verifies with exact count");

    // Walk entire tree and confirm exact entry recovery
    std::vector<RevInventoryEntry> walked;
    std::vector<ObjectId> stack{tree.root_hash};
    while (!stack.empty()) {
        ObjectId h = stack.back();
        stack.pop_back();
        auto v = rev_decode_and_verify_inventory_node(tree.nodes.at(h), h);
        check(v.ok, "every inventory node verifies");
        if (v.node.is_branch) {
            for (auto it = v.node.child_hashes.rbegin(); it != v.node.child_hashes.rend(); ++it) {
                stack.push_back(*it);
            }
        } else {
            for (const auto& e : v.node.entries) walked.push_back(e);
        }
    }
    check(walked.size() == entries.size(), "walked inventory matches entry count");
    for (size_t i = 0; i < entries.size(); ++i) {
        check(walked[i].object_id == entries[i].object_id && walked[i].payload_len == entries[i].payload_len,
              "walked inventory entry matches in exact sorted order");
    }
}

void test_closure_validator_accept_and_reject(const std::filesystem::path& tmp) {
    auto container_dir = tmp / "closure_src";
    Container::create(container_dir.string());

    ObjectId rev1_id{};
    ObjectId rev2_id{};
    std::map<ObjectId, Bytes> objs;

    {
        Container c(container_dir.string());
        Namespace ns(c);
        ns.initialize();
        // File whose payload starts with FFTRNO01 / FFREV001 magic MUST be treated as opaque leaf bytes!
        ns.write("/tricky.bin", to_bytes("FFTRNO01-not-a-tree-node-just-user-bytes"));
        ns.write("/rev_magic.bin", to_bytes("FFREV001-also-user-file-bytes"));
        ns.symlink("/tricky.bin", "/link.bin");
        ns.set_xattr("/tricky.bin", "user.tag", to_bytes("v1-xattr"));
        rev1_id = *rev_hex_decode_32(ns.snapshot("v1"));

        // Second revision with parent rev1_id and a 150 KiB chunked file
        Bytes big(150000, 'Z');
        ns.write("/big.bin", big);
        rev2_id = *rev_hex_decode_32(ns.snapshot("v2"));

        LocalRevisionProvider local(c);
        for (const ObjectId& r : {rev1_id, rev2_id}) {
            auto sum = local.collect_closure(r);
            std::vector<ObjectId> ids;
            for (const auto& [oid, _] : sum.objects) ids.push_back(oid);
            for (const auto& rec : local.read_objects_batch(ids)) {
                objs[rec.object_id] = rec.payload;
            }
        }
    }

    StoreConfig cfg;
    cfg.data_dir = tmp / "validator_store";
    RevSvcStore store(cfg);

    auto lookup_from_map = [&](const std::map<ObjectId, Bytes>& m) {
        return [&m](const ObjectId& id) -> std::optional<Bytes> {
            auto it = m.find(id);
            if (it == m.end()) return std::nullopt;
            return it->second;
        };
    };

    // 1. Valid rev1 (with FFTRNO01-prefixed user file, symlink, xattrs) passes!
    auto v1 = store.validate_closure(rev1_id, lookup_from_map(objs), [](const ObjectId&) { return false; });
    check(v1.revision_id == rev1_id && v1.object_count > 5, "valid rev1 with tricky magic leaf passes");

    // 2. rev2 fails if parent rev1 is not verified; passes when parent rev1 is verified!
    bool rejected_unverified_parent = false;
    try {
        (void)store.validate_closure(rev2_id, lookup_from_map(objs), [](const ObjectId&) { return false; });
    } catch (const ApiError& e) {
        rejected_unverified_parent = (e.http_status == 422 && e.code == "INVALID_CLOSURE");
    }
    check(rejected_unverified_parent, "rev2 rejected when parent not yet verified");

    auto v2 = store.validate_closure(rev2_id, lookup_from_map(objs),
                                     [&](const ObjectId& p) { return p == rev1_id; });
    check(v2.revision_id == rev2_id && v2.parent_revision_id == rev1_id, "rev2 passes when parent verified");

    // 3. expected_object_count mismatch -> 422 INVALID_CLOSURE
    bool rejected_count = false;
    try {
        (void)store.validate_closure(rev1_id, lookup_from_map(objs), [](const ObjectId&) { return false; },
                                     v1.object_count + 1);
    } catch (const ApiError& e) {
        rejected_count = (e.http_status == 422 && e.code == "INVALID_CLOSURE");
    }
    check(rejected_count, "expected_object_count mismatch rejected");

    // 4. Missing leaf object -> 422 INVALID_CLOSURE
    {
        auto partial = objs;
        for (const auto& e : v1.sorted_entries) {
            if (e.object_id != rev1_id && e.object_id != v1.manifest_id) {
                partial.erase(e.object_id);
                break;
            }
        }
        bool rejected_missing = false;
        try {
            (void)store.validate_closure(rev1_id, lookup_from_map(partial), [](const ObjectId&) { return false; });
        } catch (const ApiError& e) {
            rejected_missing = (e.http_status == 422 && e.code == "INVALID_CLOSURE");
        }
        check(rejected_missing, "missing closure object rejected");
    }

    // 5. Corrupted hash -> 422 HASH_MISMATCH
    {
        auto tampered = objs;
        tampered[rev1_id][79] ^= 0x01;
        bool rejected_hash = false;
        try {
            (void)store.validate_closure(rev1_id, lookup_from_map(tampered), [](const ObjectId&) { return false; });
        } catch (const ApiError& e) {
            rejected_hash = (e.http_status == 422 && e.code == "HASH_MISMATCH");
        }
        check(rejected_hash, "hash-tampered object rejected with HASH_MISMATCH");
    }

    // 6. Craft a synthetic tree with INVALID inode mode (setuid 04755) -> 422 INVALID_CLOSURE
    {
        std::map<ObjectId, Bytes> bad;
        forkfs::String root_id = "0123456789abcdef0123456789abcdef";
        Bytes root_val = to_bytes(root_id);
        ObjectId root_val_id = rev_canonical_object_id(root_val);
        bad[root_val_id] = root_val;

        Bytes bad_inode(64, 0);
        std::memcpy(bad_inode.data(), "FFINOD02", 8);
        store_le32(bad_inode.data() + 8, 2);      // dir
        store_le32(bad_inode.data() + 12, 04755); // forbidden setuid bit!
        store_le64(bad_inode.data() + 16, 2);     // links
        ObjectId bad_inode_id = rev_canonical_object_id(bad_inode);
        bad[bad_inode_id] = bad_inode;

        auto make_node = [&](const forkfs::String& key, const ObjectId& val,
                             const ObjectId& left, const ObjectId& right) -> ObjectId {
            Bytes nb(108 + key.size(), 0);
            std::memcpy(nb.data(), "FFTRNO01", 8);
            store_le32(nb.data() + 8, static_cast<uint32_t>(key.size()));
            std::memcpy(nb.data() + 12, val.data(), 32);
            std::memcpy(nb.data() + 44, left.data(), 32);
            std::memcpy(nb.data() + 76, right.data(), 32);
            std::memcpy(nb.data() + 108, key.data(), key.size());
            ObjectId nid = rev_canonical_object_id(nb);
            bad[nid] = std::move(nb);
            return nid;
        };

        forkfs::String k1("\0forkfs/inode/", 14);
        k1 += root_id;
        forkfs::String k2("\0forkfs/root", 12);
        auto prio = [](const forkfs::String& k) { return rev_canonical_object_id("forkfs.metadata.priority.v1" + k); };
        ObjectId tree_root{};
        if (prio(k1) > prio(k2)) {
            ObjectId right = make_node(k2, root_val_id, {}, {});
            tree_root = make_node(k1, bad_inode_id, {}, right);
        } else {
            ObjectId left = make_node(k1, bad_inode_id, {}, {});
            tree_root = make_node(k2, root_val_id, left, {});
        }
        Bytes man(40, 0);
        std::memcpy(man.data(), "FFTREE01", 8);
        std::memcpy(man.data() + 8, tree_root.data(), 32);
        ObjectId man_id = rev_canonical_object_id(man);
        bad[man_id] = man;

        Bytes rev(80, 0);
        std::memcpy(rev.data(), "FFREV001", 8);
        std::memcpy(rev.data() + 8, man_id.data(), 32);
        ObjectId rid = rev_canonical_object_id(rev);
        bad[rid] = rev;

        bool rejected_mode = false;
        try {
            (void)store.validate_closure(rid, lookup_from_map(bad), [](const ObjectId&) { return false; });
        } catch (const ApiError& e) {
            rejected_mode = (e.http_status == 422 && e.code == "INVALID_CLOSURE");
        }
        check(rejected_mode, "setuid inode mode 04755 rejected");
    }

    // 7. Craft a tree violating treap priority -> 422 INVALID_CLOSURE
    {
        std::map<ObjectId, Bytes> bad;
        forkfs::String root_id = "0123456789abcdef0123456789abcdef";
        Bytes root_val = to_bytes(root_id);
        ObjectId root_val_id = rev_canonical_object_id(root_val);
        bad[root_val_id] = root_val;

        Bytes good_inode(64, 0);
        std::memcpy(good_inode.data(), "FFINOD02", 8);
        store_le32(good_inode.data() + 8, 2);
        store_le32(good_inode.data() + 12, 0755);
        store_le64(good_inode.data() + 16, 2);
        ObjectId good_inode_id = rev_canonical_object_id(good_inode);
        bad[good_inode_id] = good_inode;

        auto make_node = [&](const forkfs::String& key, const ObjectId& val,
                             const ObjectId& left, const ObjectId& right) -> ObjectId {
            Bytes nb(108 + key.size(), 0);
            std::memcpy(nb.data(), "FFTRNO01", 8);
            store_le32(nb.data() + 8, static_cast<uint32_t>(key.size()));
            std::memcpy(nb.data() + 12, val.data(), 32);
            std::memcpy(nb.data() + 44, left.data(), 32);
            std::memcpy(nb.data() + 76, right.data(), 32);
            std::memcpy(nb.data() + 108, key.data(), key.size());
            ObjectId nid = rev_canonical_object_id(nb);
            bad[nid] = std::move(nb);
            return nid;
        };

        forkfs::String k1("\0forkfs/inode/", 14);
        k1 += root_id;
        forkfs::String k2("\0forkfs/root", 12);
        auto prio = [](const forkfs::String& k) { return rev_canonical_object_id("forkfs.metadata.priority.v1" + k); };
        // Deliberately invert parent/child priority!
        ObjectId tree_root{};
        if (prio(k1) > prio(k2)) {
            ObjectId left = make_node(k1, good_inode_id, {}, {});
            tree_root = make_node(k2, root_val_id, left, {});
        } else {
            ObjectId right = make_node(k2, root_val_id, {}, {});
            tree_root = make_node(k1, good_inode_id, {}, right);
        }
        Bytes man(40, 0);
        std::memcpy(man.data(), "FFTREE01", 8);
        std::memcpy(man.data() + 8, tree_root.data(), 32);
        ObjectId man_id = rev_canonical_object_id(man);
        bad[man_id] = man;
        Bytes rev(80, 0);
        std::memcpy(rev.data(), "FFREV001", 8);
        std::memcpy(rev.data() + 8, man_id.data(), 32);
        ObjectId rid = rev_canonical_object_id(rev);
        bad[rid] = rev;

        bool rejected_prio = false;
        try {
            (void)store.validate_closure(rid, lookup_from_map(bad), [](const ObjectId&) { return false; });
        } catch (const ApiError& e) {
            rejected_prio = (e.http_status == 422 && e.code == "INVALID_CLOSURE");
        }
        check(rejected_prio, "inverted treap priority rejected");
    }
}

void test_store_scope_idempotency_cas_and_auth(const std::filesystem::path& tmp) {
    // AuthManager constant-time lookup & RBAC roles
    AuthManager auth;
    auth.add_token_spec("alice:reader:secret-reader");
    auth.add_token_spec("bob:reader,publisher:secret-pub");
    auto p_alice = auth.authenticate_bearer("Bearer secret-reader");
    check(p_alice && p_alice->id == "alice" && p_alice->can_read() && !p_alice->can_publish(),
          "reader token authenticated with reader role only");
    auto p_bob = auth.authenticate_bearer("Bearer secret-pub");
    check(p_bob && p_bob->can_publish() && !p_bob->is_admin(), "publisher token authenticated");
    check(!auth.authenticate_bearer("Bearer wrong").has_value(), "wrong token rejected");

    // Create two unrelated revisions in a container, upload both to RevSvcStore, verify scope isolation & CAS
    auto cdir = tmp / "store_src";
    Container::create(cdir.string());
    forkfs::String repo_id;
    ObjectId rev_a{};
    ObjectId rev_b{};
    std::vector<RevPackRecord> recs_a;
    std::vector<RevPackRecord> recs_b;
    ObjectId unique_to_b{};
    {
        Container c(cdir.string());
        repo_id = c.repository_id();
        Namespace ns(c);
        ns.initialize();
        ns.write("/a.txt", to_bytes("only-in-a"));
        rev_a = *rev_hex_decode_32(ns.snapshot("ra"));
        ns.write("/b.txt", to_bytes("only-in-b-secret-object"));
        rev_b = *rev_hex_decode_32(ns.snapshot("rb"));
        unique_to_b = rev_canonical_object_id("only-in-b-secret-object");

        LocalRevisionProvider local(c);
        auto sa = local.collect_closure(rev_a);
        std::vector<ObjectId> ia;
        for (const auto& [k, _] : sa.objects) ia.push_back(k);
        recs_a = local.read_objects_batch(ia);

        auto sb = local.collect_closure(rev_b);
        std::vector<ObjectId> ib;
        for (const auto& [k, _] : sb.objects) ib.push_back(k);
        recs_b = local.read_objects_batch(ib);
    }

    StoreConfig cfg;
    cfg.data_dir = tmp / "revsvc_data";
    RepoIdBytes repo_bytes = *rev_hex_decode_16(repo_id);

    {
        RevSvcStore store(cfg);

        // Concurrent writable writer sharing the same data_dir MUST be rejected by exclusive lock!
        bool second_writer_rejected = false;
        try {
            RevSvcStore conflict_writer(cfg);
            (void)conflict_writer;
        } catch (const std::runtime_error&) {
            second_writer_rejected = true;
        }
        check(second_writer_rejected, "concurrent writable RevSvcStore on same data_dir rejected");

        auto upload_and_commit = [&](const ObjectId& rid, const std::vector<RevPackRecord>& recs, const forkfs::String& tag) {
            RevJson::Object ureq;
            ureq["revision_id"] = rev_hex_encode(rid);
            auto uresp = store.create_upload(repo_id, "bob", "ik-u-" + tag, RevJson(ureq));
            auto uj = rev_parse_json_strict(forkfs::String(uresp.body.begin(), uresp.body.end())).value;
            forkfs::String uid = uj.as_object().at("upload_id").as_string();

            Bytes pack = rev_encode_pack(rev_pack_context_hash(repo_bytes, "upload", uid), recs);
            (void)store.upload_pack(repo_id, "bob", uid, "ik-p-" + tag, pack);
            (void)store.commit_upload(repo_id, "bob", uid, "ik-c-" + tag, RevJson(RevJson::Object{}));
        };

        upload_and_commit(rev_a, recs_a, "a");
        upload_and_commit(rev_b, recs_b, "b");

        // Already-verified upload:commit MUST still validate expected_object_count & expected_payload_bytes!
        {
            RevJson::Object ureq;
            ureq["revision_id"] = rev_hex_encode(rev_a);
            auto uresp = store.create_upload(repo_id, "bob", "ik-u-already", RevJson(ureq));
            auto uj = rev_parse_json_strict(forkfs::String(uresp.body.begin(), uresp.body.end())).value.as_object();
            check(uj.at("state").as_string() == "committed", "create_upload on verified rev returns committed");
            forkfs::String uid = uj.at("upload_id").as_string();

            bool rejected_bad_totals = false;
            try {
                RevJson::Object bad_commit;
                bad_commit["expected_object_count"] = "0";
                bad_commit["expected_payload_bytes"] = "0";
                (void)store.commit_upload(repo_id, "bob", uid, "ik-c-already-bad", RevJson(std::move(bad_commit)));
            } catch (const ApiError& e) {
                rejected_bad_totals = (e.http_status == 422 && e.code == "INVALID_CLOSURE");
            }
            check(rejected_bad_totals, "committed upload:commit rejects mismatched expected totals with 422 INVALID_CLOSURE");

            const auto& rmeta = uj.at("revision").as_object();
            RevJson::Object good_commit;
            good_commit["expected_object_count"] = rmeta.at("object_count").as_string();
            good_commit["expected_payload_bytes"] = rmeta.at("payload_bytes").as_string();
            auto ok_commit = store.commit_upload(repo_id, "bob", uid, "ik-c-already-ok", RevJson(std::move(good_commit)));
            check(ok_commit.http_status == 200, "committed upload:commit accepts exact expected totals");
        }

        // Reject unknown JSON field with 400 INVALID_ARGUMENT
        bool rejected_unknown = false;
        try {
            RevJson::Object bad_req;
            bad_req["revision_id"] = rev_hex_encode(rev_a);
            bad_req["unknown_extra_field"] = true;
            (void)store.create_upload(repo_id, "bob", "ik-unk", RevJson(std::move(bad_req)));
        } catch (const ApiError& e) {
            rejected_unknown = (e.http_status == 400 && e.code == "INVALID_ARGUMENT");
        }
        check(rejected_unknown, "unknown JSON field rejected with 400 INVALID_ARGUMENT");

        // Scope isolation: requesting unique_to_b under revision scope rev_a MUST fail with 403 OBJECT_NOT_IN_SCOPE!
        bool blocked_probe = false;
        try {
            RevJson::Object bg;
            bg["scope"] = RevJson::Object{{"revision_id", rev_hex_encode(rev_a)}};
            bg["object_ids"] = RevJson::Array{rev_hex_encode(unique_to_b)};
            (void)store.batch_get_objects(repo_id, RevJson(std::move(bg)));
        } catch (const ApiError& e) {
            blocked_probe = (e.http_status == 403 && e.code == "OBJECT_NOT_IN_SCOPE");
        }
        check(blocked_probe, "out-of-scope object probe rejected with 403 OBJECT_NOT_IN_SCOPE");

        // CAS create + idempotent replay + 409 IDEMPOTENCY_CONFLICT + 409 NON_FAST_FORWARD
        RevJson::Object cas1;
        cas1["revision_id"] = rev_hex_encode(rev_b);
        cas1["expected_generation"] = nullptr;
        auto cresp1 = store.cas_ref(repo_id, "bob", "main", "ik-cas-1", RevJson(cas1));
        auto cresp1_replay = store.cas_ref(repo_id, "bob", "main", "ik-cas-1", RevJson(cas1));
        check(cresp1.body == cresp1_replay.body, "idempotent CAS replay returns identical response");

        bool got_idem_conflict = false;
        try {
            RevJson::Object cas_diff = cas1;
            cas_diff["revision_id"] = rev_hex_encode(rev_a);
            (void)store.cas_ref(repo_id, "bob", "main", "ik-cas-1", RevJson(cas_diff));
        } catch (const ApiError& e) {
            got_idem_conflict = (e.http_status == 409 && e.code == "IDEMPOTENCY_CONFLICT");
        }
        check(got_idem_conflict, "different body with same Idempotency-Key returns 409 IDEMPOTENCY_CONFLICT");

        // Moving main backwards from rev_b -> rev_a with allow_non_fast_forward=false returns 409 NON_FAST_FORWARD!
        bool got_nff = false;
        try {
            RevJson::Object cas_back;
            cas_back["revision_id"] = rev_hex_encode(rev_a);
            cas_back["expected_generation"] = "1";
            (void)store.cas_ref(repo_id, "bob", "main", "ik-cas-back", RevJson(cas_back));
        } catch (const ApiError& e) {
            got_nff = (e.http_status == 409 && e.code == "NON_FAST_FORWARD");
        }
        check(got_nff, "non-fast-forward CAS rejected with 409 NON_FAST_FORWARD");
    }

    // Restart durability: open brand-new RevSvcStore on same data_dir and verify ref & receipt survive!
    forkfs::String rec_resp_str;
    RevJson::Object cas_req_body;
    auto tdir = cfg.data_dir / "repos" / std::string_view(repo_id) / "tx";
    {
        RevSvcStore reopened(cfg);
        auto r = reopened.get_ref(repo_id, "main", "");
        check(r.as_object().at("revision_id").as_string() == rev_hex_encode(rev_b) &&
                  r.as_object().at("generation").as_string() == "1",
              "ref survives store restart");
        auto rcpt = reopened.get_receipt_by_request(repo_id, "bob", "main", "ik-cas-1");
        check(rcpt.as_object().at("revision_id").as_string() == rev_hex_encode(rev_b),
              "receipt by request_id survives store restart");

        // Delimiter collision regression: (bob, "delim", "abc") vs (bob, "delima", "bc") MUST NOT collide!
        RevJson::Object cas_d1;
        cas_d1["revision_id"] = rev_hex_encode(rev_a);
        cas_d1["expected_generation"] = nullptr;
        auto r_d1 = reopened.cas_ref(repo_id, "bob", "delim", "abc", RevJson(cas_d1));
        RevJson::Object cas_d2;
        cas_d2["revision_id"] = rev_hex_encode(rev_b);
        cas_d2["expected_generation"] = nullptr;
        auto r_d2 = reopened.cas_ref(repo_id, "bob", "delima", "bc", RevJson(cas_d2));
        check(r_d1.http_status == 200 && r_d2.http_status == 200, "distinct refs created");
        auto rc_d1 = reopened.get_receipt_by_request(repo_id, "bob", "delim", "abc");
        auto rc_d2 = reopened.get_receipt_by_request(repo_id, "bob", "delima", "bc");
        check(rc_d1.as_object().at("revision_id").as_string() == rev_hex_encode(rev_a) &&
                  rc_d2.as_object().at("revision_id").as_string() == rev_hex_encode(rev_b),
              "receipt lookup keys use unambiguous delimiters without concatenation collision");

        // Crash recovery regression: plant an uncommitted WAL tx/ record for a new ref and reopen store.
        std::filesystem::create_directories(tdir);
        RevJson::Object rec_ref;
        rec_ref["name"] = "recovered-ref";
        rec_ref["revision_id"] = rev_hex_encode(rev_a);
        rec_ref["manifest_id"] = forkfs::String(64, 'a');
        rec_ref["generation"] = "1";
        rec_ref["updated_at"] = "2026-12-20T00:00:00Z";
        rec_ref["publisher"] = "bob";
        rec_ref["durability"] = "service-committed";
        RevJson::Object rec_rcpt;
        rec_rcpt["receipt_id"] = "rcpt_recovered_01";
        rec_rcpt["request_id"] = "ik-recovered-01";
        rec_rcpt["repository_id"] = repo_id;
        rec_rcpt["ref"] = "recovered-ref";
        rec_rcpt["revision_id"] = rev_hex_encode(rev_a);
        rec_rcpt["manifest_id"] = forkfs::String(64, 'a');
        rec_rcpt["inventory_root"] = forkfs::String(64, 'b');
        rec_rcpt["generation"] = "1";
        rec_rcpt["durability"] = "service-committed";
        rec_rcpt["committed_at"] = "2026-12-20T00:00:00Z";
        rec_rcpt["retention_expires_at"] = nullptr;
        RevJson::Object rec_log;
        rec_log["generation"] = "1";
        rec_log["action"] = "cas";
        rec_log["revision_id"] = rev_hex_encode(rev_a);
        rec_log["manifest_id"] = forkfs::String(64, 'a');
        rec_log["previous_revision_id"] = nullptr;
        rec_log["publisher"] = "bob";
        rec_log["timestamp"] = "2026-12-20T00:00:00Z";
        rec_log["receipt_id"] = "rcpt_recovered_01";
        RevJson::Object rec_resp;
        rec_resp["ref"] = RevJson(rec_ref);
        rec_resp["receipt"] = RevJson(rec_rcpt);
        rec_resp_str = rev_serialize_json(RevJson(std::move(rec_resp)));
        cas_req_body["revision_id"] = rev_hex_encode(rev_a);
        cas_req_body["expected_generation"] = nullptr;
        forkfs::String rec_req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(RevJson(cas_req_body))));

        RevJson::Object tx;
        tx["kind"] = "cas";
        tx["ref_name"] = "recovered-ref";
        tx["principal_id"] = "bob";
        tx["scope_key"] = "POST:/refs/recovered-ref:cas";
        tx["idempotency_key"] = "ik-recovered-01";
        tx["request_hash"] = rec_req_hash;
        tx["receipt_id"] = "rcpt_recovered_01";
        tx["ref"] = RevJson(std::move(rec_ref));
        tx["receipt"] = RevJson(std::move(rec_rcpt));
        tx["log_entry"] = RevJson(std::move(rec_log));
        tx["response_body"] = rec_resp_str;
        {
            std::ofstream out(tdir / "1_rcpt_recovered_01.json", std::ios::binary);
            forkfs::String s = rev_serialize_json(RevJson(std::move(tx)));
            out.write(s.data(), static_cast<std::streamsize>(s.size()));
        }
        // Plant a valid prior entry PLUS a torn/incomplete JSON tail in recovered-ref's reflog
        // to verify O(1) tail repair preserves valid prior history and strips only the torn tail!
        {
            auto rldir = cfg.data_dir / "repos" / std::string_view(repo_id) / "reflogs";
            std::filesystem::create_directories(rldir);
            forkfs::String hname = rev_hex_encode(rev_sha256("recovered-ref"));
            std::ofstream rlout(rldir / std::string_view(hname + ".jsonl"), std::ios::binary);
            forkfs::String prior =
                "{\"generation\":\"0\",\"action\":\"cas\",\"revision_id\":\"" + rev_hex_encode(rev_a) +
                "\",\"manifest_id\":\"" + forkfs::String(64, 'a') +
                "\",\"previous_revision_id\":null,\"publisher\":\"bob\","
                "\"timestamp\":\"2026-12-19T00:00:00Z\",\"receipt_id\":\"rcpt_prior_00\"}\n";
            forkfs::String torn = "{\"generation\":\"1\",\"torn_partial_entry";
            rlout.write(prior.data(), static_cast<std::streamsize>(prior.size()));
            rlout.write(torn.data(), static_cast<std::streamsize>(torn.size()));
        }
    }

    forkfs::String cur;
    {
        RevSvcStore recovered(cfg);
        check(!std::filesystem::exists(tdir / "1_rcpt_recovered_01.json"),
              "startup recovery cleaned up applied WAL tx file");
        auto rr = recovered.get_ref(repo_id, "recovered-ref", "");
        check(rr.as_object().at("generation").as_string() == "1", "recovered ref installed");
        auto rrcpt = recovered.get_receipt_by_request(repo_id, "bob", "recovered-ref", "ik-recovered-01");
        check(rrcpt.as_object().at("receipt_id").as_string() == "rcpt_recovered_01", "recovered receipt installed");
        auto replay = recovered.cas_ref(repo_id, "bob", "recovered-ref", "ik-recovered-01", RevJson(cas_req_body));
        check(forkfs::String(replay.body.begin(), replay.body.end()) == rec_resp_str,
              "recovered idempotency record replays original response instead of REF_CONFLICT");
        auto rlog = recovered.get_reflog(repo_id, "recovered-ref", "", "", "", 10);
        check(rlog.as_object().at("items").as_array().size() == 2 &&
                  rlog.as_object().at("items").as_array()[0].as_object().at("receipt_id").as_string() ==
                      "rcpt_recovered_01" &&
                  rlog.as_object().at("items").as_array()[1].as_object().at("receipt_id").as_string() ==
                      "rcpt_prior_00",
              "recovered reflog repaired torn tail while preserving prior valid entry");

        // Idempotent replay of a failed upload:commit MUST replay the original 422 INVALID_CLOSURE
        // instead of returning 409 UPLOAD_CLOSED!
        {
            Bytes missing_dummy(16, 0x99);
            ObjectId bad_rev = rev_canonical_object_id(missing_dummy);
            RevJson::Object ureq;
            ureq["revision_id"] = rev_hex_encode(bad_rev);
            auto uresp = recovered.create_upload(repo_id, "bob", "ik-u-fail-replay", RevJson(ureq));
            auto uj = rev_parse_json_strict(forkfs::String(uresp.body.begin(), uresp.body.end())).value.as_object();
            forkfs::String uid = uj.at("upload_id").as_string();

            auto c1 = recovered.commit_upload(repo_id, "bob", uid, "ik-c-fail-replay", RevJson(RevJson::Object{}));
            auto c2 = recovered.commit_upload(repo_id, "bob", uid, "ik-c-fail-replay", RevJson(RevJson::Object{}));
            check(c1.http_status == 422 && c2.http_status == 422 && c1.body == c2.body,
                  "failed upload:commit replays identical 422 status and error body for same Idempotency-Key");
            auto cj = rev_parse_json_strict(forkfs::String(c1.body.begin(), c1.body.end())).value.as_object();
            check(cj.at("error").as_object().at("code").as_string() == "MISSING_OBJECT" ||
                      cj.at("error").as_object().at("code").as_string() == "INVALID_CLOSURE",
                  "replayed failed commit preserves original validation error code");
        }

        // Renew upload & pin extend-only contract: renewing with a smaller lease/ttl MUST NOT shorten expires_at.
        {
            RevJson::Object ureq;
            ureq["lease_seconds"] = "900";
            // Create a fresh upload for an uncommitted revision_id so it stays open for renewal.
            Bytes raw_dummy(16, 0x42);
            ObjectId fake_rev = rev_canonical_object_id(raw_dummy);
            ureq["revision_id"] = rev_hex_encode(fake_rev);
            auto uresp = recovered.create_upload(repo_id, "bob", "ik-renew-upl", RevJson(ureq));
            auto uj = rev_parse_json_strict(forkfs::String(uresp.body.begin(), uresp.body.end())).value.as_object();
            forkfs::String uid = uj.at("upload_id").as_string();
            auto exp0 = parse_rfc3339_utc_seconds(uj.at("expires_at").as_string());
            check(exp0.has_value(), "upload initial expires_at parsed");

            RevJson::Object rreq;
            rreq["lease_seconds"] = "1";
            auto rj = recovered.renew_upload(repo_id, uid, RevJson(rreq)).as_object();
            auto exp1 = parse_rfc3339_utc_seconds(rj.at("expires_at").as_string());
            check(exp1.has_value() && *exp1 >= *exp0, "renew_upload with smaller lease_seconds preserves expires_at");

            RevJson::Object preq;
            preq["selectors"] = RevJson::Array{RevJson::Object{{"revision_id", rev_hex_encode(rev_a)}}};
            preq["ttl_seconds"] = "900";
            preq["reason"] = "mount_ro";
            auto presp = recovered.create_pin(repo_id, "bob", "ik-renew-pin", RevJson(preq));
            auto pj = rev_parse_json_strict(forkfs::String(presp.body.begin(), presp.body.end())).value.as_object();
            forkfs::String pid = pj.at("pin_id").as_string();
            auto pexp0 = parse_rfc3339_utc_seconds(pj.at("expires_at").as_string());
            check(pexp0.has_value(), "pin initial expires_at parsed");

            RevJson::Object prreq;
            prreq["ttl_seconds"] = "1";
            auto prj = recovered.renew_pin(repo_id, pid, RevJson(prreq)).as_object();
            auto pexp1 = parse_rfc3339_utc_seconds(prj.at("expires_at").as_string());
            check(pexp1.has_value() && *pexp1 >= *pexp0, "renew_pin with smaller ttl_seconds preserves expires_at");
        }

        // Ref pagination snapshot & expiry regression:
        // Create "pg/a" and "pg/c", list with limit=1, then create "pg/b" before page 2 -> page 2 must return "pg/c" (not "pg/b").
        {
            RevJson::Object c_a;
            c_a["revision_id"] = rev_hex_encode(rev_a);
            c_a["expected_generation"] = nullptr;
            (void)recovered.cas_ref(repo_id, "bob", "pg/a", "ik-pg-a", RevJson(c_a));
            RevJson::Object c_c;
            c_c["revision_id"] = rev_hex_encode(rev_a);
            c_c["expected_generation"] = nullptr;
            (void)recovered.cas_ref(repo_id, "bob", "pg/c", "ik-pg-c", RevJson(c_c));

            auto p1 = recovered.list_refs(repo_id, "pg/", "", 1).as_object();
            check(p1.at("refs").as_array().size() == 1 &&
                      p1.at("refs").as_array()[0].as_object().at("name").as_string() == "pg/a",
                  "page 1 returns pg/a");
            check(p1.at("next_cursor").is_string(), "page 1 emits opaque cursor");
            cur = p1.at("next_cursor").as_string();
            forkfs::String view_exp = p1.at("view_expires_at").as_string();

            // Create pg/b between pages.
            RevJson::Object c_b;
            c_b["revision_id"] = rev_hex_encode(rev_a);
            c_b["expected_generation"] = nullptr;
            (void)recovered.cas_ref(repo_id, "bob", "pg/b", "ik-pg-b", RevJson(c_b));

            auto p2 = recovered.list_refs(repo_id, "pg/", cur, 1).as_object();
            check(p2.at("refs").as_array().size() == 1 &&
                      p2.at("refs").as_array()[0].as_object().at("name").as_string() == "pg/c",
                  "page 2 uses fixed names snapshot and skips newly created pg/b");
            check(p2.at("next_cursor").is_null(), "page 2 ends snapshot pagination");
            check(p2.at("view_expires_at").as_string() == view_exp, "page 2 preserves snapshot view_expires_at");
        }
    }

    // After restart (new RevSvcStore instance), old cursor must fail with 410 REF_VIEW_EXPIRED.
    {
        RevSvcStore restarted(cfg);
        bool got_expired_restart = false;
        try {
            (void)restarted.list_refs(repo_id, "pg/", cur, 1);
        } catch (const ApiError& e) {
            got_expired_restart = (e.http_status == 410 && e.code == "REF_VIEW_EXPIRED");
        }
        check(got_expired_restart, "cursor from before restart returns 410 REF_VIEW_EXPIRED");
    }

    // Expired TTL cursor returns 410 REF_VIEW_EXPIRED.
    {
        StoreConfig short_cfg = cfg;
        short_cfg.ref_view_ttl_seconds = 0;
        RevSvcStore short_store(short_cfg);
        auto sp1 = short_store.list_refs(repo_id, "pg/", "", 1).as_object();
        check(sp1.at("next_cursor").is_string(), "short-ttl page 1 emits cursor");
        bool got_expired_ttl = false;
        try {
            (void)short_store.list_refs(repo_id, "pg/", sp1.at("next_cursor").as_string(), 1);
        } catch (const ApiError& e) {
            got_expired_ttl = (e.http_status == 410 && e.code == "REF_VIEW_EXPIRED");
        }
        check(got_expired_ttl, "expired ref view cursor returns 410 REF_VIEW_EXPIRED");
    }

    // Bounded scope cache eviction + reload regression (max_scope_cache_revisions = 1):
    {
        StoreConfig tiny_cfg = cfg;
        tiny_cfg.max_scope_cache_revisions = 1;
        RevSvcStore tiny_store(tiny_cfg);
        auto fetch_ok = [&](const ObjectId& rev, const ObjectId& obj) {
            RevJson::Object bg;
            bg["scope"] = RevJson::Object{{"revision_id", rev_hex_encode(rev)}};
            bg["object_ids"] = RevJson::Array{rev_hex_encode(obj)};
            return tiny_store.batch_get_objects(repo_id, RevJson(std::move(bg)));
        };
        check(!fetch_ok(rev_a, rev_a).empty(), "load rev_a into 1-slot scope cache");
        check(!fetch_ok(rev_b, unique_to_b).empty(), "load rev_b evicting rev_a from 1-slot scope cache");
        check(!fetch_ok(rev_a, rev_a).empty(), "evicted rev_a cleanly reloaded from persisted inventory");
        bool still_isolated = false;
        try {
            (void)fetch_ok(rev_a, unique_to_b);
        } catch (const ApiError& e) {
            still_isolated = (e.http_status == 403 && e.code == "OBJECT_NOT_IN_SCOPE");
        }
        check(still_isolated, "reloaded rev_a scope still enforces 403 OBJECT_NOT_IN_SCOPE");

        // Case-insensitive filesystem safety: distinct-case refs ("caseRef" vs "CaseRef") MUST stay isolated!
        {
            RevJson::Object cas_lo;
            cas_lo["revision_id"] = rev_hex_encode(rev_a);
            cas_lo["expected_generation"] = nullptr;
            auto r_lo = tiny_store.cas_ref(repo_id, "bob", "caseRef", "ik-case-lo", RevJson(cas_lo));
            RevJson::Object cas_hi;
            cas_hi["revision_id"] = rev_hex_encode(rev_b);
            cas_hi["expected_generation"] = nullptr;
            auto r_hi = tiny_store.cas_ref(repo_id, "bob", "CaseRef", "ik-case-hi", RevJson(cas_hi));
            check(r_lo.http_status == 200 && r_hi.http_status == 200,
                  "distinct-case ref names create independently on case-insensitive volumes");
            check(tiny_store.get_ref(repo_id, "caseRef", "").as_object().at("revision_id").as_string() ==
                      rev_hex_encode(rev_a) &&
                      tiny_store.get_ref(repo_id, "CaseRef", "").as_object().at("revision_id").as_string() ==
                          rev_hex_encode(rev_b),
                  "distinct-case ref heads do not overwrite each other");
            check(tiny_store.get_reflog(repo_id, "caseRef", "", "", "", 10).as_object().at("items").as_array().size() == 1 &&
                      tiny_store.get_reflog(repo_id, "CaseRef", "", "", "", 10).as_object().at("items").as_array().size() == 1,
                  "distinct-case reflogs stay separate");
        }

        // Pending WAL fencing regression: obstruct reflog creation so first create-only CAS fails after writing WAL,
        // clear obstruction, then verify a second create-only CAS sees generation 1 (409 REF_CONFLICT) instead of
        // producing two generation-1 commits, while replaying the first CAS returns its original 200 response!
        {
            auto rldir = cfg.data_dir / "repos" / std::string_view(repo_id) / "reflogs";
            std::filesystem::create_directories(rldir);
            auto obstructed = rldir / std::string_view(rev_hex_encode(rev_sha256("fenced-ref")) + ".jsonl");
            std::filesystem::create_directory(obstructed); // directory at reflog file path forces open() EISDIR

            RevJson::Object cas_f1;
            cas_f1["revision_id"] = rev_hex_encode(rev_a);
            cas_f1["expected_generation"] = nullptr;
            bool first_failed = false;
            try {
                (void)tiny_store.cas_ref(repo_id, "bob", "fenced-ref", "ik-fence-1", RevJson(cas_f1));
            } catch (const ApiError&) {
                first_failed = true;
            }
            check(first_failed, "obstructed reflog caused apply_cas_tx failure leaving pending WAL");

            // While obstruction persists, a second CAS MUST also be fenced (cannot bypass pending WAL).
            RevJson::Object cas_f2;
            cas_f2["revision_id"] = rev_hex_encode(rev_b);
            cas_f2["expected_generation"] = nullptr;
            bool second_fenced = false;
            try {
                (void)tiny_store.cas_ref(repo_id, "bob", "fenced-ref", "ik-fence-2", RevJson(cas_f2));
            } catch (const ApiError& e) {
                second_fenced = (e.http_status == 500);
            }
            check(second_fenced, "second CAS fenced while pending WAL cannot be applied");

            // Remove obstruction: second create-only CAS now recovers first WAL tx first, then gets 409 REF_CONFLICT!
            std::filesystem::remove(obstructed);
            bool second_conflict = false;
            try {
                (void)tiny_store.cas_ref(repo_id, "bob", "fenced-ref", "ik-fence-2", RevJson(cas_f2));
            } catch (const ApiError& e) {
                second_conflict = (e.http_status == 409 && e.code == "REF_CONFLICT");
            }
            check(second_conflict, "pending WAL recovered before admitting second create-only CAS -> 409 REF_CONFLICT");

            // Replaying the first CAS succeeds idempotently and reflog has exactly one generation-1 entry!
            auto f1_replay = tiny_store.cas_ref(repo_id, "bob", "fenced-ref", "ik-fence-1", RevJson(cas_f1));
            check(f1_replay.http_status == 200, "first CAS replays 200 after inline WAL recovery");
            auto flog = tiny_store.get_reflog(repo_id, "fenced-ref", "", "", "", 10);
            check(flog.as_object().at("items").as_array().size() == 1,
                  "fenced-ref reflog has exactly one generation-1 entry");
        }

        // Atomic pin_create & upload_create WAL recovery regression: obstructing idempotency write
        // after resource creation MUST fence retries (no duplicate pin/upload created) and replay
        // the exact same pin_id / upload_id once the obstruction clears!
        {
            auto tuple_idemp_path = [&](const forkfs::String& principal,
                                        const forkfs::String& scope,
                                        const forkfs::String& ikey) {
                forkfs::String k = forkfs::to_string(principal.size()) + ":" + principal + "|" +
                                forkfs::to_string(scope.size()) + ":" + scope + "|" +
                                forkfs::to_string(ikey.size()) + ":" + ikey;
                forkfs::String h = rev_hex_encode(rev_sha256(k));
                return cfg.data_dir / "repos" / std::string_view(repo_id) / "idempotency" / std::string_view(h.substr(0, 2)) / std::string_view(h + ".json");
            };
            auto count_json_files = [](const std::filesystem::path& dir) {
                size_t n = 0;
                std::error_code ec;
                if (std::filesystem::exists(dir, ec)) {
                    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
                        if (e.is_regular_file() && e.path().extension() == ".json") ++n;
                    }
                }
                return n;
            };

            // (1) create_pin atomic WAL recovery
            auto pins_dir = cfg.data_dir / "repos" / std::string_view(repo_id) / "pins";
            size_t pins_before = count_json_files(pins_dir);
            auto pin_idemp = tuple_idemp_path("bob", "POST:/pins", "ik-atomic-pin");
            std::filesystem::create_directories(pin_idemp.parent_path());
            std::filesystem::create_directory(pin_idemp); // obstruct rename into idempotency path

            RevJson::Object pin_req;
            pin_req["selectors"] = RevJson::Array{RevJson::Object{{"revision_id", rev_hex_encode(rev_a)}}};
            pin_req["ttl_seconds"] = "600";
            pin_req["reason"] = "mount_ro";

            bool pin_first_failed = false;
            try {
                (void)tiny_store.create_pin(repo_id, "bob", "ik-atomic-pin", RevJson(pin_req));
            } catch (const ApiError&) {
                pin_first_failed = true;
            }
            check(pin_first_failed, "obstructed idempotency caused create_pin apply failure leaving pending WAL");
            check(count_json_files(pins_dir) == pins_before + 1, "first create_pin persisted exactly one pin");

            // Retry while obstructed MUST be fenced and MUST NOT create a second pin!
            bool pin_retry_fenced = false;
            try {
                (void)tiny_store.create_pin(repo_id, "bob", "ik-atomic-pin", RevJson(pin_req));
            } catch (const ApiError& e) {
                pin_retry_fenced = (e.http_status == 500);
            }
            check(pin_retry_fenced, "create_pin retry fenced while pending WAL cannot be applied");
            check(count_json_files(pins_dir) == pins_before + 1, "obstructed create_pin retry did not duplicate pin");

            // Remove obstruction: retry recovers pending WAL and replays the original pin_id with 0 duplicates!
            std::filesystem::remove(pin_idemp);
            auto pin_replay = tiny_store.create_pin(repo_id, "bob", "ik-atomic-pin", RevJson(pin_req));
            check(pin_replay.http_status == 201, "create_pin retry succeeds via WAL recovery");
            check(count_json_files(pins_dir) == pins_before + 1, "create_pin recovery left zero duplicate pins");
            auto pin_replay2 = tiny_store.create_pin(repo_id, "bob", "ik-atomic-pin", RevJson(pin_req));
            auto p1_id = rev_parse_json_strict(forkfs::String(pin_replay.body.begin(), pin_replay.body.end()))
                             .value.as_object().at("pin_id").as_string();
            auto p2_id = rev_parse_json_strict(forkfs::String(pin_replay2.body.begin(), pin_replay2.body.end()))
                             .value.as_object().at("pin_id").as_string();
            check(p1_id == p2_id, "subsequent create_pin replay returns identical pin_id");

            // (2) create_upload atomic WAL recovery
            auto uploads_dir = cfg.data_dir / "repos" / std::string_view(repo_id) / "uploads";
            size_t uploads_before = count_json_files(uploads_dir);
            auto upl_idemp = tuple_idemp_path("bob", "POST:/uploads", "ik-atomic-upl");
            std::filesystem::create_directories(upl_idemp.parent_path());
            std::filesystem::create_directory(upl_idemp);

            RevJson::Object upl_req;
            upl_req["revision_id"] = rev_hex_encode(rev_a);

            bool upl_first_failed = false;
            try {
                (void)tiny_store.create_upload(repo_id, "bob", "ik-atomic-upl", RevJson(upl_req));
            } catch (const ApiError&) {
                upl_first_failed = true;
            }
            check(upl_first_failed, "obstructed idempotency caused create_upload apply failure leaving pending WAL");
            check(count_json_files(uploads_dir) == uploads_before + 1,
                  "first create_upload persisted exactly one upload");

            bool upl_retry_fenced = false;
            try {
                (void)tiny_store.create_upload(repo_id, "bob", "ik-atomic-upl", RevJson(upl_req));
            } catch (const ApiError& e) {
                upl_retry_fenced = (e.http_status == 500);
            }
            check(upl_retry_fenced, "create_upload retry fenced while pending WAL cannot be applied");
            check(count_json_files(uploads_dir) == uploads_before + 1,
                  "obstructed create_upload retry did not duplicate upload");

            std::filesystem::remove(upl_idemp);
            auto upl_replay = tiny_store.create_upload(repo_id, "bob", "ik-atomic-upl", RevJson(upl_req));
            check(upl_replay.http_status == 201, "create_upload retry succeeds via WAL recovery");
            check(count_json_files(uploads_dir) == uploads_before + 1,
                  "create_upload recovery left zero duplicate uploads");
            auto upl_replay2 = tiny_store.create_upload(repo_id, "bob", "ik-atomic-upl", RevJson(upl_req));
            auto u1_id = rev_parse_json_strict(forkfs::String(upl_replay.body.begin(), upl_replay.body.end()))
                             .value.as_object().at("upload_id").as_string();
            auto u2_id = rev_parse_json_strict(forkfs::String(upl_replay2.body.begin(), upl_replay2.body.end()))
                             .value.as_object().at("upload_id").as_string();
            check(u1_id == u2_id, "subsequent create_upload replay returns identical upload_id");

            // (3) WAL removal failure fencing regression: if removing a recovered WAL file fails,
            // writes MUST remain fenced (has_pending_tx stays true) until removal succeeds!
            if (::geteuid() != 0) {
                auto rldir = cfg.data_dir / "repos" / std::string_view(repo_id) / "reflogs";
                std::filesystem::create_directories(rldir);
                auto ob_rl = rldir / std::string_view(rev_hex_encode(rev_sha256("wal-rm-ref")) + ".jsonl");
                std::filesystem::create_directory(ob_rl);

                RevJson::Object cas_g1;
                cas_g1["revision_id"] = rev_hex_encode(rev_a);
                cas_g1["expected_generation"] = nullptr;
                bool g1_apply_failed = false;
                try {
                    (void)tiny_store.cas_ref(repo_id, "bob", "wal-rm-ref", "ik-walrm-1", RevJson(cas_g1));
                } catch (const ApiError&) {
                    g1_apply_failed = true;
                }
                check(g1_apply_failed, "setup pending WAL file for removal-failure fencing test");
                std::filesystem::remove(ob_rl);

                auto txdir = cfg.data_dir / "repos" / std::string_view(repo_id) / "tx";
                struct RestorePerms {
                    std::filesystem::path p;
                    ~RestorePerms() {
                        std::error_code ec;
                        std::filesystem::permissions(p, std::filesystem::perms::owner_all,
                                                     std::filesystem::perm_options::replace, ec);
                    }
                } restore_guard{txdir};
                // Make tx/ read-only so apply_cas_tx succeeds during recovery, but remove(tfile) fails with EACCES!
                std::filesystem::permissions(
                    txdir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
                    std::filesystem::perm_options::replace);

                RevJson::Object cas_g2;
                cas_g2["revision_id"] = rev_hex_encode(rev_b);
                cas_g2["expected_generation"] = "1";
                bool g2_fenced_rm = false;
                try {
                    (void)tiny_store.cas_ref(repo_id, "bob", "wal-rm-ref", "ik-walrm-2", RevJson(cas_g2));
                } catch (const ApiError& e) {
                    g2_fenced_rm = (e.http_status == 500);
                }
                check(g2_fenced_rm, "WAL removal failure keeps writes fenced");

                // A second attempt while tx/ is still read-only MUST remain fenced (must not commit gen 2!).
                bool g2_still_fenced = false;
                try {
                    (void)tiny_store.cas_ref(repo_id, "bob", "wal-rm-ref", "ik-walrm-2", RevJson(cas_g2));
                } catch (const ApiError& e) {
                    g2_still_fenced = (e.http_status == 500);
                }
                check(g2_still_fenced, "subsequent CAS remains fenced while WAL removal still fails");
                check(tiny_store.get_ref(repo_id, "wal-rm-ref", "").as_object().at("generation").as_string() == "1",
                      "gen 2 did not commit while gen 1 WAL file could not be removed");

                // Restore tx/ permissions: gen 2 now completes WAL cleanup first, then commits gen 2 cleanly!
                std::filesystem::permissions(txdir, std::filesystem::perms::owner_all,
                                             std::filesystem::perm_options::replace);
                auto g2_ok = tiny_store.cas_ref(repo_id, "bob", "wal-rm-ref", "ik-walrm-2", RevJson(cas_g2));
                check(g2_ok.http_status == 200, "gen 2 succeeds once WAL file removal succeeds");
                check(count_json_files(txdir) == 0, "tx/ directory empty after successful WAL cleanup");
                auto rlog_items = tiny_store.get_reflog(repo_id, "wal-rm-ref", "", "", "", 10)
                                      .as_object().at("items").as_array();
                check(rlog_items.size() == 2 &&
                          rlog_items[0].as_object().at("generation").as_string() == "2" &&
                          rlog_items[1].as_object().at("generation").as_string() == "1",
                      "wal-rm-ref reflog has strictly [2, 1] with no duplicate gen 1");
            }

            // (4) Terminal upload staging reclamation regression: failed and expired uploads MUST
            // reclaim their .staged payload directories while keeping metadata and idempotency intact!
            {
                Bytes orphan_blob(64, 0x5a);
                ObjectId orphan_oid = rev_canonical_object_id(orphan_blob);
                ObjectId missing_rev_id = rev_sha256("nonexistent-rev-for-stage-reclaim");
                auto repo_bytes_opt = rev_hex_decode_16(repo_id);
                check(repo_bytes_opt.has_value(), "valid repo_id hex");

                // (4a) Failed closure validation reclaims staged payloads immediately
                RevJson::Object fail_upl_req;
                fail_upl_req["revision_id"] = rev_hex_encode(missing_rev_id);
                auto fail_upl_resp = tiny_store.create_upload(repo_id, "bob", "ik-stage-fail-upl", RevJson(fail_upl_req));
                forkfs::String fail_uid =
                    rev_parse_json_strict(forkfs::String(fail_upl_resp.body.begin(), fail_upl_resp.body.end()))
                        .value.as_object().at("upload_id").as_string();
                ObjectId fail_ctx = rev_pack_context_hash(*repo_bytes_opt, "upload", fail_uid);
                Bytes fail_pack = rev_encode_pack(fail_ctx, {{orphan_oid, orphan_blob}});
                (void)tiny_store.upload_pack(repo_id, "bob", fail_uid, "ik-stage-fail-pack", fail_pack);
                auto fail_stage_dir = cfg.data_dir / "repos" / std::string_view(repo_id) / "uploads" / std::string_view(fail_uid + ".staged");
                check(std::filesystem::exists(fail_stage_dir / std::string_view(rev_hex_encode(orphan_oid))),
                      "staged object exists prior to failed commit");

                auto fail_commit =
                    tiny_store.commit_upload(repo_id, "bob", fail_uid, "ik-stage-fail-commit", RevJson(RevJson::Object{}));
                check(fail_commit.http_status == 422, "invalid closure commit returns 422");
                check(!std::filesystem::exists(fail_stage_dir),
                      "failed commit immediately reclaimed staged directory");
                check(tiny_store.get_upload(repo_id, fail_uid).as_object().at("state").as_string() == "failed",
                      "failed upload metadata retained after staging cleanup");
                auto fail_commit_replay =
                    tiny_store.commit_upload(repo_id, "bob", fail_uid, "ik-stage-fail-commit", RevJson(RevJson::Object{}));
                check(fail_commit_replay.http_status == 422,
                      "failed commit idempotency replay preserved after staging cleanup");

                // (4b) Abandoned expired upload staging is reclaimed on sweep (during create_upload)
                RevJson::Object exp_upl_req;
                exp_upl_req["revision_id"] = rev_hex_encode(missing_rev_id);
                auto exp_upl_resp = tiny_store.create_upload(repo_id, "bob", "ik-stage-exp-upl", RevJson(exp_upl_req));
                forkfs::String exp_uid =
                    rev_parse_json_strict(forkfs::String(exp_upl_resp.body.begin(), exp_upl_resp.body.end()))
                        .value.as_object().at("upload_id").as_string();
                ObjectId exp_ctx = rev_pack_context_hash(*repo_bytes_opt, "upload", exp_uid);
                Bytes exp_pack = rev_encode_pack(exp_ctx, {{orphan_oid, orphan_blob}});
                (void)tiny_store.upload_pack(repo_id, "bob", exp_uid, "ik-stage-exp-pack", exp_pack);
                auto exp_stage_dir = cfg.data_dir / "repos" / std::string_view(repo_id) / "uploads" / std::string_view(exp_uid + ".staged");
                check(std::filesystem::exists(exp_stage_dir / std::string_view(rev_hex_encode(orphan_oid))),
                      "staged object exists prior to expiry");

                // Backdate expires_at in upload metadata to simulate lease expiration without waiting.
                auto exp_meta_path = cfg.data_dir / "repos" / std::string_view(repo_id) / "uploads" / std::string_view(exp_uid + ".json");
                std::string meta_raw;
                {
                    std::ifstream in(exp_meta_path);
                    meta_raw.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                auto mp = rev_parse_json_strict(meta_raw);
                check(mp.ok && mp.value.is_object(), "parsed upload metadata for expiry test");
                auto mo = mp.value.as_object();
                mo["expires_at"] = "2020-01-01T00:00:00Z";
                {
                    std::ofstream out(exp_meta_path, std::ios::trunc);
                    out << rev_serialize_json(RevJson(std::move(mo)));
                }

                // Creating an unrelated upload sweeps abandoned expired staging directories!
                (void)tiny_store.create_upload(repo_id, "bob", "ik-stage-sweep-trigger", RevJson(exp_upl_req));
                check(!std::filesystem::exists(exp_stage_dir),
                      "abandoned expired upload staging reclaimed during sweep");
                check(tiny_store.get_upload(repo_id, exp_uid).as_object().at("state").as_string() == "expired",
                      "swept expired upload metadata retained with expired state");
            }
        }
    }

    // Oversized revision (> max_scope_cache_entries) MUST still serve inventory nodes via the
    // separate lightweight inv_node_cache and retain the single active oversized object scope!
    {
        StoreConfig tiny_entries = cfg;
        tiny_entries.max_scope_cache_revisions = 4;
        tiny_entries.max_scope_cache_entries = 1; // smaller than rev_b's closure
        RevSvcStore ov_store(tiny_entries);
        auto m_b = ov_store.get_revision_meta(repo_id, rev_hex_encode(rev_b)).as_object();
        forkfs::String root_hex = m_b.at("inventory_root").as_string();
        auto inv_bytes = ov_store.get_inventory_node(repo_id, rev_hex_encode(rev_b), root_hex);
        check(!inv_bytes.empty(), "get_inventory_node succeeds via lightweight inv_node_cache when entries exceed budget");
        RevJson::Object bg;
        bg["scope"] = RevJson::Object{{"revision_id", rev_hex_encode(rev_b)}};
        bg["object_ids"] = RevJson::Array{rev_hex_encode(unique_to_b)};
        check(!ov_store.batch_get_objects(repo_id, RevJson(std::move(bg))).empty(),
              "batch_get_objects succeeds for single active oversized revision");
    }
}

RevJson wait_storage_op(RevSvcStore& store, const forkfs::String& op_id) {
    for (int i = 0; i < 400; ++i) {
        RevJson op = store.get_storage_operation(op_id);
        forkfs::String st = op.as_object().at("state").as_string();
        if (st == "succeeded" || st == "failed") return op;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(false, "timed out waiting for storage operation");
    return RevJson{};
}

void test_cloud_storage_attach_remount_fencing_and_verify(const std::filesystem::path& tmp) {
    const forkfs::String repo_id = "fedcba9876543210fedcba9876543210";
    auto repo_bytes = *rev_hex_decode_16(repo_id);

    // Prepare two valid local revisions (v1 and v2) to publish through cloud-backed revsvc.
    auto src_dir = tmp / "cloud_src";
    Container::create(src_dir.string());
    ObjectId rev1_id{}, rev2_id{};
    std::map<ObjectId, Bytes> objs1, objs2;
    {
        Container c(src_dir.string());
        Namespace ns(c);
        ns.initialize();
        ns.write("/readme.txt", to_bytes("cloud-v1-payload"));
        rev1_id = *rev_hex_decode_32(ns.snapshot("v1"));

        ns.write("/readme.txt", to_bytes("cloud-v2-payload-after-takeover"));
        rev2_id = *rev_hex_decode_32(ns.snapshot("v2"));

        LocalRevisionProvider local(c);
        auto fill_objs = [&](const ObjectId& r, std::map<ObjectId, Bytes>& dst) {
            auto sum = local.collect_closure(r);
            std::vector<ObjectId> ids;
            for (const auto& [oid, _] : sum.objects) ids.push_back(oid);
            for (const auto& rec : local.read_objects_batch(ids)) {
                dst[rec.object_id] = rec.payload;
            }
        };
        fill_objs(rev1_id, objs1);
        fill_objs(rev2_id, objs2);
    }

    auto cloud_bucket = tmp / "cloud_bucket";
    std::filesystem::create_directories(cloud_bucket);
    const forkfs::String expected_bid = "89abcdef0123456789abcdef01234567";
    const forkfs::String kms_fp = rev_hex_encode(rev_sha256("test.kms.key.v1"));
    const forkfs::String wrong_kms_fp = rev_hex_encode(rev_sha256("test.kms.key.wrong"));

    BackendProfile primary_prof{"cloud-primary", "object-storage", cloud_bucket, kms_fp, false};
    BackendProfile rotated_prof{"cloud-primary-rotated", "object-storage", cloud_bucket, kms_fp, false};
    BackendProfile wrong_kms_prof{"cloud-wrong-kms", "object-storage", cloud_bucket, wrong_kms_fp, false};

    auto publish_to_store = [&](RevSvcStore& s, const ObjectId& rid, const std::map<ObjectId, Bytes>& objs,
                                const forkfs::String& ref_name, std::optional<uint64_t> exp_gen,
                                const forkfs::String& ikey_prefix) -> RevJson {
        RevJson::Object ureq;
        ureq["revision_id"] = rev_hex_encode(rid);
        auto uresp = s.create_upload(repo_id, "bob", ikey_prefix + "-upl", RevJson(std::move(ureq)));
        check(uresp.http_status == 201, "cloud create_upload 201");
        forkfs::String uid = rev_parse_json_strict(forkfs::String(uresp.body.begin(), uresp.body.end()))
                                 .value.as_object().at("upload_id").as_string();
        std::vector<RevPackRecord> recs;
        for (const auto& [oid, raw] : objs) recs.push_back({oid, raw});
        ObjectId ctx = rev_pack_context_hash(repo_bytes, "upload", uid);
        auto presp = s.upload_pack(repo_id, "bob", uid, ikey_prefix + "-pack", rev_encode_pack(ctx, recs));
        check(presp.http_status == 200, "cloud upload_pack 200");
        auto cresp = s.commit_upload(repo_id, "bob", uid, ikey_prefix + "-commit", RevJson(RevJson::Object{}));
        check(cresp.http_status == 200, "cloud commit_upload 200");

        RevJson::Object creq;
        creq["revision_id"] = rev_hex_encode(rid);
        if (exp_gen) creq["expected_generation"] = forkfs::to_string(*exp_gen);
        else creq["expected_generation"] = nullptr;
        auto cas_resp = s.cas_ref(repo_id, "bob", ref_name, ikey_prefix + "-cas", RevJson(std::move(creq)));
        check(cas_resp.http_status == 200, "cloud cas_ref 200");
        return rev_parse_json_strict(forkfs::String(cas_resp.body.begin(), cas_resp.body.end())).value;
    };

    // 1. Instance A starts detached -> data plane returns 503 STORAGE_DETACHED (never 404).
    StoreConfig cfg_a;
    cfg_a.data_dir = tmp / "inst_a";
    cfg_a.start_detached = true;
    cfg_a.instance_id = "inst-a";
    cfg_a.backend_profiles[primary_prof.name] = primary_prof;
    cfg_a.backend_profiles[wrong_kms_prof.name] = wrong_kms_prof;
    RevSvcStore store_a(cfg_a);

    auto st0 = store_a.get_storage_status().as_object();
    check(st0.at("state").as_string() == "detached", "detached startup reports state=detached");
    check(st0.at("mount_generation").as_string() == "0", "detached mount_generation is 0");
    bool got_detached = false;
    try {
        (void)store_a.get_ref(repo_id, "main", "");
    } catch (const ApiError& e) {
        got_detached = (e.http_status == 503 && e.code == "STORAGE_DETACHED" && e.retryable);
    }
    check(got_detached, "detached data-plane returns 503 STORAGE_DETACHED (never 404)");

    // Attaching an uninitialized empty bucket MUST be rejected (no silent init).
    bool got_uninit_err = false;
    try {
        RevJson::Object areq;
        areq["backend_profile"] = "cloud-primary";
        areq["mode"] = "read_write";
        areq["fencing_mode"] = "fail_if_active";
        (void)store_a.admin_storage_attach("root", "ik-attach-uninit", RevJson(std::move(areq)));
    } catch (const ApiError& e) {
        got_uninit_err = (e.http_status == 409 && e.code == "BACKEND_MISMATCH");
    }
    check(got_uninit_err, "attach refuses silent initialization of empty cloud bucket");

    // 2. Explicitly initialize backend, verify double-init rejection, wrong backend_id & KMS mismatch.
    {
        FileCloudBackend be(primary_prof);
        auto m = be.initialize_empty(expected_bid, kms_fp);
        check(m.backend_id == expected_bid && m.format_version == "FFCBS001", "backend initialized with FFCBS001");
        bool double_init_rejected = false;
        try {
            (void)be.initialize_empty(expected_bid, kms_fp);
        } catch (const ApiError& e) {
            double_init_rejected = (e.http_status == 409 && e.code == "BACKEND_MISMATCH");
        }
        check(double_init_rejected, "re-initializing non-empty backend rejected");
    }

    bool got_bid_mismatch = false;
    try {
        RevJson::Object areq;
        areq["backend_profile"] = "cloud-primary";
        areq["expected_backend_id"] = "00000000000000000000000000000000";
        areq["mode"] = "read_write";
        areq["fencing_mode"] = "fail_if_active";
        (void)store_a.admin_storage_attach("root", "ik-attach-bad-bid", RevJson(std::move(areq)));
    } catch (const ApiError& e) {
        got_bid_mismatch = (e.http_status == 409 && e.code == "BACKEND_MISMATCH");
    }
    check(got_bid_mismatch, "expected_backend_id mismatch rejected with 409 BACKEND_MISMATCH");

    bool got_kms_mismatch = false;
    try {
        RevJson::Object areq;
        areq["backend_profile"] = "cloud-wrong-kms";
        areq["expected_backend_id"] = expected_bid;
        areq["mode"] = "read_write";
        areq["fencing_mode"] = "fail_if_active";
        (void)store_a.admin_storage_attach("root", "ik-attach-bad-kms", RevJson(std::move(areq)));
    } catch (const ApiError& e) {
        got_kms_mismatch = (e.http_status == 409 && e.code == "BACKEND_MISMATCH");
    }
    check(got_kms_mismatch, "kms_key_fingerprint mismatch rejected with 409 BACKEND_MISMATCH");

    // 3. Attach Instance A cleanly + verify idempotency replay & conflict.
    RevJson::Object attach_a;
    attach_a["backend_profile"] = "cloud-primary";
    attach_a["expected_backend_id"] = expected_bid;
    attach_a["mode"] = "read_write";
    attach_a["fencing_mode"] = "fail_if_active";
    attach_a["recovery_pin_grace_seconds"] = "900";
    attach_a["verify_level"] = "catalog_only";
    auto ar_a = store_a.admin_storage_attach("root", "ik-attach-a1", RevJson(attach_a));
    check(ar_a.http_status == 202, "attach returns 202 Accepted");
    forkfs::String op_a = rev_parse_json_strict(forkfs::String(ar_a.body.begin(), ar_a.body.end()))
                              .value.as_object().at("operation_id").as_string();
    auto op_a_done = wait_storage_op(store_a, op_a);
    check(op_a_done.as_object().at("state").as_string() == "succeeded", "attach A succeeded");
    check(store_a.is_in_gc_grace_window(), "GC grace window active after attach");

    // Idempotent replay returns same op_id; differing body returns 409 IDEMPOTENCY_CONFLICT.
    auto ar_a_replay = store_a.admin_storage_attach("root", "ik-attach-a1", RevJson(attach_a));
    check(ar_a_replay.body == ar_a.body, "attach idempotency replay returns identical response");
    bool got_idemp_conflict = false;
    try {
        RevJson::Object diff = attach_a;
        diff["recovery_pin_grace_seconds"] = "600";
        (void)store_a.admin_storage_attach("root", "ik-attach-a1", RevJson(std::move(diff)));
    } catch (const ApiError& e) {
        got_idemp_conflict = (e.http_status == 409 && e.code == "IDEMPOTENCY_CONFLICT");
    }
    check(got_idemp_conflict, "attach idempotency conflict returns 409");

    // Publish rev1 to Instance A (persisted to cloud journal + objects + inventory + revisions).
    RevJson cas1 = publish_to_store(store_a, rev1_id, objs1, "main", std::nullopt, "ik-pub1");
    forkfs::String rcpt1_id = cas1.as_object().at("receipt").as_object().at("receipt_id").as_string();
    check(cas1.as_object().at("ref").as_object().at("generation").as_string() == "1", "rev1 published at gen 1");

    // 4. Cold-start Instance B on completely empty local data_dir!
    StoreConfig cfg_b;
    cfg_b.data_dir = tmp / "inst_b_empty";
    cfg_b.start_detached = true;
    cfg_b.instance_id = "inst-b";
    cfg_b.remount_delay_ms = 250;
    cfg_b.backend_profiles[primary_prof.name] = primary_prof;
    cfg_b.backend_profiles[rotated_prof.name] = rotated_prof;
    RevSvcStore store_b(cfg_b);

    // fail_if_active MUST fail with 409 STORAGE_FENCED while Instance A holds active lease!
    bool got_fenced_attach = false;
    try {
        RevJson::Object b_fail = attach_a;
        b_fail["fencing_mode"] = "fail_if_active";
        (void)store_b.admin_storage_attach("root", "ik-b-fail-active", RevJson(std::move(b_fail)));
    } catch (const ApiError& e) {
        got_fenced_attach = (e.http_status == 409 && e.code == "STORAGE_FENCED");
    }
    check(got_fenced_attach, "fail_if_active rejects second active writer with 409 STORAGE_FENCED");

    // Read-only attach succeeds WITHOUT advancing incarnation_epoch!
    {
        RevJson::Object b_ro;
        b_ro["backend_profile"] = "cloud-primary";
        b_ro["expected_backend_id"] = expected_bid;
        b_ro["mode"] = "read_only";
        auto ro_resp = store_b.admin_storage_attach("root", "ik-b-ro", RevJson(std::move(b_ro)));
        check(ro_resp.http_status == 202, "read_only attach returns 202");
        forkfs::String ro_op = rev_parse_json_strict(forkfs::String(ro_resp.body.begin(), ro_resp.body.end()))
                                   .value.as_object().at("operation_id").as_string();
        auto ro_done = wait_storage_op(store_b, ro_op);
        check(ro_done.as_object().at("state").as_string() == "succeeded", "read_only attach succeeded");
        check(ro_done.as_object().at("incarnation_epoch").as_string() == "1",
              "read_only attach does not bump incarnation_epoch");
        check(store_b.get_ref(repo_id, "main", "").as_object().at("revision_id").as_string() == rev_hex_encode(rev1_id),
              "cold-start read_only instance recovered main ref");
        check(store_b.get_receipt_by_id(repo_id, rcpt1_id).as_object().at("receipt_id").as_string() == rcpt1_id,
              "cold-start read_only instance recovered receipt");

        // Detach B cleanly from read_only so we can test takeover attach.
        auto det_b = store_b.admin_storage_detach("root", "ik-b-det-ro", RevJson(RevJson::Object{}));
        check(det_b.http_status == 200, "detach read_only succeeds");
    }

    // Takeover attach on Instance B advances incarnation_epoch -> 2 and recovers full state!
    {
        RevJson::Object b_take = attach_a;
        b_take["fencing_mode"] = "takeover";
        auto take_resp = store_b.admin_storage_attach("root", "ik-b-takeover", RevJson(std::move(b_take)));
        check(take_resp.http_status == 202, "takeover attach returns 202");
        forkfs::String take_op = rev_parse_json_strict(forkfs::String(take_resp.body.begin(), take_resp.body.end()))
                                     .value.as_object().at("operation_id").as_string();
        auto take_done = wait_storage_op(store_b, take_op);
        check(take_done.as_object().at("state").as_string() == "succeeded", "takeover attach succeeded");
        check(take_done.as_object().at("incarnation_epoch").as_string() == "2",
              "takeover bumped incarnation_epoch to 2");

        // Verify idempotency tombstone & receipt replay survived cold-start attach!
        RevJson::Object replay_cas;
        replay_cas["revision_id"] = rev_hex_encode(rev1_id);
        replay_cas["expected_generation"] = nullptr;
        auto replay_resp = store_b.cas_ref(repo_id, "bob", "main", "ik-pub1-cas", RevJson(std::move(replay_cas)));
        check(replay_resp.http_status == 200, "idempotent CAS replay works on cold-started instance");
        auto replay_j = rev_parse_json_strict(forkfs::String(replay_resp.body.begin(), replay_resp.body.end())).value;
        check(replay_j.as_object().at("receipt").as_object().at("receipt_id").as_string() == rcpt1_id,
              "idempotent CAS replay returned identical receipt_id after cold-start attach");
        check(store_b.get_ref(repo_id, "main", "").as_object().at("generation").as_string() == "1",
              "generation did not double-increment on replay");

        // Verify full closure objects are readable via cloud fallback!
        RevJson::Object bg;
        bg["scope"] = RevJson::Object{{"revision_id", rev_hex_encode(rev1_id)}};
        bg["object_ids"] = RevJson::Array{rev_hex_encode(rev1_id)};
        Bytes pack = store_b.batch_get_objects(repo_id, RevJson(std::move(bg)));
        check(!pack.empty(), "cold-started instance fetched object closure from cloud");
    }

    // 5. Split-brain fencing: stale Instance A attempts write -> rejected 409 STORAGE_FENCED & enters degraded!
    {
        bool fenced_old_writer = false;
        try {
            (void)publish_to_store(store_a, rev2_id, objs2, "main", 1, "ik-stale-a");
        } catch (const ApiError& e) {
            fenced_old_writer = (e.http_status == 409 && e.code == "STORAGE_FENCED");
        }
        check(fenced_old_writer, "stale instance A fenced with 409 STORAGE_FENCED after takeover");
        check(store_a.storage_state() == StorageState::Degraded,
              "fenced instance A immediately entered degraded state");
        check(store_b.get_ref(repo_id, "main", "").as_object().at("generation").as_string() == "1",
              "cloud main ref remained untouched at generation 1");

        // Graceful detach on degraded fails without force=true; force=true succeeds!
        bool detach_no_force_failed = false;
        try {
            (void)store_a.admin_storage_detach("root", "ik-a-det-noforce", RevJson(RevJson::Object{{"force", false}}));
        } catch (const ApiError& e) {
            detach_no_force_failed = (e.http_status == 409);
        }
        check(detach_no_force_failed, "graceful detach without force fails on degraded instance");
        auto det_force = store_a.admin_storage_detach("root", "ik-a-det-force", RevJson(RevJson::Object{{"force", true}}));
        check(det_force.http_status == 200 && store_a.storage_state() == StorageState::Detached,
              "force detach transitions degraded instance back to detached");
    }

    // 6. Remount with rotated profile, observe 503 STORAGE_REMOUNTING in flight, mount_generation++, and 410 PIN_EXPIRED!
    {
        // Create active pin before remount.
        RevJson::Object preq;
        preq["selectors"] = RevJson::Array{RevJson::Object{{"revision_id", rev_hex_encode(rev1_id)}}};
        preq["ttl_seconds"] = "600";
        preq["reason"] = "mount_ro";
        auto presp = store_b.create_pin(repo_id, "alice", "ik-pin-pre-remount", RevJson(std::move(preq)));
        check(presp.http_status == 201, "pin created before remount");
        forkfs::String old_pin_id = rev_parse_json_strict(forkfs::String(presp.body.begin(), presp.body.end()))
                                        .value.as_object().at("pin_id").as_string();

        RevJson::Object rm_req;
        rm_req["backend_profile"] = "cloud-primary-rotated";
        rm_req["expected_backend_id"] = expected_bid;
        rm_req["mode"] = "read_write";
        rm_req["fencing_mode"] = "takeover";
        rm_req["drain_timeout_seconds"] = "10";
        rm_req["recovery_pin_grace_seconds"] = "900";
        rm_req["verify_level"] = "full_scrub";
        rm_req["rebuild_local_index"] = true;
        auto rm_resp = store_b.admin_storage_remount("root", "ik-b-remount", RevJson(std::move(rm_req)));
        check(rm_resp.http_status == 202, "remount returns 202 Accepted");
        forkfs::String rm_op = rev_parse_json_strict(forkfs::String(rm_resp.body.begin(), rm_resp.body.end()))
                                   .value.as_object().at("operation_id").as_string();

        // Data-plane during remount MUST return 503 STORAGE_REMOUNTING (with Retry-After), NEVER 404!
        bool saw_remounting = false;
        for (int i = 0; i < 40; ++i) {
            try {
                (void)store_b.get_ref(repo_id, "main", "");
            } catch (const ApiError& e) {
                if (e.http_status == 503 && e.code == "STORAGE_REMOUNTING" && e.retryable && e.retry_after_seconds > 0) {
                    saw_remounting = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        check(saw_remounting, "data plane returns 503 STORAGE_REMOUNTING with Retry-After during remount");

        auto rm_done = wait_storage_op(store_b, rm_op);
        check(rm_done.as_object().at("state").as_string() == "succeeded", "remount with full_scrub succeeded");
        auto caps = store_b.get_capabilities(repo_id, "alice", {"reader"}).as_object();
        check(caps.at("storage").as_object().at("mount_generation").as_string() == "3",
              "mount_generation incremented to 3 after remount");
        check(caps.at("storage").as_object().at("server_incarnation").as_string() == "3",
              "server_incarnation incremented to 3 after remount");

        // Pre-remount pin MUST return 410 PIN_EXPIRED (never 404), and re-acquired pin works!
        bool old_pin_expired = false;
        try {
            RevJson::Object bg;
            bg["scope"] = RevJson::Object{{"pin_id", old_pin_id}};
            bg["object_ids"] = RevJson::Array{rev_hex_encode(rev1_id)};
            (void)store_b.batch_get_objects(repo_id, RevJson(std::move(bg)));
        } catch (const ApiError& e) {
            old_pin_expired = (e.http_status == 410 && e.code == "PIN_EXPIRED");
        }
        check(old_pin_expired, "pre-remount pin returns 410 PIN_EXPIRED after rebuild_local_index remount");

        // Publish rev2 on remounted Instance B succeeds at generation 2!
        auto cas2 = publish_to_store(store_b, rev2_id, objs2, "main", 1, "ik-pub2");
        check(cas2.as_object().at("ref").as_object().at("generation").as_string() == "2",
              "remounted instance publishes generation 2 cleanly");
    }

    // 7. Verify full_scrub detects cloud object corruption without deleting corrupt object!
    {
        forkfs::String obj_hex = rev_hex_encode(rev1_id);
        auto cloud_obj = cloud_bucket / "objects" / std::string_view(repo_id) /
                         std::string_view(obj_hex.substr(0, 2)) / std::string_view(obj_hex);
        check(std::filesystem::exists(cloud_obj), "cloud object file exists prior to corruption");
        {
            std::fstream fs(cloud_obj, std::ios::in | std::ios::out | std::ios::binary);
            char c = 0;
            fs.read(&c, 1);
            fs.seekp(0);
            c ^= 0x55;
            fs.write(&c, 1);
        }

        RevJson::Object vreq;
        vreq["scope"] = "repository";
        vreq["repository_id"] = repo_id;
        vreq["level"] = "full_scrub";
        auto vresp = store_b.admin_storage_verify("root", "ik-verify-corrupt", RevJson(std::move(vreq)));
        check(vresp.http_status == 202, "verify returns 202 Accepted");
        forkfs::String vop = rev_parse_json_strict(forkfs::String(vresp.body.begin(), vresp.body.end()))
                                 .value.as_object().at("operation_id").as_string();
        auto vdone = wait_storage_op(store_b, vop).as_object();
        check(vdone.at("state").as_string() == "failed", "verify full_scrub detects corruption");
        check(!vdone.at("corrupt_entries").as_array().empty(), "verify reports corrupt_entries");
        check(store_b.storage_state() == StorageState::Degraded, "corruption marks storage degraded");
        check(std::filesystem::exists(cloud_obj), "verify NEVER deletes corrupt object");
    }

    // 8. Regression tests for drain timeout, missing committed journal sequence, and cloud catalog verification.
    {
        auto reg_bucket = tmp / "cloud_bucket_regressions";
        std::filesystem::create_directories(reg_bucket);
        BackendProfile reg_prof{"cloud-reg", "object-storage", reg_bucket, kms_fp, false};
        {
            FileCloudBackend be(reg_prof);
            (void)be.initialize_empty(expected_bid, kms_fp);
        }

        StoreConfig cfg_r;
        cfg_r.data_dir = tmp / "inst_reg";
        cfg_r.start_detached = true;
        cfg_r.instance_id = "inst-reg";
        cfg_r.data_plane_delay_ms = 350;
        cfg_r.backend_profiles[reg_prof.name] = reg_prof;
        RevSvcStore store_r(cfg_r);

        RevJson::Object ar;
        ar["backend_profile"] = "cloud-reg";
        ar["expected_backend_id"] = expected_bid;
        ar["mode"] = "read_write";
        ar["fencing_mode"] = "takeover";
        auto aresp = store_r.admin_storage_attach("root", "ik-reg-attach", RevJson(ar));
        forkfs::String aop = rev_parse_json_strict(forkfs::String(aresp.body.begin(), aresp.body.end()))
                                 .value.as_object().at("operation_id").as_string();
        check(wait_storage_op(store_r, aop).as_object().at("state").as_string() == "succeeded",
              "regression store attach succeeded");

        (void)publish_to_store(store_r, rev1_id, objs1, "main", std::nullopt, "ik-reg-pub1");

        // (8a) Remount with drain_timeout_seconds=0 while a data-plane get_ref is in flight MUST
        // abort with DRAIN_TIMEOUT, restore Ready, and never disturb the running request!
        bool in_flight_ok = false;
        std::thread reader_t([&]() {
            try {
                auto r = store_r.get_ref(repo_id, "main", "");
                in_flight_ok = (r.as_object().at("revision_id").as_string() == rev_hex_encode(rev1_id));
            } catch (...) {
                in_flight_ok = false;
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        RevJson::Object rm_to;
        rm_to["backend_profile"] = "cloud-reg";
        rm_to["expected_backend_id"] = expected_bid;
        rm_to["mode"] = "read_write";
        rm_to["fencing_mode"] = "takeover";
        rm_to["drain_timeout_seconds"] = "0";
        rm_to["rebuild_local_index"] = true;
        auto rm_to_resp = store_r.admin_storage_remount("root", "ik-reg-drain-timeout", RevJson(std::move(rm_to)));
        check(rm_to_resp.http_status == 202, "remount starts draining");
        forkfs::String rm_to_op = rev_parse_json_strict(forkfs::String(rm_to_resp.body.begin(), rm_to_resp.body.end()))
                                      .value.as_object().at("operation_id").as_string();
        auto rm_to_done = wait_storage_op(store_r, rm_to_op).as_object();
        reader_t.join();
        check(in_flight_ok, "in-flight request completed cleanly without local state being wiped");
        check(rm_to_done.at("state").as_string() == "failed" &&
                  rm_to_done.at("error").as_object().at("code").as_string() == "DRAIN_TIMEOUT",
              "remount aborted cleanly with DRAIN_TIMEOUT when in-flight request exceeded timeout");
        check(store_r.storage_state() == StorageState::Ready,
              "remount drain timeout restored Ready state cleanly");

        // (8b) Deleting the latest committed cloud journal entry MUST be detected by both
        // /v1/admin/storage/verify (while mounted with intact local cache) AND cold-start attach!
        auto jdir = reg_bucket / "catalog" / "journal";
        std::vector<std::filesystem::path> jfiles;
        for (const auto& ent : std::filesystem::directory_iterator(jdir)) {
            if (ent.is_regular_file() && ent.path().extension() == ".fflog") jfiles.push_back(ent.path());
        }
        std::sort(jfiles.begin(), jfiles.end());
        check(jfiles.size() >= 2, "expected at least 2 committed journal files");
        auto deleted_jpath = jfiles.back();
        std::string saved_jbytes;
        {
            std::ifstream in(deleted_jpath, std::ios::binary);
            saved_jbytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        std::filesystem::remove(deleted_jpath);

        // Mounted verify MUST catch the missing cloud journal entry even though local refs/ is intact!
        {
            RevJson::Object vreq;
            vreq["scope"] = "all";
            vreq["level"] = "catalog_only";
            auto vresp = store_r.admin_storage_verify("root", "ik-reg-verify-missing-j", RevJson(std::move(vreq)));
            forkfs::String vop = rev_parse_json_strict(forkfs::String(vresp.body.begin(), vresp.body.end()))
                                     .value.as_object().at("operation_id").as_string();
            auto vdone = wait_storage_op(store_r, vop).as_object();
            check(vdone.at("state").as_string() == "failed" && !vdone.at("corrupt_entries").as_array().empty(),
                  "verify detects missing committed cloud journal even when local metadata is intact");
            check(store_r.storage_state() == StorageState::Degraded,
                  "missing cloud journal transitions mounted store to degraded");
        }

        // Cold-start attach MUST reject missing committed cloud journal as BACKEND_CORRUPT (never silently lose ref)!
        {
            StoreConfig cfg_c;
            cfg_c.data_dir = tmp / "inst_reg_cold";
            cfg_c.start_detached = true;
            cfg_c.instance_id = "inst-reg-cold";
            cfg_c.backend_profiles[reg_prof.name] = reg_prof;
            RevSvcStore store_c(cfg_c);

            auto aresp_c = store_c.admin_storage_attach("root", "ik-reg-cold-missing-j", RevJson(ar));
            forkfs::String aop_c = rev_parse_json_strict(forkfs::String(aresp_c.body.begin(), aresp_c.body.end()))
                                       .value.as_object().at("operation_id").as_string();
            auto adone_c = wait_storage_op(store_c, aop_c).as_object();
            check(adone_c.at("state").as_string() == "failed" &&
                      adone_c.at("error").as_object().at("code").as_string() == "BACKEND_CORRUPT",
                  "cold-start attach rejects missing committed journal entry as BACKEND_CORRUPT");
        }

        // Restore journal, remount to produce a cloud checkpoint, then corrupt the cloud checkpoint
        // and confirm mounted verify detects the corrupt checkpoint without rewriting/deleting it!
        {
            std::ofstream out(deleted_jpath, std::ios::binary | std::ios::trunc);
            out.write(saved_jbytes.data(), static_cast<std::streamsize>(saved_jbytes.size()));
        }
        {
            RevJson::Object rm_ok;
            rm_ok["backend_profile"] = "cloud-reg";
            rm_ok["expected_backend_id"] = expected_bid;
            rm_ok["mode"] = "read_write";
            rm_ok["fencing_mode"] = "takeover";
            auto r1 = store_r.admin_storage_remount("root", "ik-reg-recover", RevJson(rm_ok));
            forkfs::String rop1 = rev_parse_json_strict(forkfs::String(r1.body.begin(), r1.body.end()))
                                      .value.as_object().at("operation_id").as_string();
            check(wait_storage_op(store_r, rop1).as_object().at("state").as_string() == "succeeded",
                  "remount succeeds once journal restored");
            // Second remount flushes catalog checkpoint gen 1 from healthy Ready state!
            auto r2 = store_r.admin_storage_remount("root", "ik-reg-flush-ckpt", RevJson(rm_ok));
            forkfs::String rop2 = rev_parse_json_strict(forkfs::String(r2.body.begin(), r2.body.end()))
                                      .value.as_object().at("operation_id").as_string();
            check(wait_storage_op(store_r, rop2).as_object().at("state").as_string() == "succeeded",
                  "second remount writes and recovers cloud catalog checkpoint");

            auto ck_path = reg_bucket / "catalog" / "checkpoints" / "00000000000000000001.ffcat";
            check(std::filesystem::exists(ck_path), "cloud catalog checkpoint exists");
            {
                std::ofstream out(ck_path, std::ios::binary | std::ios::trunc);
                out << "{corrupt-checkpoint-json";
            }
            RevJson::Object vreq;
            vreq["scope"] = "all";
            vreq["level"] = "catalog_only";
            auto vresp = store_r.admin_storage_verify("root", "ik-reg-verify-bad-ckpt", RevJson(std::move(vreq)));
            forkfs::String vop = rev_parse_json_strict(forkfs::String(vresp.body.begin(), vresp.body.end()))
                                     .value.as_object().at("operation_id").as_string();
            auto vdone = wait_storage_op(store_r, vop).as_object();
            check(vdone.at("state").as_string() == "failed" && !vdone.at("corrupt_entries").as_array().empty(),
                  "verify detects corrupt cloud catalog checkpoint while mounted");
            check(std::filesystem::exists(ck_path), "verify never deletes corrupt cloud checkpoint");
        }

        // (8c) Cold-start empty-disk instance takeover preserves 410 PIN_EXPIRED for pins issued by
        // previous instance while still returning 404 NOT_FOUND for unknown/bogus pin IDs!
        {
            auto pin_bucket = tmp / "cloud_bucket_cold_pins";
            std::filesystem::create_directories(pin_bucket);
            BackendProfile pin_prof{"cloud-pins", "object-storage", pin_bucket, kms_fp, false};
            {
                FileCloudBackend be(pin_prof);
                (void)be.initialize_empty(expected_bid, kms_fp);
            }

            StoreConfig cfg_p1;
            cfg_p1.data_dir = tmp / "inst_pin_1";
            cfg_p1.start_detached = true;
            cfg_p1.instance_id = "inst-pin-1";
            cfg_p1.backend_profiles[pin_prof.name] = pin_prof;
            RevSvcStore store_p1(cfg_p1);

            RevJson::Object ap;
            ap["backend_profile"] = "cloud-pins";
            ap["expected_backend_id"] = expected_bid;
            ap["mode"] = "read_write";
            ap["fencing_mode"] = "takeover";
            auto a1 = store_p1.admin_storage_attach("root", "ik-p1-attach", RevJson(ap));
            forkfs::String op1 = rev_parse_json_strict(forkfs::String(a1.body.begin(), a1.body.end()))
                                     .value.as_object().at("operation_id").as_string();
            check(wait_storage_op(store_p1, op1).as_object().at("state").as_string() == "succeeded",
                  "pin test inst 1 attach succeeded");
            (void)publish_to_store(store_p1, rev1_id, objs1, "main", std::nullopt, "ik-p1-pub");

            RevJson::Object preq;
            preq["selectors"] = RevJson::Array{RevJson::Object{{"revision_id", rev_hex_encode(rev1_id)}}};
            preq["ttl_seconds"] = "600";
            preq["reason"] = "mount_ro";
            auto presp = store_p1.create_pin(repo_id, "alice", "ik-p1-pin", RevJson(std::move(preq)));
            check(presp.http_status == 201, "inst 1 created pin");
            forkfs::String p1_pin_id = rev_parse_json_strict(forkfs::String(presp.body.begin(), presp.body.end()))
                                           .value.as_object().at("pin_id").as_string();

            // Cold-start empty-disk Instance 2 takes over!
            StoreConfig cfg_p2;
            cfg_p2.data_dir = tmp / "inst_pin_2_empty";
            cfg_p2.start_detached = true;
            cfg_p2.instance_id = "inst-pin-2";
            cfg_p2.data_plane_delay_ms = 300;
            cfg_p2.backend_profiles[pin_prof.name] = pin_prof;
            RevSvcStore store_p2(cfg_p2);

            auto a2 = store_p2.admin_storage_attach("root", "ik-p2-attach", RevJson(ap));
            forkfs::String op2 = rev_parse_json_strict(forkfs::String(a2.body.begin(), a2.body.end()))
                                     .value.as_object().at("operation_id").as_string();
            check(wait_storage_op(store_p2, op2).as_object().at("state").as_string() == "succeeded",
                  "cold-start inst 2 takeover succeeded");

            bool cold_pin_410 = false;
            try {
                RevJson::Object bg;
                bg["scope"] = RevJson::Object{{"pin_id", p1_pin_id}};
                bg["object_ids"] = RevJson::Array{rev_hex_encode(rev1_id)};
                (void)store_p2.batch_get_objects(repo_id, RevJson(std::move(bg)));
            } catch (const ApiError& e) {
                cold_pin_410 = (e.http_status == 410 && e.code == "PIN_EXPIRED");
            }
            check(cold_pin_410, "cold-start takeover returns 410 PIN_EXPIRED for previous instance pin");

            bool bogus_pin_404 = false;
            try {
                RevJson::Object bg;
                bg["scope"] = RevJson::Object{{"pin_id", "pin_never_existed"}};
                bg["object_ids"] = RevJson::Array{rev_hex_encode(rev1_id)};
                (void)store_p2.batch_get_objects(repo_id, RevJson(std::move(bg)));
            } catch (const ApiError& e) {
                bogus_pin_404 = (e.http_status == 404 && e.code == "NOT_FOUND");
            }
            check(bogus_pin_404, "unknown/bogus pin still returns 404 NOT_FOUND");

            // (8d) Forced detach while a request is in flight blocks subsequent attach with 409
            // OPERATION_IN_PROGRESS until the in-flight request drains, then attach succeeds!
            std::thread inflight_t([&]() {
                try {
                    (void)store_p2.get_ref(repo_id, "main", "");
                } catch (...) {
                }
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));

            RevJson::Object fdet;
            fdet["drain_timeout_seconds"] = "0";
            fdet["force"] = true;
            auto fdet_resp = store_p2.admin_storage_detach("root", "ik-p2-fdet", RevJson(std::move(fdet)));
            check(fdet_resp.http_status == 200 && store_p2.storage_state() == StorageState::Detached,
                  "forced detach transitions to detached immediately");

            bool attach_blocked = false;
            try {
                (void)store_p2.admin_storage_attach("root", "ik-p2-reattach-busy", RevJson(ap));
            } catch (const ApiError& e) {
                attach_blocked = (e.http_status == 409 && e.code == "OPERATION_IN_PROGRESS");
            }
            check(attach_blocked, "attach rejected with 409 OPERATION_IN_PROGRESS while forced-detach request still draining");

            inflight_t.join();
            auto a3 = store_p2.admin_storage_attach("root", "ik-p2-reattach-ok", RevJson(ap));
            forkfs::String op3 = rev_parse_json_strict(forkfs::String(a3.body.begin(), a3.body.end()))
                                     .value.as_object().at("operation_id").as_string();
            check(wait_storage_op(store_p2, op3).as_object().at("state").as_string() == "succeeded",
                  "attach succeeds cleanly once forced-detach in-flight request finishes");

            // (8e) Local CAS persistence failure after authoritative cloud journal commit MUST fail closed
            // into Degraded so no subsequent CAS can reuse the same generation!
            // Stage & commit rev2 first, then make local tx/ path an unwritable regular file before cas_ref.
            {
                RevJson::Object ureq;
                ureq["revision_id"] = rev_hex_encode(rev2_id);
                auto ur = store_p2.create_upload(repo_id, "bob", "ik-p2-u2", RevJson(std::move(ureq)));
                forkfs::String uid = rev_parse_json_strict(forkfs::String(ur.body.begin(), ur.body.end()))
                                         .value.as_object().at("upload_id").as_string();
                std::vector<RevPackRecord> recs;
                for (const auto& [oid, raw] : objs2) recs.push_back({oid, raw});
                ObjectId ctx = rev_pack_context_hash(repo_bytes, "upload", uid);
                (void)store_p2.upload_pack(repo_id, "bob", uid, "ik-p2-pk2", rev_encode_pack(ctx, recs));
                check(store_p2.commit_upload(repo_id, "bob", uid, "ik-p2-cm2", RevJson(RevJson::Object{})).http_status == 200,
                      "rev2 committed before local CAS fault injection");

                auto local_tx_dir = cfg_p2.data_dir / "repos" / std::string_view(repo_id) / "tx";
                std::filesystem::remove_all(local_tx_dir);
                {
                    std::ofstream blocker(local_tx_dir, std::ios::binary | std::ios::trunc);
                    blocker << "not-a-directory";
                }

                bool cas_local_failed = false;
                try {
                    RevJson::Object creq;
                    creq["revision_id"] = rev_hex_encode(rev2_id);
                    creq["expected_generation"] = "1";
                    (void)store_p2.cas_ref(repo_id, "bob", "main", "ik-p2-cas2-fail", RevJson(std::move(creq)));
                } catch (const ApiError&) {
                    cas_local_failed = true;
                }
                check(cas_local_failed, "cas_ref threw when local WAL write failed");
                check(store_p2.storage_state() == StorageState::Degraded,
                      "local CAS persistence failure after cloud commit failed closed into Degraded");

                // Remount with rebuild_local_index=true cleanly recovers committed generation 2 from cloud!
                std::filesystem::remove(local_tx_dir);
                RevJson::Object rm_fix = ap;
                rm_fix["rebuild_local_index"] = true;
                auto rfix = store_p2.admin_storage_remount("root", "ik-p2-rm-fix", RevJson(std::move(rm_fix)));
                forkfs::String opf = rev_parse_json_strict(forkfs::String(rfix.body.begin(), rfix.body.end()))
                                         .value.as_object().at("operation_id").as_string();
                check(wait_storage_op(store_p2, opf).as_object().at("state").as_string() == "succeeded",
                      "remount rebuild_local_index recovered after local CAS failure");
                check(store_p2.get_ref(repo_id, "main", "").as_object().at("generation").as_string() == "2",
                      "authoritative cloud CAS generation 2 preserved and recovered cleanly");

                // (8f) Unfinished upload invalidated across remount returns 410 UPLOAD_EXPIRED (and
                // get_upload reports state=expired), while POST /uploads with the same Idempotency-Key
                // creates a fresh upload instead of replaying the dead pre-remount upload_id!
                RevJson::Object u_pre;
                u_pre["revision_id"] = rev_hex_encode(rev_hex_decode_32("1111111111111111111111111111111111111111111111111111111111111111").value());
                auto upre_resp = store_p2.create_upload(repo_id, "bob", "ik-p2-upl-remount", RevJson(u_pre));
                check(upre_resp.http_status == 201, "created open upload prior to remount");
                forkfs::String old_upl_id = rev_parse_json_strict(forkfs::String(upre_resp.body.begin(), upre_resp.body.end()))
                                                .value.as_object().at("upload_id").as_string();

                RevJson::Object rm_upl = ap;
                rm_upl["rebuild_local_index"] = true;
                auto rupl = store_p2.admin_storage_remount("root", "ik-p2-rm-upl", RevJson(std::move(rm_upl)));
                forkfs::String opu = rev_parse_json_strict(forkfs::String(rupl.body.begin(), rupl.body.end()))
                                         .value.as_object().at("operation_id").as_string();
                check(wait_storage_op(store_p2, opu).as_object().at("state").as_string() == "succeeded",
                      "remount with open upload succeeded");

                check(store_p2.get_upload(repo_id, old_upl_id).as_object().at("state").as_string() == "expired",
                      "get_upload reports state=expired for pre-remount upload");

                bool old_upl_commit_410 = false;
                try {
                    (void)store_p2.commit_upload(repo_id, "bob", old_upl_id, "ik-p2-old-commit", RevJson(RevJson::Object{}));
                } catch (const ApiError& e) {
                    old_upl_commit_410 = (e.http_status == 410 && e.code == "UPLOAD_EXPIRED");
                }
                check(old_upl_commit_410, "commit_upload on pre-remount upload returns 410 UPLOAD_EXPIRED");

                bool old_upl_renew_410 = false;
                try {
                    (void)store_p2.renew_upload(repo_id, old_upl_id, RevJson(RevJson::Object{{"lease_seconds", "600"}}));
                } catch (const ApiError& e) {
                    old_upl_renew_410 = (e.http_status == 410 && e.code == "UPLOAD_EXPIRED");
                }
                check(old_upl_renew_410, "renew_upload on pre-remount upload returns 410 UPLOAD_EXPIRED");

                bool bogus_upl_404 = false;
                try {
                    (void)store_p2.get_upload(repo_id, "upl_never_existed");
                } catch (const ApiError& e) {
                    bogus_upl_404 = (e.http_status == 404 && e.code == "NOT_FOUND");
                }
                check(bogus_upl_404, "unknown upload_id still returns 404 NOT_FOUND");

                // Re-creating upload with the SAME Idempotency-Key after remount MUST create a fresh upload!
                auto upost_resp = store_p2.create_upload(repo_id, "bob", "ik-p2-upl-remount", RevJson(u_pre));
                check(upost_resp.http_status == 201, "create_upload after remount succeeded");
                forkfs::String new_upl_id = rev_parse_json_strict(forkfs::String(upost_resp.body.begin(), upost_resp.body.end()))
                                                .value.as_object().at("upload_id").as_string();
                check(new_upl_id != old_upl_id,
                      "create_upload after remount issued a fresh upload_id instead of replaying dead pre-remount upload");

                // (8g) Transient cloud read failure (503) during commit_upload MUST NOT mark the upload
                // failed, delete staging, or poison commit idempotency; retrying after cloud recovers succeeds!
                {
                    // Remount with rebuild_local_index=true so rev1/rev2 objects live only in cloud (not local cache).
                    RevJson::Object rm_clean = ap;
                    rm_clean["rebuild_local_index"] = true;
                    auto rclean = store_p2.admin_storage_remount("root", "ik-p2-rm-8g", RevJson(std::move(rm_clean)));
                    forkfs::String opc = rev_parse_json_strict(forkfs::String(rclean.body.begin(), rclean.body.end()))
                                             .value.as_object().at("operation_id").as_string();
                    check(wait_storage_op(store_p2, opc).as_object().at("state").as_string() == "succeeded",
                          "remount rebuild_local_index succeeded for 8g");

                    // Prepare rev3 that reuses a cloud-only object from rev2 (not locally cached).
                    auto src3 = tmp / "cloud_src_rev3";
                    std::filesystem::copy(src_dir, src3, std::filesystem::copy_options::recursive);
                    ObjectId rev3_id{};
                    std::map<ObjectId, Bytes> objs3;
                    {
                        Container c3(src3.string());
                        Namespace ns3(c3);
                        ns3.write("/extra3.txt", to_bytes("extra-file-for-rev3-transient-test"));
                        rev3_id = *rev_hex_decode_32(ns3.snapshot("v3"));
                        LocalRevisionProvider loc3(c3);
                        auto sum3 = loc3.collect_closure(rev3_id);
                        std::vector<ObjectId> ids3;
                        for (const auto& [oid, _] : sum3.objects) ids3.push_back(oid);
                        for (const auto& rec : loc3.read_objects_batch(ids3)) objs3[rec.object_id] = rec.payload;
                    }

                    // Upload ONLY the delta objects not already present in cloud (so commit must read reused objs from cloud).
                    RevJson::Object u3;
                    u3["revision_id"] = rev_hex_encode(rev3_id);
                    auto u3r = store_p2.create_upload(repo_id, "bob", "ik-p2-u3", RevJson(std::move(u3)));
                    forkfs::String uid3 = rev_parse_json_strict(forkfs::String(u3r.body.begin(), u3r.body.end()))
                                              .value.as_object().at("upload_id").as_string();
                    std::vector<RevPackRecord> delta_recs;
                    for (const auto& [oid, raw] : objs3) {
                        if (!objs2.contains(oid)) delta_recs.push_back({oid, raw});
                    }
                    check(!delta_recs.empty(), "rev3 has delta objects");
                    ObjectId ctx3 = rev_pack_context_hash(repo_bytes, "upload", uid3);
                    (void)store_p2.upload_pack(repo_id, "bob", uid3, "ik-p2-pk3", rev_encode_pack(ctx3, delta_recs));

                    // Temporarily move cloud bucket aside to simulate a transient 503 cloud outage during commit!
                    auto pin_bucket_tmp = tmp / "cloud_bucket_cold_pins_offline";
                    std::filesystem::rename(pin_bucket, pin_bucket_tmp);
                    bool saw_transient_503 = false;
                    try {
                        (void)store_p2.commit_upload(repo_id, "bob", uid3, "ik-p2-cm3", RevJson(RevJson::Object{}));
                    } catch (const ApiError& e) {
                        saw_transient_503 = (e.http_status == 503 && e.retryable);
                    }
                    // Restore cloud bucket immediately!
                    std::filesystem::rename(pin_bucket_tmp, pin_bucket);
                    check(saw_transient_503, "commit_upload propagated retryable 503 during transient cloud outage");
                    check(store_p2.get_upload(repo_id, uid3).as_object().at("state").as_string() == "open",
                          "upload remained open (not failed) after transient cloud 503");

                    // Retrying commit_upload with the SAME Idempotency-Key now succeeds!
                    auto cm3_retry = store_p2.commit_upload(repo_id, "bob", uid3, "ik-p2-cm3", RevJson(RevJson::Object{}));
                    check(cm3_retry.http_status == 200,
                          "commit_upload retry with same Idempotency-Key succeeded after cloud recovered");

                    // (8h) Transient backend availability failure (503) during admin_storage_verify MUST NOT
                    // mark storage degraded_corrupt_ or break subsequent data-plane requests once backend recovers!
                    {
                        std::filesystem::rename(pin_bucket, pin_bucket_tmp);
                        RevJson::Object vreq_503;
                        vreq_503["scope"] = "all";
                        vreq_503["level"] = "full_scrub";
                        auto vresp_503 = store_p2.admin_storage_verify("root", "ik-p2-verify-503", RevJson(std::move(vreq_503)));
                        forkfs::String vop_503 = rev_parse_json_strict(forkfs::String(vresp_503.body.begin(), vresp_503.body.end()))
                                                     .value.as_object().at("operation_id").as_string();
                        auto vdone_503 = wait_storage_op(store_p2, vop_503).as_object();
                        std::filesystem::rename(pin_bucket_tmp, pin_bucket);

                        check(vdone_503.at("state").as_string() == "failed" &&
                                  vdone_503.at("error").as_object().at("code").as_string() == "SERVICE_UNAVAILABLE",
                              "verify reports transient SERVICE_UNAVAILABLE instead of BACKEND_CORRUPT");
                        check(store_p2.storage_state() == StorageState::Ready,
                              "transient verify failure preserves Ready storage state without degrading to corrupt");
                        check(store_p2.get_ref(repo_id, "main", "").as_object().at("generation").as_string() == "2",
                              "data-plane reads continue working after transient verify outage recovers");

                        RevJson::Object vreq_ok;
                        vreq_ok["scope"] = "all";
                        vreq_ok["level"] = "full_scrub";
                        auto vresp_ok = store_p2.admin_storage_verify("root", "ik-p2-verify-ok", RevJson(std::move(vreq_ok)));
                        forkfs::String vop_ok = rev_parse_json_strict(forkfs::String(vresp_ok.body.begin(), vresp_ok.body.end()))
                                                    .value.as_object().at("operation_id").as_string();
                        auto vdone_ok = wait_storage_op(store_p2, vop_ok).as_object();
                        check(vdone_ok.at("state").as_string() == "succeeded",
                              "subsequent verify succeeds cleanly after transient outage recovers");
                    }

                    // (8i) Unlocked static read-only reader sharing a writable local daemon's data_dir
                    // cannot run storage lifecycle mutations, and a read-only daemon configured with
                    // backend profiles requires the exclusive local lock at startup.
                    {
                        auto shared_dir = tmp / "shared_local_writer_dir";
                        StoreConfig wcfg;
                        wcfg.data_dir = shared_dir;
                        RevSvcStore local_writer(wcfg);
                        (void)publish_to_store(local_writer, rev1_id, objs1, "main", std::nullopt, "ik-shared-w1");

                        bool ro_with_profiles_blocked = false;
                        try {
                            StoreConfig bad_ro_cfg;
                            bad_ro_cfg.data_dir = shared_dir;
                            bad_ro_cfg.read_only = true;
                            bad_ro_cfg.backend_profiles[pin_prof.name] = pin_prof;
                            RevSvcStore blocked_ro(bad_ro_cfg);
                        } catch (const std::runtime_error&) {
                            ro_with_profiles_blocked = true;
                        }
                        check(ro_with_profiles_blocked,
                              "read-only store with backend profiles acquires exclusive lock and rejects locked data_dir");

                        StoreConfig static_ro_cfg;
                        static_ro_cfg.data_dir = shared_dir;
                        static_ro_cfg.read_only = true;
                        RevSvcStore static_ro(static_ro_cfg);
                        static_ro.register_backend_profile(pin_prof);
                        check(static_ro.get_ref(repo_id, "main", "").as_object().at("generation").as_string() == "1",
                              "unlocked static read-only store reads shared local data_dir");

                        bool ro_remount_rejected = false;
                        try {
                            RevJson::Object rm_ro = ap;
                            rm_ro["mode"] = "read_only";
                            (void)static_ro.admin_storage_remount("root", "ik-ro-rm-deny", RevJson(std::move(rm_ro)));
                        } catch (const ApiError& e) {
                            ro_remount_rejected = (e.http_status == 409 && e.code == "INVALID_STATE");
                        }
                        check(ro_remount_rejected, "unlocked static read-only store rejects admin_storage_remount");

                        bool ro_detach_rejected = false;
                        try {
                            RevJson::Object dt_ro;
                            dt_ro["force"] = true;
                            (void)static_ro.admin_storage_detach("root", "ik-ro-dt-deny", RevJson(std::move(dt_ro)));
                        } catch (const ApiError& e) {
                            ro_detach_rejected = (e.http_status == 409 && e.code == "INVALID_STATE");
                        }
                        check(ro_detach_rejected, "unlocked static read-only store rejects admin_storage_detach");
                        check(local_writer.get_ref(repo_id, "main", "").as_object().at("generation").as_string() == "1",
                              "shared local writer refs remain intact after rejected reader lifecycle calls");
                    }

                    // (8j) Ambiguous backend manifest write failure (post-rename directory fsync INTEGRITY_ERROR)
                    // inside cloud_append_journal_or_degrade MUST fail closed into Degraded so a subsequent CAS
                    // cannot reuse the same ref generation!
                    if (::geteuid() != 0) {
                        auto restore_perms = [&]() {
                            std::error_code pec;
                            std::filesystem::permissions(
                                pin_bucket,
                                std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                    std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                                    std::filesystem::perms::others_exec,
                                std::filesystem::perm_options::replace, pec);
                        };
                        // Mode 0300 (write+exec, no read) lets rename(tmp, backend_manifest.json) succeed
                        // while open(pin_bucket, O_RDONLY | O_DIRECTORY) in fsync_dir_be fails with EACCES
                        // -> ApiError(500, "INTEGRITY_ERROR") AFTER the new journal_seq is already committed!
                        std::filesystem::permissions(
                            pin_bucket,
                            std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec,
                            std::filesystem::perm_options::replace);
                        bool saw_integrity_err = false;
                        try {
                            RevJson::Object creq3;
                            creq3["revision_id"] = rev_hex_encode(rev3_id);
                            creq3["expected_generation"] = "2";
                            (void)store_p2.cas_ref(repo_id, "bob", "main", "ik-p2-cas3-fsync-fail",
                                                   RevJson(std::move(creq3)));
                        } catch (const ApiError& e) {
                            saw_integrity_err = (e.http_status == 500 && e.code == "INTEGRITY_ERROR");
                        } catch (...) {
                            restore_perms();
                            throw;
                        }
                        restore_perms();
                        check(saw_integrity_err,
                              "post-rename directory fsync failure in cloud journal append threw INTEGRITY_ERROR");
                        check(store_p2.storage_state() == StorageState::Degraded,
                              "ambiguous post-rename manifest write error failed closed into Degraded");

                        // A subsequent CAS at generation 2 MUST fail closed while Degraded!
                        bool second_cas_blocked = false;
                        try {
                            RevJson::Object creq_dup;
                            creq_dup["revision_id"] = rev_hex_encode(rev1_id);
                            creq_dup["expected_generation"] = "2";
                            (void)store_p2.cas_ref(repo_id, "bob", "main", "ik-p2-cas3-dup",
                                                   RevJson(std::move(creq_dup)));
                        } catch (const ApiError& e) {
                            second_cas_blocked = (e.http_status == 503 && e.code == "SERVICE_UNAVAILABLE");
                        }
                        check(second_cas_blocked,
                              "subsequent CAS at same generation blocked while Degraded after ambiguous manifest write");

                        // Remount cleanly recovers the committed generation 3 transaction from cloud!
                        RevJson::Object rm_rec3 = ap;
                        rm_rec3["rebuild_local_index"] = true;
                        auto rrec3 = store_p2.admin_storage_remount("root", "ik-p2-rm-8j", RevJson(std::move(rm_rec3)));
                        forkfs::String oprec3 = rev_parse_json_strict(forkfs::String(rrec3.body.begin(), rrec3.body.end()))
                                                    .value.as_object().at("operation_id").as_string();
                        check(wait_storage_op(store_p2, oprec3).as_object().at("state").as_string() == "succeeded",
                              "remount recovered after ambiguous manifest fsync failure");
                        auto ref3 = store_p2.get_ref(repo_id, "main", "").as_object();
                        check(ref3.at("generation").as_string() == "3" &&
                                  ref3.at("revision_id").as_string() == rev_hex_encode(rev3_id),
                              "committed generation 3 from post-rename cloud manifest preserved on recovery");
                    }

                    // (8k) Verification and read-only recovery MUST exclude newer-epoch journal tail entries
                    // beyond the snapshot's committed manifest.journal_seq (instead of mislabeling them corrupt).
                    {
                        FileCloudBackend pin_be(pin_prof);
                        auto bm = pin_be.read_manifest();
                        check(bm.has_value(), "pin bucket manifest readable for 8k");
                        forkfs::String future_jkey =
                            CloudObjectBackend::journal_key(bm->incarnation_epoch + 1, bm->journal_seq + 1);
                        auto future_jpath = pin_bucket / std::filesystem::path(std::string_view(future_jkey));
                        {
                            std::ofstream out(future_jpath, std::ios::binary | std::ios::trunc);
                            out << "{\"kind\":\"cas\",\"repository_id\":\"" << repo_id << "\"}";
                        }

                        RevJson::Object vreq_tail;
                        vreq_tail["scope"] = "all";
                        vreq_tail["level"] = "catalog_only";
                        auto vresp_tail = store_p2.admin_storage_verify("root", "ik-p2-verify-newer-tail",
                                                                        RevJson(std::move(vreq_tail)));
                        forkfs::String vop_tail = rev_parse_json_strict(forkfs::String(vresp_tail.body.begin(), vresp_tail.body.end()))
                                                      .value.as_object().at("operation_id").as_string();
                        auto vdone_tail = wait_storage_op(store_p2, vop_tail).as_object();
                        check(vdone_tail.at("state").as_string() == "succeeded" &&
                                  store_p2.storage_state() == StorageState::Ready,
                              "verify ignores newer-epoch journal tail beyond manifest.journal_seq");

                        StoreConfig cfg_ro_tail;
                        cfg_ro_tail.data_dir = tmp / "inst_ro_newer_tail";
                        cfg_ro_tail.start_detached = true;
                        cfg_ro_tail.instance_id = "inst-ro-newer-tail";
                        cfg_ro_tail.backend_profiles[pin_prof.name] = pin_prof;
                        RevSvcStore store_ro_tail(cfg_ro_tail);
                        RevJson::Object ap_ro = ap;
                        ap_ro["mode"] = "read_only";
                        auto aro = store_ro_tail.admin_storage_attach("root", "ik-ro-tail-attach", RevJson(std::move(ap_ro)));
                        forkfs::String opro = rev_parse_json_strict(forkfs::String(aro.body.begin(), aro.body.end()))
                                                  .value.as_object().at("operation_id").as_string();
                        check(wait_storage_op(store_ro_tail, opro).as_object().at("state").as_string() == "succeeded",
                              "read-only recovery ignores newer-epoch journal tail beyond manifest.journal_seq");

                        std::filesystem::remove(future_jpath);
                    }

                    // (8l) Checkpoint creation MUST abort (never publish a partial checkpoint advancing
                    // watermark_seq) when local catalog enumeration fails!
                    if (::geteuid() != 0) {
                        auto ck_bucket = tmp / "cloud_bucket_ckpt_abort";
                        std::filesystem::create_directories(ck_bucket);
                        BackendProfile ck_prof{"cloud-ckpt-abort", "object-storage", ck_bucket, kms_fp, false};
                        {
                            FileCloudBackend be(ck_prof);
                            (void)be.initialize_empty(expected_bid, kms_fp);
                        }
                        StoreConfig cfg_ck;
                        cfg_ck.data_dir = tmp / "inst_ckpt_abort";
                        cfg_ck.initial_attach_profile = ck_prof.name;
                        cfg_ck.instance_id = "inst-ckpt-abort";
                        cfg_ck.backend_profiles[ck_prof.name] = ck_prof;
                        RevSvcStore store_ck(cfg_ck);
                        (void)publish_to_store(store_ck, rev1_id, objs1, "main", std::nullopt, "ik-ck-pub1");

                        auto refs_dir = cfg_ck.data_dir / "repos" / std::string_view(repo_id) / "refs";
                        auto restore_refs_perms = [&]() {
                            std::error_code pec;
                            std::filesystem::permissions(
                                refs_dir,
                                std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                    std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                                    std::filesystem::perms::others_exec,
                                std::filesystem::perm_options::replace, pec);
                        };
                        std::filesystem::permissions(refs_dir, std::filesystem::perms::none,
                                                     std::filesystem::perm_options::replace);
                        bool detach_flush_failed = false;
                        try {
                            RevJson::Object dreq;
                            dreq["force"] = false;
                            (void)store_ck.admin_storage_detach("root", "ik-ck-detach-unreadable",
                                                                RevJson(std::move(dreq)));
                        } catch (const ApiError& e) {
                            detach_flush_failed = (e.http_status == 409 && e.code == "DETACH_FLUSH_FAILED");
                        } catch (...) {
                            restore_refs_perms();
                            throw;
                        }
                        restore_refs_perms();
                        check(detach_flush_failed,
                              "graceful detach aborts with DETACH_FLUSH_FAILED when local refs dir is unreadable");

                        FileCloudBackend ck_be(ck_prof);
                        auto bm_after = ck_be.read_manifest();
                        check(bm_after.has_value() && bm_after->catalog_generation == 0,
                              "failed local enumeration did NOT publish partial checkpoint or advance catalog_generation");

                        // Once readable again, graceful detach publishes a complete checkpoint preserving main!
                        auto d_ok = store_ck.admin_storage_detach("root", "ik-ck-detach-ok",
                                                                  RevJson(RevJson::Object{{"force", false}}));
                        check(d_ok.http_status == 200, "graceful detach succeeds once local refs dir is readable");
                        auto bm_final = ck_be.read_manifest();
                        check(bm_final.has_value() && bm_final->catalog_generation == 1,
                              "complete checkpoint published after refs dir restored");
                    }

                    // (8m) Healthy idle writer MUST renew its writer lease periodically without any catalog
                    // commits so another instance with fail_if_active cannot fence it!
                    {
                        auto hb_bucket = tmp / "cloud_bucket_lease_hb";
                        std::filesystem::create_directories(hb_bucket);
                        BackendProfile hb_prof{"cloud-lease-hb", "object-storage", hb_bucket, kms_fp, false};
                        {
                            FileCloudBackend be(hb_prof);
                            (void)be.initialize_empty(expected_bid, kms_fp);
                        }
                        StoreConfig cfg_hb;
                        cfg_hb.data_dir = tmp / "inst_lease_hb_1";
                        cfg_hb.initial_attach_profile = hb_prof.name;
                        cfg_hb.instance_id = "inst-lease-hb-1";
                        cfg_hb.writer_lease_ttl_seconds = 60;
                        cfg_hb.writer_lease_renew_interval_ms = 50;
                        cfg_hb.backend_profiles[hb_prof.name] = hb_prof;
                        RevSvcStore store_hb(cfg_hb);

                        // Rewind active_writer_lease_until in backend_manifest.json to now + 2 (keeping same
                        // active_writer_id & incarnation_epoch) to simulate an idle writer nearing lease expiry.
                        FileCloudBackend hb_be(hb_prof);
                        int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                                            std::chrono::system_clock::now().time_since_epoch())
                                            .count();
                        int64_t near_expiry = now_s + 2;
                        auto bm0 = hb_be.read_manifest();
                        check(bm0.has_value(), "hb manifest readable");
                        (void)hb_be.verify_and_update_manifest(
                            cfg_hb.instance_id, bm0->incarnation_epoch,
                            [&](BackendManifest& m) { m.active_writer_lease_until = near_expiry; });

                        bool renewed = false;
                        for (int i = 0; i < 60; ++i) {
                            auto bm_cur = hb_be.read_manifest();
                            if (bm_cur && bm_cur->active_writer_lease_until >= now_s + 30) {
                                renewed = true;
                                break;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(25));
                        }
                        check(renewed, "idle writer periodically renewed active_writer_lease_until without catalog commits");

                        // Confirm another instance with fail_if_active is still fenced by the renewed lease!
                        StoreConfig cfg_hb2;
                        cfg_hb2.data_dir = tmp / "inst_lease_hb_2";
                        cfg_hb2.start_detached = true;
                        cfg_hb2.instance_id = "inst-lease-hb-2";
                        cfg_hb2.backend_profiles[hb_prof.name] = hb_prof;
                        RevSvcStore store_hb2(cfg_hb2);
                        bool fenced_by_hb = false;
                        try {
                            RevJson::Object a_hb2;
                            a_hb2["backend_profile"] = hb_prof.name;
                            a_hb2["mode"] = "read_write";
                            a_hb2["fencing_mode"] = "fail_if_active";
                            (void)store_hb2.admin_storage_attach("root", "ik-hb2-attach", RevJson(std::move(a_hb2)));
                        } catch (const ApiError& e) {
                            fenced_by_hb = (e.http_status == 409 && e.code == "STORAGE_FENCED");
                        }
                        check(fenced_by_hb, "fail_if_active attach remains fenced by periodically renewed writer lease");
                    }

                    // (8n) Recovery MUST fail closed (never serve a partially rebuilt catalog) when
                    // local catalog cleanup fails (e.g. unwritable refs directory prevents unlinking old refs)!
                    if (::geteuid() != 0) {
                        auto cl_bucket = tmp / "cloud_bucket_cleanup_fail";
                        std::filesystem::create_directories(cl_bucket);
                        BackendProfile cl_prof{"cloud-cleanup-fail", "object-storage", cl_bucket, kms_fp, false};
                        {
                            FileCloudBackend be(cl_prof);
                            (void)be.initialize_empty(expected_bid, kms_fp);
                        }
                        StoreConfig cfg_cl;
                        cfg_cl.data_dir = tmp / "inst_cleanup_fail";
                        cfg_cl.initial_attach_profile = cl_prof.name;
                        cfg_cl.instance_id = "inst-cleanup-fail";
                        cfg_cl.backend_profiles[cl_prof.name] = cl_prof;
                        RevSvcStore store_cl(cfg_cl);
                        (void)publish_to_store(store_cl, rev1_id, objs1, "main", std::nullopt, "ik-cl-pub1");

                        auto cl_refs_dir = cfg_cl.data_dir / "repos" / std::string_view(repo_id) / "refs";
                        auto restore_cl_perms = [&]() {
                            std::error_code pec;
                            std::filesystem::permissions(
                                cl_refs_dir,
                                std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                    std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                                    std::filesystem::perms::others_exec,
                                std::filesystem::perm_options::replace, pec);
                        };
                        // Mode 0500 (read+exec, no write): checkpoint succeeds, but remove_all(refs) during
                        // recovery fails to unlink ref files -> remount MUST fail closed into Degraded!
                        std::filesystem::permissions(
                            cl_refs_dir,
                            std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
                            std::filesystem::perm_options::replace);
                        RevJson::Object rm_cl;
                        rm_cl["backend_profile"] = cl_prof.name;
                        rm_cl["expected_backend_id"] = expected_bid;
                        rm_cl["mode"] = "read_write";
                        rm_cl["fencing_mode"] = "takeover";
                        rm_cl["rebuild_local_index"] = false;
                        RevJson rm_cl_done;
                        try {
                            auto r_cl = store_cl.admin_storage_remount("root", "ik-cl-rm-fail", RevJson(rm_cl));
                            forkfs::String op_cl = rev_parse_json_strict(forkfs::String(r_cl.body.begin(), r_cl.body.end()))
                                                       .value.as_object().at("operation_id").as_string();
                            rm_cl_done = wait_storage_op(store_cl, op_cl);
                        } catch (...) {
                            restore_cl_perms();
                            throw;
                        }
                        restore_cl_perms();
                        check(rm_cl_done.as_object().at("state").as_string() == "failed" &&
                                  rm_cl_done.as_object().at("error").as_object().at("code").as_string() == "INTEGRITY_ERROR",
                              "remount aborts with INTEGRITY_ERROR when local catalog cleanup fails");
                        check(store_cl.storage_state() == StorageState::Degraded,
                              "failed local catalog cleanup transitions mount to Degraded instead of serving partial catalog");

                        // Once permissions are restored, remount succeeds cleanly!
                        auto r_cl_ok = store_cl.admin_storage_remount("root", "ik-cl-rm-ok", RevJson(std::move(rm_cl)));
                        forkfs::String op_cl_ok = rev_parse_json_strict(forkfs::String(r_cl_ok.body.begin(), r_cl_ok.body.end()))
                                                      .value.as_object().at("operation_id").as_string();
                        check(wait_storage_op(store_cl, op_cl_ok).as_object().at("state").as_string() == "succeeded",
                              "remount succeeds cleanly once local refs directory is writable again");
                    }
                }
            }
        }
    }
}

} // namespace

int main() {
    auto tmp = std::filesystem::temp_directory_path() /
               ("forkfs_revsvc_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    try {
        test_canonical_hash_and_inventory_builder();
        test_closure_validator_accept_and_reject(tmp);
        test_store_scope_idempotency_cas_and_auth(tmp);
        test_cloud_storage_attach_remount_fencing_and_verify(tmp);
    } catch (const std::exception& e) {
        std::cerr << "UNCAUGHT EXCEPTION: " << e.what() << "\n";
        std::filesystem::remove_all(tmp);
        return 1;
    }
    std::filesystem::remove_all(tmp);
    std::cout << "revsvc_test: ALL PASSED\n";
    return 0;
}
