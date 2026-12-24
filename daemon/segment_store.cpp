#include "segment_store.h"
#include "journal.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <sys/stat.h>
#include <unistd.h>
#ifdef FORKFS_TEST_FAULTS
#include <cstdlib>
#endif

namespace forkfs {
namespace {
using Clock = std::chrono::steady_clock;

void need(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

[[noreturn]] void io_fail(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

void store_le(unsigned char* p, uint64_t v, size_t n) {
    for (size_t i = 0; i < n; ++i) p[i] = static_cast<unsigned char>(v >> (8 * i));
}

uint64_t load_le(const unsigned char* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

void pwrite_all(int fd, const unsigned char* data, size_t n, uint64_t offset) {
    size_t done = 0;
    while (done < n) {
        auto r = pwrite(fd, data + done, n - done, static_cast<off_t>(offset + done));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) io_fail("write data segment");
        need(r > 0, "zero-length segment write");
        done += static_cast<size_t>(r);
    }
}

void pread_all(int fd, unsigned char* data, size_t n, uint64_t offset) {
    size_t done = 0;
    while (done < n) {
        auto r = pread(fd, data + done, n - done, static_cast<off_t>(offset + done));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) io_fail("read data segment");
        need(r > 0, "truncated data segment");
        done += static_cast<size_t>(r);
    }
}

void sync_fd(int fd) {
#ifdef __APPLE__
    // F_FULLFSYNC syncs the file and flushes the device write cache.
    if (fcntl(fd, F_FULLFSYNC) < 0) io_fail("F_FULLFSYNC data segment");
#else
    if (fsync(fd) < 0) io_fail("fsync data segment");
#endif
}

bool parse_segment_filename(const forkfs::String& name, uint64_t& id_out) {
    if (name.size() != 25 || !name.starts_with("DATA-") || !name.ends_with(".seg")) return false;
    uint64_t val = 0;
    for (size_t i = 5; i < 21; ++i) {
        char c = name[i];
        uint64_t digit = 0;
        if (c >= '0' && c <= '9') digit = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<uint64_t>(c - 'a' + 10);
        else return false;
        val = (val << 4) | digit;
    }
    if (val == 0) return false;
    id_out = val;
    return true;
}

bool is_staging_segment_filename(const forkfs::String& name) {
    if (!name.ends_with(".tmp")) return false;
    uint64_t ignored = 0;
    return parse_segment_filename(name.substr(0, name.size() - 4), ignored);
}

forkfs::String hex16(uint64_t value) {
    static constexpr char hex[] = "0123456789abcdef";
    forkfs::String out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<size_t>(i)] = hex[value & 0xf];
        value >>= 4;
    }
    return out;
}

void fault(const char* stage) {
#ifdef FORKFS_TEST_FAULTS
    const char* req = std::getenv("FORKFS_TEST_CRASH");
    if (req && !std::strcmp(req, stage)) _exit(86);
#else
    (void)stage;
#endif
}

int injected_io_errno(const char* op) {
#ifdef FORKFS_TEST_FAULTS
    const char* req = std::getenv("FORKFS_TEST_IO_ERROR");
    const char* armed = std::getenv("FORKFS_TEST_IO_ERROR_FILE");
    if (req && (!armed || access(armed, F_OK) == 0)) {
        for (int code : {ENOSPC, EDQUOT, EIO}) {
            if (forkfs::String(op) + ":" + forkfs::to_string(code) == req) return code;
        }
    }
#else
    (void)op;
#endif
    return 0;
}
}

SegmentStore::OpenFd::~OpenFd() {
    if (fd >= 0) close(fd);
}

void SegmentStore::create(const forkfs::String& repo_path) {
    auto seg_dir = std::filesystem::path(std::string_view(repo_path)) / "segments";
    if (mkdir(seg_dir.c_str(), 0700) < 0) io_fail("create segments directory");
    for (const auto& dir : {seg_dir, std::filesystem::path(std::string_view(repo_path))}) {
        int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) io_fail("open segments directory");
        int rc = fsync(fd);
        int saved = errno;
        close(fd);
        if (rc < 0) {
            errno = saved;
            io_fail("sync segments directory");
        }
    }
}

