#pragma once
#include "container.h"
#include "revision_wire.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include "forkfs_string.h"
#include <utility>
#include <vector>

namespace forkfs {

class RevisionServiceError : public std::runtime_error {
public:
    int http_status = 0;
    forkfs::String code;
    bool retryable = false;

    RevisionServiceError(int status, forkfs::String err_code, const forkfs::String& msg, bool is_retryable = false)
        : std::runtime_error(msg.c_str()),
          http_status(status),
          code(std::move(err_code)),
          retryable(is_retryable) {}
};

struct RevisionMeta {
    ObjectId revision_id{};
    ObjectId manifest_id{};
    ObjectId parent_revision_id{};
    uint64_t source_sequence = 0;
    ObjectId inventory_root{};
    uint64_t object_count = 0;
    uint64_t payload_bytes = 0;
    std::vector<forkfs::String> codecs_used;
    forkfs::String verified_at;
};

struct RefHead {
    forkfs::String name;
    ObjectId revision_id{};
    ObjectId manifest_id{};
    uint64_t generation = 0;
    forkfs::String updated_at;
    forkfs::String publisher;
    forkfs::String durability;
};

struct PublishReceipt {
    forkfs::String receipt_id;
    forkfs::String request_id;
    forkfs::String repository_id;
    forkfs::String ref;
    ObjectId revision_id{};
    ObjectId manifest_id{};
    ObjectId inventory_root{};
    uint64_t generation = 0;
    forkfs::String durability;
    forkfs::String committed_at;
};

struct ClosureSummary {
    ObjectId revision_id{};
    RevDescriptor descriptor{};
    std::map<ObjectId, uint32_t> objects;
    uint64_t object_count = 0;
    uint64_t payload_bytes = 0;
};

// Abstract revision provider contract decoupled from local LevelDB vs remote Revision Service.
class RevisionProvider {
public:
    virtual ~RevisionProvider() = default;
    virtual bool is_remote() const = 0;
    virtual std::optional<RefHead> resolve_ref(const forkfs::String& ref_name) = 0;
    virtual std::vector<RefHead> list_refs(const forkfs::String& prefix = "") = 0;
    virtual std::optional<RevisionMeta> get_revision_meta(const ObjectId& revision_id) = 0;
    virtual Bytes get_object(const ObjectId& id) = 0;
};

// RAII guard holding a persistent local publish_pin root in Container so local GC
// (both online incremental GcEngine and offline collect_garbage) cannot collect a
// revision or its ancestors while an upload is in flight.
class PublishPinGuard {
public:
    PublishPinGuard() = default;
    PublishPinGuard(Container& container, const ObjectId& revision_id);
    static PublishPinGuard adopt(Container& container, forkfs::String existing_pin_id);
    ~PublishPinGuard();

    PublishPinGuard(const PublishPinGuard&) = delete;
    PublishPinGuard& operator=(const PublishPinGuard&) = delete;
    PublishPinGuard(PublishPinGuard&& other) noexcept;
    PublishPinGuard& operator=(PublishPinGuard&& other) noexcept;

    const forkfs::String& pin_id() const { return pin_id_; }
    void release();

private:
    Container* container_ = nullptr;
    forkfs::String pin_id_;
};

// RAII guard protecting staged object IDs imported across bounded streaming batches
// from concurrent online/offline GC until the revision's persistent publish_pin is acquired.
class HydrationPinGuard {
public:
    HydrationPinGuard() = default;
    explicit HydrationPinGuard(Container& container);
    ~HydrationPinGuard();

    HydrationPinGuard(const HydrationPinGuard&) = delete;
    HydrationPinGuard& operator=(const HydrationPinGuard&) = delete;
    HydrationPinGuard(HydrationPinGuard&& other) noexcept;
    HydrationPinGuard& operator=(HydrationPinGuard&& other) noexcept;

    uint64_t id() const { return id_; }
    void release();

private:
    Container* container_ = nullptr;
    uint64_t id_ = 0;
};

// Phase 1 local revision provider wrapping forkfs::Container (LevelStore/SegmentStore + GcEngine).
// Zero network dependencies; acquires Container::mutex_ only for bounded local operations.
class LocalRevisionProvider : public RevisionProvider {
public:
    explicit LocalRevisionProvider(Container& container) : container_(container) {}

    bool is_remote() const override { return false; }
    std::optional<RefHead> resolve_ref(const forkfs::String& ref_name) override;
    std::vector<RefHead> list_refs(const forkfs::String& prefix = "") override;
    std::optional<RevisionMeta> get_revision_meta(const ObjectId& revision_id) override;
    Bytes get_object(const ObjectId& id) override;

