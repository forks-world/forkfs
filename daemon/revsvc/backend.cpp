#include "revsvc/backend.h"
#include "revsvc/store.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <sys/file.h>
#include <unistd.h>

namespace forkfs::revsvc {
namespace {

std::mutex g_backend_locks_mu;
std::map<forkfs::String, std::shared_ptr<std::mutex>> g_backend_locks;

std::shared_ptr<std::mutex> process_lock_for_root(const std::filesystem::path& root) {
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(root, ec);
    forkfs::String key = ec ? root.lexically_normal().string() : canon.string();
    std::lock_guard lk(g_backend_locks_mu);
    auto& m = g_backend_locks[key];
    if (!m) m = std::make_shared<std::mutex>();
    return m;
}

void fsync_dir_be(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        throw ApiError(500, "INTEGRITY_ERROR",
                       "backend failed opening directory for fsync: " + forkfs::String(std::strerror(errno)));
    }
    int r = 0;
    do {
        r = ::fsync(dfd);
    } while (r < 0 && errno == EINTR);
    int e = errno;
    ::close(dfd);
    if (r < 0) {
        throw ApiError(500, "INTEGRITY_ERROR",
                       "backend directory fsync failed: " + forkfs::String(std::strerror(e)));
    }
}

void mkdirs_durable_be(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    if (std::filesystem::exists(dir, ec)) return;
    std::vector<std::filesystem::path> missing;
    std::filesystem::path cur = dir;
    while (!cur.empty() && !std::filesystem::exists(cur, ec)) {
        missing.push_back(cur);
        auto parent = cur.parent_path();
        if (parent == cur) break;
        cur = std::move(parent);
    }
    if (!std::filesystem::create_directories(dir, ec) && ec) {
        throw ApiError(503, "SERVICE_UNAVAILABLE", "backend create_directories failed: " + ec.message(), true);
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (!it->parent_path().empty() && std::filesystem::exists(it->parent_path(), ec)) {
            fsync_dir_be(it->parent_path());
        }
        fsync_dir_be(*it);
    }
}

void atomic_write_be(const std::filesystem::path& path, const unsigned char* data, size_t len) {
    mkdirs_durable_be(path.parent_path());
    std::filesystem::path tmp = path;
    tmp += std::string_view(".tmp." + rev_random_hex(8));
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw ApiError(503, "SERVICE_UNAVAILABLE",
                       "backend failed creating temp file: " + forkfs::String(std::strerror(errno)), true);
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
            throw ApiError(503, "SERVICE_UNAVAILABLE",
                           "backend write failed: " + forkfs::String(std::strerror(e)), true);
        }
        off += static_cast<size_t>(w);
    }
    if (::fsync(fd) != 0) {
        int e = errno;
        ::close(fd);
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        throw ApiError(503, "SERVICE_UNAVAILABLE",
                       "backend fsync failed: " + forkfs::String(std::strerror(e)), true);
    }
    ::close(fd);
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        throw ApiError(503, "SERVICE_UNAVAILABLE", "backend rename failed: " + ec.message(), true);
    }
    fsync_dir_be(path.parent_path());
}

std::optional<Bytes> read_file_be(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) {
            throw ApiError(503, "SERVICE_UNAVAILABLE", "backend stat failed: " + ec.message(), true);
        }
        return std::nullopt;
    }
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        throw ApiError(500, "BACKEND_CORRUPT", "backend entry is not a regular file: " + path.filename().string());
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw ApiError(503, "SERVICE_UNAVAILABLE", "backend failed opening object: " + path.filename().string(), true);
    }
    in.seekg(0, std::ios::end);
    std::streamoff sz = in.tellg();
    if (sz < 0) {
        throw ApiError(503, "SERVICE_UNAVAILABLE", "backend failed sizing object", true);
    }
    in.seekg(0, std::ios::beg);
    Bytes out(static_cast<size_t>(sz));
    if (sz > 0) {
        in.read(reinterpret_cast<char*>(out.data()), sz);
        if (!in) {
            throw ApiError(503, "SERVICE_UNAVAILABLE", "backend failed reading object", true);
        }
    }
    return out;
}