forkfs::String SegmentStore::encode_location(const Location& loc) {
    need(loc.segment_id > 0 && loc.offset >= header_size && loc.length <= max_payload_bytes,
         "invalid segment location to encode");
    forkfs::String raw(descriptor_size, '\0');
    auto* p = reinterpret_cast<unsigned char*>(raw.data());
    std::memcpy(p, "FFLOC001", 8);
    store_le(p + 8, loc.segment_id, 8);
    store_le(p + 16, loc.offset, 8);
    store_le(p + 24, loc.length, 4);
    return raw;
}

bool SegmentStore::is_location_descriptor(const forkfs::String& raw) {
    return raw.size() == descriptor_size && !std::memcmp(raw.data(), "FFLOC001", 8);
}

SegmentStore::Location SegmentStore::decode_location(const forkfs::String& raw) {
    need(is_location_descriptor(raw), "invalid object location descriptor");
    const auto* p = reinterpret_cast<const unsigned char*>(raw.data());
    Location loc;
    loc.segment_id = load_le(p + 8, 8);
    loc.offset = load_le(p + 16, 8);
    loc.length = static_cast<uint32_t>(load_le(p + 24, 4));
    need(loc.segment_id > 0 && loc.offset >= header_size && loc.length <= max_payload_bytes,
         "out-of-range segment location descriptor");
    return loc;
}

SegmentStore::SegmentStore(const forkfs::String& repo_path, uint64_t segment_limit)
    : dir_((std::filesystem::path(std::string_view(repo_path)) / "segments").string()),
      segment_limit_(segment_limit) {
#ifdef FORKFS_TEST_FAULTS
    if (const char* env_limit = std::getenv("FORKFS_TEST_SEGMENT_LIMIT")) {
        char* end = nullptr;
        unsigned long long parsed = std::strtoull(env_limit, &end, 10);
        if (end != env_limit && *end == '\0' && parsed >= 1024 && parsed <= default_segment_limit) {
            segment_limit_ = static_cast<uint64_t>(parsed);
        }
    }
#endif
    need(segment_limit_ >= header_size + record_header_size + 256, "segment limit too small");
    struct stat st{};
    if (lstat(dir_.c_str(), &st) < 0) io_fail("stat segments directory");
    need(S_ISDIR(st.st_mode), "segments path is not a directory");
    cleanup_staging_segments();
    SegmentUsage usage;
    for (const auto& seg : list_segments()) {
        max_segment_id_ = std::max(max_segment_id_, seg.segment_id);
        ++usage.files;
        usage.bytes += seg.file_bytes;
    }
    cached_usage_ = usage;
}

SegmentStore::~SegmentStore() {
    abandon();
}

forkfs::String SegmentStore::segment_path(uint64_t segment_id) const {
    return dir_ + "/DATA-" + hex16(segment_id) + ".seg";
}

SegmentStore::Bytes SegmentStore::make_header(uint64_t segment_id) {
    Bytes prefix(16, 0);
    std::memcpy(prefix.data(), "FFSEG001", 8);
    store_le(prefix.data() + 8, segment_id, 8);
    auto digest = Journal::object_id(prefix);
    Bytes hdr(header_size, 0);
    std::memcpy(hdr.data(), prefix.data(), 16);
    std::memcpy(hdr.data() + 16, digest.data(), 32);
    return hdr;
}

void SegmentStore::cleanup_staging_segments() const {
    DIR* dp = opendir(dir_.c_str());
    if (!dp) io_fail("open segments directory for recovery");
    bool removed = false;
    try {
        while (true) {
            errno = 0;
            dirent* ent = readdir(dp);
            if (!ent) {
                if (errno != 0) io_fail("read segments directory for recovery");
                break;
            }
            forkfs::String name(ent->d_name);
            if (!is_staging_segment_filename(name)) continue;
            auto full = dir_ + "/" + name;
            struct stat st{};
            if (lstat(full.c_str(), &st) < 0) {
                if (errno == ENOENT) continue;
                io_fail("stat staging data segment");
            }
            need(S_ISREG(st.st_mode), "staging segment entry is not a regular file");
            if (unlink(full.c_str()) < 0) {
                if (errno == ENOENT) continue;
                io_fail("unlink staging data segment");
            }
            removed = true;
        }
    } catch (...) {
        closedir(dp);
        throw;
    }
    closedir(dp);
    if (removed) sync_dir();
}

