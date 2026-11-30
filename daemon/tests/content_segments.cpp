#include "container.h"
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

Bytes bytes_of(const std::string& s) {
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
        CHECK(c.status().find("\"storage_format\":\"FFLDB003\"") != std::string::npos);
        CHECK(c.status().find("\"segmented_objects\":true") != std::string::npos);
        forkfs::Namespace fs(c);
        fs.initialize();
        // Empty file, small file, and multi-chunk files totaling > 1.5 MiB.
        fs.write("/empty", {});
        fs.write("/small", bytes_of("hello-segmented"));
        for (int i = 0; i < 8; ++i) {
            fs.write("/big-" + std::to_string(i), pattern(static_cast<unsigned char>(i + 1), 200 * 1024));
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
        CHECK(fs.read("/big-" + std::to_string(i)) == pattern(static_cast<unsigned char>(i + 1), 200 * 1024));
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
        fs.write("/live-" + std::to_string(i), pattern(static_cast<unsigned char>(i + 10), 4096));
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
                    auto got = rfs.read("/live-" + std::to_string(i));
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
}

int main() {
    try {
        test_metadata_payload_separation();
        test_segment_compaction_and_reclaim();
        test_segment_corruption_fails_closed();
        test_concurrent_readers_during_segment_relocation();
        std::cout << "content segments C++ tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAILED: " << e.what() << '\n';
        return 1;
    }
}
