#include "container.h"
#include "namespace.h"
#include "remote_revision_provider.h"
#include "revision_http.h"
#include "revision_service.h"
#include "revision_wire.h"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace forkfs;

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

void test_wire_json_and_hex() {
    auto empty_h = rev_sha256(Bytes{});
    check(rev_hex_encode(empty_h) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256('') matches NIST vector without null-pointer UB");
    auto h = rev_sha256(to_bytes("abc"));
    check(rev_hex_encode(h) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256('abc') matches NIST vector");
    auto decoded = rev_hex_decode_32("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    check(decoded.has_value() && *decoded == h, "hex_decode_32 roundtrip");
    check(!rev_hex_decode_32("BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD").has_value(),
          "hex_decode_32 rejects uppercase");
    check(!rev_hex_decode_16("0123456789abcdef0123456789abcde").has_value(),
          "hex_decode_16 rejects short input");

    // Strict JSON checks
    auto p1 = rev_parse_json_strict(R"({"a":"hello\nworld","b":[true,false,null],"c":42})");
    check(p1.ok && p1.value.is_object(), "valid JSON parses");
    check(p1.value.as_object().at("a").as_string() == "hello\nworld", "string escape decoded");

    auto dup = rev_parse_json_strict(R"({"a":1,"a":2})");
    check(!dup.ok, "duplicate JSON keys rejected");

    auto trailing = rev_parse_json_strict(R"({"a":1} extra)");
    check(!trailing.ok, "trailing garbage rejected");

    auto ctrl = rev_parse_json_strict("{\"a\":\"\x01\"}");
    check(!ctrl.ok, "unescaped control char rejected");

    forkfs::String deep(100, '[');
    deep.append(100, ']');
    check(!rev_parse_json_strict(deep).ok, "excessive nesting rejected");
}

void test_pack_and_inventory_wire() {
    auto repo = rev_hex_decode_16("0123456789abcdef0123456789abcdef");
    check(repo.has_value(), "valid repo id");
    ObjectId ctx = rev_pack_context_hash(*repo, "upload", "upl_001");
    ObjectId wrong_ctx = rev_pack_context_hash(*repo, "upload", "upl_002");

    Bytes p1 = to_bytes("payload-one");
    Bytes p2 = to_bytes("payload-two-longer");
    ObjectId id1 = Journal::object_id(p1);
    ObjectId id2 = Journal::object_id(p2);

    std::vector<RevPackRecord> recs = {{id1, p1}, {id2, p2}};
    if (recs[1].object_id < recs[0].object_id) std::swap(recs[0], recs[1]);

    Bytes pack = rev_encode_pack(ctx, recs);
    auto ok_dec = rev_decode_and_verify_pack(pack, ctx);
    check(ok_dec.ok && ok_dec.records.size() == 2, "FFPK0001 roundtrip succeeds");
    check(ok_dec.records[0].object_id == recs[0].object_id && ok_dec.records[0].payload == recs[0].payload,
          "FFPK0001 record 0 matches");
    check(ok_dec.records[1].object_id == recs[1].object_id && ok_dec.records[1].payload == recs[1].payload,
          "FFPK0001 record 1 matches");

    // Wrong context rejected
    check(!rev_decode_and_verify_pack(pack, wrong_ctx).ok, "FFPK0001 wrong context rejected");

    // Tampered payload rejected
    Bytes bad_pack = pack;
    bad_pack[pack.size() - 40] ^= 0x01;
    check(!rev_decode_and_verify_pack(bad_pack, ctx).ok, "FFPK0001 tampered payload rejected");

    // Tampered digest rejected
    Bytes bad_digest = pack;
    bad_digest.back() ^= 0x80;
    check(!rev_decode_and_verify_pack(bad_digest, ctx).ok, "FFPK0001 tampered digest rejected");

    // Empty pack rejected (spec requires 1..1024 records)
    bool empty_threw = false;
    try {
        (void)rev_encode_pack(ctx, {});
    } catch (const std::runtime_error&) {
        empty_threw = true;
    }
    check(empty_threw, "empty FFPK0001 rejected");

    // FFIN0001 leaf + branch verification
    auto append_le64 = [](Bytes& out, uint64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<unsigned char>((v >> (8 * i)) & 0xFF));
    };
    auto build_leaf = [&](const forkfs::String& prefix, const std::vector<RevInventoryEntry>& entries) -> Bytes {
        Bytes raw;
        raw.insert(raw.end(), {'F', 'F', 'I', 'N', '0', '0', '0', '1'});
        raw.push_back(0); // leaf
        raw.push_back(static_cast<unsigned char>(prefix.size()));
        for (char c : prefix) raw.push_back(static_cast<unsigned char>(c));
        uint64_t sum_bytes = 0;
        for (const auto& e : entries) sum_bytes += e.payload_len;
        append_le64(raw, entries.size());
        append_le64(raw, sum_bytes);
        uint32_t cnt = static_cast<uint32_t>(entries.size());
        for (int i = 0; i < 4; ++i) raw.push_back(static_cast<unsigned char>((cnt >> (8 * i)) & 0xFF));
        for (const auto& e : entries) {
            raw.insert(raw.end(), e.object_id.begin(), e.object_id.end());
            for (int i = 0; i < 4; ++i) raw.push_back(static_cast<unsigned char>((e.payload_len >> (8 * i)) & 0xFF));
        }
        return raw;
    };

    std::vector<RevInventoryEntry> leaf_entries = {
        {recs[0].object_id, static_cast<uint32_t>(recs[0].payload.size())},
        {recs[1].object_id, static_cast<uint32_t>(recs[1].payload.size())},
    };
    Bytes leaf_raw = build_leaf("", leaf_entries);
    ObjectId leaf_hash = rev_inventory_node_hash(leaf_raw);

    auto ver_leaf = rev_decode_and_verify_inventory_node(leaf_raw, leaf_hash);
    check(ver_leaf.ok && !ver_leaf.node.is_branch && ver_leaf.node.entries.size() == 2 &&
              ver_leaf.node.prefix.empty(),
          "FFIN0001 leaf verifies");
    ObjectId bad_hash = leaf_hash;
    bad_hash[0] ^= 0xFF;
    check(!rev_decode_and_verify_inventory_node(leaf_raw, bad_hash).ok,
          "FFIN0001 wrong node hash rejected");

    // Branch node pointing to two leaves ('0' and 'f')
    ObjectId c0 = rev_sha256(to_bytes("child0"));
    ObjectId cf = rev_sha256(to_bytes("childf"));
    Bytes branch_raw;
    branch_raw.insert(branch_raw.end(), {'F', 'F', 'I', 'N', '0', '0', '0', '1'});
    branch_raw.push_back(1); // branch
    branch_raw.push_back(0); // empty prefix
    append_le64(branch_raw, 2);
    append_le64(branch_raw, recs[0].payload.size() + recs[1].payload.size());
    uint16_t bitmap = (1U << 0) | (1U << 15);
    branch_raw.push_back(static_cast<unsigned char>(bitmap & 0xFF));
    branch_raw.push_back(static_cast<unsigned char>((bitmap >> 8) & 0xFF));
    branch_raw.insert(branch_raw.end(), c0.begin(), c0.end());
    branch_raw.insert(branch_raw.end(), cf.begin(), cf.end());
    ObjectId branch_hash = rev_inventory_node_hash(branch_raw);

    auto ver_branch = rev_decode_and_verify_inventory_node(branch_raw, branch_hash);
    check(ver_branch.ok && ver_branch.node.is_branch && ver_branch.node.child_hashes.size() == 2,
          "FFIN0001 branch verifies");
    check(ver_branch.node.child_hashes[0] == c0 && ver_branch.node.child_hashes[1] == cf,
          "FFIN0001 branch child hashes match");

    // Branch with zero subtree_object_count must be rejected
    Bytes zero_branch;
    zero_branch.insert(zero_branch.end(), {'F', 'F', 'I', 'N', '0', '0', '0', '1', 1, 0});
    append_le64(zero_branch, 0);
    append_le64(zero_branch, 0);
    zero_branch.push_back(1);
    zero_branch.push_back(0);
    zero_branch.insert(zero_branch.end(), c0.begin(), c0.end());
    check(!rev_decode_and_verify_inventory_node(zero_branch, rev_inventory_node_hash(zero_branch)).ok,
          "FFIN0001 branch with zero subtree_object_count rejected");
}

void test_publish_pin_gc_protection_and_local_provider(const std::filesystem::path& tmp) {
    auto dir_a = tmp / "container_a";
    auto dir_b = tmp / "container_b";
    Container::create(dir_a.string());
    Container::create(dir_b.string());

    ObjectId rev1_id{};
    ObjectId rev2_id{};
    ObjectId rev3_id{};
    ObjectId pin_rev1_id{};
    ObjectId pin_rev2_id{};
    forkfs::String persisted_pin_id;

    {
        Container c(dir_a.string());
        Namespace fs(c);
        fs.initialize();
        fs.write("/alpha.txt", to_bytes("alpha-v1-content-12345"));
        forkfs::String r1_hex = fs.snapshot("v1");
        rev1_id = *rev_hex_decode_32(r1_hex);

        fs.write("/beta.txt", to_bytes("beta-v2-content-67890"));
        fs.set_xattr("/beta.txt", "user.tag", to_bytes("v2tag"), Namespace::XattrPolicy::Upsert);
        forkfs::String r2_hex = fs.snapshot("v2");
        rev2_id = *rev_hex_decode_32(r2_hex);

        // Large-ish multi-chunk file in v3
        Bytes big(140 * 1024, 0x5A);
        fs.write("/big.bin", big);
        forkfs::String r3_hex = fs.snapshot("v3");
        rev3_id = *rev_hex_decode_32(r3_hex);

        // LocalRevisionProvider ancestry & closure checks
        LocalRevisionProvider local(c);
        check(local.resolve_revision_selector("v3") == rev3_id, "resolve by name");
        check(local.resolve_revision_selector(r3_hex) == rev3_id, "resolve by 64-hex");

        auto chain = local.ancestor_chain_parent_first(rev3_id);
        check(chain.size() == 3 && chain[0] == rev1_id && chain[1] == rev2_id && chain[2] == rev3_id,
              "parent-first ancestry chain is v1 -> v2 -> v3");

        auto closure3 = local.collect_closure(rev3_id);
        check(closure3.object_count > 3 && closure3.payload_bytes > 140 * 1024,
              "closure includes revision descriptor, manifest, tree, inodes, and chunks");

        // Import entire parent-first chain into empty Container B
        Container cb(dir_b.string());
        LocalRevisionProvider local_b(cb);
        for (const auto& rev : chain) {
            auto cl = local.collect_closure(rev);
            std::vector<ObjectId> ids;
            for (const auto& [oid, _] : cl.objects) ids.push_back(oid);
            auto missing = local_b.filter_missing_objects(ids);
            auto recs = local.read_objects_batch(missing);
            if (!recs.empty()) recs.push_back(recs.front()); // verify duplicate dedup in import_objects
            local_b.import_objects(recs);
        }
        local_b.bind_local_revision("imported-v3", rev3_id);
        // Idempotent re-bind succeeds
        local_b.bind_local_revision("imported-v3", rev3_id);
        // Conflicting bind fails
        bool threw = false;
        try {
            local_b.bind_local_revision("imported-v3", rev1_id);
        } catch (const std::exception&) {
            threw = true;
        }
        check(threw, "conflicting bind_local_revision rejected");

        Namespace fs_b_rev(cb, "imported-v3", true);
        fs_b_rev.verify();
        check(fs_b_rev.read("/alpha.txt") == to_bytes("alpha-v1-content-12345"), "imported alpha matches");
        check(fs_b_rev.get_xattr("/beta.txt", "user.tag") == to_bytes("v2tag"), "imported xattr matches");
        check(fs_b_rev.read("/big.bin") == big, "imported chunked file matches");

        // Regression test: if a file's contents equal the serialized bytes of an untouched FFTRNO01
        // metadata node visited later in DFS, collect_closure() must still expand that tree node
        // and include all of its descendants.
        fs.mkdir("/z_subtree");
        fs.write("/z_subtree/deep1.txt", to_bytes("deep-payload-one"));
        fs.write("/z_subtree/deep2.txt", to_bytes("deep-payload-two"));
        forkfs::String r_base_hex = fs.snapshot("overlap-base");
        ObjectId r_base_id = *rev_hex_decode_32(r_base_hex);
        auto base_closure = local.collect_closure(r_base_id);

        // Mirror every FFTRNO01 node from overlap-base into regular file payloads ("content/..."
        // sorts before "entry/..." and "inode/...", so left-first DFS visits these val_ids first).
        fs.mkdir("/0_mirror");
        int mirror_idx = 0;
        for (const auto& [oid, _] : base_closure.objects) {
            Bytes raw = local.get_object(oid);
            if (raw.size() >= 108 && std::memcmp(raw.data(), "FFTRNO01", 8) == 0) {
                fs.write("/0_mirror/node_" + forkfs::to_string(mirror_idx++), raw);
            }
        }
        check(mirror_idx > 0, "found FFTRNO01 metadata nodes to mirror into file payloads");
        forkfs::String r_ov_hex = fs.snapshot("overlap-tip");
        ObjectId r_ov_id = *rev_hex_decode_32(r_ov_hex);
        auto ov_closure = local.collect_closure(r_ov_id);

        // Import ONLY ov_closure's objects into a brand-new empty container and verify full fidelity.
        auto dir_ov = tmp / "container_overlap";
        Container::create(dir_ov.string());
        Container cov(dir_ov.string());
        LocalRevisionProvider local_ov(cov);
        std::vector<ObjectId> ov_ids;
        ov_ids.reserve(ov_closure.objects.size());
        for (const auto& [oid, _] : ov_closure.objects) ov_ids.push_back(oid);
        local_ov.import_objects(local.read_objects_batch(ov_ids));
        local_ov.bind_local_revision("ov", r_ov_id);
        Namespace fs_ov(cov, "ov", true);
        fs_ov.verify();
        check(fs_ov.read("/z_subtree/deep1.txt") == to_bytes("deep-payload-one"),
              "overlap closure preserved /z_subtree/deep1.txt");
        check(fs_ov.read("/z_subtree/deep2.txt") == to_bytes("deep-payload-two"),
              "overlap closure preserved /z_subtree/deep2.txt");

        // Now test publish_pin GC protection on a detached branch whose world and revision
        // labels are ALL dropped/forgotten so ONLY publish_pin keeps its 2-generation chain alive!
        fs.fork("v1", "ephemeral");
        Namespace fs_eph(c, "ephemeral", false);
        fs_eph.write("/eph1.txt", to_bytes("ephemeral-gen-1-unique-payload"));
        pin_rev1_id = *rev_hex_decode_32(fs_eph.snapshot("eph1"));
        fs_eph.write("/eph2.txt", to_bytes("ephemeral-gen-2-unique-payload"));
        pin_rev2_id = *rev_hex_decode_32(fs_eph.snapshot("eph2"));

        persisted_pin_id = c.acquire_publish_pin(pin_rev2_id);
        auto pins = c.list_publish_pins();
        check(pins.size() == 1 && pins[0].first == persisted_pin_id && pins[0].second == pin_rev2_id,
              "publish pin persisted and listed");

        // Drop the ephemeral world and forget both ephemeral revision labels!
        (void)fs.drop_world("ephemeral");
        (void)fs.forget_revision("eph1");
        (void)fs.forget_revision("eph2");

        // Run ONLINE GC while publish_pin is held
        auto gc_st = c.gc_run();
        check(gc_st.rounds_completed == 1, "online GC completed");

        // Verify pin_rev2 AND its ancestor pin_rev1 and their closures are STILL completely intact!
        auto chain_after_online = local.ancestor_chain_parent_first(pin_rev2_id);
        check(chain_after_online.size() == 3 && chain_after_online[0] == rev1_id &&
                  chain_after_online[1] == pin_rev1_id && chain_after_online[2] == pin_rev2_id,
              "online GC preserved pinned eph2 and ancestor eph1");
        auto cl2_after = local.collect_closure(pin_rev2_id);
        for (const auto& [oid, _] : cl2_after.objects) {
            check(local.has_object(oid), "online GC preserved every object in pinned eph2 closure");
        }
    }

    // Reopen Container A (simulating crash recovery with an unreleased publish_pin)
    {
        Container c(dir_a.string());
        auto pins = c.list_publish_pins();
        check(pins.size() == 1 && pins[0].first == persisted_pin_id && pins[0].second == pin_rev2_id,
              "publish pin survived container reopen");

        // Run OFFLINE GC while publish_pin is held
        (void)c.collect_garbage();

        LocalRevisionProvider local(c);
        auto cl2 = local.collect_closure(pin_rev2_id);
        check(cl2.object_count > 0, "offline GC preserved pinned eph2 closure");
        auto cl1 = local.collect_closure(pin_rev1_id);
        check(cl1.object_count > 0, "offline GC preserved pinned eph2's ancestor eph1 closure");

        // Now release publish_pin and run offline GC — eph2 and eph1 should now be collected!
        c.release_publish_pin(persisted_pin_id);
        check(c.list_publish_pins().empty(), "publish pin removed");
        size_t collected = c.collect_garbage();
        check(collected > 0, "releasing publish pin allows GC to collect forgotten revision objects");
        check(!local.has_revision_descriptor(pin_rev2_id), "forgotten unpinned eph2 collected after pin release");
        check(!local.has_revision_descriptor(pin_rev1_id), "forgotten unpinned eph1 collected after pin release");

        // Verify HydrationPinGuard protects staged streaming objects across online & offline GC!
        Bytes staged_payload = to_bytes("staged-streaming-hydration-object-payload");
        ObjectId staged_id = Journal::object_id(staged_payload);
        {
            HydrationPinGuard hpin(c);
            local.import_objects_pinned({{staged_id, staged_payload}}, hpin.id());
            auto gc_res = c.gc_run();
            check(gc_res.rounds_completed >= 1, "online GC completed with active hydration pin");
            check(local.has_object(staged_id), "online GC preserved hydration-pinned staged object");
            (void)c.collect_garbage();
            check(local.has_object(staged_id), "offline GC preserved hydration-pinned staged object");
        }
        (void)c.collect_garbage();
        check(!local.has_object(staged_id), "unpinned staged object collected after HydrationPinGuard release");
    }
}

void test_read_cache_singleflight_and_lru() {
    ReadCache cache(64); // 64-byte budget

    Bytes a(32, 0x11);
    Bytes b(32, 0x22);
    Bytes c(32, 0x33);
    ObjectId id_a = Journal::object_id(a);
    ObjectId id_b = Journal::object_id(b);
    ObjectId id_c = Journal::object_id(c);

    // 1. Singleflight coalescing across 8 concurrent threads
    std::atomic<int> load_calls{0};
    std::vector<std::thread> threads;
    std::vector<Bytes> results(8);
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&, i]() {
            results[static_cast<size_t>(i)] = cache.get_or_fetch(id_a, [&](const ObjectId&) -> Bytes {
                ++load_calls;
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                return a;
            });
        });
    }
    for (auto& t : threads) t.join();
    check(load_calls.load() == 1, "singleflight coalesced 8 concurrent loads into 1");
    for (const auto& r : results) check(r == a, "all singleflight waiters received verified payload");
    check(cache.stats().coalesced >= 1, "coalesced metric incremented");

    // 2. Hash mismatch rejected and not cached
    bool mismatch_threw = false;
    try {
        (void)cache.get_or_fetch(id_b, [&](const ObjectId&) -> Bytes { return c; }); // wrong bytes for id_b
    } catch (const std::exception&) {
        mismatch_threw = true;
    }
    check(mismatch_threw, "ReadCache rejects loader payload with wrong hash");
    check(!cache.try_get(id_b).has_value(), "corrupt payload not inserted into cache");

    // 3. LRU eviction with 64-byte budget
    cache.put_verified(id_b, b); // cache now has [b, a] = 64 bytes
    check(cache.try_get(id_a).has_value(), "a still present and now MRU: [a, b]");
    cache.put_verified(id_c, c); // evicts b -> [c, a]
    check(!cache.try_get(id_b).has_value(), "LRU victim b evicted");
    check(cache.try_get(id_a).has_value() && cache.try_get(id_c).has_value(), "a and c retained");
    check(cache.stats().evictions >= 1, "eviction counter incremented");
}

