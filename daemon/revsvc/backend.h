#pragma once
#include "forkfs_string.h"
#include "revision_wire.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace forkfs::revsvc {

inline constexpr std::string_view kCloudBackendFormatVersion = "FFCBS001";

struct BackendProfile {
    forkfs::String name;
    forkfs::String kind = "object-storage";
    std::filesystem::path root_dir;
    forkfs::String kms_key_fingerprint; // optional 64-hex expected KMS key fingerprint
    bool simulated_unavailable = false;
};

struct BackendManifest {
    forkfs::String backend_id;          // 32 lowercase hex
    forkfs::String format_version;      // "FFCBS001"
    forkfs::String kms_key_fingerprint; // 64 lowercase hex
    uint64_t incarnation_epoch = 0;
    forkfs::String active_writer_id;
    int64_t active_writer_lease_until = 0;
    uint64_t catalog_generation = 0;
    uint64_t journal_seq = 0;

    RevJson to_json() const;
    static BackendManifest from_json(const RevJson& v);
};

// Default deterministic KMS fingerprint used when no external KMS key is configured.
forkfs::String default_kms_key_fingerprint();

// Parses CLI spec "NAME:ROOT_DIR[:KMS_64HEX]" into BackendProfile.
BackendProfile parse_backend_profile_spec(std::string_view spec);

// Loads a JSON array or {"profiles":[...]} of backend profiles from disk.
std::vector<BackendProfile> load_backend_profiles_file(const forkfs::String& path);

// Internal server-side cloud object storage backend abstraction (never exposed to clients).
class CloudObjectBackend {
public:
    virtual ~CloudObjectBackend() = default;

    virtual const BackendProfile& profile() const = 0;

    virtual bool is_empty() const = 0;
    virtual BackendManifest initialize_empty(const forkfs::String& backend_id = {},
                                             const forkfs::String& kms_key_fingerprint = {}) = 0;

    virtual std::optional<BackendManifest> read_manifest() const = 0;

    virtual BackendManifest validate_readonly_manifest(const forkfs::String& expected_backend_id,
                                                       const forkfs::String& expected_kms_fp) const = 0;

    // Atomically validates manifest and acquires/advances incarnation_epoch for read_write mode.
    // fencing_mode: "fail_if_active" or "takeover".
    virtual BackendManifest acquire_writer_epoch(const forkfs::String& instance_id,
                                                 const forkfs::String& fencing_mode,
                                                 const forkfs::String& expected_backend_id,
                                                 const forkfs::String& expected_kms_fp,
                                                 int64_t lease_ttl_seconds) = 0;

    // Verifies caller still owns (instance_id, expected_epoch) under the authoritative backend
    // lock and applies `mutator` atomically to backend_manifest.json. Throws 409 STORAGE_FENCED
    // if another instance has taken over.
    virtual BackendManifest verify_and_update_manifest(
        const forkfs::String& instance_id,
        uint64_t expected_epoch,
        const std::function<void(BackendManifest&)>& mutator) = 0;

    // Verifies caller still owns (instance_id, expected_epoch). Throws 409 STORAGE_FENCED if not.
    virtual void verify_writer_fencing(const forkfs::String& instance_id, uint64_t expected_epoch) const = 0;

    virtual std::optional<Bytes> get_object(std::string_view rel_key) const = 0;
    virtual void put_object(std::string_view rel_key, const Bytes& data) = 0;
    virtual void put_object_if_absent(std::string_view rel_key, const Bytes& data) = 0;
    virtual bool exists(std::string_view rel_key) const = 0;
    virtual std::vector<forkfs::String> list_prefix(std::string_view prefix) const = 0;

    // Self-describing layout key helpers (docs/REVISION_SERVICE_DESIGN.md §8.1).
    static forkfs::String checkpoint_key(uint64_t catalog_generation);
    static forkfs::String journal_key(uint64_t incarnation_epoch, uint64_t journal_seq);
    static forkfs::String revision_key(std::string_view repo_id, const ObjectId& rev_id);
    static forkfs::String inventory_key(std::string_view repo_id, const ObjectId& node_hash);
    static forkfs::String object_key(std::string_view repo_id, const ObjectId& oid);
};

// Shared-directory cloud object backend with cross-process atomic manifest fencing.
class FileCloudBackend final : public CloudObjectBackend {
public:
    explicit FileCloudBackend(BackendProfile profile);

    const BackendProfile& profile() const override { return profile_; }

    bool is_empty() const override;
    BackendManifest initialize_empty(const forkfs::String& backend_id = {},
                                     const forkfs::String& kms_key_fingerprint = {}) override;

    std::optional<BackendManifest> read_manifest() const override;

    BackendManifest validate_readonly_manifest(const forkfs::String& expected_backend_id,
                                               const forkfs::String& expected_kms_fp) const override;

    BackendManifest acquire_writer_epoch(const forkfs::String& instance_id,
                                         const forkfs::String& fencing_mode,
                                         const forkfs::String& expected_backend_id,
                                         const forkfs::String& expected_kms_fp,
                                         int64_t lease_ttl_seconds) override;

    BackendManifest verify_and_update_manifest(
        const forkfs::String& instance_id,
        uint64_t expected_epoch,
        const std::function<void(BackendManifest&)>& mutator) override;

    void verify_writer_fencing(const forkfs::String& instance_id, uint64_t expected_epoch) const override;

    std::optional<Bytes> get_object(std::string_view rel_key) const override;
    void put_object(std::string_view rel_key, const Bytes& data) override;
    void put_object_if_absent(std::string_view rel_key, const Bytes& data) override;
    bool exists(std::string_view rel_key) const override;
    std::vector<forkfs::String> list_prefix(std::string_view prefix) const override;

private:
    BackendProfile profile_;

    void require_available() const;
    std::filesystem::path resolve_key(std::string_view rel_key) const;
    BackendManifest read_manifest_locked_or_throw(bool allow_missing, bool* missing_out = nullptr) const;
    void write_manifest_locked(const BackendManifest& m) const;
};

} // namespace forkfs::revsvc