void SegmentStore::sync_dir() const {
    int fd = open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) io_fail("open segments directory for sync");
    int rc = fsync(fd);
    int saved = errno;
    close(fd);
    if (rc < 0) {
        errno = saved;
        io_fail("fsync segments directory");
    }
}

void SegmentStore::open_new_segment_locked() {
    if (active_fd_ >= 0) {
        if (active_dirty_) {
            if (int code = injected_io_errno("segment-sync")) {
                throw std::system_error(code, std::generic_category(), "injected segment sync error");
            }
            auto start = Clock::now();
            sync_fd(active_fd_);
            sync_ns_ += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
            ++sync_calls_;
            active_dirty_ = false;
            fault("segment_after_sync");
        }
        close(active_fd_);
        active_fd_ = -1;
        active_id_ = 0;
        active_end_ = 0;
    }
    need(max_segment_id_ != UINT64_MAX, "segment id exhausted");
    const uint64_t next_id = max_segment_id_ + 1;
    const auto path = segment_path(next_id);
    const auto tmp_path = path + ".tmp";
    struct stat existing{};
    if (lstat(path.c_str(), &existing) == 0) {
        throw std::runtime_error("target data segment already exists");
    } else if (errno != ENOENT) {
        io_fail("stat target data segment");
    }
    int fd = open(tmp_path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) io_fail("create staging data segment");
    bool renamed = false;
    try {
        auto hdr = make_header(next_id);
        if (int code = injected_io_errno("segment-header")) {
            // Simulate a partial header write before ENOSPC/EIO.
            (void)pwrite(fd, hdr.data(), hdr.size() / 2, 0);
            throw std::system_error(code, std::generic_category(), "injected segment header error");
        }
        pwrite_all(fd, hdr.data(), hdr.size(), 0);
        fault("segment_after_header_tmp");
        auto start = Clock::now();
        sync_fd(fd);
        if (rename(tmp_path.c_str(), path.c_str()) < 0) io_fail("publish data segment");
        renamed = true;
        max_segment_id_ = next_id;
        if (cached_usage_) {
            ++cached_usage_->files;
            cached_usage_->bytes += hdr.size();
        }
        sync_dir();
        sync_ns_ += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
        ++sync_calls_;
    } catch (...) {
        close(fd);
        if (!renamed) (void)unlink(tmp_path.c_str());
        throw;
    }
    active_fd_ = fd;
    active_id_ = next_id;
    active_end_ = header_size;
    active_dirty_ = false;
}

SegmentStore::Location SegmentStore::append(const Id& id, const Bytes& payload) {
    need(payload.size() <= max_payload_bytes, "segment payload exceeds 256 KiB");
    std::lock_guard lock(write_mutex_);
    const uint64_t record_bytes = record_header_size + payload.size();
    // Always allow at least one record per segment even when segment_limit_ is tiny in tests.
    if (active_fd_ < 0 || (active_end_ > header_size && active_end_ + record_bytes > segment_limit_)) {
        open_new_segment_locked();
    }
    Bytes record(record_bytes, 0);
    std::memcpy(record.data(), "FFOBJ001", 8);
    std::memcpy(record.data() + 8, id.data(), 32);
    store_le(record.data() + 40, payload.size(), 4);
    if (!payload.empty()) std::memcpy(record.data() + 44, payload.data(), payload.size());

    const uint64_t at = active_end_;
    fault("segment_before_append");
    if (int code = injected_io_errno("segment-append")) {
        // Simulate a partial unindexed tail write before throwing.
        if (record.size() > 1) {
            (void)pwrite(active_fd_, record.data(), record.size() / 2, static_cast<off_t>(at));
        }
        cached_usage_.reset();
        close(active_fd_);
        active_fd_ = -1;
        active_id_ = 0;
        active_end_ = 0;
        active_dirty_ = false;
        throw std::system_error(code, std::generic_category(), "injected segment append error");
    }
    try {
        pwrite_all(active_fd_, record.data(), record.size(), at);
    } catch (...) {
        cached_usage_.reset();
        close(active_fd_);
        active_fd_ = -1;
        active_id_ = 0;
        active_end_ = 0;
        active_dirty_ = false;
        throw;
    }
    active_end_ += record_bytes;
    if (cached_usage_) cached_usage_->bytes += record_bytes;
    active_dirty_ = true;
    ++appends_;
    fault("segment_after_append");
    return {active_id_, at, static_cast<uint32_t>(payload.size())};
}

