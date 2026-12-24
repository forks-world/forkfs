#pragma once
#include "container.h"
#include "journal.h"
#include "remote_revision_provider.h"
#include "revision_service.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace forkfs {

struct LazyPullResult {
    ObjectId revision_id{};
    forkfs::String local_revision;
    forkfs::String forked_world;
    uint64_t metadata_objects_imported = 0;
    uint64_t metadata_bytes_imported = 0;
    uint64_t deferred_chunk_objects = 0;
    uint64_t deferred_chunk_bytes = 0;
    bool offline_complete = false;

    forkfs::String to_json() const;
};

// Unified tiered RevisionService combining:
//   1. Authoritative local LevelStore + SegmentStore (LocalRevisionProvider)
//   2. Isolated bounded-LRU ReadCache with singleflight dedup (never enters GcEngine)
//   3. RemoteRevisionProvider with auto-renewing remote read pins
//
// Powers both remote read-only revision views and Mode A lazy writable Forks:
//   - Metadata tree is imported and cryptographically verified locally.
//   - Large unmodified content chunks (`\0forkfs/chunk/*`) are fetched lazily on demand.
//   - New writes in a Mode A forked World land locally in SegmentStore (CoW).
//   - Cache hits work offline; uncached remote misses fail explicitly with EIO (REMOTE_UNAVAILABLE),
//     never fabricating ENOENT or sparse zero holes.
class TieredRevisionService final : public RemoteObjectSource,
                                    public std::enable_shared_from_this<TieredRevisionService> {
public:
    static std::shared_ptr<TieredRevisionService> create(Container& container,
                                                         RemoteServiceConfig remote_cfg,
                                                         forkfs::String remote_name = "");
    ~TieredRevisionService() override;

    TieredRevisionService(const TieredRevisionService&) = delete;
    TieredRevisionService& operator=(const TieredRevisionService&) = delete;

    // Attaches this tiered service as the container's RemoteObjectSource, loads persisted
    // lazy remote backings, acquires/renews remote pins, and starts background lease renewal.
    void attach();

    // Stops background renewal, detaches from Container, and releases active remote pins.
    void detach();

    // Mode A lazy pull / remote read-only view import:
    //   Imports and verifies complete metadata tree + inline/symlink/xattr leaves atomically,
    //   leaves `\0forkfs/chunk/*` objects remote-backed, persists backing metadata, binds
    //   local_revision_name, runs Namespace::verify(), and optionally forks a writable World.
    LazyPullResult pull_lazy(const PullOptions& opts);

    // Hydrates all deferred objects (and full ancestry) of a lazy-backed revision into
    // authoritative local storage and removes its remote backing, making it 100% offline-complete.
    PullResult hydrate_revision(const forkfs::String& revision_id_or_name,
                                const forkfs::String& local_revision_name,
                                const forkfs::String& fork_world_name = "");

    // RemoteObjectSource interface (invoked by Journal::get_object on local miss).
    std::optional<Bytes> fetch_object(const ObjectId& id) override;
    RemoteTierStats stats() const override;
    void refresh_backings() override;
    bool serves_remote(const forkfs::String& endpoint, const forkfs::String& repository_id) const override;

    RemoteRevisionProvider& remote() { return remote_; }
    const RemoteRevisionProvider& remote() const { return remote_; }

private:
    TieredRevisionService(Container& container,
                          RemoteServiceConfig remote_cfg,
                          forkfs::String remote_name);

    struct PinEntry {
        forkfs::String pin_id;
        std::vector<ObjectId> revisions;
        std::chrono::steady_clock::time_point next_renew{};
        uint32_t renew_failures = 0;
        bool read_only_fallback = false;
    };

    struct BackingSnapshot {
        uint64_t journal_sequence = 0;
        std::map<ObjectId, ObjectId> object_to_revision;
        std::set<ObjectId> active_revisions;
    };

    BackingSnapshot read_backing_snapshot_unlocked() const;
    void acquire_pin_unlocked(const std::vector<ObjectId>& revs,
                              const forkfs::String& reason,
                              PinEntry& out);
    void install_pin_entry(const ObjectId& rev_id, PinEntry pe, bool require_existing);
    void schedule_pin_backoff(const ObjectId& rev_id,
                              const forkfs::String& expected_pin_id,
                              const forkfs::String& err);
    void renewal_loop();
    void release_all_pins_best_effort();

    Container& container_;
    RemoteRevisionProvider remote_;
    forkfs::String remote_name_;

    // Serializes backing snapshot capture+application (strict lock order: refresh_mu_ -> Container::mutex_ -> mu_).
    std::mutex refresh_mu_;
    mutable std::mutex mu_;
    bool attached_ = false;
    bool has_applied_backing_seq_ = false;
    uint64_t applied_backing_seq_ = 0;
    bool stop_renew_ = false;
    std::condition_variable renew_cv_;
    std::thread renew_thread_;

    // Maps deferred ObjectId -> owning remote revision_id (so we know which pin/revision scope to query).
    std::map<ObjectId, ObjectId> object_to_revision_;
    // Active remote pin per revision_id (or shared pin).
    std::map<ObjectId, PinEntry> rev_pins_;
    ServiceLimits limits_{};

    std::atomic<uint64_t> cache_hits_{0};
    std::atomic<uint64_t> cache_misses_{0};
    std::atomic<uint64_t> remote_fetches_{0};
    std::atomic<uint64_t> remote_errors_{0};
    forkfs::String last_error_;
};

} // namespace forkfs