class ManifestLockGuard {
public:
    explicit ManifestLockGuard(const std::filesystem::path& root) : proc_mu_(process_lock_for_root(root)), lk_(*proc_mu_) {
        std::error_code ec;
        if (!std::filesystem::exists(root, ec)) {
            throw ApiError(503, "SERVICE_UNAVAILABLE", "cloud backend root directory does not exist", true);
        }
        auto lock_path = root / ".manifest.lock";
        fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd_ < 0) {
            throw ApiError(503, "SERVICE_UNAVAILABLE",
                           "failed to open backend manifest lock: " + forkfs::String(std::strerror(errno)), true);
        }
        while (::flock(fd_, LOCK_EX) != 0) {
            if (errno == EINTR) continue;
            int e = errno;
            ::close(fd_);
            fd_ = -1;
            throw ApiError(503, "SERVICE_UNAVAILABLE",
                           "failed to acquire backend manifest lock: " + forkfs::String(std::strerror(e)), true);
        }
    }

    ~ManifestLockGuard() {
        if (fd_ >= 0) {
            (void)::flock(fd_, LOCK_UN);
            ::close(fd_);
        }
    }

    ManifestLockGuard(const ManifestLockGuard&) = delete;
    ManifestLockGuard& operator=(const ManifestLockGuard&) = delete;

private:
    std::shared_ptr<std::mutex> proc_mu_;
    std::unique_lock<std::mutex> lk_;
    int fd_ = -1;
};

forkfs::String format_padded_u64(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%020llu", static_cast<unsigned long long>(v));
    return forkfs::String(buf);
}

bool is_hex_lower(std::string_view s, size_t expected_len) {
    if (s.size() != expected_len) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

} // namespace

forkfs::String default_kms_key_fingerprint() {
    return rev_hex_encode(rev_sha256("forkfs.kms.none.v1"));
}

RevJson BackendManifest::to_json() const {
    RevJson::Object o;
    o["backend_id"] = backend_id;
    o["format_version"] = format_version;
    o["kms_key_fingerprint"] = kms_key_fingerprint;
    o["incarnation_epoch"] = forkfs::to_string(incarnation_epoch);
    if (active_writer_id.empty()) {
        o["active_writer_id"] = nullptr;
    } else {
        o["active_writer_id"] = active_writer_id;
    }
    o["active_writer_lease_until"] = forkfs::to_string(active_writer_lease_until);
    o["catalog_generation"] = forkfs::to_string(catalog_generation);
    o["journal_seq"] = forkfs::to_string(journal_seq);
    return RevJson(std::move(o));
}

