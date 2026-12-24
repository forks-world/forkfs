#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include "forkfs_string.h"
#include <vector>

namespace forkfs {
// Independent append-only content segment store (<repo>/segments/DATA-<hex>.seg).
// Has no LevelDB dependency; LevelStore coordinates durability ordering so segment
// payloads are always fsynced before metadata location descriptors are published.
class SegmentStore {
public:
    using Id = std::array<unsigned char, 32>;
    using Bytes = std::vector<unsigned char>;

    static constexpr size_t header_size = 48;
    static constexpr size_t record_header_size = 44;
    static constexpr size_t max_payload_bytes = 256 * 1024;
    static constexpr uint64_t default_segment_limit = 64ULL * 1024 * 1024;
    static constexpr size_t descriptor_size = 28;

    struct Location {
        uint64_t segment_id = 0;
        uint64_t offset = 0;
        uint32_t length = 0;
    };

    struct SegmentInfo {
        uint64_t segment_id = 0;
        uint64_t file_bytes = 0;
    };

    struct Metrics {
        uint64_t segment_files = 0;
        uint64_t segment_bytes = 0;
        uint64_t reads = 0;
        uint64_t appends = 0;
        uint64_t sync_calls = 0;
        uint64_t sync_ns = 0;
        uint64_t unlinked = 0;
        uint64_t compacted = 0;
    };

    static void create(const forkfs::String& repo_path);
    static forkfs::String encode_location(const Location& loc);
    static Location decode_location(const forkfs::String& raw);
    static bool is_location_descriptor(const forkfs::String& raw);

    explicit SegmentStore(const forkfs::String& repo_path, uint64_t segment_limit = default_segment_limit);
    ~SegmentStore();
    SegmentStore(const SegmentStore&) = delete;
    SegmentStore& operator=(const SegmentStore&) = delete;

    // Appends a content-addressed payload record; call sync() before publishing to LevelDB.
    Location append(const Id& id, const Bytes& payload);
    void sync();
    void abandon() noexcept;

    // Seals the currently active segment (syncing and closing it) and returns the
    // highest segment ID sealed so far; no sealed segment <= returned ID will be
    // appended to again.
    uint64_t seal_active();

    // Returns the highest segment ID guaranteed to be permanently sealed.
    // No currently active or future segment can have segment_id <= returned value.
    uint64_t sealed_segment_ceiling() const;

    // Thread-safe verified payload read using bounded read-only FD cache.
    Bytes read(const Id& id, const Location& loc) const;

    // Lists all DATA-*.seg files currently on disk, sorted by segment_id.
    std::vector<SegmentInfo> list_segments() const;
    // Verifies all segment file headers on disk.
    void verify_headers() const;
    // Unlinks a sealed, unreferenced segment and fsyncs the segments directory.
    bool unlink_segment(uint64_t segment_id);
    void record_compacted(uint64_t count = 1) { compacted_ += count; }
    Metrics metrics(bool refresh_usage = false) const;
    uint64_t active_segment_id() const;

private:
    struct OpenFd {
        int fd = -1;
        ~OpenFd();
    };

    forkfs::String segment_path(uint64_t segment_id) const;
    static Bytes make_header(uint64_t segment_id);
    std::shared_ptr<OpenFd> open_for_read(uint64_t segment_id) const;
    void cleanup_staging_segments() const;
    void sync_dir() const;
    void open_new_segment_locked();

    forkfs::String dir_;
    uint64_t segment_limit_;

    mutable std::mutex write_mutex_;
    int active_fd_ = -1;
    uint64_t active_id_ = 0;
    uint64_t active_end_ = 0;
    bool active_dirty_ = false;
    uint64_t max_segment_id_ = 0;
    // Guarded by write_mutex_. Normal appends update the cached byte count.
    struct SegmentUsage { uint64_t files = 0, bytes = 0; };
    mutable std::optional<SegmentUsage> cached_usage_;

    mutable std::mutex fd_mutex_;
    mutable std::map<uint64_t, std::shared_ptr<OpenFd>> fd_cache_;
    mutable std::deque<uint64_t> fd_order_;
    static constexpr size_t max_cached_fds = 16;

    mutable std::atomic<uint64_t> reads_ = 0;
    std::atomic<uint64_t> appends_ = 0;
    std::atomic<uint64_t> sync_calls_ = 0;
    std::atomic<uint64_t> sync_ns_ = 0;
    std::atomic<uint64_t> unlinked_ = 0;
    std::atomic<uint64_t> compacted_ = 0;
};
}
