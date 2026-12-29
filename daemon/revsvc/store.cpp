#include "revsvc/store.h"
#include "filesystem_limits.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace forkfs::revsvc {
namespace {

const forkfs::String kFsPrefix("\0forkfs/", 8);
const forkfs::String kRootKey = kFsPrefix + "root";
const forkfs::String kInodePrefix = kFsPrefix + "inode/";

bool is_zero_id(const ObjectId& id) {
    for (unsigned char b : id) {
        if (b != 0) return false;
    }
    return true;
}

uint32_t load_le32(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t load_le_u64(const unsigned char* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

bool valid_inode_hex_id(std::string_view id) {
    if (id.size() != 32) return false;
    for (char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

ObjectId treap_priority(const forkfs::String& key) {
    forkfs::String input = "forkfs.metadata.priority.v1" + key;
    return rev_canonical_object_id(input);
}

bool treap_higher(const forkfs::String& a, const forkfs::String& b) {
    auto pa = treap_priority(a);
    auto pb = treap_priority(b);
    return (pa == pb) ? (a > b) : (pa > pb);
}

Bytes str_to_bytes(std::string_view s) {
    return Bytes(reinterpret_cast<const unsigned char*>(s.data()),
                 reinterpret_cast<const unsigned char*>(s.data() + s.size()));
}

forkfs::String bytes_to_str(const Bytes& b) {
    return forkfs::String(reinterpret_cast<const char*>(b.data()), b.size());
}

forkfs::String encode_tuple_key(std::string_view a, std::string_view b, std::string_view c) {
    forkfs::String out;
    out.reserve(a.size() + b.size() + c.size() + 32);
    out += forkfs::to_string(a.size());
    out.push_back(':');
    out.append(a);
    out.push_back('|');
    out += forkfs::to_string(b.size());
    out.push_back(':');
    out.append(b);
    out.push_back('|');
    out += forkfs::to_string(c.size());
    out.push_back(':');
    out.append(c);
    return out;
}

void fsync_dir(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        throw ApiError(500, "INTEGRITY_ERROR",
                       "failed opening directory for fsync: " + forkfs::String(std::strerror(errno)));
    }
    int r = 0;
    do {
        r = ::fsync(dfd);
    } while (r < 0 && errno == EINTR);
    int e = errno;
    ::close(dfd);
    if (r < 0) {
        throw ApiError(500, "INTEGRITY_ERROR", "directory fsync failed: " + forkfs::String(std::strerror(e)));
    }
}

void create_directories_durable(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    if (std::filesystem::exists(dir, ec)) return;

    std::vector<std::filesystem::path> missing;
    std::filesystem::path cur = dir;
    while (!cur.empty() && !std::filesystem::exists(cur, ec)) {
        missing.push_back(cur);
        std::filesystem::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = std::move(parent);
    }
    if (!std::filesystem::create_directories(dir, ec) && ec) {
        throw ApiError(500, "INTEGRITY_ERROR", "create_directories failed: " + ec.message());
    }
    // Sync each newly created directory and the existing parent that received the topmost new entry.
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (!it->parent_path().empty() && std::filesystem::exists(it->parent_path(), ec)) {
            fsync_dir(it->parent_path());
        }
        fsync_dir(*it);
    }
}

void atomic_write_bytes(const std::filesystem::path& path, const unsigned char* data, size_t len) {
    create_directories_durable(path.parent_path());
    std::filesystem::path tmp = path;
    tmp += std::string_view(".tmp." + rev_random_hex(8));
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw ApiError(500, "INTEGRITY_ERROR", "failed to create temp file: " + forkfs::String(std::strerror(errno)));
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = ::write(fd, data + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            int e = errno;
            ::close(fd);
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            throw ApiError(500, "INTEGRITY_ERROR", "failed writing file: " + forkfs::String(std::strerror(e)));
        }
        off += static_cast<size_t>(w);
    }
    if (::fsync(fd) != 0) {
        int e = errno;
        ::close(fd);
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        throw ApiError(500, "INTEGRITY_ERROR", "fsync failed: " + forkfs::String(std::strerror(e)));
    }
    ::close(fd);
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        throw ApiError(500, "INTEGRITY_ERROR", "atomic rename failed: " + ec.message());
    }
    fsync_dir(path.parent_path());
}

void atomic_write_bytes(const std::filesystem::path& path, const Bytes& b) {
    atomic_write_bytes(path, b.data(), b.size());
}

void atomic_write_string(const std::filesystem::path& path, std::string_view s) {
    atomic_write_bytes(path, reinterpret_cast<const unsigned char*>(s.data()), s.size());
}

void remove_tx_file_durable(const std::filesystem::path& tfile) {
    std::error_code ec;
    bool removed = std::filesystem::remove(tfile, ec);
    if (ec || (!removed && std::filesystem::exists(tfile, ec))) {
        throw ApiError(500, "INTEGRITY_ERROR",
                       "failed to remove WAL transaction file " + tfile.filename().string() +
                           (ec ? (": " + ec.message()) : ""));
    }
    fsync_dir(tfile.parent_path());
}

std::optional<Bytes> read_file_bytes(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    in.seekg(0, std::ios::end);
    std::streamoff sz = in.tellg();
    if (sz < 0) return std::nullopt;
    in.seekg(0, std::ios::beg);
    Bytes b(static_cast<size_t>(sz));
    if (sz > 0) {
        in.read(reinterpret_cast<char*>(b.data()), sz);
        if (!in) return std::nullopt;
    }
    return b;
}

void require_json_object(const RevJson& v, const forkfs::String& ctx) {
    if (!v.is_object()) {
        throw ApiError(400, "INVALID_ARGUMENT", ctx + ": JSON body must be an object");
    }
}

void require_allowed_keys(const RevJson::Object& o,
                          const std::set<forkfs::String>& allowed,
                          const forkfs::String& ctx) {
    for (const auto& [k, _] : o) {
        if (!allowed.contains(k)) {
            throw ApiError(400, "INVALID_ARGUMENT", ctx + ": unknown field '" + k + "'");
        }
    }
}

forkfs::String req_str(const RevJson::Object& o, const forkfs::String& key, const forkfs::String& ctx) {
    auto it = o.find(key);
    if (it == o.end() || !it->second.is_string()) {
        throw ApiError(400, "INVALID_ARGUMENT", ctx + ": missing or invalid string field '" + key + "'");
    }
    return it->second.as_string();
}

std::optional<uint64_t> opt_u64_str(const RevJson::Object& o, const forkfs::String& key, const forkfs::String& ctx) {
    auto it = o.find(key);
    if (it == o.end() || it->second.is_null()) return std::nullopt;
    if (!it->second.is_string()) {
        throw ApiError(400, "INVALID_ARGUMENT", ctx + ": field '" + key + "' must be a u64 string");
    }
    auto parsed = rev_parse_u64_string(it->second.as_string());
    if (!parsed) {
        throw ApiError(400, "INVALID_ARGUMENT", ctx + ": invalid u64 string in '" + key + "'");
    }
    return *parsed;
}

uint64_t req_u64_str(const RevJson::Object& o, const forkfs::String& key, const forkfs::String& ctx) {
    auto v = opt_u64_str(o, key, ctx);
    if (!v) throw ApiError(400, "INVALID_ARGUMENT", ctx + ": missing required u64 string '" + key + "'");
    return *v;
}

forkfs::String validate_inode_record(const Bytes& b) {
    bool large = (b.size() == 64 && std::memcmp(b.data(), "FFINOD03", 8) == 0);
    bool socket_format = (b.size() == 72 && std::memcmp(b.data(), "FFINOD05", 8) == 0);
    bool flagged = (b.size() == 72 && std::memcmp(b.data(), "FFINOD04", 8) == 0) || socket_format;
    bool extended = flagged || large || (b.size() == 64 && std::memcmp(b.data(), "FFINOD02", 8) == 0);
    bool v1 = (b.size() == 48 && std::memcmp(b.data(), "FFINOD01", 8) == 0);
    if (!extended && !v1) {
        throw ApiError(422, "INVALID_CLOSURE", "invalid FFINOD record magic or length");
    }
    forkfs::String codec(reinterpret_cast<const char*>(b.data()), 8);
    uint64_t type = load_le_u64(b.data() + 8, 4);
    uint64_t encoded_mode = load_le_u64(b.data() + 12, 4);
    uint64_t mode = encoded_mode & ~uint64_t(0x80000000U);
    if (!((type == 1 || type == 2 || type == 3 || type == 4 || type == 5 || (socket_format && type == 6)) &&
          mode <= supported_mode_bits)) {
        throw ApiError(422, "INVALID_CLOSURE", "unsupported inode type or mode bits");
    }
    bool directory = (type == 2);
    bool symlink = (type == 3);
    bool chunked = (type == 4);
    bool fifo = (type == 5);
    bool sock = (type == 6);
    uint64_t links = load_le_u64(b.data() + 16, 8);
    uint64_t size = load_le_u64(b.data() + 24, 8);
    uint64_t mtime = load_le_u64(b.data() + 32, 8);
    uint64_t ctime = load_le_u64(b.data() + 40, 8);
    if (links == 0 || links > maximum_link_count) {
        throw ApiError(422, "INVALID_CLOSURE", "inode nlink out of valid range");
    }
    if (size > maximum_file_bytes ||
        !(flagged ? (size <= legacy_file_bytes || chunked)
                  : large ? (chunked && size > legacy_file_bytes)
                          : (size <= legacy_file_bytes))) {
        throw ApiError(422, "INVALID_CLOSURE", "invalid inode size for codec version");
    }
    if (flagged) {
        uint64_t flags = load_le_u64(b.data() + 64, 4);
        uint64_t reserved = load_le_u64(b.data() + 68, 4);
        if (reserved != 0 || (flags & ~uint64_t(supported_file_flags)) != 0) {
            throw ApiError(422, "INVALID_CLOSURE", "unsupported inode flags or non-zero reserved bytes");
        }
    }
    uint64_t atime = extended ? load_le_u64(b.data() + 48, 8) : mtime;
    uint64_t btime = extended ? load_le_u64(b.data() + 56, 8) : ctime;
    if (atime > static_cast<uint64_t>(INT64_MAX) || btime > static_cast<uint64_t>(INT64_MAX)) {
        throw ApiError(422, "INVALID_CLOSURE", "inode timestamp out of range");
    }
    if ((directory && (links < 2 || size != 0)) ||
        (fifo && (directory || symlink || sock || chunked || size != 0)) ||
        (sock && (directory || symlink || fifo || chunked || size != 0))) {
        throw ApiError(422, "INVALID_CLOSURE", "invalid inode state invariants");
    }
    return codec;
}

// Strict RFC3339 parser supporting optional fractional seconds.
struct ParsedTs {
    int64_t epoch_s = 0;
    uint32_t subsec_ns = 0;
    bool operator<=(const ParsedTs& o) const {
        return epoch_s < o.epoch_s || (epoch_s == o.epoch_s && subsec_ns <= o.subsec_ns);
    }
    bool operator>=(const ParsedTs& o) const { return o <= *this; }
};

std::optional<ParsedTs> parse_rfc3339_full(std::string_view s) {
    if (s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') ||
        s[13] != ':' || s[16] != ':' || (s.back() != 'Z' && s.back() != 'z')) {
        return std::nullopt;
    }
    auto parse_digits = [&](size_t pos, size_t len) -> std::optional<int64_t> {
        int64_t v = 0;
        for (size_t i = 0; i < len; ++i) {
            char c = s[pos + i];
            if (c < '0' || c > '9') return std::nullopt;
            v = v * 10 + (c - '0');
        }
        return v;
    };
    auto y = parse_digits(0, 4);
    auto m = parse_digits(5, 2);
    auto d = parse_digits(8, 2);
    auto H = parse_digits(11, 2);
    auto M = parse_digits(14, 2);
    auto S = parse_digits(17, 2);
    if (!y || !m || !d || !H || !M || !S) return std::nullopt;
    if (*m < 1 || *m > 12 || *d < 1 || *H < 0 || *H > 23 || *M < 0 || *M > 59 || *S < 0 || *S > 60) {
        return std::nullopt;
    }
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = ((*y % 4 == 0 && *y % 100 != 0) || (*y % 400 == 0));
    int max_day = kDays[*m - 1] + ((*m == 2 && leap) ? 1 : 0);
    if (*d > max_day) return std::nullopt;

    uint32_t subsec_ns = 0;
    if (s.size() > 20) {
        if (s[19] != '.') return std::nullopt;
        size_t frac_len = s.size() - 21;
        if (frac_len == 0 || frac_len > 9) return std::nullopt;
        uint32_t scale = 100000000U;
        for (size_t i = 0; i < frac_len; ++i) {
            char c = s[20 + i];
            if (c < '0' || c > '9') return std::nullopt;
            subsec_ns += static_cast<uint32_t>(c - '0') * scale;
            scale /= 10;
        }
    }
    int64_t yr = *y - (*m <= 2 ? 1 : 0);
    int64_t era = (yr >= 0 ? yr : yr - 399) / 400;
    int64_t yoe = yr - era * 400;
    int64_t doy = (153 * (*m + (*m > 2 ? -3 : 9)) + 2) / 5 + *d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    int64_t epoch_s = days * 86400 + (*H) * 3600 + (*M) * 60 + std::min<int64_t>(*S, 59);
    return ParsedTs{epoch_s, subsec_ns};
}

} // namespace

bool is_valid_ref_name(std::string_view name) {
    if (name.empty() || name.size() > 128) return false;
    if (name.front() == '/' || name.back() == '/') return false;
    for (char c : name) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '/' || c == '-';
        if (!ok) return false;
    }
    size_t pos = 0;
    while (pos <= name.size()) {
        size_t slash = name.find('/', pos);
        if (slash == std::string_view::npos) slash = name.size();
        std::string_view seg = name.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == "..") return false;
        if (slash == name.size()) break;
        pos = slash + 1;
    }
    return true;
}

bool is_valid_idempotency_key(std::string_view key) {
    if (key.empty() || key.size() > 128) return false;
    for (unsigned char c : key) {
        if (c < 0x21 || c > 0x7e) return false;
    }
    return true;
}

std::optional<int64_t> parse_rfc3339_utc_seconds(std::string_view s) {
    auto p = parse_rfc3339_full(s);
    if (!p) return std::nullopt;
    return p->epoch_s;
}

forkfs::String format_rfc3339_utc(int64_t epoch_seconds) {
    std::time_t t = static_cast<std::time_t>(epoch_seconds);
    struct tm tm_utc{};
    gmtime_r(&t, &tm_utc);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return forkfs::String(buf);
}

int64_t now_utc_seconds() {
    return static_cast<int64_t>(std::time(nullptr));
}

namespace {
std::mutex g_locked_data_dirs_mu;
std::set<forkfs::String> g_locked_data_dirs;
} // namespace

forkfs::String storage_state_to_string(StorageState st) {
    switch (st) {
        case StorageState::Detached: return "detached";
        case StorageState::Attaching: return "attaching";
        case StorageState::Recovering: return "recovering";
        case StorageState::Ready: return "ready";
        case StorageState::Draining: return "draining";
        case StorageState::Degraded: return "degraded";
    }
    return "detached";
}

RevSvcStore::DataPlaneGuard::DataPlaneGuard(DataPlaneGuard&& o) noexcept
    : store(o.store),
      backend(std::move(o.backend)),
      mount_generation(o.mount_generation),
      incarnation_epoch(o.incarnation_epoch),
      mount_session_id(o.mount_session_id),
      write_op(o.write_op),
      read_only(o.read_only) {
    o.store = nullptr;
}

void RevSvcStore::DataPlaneGuard::assert_session_active() const {
    if (!store) return;
    std::lock_guard lk(store->storage_mu_);
    if (store->mount_session_id_ != mount_session_id) {
        throw ApiError(503, "STORAGE_DETACHED",
                       "storage mount session invalidated by detach or remount", true, std::nullopt, 2);
    }
    if (store->storage_state_ == StorageState::Detached) {
        throw ApiError(503, "STORAGE_DETACHED", "revision service storage is detached", true, std::nullopt, 5);
    }
    if (store->storage_state_ == StorageState::Degraded) {
        if (write_op && store->degraded_fenced_) {
            throw ApiError(409, "STORAGE_FENCED",
                           store->degraded_reason_.empty() ? "storage writer fenced" : store->degraded_reason_,
                           false);
        }
        if (store->degraded_corrupt_) {
            throw ApiError(500, "BACKEND_CORRUPT",
                           store->degraded_reason_.empty() ? "cloud backend is corrupt" : store->degraded_reason_,
                           false);
        }
        throw ApiError(503, "SERVICE_UNAVAILABLE",
                       store->degraded_reason_.empty() ? "storage is degraded" : store->degraded_reason_, false);
    }
}

RevSvcStore::DataPlaneGuard::~DataPlaneGuard() {
    if (!store) return;
    std::lock_guard lk(store->storage_mu_);
    if (store->in_flight_ops_ > 0) --store->in_flight_ops_;
    if (write_op && store->in_flight_writes_ > 0) --store->in_flight_writes_;
    if (store->in_flight_ops_ == 0) {
        store->drain_cv_.notify_all();
    }
}

RevSvcStore::RevSvcStore(StoreConfig cfg) : cfg_(std::move(cfg)) {
    if (cfg_.data_dir.empty()) {
        throw std::invalid_argument("RevSvcStore requires non-empty data_dir");
    }
    instance_id_ = cfg_.instance_id.empty() ? ("inst_" + rev_random_hex(8)) : cfg_.instance_id;
    instance_pin_tag_ = rev_hex_encode(rev_sha256(instance_id_)).substr(0, 8);

    // Acquire local data_dir lock unless strictly static local read-only without cloud attach/detached/profile lifecycle.
    bool need_local_lock = !cfg_.read_only || cfg_.start_detached || !cfg_.initial_attach_profile.empty() ||
                           !cfg_.backend_profiles.empty();
    if (need_local_lock) {
        create_directories_durable(cfg_.data_dir);
        std::error_code ec;
        auto canon_path = std::filesystem::weakly_canonical(cfg_.data_dir, ec);
        forkfs::String canon = ec ? cfg_.data_dir.lexically_normal().string() : canon_path.string();
        {
            std::lock_guard lk(g_locked_data_dirs_mu);
            if (!g_locked_data_dirs.insert(canon).second) {
                throw std::runtime_error(("data_dir is already locked by another writable RevSvcStore: " + canon).c_str());
            }
            locked_data_dir_key_ = canon;
        }
        try {
            auto lock_path = cfg_.data_dir / ".revsvc.lock";
            int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
            if (fd < 0) {
                throw std::runtime_error(("failed to open storage lock file " + lock_path.string() + ": " +
                                         std::strerror(errno)).c_str());
            }
            if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
                int err = errno;
                ::close(fd);
                throw std::runtime_error(("data_dir is already locked by another writable RevSvcStore (" +
                                         lock_path.string() + "): " + std::strerror(err)).c_str());
            }
            data_dir_lock_fd_ = fd;
            create_directories_durable(cfg_.data_dir / "repos");
            if (!cfg_.start_detached && cfg_.initial_attach_profile.empty()) {
                recover_pending_transactions();
            }
        } catch (...) {
            release_data_dir_lock();
            throw;
        }
    }

    if (cfg_.start_detached) {
        storage_state_ = StorageState::Detached;
        storage_mode_.clear();
        mount_generation_ = 0;
        incarnation_epoch_ = 0;
    } else if (!cfg_.initial_attach_profile.empty()) {
        auto it = cfg_.backend_profiles.find(cfg_.initial_attach_profile);
        if (it == cfg_.backend_profiles.end()) {
            release_data_dir_lock();
            throw std::invalid_argument(("unknown initial attach backend profile: " + cfg_.initial_attach_profile).c_str());
        }
        try {
            auto be = std::make_shared<FileCloudBackend>(it->second);
            forkfs::String mode = cfg_.read_only ? "read_only" : "read_write";
            BackendManifest manifest = (mode == "read_write")
                                           ? be->acquire_writer_epoch(instance_id_,
                                                                      cfg_.initial_fencing_mode,
                                                                      "",
                                                                      "",
                                                                      cfg_.writer_lease_ttl_seconds)
                                           : be->validate_readonly_manifest("", "");
            RecoverySummary sum = recover_from_cloud_backend(be, manifest, /*wipe_object_cache=*/false, "catalog_only");
            storage_state_ = StorageState::Ready;
            storage_mode_ = mode;
            active_profile_ = it->second;
            active_backend_ = std::move(be);
            active_manifest_ = manifest;
            mount_generation_ = 1;
            incarnation_epoch_ = manifest.incarnation_epoch;
            catalog_generation_ = manifest.catalog_generation;
            recovered_repositories_ = sum.recovered_repositories;
            int64_t now = now_utc_seconds();
            gc_grace_until_ = now + std::clamp<int64_t>(cfg_.initial_recovery_pin_grace_seconds, 0, 86400);
            last_verified_at_ = format_rfc3339_utc(now);
        } catch (...) {
            release_data_dir_lock();
            throw;
        }
    } else {
        storage_state_ = StorageState::Ready;
        storage_mode_ = cfg_.read_only ? "read_only" : "read_write";
        mount_generation_ = 1;
        incarnation_epoch_ = 1;
    }

    // Start background writer-lease heartbeat thread whenever this instance can own a cloud mount.
    if (data_dir_lock_fd_ >= 0) {
        lease_thread_ = std::thread([this]() { lease_renew_loop(); });
    }
}

RevSvcStore::~RevSvcStore() {
    {
        std::lock_guard lk(storage_mu_);
        stop_lease_thread_ = true;
    }
    lease_cv_.notify_all();
    if (lease_thread_.joinable()) {
        lease_thread_.join();
    }
    {
        std::lock_guard op_lk(op_mgmt_mu_);
        join_op_thread();
    }
    release_data_dir_lock();
}

void RevSvcStore::lease_renew_loop() {
    const int64_t effective_ttl_s = std::max<int64_t>(30, cfg_.writer_lease_ttl_seconds);
    const int64_t interval_ms = (cfg_.writer_lease_renew_interval_ms > 0)
                                    ? cfg_.writer_lease_renew_interval_ms
                                    : std::max<int64_t>(1000, (effective_ttl_s * 1000) / 3);
    std::unique_lock lk(storage_mu_);
    while (!stop_lease_thread_) {
        lease_cv_.wait_for(lk, std::chrono::milliseconds(interval_ms), [&] { return stop_lease_thread_; });
        if (stop_lease_thread_) break;
        if (storage_state_ != StorageState::Ready || storage_mode_ != "read_write" || !active_backend_) {
            continue;
        }
        auto backend = active_backend_;
        uint64_t epoch = incarnation_epoch_;
        uint64_t session_id = mount_session_id_;
        // Track renewal as an in-flight operation so graceful detach/remount drains it before
        // flushing checkpoints or releasing the writer lease.
        in_flight_ops_ += 1;
        lk.unlock();

        std::optional<BackendManifest> updated;
        std::optional<ApiError> api_err;
        try {
            updated = backend->verify_and_update_manifest(
                instance_id_, epoch, [&](BackendManifest& m) {
                    int64_t new_lease = now_utc_seconds() + effective_ttl_s;
                    if (new_lease > m.active_writer_lease_until) {
                        m.active_writer_lease_until = new_lease;
                    }
                });
        } catch (const ApiError& e) {
            api_err = e;
        } catch (...) {
            // Transient or unexpected error during background heartbeat: retry next tick.
        }

        lk.lock();
        if (in_flight_ops_ > 0) --in_flight_ops_;
        if (in_flight_ops_ == 0) {
            drain_cv_.notify_all();
        }
        if (mount_session_id_ == session_id) {
            if (updated && active_manifest_ && active_manifest_->backend_id == updated->backend_id) {
                active_manifest_ = *updated;
            } else if (api_err && storage_state_ == StorageState::Ready) {
                if (api_err->code == "STORAGE_FENCED") {
                    storage_state_ = StorageState::Degraded;
                    degraded_reason_ = api_err->what();
                    degraded_fenced_ = true;
                    degraded_corrupt_ = false;
                } else if (api_err->code == "BACKEND_CORRUPT") {
                    storage_state_ = StorageState::Degraded;
                    degraded_reason_ = api_err->what();
                    degraded_fenced_ = false;
                    degraded_corrupt_ = true;
                }
            }
        }
    }
}

void RevSvcStore::join_op_thread() {
    if (op_thread_.joinable()) {
        op_thread_.join();
    }
}

void RevSvcStore::release_data_dir_lock() noexcept {
    if (data_dir_lock_fd_ >= 0) {
        (void)::flock(data_dir_lock_fd_, LOCK_UN);
        ::close(data_dir_lock_fd_);
        data_dir_lock_fd_ = -1;
    }
    if (!locked_data_dir_key_.empty()) {
        std::lock_guard lk(g_locked_data_dirs_mu);
        g_locked_data_dirs.erase(locked_data_dir_key_);
        locked_data_dir_key_.clear();
    }
}

std::shared_ptr<RevSvcStore::RepoState> RevSvcStore::repo_state(const forkfs::String& repo_id) {
    std::lock_guard lock(repos_mu_);
    auto& ptr = repos_[repo_id];
    if (!ptr) ptr = std::make_shared<RepoState>();
    return ptr;
}

void RevSvcStore::require_writable() const {
    std::lock_guard lk(storage_mu_);
    if (storage_state_ == StorageState::Detached) {
        throw ApiError(503, "STORAGE_DETACHED", "revision service storage is detached", true, std::nullopt, 5);
    }
    if (storage_state_ == StorageState::Attaching || storage_state_ == StorageState::Recovering ||
        storage_state_ == StorageState::Draining) {
        throw ApiError(503, "STORAGE_REMOUNTING", "revision service storage is remounting", true, std::nullopt, 2);
    }
    if (storage_state_ == StorageState::Degraded) {
        if (degraded_fenced_) {
            throw ApiError(409, "STORAGE_FENCED",
                           degraded_reason_.empty() ? "storage writer fenced by newer instance" : degraded_reason_,
                           false);
        }
        if (degraded_corrupt_) {
            throw ApiError(500, "BACKEND_CORRUPT",
                           degraded_reason_.empty() ? "cloud backend is corrupt" : degraded_reason_, false);
        }
        throw ApiError(503, "SERVICE_UNAVAILABLE",
                       degraded_reason_.empty() ? "storage is degraded" : degraded_reason_, false);
    }
    if (storage_mode_ == "read_only") {
        throw ApiError(503, "STORAGE_READ_ONLY", "revision service is mounted read-only", false);
    }
}

RepoIdBytes RevSvcStore::parse_repo_id(const forkfs::String& repo_id) const {
    auto r = rev_hex_decode_16(repo_id);
    if (!r) throw ApiError(400, "INVALID_ARGUMENT", "invalid repository_id (expected 32 lowercase hex)");
    return *r;
}

std::filesystem::path RevSvcStore::repo_dir(const forkfs::String& repo_id) const {
    return cfg_.data_dir / "repos" / std::string_view(repo_id);
}

std::filesystem::path RevSvcStore::object_path(const forkfs::String& repo_id, const ObjectId& oid) const {
    forkfs::String h = rev_hex_encode(oid);
    return repo_dir(repo_id) / "objects" / std::string_view(h.substr(0, 2)) / std::string_view(h);
}

std::filesystem::path RevSvcStore::revision_path(const forkfs::String& repo_id, const ObjectId& rev_id) const {
    return repo_dir(repo_id) / "revisions" / std::string_view(rev_hex_encode(rev_id) + ".json");
}

std::filesystem::path RevSvcStore::inventory_path(const forkfs::String& repo_id, const ObjectId& node_hash) const {
    forkfs::String h = rev_hex_encode(node_hash);
    return repo_dir(repo_id) / "inventories" / std::string_view(h.substr(0, 2)) / std::string_view(h);
}

std::filesystem::path RevSvcStore::ref_path(const forkfs::String& repo_id, const forkfs::String& ref_name) const {
    // Use lowercase SHA-256 hex of exact ref_name bytes so distinct-case ref names (e.g. main vs Main)
    // never collide on case-insensitive filesystems such as macOS APFS.
    return repo_dir(repo_id) / "refs" / std::string_view(rev_hex_encode(rev_sha256(ref_name)) + ".json");
}

