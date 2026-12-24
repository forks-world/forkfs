#include "container.h"
#include "namespace.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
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

Bytes filled(unsigned char ch, size_t n) {
    return Bytes(n, ch);
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag) {
        auto base = std::filesystem::temp_directory_path();
        path = base / ("ff-online-gc-" + tag + "-" + std::to_string(getpid()) + "-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void test_directory_cursor_pin() {
    TempDir tmp("dirpin");
    auto repo = (tmp.path / "db").string();
    forkfs::Container::create(repo);
    forkfs::Container c(repo);
    forkfs::Namespace fs(c);
    fs.initialize();
    fs.mkdir("/dir");
    for (int i = 0; i < 20; ++i) {
        fs.write("/dir/f" + forkfs::to_string(i), bytes_of("orig-" + forkfs::to_string(i)));
    }
    auto cursor = fs.open_directory("/dir");
    auto first = fs.read_directory(cursor, 5, true);
    CHECK(first.names.size() == 5 && !first.eof);

    // Mutate and delete entries so cursor's pinned manifest is no longer world/main.
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < 20; ++i) {
            fs.write("/dir/f" + forkfs::to_string(i), filled(static_cast<unsigned char>(round + i + 1), 4096));
        }
    }
    for (int i = 5; i < 20; ++i) fs.remove("/dir/f" + forkfs::to_string(i), false);

    forkfs::GcOptions opts;
    opts.mark_budget = 8;
    opts.scan_budget = 16;
    opts.sweep_batch_size = 4;
    opts.compact = true;
    auto st1 = c.gc_run(opts);
    CHECK(!st1.active && st1.rounds_completed == 1);
    CHECK(st1.collected_objects > 0 && st1.reclaimed_bytes > 0);

    // Cursor must still read every remaining original entry with original size!
    size_t total_names = first.names.size();
    for (const auto& e : first.entries) {
        CHECK(e.inode.size == forkfs::String("orig-").size() + e.name.size() - 1);
    }
    while (true) {
        auto page = fs.read_directory(cursor, 6, true);
        total_names += page.names.size();
        for (const auto& e : page.entries) {
            CHECK(e.inode.size == forkfs::String("orig-").size() + e.name.size() - 1);
        }
        if (page.eof) break;
    }
    CHECK(total_names == 20);
    fs.rewind_directory(cursor);
    auto again = fs.read_directory(cursor, 20, false);
    CHECK(again.names.size() == 20 && again.eof);

    // Release cursor and verify pinned snapshot objects are now reclaimed.
    cursor = forkfs::Namespace::DirectoryCursor{};
    auto st2 = c.gc_run(opts);
    CHECK(st2.collected_objects > 0);
    c.verify();
    fs.verify();
}

void test_open_unlink_orphan_retention() {
    TempDir tmp("orphan");
    auto repo = (tmp.path / "db").string();
    forkfs::Container::create(repo);
    forkfs::Container c(repo);
    forkfs::Namespace fs(c);
    fs.initialize();

    // Multi-chunk file (> 64 KiB) to test orphan tree + chunks retention across online GC.
    auto payload = filled(0x5a, 140 * 1024);
    fs.write("/big", payload);
    auto h = fs.open("/big", forkfs::Namespace::Access::ReadWrite);
    fs.remove("/big", false);
    fs.write("/big", bytes_of("replacement"));
    for (int i = 0; i < 6; ++i) fs.write("/churn", filled(static_cast<unsigned char>(i + 1), 16384));

    forkfs::GcOptions opts;
    opts.mark_budget = 8;
    opts.scan_budget = 16;
    opts.sweep_batch_size = 4;
    auto st1 = c.gc_run(opts);
    CHECK(st1.collected_objects > 0);

    // Orphan handle must still read exact bytes and allow further writes.
    auto got = fs.handle_read(h, 0, payload.size());
    CHECK(got == payload);
    fs.handle_write(h, 0, bytes_of("patched"));
    CHECK(fs.handle_read(h, 0, 7) == bytes_of("patched"));
    CHECK(fs.read("/big") == bytes_of("replacement"));

    // Close handle -> orphan roots released -> next GC reclaims orphan payload!
    fs.close(h);
    auto st2 = c.gc_run(opts);
    CHECK(st2.collected_objects > 0);
    CHECK(fs.read("/big") == bytes_of("replacement"));
    c.verify();
    fs.verify();
}

