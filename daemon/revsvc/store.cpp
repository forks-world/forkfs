#include "revsvc/store.h"
#include "filesystem_limits.h"

#include <algorithm>
#include <cerrno>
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

RevSvcStore::RevSvcStore(StoreConfig cfg) : cfg_(std::move(cfg)) {
    if (cfg_.data_dir.empty()) {
        throw std::invalid_argument("RevSvcStore requires non-empty data_dir");
    }
    if (!cfg_.read_only) {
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
            recover_pending_transactions();
        } catch (...) {
            release_data_dir_lock();
            throw;
        }
    }
}

RevSvcStore::~RevSvcStore() {
    release_data_dir_lock();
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
    if (cfg_.read_only) {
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

std::optional<Bytes> RevSvcStore::read_committed_object(const forkfs::String& repo_id, const ObjectId& oid) const {
    auto raw = read_file_bytes(object_path(repo_id, oid));
    if (!raw) return std::nullopt;
    if (rev_canonical_object_id(*raw) != oid) {
        throw ApiError(500, "INTEGRITY_ERROR", "stored object hash mismatch for " + rev_hex_encode(oid));
    }
    return raw;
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
    const ObjectId& rev_id) {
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
        auto raw = read_file_bytes(inventory_path(repo_id, nh));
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
    const ObjectId& rev_id) {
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
        auto raw = read_file_bytes(inventory_path(repo_id, nh));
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
    storage["mode"] = cfg_.read_only ? "read_only" : "read_write";
    storage["mount_generation"] = "1";
    storage["server_incarnation"] = "1";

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
    (void)parse_repo_id(repo_id);
    require_writable();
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

    auto tdir = tx_dir(repo_id);
    auto tfile = tdir / std::string_view(forkfs::to_string(new_gen) + "_" + receipt_id + ".json");
    write_json_file(tfile, RevJson(tx_obj));
    st->has_pending_tx = true;
    apply_cas_tx(repo_id, tx_obj);
    remove_tx_file_durable(tfile);
    st->has_pending_tx = false;

    StoredResponse resp;
    resp.http_status = 200;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(resp_body_str);
    return resp;
}

RevJson RevSvcStore::get_receipt_by_id(const forkfs::String& repo_id, const forkfs::String& receipt_id) {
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
    (void)parse_repo_id(repo_id);
    require_writable();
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
    forkfs::String upload_id = "upl_" + rev_random_hex(12);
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
    (void)parse_repo_id(repo_id);
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto j = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!j || !j->is_object()) throw ApiError(404, "NOT_FOUND", "upload not found: " + upload_id);
    auto o = j->as_object();
    if (o.at("state").as_string() == "open") {
        auto exp = parse_rfc3339_utc_seconds(o.at("expires_at").as_string());
        if (exp && now_utc_seconds() >= *exp) {
            o["state"] = "expired";
            RevJson updated(std::move(o));
            if (!cfg_.read_only) {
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
    (void)parse_repo_id(repo_id);
    require_writable();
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
    if (!j || !j->is_object()) throw ApiError(404, "NOT_FOUND", "upload not found");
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
    (void)parse_repo_id(repo_id);
    require_writable();
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto j = read_json_file(upload_meta_path(repo_id, upload_id));
    if (!j || !j->is_object()) throw ApiError(404, "NOT_FOUND", "upload not found");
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
    (void)parse_repo_id(repo_id);
    require_writable();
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
    if (!uj || !uj->is_object()) throw ApiError(404, "NOT_FOUND", "upload not found");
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
    RepoIdBytes repo_bytes = parse_repo_id(repo_id);
    require_writable();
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
    if (!uj || !uj->is_object()) throw ApiError(404, "NOT_FOUND", "upload not found");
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
    (void)parse_repo_id(repo_id);
    require_writable();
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
    if (!uj || !uj->is_object()) throw ApiError(404, "NOT_FOUND", "upload not found");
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
        return read_committed_object(repo_id, oid);
    };
    auto parent_ok = [&](const ObjectId& parent_id) -> bool {
        return is_revision_verified(repo_id, parent_id);
    };

    ValidatedClosure closure;
    try {
        closure = validate_closure(*rev_id, lookup, parent_ok, exp_count, exp_bytes);
    } catch (const ApiError& e) {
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

    // Persist all staged objects in the validated closure to committed object store atomically.
    for (const auto& entry : closure.sorted_entries) {
        if (!std::filesystem::exists(object_path(repo_id, entry.object_id))) {
            auto sp = stage_dir / std::string_view(rev_hex_encode(entry.object_id));
            auto raw = read_file_bytes(sp);
            if (!raw) {
                throw ApiError(500, "INTEGRITY_ERROR", "staged object vanished during commit");
            }
            write_committed_object(repo_id, entry.object_id, *raw);
        }
    }

    // Build and persist deterministic FFIN0001 Merkle inventory tree.
    RevBuiltInventoryTree inv = rev_build_inventory_tree(closure.sorted_entries, cfg_.inventory_leaf_limit);
    std::set<ObjectId> inv_node_hashes;
    for (const auto& [nh, nbytes] : inv.nodes) {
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
    write_json_file(revision_path(repo_id, *rev_id), meta_j);

    // Scope caches are populated lazily on read under bounded LRU limits rather than retaining
    // every published revision's closure permanently in memory.

    uo["state"] = "committed";
    uo["revision"] = meta_j;
    write_json_file(upload_meta_path(repo_id, upload_id), RevJson(std::move(uo)));
    std::error_code ec;
    std::filesystem::remove_all(stage_dir, ec);

    RevJson::Object out;
    out["upload_id"] = upload_id;
    out["revision_id"] = rev_hex;
    out["state"] = "committed";
    out["revision"] = std::move(meta_j);

    StoredResponse resp;
    resp.http_status = 200;
    resp.content_type = "application/json";
    resp.body = str_to_bytes(rev_serialize_json(RevJson(std::move(out))));
    save_idempotency(repo_id, principal_id, scope_key, idempotency_key, req_hash, resp);
    return resp;
}

// ==================== Revisions, Ancestry, Inventory, Batch-Get ====================

RevJson RevSvcStore::get_revision_meta(const forkfs::String& repo_id, const forkfs::String& rev_hex) {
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
    (void)parse_repo_id(repo_id);
    auto rev_id = rev_hex_decode_32(rev_hex);
    auto node_id = rev_hex_decode_32(node_hex);
    if (!rev_id || !node_id) {
        throw ApiError(400, "INVALID_ARGUMENT", "invalid revision_id or node_hash");
    }
    auto st = repo_state(repo_id);
    auto inv_nodes = load_inventory_nodes(*st, repo_id, *rev_id);
    if (!std::binary_search(inv_nodes->begin(), inv_nodes->end(), *node_id)) {
        throw ApiError(403, "OBJECT_NOT_IN_SCOPE",
                       "inventory node does not belong to revision " + rev_hex);
    }
    auto raw = read_file_bytes(inventory_path(repo_id, *node_id));
    if (!raw) throw ApiError(500, "INTEGRITY_ERROR", "inventory node missing on disk");
    return *raw;
}

Bytes RevSvcStore::batch_get_objects(const forkfs::String& repo_id, const RevJson& body) {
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
        auto pj = read_json_file(pin_path(repo_id, scope_id));
        if (!pj || !pj->is_object()) throw ApiError(404, "NOT_FOUND", "pin not found: " + scope_id);
        auto po = pj->as_object();
        forkfs::String pstate = po.at("state").as_string();
        if (pstate == "expired" || pstate == "released") {
            throw ApiError(410, "PIN_EXPIRED", "pin is no longer active");
        }
        auto exp = parse_rfc3339_utc_seconds(po.at("expires_at").as_string());
        if (exp && now_utc_seconds() >= *exp) {
            po["state"] = "expired";
            if (!cfg_.read_only) write_json_file(pin_path(repo_id, scope_id), RevJson(std::move(po)));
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
        scopes.push_back(load_object_scope(*st, repo_id, r));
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
        auto payload = read_committed_object(repo_id, oid);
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
    (void)parse_repo_id(repo_id);
    require_writable();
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
    forkfs::String pin_id = "pin_" + rev_random_hex(12);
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

    RevJson pin_j(std::move(pin));
    forkfs::String resp_body_str = rev_serialize_json(pin_j);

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
    (void)parse_repo_id(repo_id);
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto j = read_json_file(pin_path(repo_id, pin_id));
    if (!j || !j->is_object()) throw ApiError(404, "NOT_FOUND", "pin not found: " + pin_id);
    auto o = j->as_object();
    if (o.at("state").as_string() == "active") {
        auto exp = parse_rfc3339_utc_seconds(o.at("expires_at").as_string());
        if (exp && now_utc_seconds() >= *exp) {
            o["state"] = "expired";
            RevJson updated(std::move(o));
            if (!cfg_.read_only) write_json_file(pin_path(repo_id, pin_id), updated);
            return updated;
        }
    }
    return *j;
}

RevJson RevSvcStore::renew_pin(const forkfs::String& repo_id,
                               const forkfs::String& pin_id,
                               const RevJson& body) {
    (void)parse_repo_id(repo_id);
    require_writable();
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
    auto j = read_json_file(pin_path(repo_id, pin_id));
    if (!j || !j->is_object()) throw ApiError(404, "NOT_FOUND", "pin not found: " + pin_id);
    auto o = j->as_object();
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
    RevJson updated(std::move(o));
    write_json_file(pin_path(repo_id, pin_id), updated);
    return updated;
}

RevJson RevSvcStore::delete_pin(const forkfs::String& repo_id, const forkfs::String& pin_id) {
    (void)parse_repo_id(repo_id);
    require_writable();
    auto st = repo_state(repo_id);
    std::lock_guard lock(st->mu);
    if (st->has_pending_tx) {
        recover_repo_pending_transactions_locked(*st, repo_id);
    }
    auto j = read_json_file(pin_path(repo_id, pin_id));
    if (!j || !j->is_object()) throw ApiError(404, "NOT_FOUND", "pin not found: " + pin_id);
    auto o = j->as_object();
    if (o.at("state").as_string() == "active") {
        o["state"] = "released";
        RevJson updated(std::move(o));
        write_json_file(pin_path(repo_id, pin_id), updated);
        return updated;
    }
    return *j;
}

} // namespace forkfs::revsvc