std::filesystem::path RevSvcStore::reflog_path(const forkfs::String& repo_id, const forkfs::String& ref_name) const {
    return repo_dir(repo_id) / "reflogs" / std::string_view(rev_hex_encode(rev_sha256(ref_name)) + ".jsonl");
}

std::filesystem::path RevSvcStore::upload_meta_path(const forkfs::String& repo_id, const forkfs::String& upload_id) const {
    return repo_dir(repo_id) / "uploads" / std::string_view(rev_url_encode(upload_id) + ".json");
}

std::filesystem::path RevSvcStore::upload_stage_dir(const forkfs::String& repo_id, const forkfs::String& upload_id) const {
    return repo_dir(repo_id) / "uploads" / std::string_view(rev_url_encode(upload_id) + ".staged");
}

std::filesystem::path RevSvcStore::pin_path(const forkfs::String& repo_id, const forkfs::String& pin_id) const {
    return repo_dir(repo_id) / "pins" / std::string_view(rev_url_encode(pin_id) + ".json");
}

std::filesystem::path RevSvcStore::receipt_id_path(const forkfs::String& repo_id, const forkfs::String& receipt_id) const {
    return repo_dir(repo_id) / "receipts" / "by_id" / std::string_view(rev_url_encode(receipt_id) + ".json");
}

std::filesystem::path RevSvcStore::receipt_req_path(const forkfs::String& repo_id,
                                                    const forkfs::String& principal_id,
                                                    const forkfs::String& ref_name,
                                                    const forkfs::String& request_id) const {
    forkfs::String key = encode_tuple_key(principal_id, ref_name, request_id);
    forkfs::String h = rev_hex_encode(rev_sha256(key));
    return repo_dir(repo_id) / "receipts" / "by_req" / std::string_view(h + ".json");
}

std::filesystem::path RevSvcStore::idempotency_path(const forkfs::String& repo_id,
                                                    const forkfs::String& principal_id,
                                                    const forkfs::String& scope_key,
                                                    const forkfs::String& idempotency_key) const {
    forkfs::String key = encode_tuple_key(principal_id, scope_key, idempotency_key);
    forkfs::String h = rev_hex_encode(rev_sha256(key));
    return repo_dir(repo_id) / "idempotency" / std::string_view(h.substr(0, 2)) / std::string_view(h + ".json");
}

std::filesystem::path RevSvcStore::tx_dir(const forkfs::String& repo_id) const {
    return repo_dir(repo_id) / "tx";
}

void RevSvcStore::apply_cas_tx(const forkfs::String& repo_id, const RevJson::Object& tx) const {
    const forkfs::String& ref_name = tx.at("ref_name").as_string();
    const forkfs::String& principal_id = tx.at("principal_id").as_string();
    const forkfs::String& scope_key = tx.at("scope_key").as_string();
    const forkfs::String& idempotency_key = tx.at("idempotency_key").as_string();
    const forkfs::String& request_hash = tx.at("request_hash").as_string();
    const forkfs::String& receipt_id = tx.at("receipt_id").as_string();
    const RevJson& ref_j = tx.at("ref");
    const RevJson& rcpt_j = tx.at("receipt");
    const RevJson& log_entry_j = tx.at("log_entry");
    const forkfs::String& resp_body_str = tx.at("response_body").as_string();

    // 1. Receipts (idempotent atomic overwrites)
    write_json_file(receipt_id_path(repo_id, receipt_id), rcpt_j);
    write_json_file(receipt_req_path(repo_id, principal_id, ref_name, idempotency_key), rcpt_j);

    // 2. Reflog (O(1) tail-only torn-line repair, duplicate-receipt check, durable append, and 1-line verification)
    auto lp = reflog_path(repo_id, ref_name);
    create_directories_durable(lp.parent_path());
    int rfd = ::open(lp.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (rfd < 0) {
        throw ApiError(500, "INTEGRITY_ERROR", "failed to open reflog " + lp.string());
    }
    struct FdClose {
        int fd;
        ~FdClose() {
            if (fd >= 0) ::close(fd);
        }
    } rfd_guard{rfd};

    auto pread_exact = [&](off_t off, size_t len) -> forkfs::String {
        forkfs::String out(len, '\0');
        size_t got = 0;
        while (got < len) {
            ssize_t n = ::pread(rfd, out.data() + got, len - got, off + static_cast<off_t>(got));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        out.resize(got);
        return out;
    };

    off_t fsize = ::lseek(rfd, 0, SEEK_END);
    if (fsize < 0) {
        throw ApiError(500, "INTEGRITY_ERROR", "failed to stat reflog size " + lp.string());
    }

    // Inspect only the tail window (bounded O(1) I/O regardless of total reflog length):
    // strip any torn/incomplete trailing fragment via ftruncate() and check the last valid entry.
    bool already_logged = false;
    if (fsize > 0) {
        constexpr off_t kTailChunk = 64 * 1024;
        off_t scan_end = fsize;
        while (scan_end > 0) {
            off_t win_start = std::max<off_t>(0, scan_end - kTailChunk);
            forkfs::String tail = pread_exact(win_start, static_cast<size_t>(scan_end - win_start));
            // Locate the last non-empty line in [win_start, scan_end).
            bool ends_with_nl = (!tail.empty() && tail.back() == '\n');
            size_t line_end = ends_with_nl ? (tail.size() - 1) : tail.size();
            size_t prev_nl = (line_end == 0) ? forkfs::String::npos : tail.rfind('\n', line_end - 1);

            if (prev_nl == forkfs::String::npos && win_start > 0) {
                // Single trailing fragment exceeds window; continue stepping back to find its start.
                scan_end = win_start;
                continue;
            }

            size_t line_start = (prev_nl == forkfs::String::npos) ? 0 : (prev_nl + 1);
            forkfs::String last_line = tail.substr(line_start, line_end - line_start);
            bool valid_last = false;
            if (ends_with_nl && !last_line.empty()) {
                auto p = rev_parse_json_strict(last_line);
                if (p.ok && p.value.is_object()) {
                    valid_last = true;
                    auto rit = p.value.as_object().find("receipt_id");
                    if (rit != p.value.as_object().end() && rit->second.is_string() &&
                        rit->second.as_string() == receipt_id) {
                        already_logged = true;
                    }
                }
            }
            if (valid_last) {
                if (scan_end != fsize) {
                    if (::ftruncate(rfd, scan_end) != 0 || ::fsync(rfd) != 0) {
                        throw ApiError(500, "INTEGRITY_ERROR", "failed to truncate torn reflog tail");
                    }
                    fsize = scan_end;
                }
                break;
            }
            // Truncate the torn/invalid trailing fragment and re-check the preceding line.
            off_t cut_off = win_start + static_cast<off_t>(line_start);
            if (::ftruncate(rfd, cut_off) != 0 || ::fsync(rfd) != 0) {
                throw ApiError(500, "INTEGRITY_ERROR", "failed to repair torn reflog tail");
            }
            fsize = cut_off;
            scan_end = cut_off;
        }
    }

    if (!already_logged) {
        const forkfs::String line = rev_serialize_json(log_entry_j) + "\n";
        off_t append_off = ::lseek(rfd, 0, SEEK_END);
        if (append_off < 0) {
            throw ApiError(500, "INTEGRITY_ERROR", "failed to seek reflog end");
        }
        size_t off = 0;
        while (off < line.size()) {
            ssize_t n = ::write(rfd, line.data() + off, line.size() - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw ApiError(500, "INTEGRITY_ERROR", "failed to append reflog " + lp.string());
            off += static_cast<size_t>(n);
        }
        if (::fsync(rfd) != 0) {
            throw ApiError(500, "INTEGRITY_ERROR", "failed to fsync reflog " + lp.string());
        }
        fsync_dir(lp.parent_path());

        // Verify the just-appended tail line is durably readable as valid JSON with matching receipt_id.
        forkfs::String written = pread_exact(append_off, line.size());
        bool verified_logged = false;
        if (written.size() == line.size() && !written.empty() && written.back() == '\n') {
            auto p = rev_parse_json_strict(written.substr(0, written.size() - 1));
            if (p.ok && p.value.is_object()) {
                auto rit = p.value.as_object().find("receipt_id");
                if (rit != p.value.as_object().end() && rit->second.is_string() &&
                    rit->second.as_string() == receipt_id) {
                    verified_logged = true;
                }
            }
        }
        if (!verified_logged) {
            throw ApiError(500, "INTEGRITY_ERROR", "reflog entry verification failed after WAL apply");
        }
    }

    // 3. Ref head (monotonic: do not regress if a newer generation already landed)
    uint64_t tx_gen = rev_parse_u64_string(ref_j.as_object().at("generation").as_string()).value_or(0);
    bool should_write_ref = true;
    if (auto cur = read_json_file(ref_path(repo_id, ref_name)); cur && cur->is_object()) {
        uint64_t cur_gen = rev_parse_u64_string(cur->as_object().at("generation").as_string()).value_or(0);
        if (cur_gen >= tx_gen) should_write_ref = false;
    }
    if (should_write_ref) {
        write_json_file(ref_path(repo_id, ref_name), ref_j);
    }

    // 4. Idempotency replay record
    StoredResponse resp;
    resp.http_status = 200;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(resp_body_str);
    save_idempotency(repo_id, principal_id, scope_key, idempotency_key, request_hash, resp);
}

void RevSvcStore::apply_pin_create_tx(const forkfs::String& repo_id, const RevJson::Object& tx) const {
    const forkfs::String& pin_id = tx.at("pin_id").as_string();
    const forkfs::String& principal_id = tx.at("principal_id").as_string();
    const forkfs::String& scope_key = tx.at("scope_key").as_string();
    const forkfs::String& idempotency_key = tx.at("idempotency_key").as_string();
    const forkfs::String& request_hash = tx.at("request_hash").as_string();
    const RevJson& pin_j = tx.at("pin");
    const forkfs::String& resp_body_str = tx.at("response_body").as_string();

    auto pp = pin_path(repo_id, pin_id);
    if (!std::filesystem::exists(pp)) {
        write_json_file(pp, pin_j);
    }

    StoredResponse resp;
    resp.http_status = 201;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(resp_body_str);
    save_idempotency(repo_id, principal_id, scope_key, idempotency_key, request_hash, resp);
}

void RevSvcStore::apply_upload_create_tx(const forkfs::String& repo_id, const RevJson::Object& tx) const {
    const forkfs::String& upload_id = tx.at("upload_id").as_string();
    const forkfs::String& principal_id = tx.at("principal_id").as_string();
    const forkfs::String& scope_key = tx.at("scope_key").as_string();
    const forkfs::String& idempotency_key = tx.at("idempotency_key").as_string();
    const forkfs::String& request_hash = tx.at("request_hash").as_string();
    const RevJson& upl_j = tx.at("upload");
    const bool create_stage_dir = tx.at("create_stage_dir").as_bool();
    const forkfs::String& location = tx.at("location").as_string();
    const forkfs::String& resp_body_str = tx.at("response_body").as_string();

    if (create_stage_dir) {
        create_directories_durable(upload_stage_dir(repo_id, upload_id));
    }
    auto up = upload_meta_path(repo_id, upload_id);
    if (!std::filesystem::exists(up)) {
        write_json_file(up, upl_j);
    }

    StoredResponse resp;
    resp.http_status = 201;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(resp_body_str);
    resp.extra_headers["Location"] = location;
    save_idempotency(repo_id, principal_id, scope_key, idempotency_key, request_hash, resp);
}

void RevSvcStore::recover_repo_pending_transactions_locked(RepoState& st, const forkfs::String& repo_id) const {
    if (cfg_.read_only) return;
    auto tdir = tx_dir(repo_id);
    std::error_code ec;
    if (!std::filesystem::exists(tdir, ec)) {
        st.has_pending_tx = false;
        return;
    }
    std::vector<std::filesystem::path> tx_files;
    for (const auto& tent : std::filesystem::directory_iterator(tdir, ec)) {
        if (tent.is_regular_file() && tent.path().extension() == ".json") {
            tx_files.push_back(tent.path());
        }
    }
    std::sort(tx_files.begin(), tx_files.end());
    for (const auto& tf : tx_files) {
        auto tx_j = read_json_file(tf);
        if (!tx_j || !tx_j->is_object()) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           "corrupt WAL transaction file " + tf.filename().string());
        }
        const auto& txo = tx_j->as_object();
        auto kind_it = txo.find("kind");
        if (kind_it != txo.end() && kind_it->second.is_string()) {
            const forkfs::String& kind = kind_it->second.as_string();
            if (kind == "cas") {
                apply_cas_tx(repo_id, txo);
            } else if (kind == "pin_create") {
                apply_pin_create_tx(repo_id, txo);
            } else if (kind == "upload_create") {
                apply_upload_create_tx(repo_id, txo);
            }
        }
        remove_tx_file_durable(tf);
    }
    st.has_pending_tx = false;
}

void RevSvcStore::reclaim_upload_staging(const forkfs::String& repo_id, const forkfs::String& upload_id) const {
    if (cfg_.read_only) return;
    std::error_code ec;
    std::filesystem::remove_all(upload_stage_dir(repo_id, upload_id), ec);
}

void RevSvcStore::sweep_terminal_upload_staging_locked(const forkfs::String& repo_id) const {
    if (cfg_.read_only) return;
    auto udir = repo_dir(repo_id) / "uploads";
    std::error_code ec;
    if (!std::filesystem::exists(udir, ec)) return;
    const int64_t now = now_utc_seconds();
    constexpr std::string_view kSuffix = ".staged";
    for (const auto& ent : std::filesystem::directory_iterator(udir, ec)) {
        if (!ent.is_directory()) continue;
        forkfs::String fname = ent.path().filename().string();
        if (fname.size() <= kSuffix.size() || !fname.ends_with(kSuffix)) continue;
        auto meta_path = udir / std::string_view(fname.substr(0, fname.size() - kSuffix.size()) + ".json");
        auto mj = read_json_file(meta_path);
        if (!mj || !mj->is_object()) {
            std::filesystem::remove_all(ent.path(), ec);
            continue;
        }
        auto o = mj->as_object();
        auto sit = o.find("state");
        if (sit == o.end() || !sit->second.is_string()) continue;
        const forkfs::String& st_str = sit->second.as_string();
        if (st_str == "committed" || st_str == "failed" || st_str == "cancelled" || st_str == "expired") {
            std::filesystem::remove_all(ent.path(), ec);
        } else if (st_str == "open") {
            auto eit = o.find("expires_at");
            if (eit != o.end() && eit->second.is_string()) {
                auto exp = parse_rfc3339_utc_seconds(eit->second.as_string());
                if (exp && now >= *exp) {
                    o["state"] = "expired";
                    write_json_file(meta_path, RevJson(std::move(o)));
                    std::filesystem::remove_all(ent.path(), ec);
                }
            }
        }
    }
}

void RevSvcStore::recover_pending_transactions() {
    auto repos_root = cfg_.data_dir / "repos";
    std::error_code ec;
    if (!std::filesystem::exists(repos_root, ec)) return;
    for (const auto& rent : std::filesystem::directory_iterator(repos_root, ec)) {
        if (!rent.is_directory()) continue;
        forkfs::String repo_id = rent.path().filename().string();
        auto st = repo_state(repo_id);
        std::lock_guard lock(st->mu);
        recover_repo_pending_transactions_locked(*st, repo_id);
        sweep_terminal_upload_staging_locked(repo_id);
    }
}

std::optional<Bytes> RevSvcStore::read_committed_object(const forkfs::String& repo_id,
                                                        const ObjectId& oid,
                                                        const std::shared_ptr<CloudObjectBackend>& backend) const {
    auto raw = read_file_bytes(object_path(repo_id, oid));
    if (raw) {
        if (rev_canonical_object_id(*raw) != oid) {
            throw ApiError(500, "INTEGRITY_ERROR", "stored object hash mismatch for " + rev_hex_encode(oid));
        }
        return raw;
    }
    if (backend) {
        auto remote = backend->get_object(CloudObjectBackend::object_key(repo_id, oid));
        if (!remote) return std::nullopt;
        if (rev_canonical_object_id(*remote) != oid) {
            throw ApiError(500, "INTEGRITY_ERROR", "cloud object hash mismatch for " + rev_hex_encode(oid));
        }
        // Best-effort populate derived local cache.
        try {
            write_committed_object(repo_id, oid, *remote);
        } catch (...) {
        }
        return remote;
    }
    return std::nullopt;
}

std::optional<Bytes> RevSvcStore::read_inventory_node_bytes(const forkfs::String& repo_id,
                                                            const ObjectId& node_id,
                                                            const std::shared_ptr<CloudObjectBackend>& backend) const {
    auto raw = read_file_bytes(inventory_path(repo_id, node_id));
    if (raw) {
        if (rev_inventory_node_hash(*raw) != node_id) {
            throw ApiError(500, "INTEGRITY_ERROR", "stored inventory node hash mismatch for " + rev_hex_encode(node_id));
        }
        return raw;
    }
    if (backend) {
        auto remote = backend->get_object(CloudObjectBackend::inventory_key(repo_id, node_id));
        if (!remote) return std::nullopt;
        if (rev_inventory_node_hash(*remote) != node_id) {
            throw ApiError(500, "INTEGRITY_ERROR", "cloud inventory node hash mismatch for " + rev_hex_encode(node_id));
        }
        try {
            auto ip = inventory_path(repo_id, node_id);
            if (!std::filesystem::exists(ip)) atomic_write_bytes(ip, *remote);
        } catch (...) {
        }
        return remote;
    }
    return std::nullopt;
}

void RevSvcStore::write_committed_object(const forkfs::String& repo_id,
                                         const ObjectId& oid,
                                         const Bytes& payload) const {
    auto p = object_path(repo_id, oid);
    if (std::filesystem::exists(p)) return;
    atomic_write_bytes(p, payload);
}

std::optional<RevJson> RevSvcStore::read_json_file(const std::filesystem::path& p) const {
    auto raw = read_file_bytes(p);
    if (!raw) return std::nullopt;
    auto parsed = rev_parse_json_strict(bytes_to_str(*raw));
    if (!parsed.ok) {
        throw ApiError(500, "INTEGRITY_ERROR", "corrupt persisted JSON at " + p.filename().string());
    }
    return std::move(parsed.value);
}

void RevSvcStore::write_json_file(const std::filesystem::path& p, const RevJson& v) const {
    atomic_write_string(p, rev_serialize_json(v));
}

std::optional<StoredResponse> RevSvcStore::check_idempotency(const forkfs::String& repo_id,
                                                             const forkfs::String& principal_id,
                                                             const forkfs::String& scope_key,
                                                             const forkfs::String& idempotency_key,
                                                             const forkfs::String& request_hash) const {
    auto p = idempotency_path(repo_id, principal_id, scope_key, idempotency_key);
    auto j = read_json_file(p);
    if (!j || !j->is_object()) return std::nullopt;
    const auto& o = j->as_object();
    forkfs::String saved_hash = o.at("request_hash").as_string();
    if (saved_hash != request_hash) {
        throw ApiError(409, "IDEMPOTENCY_CONFLICT",
                       "Idempotency-Key reused with different request payload");
    }
    StoredResponse resp;
    resp.http_status = static_cast<int>(o.at("status").as_int());
    resp.content_type = o.at("content_type").as_string();
    resp.body = str_to_bytes(o.at("body").as_string());
    if (auto it = o.find("location"); it != o.end() && it->second.is_string()) {
        resp.extra_headers["Location"] = it->second.as_string();
    }
    return resp;
}

void RevSvcStore::save_idempotency(const forkfs::String& repo_id,
                                   const forkfs::String& principal_id,
                                   const forkfs::String& scope_key,
                                   const forkfs::String& idempotency_key,
                                   const forkfs::String& request_hash,
                                   const StoredResponse& resp) const {
    RevJson::Object o;
    o["scope_key"] = scope_key;
    o["request_hash"] = request_hash;
    o["status"] = static_cast<int64_t>(resp.http_status);
    o["content_type"] = resp.content_type;
    o["body"] = bytes_to_str(resp.body);
    if (auto it = resp.extra_headers.find("Location"); it != resp.extra_headers.end()) {
        o["location"] = it->second;
    }
    o["created_at"] = format_rfc3339_utc(now_utc_seconds());
    write_json_file(idempotency_path(repo_id, principal_id, scope_key, idempotency_key), RevJson(std::move(o)));
}

bool RevSvcStore::is_revision_verified(const forkfs::String& repo_id, const ObjectId& rev_id) const {
    return std::filesystem::exists(revision_path(repo_id, rev_id));
}

// ==================== Fail-closed Closure Validator ====================

ValidatedClosure RevSvcStore::validate_closure(
    const ObjectId& revision_id,
    const std::function<std::optional<Bytes>(const ObjectId&)>& lookup_object,
    const std::function<bool(const ObjectId&)>& is_parent_verified,
    std::optional<uint64_t> expected_object_count,
    std::optional<uint64_t> expected_payload_bytes) const {
    auto fetch_verified = [&](const ObjectId& oid, const char* role) -> Bytes {
        auto raw = lookup_object(oid);
        if (!raw) {
            throw ApiError(422, "INVALID_CLOSURE",
                           forkfs::String("missing ") + role + " object " + rev_hex_encode(oid));
        }
        if (raw->size() > cfg_.max_object_bytes) {
            throw ApiError(413, "PAYLOAD_TOO_LARGE",
                           forkfs::String(role) + " object exceeds max_object_bytes");
        }
        if (rev_canonical_object_id(*raw) != oid) {
            throw ApiError(422, "HASH_MISMATCH",
                           forkfs::String(role) + " object hash mismatch for " + rev_hex_encode(oid));
        }
        return std::move(*raw);
    };

    std::map<ObjectId, uint32_t> objects;
    std::set<forkfs::String> codecs;

    // 1. FFREV001 descriptor
    Bytes rev_bytes = fetch_verified(revision_id, "revision");
    auto desc = rev_decode_descriptor(rev_bytes);
    if (!desc || is_zero_id(desc->manifest_id)) {
        throw ApiError(422, "INVALID_CLOSURE", "invalid FFREV001 revision descriptor");
    }
    codecs.insert("FFREV001");
    objects[revision_id] = static_cast<uint32_t>(rev_bytes.size());

    if (!is_zero_id(desc->parent_revision_id) && !is_parent_verified(desc->parent_revision_id)) {
        throw ApiError(422, "INVALID_CLOSURE",
                       "parent revision not verified: " + rev_hex_encode(desc->parent_revision_id));
    }

    // 2. FFTREE01 manifest
    Bytes man_bytes = fetch_verified(desc->manifest_id, "manifest");
    if (man_bytes.size() != 40 || std::memcmp(man_bytes.data(), "FFTREE01", 8) != 0) {
        throw ApiError(422, "INVALID_CLOSURE", "invalid FFTREE01 manifest");
    }
    codecs.insert("FFTREE01");
    objects[desc->manifest_id] = static_cast<uint32_t>(man_bytes.size());

    ObjectId root_node{};
    std::memcpy(root_node.data(), man_bytes.data() + 8, 32);
    if (is_zero_id(root_node)) {
        throw ApiError(422, "INVALID_CLOSURE", "FFTREE01 has zero tree_root_id");
    }

    // 3. Iterative DFS over FFTRNO01 CoW treap validating BST order, treap priority, depth <= 256,
    //    and strict key-role classification (never by leaf magic!).
    struct Frame {
        ObjectId node_id;
        unsigned depth;
        std::optional<forkfs::String> min_key;
        std::optional<forkfs::String> max_key;
        std::optional<forkfs::String> parent_key;
    };

    std::vector<Frame> stack;
    stack.push_back(Frame{root_node, 1, std::nullopt, std::nullopt, std::nullopt});
    std::set<ObjectId> visited_nodes;
    forkfs::String root_inode_id;
    std::set<forkfs::String> seen_inodes;

    while (!stack.empty()) {
        Frame f = std::move(stack.back());
        stack.pop_back();

        if (f.depth > kRevMaxTreeDepth) {
            throw ApiError(422, "INVALID_CLOSURE", "FFTRNO01 metadata tree exceeds max depth 256");
        }
        if (!visited_nodes.insert(f.node_id).second) {
            throw ApiError(422, "INVALID_CLOSURE", "cycle or duplicate FFTRNO01 node in metadata tree");
        }

        Bytes nb = fetch_verified(f.node_id, "tree_node");
        if (nb.size() < 108 || std::memcmp(nb.data(), "FFTRNO01", 8) != 0) {
            throw ApiError(422, "INVALID_CLOSURE", "invalid FFTRNO01 header");
        }
        uint32_t key_len = load_le32(nb.data() + 8);
        if (key_len < 8 || key_len > 1024 || nb.size() != 108 + static_cast<size_t>(key_len)) {
            throw ApiError(422, "INVALID_CLOSURE", "invalid FFTRNO01 key length");
        }
        forkfs::String key(reinterpret_cast<const char*>(nb.data() + 108), key_len);
        if (!key.starts_with(kFsPrefix)) {
            throw ApiError(422, "INVALID_CLOSURE", "FFTRNO01 key missing \\0forkfs/ prefix");
        }
        if (f.min_key && !(key > *f.min_key)) {
            throw ApiError(422, "INVALID_CLOSURE", "FFTRNO01 violates strict BST lower bound");
        }
        if (f.max_key && !(key < *f.max_key)) {
            throw ApiError(422, "INVALID_CLOSURE", "FFTRNO01 violates strict BST upper bound");
        }
        if (f.parent_key && !treap_higher(*f.parent_key, key)) {
            throw ApiError(422, "INVALID_CLOSURE", "FFTRNO01 violates deterministic treap priority");
        }

        ObjectId value_id{};
        ObjectId left_id{};
        ObjectId right_id{};
        std::memcpy(value_id.data(), nb.data() + 12, 32);
        std::memcpy(left_id.data(), nb.data() + 44, 32);
        std::memcpy(right_id.data(), nb.data() + 76, 32);
        if (is_zero_id(value_id)) {
            throw ApiError(422, "INVALID_CLOSURE", "FFTRNO01 has zero value_id");
        }

        codecs.insert("FFTRNO01");
        objects[f.node_id] = static_cast<uint32_t>(nb.size());

        // Validate leaf strictly by parent tree key role!
        Bytes leaf = fetch_verified(value_id, "leaf");
        objects[value_id] = static_cast<uint32_t>(leaf.size());

        if (key == kRootKey) {
            forkfs::String rid(reinterpret_cast<const char*>(leaf.data()), leaf.size());
            if (!valid_inode_hex_id(rid)) {
                throw ApiError(422, "INVALID_CLOSURE", "invalid \\0forkfs/root inode id");
            }
            root_inode_id = std::move(rid);
        } else if (key.starts_with(kInodePrefix)) {
            forkfs::String iid = key.substr(kInodePrefix.size());
            if (!valid_inode_hex_id(iid)) {
                throw ApiError(422, "INVALID_CLOSURE", "invalid inode key suffix");
            }
            codecs.insert(validate_inode_record(leaf));
            seen_inodes.insert(std::move(iid));
        }
        // All other keys (content/, chunk/, entry/, xattr/, volume-name, allocated/) are opaque leaf bytes.

        if (!is_zero_id(right_id)) {
            stack.push_back(Frame{right_id, f.depth + 1, key, f.max_key, key});
        }
        if (!is_zero_id(left_id)) {
            stack.push_back(Frame{left_id, f.depth + 1, f.min_key, key, key});
        }
    }

    if (root_inode_id.empty()) {
        throw ApiError(422, "INVALID_CLOSURE", "metadata tree missing \\0forkfs/root");
    }
    if (!seen_inodes.contains(root_inode_id)) {
        throw ApiError(422, "INVALID_CLOSURE", "root inode record missing from metadata tree");
    }

    ValidatedClosure out;
    out.revision_id = revision_id;
    out.manifest_id = desc->manifest_id;
    out.parent_revision_id = desc->parent_revision_id;
    out.source_sequence = desc->source_sequence;
    out.object_count = objects.size();
    out.sorted_entries.reserve(objects.size());
    for (const auto& [oid, sz] : objects) {
        if (out.payload_bytes > std::numeric_limits<uint64_t>::max() - sz) {
            throw ApiError(422, "INVALID_CLOSURE", "payload_bytes overflow");
        }
        out.payload_bytes += sz;
        out.sorted_entries.push_back({oid, sz});
    }
    out.codecs_used.assign(codecs.begin(), codecs.end());

    if (expected_object_count && *expected_object_count != out.object_count) {
        throw ApiError(422, "INVALID_CLOSURE",
                       "expected_object_count mismatch: expected " + forkfs::to_string(*expected_object_count) +
                           ", actual " + forkfs::to_string(out.object_count));
    }
    if (expected_payload_bytes && *expected_payload_bytes != out.payload_bytes) {
        throw ApiError(422, "INVALID_CLOSURE",
                       "expected_payload_bytes mismatch: expected " + forkfs::to_string(*expected_payload_bytes) +
                           ", actual " + forkfs::to_string(out.payload_bytes));
    }
    return out;
}

// ==================== Scope & Ancestry Helpers ====================

std::shared_ptr<const RevSvcStore::SortedIdList> RevSvcStore::load_inventory_nodes(
    RepoState& st,
    const forkfs::String& repo_id,
    const ObjectId& rev_id,
    const std::shared_ptr<CloudObjectBackend>& backend) {
    {
        std::lock_guard lock(st.mu);
        if (auto it = st.inv_node_cache.find(rev_id); it != st.inv_node_cache.end()) {
            st.inv_node_lru.splice(st.inv_node_lru.begin(), st.inv_node_lru, it->second.lru_it);
            return it->second.ids;
        }
    }
    // Load and verify only inventory tree topology OFF st.mu (never decoding leaf object lists).
    auto meta = read_json_file(revision_path(repo_id, rev_id));
    if (!meta || !meta->is_object()) {
        throw ApiError(404, "NOT_FOUND", "revision not found: " + rev_hex_encode(rev_id));
    }
    auto root_opt = rev_hex_decode_32(meta->as_object().at("inventory_root").as_string());
    if (!root_opt) {
        throw ApiError(500, "INTEGRITY_ERROR", "corrupt inventory_root in revision metadata");
    }
    std::set<ObjectId> seen;
    std::vector<ObjectId> stack{*root_opt};
    while (!stack.empty()) {
        ObjectId nh = stack.back();
        stack.pop_back();
        if (!seen.insert(nh).second) continue;
        auto raw = read_inventory_node_bytes(repo_id, nh, backend);
        if (!raw) {
            throw ApiError(500, "INTEGRITY_ERROR", "missing inventory node " + rev_hex_encode(nh));
        }
        if (raw->size() < 26 || std::memcmp(raw->data(), "FFIN0001", 8) != 0) {
            throw ApiError(500, "INTEGRITY_ERROR", "corrupt inventory node header");
        }
        // Kind 0 = leaf (no child nodes to traverse); Kind 1 = branch (decode child hashes).
        if ((*raw)[8] == 0) {
            if (rev_inventory_node_hash(*raw) != nh) {
                throw ApiError(500, "INTEGRITY_ERROR", "inventory leaf node hash mismatch");
            }
        } else {
            auto ver = rev_decode_and_verify_inventory_node(*raw, nh);
            if (!ver.ok) {
                throw ApiError(500, "INTEGRITY_ERROR", "corrupt inventory node: " + ver.error);
            }
            for (const auto& ch : ver.node.child_hashes) stack.push_back(ch);
        }
    }
    auto nodes = std::make_shared<SortedIdList>(seen.begin(), seen.end());

    const size_t max_revs = cfg_.max_inv_node_cache_revisions;
    if (max_revs > 0) {
        std::lock_guard lock(st.mu);
        if (auto it = st.inv_node_cache.find(rev_id); it != st.inv_node_cache.end()) {
            st.inv_node_lru.splice(st.inv_node_lru.begin(), st.inv_node_lru, it->second.lru_it);
            return it->second.ids;
        }
        while (!st.inv_node_lru.empty() && st.inv_node_cache.size() >= max_revs) {
            ObjectId victim = st.inv_node_lru.back();
            st.inv_node_lru.pop_back();
            st.inv_node_cache.erase(victim);
        }
        st.inv_node_lru.push_front(rev_id);
        st.inv_node_cache.emplace(rev_id, IdListCacheEntry{nodes, st.inv_node_lru.begin(), nodes->size()});
    }
    return nodes;
}

std::shared_ptr<const RevSvcStore::SortedIdList> RevSvcStore::load_object_scope(
    RepoState& st,
    const forkfs::String& repo_id,
    const ObjectId& rev_id,
    const std::shared_ptr<CloudObjectBackend>& backend) {
    {
        std::lock_guard lock(st.mu);
        if (auto it = st.scope_cache.find(rev_id); it != st.scope_cache.end()) {
            st.scope_lru.splice(st.scope_lru.begin(), st.scope_lru, it->second.lru_it);
            return it->second.ids;
        }
    }
    // Load and verify full closure object IDs OFF st.mu so large inventories never block unrelated repo ops.
    auto meta = read_json_file(revision_path(repo_id, rev_id));
    if (!meta || !meta->is_object()) {
        throw ApiError(404, "NOT_FOUND", "revision not found: " + rev_hex_encode(rev_id));
    }
    auto root_opt = rev_hex_decode_32(meta->as_object().at("inventory_root").as_string());
    if (!root_opt) {
        throw ApiError(500, "INTEGRITY_ERROR", "corrupt inventory_root in revision metadata");
    }
    auto objs = std::make_shared<SortedIdList>();
    if (auto cit = meta->as_object().find("object_count");
        cit != meta->as_object().end() && cit->second.is_string()) {
        if (auto cnt = rev_parse_u64_string(cit->second.as_string()); cnt && *cnt <= 4 * 1024 * 1024) {
            objs->reserve(static_cast<size_t>(*cnt));
        }
    }
    std::set<ObjectId> seen_nodes;
    std::vector<ObjectId> stack{*root_opt};
    while (!stack.empty()) {
        ObjectId nh = stack.back();
        stack.pop_back();
        if (!seen_nodes.insert(nh).second) continue;
        auto raw = read_inventory_node_bytes(repo_id, nh, backend);
        if (!raw) {
            throw ApiError(500, "INTEGRITY_ERROR", "missing inventory node " + rev_hex_encode(nh));
        }
        auto ver = rev_decode_and_verify_inventory_node(*raw, nh);
        if (!ver.ok) {
            throw ApiError(500, "INTEGRITY_ERROR", "corrupt inventory node: " + ver.error);
        }
        if (ver.node.is_branch) {
            for (const auto& ch : ver.node.child_hashes) stack.push_back(ch);
        } else {
            for (const auto& e : ver.node.entries) objs->push_back(e.object_id);
        }
    }
    std::sort(objs->begin(), objs->end());
    objs->erase(std::unique(objs->begin(), objs->end()), objs->end());

    const size_t entry_count = objs->size();
    const size_t max_revs = cfg_.max_scope_cache_revisions;
    const size_t max_entries = cfg_.max_scope_cache_entries;
    constexpr size_t kMaxSingleOversizedEntries = 4 * 1024 * 1024;
    if (max_revs > 0 && max_entries > 0 && entry_count <= std::max(max_entries, kMaxSingleOversizedEntries)) {
        std::lock_guard lock(st.mu);
        if (auto it = st.scope_cache.find(rev_id); it != st.scope_cache.end()) {
            st.scope_lru.splice(st.scope_lru.begin(), st.scope_lru, it->second.lru_it);
            return it->second.ids;
        }
        while (!st.scope_lru.empty() &&
               (st.scope_cache.size() >= max_revs || st.scope_cache_entries + entry_count > max_entries)) {
            ObjectId victim = st.scope_lru.back();
            st.scope_lru.pop_back();
            auto vit = st.scope_cache.find(victim);
            if (vit != st.scope_cache.end()) {
                st.scope_cache_entries -= vit->second.entry_count;
                st.scope_cache.erase(vit);
            }
        }
        // Always retain at least the single active revision (evicting all others if oversized)
        // so streaming a >262k-object revision does not rebuild its object list on every batch-get.
        if (entry_count <= max_entries || st.scope_cache.empty()) {
            st.scope_lru.push_front(rev_id);
            st.scope_cache.emplace(rev_id, IdListCacheEntry{objs, st.scope_lru.begin(), entry_count});
            st.scope_cache_entries += entry_count;
        }
    }
    return objs;
}

bool RevSvcStore::is_ancestor(const forkfs::String& repo_id,
                              const ObjectId& ancestor_id,
                              const ObjectId& descendant_id) const {
    ObjectId cur = descendant_id;
    std::set<ObjectId> visited;
    constexpr size_t kMaxSteps = 100000;
    for (size_t i = 0; i < kMaxSteps && !is_zero_id(cur); ++i) {
        if (cur == ancestor_id) return true;
        if (!visited.insert(cur).second) return false;
        auto meta = read_json_file(revision_path(repo_id, cur));
        if (!meta || !meta->is_object()) return false;
        auto it = meta->as_object().find("parent_revision_id");
        if (it == meta->as_object().end() || it->second.is_null()) return false;
        auto p = rev_hex_decode_32(it->second.as_string());
        if (!p) return false;
        cur = *p;
    }
    return false;
}

// ==================== Capabilities & Refs ====================

RevJson RevSvcStore::get_capabilities(const forkfs::String& repo_id,
                                      const forkfs::String& principal_id,
                                      const std::vector<forkfs::String>& roles) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    RevJson::Object codecs;
    codecs["revisions"] = RevJson::Array{"FFREV001"};
    codecs["manifests"] = RevJson::Array{"FFTREE01"};
    codecs["tree_nodes"] = RevJson::Array{"FFTRNO01"};
    codecs["inodes"] = RevJson::Array{"FFINOD01", "FFINOD02", "FFINOD03", "FFINOD04", "FFINOD05"};
    codecs["packs"] = RevJson::Array{"FFPK0001"};
    codecs["inventory"] = RevJson::Array{"FFIN0001"};

    RevJson::Object limits;
    limits["max_object_bytes"] = forkfs::to_string(cfg_.max_object_bytes);
    limits["max_pack_records"] = forkfs::to_string(cfg_.max_pack_records);
    limits["max_pack_payload_bytes"] = forkfs::to_string(cfg_.max_pack_payload_bytes);
    limits["max_missing_query_ids"] = forkfs::to_string(cfg_.max_missing_query_ids);
    limits["max_pin_revisions"] = forkfs::to_string(cfg_.max_pin_revisions);
    limits["default_lease_seconds"] = forkfs::to_string(cfg_.default_lease_seconds);
    limits["max_lease_seconds"] = forkfs::to_string(cfg_.max_lease_seconds);
    limits["max_upload_lifetime_seconds"] = forkfs::to_string(cfg_.max_upload_lifetime_seconds);
    limits["idempotency_ttl_seconds"] = forkfs::to_string(cfg_.idempotency_ttl_seconds);

    RevJson::Object storage;
    storage["state"] = "ready";
    storage["mode"] = guard.read_only ? "read_only" : "read_write";
    storage["mount_generation"] = forkfs::to_string(guard.mount_generation);
    storage["server_incarnation"] = forkfs::to_string(guard.incarnation_epoch);

    RevJson::Array r_arr;
    for (const auto& r : roles) r_arr.emplace_back(r);
    RevJson::Object princ;
    princ["id"] = principal_id;
    princ["roles"] = RevJson(std::move(r_arr));

    RevJson::Object out;
    out["protocol"] = "forkfs.revision-service/1";
    out["repository_id"] = repo_id;
    out["profiles"] = RevJson::Array{"revision-closure/1"};
    out["codecs"] = RevJson(std::move(codecs));
    out["limits"] = RevJson(std::move(limits));
    out["durability_class"] = "service-committed";
    out["gc_mode"] = "dry-run-only";
    out["storage"] = RevJson(std::move(storage));
    out["principal"] = RevJson(std::move(princ));
    return RevJson(std::move(out));
}

