#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <memory>
#include <shared_mutex>
#include "forkfs_string.h"
#include <vector>
#include <set>

namespace forkfs {
enum class DurabilityMode { Strict, Buffered };
// A temporary named-object transaction API. Names are retention roots, not paths.
struct Checkpoint {
    uint64_t offset = 0, length = 0, sequence = 0, replay_start = 65536;
    std::array<unsigned char,32> hash{};
};
struct Mutation {
    forkfs::String key;
    // nullopt deletes a root; an empty vector stores an empty value.
    std::optional<std::vector<unsigned char>> value;
    // Reference an already committed object instead of copying its bytes.
    std::optional<std::array<unsigned char,32>> reference = std::nullopt;
};
class LevelStore;

struct RemoteTierStats {
    bool attached = false;
    uint64_t cache_hits = 0;
    uint64_t cache_misses = 0;
    uint64_t remote_fetches = 0;
    uint64_t remote_errors = 0;
    size_t cache_bytes = 0;
    size_t active_pins = 0;
    forkfs::String last_error;
};

// Optional read-through backing for lazy/remote-mounted revisions.
// ReadCache is owned strictly outside LevelStore / GcEngine.
class RemoteObjectSource {
public:
    virtual ~RemoteObjectSource() = default;
    // Fetch a remote-backed object by canonical ID (via ReadCache + singleflight + RemoteRevisionProvider).
    // Throws std::system_error(EIO, std::generic_category(), "REMOTE_UNAVAILABLE: ...") on offline/network/integrity errors.
    virtual std::optional<std::vector<unsigned char>> fetch_object(const std::array<unsigned char,32>& id) = 0;
    virtual RemoteTierStats stats() const = 0;
    // Refreshes in-memory remote-backing mappings and active pins after a lazy pull or hydration.
    virtual void refresh_backings() {}
    // Returns true if this attached source serves the given (endpoint, repository_id).
    virtual bool serves_remote(const forkfs::String& endpoint, const forkfs::String& repository_id) const {
        (void)endpoint;
        (void)repository_id;
        return true;
    }
};

class Journal {
public:
    ~Journal();
    explicit Journal(const forkfs::String& directory);
    bool is_leveldb() const {return bool(leveldb_);}
    LevelStore& level_store();
    const LevelStore& level_store() const;
    forkfs::String repository() const;
    void compact();
    size_t collect(uint64_t expected,const std::set<std::array<unsigned char,32>>& live,
                   const std::vector<forkfs::String>& obsolete_roots);
    forkfs::String metrics_json(bool detailed=false) const;
    Journal(int fd, const std::array<unsigned char,16>& repository, const Checkpoint& checkpoint = {});
    void put(const forkfs::String& key, const std::vector<unsigned char>& bytes);
    void transact(uint64_t expected_sequence, const std::vector<Mutation>& mutations, bool force_sync = false);
    void set_durability(DurabilityMode mode);
    DurabilityMode durability() const;
    void sync();
    std::vector<unsigned char> get(const forkfs::String& key) const;
    bool contains(const forkfs::String& key) const;
    std::array<unsigned char,32> root_object(const forkfs::String& key) const;
    std::vector<unsigned char> get_object(const std::array<unsigned char,32>& id) const;
    uint64_t object_size(const std::array<unsigned char,32>& id) const;
    bool has_local_object(const std::array<unsigned char,32>& id) const;
    bool is_remote_backed(const std::array<unsigned char,32>& id) const;
    std::optional<uint32_t> remote_object_size(const std::array<unsigned char,32>& id) const;
    std::set<std::array<unsigned char,32>> snapshot_remote_backed_ids() const;
    void set_remote_backing_index(std::map<std::array<unsigned char,32>, uint32_t> sizes);
    void set_remote_source(std::shared_ptr<RemoteObjectSource> source);
    std::shared_ptr<RemoteObjectSource> remote_source() const {
        std::shared_lock lock(remote_backing_mu_);
        return remote_source_;
    }
    bool has_remote_backing_entries() const { return has_remote_backings_.load(std::memory_order_acquire); }
    bool requires_reopen() const;
    static std::array<unsigned char,32> object_id(const std::vector<unsigned char>& value);
    std::vector<forkfs::String> keys(const forkfs::String& prefix) const;
    Checkpoint checkpoint();
    void verify() const;
    void poison();
    uint64_t replayed() const { return replayed_; }
    size_t objects() const;
    uint64_t sequence() const;
    size_t count() const;
    bool pending_tail() const { return tail_; }
private:
    struct Location { uint64_t payload; uint32_t length; };
    std::unique_ptr<LevelStore> leveldb_;
    int fd_=-1;
    std::array<unsigned char,16> repository_;
    uint64_t seq_ = 0, end_ = 65536;
    std::array<unsigned char,32> last_hash_{};
    std::map<forkfs::String, std::array<unsigned char,32>> roots_;
    std::map<std::array<unsigned char,32>, Location> objects_;
    uint64_t replayed_ = 0;
    void restore_checkpoint(const Checkpoint& checkpoint, uint64_t file_size);
    std::vector<unsigned char> read_object(const std::array<unsigned char,32>& id) const;
    bool tail_ = false;
    bool poisoned_ = false;
    mutable std::shared_mutex remote_backing_mu_;
    std::atomic<bool> has_remote_backings_{false};
    std::map<std::array<unsigned char,32>, uint32_t> remote_object_sizes_;
    std::shared_ptr<RemoteObjectSource> remote_source_;
};
}
