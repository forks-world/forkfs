#include "container.h"
#include "namespace.h"
#include "remote_revision_provider.h"
#include "revision_service.h"
#include "revision_wire.h"
#include "tiered_revision_service.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <system_error>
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

void append_le32(Bytes& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<unsigned char>((v >> (i * 8)) & 0xff));
}

void append_le64(Bytes& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<unsigned char>((v >> (i * 8)) & 0xff));
}

// Single-leaf FFIN0001 inventory builder (sufficient for closures <= 1024 objects).
std::pair<ObjectId, Bytes> build_leaf_inventory(const std::vector<RevInventoryEntry>& entries) {
    uint64_t total_bytes = 0;
    for (const auto& e : entries) total_bytes += e.payload_len;
    Bytes raw;
    raw.insert(raw.end(), {'F', 'F', 'I', 'N', '0', '0', '0', '1'});
    raw.push_back(0); // leaf
    raw.push_back(0); // empty prefix
    append_le64(raw, entries.size());
    append_le64(raw, total_bytes);
    append_le32(raw, static_cast<uint32_t>(entries.size()));
    for (const auto& e : entries) {
        raw.insert(raw.end(), e.object_id.begin(), e.object_id.end());
        append_le32(raw, e.payload_len);
    }
    return {rev_inventory_node_hash(raw), std::move(raw)};
}