RevJson RevSvcStore::list_refs(const forkfs::String& repo_id,
                               const forkfs::String& prefix,
                               const forkfs::String& cursor,
                               size_t limit) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    if (limit == 0 || limit > 1000) {
        throw ApiError(400, "INVALID_ARGUMENT", "limit must be in 1..1000");
    }
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    const int64_t now = now_utc_seconds();
    // Prune expired ref list views opportunistically.
    for (auto it = st->ref_views.begin(); it != st->ref_views.end(); ) {
        if (now >= it->second.expires_at) {
            it = st->ref_views.erase(it);
        } else {
            ++it;
        }
    }

    if (!cursor.empty()) {
        for (unsigned char c : cursor) {
            if (c < 0x21 || c > 0x7e) {
                throw ApiError(400, "INVALID_ARGUMENT", "invalid refs cursor");
            }
        }
        auto sep = cursor.rfind(':');
        if (sep == forkfs::String::npos || sep == 0 || sep + 1 >= cursor.size()) {
            throw ApiError(410, "REF_VIEW_EXPIRED", "ref pagination cursor expired or unrecognized");
        }
        forkfs::String view_id = cursor.substr(0, sep);
        auto offset_opt = rev_parse_u64_string(cursor.substr(sep + 1));
        if (!offset_opt) {
            throw ApiError(410, "REF_VIEW_EXPIRED", "ref pagination cursor expired or unrecognized");
        }
        auto vit = st->ref_views.find(view_id);
        if (vit == st->ref_views.end() || now >= vit->second.expires_at) {
            if (vit != st->ref_views.end()) st->ref_views.erase(vit);
            throw ApiError(410, "REF_VIEW_EXPIRED", "ref pagination view expired");
        }
        const auto& view = vit->second;
        if (view.prefix != prefix) {
            throw ApiError(400, "INVALID_ARGUMENT", "cursor does not match requested prefix");
        }
        if (*offset_opt > view.names.size()) {
            throw ApiError(400, "INVALID_ARGUMENT", "cursor offset out of range");
        }

        size_t i = static_cast<size_t>(*offset_opt);
        RevJson::Array arr;
        arr.reserve(limit);
        while (i < view.names.size() && arr.size() < limit) {
            if (auto j = read_json_file(ref_path(repo_id, view.names[i])); j && j->is_object()) {
                arr.push_back(std::move(*j));
            }
            ++i;
        }
        while (i < view.names.size()) {
            std::error_code ec;
            if (std::filesystem::exists(ref_path(repo_id, view.names[i]), ec)) break;
            ++i;
        }

        RevJson::Object out;
        out["repository_id"] = repo_id;
        out["refs"] = RevJson(std::move(arr));
        if (i < view.names.size()) {
            out["next_cursor"] = view_id + ":" + forkfs::to_string(i);
        } else {
            out["next_cursor"] = nullptr;
        }
        out["view_expires_at"] = format_rfc3339_utc(view.expires_at);
        return RevJson(std::move(out));
    }

    std::vector<std::pair<forkfs::String, RevJson>> matched;
    auto dir = repo_dir(repo_id) / "refs";
    std::error_code ec;
    if (std::filesystem::exists(dir, ec)) {
        for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
            if (!ent.is_regular_file()) continue;
            if (ent.path().extension() != ".json") continue;
            auto j = read_json_file(ent.path());
            if (!j || !j->is_object()) continue;
            const auto& name = j->as_object().at("name").as_string();
            if (!prefix.empty() && !name.starts_with(prefix)) continue;
            matched.emplace_back(name, std::move(*j));
        }
    }
    std::sort(matched.begin(), matched.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    size_t end = std::min(matched.size(), limit);
    RevJson::Array arr;
    arr.reserve(end);
    for (size_t i = 0; i < end; ++i) arr.push_back(std::move(matched[i].second));

    int64_t view_expires_at = now + cfg_.ref_view_ttl_seconds;
    RevJson::Object out;
    out["repository_id"] = repo_id;
    out["refs"] = RevJson(std::move(arr));
    if (end < matched.size()) {
        size_t max_views = std::max<size_t>(1, cfg_.max_ref_views_per_repo);
        while (st->ref_views.size() >= max_views) {
            auto oldest = st->ref_views.begin();
            for (auto it = st->ref_views.begin(); it != st->ref_views.end(); ++it) {
                if (it->second.seq < oldest->second.seq) oldest = it;
            }
            st->ref_views.erase(oldest);
        }
        RefListView view;
        view.prefix = prefix;
        view.expires_at = view_expires_at;
        view.seq = st->next_ref_view_seq++;
        view.names.reserve(matched.size());
        for (auto& kv : matched) view.names.push_back(std::move(kv.first));

        forkfs::String view_id = "rv_" + rev_random_hex(12);
        st->ref_views.emplace(view_id, std::move(view));
        out["next_cursor"] = view_id + ":" + forkfs::to_string(end);
    } else {
        out["next_cursor"] = nullptr;
    }
    out["view_expires_at"] = format_rfc3339_utc(view_expires_at);
    return RevJson(std::move(out));
}

RevJson RevSvcStore::get_ref(const forkfs::String& repo_id,
                             const forkfs::String& ref_name,
                             const forkfs::String& at_timestamp) {
    auto guard = enter_data_plane(false);
    if (cfg_.data_plane_delay_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.data_plane_delay_ms));
    }
    (void)parse_repo_id(repo_id);
    if (!is_valid_ref_name(ref_name)) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid ref name");
    }
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    if (at_timestamp.empty()) {
        auto j = read_json_file(ref_path(repo_id, ref_name));
        if (!j) throw ApiError(404, "NOT_FOUND", "ref not found: " + ref_name);
        return *j;
    }

    auto at_ts = parse_rfc3339_full(at_timestamp);
    if (!at_ts) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid RFC3339 UTC timestamp in 'at'");
    }

    auto lp = reflog_path(repo_id, ref_name);
    std::ifstream in(lp);
    if (!in) throw ApiError(404, "NOT_FOUND", "no reflog found for ref: " + ref_name);

    std::optional<RevJson::Object> best;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        auto parsed = rev_parse_json_strict(line);
        if (!parsed.ok || !parsed.value.is_object()) continue;
        const auto& eo = parsed.value.as_object();
        auto ts = parse_rfc3339_full(eo.at("timestamp").as_string());
        if (!ts) continue;
        if (*ts <= *at_ts) {
            best = eo;
        }
    }
    if (!best) {
        throw ApiError(404, "NOT_FOUND", "ref had no state at " + at_timestamp);
    }
    if (best->at("action").as_string() == "delete" || best->at("revision_id").is_null()) {
        throw ApiError(404, "NOT_FOUND", "ref was deleted at " + at_timestamp);
    }
    forkfs::String rev_hex = best->at("revision_id").as_string();
    auto rev_id = rev_hex_decode_32(rev_hex);
    if (!rev_id || !is_revision_verified(repo_id, *rev_id)) {
        throw ApiError(410, "REVISION_EXPIRED", "revision at requested timestamp is no longer available");
    }
    RevJson::Object out;
    out["name"] = ref_name;
    out["revision_id"] = rev_hex;
    out["manifest_id"] = best->at("manifest_id").as_string();
    out["generation"] = best->at("generation").as_string();
    out["updated_at"] = best->at("timestamp").as_string();
    out["publisher"] = best->at("publisher").as_string();
    out["durability"] = "service-committed";
    out["resolved_at"] = best->at("timestamp").as_string();
    out["as_of"] = at_timestamp;
    if (auto rit = best->find("receipt_id"); rit != best->end()) out["receipt_id"] = rit->second;
    return RevJson(std::move(out));
}

RevJson RevSvcStore::get_reflog(const forkfs::String& repo_id,
                                const forkfs::String& ref_name,
                                const forkfs::String& since_ts,
                                const forkfs::String& until_ts,
                                const forkfs::String& cursor,
                                size_t limit) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    if (!is_valid_ref_name(ref_name)) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid ref name");
    }
    if (limit == 0 || limit > 256) {
        throw ApiError(400, "INVALID_ARGUMENT", "limit must be in 1..256");
    }
    std::optional<ParsedTs> since_p;
    std::optional<ParsedTs> until_p;
    if (!since_ts.empty()) {
        since_p = parse_rfc3339_full(since_ts);
        if (!since_p) throw ApiError(400, "INVALID_ARGUMENT", "invalid 'since' timestamp");
    }
    if (!until_ts.empty()) {
        until_p = parse_rfc3339_full(until_ts);
        if (!until_p) throw ApiError(400, "INVALID_ARGUMENT", "invalid 'until' timestamp");
    }
    if (since_p && until_p && !(*since_p <= *until_p)) {
        throw ApiError(400, "INVALID_ARGUMENT", "'since' must be <= 'until'");
    }
    std::optional<uint64_t> cursor_idx;
    if (!cursor.empty()) {
        cursor_idx = rev_parse_u64_string(cursor);
        if (!cursor_idx) throw ApiError(400, "INVALID_ARGUMENT", "invalid reflog cursor");
    }

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    std::vector<RevJson::Object> entries;
    std::ifstream in(reflog_path(repo_id, ref_name));
    if (in) {
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            auto p = rev_parse_json_strict(line);
            if (p.ok && p.value.is_object()) entries.push_back(std::move(p.value.as_object()));
        }
    }

    // Reverse chronological iteration with stable append-only index cursor.
    size_t start_pos = entries.size();
    if (cursor_idx && *cursor_idx < entries.size()) {
        start_pos = static_cast<size_t>(*cursor_idx);
    }

    RevJson::Array items;
    std::optional<size_t> next_idx;
    for (size_t i = start_pos; i > 0; --i) {
        size_t idx = i - 1;
        auto e = entries[idx];
        auto ts = parse_rfc3339_full(e.at("timestamp").as_string());
        if (since_p && (!ts || !(*ts >= *since_p))) continue;
        if (until_p && (!ts || !(*ts <= *until_p))) continue;

        bool avail = false;
        if (auto rit = e.find("revision_id"); rit != e.end() && rit->second.is_string()) {
            if (auto h = rev_hex_decode_32(rit->second.as_string())) {
                avail = is_revision_verified(repo_id, *h);
            }
        }
        e["available"] = avail;
        if (items.size() < limit) {
            items.emplace_back(std::move(e));
        } else {
            next_idx = i;
            break;
        }
    }

    RevJson::Object out;
    out["ref"] = ref_name;
    out["items"] = RevJson(std::move(items));
    if (next_idx) out["next_cursor"] = forkfs::to_string(*next_idx);
    else out["next_cursor"] = nullptr;
    return RevJson(std::move(out));
}

StoredResponse RevSvcStore::cas_ref(const forkfs::String& repo_id,
                                    const forkfs::String& principal_id,
                                    const forkfs::String& ref_name,
                                    const forkfs::String& idempotency_key,
                                    const RevJson& body) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    if (!is_valid_ref_name(ref_name)) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid ref name");
    }
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "refs:cas");
    const auto& o = body.as_object();
    require_allowed_keys(o,
                         {"revision_id", "expected_generation", "expected_revision_id",
                          "writer_epoch", "allow_non_fast_forward"},
                         "refs:cas");

    forkfs::String rev_hex = req_str(o, "revision_id", "refs:cas");
    auto target_rev = rev_hex_decode_32(rev_hex);
    if (!target_rev) throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id");

    if (!o.contains("expected_generation")) {
        throw ApiError(400, "INVALID_ARGUMENT", "refs:cas requires expected_generation (u64 string or null)");
    }
    std::optional<uint64_t> expected_gen = opt_u64_str(o, "expected_generation", "refs:cas");

    std::optional<ObjectId> expected_rev_id;
    if (auto it = o.find("expected_revision_id"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) {
            throw ApiError(400, "INVALID_ARGUMENT", "expected_revision_id must be 64-hex string or null");
        }
        expected_rev_id = rev_hex_decode_32(it->second.as_string());
        if (!expected_rev_id) throw ApiError(400, "INVALID_ARGUMENT", "invalid expected_revision_id");
    }
    (void)opt_u64_str(o, "writer_epoch", "refs:cas");

    bool allow_non_ff = false;
    if (auto it = o.find("allow_non_fast_forward"); it != o.end()) {
        if (!it->second.is_bool()) {
            throw ApiError(400, "INVALID_ARGUMENT", "allow_non_fast_forward must be boolean");
        }
        allow_non_ff = it->second.as_bool();
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String scope_key = "POST:/refs/" + ref_name + ":cas";

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    // Resolve any pending WAL transaction left by an earlier apply failure before admitting
    // another CAS (fencing out new writes if recovery still fails).
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }

    if (auto replay = check_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash)) {
        return *replay;
    }

    auto rev_meta = read_json_file(revision_path(repo_id, *target_rev));
    if (!rev_meta || !rev_meta->is_object()) {
        throw ApiError(422, "REVISION_NOT_VERIFIED",
                       "target revision has not been committed/verified: " + rev_hex);
    }

    auto cur_ref = read_json_file(ref_path(repo_id, ref_name));
    std::optional<uint64_t> cur_gen;
    std::optional<ObjectId> cur_rev;
    if (cur_ref && cur_ref->is_object()) {
        cur_gen = rev_parse_u64_string(cur_ref->as_object().at("generation").as_string());
        cur_rev = rev_hex_decode_32(cur_ref->as_object().at("revision_id").as_string());
    }

    auto conflict_details = [&]() -> std::optional<RevJson> {
        if (!cur_ref) return std::nullopt;
        RevJson::Object d;
        d["current_ref"] = *cur_ref;
        return RevJson(std::move(d));
    };

    if (cur_gen != expected_gen) {
        throw ApiError(409, "REF_CONFLICT",
                       "ref '" + ref_name + "' generation mismatch", false, conflict_details());
    }
    if (expected_rev_id && (!cur_rev || *cur_rev != *expected_rev_id)) {
        throw ApiError(409, "REF_CONFLICT",
                       "ref '" + ref_name + "' expected_revision_id mismatch", false, conflict_details());
    }
    if (cur_rev && !allow_non_ff && !is_ancestor(repo_id, *cur_rev, *target_rev)) {
        throw ApiError(409, "NON_FAST_FORWARD",
                       "ref '" + ref_name + "' update is not a fast-forward", false, conflict_details());
    }

    uint64_t new_gen = cur_gen ? (*cur_gen + 1) : 1;
    forkfs::String now_iso = format_rfc3339_utc(now_utc_seconds());
    forkfs::String manifest_hex = rev_meta->as_object().at("manifest_id").as_string();
    forkfs::String inv_root_hex = rev_meta->as_object().at("inventory_root").as_string();
    forkfs::String receipt_id = "rcpt_" + rev_random_hex(12);

    RevJson::Object ref_obj;
    ref_obj["name"] = ref_name;
    ref_obj["revision_id"] = rev_hex;
    ref_obj["manifest_id"] = manifest_hex;
    ref_obj["generation"] = forkfs::to_string(new_gen);
    ref_obj["updated_at"] = now_iso;
    ref_obj["publisher"] = principal_id;
    ref_obj["durability"] = "service-committed";

    RevJson::Object rcpt_obj;
    rcpt_obj["receipt_id"] = receipt_id;
    rcpt_obj["request_id"] = idempotency_key;
    rcpt_obj["repository_id"] = repo_id;
    rcpt_obj["ref"] = ref_name;
    rcpt_obj["revision_id"] = rev_hex;
    rcpt_obj["manifest_id"] = manifest_hex;
    rcpt_obj["inventory_root"] = inv_root_hex;
    rcpt_obj["generation"] = forkfs::to_string(new_gen);
    rcpt_obj["durability"] = "service-committed";
    rcpt_obj["committed_at"] = now_iso;
    rcpt_obj["retention_expires_at"] = nullptr;

    RevJson::Object log_entry;
    log_entry["generation"] = forkfs::to_string(new_gen);
    log_entry["action"] = "cas";
    log_entry["revision_id"] = rev_hex;
    log_entry["manifest_id"] = manifest_hex;
    if (cur_rev) log_entry["previous_revision_id"] = rev_hex_encode(*cur_rev);
    else log_entry["previous_revision_id"] = nullptr;
    log_entry["publisher"] = principal_id;
    log_entry["timestamp"] = now_iso;
    log_entry["receipt_id"] = receipt_id;

    RevJson ref_j(std::move(ref_obj));
    RevJson rcpt_j(std::move(rcpt_obj));
    RevJson log_j(std::move(log_entry));

    RevJson::Object resp_obj;
    resp_obj["ref"] = ref_j;
    resp_obj["receipt"] = rcpt_j;
    forkfs::String resp_body_str = rev_serialize_json(RevJson(std::move(resp_obj)));

    // Commit CAS intent atomically to tx/ before applying ref, receipts, reflog, and idempotency;
    // startup recovery replays any surviving tx/ record idempotently on crash.
    RevJson::Object tx_obj;
    tx_obj["kind"] = "cas";
    tx_obj["ref_name"] = ref_name;
    tx_obj["principal_id"] = principal_id;
    tx_obj["scope_key"] = scope_key;
    tx_obj["idempotency_key"] = idempotency_key;
    tx_obj["request_hash"] = req_hash;
    tx_obj["receipt_id"] = receipt_id;
    tx_obj["ref"] = ref_j;
    tx_obj["receipt"] = rcpt_j;
    tx_obj["log_entry"] = log_j;

    tx_obj["response_body"] = resp_body_str;

    // Enforce active mount session + cloud fencing and persist authoritative control-plane
    // journal entry BEFORE mutating local refs so a fenced/detached stale request never advances
    // refs or cloud catalog. If local persistence fails after cloud commit, fail closed into Degraded.
    guard.assert_session_active();
    bool cloud_committed = false;
    if (guard.backend) {
        RevJson::Object jentry;
        jentry["kind"] = "cas";
        jentry["repository_id"] = repo_id;
        jentry["tx"] = RevJson(tx_obj);
        (void)cloud_append_journal_or_degrade(guard, RevJson(std::move(jentry)));
        cloud_committed = true;
    }

    try {
        auto tdir = tx_dir(repo_id);
        auto tfile = tdir / std::string_view(forkfs::to_string(new_gen) + "_" + receipt_id + ".json");
        write_json_file(tfile, RevJson(tx_obj));
        st->has_pending_tx = true;
        apply_cas_tx(repo_id, tx_obj);
        remove_tx_file_durable(tfile);
        st->has_pending_tx = false;
    } catch (const std::exception& e) {
        if (cloud_committed) {
            transition_to_degraded("local CAS persistence failed after authoritative cloud commit: " +
                                       forkfs::String(e.what()),
                                   /*fenced=*/false, /*corrupt=*/false);
        }
        throw;
    }

    StoredResponse resp;
    resp.http_status = 200;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(resp_body_str);
    return resp;
}

