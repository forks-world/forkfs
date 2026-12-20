#pragma once
#include <string>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <set>
#include <thread>
#include <chrono>
#include <optional>
#include <tuple>
#include "gc.h"
#include "journal.h"

namespace forkfs {
class AllocationCache;
class MetadataNodeCache;
class TreeHeightCache;
struct RemoteProfile {
    std::string name;
    std::string endpoint;
    std::string repository_id;
};

// Exclusive container owner; named-object journal is an experimental transaction profile.
class Container {
public:
    static void create(const std::string& path);
    static void create_legacy(const std::string& path);
    explicit Container(const std::string& path);
    ~Container();
    Container(const Container&) = delete;
    Container& operator=(const Container&) = delete;
    std::string status() const;
    bool requires_reopen() const {std::lock_guard lock(mutex_);return journal_->requires_reopen();}
    std::string space_json() const;
    const std::string& repository_id() const {return id_;}
    std::string storage_profile() const;
    std::string storage_engine() const;
    void checkpoint();
    void set_durability(DurabilityMode mode, uint32_t flush_interval_ms = 50);
    DurabilityMode durability() const;
    void sync();
    size_t collect_garbage();
    GcStatus gc_start(const GcOptions& options={});
    GcStatus gc_step();
    GcStatus gc_run(const GcOptions& options={});
    GcStatus gc_cancel();
    GcStatus gc_status() const;
    void start_gc_worker();
    void stop_gc_worker();
    GcStatus trigger_gc(const GcOptions& options={});
    bool wait_gc_idle(std::chrono::milliseconds timeout=std::chrono::seconds(30));
    void start_compaction();
    void stop_compaction();
    bool wait_compaction(std::chrono::milliseconds timeout=std::chrono::seconds(10));
    std::string compaction_error() const;
    void verify() const;
    void put(const std::string& key, const std::vector<unsigned char>& value);
    void transact(uint64_t expected_sequence, const std::vector<Mutation>& mutations);
    std::vector<std::vector<unsigned char>> get_many(const std::vector<std::string>& keys) const;
    std::vector<unsigned char> get(const std::string& key) const;

    // Persistent publish-pin roots (`\0forkfs-history/publish_pin/<pin_id>`) protect
    // revisions and their complete ancestor/object closures from both online and offline GC
    // while publishing to an external Revision Service.
    std::string acquire_publish_pin(const std::array<unsigned char,32>& revision_id);
    void release_publish_pin(const std::string& pin_id);
    std::vector<std::pair<std::string,std::array<unsigned char,32>>> list_publish_pins() const;

    // Named remote Revision Service profiles (`\0forkfs-history/remote/<name>`).
    // Only non-secret routing metadata (endpoint URL + repository_id) is persisted; tokens are never stored.
    RemoteProfile set_remote(const std::string& name, const std::string& endpoint, const std::string& repository_id = "");
    void remove_remote(const std::string& name);
    std::optional<RemoteProfile> get_remote(const std::string& name) const;
    std::vector<RemoteProfile> list_remotes() const;

    // Persistent publish-job state records (`\0forkfs-history/publish_job/<job_id>`) and
    // durable PublishReceipts (`\0forkfs-history/publish_receipt/<receipt_id>`).
    // Never stores bearer tokens or credentials.
    void put_publish_job(const std::string& job_id, const std::string& json_payload);
    // Atomically updates publish_job/<job_id>, optionally persists a destination-scoped
    // publish_receipt, and optionally deletes publish_pin/<release_pin_id> in a single journal transaction.
    void commit_publish_job_transition(const std::string& job_id,
                                       const std::string& json_payload,
                                       const std::string& release_pin_id = "",
                                       const std::string& receipt_id = "",
                                       const std::string& receipt_json = "",
                                       const std::string& receipt_scope = "");
    std::optional<std::string> get_publish_job(const std::string& job_id) const;
    std::vector<std::pair<std::string, std::string>> list_publish_jobs() const;
    void delete_publish_job(const std::string& job_id);

    void put_publish_receipt(const std::string& receipt_id,
                             const std::string& json_payload,
                             const std::string& receipt_scope = "");
    std::optional<std::string> get_publish_receipt(const std::string& receipt_id,
                                                   const std::string& receipt_scope = "") const;
    std::vector<std::pair<std::string, std::string>> list_publish_receipts() const;