void test_write_barrier_resurrection_mid_sweep() {
    TempDir tmp("resurrect");
    auto repo = (tmp.path / "db").string();
    forkfs::Container::create(repo);
    forkfs::Container c(repo);
    forkfs::Namespace fs(c);
    fs.initialize();

    // Create several dead objects including one we will resurrect mid-sweep.
    const auto phoenix = bytes_of("phoenix-exact-bytes-must-survive-resurrection");
    fs.write("/target", phoenix);
    fs.write("/target", bytes_of("newer-content"));
    for (int i = 0; i < 12; ++i) fs.write("/junk", filled(static_cast<unsigned char>(i + 10), 4096));
    fs.remove("/junk", false);

    forkfs::GcOptions opts;
    opts.mark_budget = 4;
    opts.scan_budget = 4;
    opts.sweep_batch_size = 2;
    opts.compact = false;
    auto st = c.gc_start(opts);
    CHECK(st.active);

    // Step until we enter sweeping_objects (after registry sweep has already run!).
    bool resurrected = false;
    while (st.active) {
        if (!resurrected && st.phase == "sweeping_objects") {
            fs.write("/resurrected", phoenix);
            resurrected = true;
        }
        st = c.gc_step();
    }
    CHECK(resurrected);
    CHECK(st.barrier_remarks >= 1);
    CHECK(st.collected_objects > 0);
    CHECK(fs.read("/resurrected") == phoenix);
    CHECK(fs.read("/target") == bytes_of("newer-content"));
    c.verify();
    fs.verify();
}

void test_cursor_opened_mid_gc() {
    TempDir tmp("midcursor");
    auto repo = (tmp.path / "db").string();
    forkfs::Container::create(repo);
    forkfs::Container c(repo);
    forkfs::Namespace fs(c);
    fs.initialize();
    fs.mkdir("/d");
    fs.write("/d/a", bytes_of("v0"));
    for (int i = 0; i < 6; ++i) fs.write("/d/a", bytes_of("dead-" + forkfs::to_string(i)));

    forkfs::GcOptions opts;
    opts.mark_budget = 2;
    opts.scan_budget = 4;
    opts.sweep_batch_size = 2;
    auto st = c.gc_start(opts);

    forkfs::Namespace::DirectoryCursor mid_cursor;
    bool opened = false;
    while (st.active) {
        if (!opened && st.phase == "remarking") {
            fs.write("/d/mid", bytes_of("mid-snapshot-file"));
            mid_cursor = fs.open_directory("/d");
            // Immediately delete /d/mid so ONLY mid_cursor pins it!
            fs.remove("/d/mid", false);
            opened = true;
        }
        st = c.gc_step();
    }
    CHECK(opened);
    auto page = fs.read_directory(mid_cursor, 16, true);
    bool saw_mid = false;
    for (const auto& e : page.entries) {
        if (e.name == "mid") {
            saw_mid = true;
            CHECK(e.inode.size == forkfs::String("mid-snapshot-file").size());
        }
    }
    CHECK(saw_mid);
    mid_cursor = forkfs::Namespace::DirectoryCursor{};
    c.verify();
    fs.verify();
}