RevJson RevSvcStore::get_receipt_by_id(const forkfs::String& repo_id, const forkfs::String& receipt_id) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    if (receipt_id.empty() || receipt_id.size() > 128) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid receipt_id");
    }
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    auto j = read_json_file(receipt_id_path(repo_id, receipt_id));
    if (!j) throw ApiError(404, "NOT_FOUND", "receipt not found: " + receipt_id);
    return *j;
}

RevJson RevSvcStore::get_receipt_by_request(const forkfs::String& repo_id,
                                            const forkfs::String& principal_id,
                                            const forkfs::String& ref_name,
                                            const forkfs::String& request_id) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    if (!is_valid_ref_name(ref_name) || request_id.empty() || request_id.size() > 128) {
        throw ApiError(400, "INVALID_ARGUMENT", "receipt lookup requires valid ref and request_id");
    }
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    auto j = read_json_file(receipt_req_path(repo_id, principal_id, ref_name, request_id));
    if (!j) throw ApiError(404, "NOT_FOUND", "receipt not found for ref/request_id");
    return *j;
}

// ==================== Uploads ====================

StoredResponse RevSvcStore::create_upload(const forkfs::String& repo_id,
                                          const forkfs::String& principal_id,
                                          const forkfs::String& idempotency_key,
                                          const RevJson& body) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "POST uploads");
    const auto& o = body.as_object();
    require_allowed_keys(o,
                         {"revision_id", "expected_object_count", "expected_payload_bytes", "lease_seconds"},
                         "POST uploads");
    forkfs::String rev_hex = req_str(o, "revision_id", "POST uploads");
    auto rev_id = rev_hex_decode_32(rev_hex);
    if (!rev_id) throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id");
    (void)opt_u64_str(o, "expected_object_count", "POST uploads");
    (void)opt_u64_str(o, "expected_payload_bytes", "POST uploads");
    auto req_lease = opt_u64_str(o, "lease_seconds", "POST uploads");
    int64_t lease_s = cfg_.default_lease_seconds;
    if (req_lease) {
        if (*req_lease == 0 || *req_lease > static_cast<uint64_t>(cfg_.max_lease_seconds)) {
            throw ApiError(400, "INVALID_ARGUMENT", "lease_seconds out of allowed bounds");
        }
        lease_s = static_cast<int64_t>(*req_lease);
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String scope_key = "POST:/uploads";

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    // Resolve any pending WAL transaction left by an earlier apply failure before admitting
    // another CAS (fencing out new writes if recovery still fails).
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    sweep_terminal_upload_staging_locked(repo_id);

    if (auto replay = check_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash)) {
        return *replay;
    }

    int64_t now = now_utc_seconds();
    forkfs::String upload_id = "upl_e" + forkfs::to_string(guard.incarnation_epoch) + "_m" +
                               forkfs::to_string(guard.mount_generation) + "_" + instance_pin_tag_ + "_" +
                               rev_random_hex(12);
    bool already_verified = is_revision_verified(repo_id, *rev_id);

    RevJson::Object upl;
    upl["upload_id"] = upload_id;
    upl["repository_id"] = repo_id;
    upl["revision_id"] = rev_hex;
    upl["state"] = already_verified ? "committed" : "open";
    upl["received_objects"] = "0";
    upl["received_payload_bytes"] = "0";
    int64_t max_exp = now + cfg_.max_upload_lifetime_seconds;
    int64_t exp = std::min<int64_t>(now + lease_s, max_exp);
    upl["expires_at"] = format_rfc3339_utc(exp);
    upl["max_expires_at"] = format_rfc3339_utc(max_exp);
    if (already_verified) {
        if (auto meta = read_json_file(revision_path(repo_id, *rev_id))) {
            upl["revision"] = *meta;
        }
    }

    RevJson upl_j(std::move(upl));
    forkfs::String resp_body_str = rev_serialize_json(upl_j);
    forkfs::String location = "/v1/repositories/" + repo_id + "/uploads/" + upload_id;

    // Commit upload creation + idempotency replay record atomically via WAL tx/.
    RevJson::Object tx_obj;
    tx_obj["kind"] = "upload_create";
    tx_obj["upload_id"] = upload_id;
    tx_obj["principal_id"] = principal_id;
    tx_obj["scope_key"] = scope_key;
    tx_obj["idempotency_key"] = idempotency_key;
    tx_obj["request_hash"] = req_hash;
    tx_obj["create_stage_dir"] = !already_verified;
    tx_obj["location"] = location;
    tx_obj["upload"] = upl_j;
    tx_obj["response_body"] = resp_body_str;

    guard.assert_session_active();
    auto tdir = tx_dir(repo_id);
    auto tfile = tdir / std::string_view(upload_id + ".json");
    write_json_file(tfile, RevJson(tx_obj));
    st->has_pending_tx = true;
    apply_upload_create_tx(repo_id, tx_obj);
    remove_tx_file_durable(tfile);
    st->has_pending_tx = false;

    StoredResponse resp;
    resp.http_status = 201;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(resp_body_str);
    resp.extra_headers["Location"] = std::move(location);
    return resp;
}

RevJson RevSvcStore::get_upload(const forkfs::String& repo_id, const forkfs::String& upload_id) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto j = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!j || !j->is_object()) {
        if (is_expired_mount_upload(repo_id, upload_id) || is_prior_incarnation_upload(guard, upload_id)) {
            RevJson::Object exp_obj;
            exp_obj["upload_id"] = upload_id;
            exp_obj["repository_id"] = repo_id;
            exp_obj["state"] = "expired";
            return RevJson(std::move(exp_obj));
        }
        throw ApiError(404, "NOT_FOUND", "upload not found: " + upload_id);
    }
    auto o = j->as_object();
    if (o.at("state").as_string() == "open") {
        auto exp = parse_rfc3339_utc_seconds(o.at("expires_at").as_string());
        if (exp && now_utc_seconds() >= *exp) {
            o["state"] = "expired";
            RevJson updated(std::move(o));
            if (!guard.read_only) {
                write_json_file(upload_meta_path(repo_id, upload_id), updated);
                reclaim_upload_staging(repo_id, upload_id);
            }
            return updated;
        }
    }
    return *j;
}

RevJson RevSvcStore::renew_upload(const forkfs::String& repo_id,
                                  const forkfs::String& upload_id,
                                  const RevJson& body) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    require_json_object(body, "POST uploads/renew");
    const auto& bo = body.as_object();
    require_allowed_keys(bo, {"lease_seconds"}, "POST uploads/renew");
    uint64_t lease_s = req_u64_str(bo, "lease_seconds", "POST uploads/renew");
    if (lease_s == 0 || lease_s > static_cast<uint64_t>(cfg_.max_lease_seconds)) {
        throw ApiError(400, "INVALID_ARGUMENT", "lease_seconds out of bounds");
    }

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto j = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!j || !j->is_object()) {
        if (is_expired_mount_upload(repo_id, upload_id) || is_prior_incarnation_upload(guard, upload_id)) {
            throw ApiError(410, "UPLOAD_EXPIRED", "upload invalidated by storage remount or server incarnation change");
        }
        throw ApiError(404, "NOT_FOUND", "upload not found");
    }
    auto o = j->as_object();
    forkfs::String state = o.at("state").as_string();
    if (state == "expired") throw ApiError(410, "UPLOAD_EXPIRED", "upload lease expired");
    if (state != "open" && state != "verifying") {
        throw ApiError(409, "UPLOAD_CLOSED", "upload is already in terminal state: " + state);
    }
    int64_t now = now_utc_seconds();
    auto cur_exp = parse_rfc3339_utc_seconds(o.at("expires_at").as_string());
    if (cur_exp && now >= *cur_exp) {
        o["state"] = "expired";
        write_json_file(upload_meta_path(repo_id, upload_id), RevJson(o));
        reclaim_upload_staging(repo_id, upload_id);
        throw ApiError(410, "UPLOAD_EXPIRED", "upload lease expired");
    }
    auto max_exp = parse_rfc3339_utc_seconds(o.at("max_expires_at").as_string()).value_or(now + cfg_.max_upload_lifetime_seconds);
    int64_t requested_exp = std::min<int64_t>(now + static_cast<int64_t>(lease_s), max_exp);
    int64_t new_exp = cur_exp ? std::max<int64_t>(*cur_exp, requested_exp) : requested_exp;
    o["expires_at"] = format_rfc3339_utc(new_exp);
    RevJson updated(std::move(o));
    write_json_file(upload_meta_path(repo_id, upload_id), updated);
    return updated;
}

RevJson RevSvcStore::delete_upload(const forkfs::String& repo_id, const forkfs::String& upload_id) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto j = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!j || !j->is_object()) {
        if (is_expired_mount_upload(repo_id, upload_id) || is_prior_incarnation_upload(guard, upload_id)) {
            RevJson::Object exp_obj;
            exp_obj["upload_id"] = upload_id;
            exp_obj["repository_id"] = repo_id;
            exp_obj["state"] = "expired";
            return RevJson(std::move(exp_obj));
        }
        throw ApiError(404, "NOT_FOUND", "upload not found");
    }
    auto o = j->as_object();
    forkfs::String state = o.at("state").as_string();
    if (state == "open" || state == "verifying") {
        o["state"] = "cancelled";
        RevJson updated(std::move(o));
        write_json_file(upload_meta_path(repo_id, upload_id), updated);
        reclaim_upload_staging(repo_id, upload_id);
        return updated;
    }
    // Terminal states (including committed) are immutable and returned idempotently;
    // still reclaim any lingering staging directory defensively.
    reclaim_upload_staging(repo_id, upload_id);
    return *j;
}

RevJson RevSvcStore::query_missing_objects(const forkfs::String& repo_id,
                                           const forkfs::String& upload_id,
                                           const RevJson& body) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    require_json_object(body, "objects:missing");
    const auto& bo = body.as_object();
    require_allowed_keys(bo, {"object_ids"}, "objects:missing");
    auto it = bo.find("object_ids");
    if (it == bo.end() || !it->second.is_array()) {
        throw ApiError(400, "INVALID_ARGUMENT", "objects:missing requires object_ids array");
    }
    const auto& ids = it->second.as_array();
    if (ids.empty() || ids.size() > cfg_.max_missing_query_ids) {
        throw ApiError(400, "INVALID_ARGUMENT", "object_ids count out of bounds");
    }
    std::vector<ObjectId> parsed_ids;
    parsed_ids.reserve(ids.size());
    for (size_t i = 0; i < ids.size(); ++i) {
        if (!ids[i].is_string()) throw ApiError(400, "INVALID_ARGUMENT", "object_id must be string");
        auto h = rev_hex_decode_32(ids[i].as_string());
        if (!h) throw ApiError(400, "INVALID_ARGUMENT", "invalid 64-hex object_id");
        if (i > 0 && !(parsed_ids.back() < *h)) {
            throw ApiError(400, "INVALID_ARGUMENT", "object_ids must be strictly ascending and distinct");
        }
        parsed_ids.push_back(*h);
    }

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto uj = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!uj || !uj->is_object()) {
        if (is_expired_mount_upload(repo_id, upload_id) || is_prior_incarnation_upload(guard, upload_id)) {
            throw ApiError(410, "UPLOAD_EXPIRED", "upload invalidated by storage remount or server incarnation change");
        }
        throw ApiError(404, "NOT_FOUND", "upload not found");
    }
    const auto& uo = uj->as_object();
    forkfs::String state = uo.at("state").as_string();
    if (state == "expired") throw ApiError(410, "UPLOAD_EXPIRED", "upload expired");
    if (state != "open") throw ApiError(409, "UPLOAD_CLOSED", "upload is not open");
    auto exp = parse_rfc3339_utc_seconds(uo.at("expires_at").as_string());
    if (exp && now_utc_seconds() >= *exp) {
        auto copy = uo;
        copy["state"] = "expired";
        write_json_file(upload_meta_path(repo_id, upload_id), RevJson(std::move(copy)));
        reclaim_upload_staging(repo_id, upload_id);
        throw ApiError(410, "UPLOAD_EXPIRED", "upload expired");
    }

    auto stage_dir = upload_stage_dir(repo_id, upload_id);
    RevJson::Array missing;
    uint64_t already = 0;
    for (const auto& oid : parsed_ids) {
        forkfs::String h = rev_hex_encode(oid);
        if (std::filesystem::exists(object_path(repo_id, oid)) ||
            (guard.backend && guard.backend->exists(CloudObjectBackend::object_key(repo_id, oid))) ||
            std::filesystem::exists(stage_dir / std::string_view(h))) {
            ++already;
        } else {
            missing.emplace_back(std::move(h));
        }
    }

    RevJson::Object out;
    out["upload_id"] = upload_id;
    out["missing_object_ids"] = RevJson(std::move(missing));
    out["already_present_count"] = forkfs::to_string(already);
    return RevJson(std::move(out));
}

StoredResponse RevSvcStore::upload_pack(const forkfs::String& repo_id,
                                        const forkfs::String& principal_id,
                                        const forkfs::String& upload_id,
                                        const forkfs::String& idempotency_key,
                                        const Bytes& pack_bytes) {
    auto guard = enter_data_plane(true);
    RepoIdBytes repo_bytes = parse_repo_id(repo_id);
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(pack_bytes));
    forkfs::String scope_key = "POST:/uploads/" + upload_id + "/packs";

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    // Resolve any pending WAL transaction left by an earlier apply failure before admitting
    // another CAS (fencing out new writes if recovery still fails).
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }

    if (auto replay = check_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash)) {
        return *replay;
    }

    auto uj = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!uj || !uj->is_object()) {
        if (is_expired_mount_upload(repo_id, upload_id) || is_prior_incarnation_upload(guard, upload_id)) {
            throw ApiError(410, "UPLOAD_EXPIRED", "upload invalidated by storage remount or server incarnation change");
        }
        throw ApiError(404, "NOT_FOUND", "upload not found");
    }
    auto uo = uj->as_object();
    forkfs::String state = uo.at("state").as_string();
    if (state == "expired") throw ApiError(410, "UPLOAD_EXPIRED", "upload expired");
    if (state != "open") throw ApiError(409, "UPLOAD_CLOSED", "upload is not open");
    auto exp = parse_rfc3339_utc_seconds(uo.at("expires_at").as_string());
    if (exp && now_utc_seconds() >= *exp) {
        uo["state"] = "expired";
        write_json_file(upload_meta_path(repo_id, upload_id), RevJson(std::move(uo)));
        reclaim_upload_staging(repo_id, upload_id);
        throw ApiError(410, "UPLOAD_EXPIRED", "upload expired");
    }

    ObjectId ctx = rev_pack_context_hash(repo_bytes, "upload", upload_id);
    auto dec = rev_decode_and_verify_pack(pack_bytes, ctx, cfg_.max_object_bytes,
                                          cfg_.max_pack_records, cfg_.max_pack_payload_bytes);
    if (!dec.ok) {
        if (dec.error.find("exceeds max") != forkfs::String::npos) {
            throw ApiError(413, "PAYLOAD_TOO_LARGE", dec.error);
        }
        throw ApiError(422, "HASH_MISMATCH", dec.error);
    }

    auto stage_dir = upload_stage_dir(repo_id, upload_id);
    std::filesystem::create_directories(stage_dir);

    uint64_t accepted = 0;
    uint64_t dedup = 0;
    uint64_t accepted_bytes = 0;
    for (const auto& rec : dec.records) {
        forkfs::String h = rev_hex_encode(rec.object_id);
        auto sp = stage_dir / std::string_view(h);
        if (std::filesystem::exists(object_path(repo_id, rec.object_id)) || std::filesystem::exists(sp)) {
            ++dedup;
        } else {
            atomic_write_bytes(sp, rec.payload);
            ++accepted;
            accepted_bytes += rec.payload.size();
        }
    }

    uint64_t prev_objs = rev_parse_u64_string(uo.at("received_objects").as_string()).value_or(0);
    uint64_t prev_bytes = rev_parse_u64_string(uo.at("received_payload_bytes").as_string()).value_or(0);
    uint64_t tot_objs = prev_objs + accepted;
    uint64_t tot_bytes = prev_bytes + accepted_bytes;
    uo["received_objects"] = forkfs::to_string(tot_objs);
    uo["received_payload_bytes"] = forkfs::to_string(tot_bytes);
    write_json_file(upload_meta_path(repo_id, upload_id), RevJson(std::move(uo)));

    RevJson::Object out;
    out["upload_id"] = upload_id;
    out["accepted_objects"] = forkfs::to_string(accepted);
    out["deduplicated_objects"] = forkfs::to_string(dedup);
    out["accepted_payload_bytes"] = forkfs::to_string(accepted_bytes);
    out["total_received_objects"] = forkfs::to_string(tot_objs);
    out["total_received_payload_bytes"] = forkfs::to_string(tot_bytes);

    StoredResponse resp;
    resp.http_status = 200;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(rev_serialize_json(RevJson(std::move(out))));
    save_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash, resp);
    return resp;
}

StoredResponse RevSvcStore::commit_upload(const forkfs::String& repo_id,
                                          const forkfs::String& principal_id,
                                          const forkfs::String& upload_id,
                                          const forkfs::String& idempotency_key,
                                          const RevJson& body) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "upload:commit");
    const auto& bo = body.as_object();
    require_allowed_keys(bo, {"expected_object_count", "expected_payload_bytes"}, "upload:commit");
    auto exp_count = opt_u64_str(bo, "expected_object_count", "upload:commit");
    auto exp_bytes = opt_u64_str(bo, "expected_payload_bytes", "upload:commit");

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String scope_key = "POST:/uploads/" + upload_id + ":commit";

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    // Resolve any pending WAL transaction left by an earlier apply failure before admitting
    // another CAS (fencing out new writes if recovery still fails).
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }

    if (auto replay = check_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash)) {
        return *replay;
    }

    auto uj = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!uj || !uj->is_object()) {
        if (is_expired_mount_upload(repo_id, upload_id) || is_prior_incarnation_upload(guard, upload_id)) {
            throw ApiError(410, "UPLOAD_EXPIRED", "upload invalidated by storage remount or server incarnation change");
        }
        throw ApiError(404, "NOT_FOUND", "upload not found");
    }
    auto uo = uj->as_object();
    forkfs::String state = uo.at("state").as_string();
    forkfs::String rev_hex = uo.at("revision_id").as_string();
    auto rev_id = rev_hex_decode_32(rev_hex);
    if (!rev_id) throw ApiError(500, "INTEGRITY_ERROR", "corrupt upload revision_id");

    if (state == "committed") {
        auto meta = read_json_file(revision_path(repo_id, *rev_id));
        if (!meta || !meta->is_object()) {
            throw ApiError(500, "INTEGRITY_ERROR", "verified revision metadata missing for committed upload");
        }
        const auto& mo = meta->as_object();
        if (exp_count) {
            auto actual_count = mo.contains("object_count") && mo.at("object_count").is_string()
                                    ? rev_parse_u64_string(mo.at("object_count").as_string())
                                    : std::nullopt;
            if (!actual_count || *actual_count != *exp_count) {
                throw ApiError(422, "INVALID_CLOSURE", "expected_object_count mismatch on committed upload");
            }
        }
        if (exp_bytes) {
            auto actual_bytes = mo.contains("payload_bytes") && mo.at("payload_bytes").is_string()
                                    ? rev_parse_u64_string(mo.at("payload_bytes").as_string())
                                    : std::nullopt;
            if (!actual_bytes || *actual_bytes != *exp_bytes) {
                throw ApiError(422, "INVALID_CLOSURE", "expected_payload_bytes mismatch on committed upload");
            }
        }
        RevJson::Object out;
        out["upload_id"] = upload_id;
        out["revision_id"] = rev_hex;
        out["state"] = "committed";
        out["revision"] = *meta;
        StoredResponse resp;
        resp.http_status = 200;
        resp.body = str_to_bytes(rev_serialize_json(RevJson(std::move(out))));
        save_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash, resp);
        return resp;
    }
    if (state == "expired") throw ApiError(410, "UPLOAD_EXPIRED", "upload expired");
    if (state != "open") throw ApiError(409, "UPLOAD_CLOSED", "upload is not open: " + state);
    auto exp = parse_rfc3339_utc_seconds(uo.at("expires_at").as_string());
    if (exp && now_utc_seconds() >= *exp) {
        uo["state"] = "expired";
        write_json_file(upload_meta_path(repo_id, upload_id), RevJson(std::move(uo)));
        reclaim_upload_staging(repo_id, upload_id);
        throw ApiError(410, "UPLOAD_EXPIRED", "upload expired");
    }

    auto stage_dir = upload_stage_dir(repo_id, upload_id);
    auto lookup = [&](const ObjectId& oid) -> std::optional<Bytes> {
        auto sp = stage_dir / std::string_view(rev_hex_encode(oid));
        if (auto staged = read_file_bytes(sp)) return staged;
        return read_committed_object(repo_id, oid, guard.backend);
    };
    auto parent_ok = [&](const ObjectId& parent_id) -> bool {
        return is_revision_verified(repo_id, parent_id);
    };

    ValidatedClosure closure;
    try {
        closure = validate_closure(*rev_id, lookup, parent_ok, exp_count, exp_bytes);
    } catch (const ApiError& e) {
        if (e.retryable || e.http_status >= 500) {
            // Transient/server backend failure (e.g. 503 SERVICE_UNAVAILABLE reading a cloud-only
            // reused object): do NOT mark the upload failed, do NOT delete staging, and do NOT
            // poison the commit idempotency record so the client can safely retry.
            throw;
        }
        uo["state"] = "failed";
        RevJson::Object err_o;
        err_o["code"] = e.code;
        err_o["message"] = forkfs::String(e.what());
        uo["error"] = RevJson(std::move(err_o));
        write_json_file(upload_meta_path(repo_id, upload_id), RevJson(std::move(uo)));
        reclaim_upload_staging(repo_id, upload_id);

        // Persist the terminal failure response for idempotent replay (§1.3) so retrying with the
        // same Idempotency-Key returns the original status & diagnosis instead of 409 UPLOAD_CLOSED.
        RevJson::Object body_err;
        body_err["code"] = e.code;
        body_err["message"] = forkfs::String(e.what());
        body_err["retryable"] = e.retryable;
        if (e.details) body_err["details"] = *e.details;
        RevJson::Object envelope;
        envelope["error"] = RevJson(std::move(body_err));

        StoredResponse err_resp;
        err_resp.http_status = e.http_status;
        err_resp.content_type = "application/json";
        err_resp.body = str_to_bytes(rev_serialize_json(RevJson(std::move(envelope))));
        if (e.retry_after_seconds > 0) {
            err_resp.extra_headers["Retry-After"] = forkfs::to_string(e.retry_after_seconds);
        }
        save_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash, err_resp);
        return err_resp;
    }

    // Check fencing before writing committed objects to cloud backend.
    if (guard.backend) {
        verify_cloud_fencing_or_degrade(guard);
    }

    // Persist all staged objects in the validated closure to cloud (if attached) and local object store atomically.
    for (const auto& entry : closure.sorted_entries) {
        if (!std::filesystem::exists(object_path(repo_id, entry.object_id))) {
            auto sp = stage_dir / std::string_view(rev_hex_encode(entry.object_id));
            if (auto raw = read_file_bytes(sp)) {
                if (guard.backend) {
                    guard.backend->put_object_if_absent(CloudObjectBackend::object_key(repo_id, entry.object_id), *raw);
                }
                write_committed_object(repo_id, entry.object_id, *raw);
            } else if (!guard.backend || !guard.backend->exists(CloudObjectBackend::object_key(repo_id, entry.object_id))) {
                throw ApiError(500, "INTEGRITY_ERROR", "staged object vanished during commit");
            }
        } else if (guard.backend) {
            auto key = CloudObjectBackend::object_key(repo_id, entry.object_id);
            if (!guard.backend->exists(key)) {
                auto raw = read_committed_object(repo_id, entry.object_id, nullptr);
                if (raw) guard.backend->put_object_if_absent(key, *raw);
            }
        }
    }

    // Build and persist deterministic FFIN0001 Merkle inventory tree.
    RevBuiltInventoryTree inv = rev_build_inventory_tree(closure.sorted_entries, cfg_.inventory_leaf_limit);
    std::set<ObjectId> inv_node_hashes;
    for (const auto& [nh, nbytes] : inv.nodes) {
        if (guard.backend) {
            guard.backend->put_object_if_absent(CloudObjectBackend::inventory_key(repo_id, nh), nbytes);
        }
        auto ip = inventory_path(repo_id, nh);
        if (!std::filesystem::exists(ip)) atomic_write_bytes(ip, nbytes);
        inv_node_hashes.insert(nh);
    }

    forkfs::String now_iso = format_rfc3339_utc(now_utc_seconds());
    RevJson::Array codecs_arr;
    for (const auto& c : closure.codecs_used) codecs_arr.emplace_back(c);

    RevJson::Object meta;
    meta["repository_id"] = repo_id;
    meta["revision_id"] = rev_hex;
    meta["manifest_id"] = rev_hex_encode(closure.manifest_id);
    if (is_zero_id(closure.parent_revision_id)) {
        meta["parent_revision_id"] = nullptr;
    } else {
        meta["parent_revision_id"] = rev_hex_encode(closure.parent_revision_id);
    }
    meta["source_sequence"] = forkfs::to_string(closure.source_sequence);
    meta["inventory_root"] = rev_hex_encode(inv.root_hash);
    meta["object_count"] = forkfs::to_string(closure.object_count);
    meta["payload_bytes"] = forkfs::to_string(closure.payload_bytes);
    meta["codecs_used"] = RevJson(std::move(codecs_arr));
    meta["verified_at"] = now_iso;

    RevJson meta_j(std::move(meta));
    RevJson::Object out;
    out["upload_id"] = upload_id;
    out["revision_id"] = rev_hex;
    out["state"] = "committed";
    out["revision"] = meta_j;
    forkfs::String resp_body_str = rev_serialize_json(RevJson(std::move(out)));

    // Persist verified revision metadata & journal entry to cloud under fencing BEFORE exposing locally.
    guard.assert_session_active();
    bool cloud_committed = false;
    if (guard.backend) {
        forkfs::String meta_str = rev_serialize_json(meta_j);
        guard.backend->put_object(CloudObjectBackend::revision_key(repo_id, *rev_id), str_to_bytes(meta_str));
        RevJson::Object jentry;
        jentry["kind"] = "revision_commit";
        jentry["repository_id"] = repo_id;
        jentry["revision_id"] = rev_hex;
        jentry["revision"] = meta_j;
        jentry["principal_id"] = principal_id;
        jentry["scope_key"] = scope_key;
        jentry["idempotency_key"] = idempotency_key;
        jentry["request_hash"] = req_hash;
        jentry["response_body"] = resp_body_str;
        (void)cloud_append_journal_or_degrade(guard, RevJson(std::move(jentry)));
        cloud_committed = true;
    }

    StoredResponse resp;
    try {
        write_json_file(revision_path(repo_id, *rev_id), meta_j);

        // Scope caches are populated lazily on read under bounded LRU limits rather than retaining
        // every published revision's closure permanently in memory.

        uo["state"] = "committed";
        uo["revision"] = std::move(meta_j);
        write_json_file(upload_meta_path(repo_id, upload_id), RevJson(std::move(uo)));
        std::error_code ec;
        std::filesystem::remove_all(stage_dir, ec);

        resp.http_status = 200;
        resp.content_type = "application/json";
        resp.body = str_to_bytes(resp_body_str);
        save_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash, resp);
    } catch (const std::exception& e) {
        if (cloud_committed) {
            transition_to_degraded("local commit persistence failed after authoritative cloud commit: " +
                                       forkfs::String(e.what()),
                                   /*fenced=*/false, /*corrupt=*/false);
        }
        throw;
    }
    return resp;
}