    // Resolves either a named local revision (`\0forkfs-history/revision/<name>`) or a 64-hex revision ID.
    ObjectId resolve_revision_selector(const forkfs::String& name_or_hex) const;

    // Returns [oldest_ancestor, ..., target_revision] in parent-first order.
    std::vector<ObjectId> ancestor_chain_parent_first(const ObjectId& target_revision) const;

    // Traverses FFREV001 -> FFTREE01 -> FFTRNO01 -> leaf objects without retaining payload bytes.
    ClosureSummary collect_closure(const ObjectId& revision_id) const;

    // Local existence & batch object access helpers for incremental sync.
    bool has_object(const ObjectId& id) const;
    bool has_revision_descriptor(const ObjectId& revision_id) const;
    bool has_complete_revision_closure(const ObjectId& revision_id) const;
    std::vector<ObjectId> filter_missing_objects(const std::vector<ObjectId>& ids) const;
    std::vector<RevPackRecord> read_objects_batch(const std::vector<ObjectId>& ids) const;

    // Verifies object hashes and commits missing objects into local Container in bounded transactions.
    size_t import_objects(const std::vector<RevPackRecord>& records);

    // Same as import_objects(), and atomically registers all record object_ids under `hydration_pin_id`
    // while holding Container::mutex_ so concurrent online GC cannot sweep staged batches.
    size_t import_objects_pinned(const std::vector<RevPackRecord>& records, uint64_t hydration_pin_id);

    // Atomically checks `candidates` under Container::mutex_, pins all currently present objects under
    // `hydration_pin_id` (notifying active online GC's barrier), and returns the IDs not present locally.
    std::vector<ObjectId> pin_existing_and_find_missing(const std::vector<ObjectId>& candidates,
                                                        uint64_t hydration_pin_id);

    // Atomically under Container::mutex_, reads and pins (under `hydration_pin_id`) every object
    // in `ids` that is currently present locally, returning {found_records, missing_ids}.
    std::pair<std::vector<RevPackRecord>, std::vector<ObjectId>>
    read_and_pin_existing_objects(const std::vector<ObjectId>& ids, uint64_t hydration_pin_id);

    // Atomically imports `records`, re-checks that every ID in `required_ids` is present under
    // Container::mutex_, and if complete acquires a persistent local publish_pin for `revision_id`
    // while still holding Container::mutex_ (eliminating online-GC sweep windows).
    // Returns any IDs from `required_ids` still missing (non-empty only if concurrent GC swept a
    // previously-unreferenced object during download); `pin_out` is populated iff return is empty.
    std::vector<ObjectId> import_and_pin_revision(const std::vector<RevPackRecord>& records,
                                                  const std::vector<ObjectId>& required_ids,
                                                  const ObjectId& revision_id,
                                                  PublishPinGuard& pin_out);

    // Atomically binds `\0forkfs-history/revision/<local_name>` to an already-imported FFREV001 revision.
    // Returns true if newly bound, false if already bound to the identical revision_id.
    bool bind_local_revision(const forkfs::String& local_name, const ObjectId& revision_id);

    // Removes `\0forkfs-history/revision/<local_name>` if it currently points to `expected_revision_id`.
    void unbind_local_revision(const forkfs::String& local_name, const ObjectId& expected_revision_id);

    Container& container() { return container_; }
    const Container& container() const { return container_; }

private:
    Container& container_;
};

// Bounded byte-budgeted LRU ReadCache with singleflight miss coalescing.
// Verifies Journal::object_id(payload) == id on every insert so corrupted data is never cached.
class ReadCache {
public:
    struct Stats {
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t coalesced = 0;
        uint64_t evictions = 0;
        size_t bytes_used = 0;
        size_t entries = 0;
    };

    explicit ReadCache(size_t max_bytes = 64 * 1024 * 1024);

    std::optional<Bytes> try_get(const ObjectId& id);
    void put_verified(const ObjectId& id, Bytes payload);
    Bytes get_or_fetch(const ObjectId& id, const std::function<Bytes(const ObjectId&)>& fetcher);
    void clear();
    Stats stats() const;

private:
    struct Entry {
        ObjectId id{};
        Bytes payload;
    };
    struct InFlight {
        bool done = false;
        Bytes payload;
        std::exception_ptr error;
        std::condition_variable cv;
    };

    void insert_locked(const ObjectId& id, Bytes payload);

    size_t max_bytes_;
    mutable std::mutex mutex_;
    std::list<Entry> lru_;
    std::map<ObjectId, std::list<Entry>::iterator> index_;
    std::map<ObjectId, std::shared_ptr<InFlight>> inflight_;
    size_t bytes_used_ = 0;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
    uint64_t coalesced_ = 0;
    uint64_t evictions_ = 0;
};

} // namespace forkfs