void test_concurrent_background_gc_stress() {
    TempDir tmp("stress");
    auto repo = (tmp.path / "db").string();
    forkfs::Container::create(repo);
    forkfs::Container c(repo);
    forkfs::Namespace fs(c);
    fs.initialize();
    fs.write("/keep", bytes_of("pinned-in-base"));
    fs.snapshot("base");
    fs.fork("base", "work");
    c.start_gc_worker();

    std::atomic<bool> done{false};
    std::string writer_error;
    std::thread writer([&] {
        try {
            forkfs::Namespace main_fs(c, "main", false);
            forkfs::Namespace work_fs(c, "work", false);
            for (int i = 0; i < 80; ++i) {
                main_fs.write("/churn", filled(static_cast<unsigned char>(i & 0xff), 8192));
                work_fs.write("/w" + forkfs::to_string(i % 8), bytes_of("work-" + forkfs::to_string(i)));
                if (i % 10 == 0) {
                    auto h = main_fs.open("/churn", forkfs::Namespace::Access::Read);
                    auto cur = work_fs.open_directory("/");
                    auto p = work_fs.read_directory(cur, 16, true);
                    CHECK(!p.names.empty());
                    auto data = main_fs.handle_read(h, 0, 64);
                    CHECK(data.size() == 64);
                    main_fs.close(h);
                }
            }
        } catch (const std::exception& e) {
            writer_error = e.what();
        }
        done = true;
    });

    forkfs::GcOptions opts;
    opts.mark_budget = 16;
    opts.scan_budget = 32;
    opts.sweep_batch_size = 8;
    opts.compact = true;
    opts.pace_ms = 2;

    int triggered = 0;
    std::string main_error;
    try {
        while (!done.load() || triggered < 4) {
            c.trigger_gc(opts);
            ++triggered;
            CHECK(c.wait_gc_idle(std::chrono::seconds(30)));
            if (triggered >= 8 && done.load()) break;
        }
    } catch (const std::exception& e) {
        main_error = e.what();
    }
    writer.join();
    if (!main_error.empty()) throw std::runtime_error("main_error: " + main_error);
    if (!writer_error.empty()) throw std::runtime_error("writer_error: " + writer_error);

    // Final GC after writers settle.
    c.trigger_gc(opts);
    CHECK(c.wait_gc_idle(std::chrono::seconds(30)));
    c.stop_gc_worker();

    auto st = c.gc_status();
    CHECK(!st.active && !st.background_running);
    CHECK(st.rounds_failed == 0);
    CHECK(st.rounds_completed == static_cast<uint64_t>(triggered + 1));
    CHECK(st.total_collected_objects > 0 && st.total_reclaimed_bytes > 0);

    // Verify retained revision and both Worlds are intact.
    forkfs::Namespace rev_fs(c, "base", true);
    CHECK(rev_fs.read("/keep") == bytes_of("pinned-in-base"));
    forkfs::Namespace work_fs(c, "work", false);
    CHECK(work_fs.read("/keep") == bytes_of("pinned-in-base"));
    c.verify();
    fs.verify();
    work_fs.verify();
    rev_fs.verify();
}

void test_memory_budget_and_cancel() {
    TempDir tmp("budget");
    auto repo = (tmp.path / "db").string();
    forkfs::Container::create(repo);
    forkfs::Container c(repo);
    forkfs::Namespace fs(c);
    fs.initialize();
    for (int i = 0; i < 20; ++i) fs.write("/f" + forkfs::to_string(i), bytes_of("data-" + forkfs::to_string(i)));
    for (int i = 0; i < 10; ++i) fs.write("/f0", filled(static_cast<unsigned char>(i + 1), 2048));

    // Tiny memory budget must fail cleanly with ENOMEM and leave repository healthy.
    forkfs::GcOptions tight;
    tight.max_live_bytes = 256;
    bool got_enomem = false;
    try {
        (void)c.gc_run(tight);
    } catch (const std::system_error& e) {
        got_enomem = (e.code().value() == ENOMEM);
    }
    CHECK(got_enomem);
    auto failed_status = c.gc_status();
    CHECK(!failed_status.active && failed_status.rounds_failed == 1);
    CHECK(!failed_status.last_error.empty());

    // Start manual stepped GC, commit at least one sweep batch, then cancel cleanly.
    forkfs::GcOptions stepped;
    stepped.mark_budget = 8;
    stepped.scan_budget = 8;
    stepped.sweep_batch_size = 2;
    stepped.compact = false;
    auto st = c.gc_start(stepped);
    while (st.active && st.sweep_batches == 0) st = c.gc_step();
    CHECK(st.sweep_batches >= 1);
    auto cancelled = c.gc_cancel();
    CHECK(!cancelled.active && cancelled.rounds_cancelled == 1);
    c.verify();
    fs.verify();

    // Subsequent full GC collects remaining garbage cleanly.
    auto final_st = c.gc_run();
    CHECK(!final_st.active && final_st.rounds_completed == 1);
    c.verify();
    fs.verify();
}