// ==================== Revisions, Ancestry, Inventory, Batch-Get ====================

RevJson RevSvcStore::get_revision_meta(const forkfs::String& repo_id, const forkfs::String& rev_hex) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    auto rev_id = rev_hex_decode_32(rev_hex);
    if (!rev_id) throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id");
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    auto j = read_json_file(revision_path(repo_id, *rev_id));
    if (!j) throw ApiError(404, "NOT_FOUND", "revision not found: " + rev_hex);
    return *j;
}

RevJson RevSvcStore::get_revision_ancestry(const forkfs::String& repo_id,
                                           const forkfs::String& rev_hex,
                                           const forkfs::String& cursor,
                                           size_t limit) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    auto tip = rev_hex_decode_32(rev_hex);
    if (!tip) throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id");
    if (limit == 0 || limit > 1000) {
        throw ApiError(400, "INVALID_ARGUMENT", "limit must be in 1..1000");
    }
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    ObjectId cur = *tip;
    if (!cursor.empty()) {
        auto c = rev_hex_decode_32(cursor);
        if (!c) throw ApiError(400, "INVALID_ARGUMENT", "invalid ancestry cursor");
        // Verify cursor belongs to tip's ancestry so it cannot probe arbitrary revisions.
        if (!is_ancestor(repo_id, *c, *tip)) {
            throw ApiError(400, "INVALID_ARGUMENT", "ancestry cursor not in revision lineage");
        }
        cur = *c;
    }

    RevJson::Array items;
    std::set<ObjectId> visited;
    std::optional<ObjectId> next_cur;
    while (!is_zero_id(cur)) {
        if (!visited.insert(cur).second) break;
        auto meta = read_json_file(revision_path(repo_id, cur));
        if (!meta || !meta->is_object()) {
            if (items.empty() && cursor.empty()) {
                throw ApiError(404, "NOT_FOUND", "revision not found: " + rev_hex);
            }
            break;
        }
        ObjectId parent{};
        if (auto it = meta->as_object().find("parent_revision_id");
            it != meta->as_object().end() && it->second.is_string()) {
            if (auto p = rev_hex_decode_32(it->second.as_string())) parent = *p;
        }
        items.push_back(std::move(*meta));
        if (items.size() >= limit) {
            if (!is_zero_id(parent) && is_revision_verified(repo_id, parent)) next_cur = parent;
            break;
        }
        cur = parent;
    }

    RevJson::Object out;
    out["items"] = RevJson(std::move(items));
    if (next_cur) out["next_cursor"] = rev_hex_encode(*next_cur);
    else out["next_cursor"] = nullptr;
    return RevJson(std::move(out));
}

Bytes RevSvcStore::get_inventory_node(const forkfs::String& repo_id,
                                      const forkfs::String& rev_hex,
                                      const forkfs::String& node_hex) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    auto rev_id = rev_hex_decode_32(rev_hex);
    auto node_id = rev_hex_decode_32(node_hex);
    if (!rev_id || !node_id) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id or node_hash");
    }
    auto st = repo_state(repo_id);
    auto inv_nodes = load_inventory_nodes(*st, repo_id, *rev_id, guard.backend);
    if (!std::binary_search(inv_nodes->begin(), inv_nodes->end(), *node_id)) {
        throw ApiError(403, "OBJECT_NOT_IN_SCOPE",
                       "inventory node does not belong to revision " + rev_hex);
    }
    auto raw = read_inventory_node_bytes(repo_id, *node_id, guard.backend);
    if (!raw) throw ApiError(500, "INTEGRITY_ERROR", "inventory node missing on disk");
    return *raw;
}

Bytes RevSvcStore::batch_get_objects(const forkfs::String& repo_id, const RevJson& body) {
    auto guard = enter_data_plane(false);
    RepoIdBytes repo_bytes = parse_repo_id(repo_id);
    require_json_object(body, "objects:batch-get");
    const auto& bo = body.as_object();
    require_allowed_keys(bo, {"scope", "object_ids"}, "objects:batch-get");

    auto sit = bo.find("scope");
    if (sit == bo.end() || !sit->second.is_object()) {
        throw ApiError(400, "INVALID_ARGUMENT", "objects:batch-get requires scope object");
    }
    const auto& so = sit->second.as_object();
    require_allowed_keys(so, {"pin_id", "revision_id"}, "objects:batch-get scope");
    bool has_pin = so.contains("pin_id") && !so.at("pin_id").is_null();
    bool has_rev = so.contains("revision_id") && !so.at("revision_id").is_null();
    if (has_pin == has_rev) {
        throw ApiError(400, "INVALID_ARGUMENT", "scope must specify exactly one of pin_id or revision_id");
    }

    auto oit = bo.find("object_ids");
    if (oit == bo.end() || !oit->second.is_array()) {
        throw ApiError(400, "INVALID_ARGUMENT", "objects:batch-get requires object_ids array");
    }
    const auto& ids_arr = oit->second.as_array();
    if (ids_arr.empty() || ids_arr.size() > cfg_.max_pack_records) {
        throw ApiError(400, "INVALID_ARGUMENT", "object_ids count out of bounds");
    }
    std::vector<ObjectId> req_ids;
    req_ids.reserve(ids_arr.size());
    for (size_t i = 0; i < ids_arr.size(); ++i) {
        if (!ids_arr[i].is_string()) throw ApiError(400, "INVALID_ARGUMENT", "object_id must be string");
        auto h = rev_hex_decode_32(ids_arr[i].as_string());
        if (!h) throw ApiError(400, "INVALID_ARGUMENT", "invalid 64-hex object_id");
        if (i > 0 && !(req_ids.back() < *h)) {
            throw ApiError(400, "INVALID_ARGUMENT", "object_ids must be strictly ascending and distinct");
        }
        req_ids.push_back(*h);
    }

    auto st = repo_state(repo_id);

    forkfs::String scope_kind;
    forkfs::String scope_id;
    std::vector<ObjectId> scope_revs;
    if (has_pin) {
        if (!so.at("pin_id").is_string()) throw ApiError(400, "INVALID_ARGUMENT", "invalid pin_id");
        scope_kind = "pin";
        scope_id = so.at("pin_id").as_string();
        std::lock_guard lock(st->mu);
        if (is_expired_mount_pin(repo_id, scope_id)) {
            throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount");
        }
        auto pj = read_json_file(pin_path(repo_id, scope_id));
        if (!pj || !pj->is_object()) {
            if (is_prior_incarnation_pin(guard, scope_id)) {
                throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount or server incarnation change");
            }
            throw ApiError(404, "NOT_FOUND", "pin not found: " + scope_id);
        }
        auto po = pj->as_object();
        if (auto mgit = po.find("mount_generation"); mgit != po.end() && mgit->second.is_string()) {
            auto pm = rev_parse_u64_string(mgit->second.as_string());
            if (pm && *pm != guard.mount_generation) {
                throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount");
            }
        }
        forkfs::String pstate = po.at("state").as_string();
        if (pstate == "expired" || pstate == "released") {
            throw ApiError(410, "PIN_EXPIRED", "pin is no longer active");
        }
        auto exp = parse_rfc3339_utc_seconds(po.at("expires_at").as_string());
        if (exp && now_utc_seconds() >= *exp) {
            po["state"] = "expired";
            if (!guard.read_only) write_json_file(pin_path(repo_id, scope_id), RevJson(std::move(po)));
            throw ApiError(410, "PIN_EXPIRED", "pin has expired");
        }
        for (const auto& rv : po.at("revision_ids").as_array()) {
            auto h = rev_hex_decode_32(rv.as_string());
            if (h) scope_revs.push_back(*h);
        }
    } else {
        if (!so.at("revision_id").is_string()) throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id");
        scope_kind = "revision";
        scope_id = so.at("revision_id").as_string();
        auto h = rev_hex_decode_32(scope_id);
        if (!h) throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id");
        scope_revs.push_back(*h);
    }

    std::vector<std::shared_ptr<const SortedIdList>> scopes;
    scopes.reserve(scope_revs.size());
    for (const auto& r : scope_revs) {
        scopes.push_back(load_object_scope(*st, repo_id, r, guard.backend));
    }

    // Strict per-scope membership check: reject any object not belonging to authorized revision closure(s).
    std::vector<RevPackRecord> records;
    records.reserve(req_ids.size());
    uint64_t total_payload = 0;
    for (const auto& oid : req_ids) {
        bool in_scope = false;
        for (const auto& sc : scopes) {
            if (std::binary_search(sc->begin(), sc->end(), oid)) {
                in_scope = true;
                break;
            }
        }
        if (!in_scope) {
            throw ApiError(403, "OBJECT_NOT_IN_SCOPE",
                           "object " + rev_hex_encode(oid) + " is not in requested scope");
        }
        auto payload = read_committed_object(repo_id, oid, guard.backend);
        if (!payload) {
            throw ApiError(500, "INTEGRITY_ERROR", "missing committed object " + rev_hex_encode(oid));
        }
        if (payload->size() > cfg_.max_object_bytes) {
            throw ApiError(500, "INTEGRITY_ERROR", "stored object exceeds max_object_bytes");
        }
        total_payload += payload->size();
        if (total_payload > cfg_.max_pack_payload_bytes) {
            throw ApiError(413, "PAYLOAD_TOO_LARGE",
                           "requested objects exceed max_pack_payload_bytes");
        }
        records.push_back({oid, std::move(*payload)});
    }

    ObjectId ctx = rev_pack_context_hash(repo_bytes, scope_kind, scope_id);
    return rev_encode_pack(ctx, records);
}

// ==================== Pins ====================

StoredResponse RevSvcStore::create_pin(const forkfs::String& repo_id,
                                       const forkfs::String& principal_id,
                                       const forkfs::String& idempotency_key,
                                       const RevJson& body) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "POST pins");
    const auto& bo = body.as_object();
    require_allowed_keys(bo, {"selectors", "ttl_seconds", "reason"}, "POST pins");

    uint64_t ttl_s = req_u64_str(bo, "ttl_seconds", "POST pins");
    if (ttl_s == 0 || ttl_s > static_cast<uint64_t>(cfg_.max_lease_seconds)) {
        throw ApiError(400, "INVALID_ARGUMENT", "ttl_seconds out of bounds");
    }
    forkfs::String reason = req_str(bo, "reason", "POST pins");
    if (reason != "mount_ro" && reason != "fork_lazy" && reason != "hydrate" && reason != "export") {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid pin reason: " + reason);
    }
    auto sit = bo.find("selectors");
    if (sit == bo.end() || !sit->second.is_array() || sit->second.as_array().empty() ||
        sit->second.as_array().size() > cfg_.max_pin_revisions) {
        throw ApiError(400, "INVALID_ARGUMENT", "selectors must be a non-empty array within max_pin_revisions");
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String scope_key = "POST:/pins";

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);

    // Resolve any pending WAL transaction left by an earlier apply failure before admitting
    // another CAS (fencing out new writes if recovery still fails).
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }

    if (auto replay = check_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash)) {
        return *replay;
    }

    std::set<ObjectId> resolved_revs;
    for (const auto& sv : sit->second.as_array()) {
        require_json_object(sv, "pin selector");
        const auto& so = sv.as_object();
        require_allowed_keys(so, {"revision_id", "ref", "expected_revision_id"}, "pin selector");
        bool has_rev = so.contains("revision_id");
        bool has_ref = so.contains("ref");
        bool has_exp = so.contains("expected_revision_id");
        if ((has_rev && (has_ref || has_exp)) || (!has_rev && !has_ref)) {
            throw ApiError(400, "INVALID_ARGUMENT",
                           "selector must be {revision_id}, {ref}, or {ref, expected_revision_id}");
        }
        ObjectId rev_id{};
        if (has_rev) {
            auto h = rev_hex_decode_32(req_str(so, "revision_id", "pin selector"));
            if (!h) throw ApiError(400, "INVALID_ARGUMENT", "invalid selector revision_id");
            if (!is_revision_verified(repo_id, *h)) {
                throw ApiError(404, "NOT_FOUND", "revision not found: " + rev_hex_encode(*h));
            }
            rev_id = *h;
        } else {
            forkfs::String rname = req_str(so, "ref", "pin selector");
            if (!is_valid_ref_name(rname)) throw ApiError(400, "INVALID_ARGUMENT", "invalid selector ref");
            auto rj = read_json_file(ref_path(repo_id, rname));
            if (!rj || !rj->is_object()) throw ApiError(404, "NOT_FOUND", "ref not found: " + rname);
            auto cur_h = rev_hex_decode_32(rj->as_object().at("revision_id").as_string());
            if (!cur_h) throw ApiError(500, "INTEGRITY_ERROR", "corrupt ref revision_id");
            if (has_exp) {
                auto exp_h = rev_hex_decode_32(req_str(so, "expected_revision_id", "pin selector"));
                if (!exp_h) throw ApiError(400, "INVALID_ARGUMENT", "invalid expected_revision_id");
                if (*cur_h != *exp_h) {
                    throw ApiError(409, "REF_CHANGED",
                                   "ref '" + rname + "' no longer points to expected_revision_id");
                }
            }
            rev_id = *cur_h;
        }
        resolved_revs.insert(rev_id);
    }

    int64_t now = now_utc_seconds();
    forkfs::String pin_id = "pin_e" + forkfs::to_string(guard.incarnation_epoch) + "_m" +
                            forkfs::to_string(guard.mount_generation) + "_" + instance_pin_tag_ + "_" +
                            rev_random_hex(12);
    RevJson::Array revs_arr;
    for (const auto& r : resolved_revs) revs_arr.emplace_back(rev_hex_encode(r));

    RevJson::Object pin;
    pin["pin_id"] = pin_id;
    pin["repository_id"] = repo_id;
    pin["state"] = "active";
    pin["revision_ids"] = RevJson(std::move(revs_arr));
    pin["reason"] = reason;
    int64_t max_exp = now + cfg_.max_upload_lifetime_seconds;
    int64_t exp = std::min<int64_t>(now + static_cast<int64_t>(ttl_s), max_exp);
    pin["expires_at"] = format_rfc3339_utc(exp);
    pin["max_expires_at"] = format_rfc3339_utc(max_exp);

    RevJson pin_resp_j(pin);
    forkfs::String resp_body_str = rev_serialize_json(pin_resp_j);
    pin["mount_generation"] = forkfs::to_string(guard.mount_generation);
    RevJson pin_j(std::move(pin));

    // Commit pin creation + idempotency replay record atomically via WAL tx/.
    RevJson::Object tx_obj;
    tx_obj["kind"] = "pin_create";
    tx_obj["pin_id"] = pin_id;
    tx_obj["principal_id"] = principal_id;
    tx_obj["scope_key"] = scope_key;
    tx_obj["idempotency_key"] = idempotency_key;
    tx_obj["request_hash"] = req_hash;
    tx_obj["pin"] = pin_j;
    tx_obj["response_body"] = resp_body_str;

    guard.assert_session_active();
    auto tdir = tx_dir(repo_id);
    auto tfile = tdir / std::string_view(pin_id + ".json");
    write_json_file(tfile, RevJson(tx_obj));
    st->has_pending_tx = true;
    apply_pin_create_tx(repo_id, tx_obj);
    remove_tx_file_durable(tfile);
    st->has_pending_tx = false;

    StoredResponse resp;
    resp.http_status = 201;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(resp_body_str);
    return resp;
}

RevJson RevSvcStore::get_pin(const forkfs::String& repo_id, const forkfs::String& pin_id) {
    auto guard = enter_data_plane(false);
    (void)parse_repo_id(repo_id);
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    if (is_expired_mount_pin(repo_id, pin_id)) {
        throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount");
    }
    auto j = read_json_file(pin_path(repo_id, pin_id));
    if (!j || !j->is_object()) {
        if (is_prior_incarnation_pin(guard, pin_id)) {
            throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount or server incarnation change");
        }
        throw ApiError(404, "NOT_FOUND", "pin not found: " + pin_id);
    }
    auto o = j->as_object();
    if (auto mgit = o.find("mount_generation"); mgit != o.end() && mgit->second.is_string()) {
        auto pm = rev_parse_u64_string(mgit->second.as_string());
        if (pm && *pm != guard.mount_generation) {
            o["state"] = "expired";
            o.erase("mount_generation");
            return RevJson(std::move(o));
        }
    }
    o.erase("mount_generation");
    if (o.at("state").as_string() == "active") {
        auto exp = parse_rfc3339_utc_seconds(o.at("expires_at").as_string());
        if (exp && now_utc_seconds() >= *exp) {
            o["state"] = "expired";
            RevJson updated(std::move(o));
            if (!guard.read_only) write_json_file(pin_path(repo_id, pin_id), updated);
            return updated;
        }
    }
    return RevJson(std::move(o));
}

RevJson RevSvcStore::renew_pin(const forkfs::String& repo_id,
                               const forkfs::String& pin_id,
                               const RevJson& body) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    require_json_object(body, "POST pins/renew");
    const auto& bo = body.as_object();
    require_allowed_keys(bo, {"ttl_seconds"}, "POST pins/renew");
    uint64_t ttl_s = req_u64_str(bo, "ttl_seconds", "POST pins/renew");
    if (ttl_s == 0 || ttl_s > static_cast<uint64_t>(cfg_.max_lease_seconds)) {
        throw ApiError(400, "INVALID_ARGUMENT", "ttl_seconds out of bounds");
    }

    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    if (is_expired_mount_pin(repo_id, pin_id)) {
        throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount");
    }
    auto j = read_json_file(pin_path(repo_id, pin_id));
    if (!j || !j->is_object()) {
        if (is_prior_incarnation_pin(guard, pin_id)) {
            throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount or server incarnation change");
        }
        throw ApiError(404, "NOT_FOUND", "pin not found: " + pin_id);
    }
    auto o = j->as_object();
    if (auto mgit = o.find("mount_generation"); mgit != o.end() && mgit->second.is_string()) {
        auto pm = rev_parse_u64_string(mgit->second.as_string());
        if (pm && *pm != guard.mount_generation) {
            throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount");
        }
    }
    if (o.at("state").as_string() != "active") {
        throw ApiError(410, "PIN_EXPIRED", "pin is no longer active");
    }
    int64_t now = now_utc_seconds();
    auto cur_exp = parse_rfc3339_utc_seconds(o.at("expires_at").as_string());
    if (cur_exp && now >= *cur_exp) {
        o["state"] = "expired";
        write_json_file(pin_path(repo_id, pin_id), RevJson(std::move(o)));
        throw ApiError(410, "PIN_EXPIRED", "pin has expired");
    }
    auto max_exp = parse_rfc3339_utc_seconds(o.at("max_expires_at").as_string()).value_or(now + cfg_.max_upload_lifetime_seconds);
    int64_t requested_exp = std::min<int64_t>(now + static_cast<int64_t>(ttl_s), max_exp);
    int64_t new_exp = cur_exp ? std::max<int64_t>(*cur_exp, requested_exp) : requested_exp;
    o["expires_at"] = format_rfc3339_utc(new_exp);
    RevJson persisted(o);
    write_json_file(pin_path(repo_id, pin_id), persisted);
    o.erase("mount_generation");
    return RevJson(std::move(o));
}

RevJson RevSvcStore::delete_pin(const forkfs::String& repo_id, const forkfs::String& pin_id) {
    auto guard = enter_data_plane(true);
    (void)parse_repo_id(repo_id);
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    if (is_expired_mount_pin(repo_id, pin_id)) {
        throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount");
    }
    auto j = read_json_file(pin_path(repo_id, pin_id));
    if (!j || !j->is_object()) {
        if (is_prior_incarnation_pin(guard, pin_id)) {
            throw ApiError(410, "PIN_EXPIRED", "pin invalidated by storage remount or server incarnation change");
        }
        throw ApiError(404, "NOT_FOUND", "pin not found: " + pin_id);
    }
    auto o = j->as_object();
    if (o.at("state").as_string() == "active") {
        o["state"] = "released";
        RevJson updated(o);
        write_json_file(pin_path(repo_id, pin_id), updated);
    }
    o.erase("mount_generation");
    return RevJson(std::move(o));
}

// ==================== Phase 4A: Cloud Storage Remount, Fencing & Admin API ====================

RevJson RevSvcStore::StorageOperation::to_json() const {
    RevJson::Object o;
    o["operation_id"] = operation_id;
    o["kind"] = kind;
    o["state"] = state;
    o["storage_state"] = storage_state;
    o["mount_generation"] = forkfs::to_string(mount_generation);
    o["incarnation_epoch"] = forkfs::to_string(incarnation_epoch);
    o["recovered_repositories"] = forkfs::to_string(recovered_repositories);
    o["verified_revisions"] = forkfs::to_string(verified_revisions);
    o["verified_objects"] = forkfs::to_string(verified_objects);
    RevJson::Array ce;
    for (const auto& item : corrupt_entries) ce.push_back(item);
    o["corrupt_entries"] = RevJson(std::move(ce));
    o["started_at"] = started_at;
    if (finished_at.empty()) {
        o["finished_at"] = nullptr;
    } else {
        o["finished_at"] = finished_at;
    }
    if (error_code.empty()) {
        o["error"] = nullptr;
    } else {
        RevJson::Object err;
        err["code"] = error_code;
        err["message"] = error_message;
        o["error"] = RevJson(std::move(err));
    }
    return RevJson(std::move(o));
}

void RevSvcStore::register_backend_profile(BackendProfile profile) {
    if (profile.name.empty()) {
        throw std::invalid_argument("backend profile name must be non-empty");
    }
    std::lock_guard lk(storage_mu_);
    cfg_.backend_profiles[profile.name] = std::move(profile);
}

bool RevSvcStore::is_in_gc_grace_window() const {
    std::lock_guard lk(storage_mu_);
    return gc_grace_until_ > 0 && now_utc_seconds() < gc_grace_until_;
}

int64_t RevSvcStore::gc_grace_until() const {
    std::lock_guard lk(storage_mu_);
    return gc_grace_until_;
}

StorageState RevSvcStore::storage_state() const {
    std::lock_guard lk(storage_mu_);
    return storage_state_;
}

RevSvcStore::DataPlaneGuard RevSvcStore::enter_data_plane(bool write_op) {
    std::lock_guard lk(storage_mu_);
    if (storage_state_ == StorageState::Detached) {
        throw ApiError(503, "STORAGE_DETACHED",
                       "revision service storage is detached", true, std::nullopt, 5);
    }
    if (storage_state_ == StorageState::Attaching || storage_state_ == StorageState::Recovering ||
        storage_state_ == StorageState::Draining) {
        throw ApiError(503, "STORAGE_REMOUNTING",
                       "revision service storage is " + storage_state_to_string(storage_state_),
                       true, std::nullopt, 2);
    }
    if (storage_state_ == StorageState::Degraded) {
        if (write_op && degraded_fenced_) {
            throw ApiError(409, "STORAGE_FENCED",
                           degraded_reason_.empty() ? "storage writer fenced by newer instance" : degraded_reason_,
                           false);
        }
        if (degraded_corrupt_) {
            throw ApiError(500, "BACKEND_CORRUPT",
                           degraded_reason_.empty() ? "cloud backend is corrupt" : degraded_reason_,
                           false);
        }
        throw ApiError(503, "SERVICE_UNAVAILABLE",
                       degraded_reason_.empty() ? "revision service storage is degraded" : degraded_reason_,
                       false);
    }
    bool ro = (storage_mode_ == "read_only");
    if (write_op && ro) {
        throw ApiError(503, "STORAGE_READ_ONLY", "revision service is mounted read-only", false);
    }
    ++in_flight_ops_;
    if (write_op) ++in_flight_writes_;
    return DataPlaneGuard(this, active_backend_, mount_generation_, incarnation_epoch_, mount_session_id_, write_op, ro);
}

void RevSvcStore::transition_to_degraded(const forkfs::String& reason, bool fenced, bool corrupt) {
    std::lock_guard lk(storage_mu_);
    storage_state_ = StorageState::Degraded;
    degraded_reason_ = reason;
    degraded_fenced_ = fenced;
    degraded_corrupt_ = corrupt;
}

void RevSvcStore::verify_cloud_fencing_or_degrade(const DataPlaneGuard& guard) {
    if (!guard.backend) return;
    try {
        guard.backend->verify_writer_fencing(instance_id_, guard.incarnation_epoch);
    } catch (const ApiError& e) {
        if (e.code == "STORAGE_FENCED") {
            transition_to_degraded(e.what(), /*fenced=*/true, /*corrupt=*/false);
        } else if (e.code == "BACKEND_CORRUPT") {
            transition_to_degraded(e.what(), /*fenced=*/false, /*corrupt=*/true);
        } else {
            transition_to_degraded(e.what(), /*fenced=*/false, /*corrupt=*/false);
        }
        throw;
    } catch (const std::exception& e) {
        transition_to_degraded(e.what(), /*fenced=*/false, /*corrupt=*/false);
        throw;
    } catch (...) {
        transition_to_degraded("unknown error during cloud fencing verification", /*fenced=*/false, /*corrupt=*/false);
        throw;
    }
}

uint64_t RevSvcStore::cloud_append_journal_or_degrade(const DataPlaneGuard& guard, const RevJson& entry) {
    if (!guard.backend) return 0;
    try {
        uint64_t written_seq = 0;
        BackendManifest updated = guard.backend->verify_and_update_manifest(
            instance_id_, guard.incarnation_epoch, [&](BackendManifest& m) {
                uint64_t next_seq = m.journal_seq + 1;
                RevJson::Object wrapped = entry.as_object();
                wrapped["epoch"] = forkfs::to_string(m.incarnation_epoch);
                wrapped["seq"] = forkfs::to_string(next_seq);
                forkfs::String serialized = rev_serialize_json(RevJson(std::move(wrapped)));
                guard.backend->put_object(CloudObjectBackend::journal_key(m.incarnation_epoch, next_seq),
                                          str_to_bytes(serialized));
                m.journal_seq = next_seq;
                m.active_writer_lease_until = now_utc_seconds() + std::max<int64_t>(30, cfg_.writer_lease_ttl_seconds);
                written_seq = next_seq;
            });
        std::lock_guard lk(storage_mu_);
        if (active_manifest_ && active_manifest_->backend_id == updated.backend_id) {
            active_manifest_ = updated;
        }
        return written_seq;
    } catch (const ApiError& e) {
        if (e.code == "STORAGE_FENCED") {
            transition_to_degraded(e.what(), /*fenced=*/true, /*corrupt=*/false);
        } else if (e.code == "BACKEND_CORRUPT") {
            transition_to_degraded(e.what(), /*fenced=*/false, /*corrupt=*/true);
        } else {
            // Any other error during cloud journal/manifest append (including SERVICE_UNAVAILABLE,
            // BACKEND_MISMATCH, or post-rename directory fsync INTEGRITY_ERROR) can leave the
            // authoritative manifest update committed or uncertain; fail closed into Degraded.
            transition_to_degraded(e.what(), /*fenced=*/false, /*corrupt=*/false);
        }
        throw;
    } catch (const std::exception& e) {
        transition_to_degraded(e.what(), /*fenced=*/false, /*corrupt=*/false);
        throw;
    } catch (...) {
        transition_to_degraded("unknown error during cloud journal append", /*fenced=*/false, /*corrupt=*/false);
        throw;
    }
}