void test_http_client_loopback() {
    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    check(srv >= 0, "create loopback test socket");
    int yes = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    check(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind loopback");
    socklen_t alen = sizeof(addr);
    check(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0, "getsockname");
    uint16_t port = ntohs(addr.sin_port);
    check(::listen(srv, 8) == 0, "listen loopback");

    std::thread server([srv]() {
        for (int req_idx = 0; req_idx < 2; ++req_idx) {
            int cli = ::accept(srv, nullptr, nullptr);
            if (cli < 0) break;
            char buf[4096];
            forkfs::String req;
            while (req.find("\r\n\r\n") == forkfs::String::npos) {
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            forkfs::String reply;
            if (req.find("GET /fixed ") != forkfs::String::npos) {
                reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Test: yes\r\nConnection: close\r\n\r\nhello";
            } else {
                reply = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                        "5\r\nchunk\r\n6\r\n-world\r\n0\r\n\r\n";
            }
            size_t off = 0;
            while (off < reply.size()) {
                ssize_t n = ::send(cli, reply.data() + off, reply.size() - off, 0);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
            ::close(cli);
        }
        ::close(srv);
    });

    RevHttpClient client("http://127.0.0.1:" + forkfs::to_string(port));
    auto r1 = client.request("GET", "/fixed");
    check(r1.transport_error.empty() && r1.status == 200, "fixed HTTP GET succeeded");
    check(r1.body == to_bytes("hello"), "fixed body matches");
    check(r1.headers.at("x-test") == "yes", "response header parsed lowercase");

    auto r2 = client.request("GET", "/chunked");
    check(r2.transport_error.empty() && r2.status == 200, "chunked HTTP GET succeeded");
    check(r2.body == to_bytes("chunk-world"), "chunked body decoded");

    server.join();

    // Closed port returns transport_error cleanly
    auto r3 = client.request("GET", "/closed");
    check(!r3.transport_error.empty() && !r3.client_error, "closed port reports retryable transport_error");

    // Request-line & header injection rejected as non-retryable client_error
    auto bad_hdr = client.request("GET", "/ok", {{"X-Bad:Key", "val"}});
    check(!bad_hdr.transport_error.empty() && bad_hdr.client_error, "invalid header name rejected");
    auto bad_path = client.request("GET", "/bad path");
    check(!bad_path.transport_error.empty() && bad_path.client_error, "space in request target rejected");
    bool bad_url_threw = false;
    try {
        (void)rev_parse_http_endpoint("http://127.0.0.1:8080/p?q=1");
    } catch (const std::runtime_error&) {
        bad_url_threw = true;
    }
    check(bad_url_threw, "query string in endpoint URL rejected");

    // Native https:// URL parsing (default port 443, explicit port, IPv6 literal)
    auto https_def = rev_parse_http_endpoint("https://revsvc.example.com/api/");
    check(https_def.tls && https_def.host == "revsvc.example.com" && https_def.port == 443 &&
              https_def.base_path == "/api",
          "https default port and base path parsed");
    auto https_v6 = rev_parse_http_endpoint("https://[::1]:8443");
    check(https_v6.tls && https_v6.host == "::1" && https_v6.port == 8443 && https_v6.base_path.empty(),
          "https IPv6 literal with explicit port parsed");

    // Partial mTLS config and missing CA file fail closed as non-retryable client_error
    RevHttpClient::Options half_mtls;
    half_mtls.client_cert_path = "/nonexistent/client.pem";
    auto r_half = RevHttpClient("https://127.0.0.1:443", half_mtls).request("GET", "/");
    check(!r_half.transport_error.empty() && r_half.client_error,
          "partial mTLS config rejected as client_error");

    RevHttpClient::Options missing_ca;
    missing_ca.ca_cert_path = "/nonexistent/ca-bundle-does-not-exist.pem";
    auto r_ca = RevHttpClient("https://127.0.0.1:443", missing_ca).request("GET", "/");
    check(!r_ca.transport_error.empty() && r_ca.client_error,
          "missing CA bundle rejected as client_error");
}

void test_capabilities_and_async_verify_deadline(const std::filesystem::path& tmp) {
    // Prepare a tiny valid local container + revision to publish.
    auto cpath = tmp / "async_verify_container";
    Container::create(cpath.string());
    Container c(cpath.string());
    Namespace ns(c);
    ns.initialize();
    ns.write("/a.txt", to_bytes("async-verify-test"));
    forkfs::String rev_hex = ns.snapshot("s1");
    auto rev_id_opt = rev_hex_decode_32(rev_hex);
    check(rev_id_opt.has_value(), "decode snapshot revision_id");
    LocalRevisionProvider local(c);
    ClosureSummary closure = local.collect_closure(*rev_id_opt);
    RevDescriptor desc = *rev_decode_descriptor(local.get_object(*rev_id_opt));
    forkfs::String man_hex = rev_hex_encode(desc.manifest_id);
    forkfs::String repo_id = c.repository_id();

    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    check(srv >= 0, "create caps/async test socket");
    int yes = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    check(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind caps/async test");
    socklen_t alen = sizeof(addr);
    check(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0, "getsockname caps/async");
    uint16_t port = ntohs(addr.sin_port);
    check(::listen(srv, 16) == 0, "listen caps/async");

    std::atomic<bool> stop{false};
    std::atomic<bool> drop_codec{false};
    std::atomic<int> status_polls{0};
    std::atomic<int> renew_calls{0};
    auto verify_ready_at = std::chrono::steady_clock::now() + std::chrono::hours(1);
    std::mutex ready_mu;

    std::thread server([&]() {
        auto send_http = [](int cli, int status, const forkfs::String& body) {
            forkfs::String status_text = (status == 200) ? "OK" : (status == 201 ? "Created" : (status == 202 ? "Accepted" : "Error"));
            forkfs::String reply = "HTTP/1.1 " + forkfs::to_string(status) + " " + status_text +
                                "\r\nContent-Type: application/json\r\nContent-Length: " +
                                forkfs::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
            size_t off = 0;
            while (off < reply.size()) {
                ssize_t n = ::send(cli, reply.data() + off, reply.size() - off, 0);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
        };
        while (!stop.load()) {
            int cli = ::accept(srv, nullptr, nullptr);
            if (cli < 0) break;
            if (stop.load()) {
                ::close(cli);
                break;
            }
            char buf[4096];
            forkfs::String req;
            size_t hdr_end = forkfs::String::npos;
            while ((hdr_end = req.find("\r\n\r\n")) == forkfs::String::npos) {
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            if (hdr_end == forkfs::String::npos) {
                ::close(cli);
                continue;
            }
            // Drain Content-Length body if present
            size_t cl = 0;
            forkfs::String hdrs = req.substr(0, hdr_end);
            for (size_t p = 0; p < hdrs.size(); ) {
                size_t nl = hdrs.find("\r\n", p);
                forkfs::String line = (nl == forkfs::String::npos) ? hdrs.substr(p) : hdrs.substr(p, nl - p);
                if (line.rfind("Content-Length:", 0) == 0 || line.rfind("content-length:", 0) == 0) {
                    cl = static_cast<size_t>(std::strtoull(line.c_str() + 15, nullptr, 10));
                }
                if (nl == forkfs::String::npos) break;
                p = nl + 2;
            }
            size_t body_have = req.size() - (hdr_end + 4);
            forkfs::String req_body = req.substr(hdr_end + 4);
            while (body_have < cl) {
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req_body.append(buf, static_cast<size_t>(n));
                body_have += static_cast<size_t>(n);
            }

            forkfs::String first_line = hdrs.substr(0, hdrs.find("\r\n"));
            if (first_line.find("GET /v1/repositories/" + repo_id + "/capabilities ") == 0) {
                forkfs::String packs_arr = drop_codec.load() ? "[]" : "[\"FFPK0001\"]";
                send_http(cli, 200,
                          "{\"protocol\":\"forkfs.revision-service/1\",\"repository_id\":\"" + repo_id +
                              "\",\"codecs\":{\"revisions\":[\"FFREV001\"],\"manifests\":[\"FFTREE01\"],"
                              "\"tree_nodes\":[\"FFTRNO01\"],\"packs\":" + packs_arr +
                              ",\"inventory\":[\"FFIN0001\"]},"
                              "\"limits\":{\"max_object_bytes\":\"131072\",\"max_pack_records\":\"3\","
                              "\"max_pack_payload_bytes\":\"999999999\",\"max_missing_query_ids\":\"5\","
                              "\"max_pin_revisions\":\"2\",\"default_lease_seconds\":\"1\","
                              "\"max_upload_lifetime_seconds\":\"3600\"}}");
            } else if (first_line.find("GET /v1/repositories/" + repo_id + "/revisions/") == 0) {
                send_http(cli, 404, "{\"error\":{\"code\":\"NOT_FOUND\",\"message\":\"missing\",\"retryable\":false}}");
            } else if (first_line.find("POST /v1/repositories/" + repo_id + "/uploads ") == 0) {
                send_http(cli, 201, "{\"upload_id\":\"upl_async\",\"state\":\"open\",\"expires_at\":\"2020-01-01T00:00:00Z\"}");
            } else if (first_line.find("POST /v1/repositories/" + repo_id + "/uploads/upl_async/objects:missing ") == 0) {
                send_http(cli, 200, "{\"missing_object_ids\":[]}");
            } else if (first_line.find("POST /v1/repositories/" + repo_id + "/uploads/upl_async:commit ") == 0) {
                {
                    std::lock_guard<std::mutex> lk(ready_mu);
                    // Stay verifying for 600ms (> 2x io_timeout_ms of 250ms).
                    verify_ready_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
                }
                send_http(cli, 202, "{\"upload_id\":\"upl_async\",\"state\":\"verifying\"}");
            } else if (first_line.find("POST /v1/repositories/" + repo_id + "/uploads/upl_async/renew ") == 0) {
                if (req_body.find("\"lease_seconds\":\"1\"") == forkfs::String::npos) {
                    send_http(cli, 400, "{\"error\":{\"code\":\"INVALID_ARGUMENT\",\"message\":\"missing lease_seconds\",\"retryable\":false}}");
                    ::close(cli);
                    continue;
                }
                ++renew_calls;
                if (status_polls.load() >= 2) {
                    // Simulate race where upload commits just before renew arrives during verification!
                    send_http(cli, 409, "{\"error\":{\"code\":\"UPLOAD_CLOSED\",\"message\":\"already closed\",\"retryable\":false}}");
                } else {
                    send_http(cli, 200, "{\"upload_id\":\"upl_async\",\"expires_at\":\"2020-01-01T00:00:00Z\"}");
                }
            } else if (first_line.find("GET /v1/repositories/" + repo_id + "/uploads/upl_async ") == 0) {
                ++status_polls;
                std::chrono::steady_clock::time_point ready;
                {
                    std::lock_guard<std::mutex> lk(ready_mu);
                    ready = verify_ready_at;
                }
                if (std::chrono::steady_clock::now() < ready) {
                    send_http(cli, 200, "{\"upload_id\":\"upl_async\",\"state\":\"verifying\"}");
                } else {
                    send_http(cli, 200, "{\"upload_id\":\"upl_async\",\"state\":\"committed\"}");
                }
            } else if (first_line.find("POST /v1/repositories/" + repo_id + "/refs/async-ref:cas ") == 0) {
                forkfs::String zero64(64, '0');
                send_http(cli, 200,
                          "{\"ref\":{\"name\":\"async-ref\",\"revision_id\":\"" + rev_hex +
                              "\",\"manifest_id\":\"" + man_hex + "\",\"generation\":\"1\"},"
                              "\"receipt\":{\"receipt_id\":\"rc1\",\"request_id\":\"rq1\",\"repository_id\":\"" +
                              repo_id + "\",\"ref\":\"async-ref\",\"revision_id\":\"" + rev_hex +
                              "\",\"manifest_id\":\"" + man_hex + "\",\"inventory_root\":\"" + zero64 +
                              "\",\"generation\":\"1\",\"durability\":\"service-committed\",\"committed_at\":\"2026-12-13T00:00:00Z\"}}");
            } else {
                send_http(cli, 404, "{\"error\":{\"code\":\"NOT_FOUND\",\"message\":\"unexpected\",\"retryable\":false}}");
            }
            ::close(cli);
        }
    });

    // 1. Verify unsupported codec is rejected during capability negotiation
    drop_codec.store(true);
    {
        RemoteServiceConfig bad_cfg;
        bad_cfg.endpoint = "http://127.0.0.1:" + forkfs::to_string(port);
        bad_cfg.repository_id = repo_id;
        RemoteRevisionProvider bad_remote(bad_cfg);
        bool codec_rejected = false;
        try {
            (void)bad_remote.negotiate_capabilities();
        } catch (const RevisionServiceError& e) {
            codec_rejected = (e.code == "UNSUPPORTED_CODEC");
        }
        check(codec_rejected, "missing required codec rejected with UNSUPPORTED_CODEC");
    }

    // 2. Verify negotiated limits clamp oversize values & preserve smaller server limits
    drop_codec.store(false);
    RemoteServiceConfig cfg;
    cfg.endpoint = "http://127.0.0.1:" + forkfs::to_string(port);
    cfg.repository_id = repo_id;
    cfg.io_timeout_ms = 250;     // intentionally shorter than the 600ms async verification!
    cfg.verify_timeout_ms = 0;   // default: poll until terminal state up to server upload lifetime
    RemoteRevisionProvider remote(cfg);

    ServiceLimits lim = remote.negotiate_capabilities();
    check(lim.max_object_bytes == 131072, "negotiated max_object_bytes honored");
    check(lim.max_pack_records == 3, "negotiated max_pack_records honored");
    check(lim.max_pack_payload_bytes == kRevMaxPackPayloadBytes, "oversize max_pack_payload_bytes clamped to client cap");
    check(lim.max_missing_query_ids == 5, "negotiated max_missing_query_ids honored");
    check(lim.max_pin_revisions == 2, "negotiated max_pin_revisions honored");

    // 3. Verify async 202 commit outlasting io_timeout_ms (600ms > 250ms) succeeds!
    PublishOptions popts;
    popts.revision_selector = "s1";
    popts.ref_name = "async-ref";
    PublishResult pres = remote.publish_revision(local, popts);
    check(pres.ref.revision_id == *rev_id_opt, "async 202 commit outlasting io_timeout_ms succeeded");
    check(status_polls.load() >= 2, "polled GET /uploads/{id} multiple times");
    check(renew_calls.load() >= 1, "renewed upload lease during async verification");

    // 4. Verify explicit short verify_timeout_ms triggers UPLOAD_VERIFY_TIMEOUT
    {
        status_polls.store(0);
        RemoteServiceConfig short_cfg = cfg;
        short_cfg.verify_timeout_ms = 120; // shorter than 600ms mock verification delay
        RemoteRevisionProvider short_remote(short_cfg);
        bool timed_out = false;
        try {
            (void)short_remote.publish_revision(local, popts);
        } catch (const RevisionServiceError& e) {
            timed_out = (e.code == "UPLOAD_VERIFY_TIMEOUT");
        }
        check(timed_out, "explicit verify_timeout_ms fires UPLOAD_VERIFY_TIMEOUT when exceeded");
    }

    // Wake accept() cleanly while srv is still open, then join before closing srv.
    stop.store(true);
    int wake = ::socket(AF_INET, SOCK_STREAM, 0);
    if (wake >= 0) {
        (void)::connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::close(wake);
    }
    server.join();
    ::close(srv);
}

void test_named_remotes_persistence_and_gc(const std::filesystem::path& tmp) {
    auto cpath = tmp / "named_remotes_container";
    Container::create(cpath.string());
    forkfs::String repo_id;
    {
        Container c(cpath.string());
        repo_id = c.repository_id();
        check(c.list_remotes().empty(), "fresh container has no remotes");

        c.set_remote("origin", "http://127.0.0.1:8080/");
        c.set_remote("backup", "http://10.0.0.5:9090/rev/", "0123456789abcdef0123456789abcdef");

        auto o = c.get_remote("origin");
        check(o.has_value() && o->endpoint == "http://127.0.0.1:8080" && o->repository_id == repo_id,
              "origin remote normalized trailing slash and defaulted repo_id");
        auto b = c.get_remote("backup");
        check(b.has_value() && b->endpoint == "http://10.0.0.5:9090/rev" &&
                  b->repository_id == "0123456789abcdef0123456789abcdef",
              "backup remote stored custom repo_id");

        // Reject invalid inputs
        bool bad_name = false;
        try { c.set_remote("../bad", "http://127.0.0.1:8080"); } catch (const std::runtime_error&) { bad_name = true; }
        check(bad_name, "reject path traversal remote name");

        bool bad_ep = false;
        try { c.set_remote("x", "ftp://127.0.0.1:8080"); } catch (const std::runtime_error&) { bad_ep = true; }
        check(bad_ep, "reject non-http remote endpoint");

        bool bad_cred = false;
        try { c.set_remote("x", "http://user:pass@127.0.0.1:8080"); } catch (const std::runtime_error&) { bad_cred = true; }
        check(bad_cred, "reject embedded credentials in remote endpoint");

        bool bad_repo = false;
        try { c.set_remote("x", "http://127.0.0.1:8080", "nothex"); } catch (const std::runtime_error&) { bad_repo = true; }
        check(bad_repo, "reject non-32-hex repo_id");

        // Survives verify(), online gc_run(), and offline collect_garbage()
        c.verify();
        (void)c.gc_run();
        (void)c.collect_garbage();
        c.verify();
    }

    // Reopen and verify persistence + removal
    {
        Container c(cpath.string());
        auto list = c.list_remotes();
        check(list.size() == 2 && list[0].name == "backup" && list[1].name == "origin",
              "named remotes persisted across reopen and GC");
        c.remove_remote("backup");
        check(!c.get_remote("backup").has_value() && c.list_remotes().size() == 1, "remove_remote deleted backup");
        bool missing_threw = false;
        try { c.remove_remote("backup"); } catch (const std::runtime_error&) { missing_threw = true; }
        check(missing_threw, "removing missing remote throws");
    }
}

void test_remote_tree_reader_cache_sparse_and_offline(const std::filesystem::path& tmp) {
    // Build a local revision containing an inline file, a symlink, and a chunked sparse file with a hole.
    auto cpath = tmp / "tree_reader_src";
    Container::create(cpath.string());
    Container c(cpath.string());
    Namespace ns(c);
    ns.initialize();
    ns.mkdir("/dir");
    ns.write("/dir/inline.txt", to_bytes("hello-zero-hydration"));
    ns.symlink("/dir/inline.txt", "/dir/link.txt");
    // Create a 3-chunk (192 KiB) file, punch a full 64 KiB hole in chunk 1!
    Bytes chunk_a(65536, 'A');
    Bytes chunk_b(65536, 'B');
    Bytes chunk_c(65536, 'C');
    ns.write("/dir/sparse.bin", {});
    ns.write_at("/dir/sparse.bin", 0, chunk_a);
    ns.write_at("/dir/sparse.bin", 65536, chunk_b);
    ns.write_at("/dir/sparse.bin", 131072, chunk_c);
    ns.punch_hole("/dir/sparse.bin", 65536, 65536);
    forkfs::String rev_hex = ns.snapshot("v1");
    ObjectId rev_id = *rev_hex_decode_32(rev_hex);
    forkfs::String repo_id = c.repository_id();
    RepoIdBytes repo_bytes = *rev_hex_decode_16(repo_id);

    // Extract the complete closure into an in-memory map served over loopback HTTP.
    LocalRevisionProvider local(c);
    ClosureSummary closure = local.collect_closure(rev_id);
    std::map<ObjectId, Bytes> objs;
    for (const auto& [oid, _] : closure.objects) {
        objs.emplace(oid, local.get_object(oid));
    }

    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    check(srv >= 0, "create tree reader mock socket");
    int yes = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    check(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind tree reader mock");
    socklen_t alen = sizeof(addr);
    check(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0, "getsockname tree reader mock");
    uint16_t port = ntohs(addr.sin_port);
    check(::listen(srv, 16) == 0, "listen tree reader mock");

    std::atomic<bool> stop{false};
    std::atomic<int> batch_gets{0};
    std::atomic<bool> fail_next_batch{false};

    std::thread server([&]() {
        auto send_raw = [](int cli, int status, const forkfs::String& ctype, const Bytes& body) {
            forkfs::String st = (status == 200) ? "OK" : (status == 201 ? "Created" : "Error");
            forkfs::String hdr = "HTTP/1.1 " + forkfs::to_string(status) + " " + st +
                              "\r\nContent-Type: " + ctype +
                              "\r\nContent-Length: " + forkfs::to_string(body.size()) +
                              "\r\nConnection: close\r\n\r\n";
            Bytes wire(hdr.begin(), hdr.end());
            wire.insert(wire.end(), body.begin(), body.end());
            size_t off = 0;
            while (off < wire.size()) {
                ssize_t n = ::send(cli, wire.data() + off, wire.size() - off, 0);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
        };
        while (!stop.load()) {
            int cli = ::accept(srv, nullptr, nullptr);
            if (cli < 0) break;
            if (stop.load()) { ::close(cli); break; }
            char buf[4096];
            forkfs::String req;
            size_t hdr_end = forkfs::String::npos;
            while ((hdr_end = req.find("\r\n\r\n")) == forkfs::String::npos) {
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            if (hdr_end == forkfs::String::npos) { ::close(cli); continue; }
            size_t cl = 0;
            forkfs::String hdrs = req.substr(0, hdr_end);
            for (size_t p = 0; p < hdrs.size();) {
                size_t nl = hdrs.find("\r\n", p);
                forkfs::String line = (nl == forkfs::String::npos) ? hdrs.substr(p) : hdrs.substr(p, nl - p);
                if (line.rfind("Content-Length:", 0) == 0 || line.rfind("content-length:", 0) == 0) {
                    cl = static_cast<size_t>(std::strtoull(line.c_str() + 15, nullptr, 10));
                }
                if (nl == forkfs::String::npos) break;
                p = nl + 2;
            }
            forkfs::String req_body = req.substr(hdr_end + 4);
            while (req_body.size() < cl) {
                ssize_t n = ::recv(cli, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req_body.append(buf, static_cast<size_t>(n));
            }
            forkfs::String first_line = hdrs.substr(0, hdrs.find("\r\n"));
            if (first_line.find("GET /v1/repositories/" + repo_id + "/capabilities ") == 0) {
                forkfs::String body = "{\"protocol\":\"forkfs.revision-service/1\",\"repository_id\":\"" + repo_id +
                    "\",\"codecs\":{\"revisions\":[\"FFREV001\"],\"manifests\":[\"FFTREE01\"],"
                    "\"tree_nodes\":[\"FFTRNO01\"],\"packs\":[\"FFPK0001\"],\"inventory\":[\"FFIN0001\"]},"
                    "\"limits\":{\"max_object_bytes\":\"262144\",\"max_pack_records\":\"1024\","
                    "\"max_pack_payload_bytes\":\"16777216\",\"max_missing_query_ids\":\"4096\","
                    "\"max_pin_revisions\":\"64\",\"default_lease_seconds\":\"900\",\"max_lease_seconds\":\"3600\"}}";
                send_raw(cli, 200, "application/json", to_bytes(body));
            } else if (first_line.find("POST /v1/repositories/" + repo_id + "/pins ") == 0) {
                send_raw(cli, 201, "application/json", to_bytes("{\"pin_id\":\"pin_ro_1\",\"expires_at\":\"2099-01-01T00:00:00Z\"}"));
            } else if (first_line.find("DELETE /v1/repositories/" + repo_id + "/pins/") == 0) {
                send_raw(cli, 200, "application/json", to_bytes("{\"released\":true}"));
            } else if (first_line.find("POST /v1/repositories/" + repo_id + "/objects:batch-get ") == 0) {
                if (fail_next_batch.load()) {
                    send_raw(cli, 503, "application/json",
                             to_bytes("{\"error\":{\"code\":\"STORAGE_OFFLINE\",\"message\":\"offline\",\"retryable\":false}}"));
                } else {
                    ++batch_gets;
                    auto parsed = rev_parse_json_strict(req_body);
                    const auto& o = parsed.value.as_object();
                    const auto& scope = o.at("scope").as_object();
                    forkfs::String skind = scope.count("pin_id") ? "pin" : "revision";
                    forkfs::String sid = scope.count("pin_id") ? scope.at("pin_id").as_string()
                                                            : scope.at("revision_id").as_string();
                    std::vector<RevPackRecord> recs;
                    for (const auto& item : o.at("object_ids").as_array()) {
                        ObjectId oid = *rev_hex_decode_32(item.as_string());
                        recs.push_back({oid, objs.at(oid)});
                    }
                    ObjectId ctx = rev_pack_context_hash(repo_bytes, skind, sid);
                    Bytes pack = rev_encode_pack(ctx, recs);
                    send_raw(cli, 200, "application/vnd.forkfs.pack.v1", pack);
                }
            } else {
                send_raw(cli, 404, "application/json", to_bytes("{\"error\":{\"code\":\"NOT_FOUND\",\"message\":\"nope\"}}"));
            }
            ::close(cli);
        }
    });

    RemoteServiceConfig cfg;
    cfg.endpoint = "http://127.0.0.1:" + forkfs::to_string(port);
    cfg.repository_id = repo_id;
    cfg.max_retries = 0;
    RemoteRevisionProvider remote(cfg);

    // 1. Cold read: list, stat/lstat, inline file, symlink follow, sparse chunked file!
    {
        RemoteTreeReader reader(remote, rev_id);
        auto entries = reader.list_dir("/dir");
        check(entries.size() == 3 && entries[0] == "inline.txt" &&
                  entries[1] == "link.txt" && entries[2] == "sparse.bin",
              "zero-hydration list_dir returns sorted entries");
        auto st_link = reader.stat("/dir/link.txt", false);
        check(st_link.symlink && st_link.symlink_target == "/dir/inline.txt",
              "zero-hydration lstat returns symlink target");
        auto st_target = reader.stat("/dir/link.txt", true);
        check(!st_target.symlink && st_target.size == 20, "zero-hydration stat follows symlink");
        check(reader.read_file("/dir/link.txt") == to_bytes("hello-zero-hydration"),
              "zero-hydration read_file follows symlink and decodes inline content");

        // Read across chunk 0 ('A'), sparse hole chunk 1 (0x00), and chunk 2 ('C')
        Bytes slice = reader.read_file("/dir/sparse.bin", 65530, 65548);
        check(slice.size() == 65548, "sparse slice exact length");
        for (size_t i = 0; i < 6; ++i) check(slice[i] == 'A', "chunk 0 tail matches A");
        for (size_t i = 6; i < 6 + 65536; ++i) check(slice[i] == 0, "punched sparse hole reads as zero");
        for (size_t i = 6 + 65536; i < slice.size(); ++i) check(slice[i] == 'C', "chunk 2 head matches C");
        check(reader.stats().remote_fetches > 0, "cold read fetched objects from server");
    }

    // 2. Warm read on same RemoteRevisionProvider -> 100% ReadCache hit, ZERO batch-get HTTP calls!
    int gets_before_warm = batch_gets.load();
    {
        RemoteTreeReader warm(remote, rev_id);
        check(warm.read_file("/dir/inline.txt") == to_bytes("hello-zero-hydration"), "warm inline read");
        check(warm.read_file("/dir/sparse.bin", 65530, 65548).size() == 65548, "warm sparse read");
        check(batch_gets.load() == gets_before_warm, "warm read served 100% from ReadCache with 0 network fetches");
        check(warm.stats().remote_fetches == 0 && warm.stats().cache_hits > 0, "warm stats reflect cache hits");
    }

    // 3. Offline / backend failure on uncached provider MUST throw RevisionServiceError, NEVER fake ENOENT or zero hole!
    {
        fail_next_batch.store(true);
        RemoteRevisionProvider cold_remote(cfg);
        bool got_service_err = false;
        try {
            RemoteTreeReader r(cold_remote, rev_id);
            (void)r.read_file("/dir/sparse.bin", 0, 16);
        } catch (const RevisionServiceError& e) {
            got_service_err = (e.code == "STORAGE_OFFLINE");
        }
        check(got_service_err, "offline remote error propagates RevisionServiceError instead of ENOENT/zero hole");
    }

    stop.store(true);
    int wake = ::socket(AF_INET, SOCK_STREAM, 0);
    if (wake >= 0) {
        (void)::connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::close(wake);
    }
    server.join();
    ::close(srv);
}

void test_publish_jobs_and_receipts_persistence_gc_and_recovery(const std::filesystem::path& tmp) {
    auto dir = tmp / "publish_jobs_repo";
    ObjectId rev_reconcile{};
    ObjectId rev_cancel{};
    ObjectId rev_conflict{};
    forkfs::String repo_id;

    // 1. Container persistence + JSON roundtrip + survive reopen & offline GC
    Container::create(dir.string());
    {
        Container c(dir.string());
        repo_id = c.repository_id();
        Namespace ns(c);
        ns.initialize();
        ns.write("/a.txt", to_bytes("reconcile-payload"));
        rev_reconcile = *rev_hex_decode_32(ns.snapshot("r_reconcile"));

        ns.write("/b.txt", to_bytes("cancel-payload"));
        rev_cancel = *rev_hex_decode_32(ns.snapshot("r_cancel"));

        ns.write("/c.txt", to_bytes("conflict-payload"));
        rev_conflict = *rev_hex_decode_32(ns.snapshot("r_conflict"));

        PublishJobRecord sample;
        sample.job_id = "job_sample_01";
        sample.state = "PINNED";
        sample.endpoint = "http://127.0.0.1:8080";
        sample.remote_name = "origin";
        sample.repository_id = repo_id;
        sample.ref_name = "main";
        sample.revision_id = rev_reconcile;
        sample.expected_generation = 42;
        sample.idempotency_key = "ikey-sample-01";
        sample.publish_pin_id = "pin_01";
        sample.created_at = "2026-12-20T00:00:00Z";
        sample.updated_at = "2026-12-20T00:00:01Z";
        auto parsed = PublishJobRecord::from_json(sample.to_json());
        check(parsed.job_id == sample.job_id && parsed.expected_generation == 42 &&
                  parsed.revision_id == sample.revision_id && parsed.remote_name == "origin",
              "PublishJobRecord JSON roundtrip");

        c.put_publish_job(sample.job_id, rev_serialize_json(sample.to_json()));
        c.put_publish_receipt("rcpt_sample_01", R"({"receipt_id":"rcpt_sample_01","ref":"main"})");
        c.put_publish_receipt("receipt:123/abc+xyz=", R"({"receipt_id":"receipt:123/abc+xyz=","ref":"main"})");
        // Same opaque receipt_id across two distinct remote destinations MUST NOT overwrite each other!
        c.put_publish_receipt("rcpt_shared", R"({"receipt_id":"rcpt_shared","ref":"dest1"})", "dest1-scope");
        c.put_publish_receipt("rcpt_shared", R"({"receipt_id":"rcpt_shared","ref":"dest2"})", "dest2-scope");
        auto r_d1 = c.get_publish_receipt("rcpt_shared", "dest1-scope");
        auto r_d2 = c.get_publish_receipt("rcpt_shared", "dest2-scope");
        check(r_d1.has_value() && r_d1->find("dest1") != forkfs::String::npos &&
                  r_d2.has_value() && r_d2->find("dest2") != forkfs::String::npos,
              "destination-scoped receipts with identical receipt_id stay isolated");
        check(c.get_publish_job("job_sample_01").has_value(), "get_publish_job finds saved job");
        check(c.get_publish_receipt("rcpt_sample_01").has_value(), "get_publish_receipt finds saved receipt");
        check(c.get_publish_receipt("receipt:123/abc+xyz=").has_value(),
              "get_publish_receipt accepts protocol-valid opaque ASCII receipt IDs");
        bool saw_opaque = false;
        int shared_count = 0;
        for (const auto& [rid, _] : c.list_publish_receipts()) {
            if (rid == "receipt:123/abc+xyz=") saw_opaque = true;
            if (rid == "rcpt_shared") ++shared_count;
        }
        check(saw_opaque, "list_publish_receipts decodes opaque ASCII receipt IDs");
        check(shared_count == 2, "list_publish_receipts returns both destination-scoped receipts");
    }

    // Reopen, GC, verify persistence
    {
        Container c(dir.string());
        (void)c.collect_garbage();
        Namespace(c).verify();
        check(c.get_publish_job("job_sample_01").has_value(), "publish job survives reopen and GC");
        check(c.get_publish_receipt("rcpt_sample_01").has_value(), "publish receipt survives reopen and GC");
        c.delete_publish_job("job_sample_01");
        check(!c.get_publish_job("job_sample_01").has_value(), "deleted publish job gone");
    }

    // 2. Embedded loopback server simulating:
    //    (a) CAS response lost after commit -> resume reconciles receipt without re-uploading, pin survives GC!
    //    (b) Upload pack 503 -> cancel calls DELETE /uploads/{id} and releases pin!
    //    (c) 409 REF_CONFLICT -> non-retryable failure immediately releases pin!
    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    check(srv >= 0, "publish job test socket created");
    int opt = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    check(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind publish job server");
    socklen_t alen = sizeof(addr);
    check(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0, "getsockname");
    uint16_t port = ntohs(addr.sin_port);
    check(::listen(srv, 16) == 0, "listen");

    std::atomic<bool> stop{false};
    std::atomic<bool> drop_cas_once{true};
    std::atomic<bool> timeout_cas_before_commit_once{false};
    std::atomic<bool> corrupt_cas_json_once{false};
    std::atomic<bool> fail_pack_once{false};
    std::atomic<bool> conflict_cas_once{false};
    std::atomic<bool> expired_upload_once{false};
    std::atomic<bool> unauth_caps_once{false};
    std::atomic<bool> hold_caps{false};
    std::atomic<bool> caps_entered{false};
    std::atomic<bool> hold_delete_upload{false};
    std::atomic<bool> delete_upload_entered{false};
    std::atomic<int> uploads_created{0};
    std::atomic<int> uploads_aborted{0};
    forkfs::String committed_receipt_json;
    forkfs::String committed_ikey;
    forkfs::String committed_rev_hex;
    std::mutex srv_mu;
    std::mutex delete_hold_mu;
    std::condition_variable delete_hold_cv;

    std::thread server([&]() {
        while (!stop.load()) {
            int cfd = ::accept(srv, nullptr, nullptr);
            if (cfd < 0) continue;
            forkfs::String req;
            char buf[4096];
            size_t hdr_end = forkfs::String::npos;
            while ((hdr_end = req.find("\r\n\r\n")) == forkfs::String::npos) {
                ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            if (hdr_end == forkfs::String::npos) {
                ::close(cfd);
                continue;
            }
            size_t cl = 0;
            {
                forkfs::String hdrs = req.substr(0, hdr_end);
                size_t pos = hdrs.find("Content-Length:");
                if (pos == forkfs::String::npos) pos = hdrs.find("content-length:");
                if (pos != forkfs::String::npos) {
                    size_t eol = hdrs.find("\r\n", pos);
                    cl = static_cast<size_t>(std::stoull(std::string(hdrs.substr(pos + 15, eol - pos - 15))));
                }
            }
            while (req.size() < hdr_end + 4 + cl) {
                ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
            }
            forkfs::String line = req.substr(0, req.find("\r\n"));
            size_t sp1 = line.find(' ');
            size_t sp2 = line.find(' ', sp1 + 1);
            forkfs::String method = line.substr(0, sp1);
            forkfs::String target = line.substr(sp1 + 1, sp2 - sp1 - 1);
            forkfs::String body = req.substr(hdr_end + 4, cl);

            auto get_hdr = [&](const forkfs::String& name) -> forkfs::String {
                forkfs::String hdrs = req.substr(0, hdr_end);
                size_t p = hdrs.find(name + ":");
                if (p == forkfs::String::npos) return {};
                size_t v0 = p + name.size() + 1;
                while (v0 < hdrs.size() && hdrs[v0] == ' ') ++v0;
                size_t v1 = hdrs.find("\r\n", v0);
                return hdrs.substr(v0, v1 - v0);
            };

            auto send_json = [&](int status, const forkfs::String& j) {
                forkfs::String resp = "HTTP/1.1 " + forkfs::to_string(status) + " OK\r\n"
                                   "Content-Type: application/json\r\n"
                                   "Content-Length: " + forkfs::to_string(j.size()) + "\r\n"
                                   "Connection: close\r\n\r\n" + j;
                (void)::send(cfd, resp.data(), resp.size(), 0);
            };

            std::lock_guard<std::mutex> lk(srv_mu);
            if (method == "GET" && target.ends_with("/capabilities")) {
                if (hold_caps.load()) {
                    caps_entered.store(true);
                    delete_hold_cv.notify_all();
                    std::unique_lock<std::mutex> hlk(delete_hold_mu);
                    delete_hold_cv.wait(hlk, [&] { return !hold_caps.load() || stop.load(); });
                }
                if (unauth_caps_once.exchange(false)) {
                    send_json(401, R"({"error":{"code":"UNAUTHORIZED","message":"expired token","retryable":false}})");
                } else {
                    send_json(200,
                              "{\"protocol\":\"forkfs.revision-service/1\",\"repository_id\":\"" + repo_id +
                                  "\",\"profiles\":[\"revision-closure/1\"],"
                                  "\"codecs\":{\"revisions\":[\"FFREV001\"],\"manifests\":[\"FFTREE01\"],"
                                  "\"tree_nodes\":[\"FFTRNO01\"],\"inodes\":[\"FFINOD01\",\"FFINOD02\",\"FFINOD03\","
                                  "\"FFINOD04\",\"FFINOD05\"],\"packs\":[\"FFPK0001\"],\"inventory\":[\"FFIN0001\"]},"
                                  "\"limits\":{\"max_object_bytes\":\"67108864\",\"max_pack_records\":\"1024\","
                                  "\"max_pack_payload_bytes\":\"16777216\",\"max_missing_query_ids\":\"1000\","
                                  "\"max_pin_revisions\":\"32\",\"default_lease_seconds\":\"900\","
                                  "\"max_lease_seconds\":\"3600\",\"max_upload_lifetime_seconds\":\"86400\","
                                  "\"idempotency_ttl_seconds\":\"2592000\"},"
                                  "\"durability_class\":\"service-committed\",\"gc_mode\":\"dry-run-only\","
                                  "\"storage\":{\"state\":\"ready\",\"mode\":\"read_write\","
                                  "\"mount_generation\":\"1\",\"server_incarnation\":\"1\"}}");
                }
            } else if (method == "GET" && target.find("/receipts?") != forkfs::String::npos) {
                if (!committed_receipt_json.empty() && target.find(committed_ikey) != forkfs::String::npos) {
                    send_json(200, committed_receipt_json);
                } else {
                    send_json(404, R"({"error":{"code":"NOT_FOUND","message":"no receipt","retryable":false}})");
                }
            } else if (method == "GET" && target.find("/refs/") != forkfs::String::npos) {
                if (!committed_rev_hex.empty()) {
                    send_json(200,
                              "{\"name\":\"main\",\"revision_id\":\"" + committed_rev_hex +
                                  "\",\"manifest_id\":\"" + forkfs::String(64, 'a') +
                                  "\",\"generation\":\"1\",\"updated_at\":\"2026-12-20T00:00:05Z\","
                                  "\"publisher\":\"test\",\"durability\":\"service-committed\"}");
                } else {
                    send_json(404, R"({"error":{"code":"NOT_FOUND","message":"no ref","retryable":false}})");
                }
            } else if (method == "GET" && target.find("/revisions/") != forkfs::String::npos) {
                send_json(404, R"({"error":{"code":"NOT_FOUND","message":"not yet uploaded","retryable":false}})");
            } else if (method == "POST" && target.ends_with("/uploads")) {
                int id = ++uploads_created;
                if (expired_upload_once.exchange(false)) {
                    send_json(201, "{\"upload_id\":\"upl_expired_" + forkfs::to_string(id) +
                                       "\",\"state\":\"expired\",\"expires_at\":\"2020-01-01T00:00:00Z\"}");
                } else {
                    send_json(201, "{\"upload_id\":\"upl_" + forkfs::to_string(id) +
                                       "\",\"state\":\"open\",\"expires_at\":\"2099-01-01T00:00:00Z\"}");
                }
            } else if (method == "POST" && target.ends_with("/renew")) {
                send_json(200, R"({"expires_at":"2099-01-01T00:00:00Z"})");
            } else if (method == "POST" && target.ends_with("/objects:missing")) {
                auto jp = rev_parse_json_strict(body);
                forkfs::String ids = jp.ok ? rev_serialize_json(jp.value.as_object().at("object_ids")) : "[]";
                send_json(200, "{\"missing_object_ids\":" + ids + "}");
            } else if (method == "POST" && target.ends_with("/packs")) {
                if (fail_pack_once.exchange(false)) {
                    send_json(503, R"({"error":{"code":"TRANSIENT_IO","message":"simulated pack drop","retryable":true}})");
                } else {
                    send_json(200, R"({"accepted_objects":"1"})");
                }
            } else if (method == "POST" && target.ends_with(":commit")) {
                send_json(200,
                          "{\"revision_id\":\"" + rev_hex_encode(rev_reconcile) +
                              "\",\"manifest_id\":\"" + forkfs::String(64, 'a') +
                              "\",\"parent_revision_id\":null,\"source_sequence\":\"1\","
                              "\"object_count\":\"1\",\"payload_bytes\":\"1\","
                              "\"inventory_root\":\"" + forkfs::String(64, 'b') +
                              "\",\"verified_at\":\"2026-12-20T00:00:05Z\"}");
            } else if (method == "POST" && target.ends_with(":cas")) {
                if (timeout_cas_before_commit_once.exchange(false)) {
                    // Simulates CAS timing out while still in flight on the server (no receipt or ref update yet).
                    send_json(504, R"({"error":{"code":"GATEWAY_TIMEOUT","message":"cas still in flight","retryable":true}})");
                } else if (conflict_cas_once.exchange(false)) {
                    send_json(409, R"({"error":{"code":"REF_CONFLICT","message":"gen mismatch","retryable":false}})");
                } else {
                    auto jp = rev_parse_json_strict(body);
                    forkfs::String rhex = jp.value.as_object().at("revision_id").as_string();
                    forkfs::String ikey = get_hdr("Idempotency-Key");
                    forkfs::String rcpt =
                        "{\"receipt_id\":\"rcpt_001\",\"request_id\":\"" + ikey +
                        "\",\"repository_id\":\"" + repo_id +
                        "\",\"ref\":\"main\",\"revision_id\":\"" + rhex +
                        "\",\"manifest_id\":\"" + forkfs::String(64, 'a') +
                        "\",\"inventory_root\":\"" + forkfs::String(64, 'b') +
                        "\",\"generation\":\"1\",\"durability\":\"service-committed\","
                        "\"committed_at\":\"2026-12-20T00:00:05Z\"}";
                    committed_receipt_json = rcpt;
                    committed_ikey = ikey;
                    committed_rev_hex = rhex;
                    if (drop_cas_once.exchange(false)) {
                        send_json(503, R"({"error":{"code":"TRANSIENT_DROP","message":"response lost after commit","retryable":true}})");
                    } else if (corrupt_cas_json_once.exchange(false)) {
                        // Simulates a non-retryable 502/parse failure AFTER the service committed CAS!
                        send_json(200, "not-valid-json-after-cas-commit");
                    } else {
                        send_json(200,
                                  "{\"ref\":{\"name\":\"main\",\"revision_id\":\"" + rhex +
                                      "\",\"manifest_id\":\"" + forkfs::String(64, 'a') +
                                      "\",\"generation\":\"1\",\"updated_at\":\"2026-12-20T00:00:05Z\","
                                      "\"publisher\":\"test\",\"durability\":\"service-committed\"},"
                                      "\"receipt\":" + rcpt + "}");
                    }
                }
            } else if (method == "DELETE" && target.find("/uploads/") != forkfs::String::npos) {
                ++uploads_aborted;
                if (hold_delete_upload.load()) {
                    delete_upload_entered.store(true);
                    delete_hold_cv.notify_all();
                    std::unique_lock<std::mutex> hlk(delete_hold_mu);
                    delete_hold_cv.wait(hlk, [&] { return !hold_delete_upload.load() || stop.load(); });
                }
                forkfs::String resp = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)::send(cfd, resp.data(), resp.size(), 0);
            } else {
                send_json(404, R"({"error":{"code":"NOT_FOUND","message":"unhandled","retryable":false}})");
            }
            ::close(cfd);
        }
    });

    RemoteServiceConfig cfg;
    cfg.endpoint = "http://127.0.0.1:" + forkfs::to_string(port);
    cfg.repository_id = repo_id;
    cfg.max_retries = 0;
    RemoteRevisionProvider remote(cfg);

    // (a) CAS response lost after server commit -> pin survives forget + GC -> resume reconciles receipt!
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        PublishOptions opts;
        opts.revision_selector = "r_reconcile";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-reconcile-test";
        bool failed = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            failed = (e.code == "TRANSIENT_DROP");
        }
        check(failed, "simulated CAS response drop throws retryable error");

        auto jobs = c.list_publish_jobs();
        check(jobs.size() == 1, "failed publish job persisted");
        auto job = PublishJobRecord::from_json(rev_parse_json_strict(jobs[0].second).value);
        check(job.state == "FAILED" && !job.publish_pin_id.empty(),
              "retryable publish failure keeps publish_pin alive");
        check(c.list_publish_pins().size() == 1, "active publish_pin protects revision");

        // Forget local revision label and run GC: publish_pin must keep revision alive!
        Namespace(c).forget_revision("r_reconcile");
        (void)c.collect_garbage();
        check(local.has_complete_revision_closure(rev_reconcile),
              "publish_pin protects failed job revision across offline GC");

        // Cancelling a job whose CAS outcome is uncertain without reaching the service MUST fail
        // and preserve both FAILED state and publish_pin.
        bool cancel_offline_rejected = false;
        try {
            (void)RemoteRevisionProvider::cancel_publish_job(c, job.job_id, nullptr);
        } catch (const std::runtime_error&) {
            cancel_offline_rejected = true;
        }
        check(cancel_offline_rejected, "cancel_publish_job rejects uncertain CAS when remote is unavailable");
        auto still_failed = PublishJobRecord::from_json(rev_parse_json_strict(*c.get_publish_job(job.job_id)).value);
        check(still_failed.state == "FAILED" && still_failed.cas_attempted && !still_failed.publish_pin_id.empty(),
              "uncertain CAS cancel failure preserves FAILED state and publish_pin");

        int uploads_before_resume = uploads_created.load();
        PublishResult resumed = remote.resume_publish_job(local, job.job_id);
        check(resumed.job_id == job.job_id && resumed.receipt.receipt_id == "rcpt_001",
              "resume_publish_job reconciles committed receipt");
        check(uploads_created.load() == uploads_before_resume,
              "reconciled resume performed zero redundant uploads");
        check(c.list_publish_pins().empty(), "successful resume releases publish_pin");
        forkfs::String status_json = run_remote_revision_command(c, {"fs-publish-status", job.job_id});
        check(status_json.find("\"receipt_id\":\"rcpt_001\"") != forkfs::String::npos &&
                  status_json.find("\"receipt\":{") != forkfs::String::npos,
              "reconciled destination-scoped receipt persisted and returned by fs-publish-status");
        auto done_job = PublishJobRecord::from_json(rev_parse_json_strict(*c.get_publish_job(job.job_id)).value);
        check(done_job.state == "REMOTE_PUBLISHED" && done_job.receipt_id == "rcpt_001",
              "resumed job transitioned to REMOTE_PUBLISHED");
    }

    // (a1b) Non-retryable parse/502 error AFTER CAS commits MUST retain publish_pin and still reconcile!
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        corrupt_cas_json_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-corrupt-cas-json";
        bool got_proto_err = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            got_proto_err = (!e.retryable && e.code == "PROTOCOL_ERROR");
        }
        check(got_proto_err, "corrupt CAS response produces non-retryable PROTOCOL_ERROR");
        forkfs::String jid;
        for (const auto& [id, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-corrupt-cas-json") {
                jid = id;
                check(j.state == "FAILED" && j.cas_attempted && !j.publish_pin_id.empty(),
                      "non-retryable error during uncertain CAS retains publish_pin");
            }
        }
        check(!jid.empty() && c.list_publish_pins().size() == 1, "uncertain CAS pin still active");
        PublishResult rec = remote.resume_publish_job(local, jid);
        check(rec.receipt.receipt_id == "rcpt_001" && c.list_publish_pins().empty(),
              "resume reconciles uncertain CAS after non-retryable parse error and releases pin");
    }

    // (a2) Cancelling a job whose CAS committed remotely reconciles REMOTE_PUBLISHED & refuses CANCELLED!
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        drop_cas_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-cancel-reconcile-test";
        bool failed = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            failed = (e.code == "TRANSIENT_DROP");
        }
        check(failed, "simulated CAS drop for cancel reconciliation");

        forkfs::String uncertain_jid;
        for (const auto& [jid, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-cancel-reconcile-test") uncertain_jid = jid;
        }
        check(!uncertain_jid.empty(), "found uncertain CAS job for cancel");

        bool cancel_reconciled_rejected = false;
        try {
            (void)RemoteRevisionProvider::cancel_publish_job(c, uncertain_jid, &remote);
        } catch (const std::runtime_error& e) {
            cancel_reconciled_rejected = forkfs::String(e.what()).find("already published") != forkfs::String::npos;
        }
        check(cancel_reconciled_rejected, "cancel_publish_job refuses to cancel reconciled committed CAS");
        auto rec_job = PublishJobRecord::from_json(rev_parse_json_strict(*c.get_publish_job(uncertain_jid)).value);
        check(rec_job.state == "REMOTE_PUBLISHED" && rec_job.receipt_id == "rcpt_001" &&
                  rec_job.publish_pin_id.empty(),
              "cancel_publish_job reconciled committed CAS into REMOTE_PUBLISHED and released pin");
        check(c.list_publish_pins().empty(), "reconciled cancel left zero publish pins");
    }

    // (a3) Preserves persisted destination on fs-publish-resume even if named remote profile changes!
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        c.set_remote("origin", cfg.endpoint, repo_id);
        fail_pack_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.remote_name = "origin";
        opts.idempotency_key = "ikey-dest-preserve";
        bool failed = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            failed = (e.code == "TRANSIENT_IO");
        }
        check(failed, "initial named-remote publish failed on pack drop");

        forkfs::String jid;
        for (const auto& [id, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-dest-preserve") jid = id;
        }
        check(!jid.empty(), "found job for destination preservation test");

        // Repoint named remote "origin" to a dead endpoint & different repository_id!
        c.set_remote("origin", "http://127.0.0.1:1", "ffffffffffffffffffffffffffffffff");

        // Explicit --remote origin pointing to a changed destination must be rejected.
        bool mismatched_remote_rejected = false;
        try {
            (void)run_remote_revision_command(c, {"fs-publish-resume", jid, "--remote", "origin"});
        } catch (const std::runtime_error& e) {
            mismatched_remote_rejected = forkfs::String(e.what()).find("persisted destination") != forkfs::String::npos;
        }
        check(mismatched_remote_rejected, "explicit --remote matching changed profile is rejected");

        // Explicit --endpoint / --repo-id overrides must also be rejected to keep durable job consistent.
        bool mismatched_ep_rejected = false;
        try {
            (void)run_remote_revision_command(c, {"fs-publish-resume", jid, "--endpoint", "http://127.0.0.1:1"});
        } catch (const std::runtime_error& e) {
            mismatched_ep_rejected = forkfs::String(e.what()).find("persisted destination") != forkfs::String::npos;
        }
        check(mismatched_ep_rejected, "explicit --endpoint override is rejected for existing publish job");

        bool mismatched_repo_rejected = false;
        try {
            (void)run_remote_revision_command(
                c, {"fs-publish-resume", jid, "--repo-id", "ffffffffffffffffffffffffffffffff"});
        } catch (const std::runtime_error& e) {
            mismatched_repo_rejected = forkfs::String(e.what()).find("persisted repository_id") != forkfs::String::npos;
        }
        check(mismatched_repo_rejected, "explicit --repo-id override is rejected for existing publish job");

        // Resuming without destination flags uses the job's persisted endpoint & repository_id and succeeds!
        forkfs::String resumed_json = run_remote_revision_command(c, {"fs-publish-resume", jid});
        auto rj = rev_parse_json_strict(resumed_json);
        check(rj.ok && rj.value.as_object().at("job_id").as_string() == jid,
              "fs-publish-resume without flags uses persisted job destination even after named remote changed");
        check(c.list_publish_pins().empty(), "destination-preserved resume released publish pin");

        // Trailing-slash endpoint normalization: job created with trailing '/' accepts both
        // trailing-slash and bare --endpoint on resume/cancel.
        RemoteServiceConfig slash_cfg = cfg;
        slash_cfg.endpoint = cfg.endpoint + "/";
        RemoteRevisionProvider slash_remote(slash_cfg);
        fail_pack_once.store(true);
        PublishOptions slash_opts;
        slash_opts.revision_selector = "r_cancel";
        slash_opts.ref_name = "main";
        slash_opts.idempotency_key = "ikey-slash-endpoint-norm";
        bool slash_failed = false;
        try {
            (void)slash_remote.publish_revision(local, slash_opts);
        } catch (const RevisionServiceError& e) {
            slash_failed = (e.code == "TRANSIENT_IO");
        }
        check(slash_failed, "trailing-slash endpoint publish failed on pack drop");
        forkfs::String slash_jid;
        for (const auto& [id, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-slash-endpoint-norm") slash_jid = id;
        }
        check(!slash_jid.empty(), "found trailing-slash endpoint job");
        forkfs::String slash_resumed =
            run_remote_revision_command(c, {"fs-publish-resume", slash_jid, "--endpoint", slash_cfg.endpoint});
        auto srj = rev_parse_json_strict(slash_resumed);
        check(srj.ok && srj.value.as_object().at("job_id").as_string() == slash_jid,
              "fs-publish-resume accepts matching trailing-slash --endpoint");
        check(c.list_publish_pins().empty(), "trailing-slash endpoint resume released publish pin");
    }

    // (b) Pack failure -> cancel_publish_job aborts remote upload + releases local pin
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        fail_pack_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-cancel-test";
        bool failed = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            failed = (e.code == "TRANSIENT_IO");
        }
        check(failed, "simulated pack failure throws retryable error");

        forkfs::String cancel_job_id;
        for (const auto& [jid, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-cancel-test") {
                cancel_job_id = jid;
                check(j.state == "FAILED" && !j.active_upload_id.empty() && !j.publish_pin_id.empty(),
                      "pack failure retains active_upload_id and publish_pin_id");
            }
        }
        check(!cancel_job_id.empty(), "found cancel target job");
        check(c.list_publish_pins().size() == 1, "one active publish pin before cancel");

        auto cancelled = RemoteRevisionProvider::cancel_publish_job(c, cancel_job_id, &remote);
        check(cancelled.state == "CANCELLED" && cancelled.publish_pin_id.empty() &&
                  cancelled.active_upload_id.empty(),
              "cancel_publish_job marks CANCELLED and clears pin/upload");
        check(uploads_aborted.load() == 1, "cancel_publish_job called DELETE /uploads/{id}");
        check(c.list_publish_pins().empty(), "cancel_publish_job released publish_pin");
    }

    // (c) Non-retryable 409 REF_CONFLICT marks FAILED and immediately releases publish_pin
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        conflict_cas_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_conflict";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-conflict-test";
        bool got_conflict = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            got_conflict = (e.http_status == 409 && e.code == "REF_CONFLICT");
        }
        check(got_conflict, "409 REF_CONFLICT thrown");
        check(c.list_publish_pins().empty(), "non-retryable 409 immediately releases publish_pin");
    }

    // (d) Expired upload tombstone on resume triggers fresh upload attempt while preserving original CAS key
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        expired_upload_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_conflict";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-expired-tombstone-test";
        int before = uploads_created.load();
        PublishResult ok = remote.publish_revision(local, opts);
        // Ancestor chain has 3 revisions (r_reconcile -> r_cancel -> r_conflict); first hits expired tombstone and retries => 4 uploads.
        check(!expired_upload_once.load() && uploads_created.load() == before + 4,
              "expired upload tombstone triggered fresh upload attempt");
        check(ok.receipt.request_id == "ikey-expired-tombstone-test",
              "fresh upload attempt preserved original CAS idempotency key");
        check(c.list_publish_pins().empty(), "atomic completion released publish_pin");
    }

    // (e) Concurrent resume_publish_job during cancel_publish_job is rejected while cancel owns slot
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        fail_pack_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-cancel-slot-race";
        bool failed = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            failed = (e.code == "TRANSIENT_IO");
        }
        check(failed, "setup failed job for concurrent cancel/resume slot test");

        forkfs::String race_jid;
        for (const auto& [jid, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-cancel-slot-race") race_jid = jid;
        }
        check(!race_jid.empty(), "found job for concurrent cancel/resume slot test");

        delete_upload_entered.store(false);
        hold_delete_upload.store(true);
        PublishJobRecord cancel_res;
        forkfs::String cancel_err;
        std::thread cancel_thr([&]() {
            try {
                cancel_res = RemoteRevisionProvider::cancel_publish_job(c, race_jid, &remote);
            } catch (const std::exception& e) {
                cancel_err = e.what();
            }
        });

        {
            std::unique_lock<std::mutex> hlk(delete_hold_mu);
            bool entered = delete_hold_cv.wait_for(hlk, std::chrono::seconds(5),
                                                   [&] { return delete_upload_entered.load(); });
            check(entered, "cancel_publish_job reached DELETE /uploads/{id} while holding coordinator slot");
        }

        // While cancel_publish_job is in-flight over HTTP, concurrent resume_publish_job must be rejected.
        bool resume_rejected = false;
        try {
            (void)remote.resume_publish_job(local, race_jid);
        } catch (const std::runtime_error& e) {
            resume_rejected = forkfs::String(e.what()).find("already active or cancelling") != forkfs::String::npos;
        }
        check(resume_rejected, "concurrent resume_publish_job rejected while cancel owns coordinator slot");

        {
            std::lock_guard<std::mutex> hlk(delete_hold_mu);
            hold_delete_upload.store(false);
        }
        delete_hold_cv.notify_all();
        cancel_thr.join();

        check(cancel_err.empty() && cancel_res.state == "CANCELLED" && cancel_res.publish_pin_id.empty(),
              "in-flight cancel_publish_job finished CANCELLED without resume interference");
        check(c.list_publish_pins().empty(), "cancelled job left zero publish pins");
    }

    // (f) Pre-CAS non-retryable 401 while resuming an uncertain-CAS job preserves cas_attempted & pin
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        drop_cas_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-uncertain-401-resume";
        bool failed = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            failed = (e.code == "TRANSIENT_DROP");
        }
        check(failed, "setup uncertain-CAS job for pre-CAS 401 test");

        forkfs::String jid;
        for (const auto& [id, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-uncertain-401-resume") jid = id;
        }
        check(!jid.empty(), "found uncertain-CAS job for pre-CAS 401 test");

        // Resume via a fresh RemoteRevisionProvider hits non-retryable 401 on GET /capabilities before reaching CAS.
        RemoteRevisionProvider fresh_remote(cfg);
        unauth_caps_once.store(true);
        bool got_401 = false;
        try {
            (void)fresh_remote.resume_publish_job(local, jid);
        } catch (const RevisionServiceError& e) {
            got_401 = (e.http_status == 401 && !e.retryable);
        }
        check(got_401, "pre-CAS 401 UNAUTHORIZED thrown on resume");

        auto after_401 = PublishJobRecord::from_json(rev_parse_json_strict(*c.get_publish_job(jid)).value);
        check(after_401.state == "FAILED" && after_401.cas_attempted && !after_401.publish_pin_id.empty(),
              "pre-CAS 401 on uncertain-CAS resume preserves cas_attempted and publish_pin");
        check(c.list_publish_pins().size() == 1, "publish_pin still active after pre-CAS 401");

        // Offline cancel must STILL refuse because CAS uncertainty was NOT cleared.
        bool offline_cancel_refused = false;
        try {
            (void)RemoteRevisionProvider::cancel_publish_job(c, jid, nullptr);
        } catch (const std::runtime_error&) {
            offline_cancel_refused = true;
        }
        check(offline_cancel_refused, "offline cancel still refuses after pre-CAS 401 on uncertain-CAS job");

        // Once credentials recover, resume reconciles the committed receipt and releases the pin.
        PublishResult rec = remote.resume_publish_job(local, jid);
        check(rec.receipt.receipt_id == "rcpt_001" && c.list_publish_pins().empty(),
              "authenticated resume after pre-CAS 401 reconciles receipt and releases pin");
    }

    // (g) Cancelling an active resume of an uncertain-CAS job MUST NOT finalize CANCELLED in the worker;
    // the worker exits preserving cas_attempted & pin, and cancel_publish_job reconciles the committed receipt!
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        drop_cas_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-active-cancel-uncertain-cas";
        bool failed = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            failed = (e.code == "TRANSIENT_DROP");
        }
        check(failed, "setup uncertain-CAS job for active resume cancel test");

        forkfs::String jid;
        for (const auto& [id, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-active-cancel-uncertain-cas") jid = id;
        }
        check(!jid.empty(), "found uncertain-CAS job for active resume cancel test");

        // Launch an active resume worker on a fresh RemoteRevisionProvider and pause it inside GET /capabilities.
        RemoteRevisionProvider fresh_remote(cfg);
        caps_entered.store(false);
        hold_caps.store(true);
        forkfs::String resume_err;
        std::thread resume_thr([&]() {
            try {
                (void)fresh_remote.resume_publish_job(local, jid);
            } catch (const std::exception& e) {
                resume_err = e.what();
            }
        });

        {
            std::unique_lock<std::mutex> hlk(delete_hold_mu);
            bool entered = delete_hold_cv.wait_for(hlk, std::chrono::seconds(5),
                                                   [&] { return caps_entered.load(); });
            check(entered, "active resume entered GET /capabilities");
        }

        // Start offline cancel_publish_job(c, jid, nullptr): it signals cancel_requested and waits for the worker.
        forkfs::String offline_cancel_err;
        std::thread cancel_thr([&]() {
            try {
                (void)RemoteRevisionProvider::cancel_publish_job(c, jid, nullptr);
            } catch (const std::exception& e) {
                offline_cancel_err = e.what();
            }
        });

        // Give cancel_publish_job a moment to register cancel_requested on the coordinator slot, then unblock caps.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        {
            std::lock_guard<std::mutex> hlk(delete_hold_mu);
            hold_caps.store(false);
        }
        delete_hold_cv.notify_all();
        resume_thr.join();
        cancel_thr.join();

        check(resume_err.find("cancelled") != forkfs::String::npos,
              "active resume stopped on cancel signal");
        check(offline_cancel_err.find("CAS outcome is uncertain") != forkfs::String::npos,
              "offline cancel still saw uncertain CAS instead of worker finalizing CANCELLED");
        auto after_cancel = PublishJobRecord::from_json(rev_parse_json_strict(*c.get_publish_job(jid)).value);
        check(after_cancel.state == "FAILED" && after_cancel.cas_attempted && !after_cancel.publish_pin_id.empty(),
              "cancelling active uncertain-CAS resume preserved FAILED state, cas_attempted, and pin");

        // Now cancel with remote reconciles REMOTE_PUBLISHED and refuses CANCELLED.
        bool reconciled_refused = false;
        try {
            (void)RemoteRevisionProvider::cancel_publish_job(c, jid, &remote);
        } catch (const std::runtime_error& e) {
            reconciled_refused = forkfs::String(e.what()).find("already published") != forkfs::String::npos;
        }
        check(reconciled_refused, "online cancel after drained uncertain-CAS resume reconciled REMOTE_PUBLISHED");
        auto final_job = PublishJobRecord::from_json(rev_parse_json_strict(*c.get_publish_job(jid)).value);
        check(final_job.state == "REMOTE_PUBLISHED" && final_job.receipt_id == "rcpt_001" &&
                  c.list_publish_pins().empty(),
              "final reconciled job is REMOTE_PUBLISHED with pin released");
    }

    // (h) Uncertain CAS where receipt is 404 AND ref has not moved past expected_generation MUST
    // refuse cancel (in-flight CAS could still commit); once ref moves past expected_generation with
    // no receipt for this key, cancel is fenced and allowed to mark CANCELLED.
    {
        Container c(dir.string());
        LocalRevisionProvider local(c);
        {
            std::lock_guard<std::mutex> lk(srv_mu);
            committed_receipt_json.clear();
            committed_ikey.clear();
            committed_rev_hex.clear();
        }
        timeout_cas_before_commit_once.store(true);
        PublishOptions opts;
        opts.revision_selector = "r_cancel";
        opts.ref_name = "main";
        opts.idempotency_key = "ikey-inflight-cas-404";
        bool timed_out = false;
        try {
            (void)remote.publish_revision(local, opts);
        } catch (const RevisionServiceError& e) {
            timed_out = (e.http_status == 504 && e.retryable);
        }
        check(timed_out, "simulated in-flight CAS timeout throws retryable 504");

        forkfs::String jid;
        for (const auto& [id, raw] : c.list_publish_jobs()) {
            auto j = PublishJobRecord::from_json(rev_parse_json_strict(raw).value);
            if (j.idempotency_key == "ikey-inflight-cas-404") jid = id;
        }
        check(!jid.empty(), "found in-flight CAS job");

        // Receipt is 404 and ref does not exist yet (not moved past expected_generation=null) -> MUST refuse cancel!
        bool inflight_cancel_refused = false;
        try {
            (void)RemoteRevisionProvider::cancel_publish_job(c, jid, &remote);
        } catch (const std::runtime_error& e) {
            inflight_cancel_refused = forkfs::String(e.what()).find("still be in flight") != forkfs::String::npos;
        }
        check(inflight_cancel_refused, "cancel refuses when receipt is 404 and ref has not fenced expected_generation");
        auto still_uncertain = PublishJobRecord::from_json(rev_parse_json_strict(*c.get_publish_job(jid)).value);
        check(still_uncertain.state == "FAILED" && still_uncertain.cas_attempted &&
                  !still_uncertain.publish_pin_id.empty(),
              "refused cancel preserves FAILED, cas_attempted, and publish_pin");

        // Simulate another publisher advancing ref 'main' to generation 1 (without matching this job's key).
        {
            std::lock_guard<std::mutex> lk(srv_mu);
            committed_rev_hex = rev_hex_encode(rev_reconcile);
        }
        auto fenced_cancelled = RemoteRevisionProvider::cancel_publish_job(c, jid, &remote);
        check(fenced_cancelled.state == "CANCELLED" && !fenced_cancelled.cas_attempted &&
                  fenced_cancelled.publish_pin_id.empty() && c.list_publish_pins().empty(),
              "cancel succeeds once ref moves past expected_generation and follow-up receipt check is 404");
    }

    stop.store(true);
    int wake = ::socket(AF_INET, SOCK_STREAM, 0);
    if (wake >= 0) {
        (void)::connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::close(wake);
    }
    server.join();
    ::close(srv);
}

} // namespace

int main() {
    auto tmp = std::filesystem::temp_directory_path() /
               ("forkfs_rev_svc_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);

    try {
        test_wire_json_and_hex();
        test_pack_and_inventory_wire();
        test_publish_pin_gc_protection_and_local_provider(tmp);
        test_read_cache_singleflight_and_lru();
        test_http_client_loopback();
        test_capabilities_and_async_verify_deadline(tmp);
        test_named_remotes_persistence_and_gc(tmp);
        test_remote_tree_reader_cache_sparse_and_offline(tmp);
        test_publish_jobs_and_receipts_persistence_gc_and_recovery(tmp);
    } catch (const std::exception& e) {
        std::cerr << "UNCAUGHT EXCEPTION: " << e.what() << "\n";
        std::filesystem::remove_all(tmp);
        return 1;
    }

    std::filesystem::remove_all(tmp);
    std::cout << "revision_service_test: ALL PASSED\n";
    return 0;
}