BackendManifest BackendManifest::from_json(const RevJson& v) {
    if (!v.is_object()) {
        throw ApiError(500, "BACKEND_CORRUPT", "backend_manifest.json must be a JSON object");
    }
    const auto& o = v.as_object();
    static const std::set<forkfs::String> kAllowed = {
        "backend_id",
        "format_version",
        "kms_key_fingerprint",
        "incarnation_epoch",
        "active_writer_id",
        "active_writer_lease_until",
        "catalog_generation",
        "journal_seq",
    };
    for (const auto& [k, _] : o) {
        if (!kAllowed.contains(k)) {
            throw ApiError(500, "BACKEND_CORRUPT", "unknown field in backend_manifest.json: " + k);
        }
    }
    auto req_str = [&](const char* key) -> forkfs::String {
        auto it = o.find(key);
        if (it == o.end() || !it->second.is_string()) {
            throw ApiError(500, "BACKEND_CORRUPT", forkfs::String("backend_manifest.json missing string ") + key);
        }
        return it->second.as_string();
    };
    auto req_u64 = [&](const char* key) -> uint64_t {
        forkfs::String s = req_str(key);
        auto parsed = rev_parse_u64_string(s);
        if (!parsed) {
            throw ApiError(500, "BACKEND_CORRUPT", forkfs::String("backend_manifest.json invalid u64 ") + key);
        }
        return *parsed;
    };

    BackendManifest m;
    m.backend_id = req_str("backend_id");
    m.format_version = req_str("format_version");
    m.kms_key_fingerprint = req_str("kms_key_fingerprint");
    if (!is_hex_lower(m.backend_id, 32)) {
        throw ApiError(500, "BACKEND_CORRUPT", "backend_manifest.json invalid backend_id");
    }
    if (m.format_version != kCloudBackendFormatVersion) {
        throw ApiError(409, "BACKEND_MISMATCH",
                       "unsupported backend format_version: " + m.format_version);
    }
    if (!is_hex_lower(m.kms_key_fingerprint, 64)) {
        throw ApiError(500, "BACKEND_CORRUPT", "backend_manifest.json invalid kms_key_fingerprint");
    }
    m.incarnation_epoch = req_u64("incarnation_epoch");
    if (auto it = o.find("active_writer_id"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) {
            throw ApiError(500, "BACKEND_CORRUPT", "backend_manifest.json active_writer_id must be string or null");
        }
        m.active_writer_id = it->second.as_string();
    }
    m.active_writer_lease_until = static_cast<int64_t>(req_u64("active_writer_lease_until"));
    m.catalog_generation = req_u64("catalog_generation");
    m.journal_seq = req_u64("journal_seq");
    return m;
}

BackendProfile parse_backend_profile_spec(std::string_view spec) {
    size_t c1 = spec.find(':');
    if (c1 == std::string_view::npos || c1 == 0) {
        throw std::invalid_argument("invalid --backend-profile spec (expected NAME:ROOT_DIR[:KMS_64HEX])");
    }
    forkfs::String name(spec.substr(0, c1));
    std::string_view rest = spec.substr(c1 + 1);
    if (rest.empty()) {
        throw std::invalid_argument("invalid --backend-profile spec: empty root_dir");
    }
    BackendProfile p;
    p.name = std::move(name);
    p.kind = "object-storage";

    // Optional trailing :64-hex KMS key fingerprint.
    size_t last_colon = rest.rfind(':');
    if (last_colon != std::string_view::npos && last_colon > 0) {
        std::string_view suffix = rest.substr(last_colon + 1);
        if (is_hex_lower(suffix, 64)) {
            p.kms_key_fingerprint = forkfs::String(suffix);
            rest = rest.substr(0, last_colon);
        }
    }
    p.root_dir = std::filesystem::path(rest);
    return p;
}