void RevSvcStore::flush_cloud_checkpoint_locked_drain(const std::shared_ptr<CloudObjectBackend>& backend,
                                                      uint64_t expected_epoch,
                                                      bool release_writer_lease) {
    if (!backend) return;

    auto checked_exists = [](const std::filesystem::path& p, const char* label) -> bool {
        std::error_code ec;
        bool ex = std::filesystem::exists(p, ec);
        if (ec) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("checkpoint failed stating ") + label + " (" + p.string() +
                                          "): " + ec.message()));
        }
        return ex;
    };
    auto checked_is_dir = [](const std::filesystem::directory_entry& ent, const char* label) -> bool {
        std::error_code ec;
        bool d = ent.is_directory(ec);
        if (ec) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("checkpoint failed stating directory ") + label + " (" +
                                          ent.path().string() + "): " + ec.message()));
        }
        return d;
    };
    auto checked_is_file = [](const std::filesystem::directory_entry& ent, const char* label) -> bool {
        std::error_code ec;
        bool f = ent.is_regular_file(ec);
        if (ec) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("checkpoint failed stating file ") + label + " (" +
                                          ent.path().string() + "): " + ec.message()));
        }
        return f;
    };
    auto for_each_dir_entry = [&](const std::filesystem::path& dir, const char* label, auto&& fn) {
        if (!checked_exists(dir, label)) return;
        std::error_code ec;
        auto it = std::filesystem::directory_iterator(dir, ec);
        if (ec) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("checkpoint failed enumerating ") + label + " (" + dir.string() +
                                          "): " + ec.message()));
        }
        for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (ec) {
                throw ApiError(500, "INTEGRITY_ERROR",
                               forkfs::String(std::string("checkpoint failed iterating ") + label + " (" +
                                              dir.string() + "): " + ec.message()));
            }
            fn(*it);
        }
    };
    auto read_required_json = [&](const std::filesystem::path& p, const char* label) -> RevJson {
        auto j = read_json_file(p);
        if (!j || !j->is_object()) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("checkpoint failed reading ") + label + " JSON at " +
                                          p.string()));
        }
        return std::move(*j);
    };

    // Build full authoritative catalog snapshot from local control-plane state (all in-flight ops drained).
    // Any enumeration, stat, open, read, or JSON failure MUST abort checkpoint creation so we never
    // publish a partial snapshot while advancing watermark_seq past committed journal entries.
    RevJson::Object repos_obj;
    auto repos_root = cfg_.data_dir / "repos";
    for_each_dir_entry(repos_root, "repos", [&](const std::filesystem::directory_entry& rent) {
        if (!checked_is_dir(rent, "repo")) return;
        forkfs::String repo_id = rent.path().filename().string();
        RevJson::Object rdata;

        // Revisions
        RevJson::Object revs;
        for_each_dir_entry(rent.path() / "revisions", "revisions", [&](const std::filesystem::directory_entry& ent) {
            if (!checked_is_file(ent, "revision") || ent.path().extension() != ".json") return;
            revs[ent.path().stem().string()] = read_required_json(ent.path(), "revision");
        });
        rdata["revisions"] = RevJson(std::move(revs));

        // Refs
        RevJson::Object refs;
        for_each_dir_entry(rent.path() / "refs", "refs", [&](const std::filesystem::directory_entry& ent) {
            if (!checked_is_file(ent, "ref") || ent.path().extension() != ".json") return;
            RevJson j = read_required_json(ent.path(), "ref");
            auto nit = j.as_object().find("name");
            if (nit == j.as_object().end() || !nit->second.is_string() || nit->second.as_string().empty()) {
                throw ApiError(500, "INTEGRITY_ERROR",
                               "checkpoint encountered malformed ref missing name at " + ent.path().string());
            }
            refs[nit->second.as_string()] = std::move(j);
        });
        rdata["refs"] = RevJson(std::move(refs));

        // Reflogs (keyed by filename stem = sha256(ref_name))
        RevJson::Object reflogs;
        for_each_dir_entry(rent.path() / "reflogs", "reflogs", [&](const std::filesystem::directory_entry& ent) {
            if (!checked_is_file(ent, "reflog") || ent.path().extension() != ".jsonl") return;
            RevJson::Array lines;
            std::ifstream in(ent.path());
            if (!in.is_open()) {
                throw ApiError(500, "INTEGRITY_ERROR",
                               "checkpoint failed opening reflog " + ent.path().string());
            }
            std::string line;
            while (std::getline(in, line)) {
                if (line.empty()) continue;
                auto p = rev_parse_json_strict(line);
                if (!p.ok || !p.value.is_object()) {
                    throw ApiError(500, "INTEGRITY_ERROR",
                                   "checkpoint encountered corrupt reflog entry in " + ent.path().string());
                }
                lines.push_back(std::move(p.value));
            }
            if (in.bad()) {
                throw ApiError(500, "INTEGRITY_ERROR",
                               "checkpoint failed reading reflog " + ent.path().string());
            }
            reflogs[ent.path().stem().string()] = RevJson(std::move(lines));
        });
        rdata["reflogs"] = RevJson(std::move(reflogs));

        // Receipts by_id & by_req
        RevJson::Object rcpt_id;
        for_each_dir_entry(rent.path() / "receipts" / "by_id", "receipts/by_id",
                           [&](const std::filesystem::directory_entry& ent) {
                               if (!checked_is_file(ent, "receipt") || ent.path().extension() != ".json") return;
                               rcpt_id[ent.path().filename().string()] = read_required_json(ent.path(), "receipt");
                           });
        rdata["receipts_by_id"] = RevJson(std::move(rcpt_id));

        RevJson::Object rcpt_req;
        for_each_dir_entry(rent.path() / "receipts" / "by_req", "receipts/by_req",
                           [&](const std::filesystem::directory_entry& ent) {
                               if (!checked_is_file(ent, "receipt") || ent.path().extension() != ".json") return;
                               rcpt_req[ent.path().filename().string()] = read_required_json(ent.path(), "receipt");
                           });
        rdata["receipts_by_req"] = RevJson(std::move(rcpt_req));

        // Idempotency records (only authoritative durable tombstones for refs:cas and upload:commit;
        // ephemeral session-scoped POST:/uploads, POST:/pins, and /packs records are NOT checkpointed
        // so clients cleanly open fresh sessions after remount/takeover).
        RevJson::Object idemp;
        auto id_dir = rent.path() / "idempotency";
        if (checked_exists(id_dir, "idempotency")) {
            std::error_code ec;
            auto it = std::filesystem::recursive_directory_iterator(id_dir, ec);
            if (ec) {
                throw ApiError(500, "INTEGRITY_ERROR",
                               "checkpoint failed enumerating idempotency (" + id_dir.string() + "): " + ec.message());
            }
            for (; it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                if (ec) {
                    throw ApiError(500, "INTEGRITY_ERROR",
                                   "checkpoint failed iterating idempotency (" + id_dir.string() + "): " +
                                       ec.message());
                }
                if (!checked_is_file(*it, "idempotency") || it->path().extension() != ".json") continue;
                std::error_code rel_ec;
                auto rel = std::filesystem::relative(it->path(), id_dir, rel_ec);
                if (rel_ec) {
                    throw ApiError(500, "INTEGRITY_ERROR",
                                   "checkpoint failed resolving idempotency path: " + rel_ec.message());
                }
                RevJson j = read_required_json(it->path(), "idempotency");
                const auto& io = j.as_object();
                bool durable_tombstone = false;
                if (auto skit = io.find("scope_key"); skit != io.end() && skit->second.is_string()) {
                    std::string_view sk = skit->second.as_string();
                    durable_tombstone = sk.ends_with(":cas") || sk.ends_with(":commit");
                } else if (!io.contains("location")) {
                    // Legacy compatibility for records written before scope_key tagging.
                    durable_tombstone = true;
                }
                if (durable_tombstone) {
                    idemp[rel.generic_string()] = std::move(j);
                }
            }
        }
        rdata["idempotency"] = RevJson(std::move(idemp));
        rdata["retention_locks"] = RevJson::Array{};

        repos_obj[repo_id] = RevJson(std::move(rdata));
    });

    BackendManifest updated = backend->verify_and_update_manifest(
        instance_id_, expected_epoch, [&](BackendManifest& m) {
            uint64_t next_cat_gen = m.catalog_generation + 1;
            RevJson::Object cat;
            cat["format_version"] = "FFCAT001";
            cat["catalog_generation"] = forkfs::to_string(next_cat_gen);
            cat["watermark_epoch"] = forkfs::to_string(m.incarnation_epoch);
            cat["watermark_seq"] = forkfs::to_string(m.journal_seq);
            cat["gc_epoch"] = "0";
            cat["repositories"] = RevJson(repos_obj);
            forkfs::String serialized = rev_serialize_json(RevJson(std::move(cat)));
            backend->put_object(CloudObjectBackend::checkpoint_key(next_cat_gen), str_to_bytes(serialized));
            m.catalog_generation = next_cat_gen;
            if (release_writer_lease) {
                m.active_writer_id.clear();
                m.active_writer_lease_until = 0;
            }
        });

    std::lock_guard lk(storage_mu_);
    catalog_generation_ = updated.catalog_generation;
    active_manifest_ = updated;
}

void RevSvcStore::record_existing_pins_expired() {
    auto repos_root = cfg_.data_dir / "repos";
    std::error_code ec;
    if (!std::filesystem::exists(repos_root, ec)) return;
    std::vector<forkfs::String> found_pins;
    std::vector<forkfs::String> found_uploads;
    for (const auto& rent : std::filesystem::directory_iterator(repos_root, ec)) {
        if (!rent.is_directory()) continue;
        forkfs::String repo_id = rent.path().filename().string();
        auto pdir = rent.path() / "pins";
        if (std::filesystem::exists(pdir, ec)) {
            for (const auto& pent : std::filesystem::directory_iterator(pdir, ec)) {
                if (!pent.is_regular_file() || pent.path().extension() != ".json") continue;
                if (auto pj = read_json_file(pent.path()); pj && pj->is_object()) {
                    auto pit = pj->as_object().find("pin_id");
                    if (pit != pj->as_object().end() && pit->second.is_string()) {
                        found_pins.push_back(repo_id + "/" + pit->second.as_string());
                    }
                }
            }
        }
        auto udir = rent.path() / "uploads";
        if (std::filesystem::exists(udir, ec)) {
            for (const auto& uent : std::filesystem::directory_iterator(udir, ec)) {
                if (!uent.is_regular_file() || uent.path().extension() != ".json") continue;
                if (auto uj = read_json_file(uent.path()); uj && uj->is_object()) {
                    const auto& uo = uj->as_object();
                    auto uit = uo.find("upload_id");
                    if (uit != uo.end() && uit->second.is_string()) {
                        found_uploads.push_back(repo_id + "/" + uit->second.as_string());
                    }
                }
            }
        }
    }
    if (!found_pins.empty() || !found_uploads.empty()) {
        std::lock_guard lk(storage_mu_);
        for (auto& k : found_pins) {
            if (expired_mount_pins_.size() >= 4096) {
                expired_mount_pins_.erase(expired_mount_pins_.begin());
            }
            expired_mount_pins_.insert(std::move(k));
        }
        for (auto& k : found_uploads) {
            if (expired_mount_uploads_.size() >= 4096) {
                expired_mount_uploads_.erase(expired_mount_uploads_.begin());
            }
            expired_mount_uploads_.insert(std::move(k));
        }
    }
}

bool RevSvcStore::is_expired_mount_pin(const forkfs::String& repo_id, const forkfs::String& pin_id) const {
    std::lock_guard lk(storage_mu_);
    return expired_mount_pins_.contains(repo_id + "/" + pin_id);
}

bool RevSvcStore::is_expired_mount_upload(const forkfs::String& repo_id, const forkfs::String& upload_id) const {
    std::lock_guard lk(storage_mu_);
    return expired_mount_uploads_.contains(repo_id + "/" + upload_id);
}

bool RevSvcStore::is_prior_incarnation_token(const DataPlaneGuard& guard,
                                             std::string_view token_id,
                                             std::string_view prefix) const {
    // Parse structured opaque session ID: "<prefix><epoch>_m<mgen>_<inst8>_<rand24>".
    // Only treat as expired when it matches a valid prior incarnation/mount/instance on a mounted backend
    // so arbitrary unknown IDs continue returning 404 NOT_FOUND.
    if (!guard.backend && guard.mount_generation <= 1) return false;
    if (!token_id.starts_with(prefix)) return false;
    std::string_view rest = token_id.substr(prefix.size());
    size_t m_sep = rest.find("_m");
    if (m_sep == std::string_view::npos || m_sep == 0) return false;
    auto ep = rev_parse_u64_string(rest.substr(0, m_sep));
    if (!ep) return false;

    rest = rest.substr(m_sep + 2);
    size_t u1 = rest.find('_');
    if (u1 == std::string_view::npos || u1 == 0) return false;
    auto mg = rev_parse_u64_string(rest.substr(0, u1));
    if (!mg) return false;

    rest = rest.substr(u1 + 1);
    size_t u2 = rest.find('_');
    if (u2 != 8) return false;
    std::string_view inst_tag = rest.substr(0, 8);
    std::string_view rand_hex = rest.substr(9);
    if (rand_hex.size() != 24) return false;
    auto is_lower_hex = [](std::string_view sv) {
        for (char c : sv) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        }
        return true;
    };
    if (!is_lower_hex(inst_tag) || !is_lower_hex(rand_hex)) return false;

    if (*ep > guard.incarnation_epoch) return false;
    if (*ep < guard.incarnation_epoch) return true;
    if (*mg < guard.mount_generation) return true;
    if (inst_tag != std::string_view(instance_pin_tag_)) return true;
    return false;
}

bool RevSvcStore::is_prior_incarnation_pin(const DataPlaneGuard& guard, std::string_view pin_id) const {
    return is_prior_incarnation_token(guard, pin_id, "pin_e");
}

bool RevSvcStore::is_prior_incarnation_upload(const DataPlaneGuard& guard, std::string_view upload_id) const {
    return is_prior_incarnation_token(guard, upload_id, "upl_e");
}

RevSvcStore::RecoverySummary RevSvcStore::recover_from_cloud_backend(
    const std::shared_ptr<CloudObjectBackend>& backend,
    const BackendManifest& manifest,
    bool wipe_object_cache,
    const forkfs::String& verify_level) {
    // Remember pre-remount pins so clients receive 410 PIN_EXPIRED (never 404) after remount.
    record_existing_pins_expired();

    // Clear in-memory per-repo caches before rebuilding derived local state.
    {
        std::lock_guard rlk(repos_mu_);
        repos_.clear();
    }

    auto repos_root = cfg_.data_dir / "repos";
    auto checked_remove_all = [](const std::filesystem::path& p, const char* label) {
        std::error_code rem_ec;
        std::filesystem::remove_all(p, rem_ec);
        if (rem_ec) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("recovery failed cleaning local ") + label + " (" + p.string() +
                                          "): " + rem_ec.message()));
        }
        std::error_code ex_ec;
        bool still_exists = std::filesystem::exists(p, ex_ec);
        if (ex_ec || still_exists) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("recovery failed verifying cleanup of local ") + label + " (" +
                                          p.string() + ")"));
        }
    };

    if (wipe_object_cache) {
        checked_remove_all(repos_root, "repos");
        create_directories_durable(repos_root);
    } else {
        std::error_code ec;
        bool root_exists = std::filesystem::exists(repos_root, ec);
        if (ec) {
            throw ApiError(500, "INTEGRITY_ERROR",
                           forkfs::String(std::string("recovery failed stating local repos (") + repos_root.string() +
                                          "): " + ec.message()));
        }
        if (root_exists) {
            auto it = std::filesystem::directory_iterator(repos_root, ec);
            if (ec) {
                throw ApiError(500, "INTEGRITY_ERROR",
                               forkfs::String(std::string("recovery failed enumerating local repos (") +
                                              repos_root.string() + "): " + ec.message()));
            }
            for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
                if (ec) {
                    throw ApiError(500, "INTEGRITY_ERROR",
                                   forkfs::String(std::string("recovery failed iterating local repos (") +
                                                  repos_root.string() + "): " + ec.message()));
                }
                std::error_code d_ec;
                bool is_dir = it->is_directory(d_ec);
                if (d_ec) {
                    throw ApiError(500, "INTEGRITY_ERROR",
                                   forkfs::String(std::string("recovery failed stating local repo entry (") +
                                                  it->path().string() + "): " + d_ec.message()));
                }
                if (!is_dir) continue;
                for (const char* sub :
                     {"refs", "reflogs", "receipts", "idempotency", "revisions", "uploads", "tx", "pins"}) {
                    checked_remove_all(it->path() / sub, sub);
                }
            }
        } else {
            create_directories_durable(repos_root);
        }
    }

    uint64_t wm_epoch = 0;
    uint64_t wm_seq = 0;
    std::set<forkfs::String> recovered_repos;

    // 1. Load latest catalog checkpoint if present.
    if (manifest.catalog_generation > 0) {
        auto ck_key = CloudObjectBackend::checkpoint_key(manifest.catalog_generation);
        auto ck_raw = backend->get_object(ck_key);
        if (!ck_raw) {
            throw ApiError(500, "BACKEND_CORRUPT", "missing catalog checkpoint: " + ck_key);
        }
        auto parsed = rev_parse_json_strict(bytes_to_str(*ck_raw));
        if (!parsed.ok || !parsed.value.is_object()) {
            throw ApiError(500, "BACKEND_CORRUPT", "corrupt catalog checkpoint JSON: " + ck_key);
        }
        const auto& co = parsed.value.as_object();
        if (!co.contains("format_version") || !co.at("format_version").is_string() ||
            co.at("format_version").as_string() != "FFCAT001") {
            throw ApiError(500, "BACKEND_CORRUPT", "invalid catalog checkpoint format_version");
        }
        if (!co.contains("watermark_epoch") || !co.at("watermark_epoch").is_string()) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog checkpoint missing string watermark_epoch");
        }
        auto parsed_ep = rev_parse_u64_string(co.at("watermark_epoch").as_string());
        if (!parsed_ep) {
            throw ApiError(500, "BACKEND_CORRUPT", "invalid watermark_epoch in catalog checkpoint");
        }
        wm_epoch = *parsed_ep;

        if (!co.contains("watermark_seq") || !co.at("watermark_seq").is_string()) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog checkpoint missing string watermark_seq");
        }
        auto parsed_sq = rev_parse_u64_string(co.at("watermark_seq").as_string());
        if (!parsed_sq) {
            throw ApiError(500, "BACKEND_CORRUPT", "invalid watermark_seq in catalog checkpoint");
        }
        wm_seq = *parsed_sq;

        if (wm_seq > manifest.journal_seq || wm_epoch > manifest.incarnation_epoch) {
            throw ApiError(500, "BACKEND_CORRUPT",
                           "catalog checkpoint watermark exceeds backend manifest");
        }
        auto rit = co.find("repositories");
        if (rit == co.end() || !rit->second.is_object()) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog checkpoint missing repositories object");
        }
        for (const auto& [repo_id, rval] : rit->second.as_object()) {
            if (!rval.is_object()) {
                throw ApiError(500, "BACKEND_CORRUPT", "corrupt repository entry in catalog checkpoint");
            }
            recovered_repos.insert(repo_id);
            const auto& ro = rval.as_object();

            if (auto it = ro.find("revisions"); it != ro.end() && it->second.is_object()) {
                for (const auto& [rev_hex, meta] : it->second.as_object()) {
                    auto rid = rev_hex_decode_32(rev_hex);
                    if (!rid) throw ApiError(500, "BACKEND_CORRUPT", "invalid revision_id in checkpoint");
                    write_json_file(revision_path(repo_id, *rid), meta);
                }
            }
            if (auto it = ro.find("refs"); it != ro.end() && it->second.is_object()) {
                for (const auto& [ref_name, ref_j] : it->second.as_object()) {
                    write_json_file(ref_path(repo_id, ref_name), ref_j);
                }
            }
            if (auto it = ro.find("reflogs"); it != ro.end() && it->second.is_object()) {
                for (const auto& [stem, arr] : it->second.as_object()) {
                    if (!arr.is_array()) continue;
                    forkfs::String content;
                    for (const auto& entry : arr.as_array()) {
                        content += rev_serialize_json(entry);
                        content.push_back('\n');
                    }
                    auto lp = repo_dir(repo_id) / "reflogs" / std::string_view(stem + ".jsonl");
                    atomic_write_string(lp, content);
                }
            }
            if (auto it = ro.find("receipts_by_id"); it != ro.end() && it->second.is_object()) {
                for (const auto& [fname, rcpt] : it->second.as_object()) {
                    write_json_file(repo_dir(repo_id) / "receipts" / "by_id" / std::string_view(fname), rcpt);
                }
            }
            if (auto it = ro.find("receipts_by_req"); it != ro.end() && it->second.is_object()) {
                for (const auto& [fname, rcpt] : it->second.as_object()) {
                    write_json_file(repo_dir(repo_id) / "receipts" / "by_req" / std::string_view(fname), rcpt);
                }
            }
            if (auto it = ro.find("idempotency"); it != ro.end() && it->second.is_object()) {
                for (const auto& [rel, rec] : it->second.as_object()) {
                    write_json_file(repo_dir(repo_id) / "idempotency" / std::filesystem::path(std::string_view(rel)), rec);
                }
            }
        }
    }

    // 2. Replay incremental catalog/journal/<epoch>-<seq>.fflog entries strictly after checkpoint watermark,
    // validating exact sequence continuity all the way through manifest.journal_seq.
    // If an earlier epoch crashed between writing a journal file and advancing manifest.journal_seq,
    // a later epoch can legitimately commit the same seq; pick the highest epoch <= manifest.incarnation_epoch.
    auto jkeys = backend->list_prefix("catalog/journal/");
    std::map<uint64_t, std::pair<uint64_t, forkfs::String>> seq_to_entry;
    for (const auto& jk : jkeys) {
        if (!std::string_view(jk).ends_with(".fflog")) continue;
        size_t slash = jk.rfind('/');
        std::string_view fname = (slash == forkfs::String::npos) ? std::string_view(jk) : std::string_view(jk).substr(slash + 1);
        std::string_view stem = fname.substr(0, fname.size() - 6);
        size_t dash = stem.find('-');
        if (dash == std::string_view::npos) {
            throw ApiError(500, "BACKEND_CORRUPT", "malformed catalog journal filename: " + jk);
        }
        auto ep = rev_parse_u64_string(stem.substr(0, dash));
        auto sq = rev_parse_u64_string(stem.substr(dash + 1));
        if (!ep || !sq || *sq == 0) {
            throw ApiError(500, "BACKEND_CORRUPT", "invalid epoch/seq in catalog journal filename: " + jk);
        }
        // Ignore tail entries beyond the snapshot's authoritative manifest.journal_seq
        // (including legitimate entries from a newer writer epoch that committed concurrently
        // after this manifest snapshot, as well as uncommitted tail orphans).
        if (*sq > manifest.journal_seq) {
            continue;
        }
        if (*ep > manifest.incarnation_epoch) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog journal epoch exceeds manifest incarnation_epoch: " + jk);
        }
        // Skip entries already folded into checkpoint.
        if (*sq <= wm_seq) {
            if (*ep > wm_epoch) {
                throw ApiError(500, "BACKEND_CORRUPT",
                               "catalog journal epoch exceeds checkpoint watermark for folded seq: " + jk);
            }
            continue;
        }
        auto it = seq_to_entry.find(*sq);
        if (it == seq_to_entry.end() || *ep > it->second.first) {
            seq_to_entry[*sq] = {*ep, jk};
        }
    }

    uint64_t last_epoch = wm_epoch;
    for (uint64_t expected_seq = wm_seq + 1; expected_seq <= manifest.journal_seq; ++expected_seq) {
        auto it = seq_to_entry.find(expected_seq);
        if (it == seq_to_entry.end()) {
            throw ApiError(500, "BACKEND_CORRUPT",
                           "missing committed catalog journal sequence " + forkfs::to_string(expected_seq) +
                               " (manifest journal_seq=" + forkfs::to_string(manifest.journal_seq) + ")");
        }
        uint64_t ep = it->second.first;
        const forkfs::String& jk = it->second.second;
        if (ep < last_epoch) {
            throw ApiError(500, "BACKEND_CORRUPT",
                           "out-of-order catalog journal epoch in " + jk);
        }

        auto raw = backend->get_object(jk);
        if (!raw) {
            throw ApiError(500, "BACKEND_CORRUPT", "missing catalog journal entry: " + jk);
        }
        auto parsed = rev_parse_json_strict(bytes_to_str(*raw));
        if (!parsed.ok || !parsed.value.is_object()) {
            throw ApiError(500, "BACKEND_CORRUPT", "corrupt catalog journal JSON: " + jk);
        }
        const auto& jo = parsed.value.as_object();
        if (!jo.contains("kind") || !jo.at("kind").is_string() ||
            !jo.contains("repository_id") || !jo.at("repository_id").is_string()) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog journal missing kind or repository_id: " + jk);
        }
        if (!jo.contains("epoch") || !jo.at("epoch").is_string()) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog journal missing string epoch in " + jk);
        }
        auto jep = rev_parse_u64_string(jo.at("epoch").as_string());
        if (!jep || *jep != ep) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog journal epoch mismatch in " + jk);
        }
        if (!jo.contains("seq") || !jo.at("seq").is_string()) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog journal missing string seq in " + jk);
        }
        auto jsq = rev_parse_u64_string(jo.at("seq").as_string());
        if (!jsq || *jsq != expected_seq) {
            throw ApiError(500, "BACKEND_CORRUPT", "catalog journal seq mismatch in " + jk);
        }
        const forkfs::String& kind = jo.at("kind").as_string();
        const forkfs::String& repo_id = jo.at("repository_id").as_string();
        recovered_repos.insert(repo_id);

        if (kind == "revision_commit") {
            if (!jo.contains("revision_id") || !jo.at("revision_id").is_string() ||
                !jo.contains("revision") || !jo.at("revision").is_object()) {
                throw ApiError(500, "BACKEND_CORRUPT", "revision_commit journal missing fields: " + jk);
            }
            const forkfs::String& rev_hex = jo.at("revision_id").as_string();
            auto rid = rev_hex_decode_32(rev_hex);
            if (!rid) throw ApiError(500, "BACKEND_CORRUPT", "corrupt revision_id in journal: " + jk);
            write_json_file(revision_path(repo_id, *rid), jo.at("revision"));
            if (jo.contains("principal_id") && jo.contains("scope_key") && jo.contains("idempotency_key") &&
                jo.contains("request_hash") && jo.contains("response_body")) {
                StoredResponse sr;
                sr.http_status = 200;
                sr.content_type = "application/json";
                sr.body = str_to_bytes(jo.at("response_body").as_string());
                save_idempotency(repo_id,
                                 jo.at("principal_id").as_string(),
                                 jo.at("scope_key").as_string(),
                                 jo.at("idempotency_key").as_string(),
                                 jo.at("request_hash").as_string(),
                                 sr);
            }
        } else if (kind == "cas") {
            if (!jo.contains("tx") || !jo.at("tx").is_object()) {
                throw ApiError(500, "BACKEND_CORRUPT", "cas journal entry missing tx object: " + jk);
            }
            apply_cas_tx(repo_id, jo.at("tx").as_object());
        } else {
            throw ApiError(500, "BACKEND_CORRUPT", "unknown catalog journal kind: " + kind);
        }

        last_epoch = ep;
    }

    // 3. Ensure any verified revision metadata present in cloud revisions/ is materialized locally.
    auto rev_keys = backend->list_prefix("revisions/");
    for (const auto& rk : rev_keys) {
        // revisions/<repo_id>/<rev_hex>
        std::string_view sv(rk);
        if (!sv.starts_with("revisions/")) continue;
        std::string_view tail = sv.substr(10);
        size_t sl = tail.find('/');
        if (sl == std::string_view::npos) continue;
        forkfs::String repo_id(tail.substr(0, sl));
        forkfs::String rev_hex(tail.substr(sl + 1));
        auto rid = rev_hex_decode_32(rev_hex);
        if (!rid) continue;
        recovered_repos.insert(repo_id);
        if (!std::filesystem::exists(revision_path(repo_id, *rid))) {
            auto raw = backend->get_object(rk);
            if (!raw) continue;
            auto parsed = rev_parse_json_strict(bytes_to_str(*raw));
            if (!parsed.ok || !parsed.value.is_object()) {
                throw ApiError(500, "BACKEND_CORRUPT", "corrupt cloud revision metadata: " + rk);
            }
            write_json_file(revision_path(repo_id, *rid), parsed.value);
        }
    }

    // 4. Verify recovered state at requested level.
    RecoverySummary summary = verify_storage_consistency(backend, "all", "", verify_level);
    summary.recovered_repositories = recovered_repos.size();
    if (!summary.corrupt_entries.empty()) {
        throw ApiError(500, "BACKEND_CORRUPT",
                       "storage verification detected " + forkfs::to_string(summary.corrupt_entries.size()) +
                           " corrupt or missing entries");
    }
    return summary;
}