    // Persistent lazy remote-backing metadata (`\0forkfs-history/remote_backing/<rev_hex>` + compact shards)
    // and live RemoteObjectSource attachment for TieredRevisionService.
    void put_remote_backing(const std::string& revision_hex,
                            const std::string& metadata_json,
                            const std::map<std::array<unsigned char,32>, uint32_t>& deferred_objects);
    void remove_remote_backing(const std::string& revision_hex);
    std::optional<std::string> get_remote_backing(const std::string& revision_hex) const;
    std::vector<std::pair<std::string, std::string>> list_remote_backings() const;
    bool has_remote_backings() const;
    bool is_offline_complete() const;
    void set_remote_source(std::shared_ptr<RemoteObjectSource> source);
    std::shared_ptr<RemoteObjectSource> remote_source() const;
private:
    uint64_t metadata_prepare_ns_=0;
    friend class Namespace;
    friend class GcEngine;
    friend class LocalRevisionProvider;
    friend class HydrationPinGuard;
    friend class TieredRevisionService;
    void reload_remote_backings_locked();
    bool prune_unreachable_remote_backings_locked(
        const std::set<std::array<unsigned char,32>>& live_local,
        const std::set<std::array<unsigned char,32>>& live_remote_refs,
        const std::set<std::string>* only_revs = nullptr);
    bool is_remote_backed_object_locked(const std::array<unsigned char,32>& id) const;
    std::string acquire_publish_pin_locked(const std::array<unsigned char,32>& revision_id);
    uint64_t begin_hydration_pin();
    void add_hydration_pin_objects_locked(uint64_t pin_id, const std::vector<std::array<unsigned char,32>>& objects);
    void end_hydration_pin(uint64_t pin_id);
    void gc_pin_manifest_locked(const std::array<unsigned char,32>& manifest);
    mutable std::vector<std::weak_ptr<const std::array<unsigned char,32>>> directory_pins_;
    std::map<uint64_t, std::vector<std::array<unsigned char,32>>> hydration_pins_;
    uint64_t next_hydration_pin_id_ = 1;
    std::shared_ptr<const int> lifetime_=std::make_shared<const int>(0);
    friend class Compaction;
    struct LockRange {uint64_t start,end;unsigned char mode;};
    struct Cursor {uint64_t position=0;std::vector<LockRange> locks;};
    struct OpenHandle {std::string view,inode;bool revision,readable,writable,append;std::shared_ptr<Cursor> cursor;};
    std::map<std::string,OpenHandle> handles_;
    std::map<std::pair<std::string,std::string>,size_t> open_counts_;
    void schedule_compaction_locked(const std::string& world);
    void compaction_loop();
    std::mutex compaction_lifecycle_mutex_;
    std::condition_variable compaction_cv_;
    std::thread compaction_thread_;
    bool compaction_running_=false,compaction_stop_=false,compaction_active_=false;
    std::deque<std::string> compaction_queue_;
    std::set<std::string> compaction_pending_;
    uint64_t compaction_completed_=0,compaction_races_=0,compaction_failures_=0;
    std::string compaction_error_;
    std::map<std::string,uint64_t> compaction_world_failures_;
    mutable std::mutex mutex_;
    int fd_ = -1;
    std::string id_;
    std::string repository_path_;
    bool degraded_ = false;
    std::array<unsigned char,4096> anchor_{};
    uint64_t anchor_offset_ = 0;
    // Reuse a verified path only within the immutable manifest that was checked.
    using InodePathKey=std::tuple<std::string,bool,std::string>;
    struct InodePathHint {
        std::string path;
        std::optional<std::array<unsigned char,32>> verified_manifest;
    };
    std::map<InodePathKey,InodePathHint> inode_paths_;
    std::deque<InodePathKey> inode_path_order_;
    static constexpr size_t maximum_inode_path_hints=4096;
    std::unique_ptr<Journal> journal_;
    std::unique_ptr<AllocationCache> allocation_cache_;
    std::unique_ptr<MetadataNodeCache> metadata_node_cache_;
    std::unique_ptr<TreeHeightCache> tree_height_cache_;
    void start_flush_worker(uint32_t interval_ms);
    void stop_flush_worker();
    std::mutex flush_lifecycle_mutex_;
    std::condition_variable flush_cv_;
    std::thread flush_thread_;
    bool flush_stop_ = false;
    uint32_t flush_interval_ms_ = 50;
    std::unique_ptr<GcEngine> gc_;
    size_t remote_backing_count_ = 0;
};
}