void test_tiered_lazy_fork_cache_offline_and_hydrate(const std::filesystem::path& tmp) {
    auto src_dir = tmp / "src_repo";
    auto dst_dir = tmp / "dst_repo";
    Container::create(src_dir.string());
    Container::create(dst_dir.string());

    forkfs::String repo_id;
    ObjectId rev1_id{};
    ObjectId rev2_id{};
    ObjectId rev1_man{}, rev2_man{};
    std::map<ObjectId, Bytes> all_objects;
    std::map<ObjectId, std::pair<ObjectId, Bytes>> inv_by_rev;
    std::map<ObjectId, std::pair<uint64_t, uint64_t>> stats_by_rev;

    Bytes chunk_a(65536, 'A');
    Bytes chunk_b(65536, 'B');
    Bytes chunk_c(65536, 'C');
    Bytes chunk_d(65536, 'D');
    Bytes chunk_e(65536, 'E');
    Bytes big_file;
    for (const Bytes* cp : {&chunk_a, &chunk_b, &chunk_c, &chunk_d, &chunk_e}) {
        big_file.insert(big_file.end(), cp->begin(), cp->end());
    }

    // 1. Build a rich 2-generation source repository (inline file, symlink, xattr, 5-chunk 320 KiB chunked file)
    {
        Container src(src_dir.string());
        repo_id = src.repository_id();
        Namespace ns(src);
        ns.initialize();
        ns.write("/inline.txt", to_bytes("small-inline-data"));
        ns.symlink("/inline.txt", "/link.txt");
        ns.set_xattr("/inline.txt", "user.kind", to_bytes("tiered-test"));
        rev1_id = *rev_hex_decode_32(ns.snapshot("v1"));

        // Write > 256 KiB via write_at so Namespace promotes /big.bin to chunked storage (5 x 64 KiB chunks).
        ns.write("/big.bin", Bytes{});
        ns.write_at("/big.bin", 0, chunk_a);
        ns.write_at("/big.bin", 65536, chunk_b);
        ns.write_at("/big.bin", 131072, chunk_c);
        ns.write_at("/big.bin", 196608, chunk_d);
        ns.write_at("/big.bin", 262144, chunk_e);
        rev2_id = *rev_hex_decode_32(ns.snapshot("v2"));

        LocalRevisionProvider local(src);
        for (const ObjectId& r : {rev1_id, rev2_id}) {
            auto sum = local.collect_closure(r);
            if (r == rev1_id) rev1_man = sum.descriptor.manifest_id;
            else rev2_man = sum.descriptor.manifest_id;
            std::vector<ObjectId> ids;
            std::vector<RevInventoryEntry> inv_entries;
            for (const auto& [oid, sz] : sum.objects) {
                ids.push_back(oid);
                inv_entries.push_back({oid, sz});
            }
            for (auto& rec : local.read_objects_batch(ids)) {
                all_objects[rec.object_id] = std::move(rec.payload);
            }
            inv_by_rev[r] = build_leaf_inventory(inv_entries);
            stats_by_rev[r] = {sum.object_count, sum.payload_bytes};
        }
    }

    // 2. Embedded loopback mock Revision Service
    int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    check(srv >= 0, "socket");
    int opt = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    check(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind");
    socklen_t alen = sizeof(addr);
    check(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0, "getsockname");
    uint16_t port = ntohs(addr.sin_port);
    check(::listen(srv, 16) == 0, "listen");

    RepoIdBytes repo_bytes = *rev_hex_decode_16(repo_id);
    std::atomic<bool> stop{false};
    std::atomic<bool> offline{false};
    std::atomic<bool> short_pin_and_401_renew{false};
    std::atomic<int> batch_get_calls{0};
    std::atomic<int> pins_created{0};
    std::atomic<int> pins_released{0};
    std::atomic<int> renew_calls{0};
    std::mutex srv_mu;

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
            if (hdr_end == forkfs::String::npos) { ::close(cfd); continue; }
            size_t cl = 0;
            {
                forkfs::String hdrs = req.substr(0, hdr_end);
                size_t p = hdrs.find("Content-Length:");
                if (p == forkfs::String::npos) p = hdrs.find("content-length:");
                if (p != forkfs::String::npos) {
                    size_t eol = hdrs.find("\r\n", p);
                    cl = static_cast<size_t>(std::stoull(std::string(hdrs.substr(p + 15, eol - p - 15))));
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

            auto send_raw = [&](int status, const forkfs::String& ctype, const Bytes& payload) {
                forkfs::String hdr = "HTTP/1.1 " + forkfs::to_string(status) + " OK\r\n"
                                  "Content-Type: " + ctype + "\r\n"
                                  "Content-Length: " + forkfs::to_string(payload.size()) + "\r\n"
                                  "Connection: close\r\n\r\n";
                (void)::send(cfd, hdr.data(), hdr.size(), 0);
                if (!payload.empty()) (void)::send(cfd, payload.data(), payload.size(), 0);
            };
            auto send_json = [&](int status, const forkfs::String& j) {
                send_raw(status, "application/json", to_bytes(j));
            };

            if (offline.load()) {
                send_json(503, R"({"error":{"code":"STORAGE_OFFLINE","message":"simulated offline","retryable":false}})");
                ::close(cfd);
                continue;
            }

            std::lock_guard lk(srv_mu);
            if (method == "GET" && target.ends_with("/capabilities")) {
                send_json(200,
                          "{\"protocol\":\"forkfs.revision-service/1\",\"repository_id\":\"" + repo_id +
                              "\",\"profiles\":[\"revision-closure/1\"],"
                              "\"codecs\":{\"revisions\":[\"FFREV001\"],\"manifests\":[\"FFTREE01\"],"
                              "\"tree_nodes\":[\"FFTRNO01\"],\"inodes\":[\"FFINOD01\",\"FFINOD02\",\"FFINOD03\","
                              "\"FFINOD04\",\"FFINOD05\"],\"packs\":[\"FFPK0001\"],\"inventory\":[\"FFIN0001\"]},"
                              "\"limits\":{\"max_object_bytes\":\"262144\",\"max_pack_records\":\"1024\","
                              "\"max_pack_payload_bytes\":\"16777216\",\"max_missing_query_ids\":\"1000\","
                              "\"max_pin_revisions\":\"32\",\"default_lease_seconds\":\"900\","
                              "\"max_lease_seconds\":\"3600\",\"max_upload_lifetime_seconds\":\"86400\","
                              "\"idempotency_ttl_seconds\":\"2592000\"},"
                              "\"durability_class\":\"service-committed\",\"gc_mode\":\"dry-run-only\","
                              "\"storage\":{\"state\":\"ready\",\"mode\":\"read_write\","
                              "\"mount_generation\":\"1\",\"server_incarnation\":\"1\"}}");
            } else if (method == "GET" && target.ends_with("/refs/main")) {
                send_json(200,
                          "{\"name\":\"main\",\"revision_id\":\"" + rev_hex_encode(rev2_id) +
                              "\",\"manifest_id\":\"" + rev_hex_encode(rev2_man) +
                              "\",\"generation\":\"2\",\"updated_at\":\"2026-12-20T00:00:00Z\","
                              "\"publisher\":\"test\",\"durability\":\"service-committed\"}");
            } else if (method == "GET" && target.find("/revisions/") != forkfs::String::npos &&
                       target.find("/ancestry") != forkfs::String::npos) {
                send_json(200,
                          "{\"items\":["
                          "{\"revision_id\":\"" + rev_hex_encode(rev2_id) +
                              "\",\"manifest_id\":\"" + rev_hex_encode(rev2_man) +
                              "\",\"parent_revision_id\":\"" + rev_hex_encode(rev1_id) +
                              "\",\"source_sequence\":\"2\",\"object_count\":\"" +
                              forkfs::to_string(stats_by_rev[rev2_id].first) + "\",\"payload_bytes\":\"" +
                              forkfs::to_string(stats_by_rev[rev2_id].second) + "\",\"inventory_root\":\"" +
                              rev_hex_encode(inv_by_rev[rev2_id].first) +
                              "\",\"verified_at\":\"2026-12-20T00:00:00Z\"},"
                          "{\"revision_id\":\"" + rev_hex_encode(rev1_id) +
                              "\",\"manifest_id\":\"" + rev_hex_encode(rev1_man) +
                              "\",\"parent_revision_id\":null,\"source_sequence\":\"1\",\"object_count\":\"" +
                              forkfs::to_string(stats_by_rev[rev1_id].first) + "\",\"payload_bytes\":\"" +
                              forkfs::to_string(stats_by_rev[rev1_id].second) + "\",\"inventory_root\":\"" +
                              rev_hex_encode(inv_by_rev[rev1_id].first) +
                              "\",\"verified_at\":\"2026-12-20T00:00:00Z\"}"
                          "],\"next_cursor\":null}");
            } else if (method == "GET" && target.find("/inventory/") != forkfs::String::npos) {
                size_t pos = target.find("/inventory/") + 11;
                auto nh = rev_hex_decode_32(target.substr(pos));
                bool found = false;
                for (const auto& [_, pair] : inv_by_rev) {
                    if (nh && pair.first == *nh) {
                        send_raw(200, "application/vnd.forkfs.inventory.v1", pair.second);
                        found = true;
                        break;
                    }
                }
                if (!found) send_json(404, R"({"error":{"code":"NOT_FOUND","message":"inv","retryable":false}})");
            } else if (method == "GET" && target.find("/revisions/") != forkfs::String::npos) {
                size_t pos = target.find("/revisions/") + 11;
                auto rh = rev_hex_decode_32(target.substr(pos));
                if (rh && inv_by_rev.contains(*rh)) {
                    ObjectId man = (*rh == rev1_id) ? rev1_man : rev2_man;
                    forkfs::String par = (*rh == rev1_id) ? "null" : ("\"" + rev_hex_encode(rev1_id) + "\"");
                    send_json(200,
                              "{\"revision_id\":\"" + rev_hex_encode(*rh) +
                                  "\",\"manifest_id\":\"" + rev_hex_encode(man) +
                                  "\",\"parent_revision_id\":" + par +
                                  ",\"source_sequence\":\"1\",\"object_count\":\"" +
                                  forkfs::to_string(stats_by_rev[*rh].first) + "\",\"payload_bytes\":\"" +
                                  forkfs::to_string(stats_by_rev[*rh].second) + "\",\"inventory_root\":\"" +
                                  rev_hex_encode(inv_by_rev[*rh].first) +
                                  "\",\"verified_at\":\"2026-12-20T00:00:00Z\"}");
                } else {
                    send_json(404, R"({"error":{"code":"NOT_FOUND","message":"rev","retryable":false}})");
                }
            } else if (method == "POST" && target.ends_with("/pins")) {
                int id = ++pins_created;
                forkfs::String exp = short_pin_and_401_renew.load() ? "2020-01-01T00:00:00Z" : "2099-01-01T00:00:00Z";
                send_json(201, "{\"pin_id\":\"pin_" + forkfs::to_string(id) +
                                   "\",\"expires_at\":\"" + exp + "\"}");
            } else if (method == "POST" && target.ends_with("/renew")) {
                ++renew_calls;
                if (short_pin_and_401_renew.load()) {
                    send_json(401, R"({"error":{"code":"UNAUTHORIZED","message":"token revoked","retryable":false}})");
                } else {
                    send_json(200, R"({"expires_at":"2099-01-01T00:00:00Z"})");
                }
            } else if (method == "DELETE" && target.find("/pins/") != forkfs::String::npos) {
                ++pins_released;
                send_json(200, R"({"state":"released"})");
            } else if (method == "POST" && target.ends_with("/objects:batch-get")) {
                ++batch_get_calls;
                auto jp = rev_parse_json_strict(body).value.as_object();
                const auto& sc = jp.at("scope").as_object();
                forkfs::String skind = sc.contains("pin_id") ? "pin" : "revision";
                forkfs::String sid = sc.contains("pin_id") ? sc.at("pin_id").as_string() : sc.at("revision_id").as_string();
                std::vector<RevPackRecord> recs;
                for (const auto& iv : jp.at("object_ids").as_array()) {
                    auto oid = *rev_hex_decode_32(iv.as_string());
                    recs.push_back({oid, all_objects.at(oid)});
                }
                Bytes pack = rev_encode_pack(rev_pack_context_hash(repo_bytes, skind, sid), recs);
                send_raw(200, "application/vnd.forkfs.pack.v1", pack);
            } else {
                send_json(404, R"({"error":{"code":"NOT_FOUND","message":"unhandled","retryable":false}})");
            }
            ::close(cfd);
        }
    });
    struct ServerGuard {
        std::atomic<bool>& stop;
        sockaddr_in& addr;
        std::thread& t;
        int& srv;
        ~ServerGuard() {
            stop.store(true);
            int wake = ::socket(AF_INET, SOCK_STREAM, 0);
            if (wake >= 0) {
                (void)::connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
                ::close(wake);
            }
            if (t.joinable()) t.join();
            if (srv >= 0) { ::close(srv); srv = -1; }
        }
    } srv_guard{stop, addr, server, srv};

    RemoteServiceConfig cfg;
    cfg.endpoint = "http://127.0.0.1:" + forkfs::to_string(port);
    cfg.repository_id = repo_id;
    cfg.max_retries = 0;

    // 3. Mode A lazy pull + writable fork + metadata local + lazy chunk read + offline cache-hit vs EIO miss + hydrate!
    {
        Container dst(dst_dir.string());
        Namespace(dst).initialize();

        auto tiered = TieredRevisionService::create(dst, cfg, "origin");
        tiered->attach();

        PullOptions opts;
        opts.ref_or_revision = "main";
        opts.local_revision_name = "lazy-v2";
        opts.fork_world_name = "mode-a-work";
        LazyPullResult lazy = tiered->pull_lazy(opts);

        check(lazy.revision_id == rev2_id, "lazy pull resolved rev2");
        check(lazy.deferred_chunk_objects == 5 && lazy.deferred_chunk_bytes == 5 * 65536,
              "all 5 large chunks deferred (not eagerly downloaded)");
        check(!lazy.offline_complete && !dst.is_offline_complete(),
              "container reports offline_complete=false after lazy pull");
        check(dst.status().find("\"offline_complete\":false") != forkfs::String::npos,
              "status JSON explicitly reports offline_complete=false");
        check(dst.status().find("\"tiered_remote_attached\":true") != forkfs::String::npos,
              "status JSON reports tiered_remote_attached=true");

        // Re-pulling the same lazy revision under a second local label overwrites existing backing
        // shards cleanly without duplicate root-key transaction errors AND releases the displaced pin!
        int released_before_dup = pins_released.load();
        PullOptions dup_opts;
        dup_opts.ref_or_revision = "main";
        dup_opts.local_revision_name = "lazy-v2-dup";
        LazyPullResult lazy_dup = tiered->pull_lazy(dup_opts);
        check(lazy_dup.revision_id == rev2_id && lazy_dup.deferred_chunk_objects == 5,
              "re-pulling existing lazy revision under another local label succeeds");
        check(pins_released.load() >= released_before_dup + 1,
              "replacing existing revision pin releases displaced remote pin");

        // Verify pin_existing_and_find_missing protects an unreferenced local chunk across overlapping online GC!
        {
            Bytes orphan_chunk(4096, 'Z');
            ObjectId orphan_id = Journal::object_id(orphan_chunk);
            LocalRevisionProvider local_dst(dst);
            local_dst.import_objects({{orphan_id, orphan_chunk}});
            // Start online GC and step past initial root scan before pinning the orphan chunk.
            (void)dst.gc_start();
            (void)dst.gc_step();
            {
                HydrationPinGuard pin(dst);
                auto missing = local_dst.pin_existing_and_find_missing({orphan_id}, pin.id());
                check(missing.empty(), "orphan chunk present locally and pinned under HydrationPinGuard");
                while (dst.gc_status().active) {
                    (void)dst.gc_step();
                }
                check(local_dst.has_object(orphan_id),
                      "pin_existing_and_find_missing protected unreferenced chunk across overlapping online GC");
            }
        }

        // Verify read_and_pin_existing_objects atomically reads + pins unreferenced metadata
        // while classifying swept objects as missing across overlapping online GC!
        {
            Bytes orphan_meta(128, 'M');
            ObjectId orphan_meta_id = Journal::object_id(orphan_meta);
            ObjectId absent_id = Journal::object_id(to_bytes("definitely-not-local"));
            LocalRevisionProvider local_dst(dst);
            local_dst.import_objects({{orphan_meta_id, orphan_meta}});
            (void)dst.gc_start();
            (void)dst.gc_step();
            {
                HydrationPinGuard pin(dst);
                auto [found, missing] =
                    local_dst.read_and_pin_existing_objects({orphan_meta_id, absent_id}, pin.id());
                check(found.size() == 1 && found[0].object_id == orphan_meta_id && found[0].payload == orphan_meta,
                      "read_and_pin_existing_objects atomically read and pinned present metadata");
                check(missing.size() == 1 && missing[0] == absent_id,
                      "read_and_pin_existing_objects returned absent object as missing");
                while (dst.gc_status().active) {
                    (void)dst.gc_step();
                }
                check(local_dst.has_object(orphan_meta_id),
                      "read_and_pin_existing_objects protected unreferenced metadata across online GC");
            }
        }

        // Metadata operations + inline file + symlink + xattr + full revision_history succeed 100% locally with ZERO network calls!
        int gets_after_pull = batch_get_calls.load();
        {
            Namespace ro(dst, "lazy-v2", true);
            auto st_big = ro.stat("/big.bin");
            check(st_big.size == 327680, "stat on lazy file returns exact size locally");
            check(ro.read_at("/inline.txt", 0, 100) == to_bytes("small-inline-data"), "inline file local");
            check(ro.readlink("/link.txt") == "/inline.txt", "symlink local");
            check(ro.get_xattr("/inline.txt", "user.kind") == to_bytes("tiered-test"), "xattr local");
            ro.verify();
            forkfs::String hist = Namespace(dst).revision_history("lazy-v2", "", 16);
            check(hist.find(rev_hex_encode(rev2_id)) != forkfs::String::npos &&
                      hist.find(rev_hex_encode(rev1_id)) != forkfs::String::npos,
                  "revision_history traverses complete ancestry locally on lazy revision");
            check(batch_get_calls.load() == gets_after_pull,
                  "metadata/inline/symlink/xattr/verify/history performed ZERO remote fetches");
        }

        // Offline GC and Online GC both run cleanly on lazy container without network fetches!
        (void)dst.collect_garbage();
        auto gc_st = dst.gc_run();
        check(!gc_st.active && gc_st.last_error.empty(), "online GC completes cleanly on lazy container");
        check(batch_get_calls.load() == gets_after_pull, "offline & online GC triggered ZERO remote fetches");

        // Lazy chunk read on Mode A writable World: chunk 0 fetched once, then served from ReadCache!
        {
            Namespace work(dst, "mode-a-work", false);
            Bytes c0 = work.read_at("/big.bin", 0, 65536);
            check(c0 == chunk_a, "lazy read of chunk 0 returns exact remote bytes");
            check(batch_get_calls.load() == gets_after_pull + 1, "chunk 0 triggered exactly 1 batch-get");

            Bytes c0_warm = work.read_at("/big.bin", 0, 65536);
            check(c0_warm == chunk_a, "warm read of chunk 0 matches");
            check(batch_get_calls.load() == gets_after_pull + 1,
                  "warm chunk 0 served from ReadCache with 0 extra network calls");

            // Mode A write: write brand-new file and overwrite chunk 1 locally!
            work.write("/local_new.txt", to_bytes("created-in-mode-a-fork"));
            Bytes modified_chunk1(65536, 'M');
            work.write_at("/big.bin", 65536, modified_chunk1);
            check(work.read_at("/big.bin", 65536, 65536) == modified_chunk1,
                  "modified chunk 1 reads from local SegmentStore");
        }

        // Go OFFLINE:
        //   - Cached chunk 0 MUST still succeed (ReadCache hit)
        //   - Locally written /local_new.txt and chunk 1 MUST still succeed (local LevelStore)
        //   - Uncached chunk 2 MUST throw std::system_error with EIO (REMOTE_UNAVAILABLE), NEVER ENOENT/zeros!
        offline.store(true);
        {
            Namespace work(dst, "mode-a-work", false);
            check(work.read_at("/big.bin", 0, 65536) == chunk_a, "cached chunk 0 still readable offline");
            check(work.read_at("/local_new.txt", 0, 100) == to_bytes("created-in-mode-a-fork"),
                  "locally written file readable offline");
            check(work.read_at("/big.bin", 65536, 65536) == Bytes(65536, 'M'),
                  "locally overwritten chunk 1 readable offline");

            bool got_eio = false;
            try {
                (void)work.read_at("/big.bin", 131072, 65536);
            } catch (const std::system_error& e) {
                got_eio = (e.code().value() == EIO &&
                           forkfs::String(e.what()).find("REMOTE_UNAVAILABLE") != forkfs::String::npos);
            }
            check(got_eio, "offline uncached chunk miss throws EIO (REMOTE_UNAVAILABLE)");

            // Same on read-only remote revision view!
            Namespace ro(dst, "lazy-v2", true);
            bool ro_eio = false;
            try {
                (void)ro.read_at("/big.bin", 131072, 65536);
            } catch (const std::system_error& e) {
                ro_eio = (e.code().value() == EIO &&
                          forkfs::String(e.what()).find("REMOTE_UNAVAILABLE") != forkfs::String::npos);
            }
            check(ro_eio, "offline uncached chunk miss on ro revision view throws EIO");
        }

        // Bring remote back ONLINE and hydrate lazy-v2 -> offline_complete becomes true!
        offline.store(false);
        PullResult hyd = tiered->hydrate_revision("lazy-v2", "lazy-v2");
        check(hyd.revision_id == rev2_id, "hydrate_revision completed for rev2");
        check(dst.is_offline_complete(), "container is offline_complete=true after hydrate");
        check(dst.status().find("\"offline_complete\":true") != forkfs::String::npos,
              "status JSON reports offline_complete=true after hydrate");

        tiered->detach();
        check(pins_released.load() >= 1, "detach/hydrate released remote pins");
    }

    // 3b. Verify background pin renewal backs off on persistent 401 instead of spinning in a tight loop!
    {
        auto backoff_dir = tmp / "dst_backoff";
        Container::create(backoff_dir.string());
        Container bc(backoff_dir.string());
        Namespace(bc).initialize();

        // First lazy-pull normally so bc has a persisted remote backing.
        {
            auto t1 = TieredRevisionService::create(bc, cfg, "origin");
            PullOptions bo_opts;
            bo_opts.ref_or_revision = "main";
            bo_opts.local_revision_name = "bo-v2";
            (void)t1->pull_lazy(bo_opts);
        }

        // Now attach with a 1s-due pin whose /renew returns persistent 401;
        // after 1.5s, exactly 1 attempt should have run (backed off by >=2s instead of spinning!).
        short_pin_and_401_renew.store(true);
        renew_calls.store(0);
        auto tiered_bo = TieredRevisionService::create(bc, cfg, "origin");
        tiered_bo->attach();
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        tiered_bo->detach();
        short_pin_and_401_renew.store(false);
        check(renew_calls.load() >= 1 && renew_calls.load() <= 2,
              "background pin renewal backed off after persistent 401 instead of spinning");

        // 3c. Verify attach() while offline retries initial pin acquisition in the background once online!
        offline.store(true);
        int pins_before_offline_attach = pins_created.load();
        auto tiered_rec = TieredRevisionService::create(bc, cfg, "origin");
        tiered_rec->attach();
        check(pins_created.load() == pins_before_offline_attach, "no pin acquired while offline");
        offline.store(false);
        // Backoff after 1 failed initial acquire is 2s; poll up to 3.5s for background recovery.
        for (int i = 0; i < 35 && pins_created.load() == pins_before_offline_attach; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        check(pins_created.load() > pins_before_offline_attach,
              "background renewal loop acquired missing pin once remote came back online");

        // 3d. Forgetting all labels for a lazy revision + running GC prunes unreachable remote backings,
        //     releases the remote pin, and restores offline_complete=true!
        int rel_before_prune = pins_released.load();
        Namespace(bc).forget_revision("bo-v2");
        (void)bc.gc_run();
        check(bc.list_remote_backings().empty(), "online GC pruned unreachable remote_backing after forget_revision");
        check(bc.is_offline_complete(), "offline_complete restored to true after pruning unreachable backing");
        check(pins_released.load() >= rel_before_prune + 1,
              "pruning unreachable backing via GC released remote pin");

        // Verify offline collect_garbage() also prunes unreachable remote backings and releases pins!
        {
            PullOptions bo_opts2;
            bo_opts2.ref_or_revision = "main";
            bo_opts2.local_revision_name = "bo-v2-offline";
            (void)tiered_rec->pull_lazy(bo_opts2);
            check(!bc.is_offline_complete(), "container is again not offline_complete after lazy pull");
            int rel_before_off = pins_released.load();
            Namespace(bc).forget_revision("bo-v2-offline");
            (void)bc.collect_garbage();
            check(bc.list_remote_backings().empty(), "offline GC pruned unreachable remote_backing");
            check(bc.is_offline_complete(), "offline_complete restored after offline GC");
            check(pins_released.load() >= rel_before_off + 1,
                  "offline GC pruning backing released remote pin");
        }

        // 3e. Verify backing registration & attached RemoteObjectSource refresh survive a failing optional --fork
        //     (e.g., when the requested fork World name already exists, such as "main")!
        {
            auto rpc_puller = TieredRevisionService::create(bc, cfg, "origin");
            PullOptions fail_fork;
            fail_fork.ref_or_revision = "main";
            fail_fork.local_revision_name = "bo-v2-forkfail";
            fail_fork.fork_world_name = "main"; // already exists!
            bool fork_threw = false;
            try {
                (void)rpc_puller->pull_lazy(fail_fork);
            } catch (const std::exception&) {
                fork_threw = true;
            }
            check(fork_threw, "pull_lazy with existing fork_world_name throws");
            // Committed revision label MUST still be readable through the attached daemon service!
            Namespace ro_ff(bc, "bo-v2-forkfail", true);
            check(ro_ff.read_at("/big.bin", 0, 65536) == chunk_a,
                  "lazy revision remains readable through attached service after optional fork fails");
        }

        // 3f. Reject lazy pulls from a remote (repository_id or endpoint) that the attached service cannot serve,
        //     while accepting matching remote with trailing-slash endpoint normalization!
        {
            const size_t backings_before = bc.list_remote_backings().size();

            // Different repository_id -> rejected before importing or creating backing
            RemoteServiceConfig diff_repo_cfg = cfg;
            diff_repo_cfg.repository_id = "ffffffffffffffffffffffffffffffff";
            auto diff_repo_puller = TieredRevisionService::create(bc, diff_repo_cfg, "other-repo");
            PullOptions diff_repo_opts;
            diff_repo_opts.ref_or_revision = "main";
            diff_repo_opts.local_revision_name = "rejected-diff-repo";
            bool diff_repo_rejected = false;
            try {
                (void)diff_repo_puller->pull_lazy(diff_repo_opts);
            } catch (const std::runtime_error& e) {
                diff_repo_rejected =
                    forkfs::String(e.what()).find("attached to a different Revision Service") != forkfs::String::npos;
            }
            check(diff_repo_rejected, "lazy pull from different repository_id rejected while attached");
            check(bc.list_remote_backings().size() == backings_before,
                  "rejected diff-repo lazy pull did not persist remote backing");

            // Different endpoint -> rejected before importing or creating backing
            RemoteServiceConfig diff_ep_cfg = cfg;
            diff_ep_cfg.endpoint = "http://127.0.0.1:1";
            auto diff_ep_puller = TieredRevisionService::create(bc, diff_ep_cfg, "other-ep");
            PullOptions diff_ep_opts;
            diff_ep_opts.ref_or_revision = "main";
            diff_ep_opts.local_revision_name = "rejected-diff-ep";
            bool diff_ep_rejected = false;
            try {
                (void)diff_ep_puller->pull_lazy(diff_ep_opts);
            } catch (const std::runtime_error& e) {
                diff_ep_rejected =
                    forkfs::String(e.what()).find("attached to a different Revision Service") != forkfs::String::npos;
            }
            check(diff_ep_rejected, "lazy pull from different endpoint rejected while attached");
            check(bc.list_remote_backings().size() == backings_before,
                  "rejected diff-endpoint lazy pull did not persist remote backing");

            // Matching endpoint with trailing slash + same repository_id -> accepted!
            RemoteServiceConfig slash_cfg = cfg;
            slash_cfg.endpoint = cfg.endpoint + "/";
            auto slash_puller = TieredRevisionService::create(bc, slash_cfg, "origin");
            PullOptions slash_opts;
            slash_opts.ref_or_revision = "main";
            slash_opts.local_revision_name = "bo-v2-slash-ok";
            auto slash_res = slash_puller->pull_lazy(slash_opts);
            check(slash_res.local_revision == "bo-v2-slash-ok",
                  "lazy pull with trailing-slash matching endpoint accepted while attached");
        }

        // 3g. Hydrating with a failing optional --fork (existing World "main") MUST still refresh
        //     the attached service and release stale remote pins!
        {
            check(!bc.list_remote_backings().empty(), "bc has active remote backing before hydration");
            check(tiered_rec->stats().active_pins >= 1, "attached service holds active remote pin before hydration");
            int rel_before_hyd = pins_released.load();

            RemoteRevisionProvider hyd_remote(cfg);
            LocalRevisionProvider hyd_local(bc);
            PullOptions hyd_opts;
            hyd_opts.ref_or_revision = rev_hex_encode(hyd_local.resolve_revision_selector("bo-v2-slash-ok"));
            hyd_opts.by_id = true;
            hyd_opts.local_revision_name = "bo-v2-hyd-forkfail";
            hyd_opts.fork_world_name = "main"; // already exists!
            bool hyd_fork_threw = false;
            try {
                (void)hyd_remote.pull_revision(hyd_local, hyd_opts);
            } catch (const std::exception&) {
                hyd_fork_threw = true;
            }
            check(hyd_fork_threw, "pull_revision with existing fork_world_name throws");
            check(bc.list_remote_backings().empty() && bc.is_offline_complete(),
                  "hydration cleared remote backings despite optional fork failure");
            check(tiered_rec->stats().active_pins == 0 && pins_released.load() >= rel_before_hyd + 1,
                  "attached service refreshed and released stale remote pin even when hydration fork threw");
        }

        tiered_rec->detach();
    }

    // 4. Stop server completely, reopen dst offline, verify ALL chunks & GC work 100% offline!
    stop.store(true);
    int wake = ::socket(AF_INET, SOCK_STREAM, 0);
    if (wake >= 0) {
        (void)::connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::close(wake);
    }
    if (server.joinable()) server.join();
    if (srv >= 0) { ::close(srv); srv = -1; }

    {
        Container dst_offline(dst_dir.string());
        check(dst_offline.is_offline_complete(), "reopened container remains offline_complete=true");
        Namespace ro(dst_offline, "lazy-v2", true);
        check(ro.read_at("/big.bin", 0, 196608) == Bytes(big_file.begin(), big_file.begin() + 196608),
              "chunks 0..2 of hydrated revision readable 100% offline");
        check(ro.read_at("/big.bin", 196608, 131072) == Bytes(big_file.begin() + 196608, big_file.end()),
              "chunks 3..4 of hydrated revision readable 100% offline");
        Namespace work(dst_offline, "mode-a-work", false);
        check(work.read_at("/big.bin", 0, 65536) == chunk_a, "fork chunk 0 readable offline");
        check(work.read_at("/big.bin", 65536, 65536) == Bytes(65536, 'M'), "fork modified chunk 1 readable offline");
        check(work.read_at("/big.bin", 131072, 65536) == chunk_c, "fork chunk 2 readable offline");
        (void)dst_offline.collect_garbage();
        dst_offline.verify();
    }
}

} // namespace

int main() {
    auto tmp = std::filesystem::temp_directory_path() /
               ("forkfs_tiered_rev_test_" + std::to_string(::getpid()));
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    try {
        test_tiered_lazy_fork_cache_offline_and_hydrate(tmp);
    } catch (const std::exception& e) {
        std::cerr << "UNCAUGHT EXCEPTION: " << e.what() << "\n";
        std::filesystem::remove_all(tmp);
        return 1;
    }
    std::filesystem::remove_all(tmp);
    std::cout << "tiered_revision_test: ALL PASSED\n";
    return 0;
}
