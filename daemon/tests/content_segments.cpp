#include "container.h"
#include "level_store.h"
#include "namespace.h"
#include "segment_store.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

#define CHECK(cond) do { if (!(cond)) throw std::runtime_error(std::string("CHECK failed at line ") + std::to_string(__LINE__) + ": " #cond); } while (0)

namespace {
using Bytes = std::vector<unsigned char>;

Bytes bytes_of(const forkfs::String& s) {
    return Bytes(s.begin(), s.end());
}

Bytes pattern(unsigned char seed, size_t n) {
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<unsigned char>((seed * 31 + i * 17) & 0xff);
    return b;
}

uint64_t dir_bytes(const std::filesystem::path& dir, bool only_seg = false) {
    uint64_t total = 0;
    if (!std::filesystem::exists(dir)) return 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        auto name = entry.path().filename().string();
        if (only_seg && !name.ends_with(".seg")) continue;
        if (!only_seg && (name.ends_with(".seg") || name == "LOCK")) continue;
        total += entry.file_size();
    }
    return total;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        auto base = std::filesystem::temp_directory_path();
        path = base / ("ff-seg-" + tag + "-" + std::to_string(getpid()) + "-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void test_metadata_payload_separation() {
    TempDir tmp("sep");
    auto repo = tmp.path / "db";
    forkfs::Container::create(repo.string());
    {
        forkfs::Container c(repo.string());
        CHECK(c.status().find("\"storage_format\":\"FFLDB003\"") != forkfs::String::npos);
        CHECK(c.status().find("\"segmented_objects\":true") != forkfs::String::npos);
        forkfs::Namespace fs(c);
        fs.initialize();
        // Empty file, small file, and multi-chunk files totaling > 1.5 MiB.
        fs.write("/empty", {});
        fs.write("/small", bytes_of("hello-segmented"));
        for (int i = 0; i < 8; ++i) {
            fs.write("/big-" + forkfs::to_string(i), pattern(static_cast<unsigned char>(i + 1), 200 * 1024));
        }
        fs.snapshot("v1");
        c.checkpoint(); // compact LevelDB SSTs so WAL does not hold write buffers
        c.verify();
        fs.verify();
    }
    const auto seg_bytes = dir_bytes(repo / "segments", true);
    const auto ldb_bytes = dir_bytes(repo, false);
    CHECK(seg_bytes >= 1500 * 1024);
    // LevelDB must only store tiny metadata + 28-byte location descriptors, never payloads!
    CHECK(ldb_bytes < seg_bytes / 10);

    // Reopen and verify full data fidelity.
    forkfs::Container c(repo.string());
    forkfs::Namespace fs(c);
    CHECK(fs.read("/empty").empty());
    CHECK(fs.read("/small") == bytes_of("hello-segmented"));
    for (int i = 0; i < 8; ++i) {
        CHECK(fs.read("/big-" + forkfs::to_string(i)) == pattern(static_cast<unsigned char>(i + 1), 200 * 1024));
    }
    c.verify();
    fs.verify();
}

void test_segment_compaction_and_reclaim() {
    TempDir tmp("reclaim");
    auto repo = tmp.path / "db";
    forkfs::Container::create(repo.string());
    forkfs::Container c(repo.string());
    forkfs::Namespace fs(c);
    fs.initialize();

    fs.write("/keep", bytes_of("retained-payload"));
    fs.snapshot("base");
    // Generate > 1 MiB of dead payload churn in the active segment.
    for (int i = 0; i < 16; ++i) {
        fs.write("/churn", pattern(static_cast<unsigned char>(i + 1), 64 * 1024));
    }
    fs.remove("/churn", false);

    const auto before_bytes = dir_bytes(repo / "segments", true);
    CHECK(before_bytes >= 1024 * 1024);

    // Online GC sweeps dead O/ descriptors, compacts fragmented segment, and unlinks old segment!
    auto st = c.gc_run();
    CHECK(!st.active && st.rounds_completed == 1);
    CHECK(st.collected_objects > 0);
    CHECK(st.segments_unlinked >= 1);
    CHECK(st.segments_compacted >= 1);
    CHECK(st.segment_bytes_reclaimed >= 900 * 1024);

    const auto after_bytes = dir_bytes(repo / "segments", true);
    CHECK(after_bytes < before_bytes / 5);

    // Second GC round must be idempotent (zero needless compaction or unlink).
    auto st2 = c.gc_run();
    CHECK(!st2.active && st2.collected_objects == 0);
    CHECK(st2.segments_unlinked == 0 && st2.segments_compacted == 0);

    // Retained data and verification must pass completely.
    forkfs::Namespace rev(c, "base", true);
    CHECK(rev.read("/keep") == bytes_of("retained-payload"));
    CHECK(fs.read("/keep") == bytes_of("retained-payload"));
    c.verify();
    fs.verify();
    rev.verify();
}

void test_segment_corruption_fails_closed() {
    TempDir tmp("corrupt");
    auto repo = tmp.path / "db";
    forkfs::Container::create(repo.string());
    {
        forkfs::Container c(repo.string());
        forkfs::Namespace fs(c);
        fs.initialize();
        fs.write("/secret", pattern(7, 8192));
        c.verify();
    }
    auto seg_file = repo / "segments" / "DATA-0000000000000001.seg";
    CHECK(std::filesystem::exists(seg_file));

    // Backup original segment.
    auto backup = tmp.path / "seg1.bak";
    std::filesystem::copy_file(seg_file, backup);

    // 1. Corrupt last byte of payload -> must fail closed on read & verify.
    {
        std::fstream f(seg_file, std::ios::in | std::ios::out | std::ios::binary);
        f.seekg(-1, std::ios::end);
        char byte = 0;
        f.read(&byte, 1);
        byte ^= 0x55;
        f.seekp(-1, std::ios::end);
        f.write(&byte, 1);
    }
    {
        forkfs::Container c(repo.string());
        bool failed = false;
        try {
            c.verify();
        } catch (const std::exception&) {
            failed = true;
        }
        CHECK(failed);
    }

    // 2. Corrupt 48-byte segment header -> must fail closed.
    std::filesystem::copy_file(backup, seg_file, std::filesystem::copy_options::overwrite_existing);
    {
        std::fstream f(seg_file, std::ios::in | std::ios::out | std::ios::binary);
        char byte = 'X';
        f.seekp(0, std::ios::beg);
        f.write(&byte, 1);
    }
    {
        forkfs::Container c(repo.string());
        bool failed = false;
        try {
            forkfs::Namespace fs(c);
            (void)fs.read("/secret");
        } catch (const std::exception&) {
            failed = true;
        }
        CHECK(failed);
    }

    // 3. Delete referenced segment -> must fail closed with ENOENT.
    std::filesystem::remove(seg_file);
    {
        forkfs::Container c(repo.string());
        bool failed = false;
        try {
            forkfs::Namespace fs(c);
            (void)fs.read("/secret");
        } catch (const std::exception&) {
            failed = true;
        }
        CHECK(failed);
    }
}

void test_concurrent_readers_during_segment_relocation() {
    TempDir tmp("concurrent");
    auto repo = tmp.path / "db";
    forkfs::Container::create(repo.string());
    forkfs::Container c(repo.string());
    forkfs::Namespace fs(c);
    fs.initialize();

    // Seed several live files whose objects will be repeatedly relocated during GC.
    for (int i = 0; i < 12; ++i) {
        fs.write("/live-" + forkfs::to_string(i), pattern(static_cast<unsigned char>(i + 10), 4096));
    }
    fs.snapshot("base");
    c.start_gc_worker();

    std::atomic<bool> stop{false};
    std::string reader_error;
    std::thread reader([&] {
        try {
            forkfs::Namespace rfs(c, "base", true);
            while (!stop.load()) {
                for (int i = 0; i < 12; ++i) {
                    auto got = rfs.read("/live-" + forkfs::to_string(i));
                    if (got != pattern(static_cast<unsigned char>(i + 10), 4096)) {
                        throw std::runtime_error("reader data mismatch during segment relocation");
                    }
                }
            }
        } catch (const std::exception& e) {
            reader_error = e.what();
        }
    });

    for (int round = 0; round < 4; ++round) {
        for (int j = 0; j < 10; ++j) {
            fs.write("/churn", pattern(static_cast<unsigned char>(round * 16 + j), 32 * 1024));
        }
        fs.remove("/churn", false);
        forkfs::GcOptions opts;
        opts.mark_budget = 16;
        opts.scan_budget = 32;
        opts.sweep_batch_size = 8;
        opts.compact = true;
        opts.pace_ms = 1;
        c.trigger_gc(opts);
        CHECK(c.wait_gc_idle(std::chrono::seconds(30)));
    }
    stop = true;
    reader.join();
    c.stop_gc_worker();

    if (!reader_error.empty()) throw std::runtime_error("reader_error: " + reader_error);
    auto st = c.gc_status();
    CHECK(st.rounds_failed == 0 && st.rounds_completed == 4);
    CHECK(st.total_segments_unlinked >= 1);
    c.verify();
    fs.verify();
}

void test_sealed_segment_ceiling_monotonic() {
    TempDir tmp("ceiling");
    auto repo = tmp.path / "db";
    std::filesystem::create_directories(repo);
    forkfs::SegmentStore::create(repo.string());
    forkfs::SegmentStore segs(repo.string(), 2048);
    auto check_usage = [&](uint64_t files) {
        auto usage = segs.metrics();
        CHECK(usage.segment_files == files);
        CHECK(usage.segment_bytes == dir_bytes(repo / "segments", true));
    };

    CHECK(segs.active_segment_id() == 0);
    CHECK(segs.sealed_segment_ceiling() == 0);
    check_usage(0);

    // First append opens segment 1; nothing is sealed yet.
    auto p1 = pattern(1, 1500);
    auto loc1 = segs.append(forkfs::Journal::object_id(p1), p1);
    segs.sync();
    CHECK(loc1.segment_id == 1);
    CHECK(segs.active_segment_id() == 1);
    CHECK(segs.sealed_segment_ceiling() == 0);
    check_usage(1);
    auto extra = pattern(7, 16);
    CHECK(segs.append(forkfs::Journal::object_id(extra), extra).segment_id == 1);
    check_usage(1);

    // Unlinking active segment must fail closed.
    bool rejected_active = false;
    try {
        (void)segs.unlink_segment(1);
    } catch (const std::exception&) {
        rejected_active = true;
    }
    CHECK(rejected_active);

    // Second append exceeds 2048-byte limit and rolls over to segment 2.
    auto p2 = pattern(2, 1500);
    auto loc2 = segs.append(forkfs::Journal::object_id(p2), p2);
    segs.sync();
    CHECK(loc2.segment_id == 2);
    CHECK(segs.active_segment_id() == 2);
    CHECK(segs.sealed_segment_ceiling() == 1);
    check_usage(2);

    // Unlinking active segment 2 or future segment 3 must fail closed; sealed segment 1 succeeds.
    bool rejected_seg2 = false;
    try {
        (void)segs.unlink_segment(2);
    } catch (const std::exception&) {
        rejected_seg2 = true;
    }
    CHECK(rejected_seg2);
    bool rejected_future = false;
    try {
        (void)segs.unlink_segment(3);
    } catch (const std::exception&) {
        rejected_future = true;
    }
    CHECK(rejected_future);
    CHECK(segs.unlink_segment(1));
    check_usage(1);

    // seal_active() seals segment 2; ceiling advances to 2 and active becomes 0.
    CHECK(segs.seal_active() == 2);
    CHECK(segs.active_segment_id() == 0);
    CHECK(segs.sealed_segment_ceiling() == 2);
    CHECK(segs.unlink_segment(2));
    check_usage(0);

    // Append opens segment 3; abandon() seals it and advances ceiling to 3.
    auto p3 = pattern(3, 1500);
    auto loc3 = segs.append(forkfs::Journal::object_id(p3), p3);
    CHECK(loc3.segment_id == 3);
    CHECK(segs.active_segment_id() == 3);
    CHECK(segs.sealed_segment_ceiling() == 2);
    segs.abandon();
    CHECK(segs.active_segment_id() == 0);
    CHECK(segs.sealed_segment_ceiling() == 3);
    check_usage(1);

    // Reopening from disk starts with active == 0 and ceiling == max on-disk segment (3).
    {
        forkfs::SegmentStore reopened(repo.string(), 2048);
        CHECK(reopened.active_segment_id() == 0);
        CHECK(reopened.sealed_segment_ceiling() == 3);
        CHECK(reopened.metrics().segment_files == 1);
        auto p4 = pattern(4, 1500);
        auto loc4 = reopened.append(forkfs::Journal::object_id(p4), p4);
        reopened.sync();
        CHECK(loc4.segment_id == 4);
        CHECK(reopened.active_segment_id() == 4);
        CHECK(reopened.sealed_segment_ceiling() == 3);
        const auto usage = reopened.metrics(true);
        CHECK(usage.segment_files == 2);
        CHECK(usage.segment_bytes == dir_bytes(repo / "segments", true));
    }
}

void test_concurrent_rollover_during_online_reclaim() {
    TempDir tmp("rollover");
    auto repo = tmp.path / "db";
    forkfs::LevelStore::create(repo.string());
    // 8 KiB segment limit fits ~5 x 1536B records per segment so sweeps create
    // both dead segments (Phase A) and fragmented segments with > 4 KiB dead
    // bytes (Phase B relocation) while foreground writes roll segments concurrently.
    forkfs::LevelStore store(repo.string(), forkfs::LevelStore::default_object_cache_bytes, 8192);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> total_unlinked{0};
    std::atomic<uint64_t> total_compacted{0};
    std::string reclaim_error;

    std::thread reclaimer([&] {
        try {
            while (!stop.load()) {
                auto r = store.reclaim_segments(true, false);
                total_unlinked += r.segments_unlinked;
                total_compacted += r.segments_compacted;
            }
        } catch (const std::exception& e) {
            reclaim_error = e.what();
        }
    });

    std::vector<std::pair<forkfs::LevelStore::Id, Bytes>> live_records;
    std::vector<forkfs::LevelStore::Id> dead_ids;
    std::string writer_error;
    try {
        for (int i = 0; i < 100; ++i) {
            Bytes payload = pattern(static_cast<unsigned char>((i * 7 + 3) & 0xff), 1536);
            // Make every payload unique by embedding the index.
            payload[0] = static_cast<unsigned char>(i & 0xff);
            payload[1] = static_cast<unsigned char>((i >> 8) & 0xff);
            auto oid = forkfs::Journal::object_id(payload);

            std::vector<forkfs::Mutation> muts;
            forkfs::Mutation m;
            if (i % 5 == 0) {
                m.key = "live/" + forkfs::to_string(i);
                m.value = payload;
                live_records.emplace_back(oid, std::move(payload));
            } else {
                m.key = "dead/" + forkfs::to_string(i);
                m.value = std::move(payload);
                dead_ids.push_back(oid);
            }
            muts.push_back(std::move(m));
            store.transact(store.sequence(), muts);

            // Periodically sweep dead objects so sealed segments become dead/sparse while
            // foreground rollovers continue concurrently.
            if (dead_ids.size() >= 8) {
                std::vector<forkfs::String> dead_roots;
                for (int j = i - 10; j <= i; ++j) {
                    if (j >= 0 && j % 5 != 0) dead_roots.push_back("dead/" + forkfs::to_string(j));
                }
                (void)store.sweep_batch(store.sequence(), dead_ids, dead_roots);
                dead_ids.clear();
            }
        }
    } catch (const std::exception& e) {
        writer_error = e.what();
    }

    stop = true;
    reclaimer.join();

    if (!writer_error.empty()) throw std::runtime_error("writer_error: " + writer_error);
    if (!reclaim_error.empty()) throw std::runtime_error("reclaim_error: " + reclaim_error);

    // One final reclaim pass ensures sealed dead/sparse segments are reclaimed.
    auto final_r = store.reclaim_segments(true, false);
    total_unlinked += final_r.segments_unlinked;
    total_compacted += final_r.segments_compacted;
    CHECK(total_unlinked.load() >= 1);
    CHECK(total_compacted.load() >= 1);

    // Every single committed live object must survive bit-for-bit intact!
    for (const auto& [oid, expected] : live_records) {
        CHECK(store.object(oid) == expected);
    }
    store.verify();
}

void test_stale_staging_segment_recovered_on_open() {
    TempDir tmp("staging");
    auto repo = tmp.path / "db";
    forkfs::Container::create(repo.string());
    {
        forkfs::Container c(repo.string());
        forkfs::Namespace fs(c);
        fs.initialize();
        fs.write("/keep", bytes_of("committed-before-crash"));
        c.verify();
    }
    // Simulate a crash mid-header-write leaving a truncated staging segment file.
    auto stale_tmp = repo / "segments" / "DATA-0000000000000009.seg.tmp";
    {
        std::ofstream f(stale_tmp, std::ios::binary | std::ios::trunc);
        f.write("FFSEG001", 8);
    }
    CHECK(std::filesystem::exists(stale_tmp));

    // Reopening must discard the incomplete staging file cleanly without failing verify/gc.
    {
        forkfs::Container c(repo.string());
        CHECK(!std::filesystem::exists(stale_tmp));
        c.verify();
        forkfs::Namespace fs(c);
        CHECK(fs.read("/keep") == bytes_of("committed-before-crash"));
        fs.verify();
        auto st = c.gc_run();
        CHECK(!st.active && st.rounds_completed == 1);
        // Subsequent writes must advance from real max segment (1 -> 2), ignoring stale .tmp (9).
        fs.write("/after", bytes_of("written-after-recovery"));
        CHECK(fs.read("/after") == bytes_of("written-after-recovery"));
        c.verify();
    }
    CHECK(std::filesystem::exists(repo / "segments" / "DATA-0000000000000002.seg"));
    CHECK(!std::filesystem::exists(repo / "segments" / "DATA-0000000000000009.seg"));
}
}

int main() {
    try {
        test_metadata_payload_separation();
        test_segment_compaction_and_reclaim();
        test_segment_corruption_fails_closed();
        test_concurrent_readers_during_segment_relocation();
        test_sealed_segment_ceiling_monotonic();
        test_concurrent_rollover_during_online_reclaim();
        test_stale_staging_segment_recovered_on_open();
        std::cout << "content segments C++ tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAILED: " << e.what() << '\n';
        return 1;
    }
}