std::vector<BackendProfile> load_backend_profiles_file(const forkfs::String& path) {
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) {
        throw std::runtime_error(("cannot open backends file: " + path).c_str());
    }
    in.seekg(0, std::ios::end);
    std::streamoff sz = in.tellg();
    if (sz < 0) throw std::runtime_error(("cannot stat backends file: " + path).c_str());
    in.seekg(0, std::ios::beg);
    forkfs::String raw(static_cast<size_t>(sz), '\0');
    if (sz > 0) in.read(raw.data(), sz);

    auto parsed = rev_parse_json_strict(raw);
    if (!parsed.ok) {
        throw std::runtime_error(("invalid JSON in backends file: " + parsed.error).c_str());
    }
    const RevJson::Array* arr = nullptr;
    if (parsed.value.is_array()) {
        arr = &parsed.value.as_array();
    } else if (parsed.value.is_object() && parsed.value.as_object().contains("profiles") &&
               parsed.value.as_object().at("profiles").is_array()) {
        arr = &parsed.value.as_object().at("profiles").as_array();
    } else {
        throw std::invalid_argument("backends file must be a JSON array or {\"profiles\":[...]}");
    }

    std::vector<BackendProfile> out;
    for (const auto& item : *arr) {
        if (!item.is_object()) throw std::invalid_argument("backend profile entry must be an object");
        const auto& o = item.as_object();
        BackendProfile p;
        if (!o.contains("name") || !o.at("name").is_string() || o.at("name").as_string().empty()) {
            throw std::invalid_argument("backend profile missing non-empty name");
        }
        if (!o.contains("root_dir") || !o.at("root_dir").is_string() || o.at("root_dir").as_string().empty()) {
            throw std::invalid_argument("backend profile missing non-empty root_dir");
        }
        p.name = o.at("name").as_string();
        p.root_dir = std::filesystem::path(std::string_view(o.at("root_dir").as_string()));
        if (auto it = o.find("kind"); it != o.end() && it->second.is_string() && !it->second.as_string().empty()) {
            p.kind = it->second.as_string();
        }
        if (auto it = o.find("kms_key_fingerprint"); it != o.end() && !it->second.is_null()) {
            if (!it->second.is_string() || !is_hex_lower(it->second.as_string(), 64)) {
                throw std::invalid_argument("backend profile invalid kms_key_fingerprint");
            }
            p.kms_key_fingerprint = it->second.as_string();
        }
        if (auto it = o.find("simulated_unavailable"); it != o.end() && it->second.is_bool()) {
            p.simulated_unavailable = it->second.as_bool();
        }
        out.push_back(std::move(p));
    }
    return out;
}

forkfs::String CloudObjectBackend::checkpoint_key(uint64_t catalog_generation) {
    return "catalog/checkpoints/" + format_padded_u64(catalog_generation) + ".ffcat";
}

forkfs::String CloudObjectBackend::journal_key(uint64_t incarnation_epoch, uint64_t journal_seq) {
    return "catalog/journal/" + format_padded_u64(incarnation_epoch) + "-" + format_padded_u64(journal_seq) + ".fflog";
}

forkfs::String CloudObjectBackend::revision_key(std::string_view repo_id, const ObjectId& rev_id) {
    return "revisions/" + forkfs::String(repo_id) + "/" + rev_hex_encode(rev_id);
}

forkfs::String CloudObjectBackend::inventory_key(std::string_view repo_id, const ObjectId& node_hash) {
    return "inventories/" + forkfs::String(repo_id) + "/" + rev_hex_encode(node_hash);
}

forkfs::String CloudObjectBackend::object_key(std::string_view repo_id, const ObjectId& oid) {
    forkfs::String h = rev_hex_encode(oid);
    return "objects/" + forkfs::String(repo_id) + "/" + h.substr(0, 2) + "/" + h;
}

FileCloudBackend::FileCloudBackend(BackendProfile profile) : profile_(std::move(profile)) {}

void FileCloudBackend::require_available() const {
    if (profile_.simulated_unavailable) {
        throw ApiError(503, "SERVICE_UNAVAILABLE",
                       "cloud backend profile '" + profile_.name + "' is unavailable (credentials revoked or unreachable)",
                       true);
    }
    std::error_code ec;
    if (profile_.root_dir.empty() || !std::filesystem::exists(profile_.root_dir, ec) ||
        !std::filesystem::is_directory(profile_.root_dir, ec)) {
        throw ApiError(503, "SERVICE_UNAVAILABLE",
                       "cloud backend profile '" + profile_.name + "' storage root is unavailable", true);
    }
}

std::filesystem::path FileCloudBackend::resolve_key(std::string_view rel_key) const {
    if (rel_key.empty() || rel_key.front() == '/' || rel_key.find("..") != std::string_view::npos) {
        throw ApiError(500, "INTEGRITY_ERROR", "invalid cloud backend relative key");
    }
    return profile_.root_dir / std::filesystem::path(rel_key);
}

