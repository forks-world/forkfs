#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include "forkfs_string.h"
#include <thread>
#include <utility>
#include <vector>
#include "level_store.h"

namespace forkfs {
class Container;

struct GcOptions {
    size_t mark_budget = 256;
    size_t scan_budget = 1024;
    size_t sweep_batch_size = 256;
    size_t max_live_bytes = 64 * 1024 * 1024;
    bool compact = true;
    uint32_t pace_ms = 5;
};

struct GcStatus {
    forkfs::String phase = "idle";
    bool active = false;
    bool background_running = false;
    uint64_t round = 0;
    uint64_t start_sequence = 0;
    size_t live_objects = 0;
    size_t live_bytes_estimate = 0;
    size_t pending_marks = 0;
    size_t scanned_objects = 0;
    size_t scanned_registry_roots = 0;
    size_t collected_objects = 0;
    size_t collected_roots = 0;
    uint64_t reclaimed_bytes = 0;
    size_t segments_unlinked = 0;
    size_t segments_compacted = 0;
    uint64_t segment_bytes_reclaimed = 0;
    size_t sweep_batches = 0;
    size_t barrier_remarks = 0;
    uint64_t rounds_completed = 0;
    uint64_t rounds_cancelled = 0;
    uint64_t rounds_failed = 0;
    uint64_t total_collected_objects = 0;
    uint64_t total_collected_roots = 0;
    uint64_t total_reclaimed_bytes = 0;
    uint64_t total_segments_unlinked = 0;
    uint64_t total_segments_compacted = 0;
    uint64_t total_segment_bytes_reclaimed = 0;
    uint64_t last_duration_ns = 0;
    forkfs::String last_error;
    forkfs::String to_json() const;
};

// Incremental, online physical garbage collector for LevelDB CoW repositories.
// Uses a LevelDB MVCC snapshot for lock-free mark/scan and a write barrier on
// root publication + directory cursor manifest pins to preserve live objects
// across concurrent foreground reads, writes, mounts, and handles.
class GcEngine {
public:
    using Id = std::array<unsigned char, 32>;
    explicit GcEngine(Container& container);
    ~GcEngine();
    GcEngine(const GcEngine&) = delete;
    GcEngine& operator=(const GcEngine&) = delete;

    // Step-driven / synchronous online GC API.
    GcStatus start(const GcOptions& options = {});
    GcStatus step();
    GcStatus run(const GcOptions& options = {});
    GcStatus cancel();
    GcStatus status() const;

    // Background worker lifecycle (used by resident `forkfsd serve --rpc`).
    void start_worker();
    void stop_worker();
    GcStatus trigger_background(const GcOptions& options = {});
    bool wait_idle(std::chrono::milliseconds timeout = std::chrono::seconds(30));

    // Called under Container::mutex_ when a new directory cursor pins a manifest.
    void pin_manifest_locked(const Id& manifest);

    // Called under Container::mutex_ when staged hydration imports objects before revision binding.
    void pin_objects_locked(const std::vector<Id>& objects);

private:
    enum class Phase { Idle, Marking, ReMarking, SweepingRegistry, SweepingObjects, Compacting };
    static const char* phase_name(Phase p);
    void validate_options(const GcOptions& options) const;
    void check_memory_budget() const;
    void trace_items(const LevelStore::Snapshot& snap, size_t budget);
    void enqueue_root(const forkfs::String& key, const Id& id, const std::vector<unsigned char>& payload);
    void drain_barrier_into_remark(LevelStore::Snapshot& remark_snap,
                                   std::vector<forkfs::String>& dirty_roots,
                                   std::vector<Id>& dirty_manifests,
                                   std::vector<Id>& dirty_objects);
    void fail_round_locked(const forkfs::String& error);
    void cleanup_round_locked();
    void sync_status_locked();
    void worker_loop();

    Container& container_;
    mutable std::mutex exec_mutex_;
    mutable std::mutex state_mutex_;
    std::condition_variable state_cv_;

    // Protected by exec_mutex_ (and read/synced under state_mutex_ for status()).
    Phase phase_ = Phase::Idle;
    GcOptions options_{};
    LevelStore::Snapshot start_snap_{};
    LevelStore::Snapshot remark_snap_{};
    std::set<Id> live_;
    std::set<Id> live_remote_refs_;
    std::set<forkfs::String> start_backing_revs_;
    std::set<Id> remote_backed_ids_;
    std::set<std::pair<Id, int>> expanded_;
    std::vector<std::pair<Id, int>> pending_;
    std::vector<Id> pending_sweep_objects_;
    std::vector<std::pair<forkfs::String, Id>> pending_sweep_roots_;
    forkfs::String root_cursor_;
    forkfs::String registry_cursor_;
    forkfs::String object_cursor_;
    bool roots_eof_ = false;
    bool registry_eof_ = false;
    bool object_eof_ = false;
    size_t scanned_objects_ = 0;
    size_t scanned_registry_roots_ = 0;
    size_t collected_objects_ = 0;
    size_t collected_roots_ = 0;
    uint64_t reclaimed_bytes_ = 0;
    size_t segments_unlinked_ = 0;
    size_t segments_compacted_ = 0;
    uint64_t segment_bytes_reclaimed_ = 0;
    size_t sweep_batches_ = 0;
    size_t barrier_remarks_ = 0;
    std::chrono::steady_clock::time_point round_start_{};

    // Protected by state_mutex_ (leaf lock, safe under Container::mutex_).
    bool barrier_enabled_ = false;
    std::set<Id> dirty_manifests_;
    std::set<Id> dirty_objects_;
    GcStatus snapshot_status_{};

    // Background worker state (protected by state_mutex_).
    std::thread worker_thread_;
    bool worker_running_ = false;
    bool worker_stop_ = false;
    bool worker_requested_ = false;
    GcOptions worker_options_{};
};
}