void test_incremental_root_enumeration_skips_registry() {
    TempDir tmp("pagedroots");
    auto repo = (tmp.path / "db").string();
    forkfs::Container::create(repo);
    forkfs::Container c(repo);
    forkfs::Namespace fs(c);
    fs.initialize();

    // Create multiple non-registry roots (revisions + worlds) and heavy write churn
    // so historical registry roots vastly outnumber live non-registry roots.
    for (int i = 0; i < 6; ++i) {
        fs.write("/snap", bytes_of("rev-" + forkfs::to_string(i)));
        fs.snapshot("r" + forkfs::to_string(i));
    }
    fs.fork("r0", "w1");
    fs.fork("r1", "w2");
    for (int i = 0; i < 60; ++i) {
        fs.write("/churn", filled(static_cast<unsigned char>((i % 251) + 1), 2048));
    }
    fs.remove("/churn", false);

    // start() must return immediately in marking without scanning LevelDB roots synchronously.
    forkfs::GcOptions opts;
    opts.mark_budget = 2;
    opts.scan_budget = 2;
    opts.sweep_batch_size = 8;
    opts.compact = false;
    auto st = c.gc_start(opts);
    CHECK(st.active && st.phase == "marking");
    CHECK(st.live_objects == 0 && st.pending_marks == 0);

    // First step enumerates at most min(mark_budget, scan_budget) non-registry roots.
    st = c.gc_step();
    CHECK(st.active && st.phase == "marking");
    CHECK(st.live_objects > 0 && st.live_objects <= 2);

    size_t marking_steps = 1;
    while (st.active) {
        if (st.phase == "marking") ++marking_steps;
        st = c.gc_step();
    }
    CHECK(marking_steps > 2);
    CHECK(st.rounds_completed == 1);
    CHECK(st.collected_objects >= 50);
    CHECK(st.collected_roots >= 50);

    for (int i = 0; i < 6; ++i) {
        forkfs::Namespace rev(c, "r" + forkfs::to_string(i), true);
        CHECK(rev.read("/snap") == bytes_of("rev-" + forkfs::to_string(i)));
    }
    forkfs::Namespace w1(c, "w1", false);
    CHECK(w1.read("/snap") == bytes_of("rev-0"));
    forkfs::Namespace w2(c, "w2", false);
    CHECK(w2.read("/snap") == bytes_of("rev-1"));
    c.verify();
    fs.verify();
}
}

int main() {
    try {
        std::cout << "1: dir_cursor_pin\n" << std::flush;
        test_directory_cursor_pin();
        std::cout << "2: open_unlink_orphan\n" << std::flush;
        test_open_unlink_orphan_retention();
        std::cout << "3: resurrection_mid_sweep\n" << std::flush;
        test_write_barrier_resurrection_mid_sweep();
        std::cout << "4: cursor_opened_mid_gc\n" << std::flush;
        test_cursor_opened_mid_gc();
        std::cout << "5: concurrent_background_gc_stress\n" << std::flush;
        test_concurrent_background_gc_stress();
        std::cout << "6: memory_budget_and_cancel\n" << std::flush;
        test_memory_budget_and_cancel();
        std::cout << "7: incremental_root_enumeration_skips_registry\n" << std::flush;
        test_incremental_root_enumeration_skips_registry();
        std::cout << "online GC C++ tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAILED with exception: " << e.what() << '\n';
        return 1;
    }
}