bool FileCloudBackend::is_empty() const {
    require_available();
    std::error_code ec;
    for (const auto& ent : std::filesystem::directory_iterator(profile_.root_dir, ec)) {
        auto fname = ent.path().filename().string();
        if (fname == ".manifest.lock") continue;
        return false;
    }
    return true;
}

BackendManifest FileCloudBackend::read_manifest_locked_or_throw(bool allow_missing, bool* missing_out) const {
    auto mpath = resolve_key("backend_manifest.json");
    auto raw = read_file_be(mpath);
    if (!raw) {
        if (missing_out) *missing_out = true;
        if (allow_missing) return BackendManifest{};
        // Distinguish uninitialized empty bucket vs non-empty bucket missing manifest.
        if (is_empty()) {
            throw ApiError(409, "BACKEND_MISMATCH",
                           "cloud backend is empty/uninitialized; silent initialization on attach is forbidden");
        }
        throw ApiError(500, "BACKEND_CORRUPT",
                       "cloud backend is non-empty but missing backend_manifest.json");
    }
    if (missing_out) *missing_out = false;
    forkfs::String s(reinterpret_cast<const char*>(raw->data()), raw->size());
    auto parsed = rev_parse_json_strict(s);
    if (!parsed.ok) {
        throw ApiError(500, "BACKEND_CORRUPT",
                       "backend_manifest.json is malformed JSON: " + parsed.error);
    }
    return BackendManifest::from_json(parsed.value);
}

void FileCloudBackend::write_manifest_locked(const BackendManifest& m) const {
    forkfs::String json = rev_serialize_json(m.to_json());
    atomic_write_be(resolve_key("backend_manifest.json"),
                    reinterpret_cast<const unsigned char*>(json.data()), json.size());
}

BackendManifest FileCloudBackend::initialize_empty(const forkfs::String& backend_id,
                                                   const forkfs::String& kms_key_fingerprint) {
    if (profile_.simulated_unavailable) {
        throw ApiError(503, "SERVICE_UNAVAILABLE", "cloud backend profile is unavailable", true);
    }
    mkdirs_durable_be(profile_.root_dir);
    ManifestLockGuard lock(profile_.root_dir);
    if (!is_empty()) {
        throw ApiError(409, "BACKEND_MISMATCH",
                       "refusing to initialize non-empty cloud backend directory");
    }
    BackendManifest m;
    if (backend_id.empty()) {
        m.backend_id = rev_random_hex(16);
    } else {
        if (!is_hex_lower(backend_id, 32)) {
            throw ApiError(400, "INVALID_ARGUMENT", "backend_id must be 32 lowercase hex characters");
        }
        m.backend_id = backend_id;
    }
    m.format_version = forkfs::String(kCloudBackendFormatVersion);
    if (!kms_key_fingerprint.empty()) {
        if (!is_hex_lower(kms_key_fingerprint, 64)) {
            throw ApiError(400, "INVALID_ARGUMENT", "kms_key_fingerprint must be 64 lowercase hex characters");
        }
        m.kms_key_fingerprint = kms_key_fingerprint;
    } else if (!profile_.kms_key_fingerprint.empty()) {
        m.kms_key_fingerprint = profile_.kms_key_fingerprint;
    } else {
        m.kms_key_fingerprint = default_kms_key_fingerprint();
    }
    m.incarnation_epoch = 0;
    m.active_writer_id.clear();
    m.active_writer_lease_until = 0;
    m.catalog_generation = 0;
    m.journal_seq = 0;

    write_manifest_locked(m);
    mkdirs_durable_be(profile_.root_dir / "catalog" / "checkpoints");
    mkdirs_durable_be(profile_.root_dir / "catalog" / "journal");
    mkdirs_durable_be(profile_.root_dir / "revisions");
    mkdirs_durable_be(profile_.root_dir / "inventories");
    mkdirs_durable_be(profile_.root_dir / "objects");
    return m;
}

