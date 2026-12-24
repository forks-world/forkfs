#pragma once
#include "forkfs_string.h"
#include "journal.h"
#include "segment_store.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <utility>
namespace leveldb {class DB;class Cache;class FilterPolicy;class Env;}
namespace forkfs {
// One upstream LevelDB per repository. Objects are immutable; heads and the
// sequence/counts are changed atomically with the same synchronous WriteBatch.
// FFLDB003 stores immutable object payloads in SegmentStore (DATA-*.seg) while
// LevelDB retains only metadata, roots, size indexes, and 28-byte location descriptors.
struct StoreIoMetrics;
class LevelStore {
public:
    using Id=std::array<unsigned char,32>;
    struct Snapshot {
        std::shared_ptr<const void> handle;
        uint64_t sequence=0;
    };
    struct SweepResult {
        size_t removed_objects=0;
        size_t removed_roots=0;
        uint64_t reclaimed_bytes=0;
    };
    struct SegmentReclaimResult {
        size_t segments_unlinked=0;
        size_t segments_compacted=0;
        uint64_t segment_bytes_reclaimed=0;
    };
    struct ObjectScanPage {
        std::vector<Id> objects;
        forkfs::String next_cursor;
        bool eof=true;
    };
    struct RootScanPage {
        std::vector<std::pair<forkfs::String,Id>> roots;
        forkfs::String next_cursor;
        bool eof=true;
    };
    static void create(const forkfs::String& path);
    static constexpr size_t default_object_cache_bytes=8*1024*1024;
    explicit LevelStore(const forkfs::String& path,size_t object_cache_bytes=default_object_cache_bytes,
                        uint64_t segment_limit=SegmentStore::default_segment_limit);
    ~LevelStore();
    void transact(uint64_t expected,const std::vector<Mutation>& changes,bool force_sync=false);
    void set_durability(DurabilityMode mode);
    DurabilityMode durability() const {return durability_.load(std::memory_order_acquire);}
    void sync();
    std::vector<unsigned char> object(const Id& id) const;
    std::optional<std::vector<unsigned char>> try_object(const Id& id) const;
    bool has_object(const Id& id) const;
    uint64_t object_size(const Id& id) const;
    std::optional<uint64_t> try_object_size(const Id& id) const;
    Id root(const forkfs::String& key) const;
    bool contains(const forkfs::String& key) const;
    std::vector<forkfs::String> keys(const forkfs::String& prefix) const;
    void verify() const;
    void compact();
    void compact_gc_ranges();
    SegmentReclaimResult reclaim_segments(bool compact_sparse=true,bool seal_current=true);
    size_t collect(uint64_t expected,const std::set<Id>& live,
                   const std::vector<forkfs::String>& obsolete_roots);
    Snapshot gc_snapshot() const;
    std::vector<unsigned char> object_at(const Snapshot& snap,const Id& id) const;
    bool has_object_at(const Snapshot& snap,const Id& id) const;
    std::optional<Id> root_at(const Snapshot& snap,const forkfs::String& key) const;
    std::vector<std::pair<forkfs::String,Id>> roots_at(const Snapshot& snap,const forkfs::String& prefix) const;
    ObjectScanPage scan_objects_at(const Snapshot& snap,const forkfs::String& after_raw_id,size_t limit) const;
    RootScanPage scan_roots_at(const Snapshot& snap,const forkfs::String& prefix,const forkfs::String& after_key,size_t limit,const forkfs::String& exclude_prefix="") const;
    void set_gc_barrier(bool active);
    std::vector<forkfs::String> take_gc_dirty_roots();
    bool has_gc_dirty_roots() const;
    SweepResult sweep_batch(uint64_t expected,const std::vector<Id>& candidate_objects,
                            const std::vector<forkfs::String>& candidate_obsolete_roots);
    uint64_t last_foreground_tx_ns() const {return last_foreground_tx_ns_.load();}
    bool segmented() const {return segmented_.load();}
    forkfs::String format() const {return format_;}
    struct CacheStats {uint64_t hits,misses;size_t charge;};
    CacheStats cache_stats() const;
    forkfs::String metrics_json(bool detailed=false) const;
    uint64_t sequence() const {return sequence_;}
    size_t objects() const {return objects_;}
    size_t roots() const {return roots_;}
    forkfs::String repository() const {return repository_;}
    void poison() {poisoned_=true;}
    bool requires_reopen() const {return poisoned_;}
private:
    LevelStore(const forkfs::String& path,bool initialize,size_t object_cache_bytes,
               uint64_t segment_limit=SegmentStore::default_segment_limit);
    Snapshot gc_snapshot_locked() const;
    bool read(const forkfs::String& key,forkfs::String& value) const;
    std::vector<unsigned char> decode_object_value(const Id& id,std::string_view value) const;
    void healthy() const;
    void sync_locked();
    static constexpr uint64_t max_buffered_txs=128;
    static constexpr size_t max_buffered_bytes=2*1024*1024;
    std::atomic<DurabilityMode> durability_{DurabilityMode::Strict};
    bool segments_dirty_=false;
    bool wal_dirty_=false;
    uint64_t buffered_txs_=0;
    size_t buffered_bytes_=0;
    mutable std::mutex reclaim_mutex_;
    mutable std::mutex mutex_;
    mutable std::shared_mutex segment_read_mutex_;
    struct RootFact {bool found;forkfs::String value;};
    mutable std::mutex root_cache_mutex_;
    mutable uint64_t root_cache_sequence_=UINT64_MAX;
    mutable std::map<forkfs::String,RootFact> root_cache_;
    bool gc_barrier_active_=false;
    std::set<forkfs::String> gc_dirty_roots_;
    std::atomic<uint64_t> last_foreground_tx_ns_=0;
    std::atomic<uint64_t> sequence_=0,objects_=0,roots_=0;
    std::atomic<bool> poisoned_=false;
    std::atomic<bool> indexed_sizes_=false;
    std::atomic<bool> segmented_=false;
    forkfs::String format_;
    forkfs::String repository_;
    std::unique_ptr<SegmentStore> segments_;
    std::unique_ptr<leveldb::Cache> cache_;
    std::unique_ptr<leveldb::Cache> object_cache_;
    size_t object_cache_bytes_;
    mutable std::atomic<uint64_t> cache_hits_=0,cache_misses_=0;
    std::unique_ptr<const leveldb::FilterPolicy> filter_;
    std::unique_ptr<StoreIoMetrics> metrics_;
    std::unique_ptr<leveldb::Env> env_;
    std::unique_ptr<leveldb::DB> db_;
};
}