void SegmentStore::sync() {
    std::lock_guard lock(write_mutex_);
    if (!active_dirty_ || active_fd_ < 0) return;
    if (int code = injected_io_errno("segment-sync")) {
        throw std::system_error(code, std::generic_category(), "injected segment sync error");
    }
    auto start = Clock::now();
    sync_fd(active_fd_);
    sync_ns_ += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    ++sync_calls_;
    active_dirty_ = false;
    fault("segment_after_sync");
}

void SegmentStore::abandon() noexcept {
    std::lock_guard lock(write_mutex_);
    cached_usage_.reset();
    if (active_fd_ >= 0) {
        close(active_fd_);
        active_fd_ = -1;
    }
    active_id_ = 0;
    active_end_ = 0;
    active_dirty_ = false;
}

uint64_t SegmentStore::seal_active() {
    std::lock_guard lock(write_mutex_);
    if (active_fd_ >= 0) {
        if (active_dirty_) {
            auto start = Clock::now();
            sync_fd(active_fd_);
            sync_ns_ += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
            ++sync_calls_;
            active_dirty_ = false;
        }
        close(active_fd_);
        active_fd_ = -1;
        active_id_ = 0;
        active_end_ = 0;
    }
    return max_segment_id_;
}

uint64_t SegmentStore::sealed_segment_ceiling() const {
    std::lock_guard lock(write_mutex_);
    return active_id_ > 0 ? active_id_ - 1 : max_segment_id_;
}

uint64_t SegmentStore::active_segment_id() const {
    std::lock_guard lock(write_mutex_);
    return active_id_;
}

std::shared_ptr<SegmentStore::OpenFd> SegmentStore::open_for_read(uint64_t segment_id) const {
    {
        std::lock_guard lock(fd_mutex_);
        auto it = fd_cache_.find(segment_id);
        if (it != fd_cache_.end()) return it->second;
    }
    auto path = segment_path(segment_id);
    int raw_fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (raw_fd < 0) io_fail("open data segment");
    auto holder = std::make_shared<OpenFd>();
    holder->fd = raw_fd;
    struct stat st{};
    if (fstat(raw_fd, &st) < 0) io_fail("stat data segment");
    need(S_ISREG(st.st_mode), "data segment is not a regular file");
    Bytes hdr(header_size, 0);
    pread_all(raw_fd, hdr.data(), hdr.size(), 0);
    need(hdr == make_header(segment_id), "data segment header mismatch");

    std::lock_guard lock(fd_mutex_);
    auto it = fd_cache_.find(segment_id);
    if (it != fd_cache_.end()) return it->second;
    while (fd_cache_.size() >= max_cached_fds && !fd_order_.empty()) {
        auto evict = fd_order_.front();
        fd_order_.pop_front();
        fd_cache_.erase(evict);
    }
    fd_cache_.emplace(segment_id, holder);
    fd_order_.push_back(segment_id);
    return holder;
}