std::optional<BackendManifest> FileCloudBackend::read_manifest() const {
    require_available();
    ManifestLockGuard lock(profile_.root_dir);
    bool missing = false;
    BackendManifest m = read_manifest_locked_or_throw(/*allow_missing=*/true, &missing);
    if (missing) return std::nullopt;
    return m;
}

BackendManifest FileCloudBackend::validate_readonly_manifest(const forkfs::String& expected_backend_id,
                                                             const forkfs::String& expected_kms_fp) const {
    require_available();
    ManifestLockGuard lock(profile_.root_dir);
    BackendManifest m = read_manifest_locked_or_throw(/*allow_missing=*/false);
    if (!expected_backend_id.empty() && m.backend_id != expected_backend_id) {
        throw ApiError(409, "BACKEND_MISMATCH",
                       "expected_backend_id mismatch: cloud has " + m.backend_id);
    }
    forkfs::String kms_check = !expected_kms_fp.empty() ? expected_kms_fp : profile_.kms_key_fingerprint;
    if (!kms_check.empty() && m.kms_key_fingerprint != kms_check) {
        throw ApiError(409, "BACKEND_MISMATCH",
                       "kms_key_fingerprint mismatch with cloud backend_manifest.json");
    }
    return m;
}

BackendManifest FileCloudBackend::acquire_writer_epoch(const forkfs::String& instance_id,
                                                       const forkfs::String& fencing_mode,
                                                       const forkfs::String& expected_backend_id,
                                                       const forkfs::String& expected_kms_fp,
                                                       int64_t lease_ttl_seconds) {
    require_available();
    if (fencing_mode != "fail_if_active" && fencing_mode != "takeover") {
        throw ApiError(400, "INVALID_ARGUMENT", "fencing_mode must be fail_if_active or takeover");
    }
    ManifestLockGuard lock(profile_.root_dir);
    BackendManifest m = read_manifest_locked_or_throw(/*allow_missing=*/false);
    if (!expected_backend_id.empty() && m.backend_id != expected_backend_id) {
        throw ApiError(409, "BACKEND_MISMATCH",
                       "expected_backend_id mismatch: cloud has " + m.backend_id);
    }
    forkfs::String kms_check = !expected_kms_fp.empty() ? expected_kms_fp : profile_.kms_key_fingerprint;
    if (!kms_check.empty() && m.kms_key_fingerprint != kms_check) {
        throw ApiError(409, "BACKEND_MISMATCH",
                       "kms_key_fingerprint mismatch with cloud backend_manifest.json");
    }

    int64_t now = now_utc_seconds();
    bool other_active = !m.active_writer_id.empty() && m.active_writer_id != instance_id &&
                        m.active_writer_lease_until > now;
    if (fencing_mode == "fail_if_active" && other_active) {
        throw ApiError(409, "STORAGE_FENCED",
                       "cloud backend is actively held by writer instance " + m.active_writer_id +
                           " at incarnation_epoch " + forkfs::to_string(m.incarnation_epoch));
    }

    m.incarnation_epoch += 1;
    m.active_writer_id = instance_id;
    m.active_writer_lease_until = now + std::max<int64_t>(30, lease_ttl_seconds);
    write_manifest_locked(m);
    return m;
}

BackendManifest FileCloudBackend::verify_and_update_manifest(
    const forkfs::String& instance_id,
    uint64_t expected_epoch,
    const std::function<void(BackendManifest&)>& mutator) {
    require_available();
    ManifestLockGuard lock(profile_.root_dir);
    BackendManifest m = read_manifest_locked_or_throw(/*allow_missing=*/false);
    if (m.incarnation_epoch != expected_epoch || m.active_writer_id != instance_id) {
        throw ApiError(409, "STORAGE_FENCED",
                       "incarnation_epoch fenced: local=" + forkfs::to_string(expected_epoch) +
                           " cloud=" + forkfs::to_string(m.incarnation_epoch));
    }
    if (mutator) mutator(m);
    write_manifest_locked(m);
    return m;
}