RevSvcStore::RecoverySummary RevSvcStore::verify_storage_consistency(
    const std::shared_ptr<CloudObjectBackend>& backend,
    const forkfs::String& scope,
    const forkfs::String& repo_filter,
    const forkfs::String& level) {
    RecoverySummary sum;
    auto add_corrupt = [&](const forkfs::String& repo_id, const forkfs::String& kind,
                           const forkfs::String& id, const forkfs::String& reason) {
        if (sum.corrupt_entries.size() < 256) {
            RevJson::Object e;
            e["repository_id"] = repo_id;
            e["kind"] = kind;
            e["id"] = id;
            e["reason"] = reason;
            sum.corrupt_entries.emplace_back(std::move(e));
        }
    };

    auto is_transient_backend_error = [](const ApiError& e) {
        return e.retryable || e.code == "SERVICE_UNAVAILABLE" || e.http_status == 503 || e.http_status == 429;
    };

    std::set<forkfs::String> cloud_repos;
    // Authoritative cloud refs collected from checkpoint + journal (repo_id -> (ref_name -> revision_id_hex)).
    std::map<forkfs::String, std::map<forkfs::String, forkfs::String>> cloud_refs;
    if (backend) {
        std::optional<BackendManifest> manifest_opt;
        try {
            manifest_opt = backend->read_manifest();
        } catch (const ApiError& e) {
            if (is_transient_backend_error(e)) throw;
            add_corrupt("", "manifest", "backend_manifest.json", e.what());
            return sum;
        }
        if (!manifest_opt) {
            add_corrupt("", "manifest", "backend_manifest.json", "missing backend_manifest.json");
            return sum;
        }
        const BackendManifest& bm = *manifest_opt;

        // Validate authoritative cloud catalog checkpoint (never rewrite or delete on failure).
        uint64_t wm_epoch = 0;
        uint64_t wm_seq = 0;
        bool checkpoint_valid = true;
        if (bm.catalog_generation > 0) {
            forkfs::String ck_key = CloudObjectBackend::checkpoint_key(bm.catalog_generation);
            try {
                auto ck_raw = backend->get_object(ck_key);
                if (!ck_raw) {
                    add_corrupt("", "checkpoint", ck_key, "missing authoritative catalog checkpoint");
                    checkpoint_valid = false;
                } else {
                    auto parsed = rev_parse_json_strict(bytes_to_str(*ck_raw));
                    if (!parsed.ok || !parsed.value.is_object()) {
                        add_corrupt("", "checkpoint", ck_key, "corrupt catalog checkpoint JSON");
                        checkpoint_valid = false;
                    } else {
                        const auto& co = parsed.value.as_object();
                        if (!co.contains("format_version") || !co.at("format_version").is_string() ||
                            co.at("format_version").as_string() != "FFCAT001") {
                            add_corrupt("", "checkpoint", ck_key, "invalid catalog checkpoint format_version");
                            checkpoint_valid = false;
                        }
                        if (!co.contains("watermark_epoch") || !co.at("watermark_epoch").is_string()) {
                            add_corrupt("", "checkpoint", ck_key, "missing string watermark_epoch");
                            checkpoint_valid = false;
                        } else if (auto pe = rev_parse_u64_string(co.at("watermark_epoch").as_string())) {
                            wm_epoch = *pe;
                        } else {
                            add_corrupt("", "checkpoint", ck_key, "invalid watermark_epoch");
                            checkpoint_valid = false;
                        }
                        if (!co.contains("watermark_seq") || !co.at("watermark_seq").is_string()) {
                            add_corrupt("", "checkpoint", ck_key, "missing string watermark_seq");
                            checkpoint_valid = false;
                        } else if (auto ps = rev_parse_u64_string(co.at("watermark_seq").as_string())) {
                            wm_seq = *ps;
                        } else {
                            add_corrupt("", "checkpoint", ck_key, "invalid watermark_seq");
                            checkpoint_valid = false;
                        }
                        if (checkpoint_valid && (wm_seq > bm.journal_seq || wm_epoch > bm.incarnation_epoch)) {
                            add_corrupt("", "checkpoint", ck_key, "checkpoint watermark exceeds backend manifest");
                            checkpoint_valid = false;
                        }
                        auto rit = co.find("repositories");
                        if (rit == co.end() || !rit->second.is_object()) {
                            add_corrupt("", "checkpoint", ck_key, "checkpoint missing repositories object");
                            checkpoint_valid = false;
                        } else {
                            for (const auto& [rid_str, rval] : rit->second.as_object()) {
                                if (!rval.is_object()) {
                                    add_corrupt(rid_str, "checkpoint", ck_key, "malformed repository entry");
                                    continue;
                                }
                                cloud_repos.insert(rid_str);
                                const auto& ro = rval.as_object();
                                if (auto rfit = ro.find("refs"); rfit != ro.end() && rfit->second.is_object()) {
                                    for (const auto& [rname, rj] : rfit->second.as_object()) {
                                        if (!rj.is_object() || !rj.as_object().contains("revision_id") ||
                                            !rj.as_object().at("revision_id").is_string()) {
                                            add_corrupt(rid_str, "ref", rname, "malformed ref in cloud checkpoint");
                                        } else {
                                            cloud_refs[rid_str][rname] = rj.as_object().at("revision_id").as_string();
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } catch (const ApiError& e) {
                if (is_transient_backend_error(e)) throw;
                add_corrupt("", "checkpoint", ck_key, e.what());
                checkpoint_valid = false;
            } catch (const std::exception& e) {
                add_corrupt("", "checkpoint", ck_key, e.what());
                checkpoint_valid = false;
            }
        }

        // Validate authoritative incremental cloud catalog journal continuity and JSON integrity
        // across (wm_seq, bm.journal_seq] (even when local derived metadata is intact).
        if (checkpoint_valid) {
            try {
                auto jkeys = backend->list_prefix("catalog/journal/");
                std::map<uint64_t, std::pair<uint64_t, forkfs::String>> seq_to_entry;
                for (const auto& jk : jkeys) {
                    if (!std::string_view(jk).ends_with(".fflog")) continue;
                    size_t slash = jk.rfind('/');
                    std::string_view fname = (slash == forkfs::String::npos)
                                                 ? std::string_view(jk)
                                                 : std::string_view(jk).substr(slash + 1);
                    std::string_view stem = fname.substr(0, fname.size() - 6);
                    size_t dash = stem.find('-');
                    if (dash == std::string_view::npos) {
                        add_corrupt("", "journal", jk, "malformed catalog journal filename");
                        continue;
                    }
                    auto ep = rev_parse_u64_string(stem.substr(0, dash));
                    auto sq = rev_parse_u64_string(stem.substr(dash + 1));
                    if (!ep || !sq || *sq == 0) {
                        add_corrupt("", "journal", jk, "invalid epoch/seq in catalog journal filename");
                        continue;
                    }
                    // Ignore tail entries beyond this manifest snapshot's committed journal_seq
                    // (including concurrent newer-epoch commits on a read-only verifier and uncommitted orphans).
                    if (*sq > bm.journal_seq) {
                        continue;
                    }
                    if (*ep > bm.incarnation_epoch) {
                        add_corrupt("", "journal", jk, "catalog journal epoch exceeds manifest incarnation_epoch");
                        continue;
                    }
                    if (*sq <= wm_seq) {
                        if (*ep > wm_epoch) {
                            add_corrupt("", "journal", jk, "folded journal epoch exceeds checkpoint watermark");
                        }
                        continue;
                    }
                    auto it = seq_to_entry.find(*sq);
                    if (it == seq_to_entry.end() || *ep > it->second.first) {
                        seq_to_entry[*sq] = {*ep, jk};
                    }
                }

                uint64_t last_epoch = wm_epoch;
                for (uint64_t expected_seq = wm_seq + 1; expected_seq <= bm.journal_seq; ++expected_seq) {
                    auto it = seq_to_entry.find(expected_seq);
                    if (it == seq_to_entry.end()) {
                        add_corrupt("", "journal", "seq:" + forkfs::to_string(expected_seq),
                                    "missing committed catalog journal sequence");
                        continue;
                    }
                    uint64_t ep = it->second.first;
                    const forkfs::String& jk = it->second.second;
                    if (ep < last_epoch) {
                        add_corrupt("", "journal", jk, "out-of-order catalog journal epoch");
                    }
                    auto raw = backend->get_object(jk);
                    if (!raw) {
                        add_corrupt("", "journal", jk, "missing catalog journal object");
                    } else {
                        auto parsed = rev_parse_json_strict(bytes_to_str(*raw));
                        if (!parsed.ok || !parsed.value.is_object()) {
                            add_corrupt("", "journal", jk, "corrupt catalog journal JSON");
                        } else {
                            const auto& jo = parsed.value.as_object();
                            if (!jo.contains("kind") || !jo.at("kind").is_string() ||
                                !jo.contains("repository_id") || !jo.at("repository_id").is_string()) {
                                add_corrupt("", "journal", jk, "journal missing kind or repository_id");
                            } else {
                                const forkfs::String& jkind = jo.at("kind").as_string();
                                const forkfs::String& jrepo = jo.at("repository_id").as_string();
                                cloud_repos.insert(jrepo);
                                if (!jo.contains("epoch") || !jo.at("epoch").is_string()) {
                                    add_corrupt(jrepo, "journal", jk, "journal missing string epoch");
                                } else {
                                    auto jep = rev_parse_u64_string(jo.at("epoch").as_string());
                                    if (!jep || *jep != ep) {
                                        add_corrupt(jrepo, "journal", jk, "journal epoch mismatch");
                                    }
                                }
                                if (!jo.contains("seq") || !jo.at("seq").is_string()) {
                                    add_corrupt(jrepo, "journal", jk, "journal missing string seq");
                                } else {
                                    auto jsq = rev_parse_u64_string(jo.at("seq").as_string());
                                    if (!jsq || *jsq != expected_seq) {
                                        add_corrupt(jrepo, "journal", jk, "journal seq mismatch");
                                    }
                                }
                                if (jkind == "revision_commit") {
                                    if (!jo.contains("revision_id") || !jo.at("revision_id").is_string() ||
                                        !rev_hex_decode_32(jo.at("revision_id").as_string()) ||
                                        !jo.contains("revision") || !jo.at("revision").is_object()) {
                                        add_corrupt(jrepo, "journal", jk, "corrupt revision_commit journal entry");
                                    }
                                } else if (jkind == "cas") {
                                    if (!jo.contains("tx") || !jo.at("tx").is_object()) {
                                        add_corrupt(jrepo, "journal", jk, "corrupt cas journal entry");
                                    } else {
                                        const auto& txo = jo.at("tx").as_object();
                                        if (txo.contains("ref_name") && txo.at("ref_name").is_string() &&
                                            txo.contains("ref") && txo.at("ref").is_object() &&
                                            txo.at("ref").as_object().contains("revision_id") &&
                                            txo.at("ref").as_object().at("revision_id").is_string()) {
                                            cloud_refs[jrepo][txo.at("ref_name").as_string()] =
                                                txo.at("ref").as_object().at("revision_id").as_string();
                                        }
                                    }
                                } else {
                                    add_corrupt(jrepo, "journal", jk, "unknown catalog journal kind: " + jkind);
                                }
                            }
                        }
                    }
                    last_epoch = std::max(last_epoch, ep);
                }
            } catch (const ApiError& e) {
                if (is_transient_backend_error(e)) throw;
                add_corrupt("", "journal", "catalog/journal/", e.what());
            } catch (const std::exception& e) {
                add_corrupt("", "journal", "catalog/journal/", e.what());
            }
        }

        // Also discover any repositories present under cloud revisions/.
        try {
            for (const auto& rk : backend->list_prefix("revisions/")) {
                std::string_view sv(rk);
                if (!sv.starts_with("revisions/")) continue;
                std::string_view tail = sv.substr(10);
                size_t sl = tail.find('/');
                if (sl != std::string_view::npos && sl > 0) {
                    cloud_repos.insert(forkfs::String(tail.substr(0, sl)));
                }
            }
        } catch (const ApiError& e) {
            if (is_transient_backend_error(e)) throw;
            add_corrupt("", "revisions", "revisions/", e.what());
        } catch (const std::exception& e) {
            add_corrupt("", "revisions", "revisions/", e.what());
        }
    }

    std::set<forkfs::String> target_repo_set;
    auto repos_root = cfg_.data_dir / "repos";
    std::error_code ec;
    if (scope == "repository") {
        target_repo_set.insert(repo_filter);
    } else {
        target_repo_set = cloud_repos;
        if (std::filesystem::exists(repos_root, ec)) {
            for (const auto& rent : std::filesystem::directory_iterator(repos_root, ec)) {
                if (rent.is_directory()) target_repo_set.insert(rent.path().filename().string());
            }
        }
    }
    std::vector<forkfs::String> target_repos(target_repo_set.begin(), target_repo_set.end());
    sum.recovered_repositories = target_repos.size();

    for (const auto& repo_id : target_repos) {
        auto rdir = repo_dir(repo_id);
        bool local_repo_exists = std::filesystem::exists(rdir, ec);

        // Verify refs (authoritative cloud refs when backend is attached, plus local refs).
        auto check_ref_target = [&](const forkfs::String& ref_name, const forkfs::String& rhex) {
            auto rid = rev_hex_decode_32(rhex);
            bool rev_exists = false;
            if (rid) {
                if (backend) {
                    rev_exists = backend->exists(CloudObjectBackend::revision_key(repo_id, *rid));
                } else {
                    rev_exists = is_revision_verified(repo_id, *rid);
                }
            }
            if (!rev_exists) {
                add_corrupt(repo_id, "ref", ref_name, "ref points to missing revision " + rhex);
            }
        };

        if (backend) {
            if (auto crit = cloud_refs.find(repo_id); crit != cloud_refs.end()) {
                for (const auto& [rname, rhex] : crit->second) {
                    check_ref_target(rname, rhex);
                }
            }
        }
        if (local_repo_exists) {
            auto refs_dir = rdir / "refs";
            if (std::filesystem::exists(refs_dir, ec)) {
                for (const auto& ent : std::filesystem::directory_iterator(refs_dir, ec)) {
                    if (!ent.is_regular_file() || ent.path().extension() != ".json") continue;
                    try {
                        auto j = read_json_file(ent.path());
                        if (!j || !j->is_object() || !j->as_object().contains("revision_id") ||
                            !j->as_object().at("revision_id").is_string() ||
                            !j->as_object().contains("name") || !j->as_object().at("name").is_string()) {
                            add_corrupt(repo_id, "ref", ent.path().filename().string(), "malformed ref JSON");
                            continue;
                        }
                        check_ref_target(j->as_object().at("name").as_string(),
                                         j->as_object().at("revision_id").as_string());
                    } catch (const ApiError& e) {
                        if (is_transient_backend_error(e)) throw;
                        add_corrupt(repo_id, "ref", ent.path().filename().string(), e.what());
                    } catch (const std::exception& e) {
                        add_corrupt(repo_id, "ref", ent.path().filename().string(), e.what());
                    }
                }
            }
        }

        // Enumerate revisions from authoritative cloud revisions/<repo_id>/ (when attached) union local cache.
        std::set<forkfs::String> rev_hexes;
        if (backend) {
            forkfs::String pfx = "revisions/" + repo_id + "/";
            for (const auto& rk : backend->list_prefix(pfx)) {
                std::string_view sv(rk);
                if (sv.starts_with(pfx)) {
                    forkfs::String rhex(sv.substr(pfx.size()));
                    if (rev_hex_decode_32(rhex)) rev_hexes.insert(std::move(rhex));
                }
            }
        }
        if (local_repo_exists) {
            auto rev_dir = rdir / "revisions";
            if (std::filesystem::exists(rev_dir, ec)) {
                for (const auto& ent : std::filesystem::directory_iterator(rev_dir, ec)) {
                    if (!ent.is_regular_file() || ent.path().extension() != ".json") continue;
                    forkfs::String rhex = ent.path().stem().string();
                    if (rev_hex_decode_32(rhex)) rev_hexes.insert(std::move(rhex));
                }
            }
        }

        // Verify revisions, inventory nodes, and (for sample/full_scrub) objects.
        for (const auto& rev_hex : rev_hexes) {
            auto rid = rev_hex_decode_32(rev_hex);
            if (!rid) continue;
            try {
                std::optional<RevJson> meta;
                if (backend) {
                    auto cloud_rev_raw = backend->get_object(CloudObjectBackend::revision_key(repo_id, *rid));
                    if (!cloud_rev_raw) {
                        add_corrupt(repo_id, "revision", rev_hex, "missing cloud revision metadata");
                        continue;
                    }
                    auto cp = rev_parse_json_strict(bytes_to_str(*cloud_rev_raw));
                    if (!cp.ok || !cp.value.is_object()) {
                        add_corrupt(repo_id, "revision", rev_hex, "corrupt cloud revision metadata JSON");
                        continue;
                    }
                    meta = std::move(cp.value);
                } else {
                    meta = read_json_file(revision_path(repo_id, *rid));
                }
                if (!meta || !meta->is_object() || !meta->as_object().contains("inventory_root")) {
                    add_corrupt(repo_id, "revision", rev_hex, "malformed revision metadata");
                    continue;
                }
                auto inv_root = rev_hex_decode_32(meta->as_object().at("inventory_root").as_string());
                if (!inv_root) {
                    add_corrupt(repo_id, "revision", rev_hex, "invalid inventory_root hash");
                    continue;
                }

                // Check root inventory node (or full inventory walk for sample/full_scrub).
                std::vector<ObjectId> stack{*inv_root};
                std::set<ObjectId> seen_nodes;
                std::vector<ObjectId> obj_ids;
                bool rev_ok = true;
                while (!stack.empty()) {
                    ObjectId nh = stack.back();
                    stack.pop_back();
                    if (!seen_nodes.insert(nh).second) continue;
                    std::optional<Bytes> raw;
                    if (backend) {
                        raw = backend->get_object(CloudObjectBackend::inventory_key(repo_id, nh));
                    } else {
                        raw = read_file_bytes(inventory_path(repo_id, nh));
                    }
                    if (!raw) {
                        add_corrupt(repo_id, "inventory", rev_hex_encode(nh), "missing inventory node");
                        rev_ok = false;
                        break;
                    }
                    auto ver = rev_decode_and_verify_inventory_node(*raw, nh);
                    if (!ver.ok) {
                        add_corrupt(repo_id, "inventory", rev_hex_encode(nh), ver.error);
                        rev_ok = false;
                        break;
                    }
                    if (level == "catalog_only") {
                        break;
                    }
                    if (ver.node.is_branch) {
                        for (const auto& ch : ver.node.child_hashes) stack.push_back(ch);
                    } else {
                        for (const auto& e : ver.node.entries) obj_ids.push_back(e.object_id);
                    }
                }
                if (!rev_ok) continue;
                sum.verified_revisions += 1;

                if (level == "sample" || level == "full_scrub") {
                    size_t stride = 1;
                    if (level == "sample" && obj_ids.size() > 32) {
                        stride = obj_ids.size() / 32;
                    }
                    for (size_t i = 0; i < obj_ids.size(); i += stride) {
                        const ObjectId& oid = obj_ids[i];
                        std::optional<Bytes> raw;
                        if (backend) {
                            raw = backend->get_object(CloudObjectBackend::object_key(repo_id, oid));
                        } else {
                            raw = read_file_bytes(object_path(repo_id, oid));
                        }
                        if (!raw) {
                            add_corrupt(repo_id, "object", rev_hex_encode(oid), "missing object in closure");
                            continue;
                        }
                        if (rev_canonical_object_id(*raw) != oid) {
                            add_corrupt(repo_id, "object", rev_hex_encode(oid), "object SHA-256 hash mismatch");
                            continue;
                        }
                        sum.verified_objects += 1;
                    }
                }
            } catch (const ApiError& e) {
                if (is_transient_backend_error(e)) throw;
                add_corrupt(repo_id, "revision", rev_hex, e.what());
            } catch (const std::exception& e) {
                add_corrupt(repo_id, "revision", rev_hex, e.what());
            }
        }
    }
    return sum;
}

void RevSvcStore::finish_storage_op_locked(const forkfs::String& op_id,
                                           const forkfs::String& state,
                                           StorageState final_storage_state,
                                           const RecoverySummary& summary,
                                           const forkfs::String& err_code,
                                           const forkfs::String& err_msg) {
    auto it = operations_.find(op_id);
    if (it != operations_.end()) {
        it->second.state = state;
        it->second.storage_state = storage_state_to_string(final_storage_state);
        it->second.mount_generation = mount_generation_;
        it->second.incarnation_epoch = incarnation_epoch_;
        it->second.recovered_repositories = summary.recovered_repositories;
        it->second.verified_revisions = summary.verified_revisions;
        it->second.verified_objects = summary.verified_objects;
        it->second.corrupt_entries = summary.corrupt_entries;
        it->second.finished_at = format_rfc3339_utc(now_utc_seconds());
        it->second.error_code = err_code;
        it->second.error_message = err_msg;
    }
    if (active_op_id_ == op_id) {
        active_op_id_.clear();
    }
}

RevJson RevSvcStore::get_storage_status() {
    std::lock_guard lk(storage_mu_);
    RevJson::Object out;
    out["state"] = storage_state_to_string(storage_state_);
    if (storage_mode_.empty()) {
        out["mode"] = nullptr;
    } else {
        out["mode"] = storage_mode_;
    }

    if (active_profile_ && active_manifest_) {
        RevJson::Object be;
        be["profile"] = active_profile_->name;
        be["kind"] = active_profile_->kind;
        be["backend_id"] = active_manifest_->backend_id;
        be["format_version"] = active_manifest_->format_version;
        be["kms_key_fingerprint"] = active_manifest_->kms_key_fingerprint;
        out["backend"] = RevJson(std::move(be));
    } else if (storage_state_ == StorageState::Ready && !active_profile_) {
        RevJson::Object be;
        be["profile"] = "local-disk";
        be["kind"] = "local-disk";
        be["backend_id"] = nullptr;
        be["format_version"] = "local-v1";
        be["kms_key_fingerprint"] = nullptr;
        out["backend"] = RevJson(std::move(be));
    } else {
        out["backend"] = nullptr;
    }

    out["mount_generation"] = forkfs::to_string(mount_generation_);
    out["incarnation_epoch"] = forkfs::to_string(incarnation_epoch_);
    out["catalog_generation"] = forkfs::to_string(catalog_generation_);
    out["recovered_repositories"] = forkfs::to_string(recovered_repositories_);
    if (gc_grace_until_ > 0) {
        out["gc_grace_until"] = format_rfc3339_utc(gc_grace_until_);
    } else {
        out["gc_grace_until"] = nullptr;
    }
    if (active_op_id_.empty()) {
        out["active_operation_id"] = nullptr;
    } else {
        out["active_operation_id"] = active_op_id_;
    }
    if (last_verified_at_.empty()) {
        out["last_verified_at"] = nullptr;
    } else {
        out["last_verified_at"] = last_verified_at_;
    }
    if (degraded_reason_.empty()) {
        out["degraded_reason"] = nullptr;
    } else {
        out["degraded_reason"] = degraded_reason_;
    }
    return RevJson(std::move(out));
}

RevJson RevSvcStore::get_storage_operation(const forkfs::String& op_id) {
    if (op_id.empty() || op_id.size() > 128) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid operation_id");
    }
    std::lock_guard lk(storage_mu_);
    auto it = operations_.find(op_id);
    if (it == operations_.end()) {
        throw ApiError(404, "NOT_FOUND", "storage operation not found: " + op_id);
    }
    return it->second.to_json();
}

StoredResponse RevSvcStore::admin_storage_attach(const forkfs::String& principal_id,
                                                 const forkfs::String& idempotency_key,
                                                 const RevJson& body) {
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "admin storage attach");
    const auto& o = body.as_object();
    require_allowed_keys(o,
                         {"backend_profile", "expected_backend_id", "mode", "fencing_mode",
                          "recovery_pin_grace_seconds", "verify_level"},
                         "admin storage attach");

    forkfs::String profile_name = req_str(o, "backend_profile", "admin storage attach");
    forkfs::String expected_backend_id;
    if (auto it = o.find("expected_backend_id"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) {
            throw ApiError(400, "INVALID_ARGUMENT", "expected_backend_id must be 32-hex string or null");
        }
        expected_backend_id = it->second.as_string();
        if (!rev_hex_decode_16(expected_backend_id)) {
            throw ApiError(400, "INVALID_ARGUMENT", "invalid expected_backend_id (expected 32 lowercase hex)");
        }
    }

    forkfs::String mode = "read_write";
    if (auto it = o.find("mode"); it != o.end()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "mode must be string");
        mode = it->second.as_string();
    }
    if (mode != "read_write" && mode != "read_only") {
        throw ApiError(400, "INVALID_ARGUMENT", "mode must be read_write or read_only");
    }

    forkfs::String fencing_mode = "fail_if_active";
    if (auto it = o.find("fencing_mode"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "fencing_mode must be string");
        fencing_mode = it->second.as_string();
    }
    if (mode == "read_write" && fencing_mode != "fail_if_active" && fencing_mode != "takeover") {
        throw ApiError(400, "INVALID_ARGUMENT", "fencing_mode must be fail_if_active or takeover");
    }

    int64_t grace_s = 900;
    if (auto g = opt_u64_str(o, "recovery_pin_grace_seconds", "admin storage attach")) {
        if (*g > 86400) throw ApiError(400, "INVALID_ARGUMENT", "recovery_pin_grace_seconds must be 0..86400");
        grace_s = static_cast<int64_t>(*g);
    }

    forkfs::String verify_level = "catalog_only";
    if (auto it = o.find("verify_level"); it != o.end()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "verify_level must be string");
        verify_level = it->second.as_string();
    }
    if (verify_level != "catalog_only" && verify_level != "sample" && verify_level != "full_scrub") {
        throw ApiError(400, "INVALID_ARGUMENT", "verify_level must be catalog_only, sample, or full_scrub");
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String ikey = encode_tuple_key(principal_id, "POST:/v1/admin/storage/attach", idempotency_key);

    BackendProfile profile;
    forkfs::String op_id;
    std::shared_ptr<FileCloudBackend> backend;
    BackendManifest acquired_manifest;
    forkfs::String started_iso = format_rfc3339_utc(now_utc_seconds());

    std::lock_guard op_lk(op_mgmt_mu_);
    if (data_dir_lock_fd_ < 0) {
        throw ApiError(409, "INVALID_STATE",
                       "storage attach is disabled for an unlocked static read-only instance");
    }
    {
        std::lock_guard lk(storage_mu_);
        if (auto it = admin_idempotency_.find(ikey); it != admin_idempotency_.end()) {
            if (it->second.request_hash != req_hash) {
                throw ApiError(409, "IDEMPOTENCY_CONFLICT", "Idempotency-Key reused with different request payload");
            }
            return it->second.response;
        }
        if (!active_op_id_.empty()) {
            throw ApiError(409, "OPERATION_IN_PROGRESS", "another storage operation is already running");
        }
        if (in_flight_ops_ > 0) {
            throw ApiError(409, "OPERATION_IN_PROGRESS",
                           "cannot attach while requests from a prior mount are still draining");
        }
        if (storage_state_ != StorageState::Detached &&
            !(storage_state_ == StorageState::Degraded && !active_backend_)) {
            throw ApiError(409, "INVALID_STATE",
                           "attach requires detached storage state (current: " +
                               storage_state_to_string(storage_state_) + "); use remount or detach");
        }
        auto pit = cfg_.backend_profiles.find(profile_name);
        if (pit == cfg_.backend_profiles.end()) {
            throw ApiError(404, "NOT_FOUND", "unknown backend_profile: " + profile_name);
        }
        profile = pit->second;
    }
    join_op_thread();

    // Preflight manifest validation + writer epoch fencing synchronously so 409 BACKEND_MISMATCH,
    // 409 STORAGE_FENCED, and 500 BACKEND_CORRUPT fail fast without entering a broken state.
    backend = std::make_shared<FileCloudBackend>(profile);
    if (mode == "read_write") {
        acquired_manifest = backend->acquire_writer_epoch(
            instance_id_, fencing_mode, expected_backend_id, "", cfg_.writer_lease_ttl_seconds);
    } else {
        acquired_manifest = backend->validate_readonly_manifest(expected_backend_id, "");
    }

    StoredResponse resp;
    {
        std::lock_guard lk(storage_mu_);
        if (!active_op_id_.empty() || in_flight_ops_ > 0) {
            throw ApiError(409, "OPERATION_IN_PROGRESS", "another storage operation or prior mount request is active");
        }
        op_id = "op_" + rev_random_hex(12);
        storage_state_ = StorageState::Attaching;
        mount_session_id_ += 1;
        storage_mode_ = mode;
        active_profile_ = profile;
        active_manifest_ = acquired_manifest;
        degraded_reason_.clear();
        degraded_fenced_ = false;
        degraded_corrupt_ = false;
        active_op_id_ = op_id;

        StorageOperation op;
        op.operation_id = op_id;
        op.kind = "attach";
        op.state = "running";
        op.storage_state = "attaching";
        op.mount_generation = mount_generation_;
        op.incarnation_epoch = acquired_manifest.incarnation_epoch;
        op.started_at = started_iso;
        operations_[op_id] = op;
        operation_order_.push_back(op_id);
        while (operation_order_.size() > 256) {
            operations_.erase(operation_order_.front());
            operation_order_.pop_front();
        }

        RevJson::Object body_obj;
        body_obj["operation_id"] = op_id;
        body_obj["kind"] = "attach";
        body_obj["state"] = "running";
        body_obj["storage_state"] = "attaching";
        body_obj["started_at"] = started_iso;

        resp.http_status = 202;
        resp.content_type = "application/json";
        resp.body = str_to_bytes(rev_serialize_json(RevJson(std::move(body_obj))));
        resp.extra_headers["Location"] = "/v1/admin/storage/operations/" + op_id;
        admin_idempotency_[ikey] = AdminIdempotencyRecord{req_hash, resp};
    }

    op_thread_ = std::thread([this, op_id, backend, acquired_manifest, mode, grace_s, verify_level]() {
        try {
            if (cfg_.remount_delay_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.remount_delay_ms));
            }
            {
                std::lock_guard lk(storage_mu_);
                storage_state_ = StorageState::Recovering;
                if (auto it = operations_.find(op_id); it != operations_.end()) {
                    it->second.storage_state = "recovering";
                }
            }
            RecoverySummary sum = recover_from_cloud_backend(backend, acquired_manifest,
                                                             /*wipe_object_cache=*/true, verify_level);
            std::lock_guard lk(storage_mu_);
            active_backend_ = backend;
            active_manifest_ = acquired_manifest;
            storage_mode_ = mode;
            mount_generation_ += 1;
            incarnation_epoch_ = acquired_manifest.incarnation_epoch;
            catalog_generation_ = acquired_manifest.catalog_generation;
            recovered_repositories_ = sum.recovered_repositories;
            int64_t now = now_utc_seconds();
            gc_grace_until_ = now + grace_s;
            last_verified_at_ = format_rfc3339_utc(now);
            storage_state_ = StorageState::Ready;
            finish_storage_op_locked(op_id, "succeeded", StorageState::Ready, sum);
        } catch (const ApiError& e) {
            std::lock_guard lk(storage_mu_);
            storage_state_ = StorageState::Degraded;
            degraded_reason_ = e.what();
            degraded_fenced_ = (e.code == "STORAGE_FENCED");
            degraded_corrupt_ = (e.code == "BACKEND_CORRUPT");
            active_backend_.reset();
            finish_storage_op_locked(op_id, "failed", StorageState::Degraded, {}, e.code, e.what());
        } catch (const std::exception& e) {
            std::lock_guard lk(storage_mu_);
            storage_state_ = StorageState::Degraded;
            degraded_reason_ = e.what();
            active_backend_.reset();
            finish_storage_op_locked(op_id, "failed", StorageState::Degraded, {}, "INTEGRITY_ERROR", e.what());
        }
    });

    return resp;
}

StoredResponse RevSvcStore::admin_storage_remount(const forkfs::String& principal_id,
                                                  const forkfs::String& idempotency_key,
                                                  const RevJson& body) {
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "admin storage remount");
    const auto& o = body.as_object();
    require_allowed_keys(o,
                         {"backend_profile", "expected_backend_id", "mode", "fencing_mode",
                          "drain_timeout_seconds", "recovery_pin_grace_seconds", "verify_level",
                          "rebuild_local_index"},
                         "admin storage remount");

    forkfs::String profile_name = req_str(o, "backend_profile", "admin storage remount");
    forkfs::String expected_backend_id;
    if (auto it = o.find("expected_backend_id"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) {
            throw ApiError(400, "INVALID_ARGUMENT", "expected_backend_id must be 32-hex string or null");
        }
        expected_backend_id = it->second.as_string();
        if (!rev_hex_decode_16(expected_backend_id)) {
            throw ApiError(400, "INVALID_ARGUMENT", "invalid expected_backend_id (expected 32 lowercase hex)");
        }
    }

    forkfs::String mode = "read_write";
    if (auto it = o.find("mode"); it != o.end()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "mode must be string");
        mode = it->second.as_string();
    }
    if (mode != "read_write" && mode != "read_only") {
        throw ApiError(400, "INVALID_ARGUMENT", "mode must be read_write or read_only");
    }

    forkfs::String fencing_mode = "fail_if_active";
    if (auto it = o.find("fencing_mode"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "fencing_mode must be string");
        fencing_mode = it->second.as_string();
    }
    if (mode == "read_write" && fencing_mode != "fail_if_active" && fencing_mode != "takeover") {
        throw ApiError(400, "INVALID_ARGUMENT", "fencing_mode must be fail_if_active or takeover");
    }

    int64_t drain_timeout_s = 30;
    if (auto d = opt_u64_str(o, "drain_timeout_seconds", "admin storage remount")) {
        if (*d > 3600) throw ApiError(400, "INVALID_ARGUMENT", "drain_timeout_seconds must be 0..3600");
        drain_timeout_s = static_cast<int64_t>(*d);
    }

    int64_t grace_s = 900;
    if (auto g = opt_u64_str(o, "recovery_pin_grace_seconds", "admin storage remount")) {
        if (*g > 86400) throw ApiError(400, "INVALID_ARGUMENT", "recovery_pin_grace_seconds must be 0..86400");
        grace_s = static_cast<int64_t>(*g);
    }

    forkfs::String verify_level = "catalog_only";
    if (auto it = o.find("verify_level"); it != o.end()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "verify_level must be string");
        verify_level = it->second.as_string();
    }
    if (verify_level != "catalog_only" && verify_level != "sample" && verify_level != "full_scrub") {
        throw ApiError(400, "INVALID_ARGUMENT", "verify_level must be catalog_only, sample, or full_scrub");
    }

    bool rebuild_local_index = false;
    if (auto it = o.find("rebuild_local_index"); it != o.end()) {
        if (!it->second.is_bool()) throw ApiError(400, "INVALID_ARGUMENT", "rebuild_local_index must be boolean");
        rebuild_local_index = it->second.as_bool();
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String ikey = encode_tuple_key(principal_id, "POST:/v1/admin/storage/remount", idempotency_key);

    BackendProfile target_profile;
    StorageState prev_state = StorageState::Ready;
    forkfs::String prev_mode;
    std::shared_ptr<CloudObjectBackend> old_backend;
    uint64_t old_epoch = 0;
    forkfs::String old_backend_id;

    std::lock_guard op_lk(op_mgmt_mu_);
    if (data_dir_lock_fd_ < 0) {
        throw ApiError(409, "INVALID_STATE",
                       "storage remount is disabled for an unlocked static read-only instance");
    }
    {
        std::lock_guard lk(storage_mu_);
        if (auto it = admin_idempotency_.find(ikey); it != admin_idempotency_.end()) {
            if (it->second.request_hash != req_hash) {
                throw ApiError(409, "IDEMPOTENCY_CONFLICT", "Idempotency-Key reused with different request payload");
            }
            return it->second.response;
        }
        if (!active_op_id_.empty()) {
            throw ApiError(409, "OPERATION_IN_PROGRESS", "another storage operation is already running");
        }
        if (storage_state_ != StorageState::Ready && storage_state_ != StorageState::Degraded) {
            throw ApiError(409, "INVALID_STATE",
                           "remount requires ready or degraded state (current: " +
                               storage_state_to_string(storage_state_) + ")");
        }
        auto pit = cfg_.backend_profiles.find(profile_name);
        if (pit == cfg_.backend_profiles.end()) {
            throw ApiError(404, "NOT_FOUND", "unknown backend_profile: " + profile_name);
        }
        target_profile = pit->second;
        prev_state = storage_state_;
        prev_mode = storage_mode_;
        old_backend = active_backend_;
        old_epoch = incarnation_epoch_;
        if (active_manifest_) old_backend_id = active_manifest_->backend_id;
    }
    join_op_thread();

    // Preflight target manifest + expected_backend_id + fail_if_active BEFORE disrupting current mount!
    auto target_backend = std::make_shared<FileCloudBackend>(target_profile);
    BackendManifest preflight = target_backend->validate_readonly_manifest(expected_backend_id, "");
    if (mode == "read_write" && fencing_mode == "fail_if_active") {
        int64_t now = now_utc_seconds();
        if (!preflight.active_writer_id.empty() && preflight.active_writer_id != instance_id_ &&
            preflight.active_writer_lease_until > now) {
            throw ApiError(409, "STORAGE_FENCED",
                           "target cloud backend is actively held by writer instance " + preflight.active_writer_id);
        }
    }

    forkfs::String op_id;
    forkfs::String started_iso = format_rfc3339_utc(now_utc_seconds());
    StoredResponse resp;
    {
        std::lock_guard lk(storage_mu_);
        // Re-read live mount state after unlocked preflight so any degradation that occurred
        // during preflight is preserved (preventing stale checkpointing or masking Degraded).
        if (!active_op_id_.empty()) {
            throw ApiError(409, "OPERATION_IN_PROGRESS", "another storage operation is already running");
        }
        if (storage_state_ != StorageState::Ready && storage_state_ != StorageState::Degraded) {
            throw ApiError(409, "INVALID_STATE",
                           "remount requires ready or degraded state (current: " +
                               storage_state_to_string(storage_state_) + ")");
        }
        prev_state = storage_state_;
        prev_mode = storage_mode_;
        old_backend = active_backend_;
        old_epoch = incarnation_epoch_;
        old_backend_id = active_manifest_ ? active_manifest_->backend_id : forkfs::String{};

        op_id = "op_" + rev_random_hex(12);
        storage_state_ = StorageState::Draining;
        active_op_id_ = op_id;

        StorageOperation op;
        op.operation_id = op_id;
        op.kind = "remount";
        op.state = "running";
        op.storage_state = "draining";
        op.mount_generation = mount_generation_;
        op.incarnation_epoch = incarnation_epoch_;
        op.started_at = started_iso;
        operations_[op_id] = op;
        operation_order_.push_back(op_id);
        while (operation_order_.size() > 256) {
            operations_.erase(operation_order_.front());
            operation_order_.pop_front();
        }

        RevJson::Object body_obj;
        body_obj["operation_id"] = op_id;
        body_obj["kind"] = "remount";
        body_obj["state"] = "running";
        body_obj["storage_state"] = "draining";
        body_obj["started_at"] = started_iso;

        resp.http_status = 202;
        resp.content_type = "application/json";
        resp.body = str_to_bytes(rev_serialize_json(RevJson(std::move(body_obj))));
        resp.extra_headers["Location"] = "/v1/admin/storage/operations/" + op_id;
        admin_idempotency_[ikey] = AdminIdempotencyRecord{req_hash, resp};
    }

    op_thread_ = std::thread([this, op_id, target_profile, target_backend, expected_backend_id, mode,
                              fencing_mode, drain_timeout_s, grace_s, verify_level, rebuild_local_index,
                              prev_state, prev_mode, old_backend, old_epoch, old_backend_id]() {
        try {
            // 1. Drain in-flight data-plane operations; abort cleanly on timeout so we NEVER
            // snapshot partial local state or wipe/rebuild files while a request is still running.
            // Also recheck live storage_state_ after draining: if an in-flight request degraded the
            // mount during drain, skip checkpointing so we never advance the checkpoint watermark
            // past a committed cloud journal entry that failed local materialization.
            bool healthy_after_drain = false;
            {
                std::unique_lock lk(storage_mu_);
                bool drained = drain_cv_.wait_for(lk, std::chrono::seconds(drain_timeout_s),
                                                  [&] { return in_flight_ops_ == 0; });
                if (!drained) {
                    StorageState restore_state =
                        (storage_state_ == StorageState::Draining) ? prev_state : storage_state_;
                    storage_state_ = restore_state;
                    finish_storage_op_locked(op_id, "failed", restore_state, {},
                                             "DRAIN_TIMEOUT",
                                             "in-flight requests did not drain within drain_timeout_seconds");
                    return;
                }
                healthy_after_drain = (storage_state_ == StorageState::Draining);
            }

            // 2. Best-effort flush catalog checkpoint & release old writer lease ONLY if mount
            // remained healthy through the entire drain.
            if (healthy_after_drain && prev_state == StorageState::Ready && prev_mode == "read_write" && old_backend) {
                try {
                    flush_cloud_checkpoint_locked_drain(old_backend, old_epoch, /*release_writer_lease=*/true);
                } catch (...) {
                    // If old backend was revoked/fenced, proceed with safe remount to rotated/new profile.
                }
            }

            // 3. Transition draining -> detached -> attaching.
            {
                std::lock_guard lk(storage_mu_);
                active_backend_.reset();
                mount_session_id_ += 1;
                storage_state_ = StorageState::Attaching;
                if (auto it = operations_.find(op_id); it != operations_.end()) {
                    it->second.storage_state = "attaching";
                }
            }

            if (cfg_.remount_delay_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.remount_delay_ms));
            }

            // 4. Acquire new writer epoch or validate readonly manifest.
            BackendManifest new_manifest =
                (mode == "read_write")
                    ? target_backend->acquire_writer_epoch(instance_id_, fencing_mode, expected_backend_id, "",
                                                           cfg_.writer_lease_ttl_seconds)
                    : target_backend->validate_readonly_manifest(expected_backend_id, "");

            // 5. Recovering state.
            {
                std::lock_guard lk(storage_mu_);
                storage_state_ = StorageState::Recovering;
                active_profile_ = target_profile;
                active_manifest_ = new_manifest;
                if (auto it = operations_.find(op_id); it != operations_.end()) {
                    it->second.storage_state = "recovering";
                }
            }

            bool wipe_cache = rebuild_local_index || (old_backend_id != new_manifest.backend_id);
            RecoverySummary sum = recover_from_cloud_backend(target_backend, new_manifest, wipe_cache, verify_level);

            // 6. Enter Ready with incremented mount_generation and fresh GC grace window.
            std::lock_guard lk(storage_mu_);
            active_backend_ = target_backend;
            active_profile_ = target_profile;
            active_manifest_ = new_manifest;
            storage_mode_ = mode;
            mount_generation_ += 1;
            incarnation_epoch_ = new_manifest.incarnation_epoch;
            catalog_generation_ = new_manifest.catalog_generation;
            recovered_repositories_ = sum.recovered_repositories;
            int64_t now = now_utc_seconds();
            gc_grace_until_ = now + grace_s;
            last_verified_at_ = format_rfc3339_utc(now);
            degraded_reason_.clear();
            degraded_fenced_ = false;
            degraded_corrupt_ = false;
            storage_state_ = StorageState::Ready;
            finish_storage_op_locked(op_id, "succeeded", StorageState::Ready, sum);
        } catch (const ApiError& e) {
            std::lock_guard lk(storage_mu_);
            storage_state_ = StorageState::Degraded;
            degraded_reason_ = e.what();
            degraded_fenced_ = (e.code == "STORAGE_FENCED");
            degraded_corrupt_ = (e.code == "BACKEND_CORRUPT");
            active_backend_.reset();
            finish_storage_op_locked(op_id, "failed", StorageState::Degraded, {}, e.code, e.what());
        } catch (const std::exception& e) {
            std::lock_guard lk(storage_mu_);
            storage_state_ = StorageState::Degraded;
            degraded_reason_ = e.what();
            active_backend_.reset();
            finish_storage_op_locked(op_id, "failed", StorageState::Degraded, {}, "INTEGRITY_ERROR", e.what());
        }
    });

    return resp;
}