SegmentStore::Bytes SegmentStore::read(const Id& id, const Location& loc) const {
    need(loc.segment_id > 0 && loc.offset >= header_size && loc.length <= max_payload_bytes,
         "invalid segment read location");
    auto handle = open_for_read(loc.segment_id);
    Bytes record(record_header_size + loc.length, 0);
    pread_all(handle->fd, record.data(), record.size(), loc.offset);
    need(!std::memcmp(record.data(), "FFOBJ001", 8), "segment object magic mismatch");
    need(!std::memcmp(record.data() + 8, id.data(), 32), "segment object identity mismatch");
    need(load_le(record.data() + 40, 4) == loc.length, "segment object length mismatch");
    Bytes payload(record.begin() + static_cast<ptrdiff_t>(record_header_size), record.end());
    need(Journal::object_id(payload) == id, "segment object hash mismatch");
    ++reads_;
    return payload;
}

std::vector<SegmentStore::SegmentInfo> SegmentStore::list_segments() const {
    DIR* dp = opendir(dir_.c_str());
    if (!dp) io_fail("open segments directory");
    std::vector<SegmentInfo> result;
    try {
        while (true) {
            errno = 0;
            dirent* ent = readdir(dp);
            if (!ent) {
                if (errno != 0) io_fail("read segments directory");
                break;
            }
            forkfs::String name(ent->d_name);
            if (name == "." || name == "..") continue;
            if (is_staging_segment_filename(name)) continue;
            uint64_t seg_id = 0;
            need(parse_segment_filename(name, seg_id), "unexpected file in segments directory");
            struct stat st{};
            auto full = dir_ + "/" + name;
            if (lstat(full.c_str(), &st) < 0) {
                if (errno == ENOENT) continue; // concurrently unlinked
                io_fail("stat data segment");
            }
            need(S_ISREG(st.st_mode), "segment entry is not a regular file");
            result.push_back({seg_id, static_cast<uint64_t>(st.st_size)});
        }
    } catch (...) {
        closedir(dp);
        throw;
    }
    closedir(dp);
    std::sort(result.begin(), result.end(), [](const SegmentInfo& a, const SegmentInfo& b) {
        return a.segment_id < b.segment_id;
    });
    return result;
}

void SegmentStore::verify_headers() const {
    for (const auto& seg : list_segments()) {
        need(seg.file_bytes >= header_size, "truncated data segment header");
        (void)open_for_read(seg.segment_id);
    }
}

bool SegmentStore::unlink_segment(uint64_t segment_id) {
    {
        std::lock_guard lock(write_mutex_);
        const uint64_t ceiling = active_id_ > 0 ? active_id_ - 1 : max_segment_id_;
        need(segment_id > 0 && segment_id <= ceiling, "cannot unlink active or unsealed segment");
        {
            std::lock_guard fd_lock(fd_mutex_);
            fd_cache_.erase(segment_id);
            std::erase(fd_order_, segment_id);
        }
        cached_usage_.reset();
        auto path = segment_path(segment_id);
        if (unlink(path.c_str()) < 0) {
            if (errno == ENOENT) return false;
            io_fail("unlink data segment");
        }
    }
    sync_dir();
    ++unlinked_;
    return true;
}

SegmentStore::Metrics SegmentStore::metrics(bool refresh_usage) const {
    Metrics m{};
    {
        std::lock_guard lock(write_mutex_);
        if (refresh_usage) cached_usage_.reset();
        if (!cached_usage_) {
            try {
                SegmentUsage usage;
                for (const auto& seg : list_segments()) {
                    ++usage.files;
                    usage.bytes += seg.file_bytes;
                }
                cached_usage_ = usage;
            } catch (...) {
                // Status remains available when the segment directory cannot be scanned.
            }
        }
        if (cached_usage_) {
            m.segment_files = cached_usage_->files;
            m.segment_bytes = cached_usage_->bytes;
        }
    }
    m.reads = reads_.load();
    m.appends = appends_.load();
    m.sync_calls = sync_calls_.load();
    m.sync_ns = sync_ns_.load();
    m.unlinked = unlinked_.load();
    m.compacted = compacted_.load();
    return m;
}
}