void FileCloudBackend::verify_writer_fencing(const forkfs::String& instance_id, uint64_t expected_epoch) const {
    require_available();
    ManifestLockGuard lock(profile_.root_dir);
    BackendManifest m = read_manifest_locked_or_throw(/*allow_missing=*/false);
    if (m.incarnation_epoch != expected_epoch || m.active_writer_id != instance_id) {
        throw ApiError(409, "STORAGE_FENCED",
                       "incarnation_epoch fenced: local=" + forkfs::to_string(expected_epoch) +
                           " cloud=" + forkfs::to_string(m.incarnation_epoch));
    }
}

std::optional<Bytes> FileCloudBackend::get_object(std::string_view rel_key) const {
    require_available();
    return read_file_be(resolve_key(rel_key));
}

void FileCloudBackend::put_object(std::string_view rel_key, const Bytes& data) {
    require_available();
    atomic_write_be(resolve_key(rel_key), data.data(), data.size());
}

void FileCloudBackend::put_object_if_absent(std::string_view rel_key, const Bytes& data) {
    require_available();
    auto p = resolve_key(rel_key);
    std::error_code ec;
    if (std::filesystem::exists(p, ec)) return;
    atomic_write_be(p, data.data(), data.size());
}

bool FileCloudBackend::exists(std::string_view rel_key) const {
    require_available();
    std::error_code ec;
    auto p = resolve_key(rel_key);
    bool ex = std::filesystem::exists(p, ec);
    if (ec) {
        throw ApiError(503, "SERVICE_UNAVAILABLE", "backend exists stat failed: " + ec.message(), true);
    }
    if (!ex) return false;
    bool reg = std::filesystem::is_regular_file(p, ec);
    if (ec) {
        throw ApiError(503, "SERVICE_UNAVAILABLE", "backend exists stat failed: " + ec.message(), true);
    }
    return reg;
}

std::vector<forkfs::String> FileCloudBackend::list_prefix(std::string_view prefix) const {
    require_available();
    std::vector<forkfs::String> out;
    std::filesystem::path start = profile_.root_dir;
    if (!prefix.empty()) {
        // Walk from the longest existing directory prefix.
        std::string_view dir_part = prefix;
        size_t slash = dir_part.rfind('/');
        if (slash != std::string_view::npos) {
            start /= std::filesystem::path(dir_part.substr(0, slash));
        }
    }
    std::error_code ec;
    if (!std::filesystem::exists(start, ec)) {
        if (ec) {
            throw ApiError(503, "SERVICE_UNAVAILABLE", "backend list_prefix stat failed: " + ec.message(), true);
        }
        return out;
    }

    auto it = std::filesystem::recursive_directory_iterator(start, ec);
    if (ec) {
        throw ApiError(503, "SERVICE_UNAVAILABLE", "backend list_prefix open failed: " + ec.message(), true);
    }
    for (; it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            throw ApiError(503, "SERVICE_UNAVAILABLE", "backend list_prefix iteration failed: " + ec.message(), true);
        }
        std::error_code f_ec;
        if (!it->is_regular_file(f_ec)) {
            if (f_ec) {
                throw ApiError(503, "SERVICE_UNAVAILABLE", "backend entry stat failed: " + f_ec.message(), true);
            }
            continue;
        }
        auto rel = std::filesystem::relative(it->path(), profile_.root_dir, f_ec);
        if (f_ec) {
            throw ApiError(503, "SERVICE_UNAVAILABLE", "backend relative path failed: " + f_ec.message(), true);
        }
        forkfs::String key = rel.generic_string();
        if (key == ".manifest.lock") continue;
        if (key.find(".tmp.") != forkfs::String::npos) continue;
        if (prefix.empty() || std::string_view(key).starts_with(prefix)) {
            out.push_back(std::move(key));
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace forkfs::revsvc