StoredResponse RevSvcStore::admin_storage_detach(const forkfs::String& principal_id,
                                                 const forkfs::String& idempotency_key,
                                                 const RevJson& body) {
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "admin storage detach");
    const auto& o = body.as_object();
    require_allowed_keys(o, {"drain_timeout_seconds", "force"}, "admin storage detach");

    int64_t drain_timeout_s = 30;
    if (auto d = opt_u64_str(o, "drain_timeout_seconds", "admin storage detach")) {
        if (*d > 3600) throw ApiError(400, "INVALID_ARGUMENT", "drain_timeout_seconds must be 0..3600");
        drain_timeout_s = static_cast<int64_t>(*d);
    }
    bool force = false;
    if (auto it = o.find("force"); it != o.end()) {
        if (!it->second.is_bool()) throw ApiError(400, "INVALID_ARGUMENT", "force must be boolean");
        force = it->second.as_bool();
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String ikey = encode_tuple_key(principal_id, "POST:/v1/admin/storage/detach", idempotency_key);

    std::lock_guard op_lk(op_mgmt_mu_);
    if (data_dir_lock_fd_ < 0) {
        throw ApiError(409, "INVALID_STATE",
                       "storage detach is disabled for an unlocked static read-only instance");
    }

    StorageState prev_state = StorageState::Detached;
    forkfs::String prev_mode;
    std::shared_ptr<CloudObjectBackend> old_backend;
    uint64_t old_epoch = 0;
    forkfs::String op_id;
    forkfs::String started_iso = format_rfc3339_utc(now_utc_seconds());

    {
        std::unique_lock lk(storage_mu_);
        if (auto it = admin_idempotency_.find(ikey); it != admin_idempotency_.end()) {
            if (it->second.request_hash != req_hash) {
                throw ApiError(409, "IDEMPOTENCY_CONFLICT", "Idempotency-Key reused with different request payload");
            }
            return it->second.response;
        }
        if (!active_op_id_.empty()) {
            throw ApiError(409, "OPERATION_IN_PROGRESS", "another storage operation is already running");
        }
        if (storage_state_ == StorageState::Detached) {
            op_id = "op_" + rev_random_hex(12);
            StorageOperation op;
            op.operation_id = op_id;
            op.kind = "detach";
            op.state = "succeeded";
            op.storage_state = "detached";
            op.mount_generation = mount_generation_;
            op.incarnation_epoch = incarnation_epoch_;
            op.started_at = started_iso;
            op.finished_at = started_iso;
            operations_[op_id] = op;
            operation_order_.push_back(op_id);
            StoredResponse resp;
            resp.http_status = 200;
            resp.content_type = "application/json";
            resp.body = str_to_bytes(rev_serialize_json(op.to_json()));
            admin_idempotency_[ikey] = AdminIdempotencyRecord{req_hash, resp};
            return resp;
        }
        if (storage_state_ == StorageState::Degraded && !force) {
            throw ApiError(409, "INVALID_STATE",
                           "cannot gracefully detach degraded storage without force=true");
        }
        prev_state = storage_state_;
        prev_mode = storage_mode_;
        old_backend = active_backend_;
        old_epoch = incarnation_epoch_;
        storage_state_ = StorageState::Draining;
        if (force) {
            // Immediately invalidate active mount session so in-flight writes fail closed
            // before touching cloud or local state even if force=true bypasses drain timeout.
            mount_session_id_ += 1;
        }

        bool drained = drain_cv_.wait_for(lk, std::chrono::seconds(drain_timeout_s),
                                          [&] { return in_flight_ops_ == 0; });
        if (!drained && !force) {
            if (storage_state_ == StorageState::Draining) {
                storage_state_ = prev_state;
            }
            throw ApiError(409, "DRAIN_TIMEOUT", "in-flight requests did not drain within drain_timeout_seconds");
        }
        if (!force && storage_state_ != StorageState::Draining) {
            // An in-flight write degraded the mount during drain; refuse to flush stale local state.
            throw ApiError(409, "INVALID_STATE",
                           "storage degraded while draining; pass force=true to detach without checkpointing");
        }
        if (!force) {
            mount_session_id_ += 1;
        }
    }
    join_op_thread();

    if (!force && prev_state == StorageState::Ready && prev_mode == "read_write" && old_backend) {
        try {
            flush_cloud_checkpoint_locked_drain(old_backend, old_epoch, /*release_writer_lease=*/true);
        } catch (const ApiError& e) {
            std::lock_guard lk(storage_mu_);
            if (e.code == "STORAGE_FENCED") {
                storage_state_ = StorageState::Degraded;
                degraded_reason_ = e.what();
                degraded_fenced_ = true;
            } else {
                storage_state_ = prev_state;
            }
            throw ApiError(409, e.code == "STORAGE_FENCED" ? "STORAGE_FENCED" : "DETACH_FLUSH_FAILED",
                           "failed to flush final catalog checkpoint during detach: " + forkfs::String(e.what()));
        }
    }

    record_existing_pins_expired();
    {
        std::lock_guard rlk(repos_mu_);
        repos_.clear();
    }

    std::lock_guard lk(storage_mu_);
    active_backend_.reset();
    active_profile_.reset();
    active_manifest_.reset();
    storage_mode_.clear();
    gc_grace_until_ = 0;
    degraded_reason_.clear();
    degraded_fenced_ = false;
    degraded_corrupt_ = false;
    storage_state_ = StorageState::Detached;

    op_id = "op_" + rev_random_hex(12);
    StorageOperation op;
    op.operation_id = op_id;
    op.kind = "detach";
    op.state = "succeeded";
    op.storage_state = "detached";
    op.mount_generation = mount_generation_;
    op.incarnation_epoch = incarnation_epoch_;
    op.started_at = started_iso;
    op.finished_at = format_rfc3339_utc(now_utc_seconds());
    operations_[op_id] = op;
    operation_order_.push_back(op_id);
    while (operation_order_.size() > 256) {
        operations_.erase(operation_order_.front());
        operation_order_.pop_front();
    }

    StoredResponse resp;
    resp.http_status = 200;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(rev_serialize_json(op.to_json()));
    resp.extra_headers["Location"] = "/v1/admin/storage/operations/" + op_id;
    admin_idempotency_[ikey] = AdminIdempotencyRecord{req_hash, resp};
    return resp;
}

StoredResponse RevSvcStore::admin_storage_verify(const forkfs::String& principal_id,
                                                 const forkfs::String& idempotency_key,
                                                 const RevJson& body) {
    if (!is_valid_idempotency_key(idempotency_key)) {
        throw ApiError(400, "INVALID_ARGUMENT", "missing or invalid Idempotency-Key header");
    }
    require_json_object(body, "admin storage verify");
    const auto& o = body.as_object();
    require_allowed_keys(o, {"scope", "repository_id", "level"}, "admin storage verify");

    forkfs::String scope = "all";
    if (auto it = o.find("scope"); it != o.end()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "scope must be string");
        scope = it->second.as_string();
    }
    if (scope != "all" && scope != "repository") {
        throw ApiError(400, "INVALID_ARGUMENT", "scope must be all or repository");
    }

    forkfs::String repo_filter;
    if (auto it = o.find("repository_id"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "repository_id must be string");
        repo_filter = it->second.as_string();
        (void)parse_repo_id(repo_filter);
    }
    if (scope == "repository" && repo_filter.empty()) {
        throw ApiError(400, "INVALID_ARGUMENT", "scope=repository requires repository_id");
    }

    forkfs::String level = "catalog_only";
    if (auto it = o.find("level"); it != o.end()) {
        if (!it->second.is_string()) throw ApiError(400, "INVALID_ARGUMENT", "level must be string");
        level = it->second.as_string();
    }
    if (level != "catalog_only" && level != "sample" && level != "full_scrub") {
        throw ApiError(400, "INVALID_ARGUMENT", "level must be catalog_only, sample, or full_scrub");
    }

    forkfs::String req_hash = rev_hex_encode(rev_sha256(rev_serialize_json(body)));
    forkfs::String ikey = encode_tuple_key(principal_id, "POST:/v1/admin/storage/verify", idempotency_key);

    std::lock_guard op_lk(op_mgmt_mu_);

    std::shared_ptr<CloudObjectBackend> backend;
    forkfs::String op_id;
    forkfs::String started_iso = format_rfc3339_utc(now_utc_seconds());
    StoredResponse resp;

    {
        std::lock_guard lk(storage_mu_);
        if (auto it = admin_idempotency_.find(ikey); it != admin_idempotency_.end()) {
            if (it->second.request_hash != req_hash) {
                throw ApiError(409, "IDEMPOTENCY_CONFLICT", "Idempotency-Key reused with different request payload");
            }
            return it->second.response;
        }
        if (!active_op_id_.empty()) {
            throw ApiError(409, "OPERATION_IN_PROGRESS", "another storage operation is already running");
        }
        if (storage_state_ == StorageState::Detached) {
            throw ApiError(503, "STORAGE_DETACHED", "cannot verify detached storage", true, std::nullopt, 5);
        }
        if (storage_state_ != StorageState::Ready && storage_state_ != StorageState::Degraded) {
            throw ApiError(409, "INVALID_STATE",
                           "verify requires ready or degraded storage state");
        }
    }
    join_op_thread();
    {
        std::lock_guard lk(storage_mu_);
        backend = active_backend_;
        op_id = "op_" + rev_random_hex(12);
        active_op_id_ = op_id;

        StorageOperation op;
        op.operation_id = op_id;
        op.kind = "verify";
        op.state = "running";
        op.storage_state = storage_state_to_string(storage_state_);
        op.mount_generation = mount_generation_;
        op.incarnation_epoch = incarnation_epoch_;
        op.started_at = started_iso;
        operations_[op_id] = op;
        operation_order_.push_back(op_id);
        while (operation_order_.size() > 256) {
            operations_.erase(operation_order_.front());
            operation_order_.pop_front();
        }

        RevJson::Object body_obj;
        body_obj["operation_id"] = op_id;
        body_obj["kind"] = "verify";
        body_obj["state"] = "running";
        body_obj["storage_state"] = storage_state_to_string(storage_state_);
        body_obj["started_at"] = started_iso;

        resp.http_status = 202;
        resp.content_type = "application/json";
        resp.body = str_to_bytes(rev_serialize_json(RevJson(std::move(body_obj))));
        resp.extra_headers["Location"] = "/v1/admin/storage/operations/" + op_id;
        admin_idempotency_[ikey] = AdminIdempotencyRecord{req_hash, resp};
    }

    op_thread_ = std::thread([this, op_id, backend, scope, repo_filter, level]() {
        try {
            RecoverySummary sum = verify_storage_consistency(backend, scope, repo_filter, level);
            std::lock_guard lk(storage_mu_);
            if (!sum.corrupt_entries.empty()) {
                storage_state_ = StorageState::Degraded;
                degraded_corrupt_ = true;
                degraded_reason_ = "storage verify detected " + forkfs::to_string(sum.corrupt_entries.size()) +
                                   " corrupt entries";
                finish_storage_op_locked(op_id, "failed", StorageState::Degraded, sum,
                                         "BACKEND_CORRUPT", degraded_reason_);
            } else {
                last_verified_at_ = format_rfc3339_utc(now_utc_seconds());
                finish_storage_op_locked(op_id, "succeeded", storage_state_, sum);
            }
        } catch (const ApiError& e) {
            std::lock_guard lk(storage_mu_);
            finish_storage_op_locked(op_id, "failed", storage_state_, {}, e.code, e.what());
        } catch (const std::exception& e) {
            std::lock_guard lk(storage_mu_);
            finish_storage_op_locked(op_id, "failed", storage_state_, {}, "INTEGRITY_ERROR", e.what());
        }
    });

    return resp;
}

} // namespace forkfs::revsvc
