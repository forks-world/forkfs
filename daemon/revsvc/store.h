#pragma once
#include "revsvc/backend.h"
#include "revision_wire.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include "forkfs_string.h"
#include <string_view>
#include <thread>
#include <vector>

namespace forkfs::revsvc {

struct ApiError : public std::runtime_error {
    int http_status = 500;
    forkfs::String code;
    bool retryable = false;
    std::optional<RevJson> details;
    int retry_after_seconds = 0;

    ApiError(int status,
             forkfs::String err_code,
             forkfs::String msg,
             bool is_retryable = false,
             std::optional<RevJson> err_details = std::nullopt,
             int retry_after = 0)
        : std::runtime_error(msg.c_str()),
          http_status(status),
          code(std::move(err_code)),
          retryable(is_retryable),
          details(std::move(err_details)),
          retry_after_seconds(retry_after) {}
};

enum class StorageState {
    Detached,
    Attaching,
    Recovering,
    Ready,
    Draining,
    Degraded,
};

forkfs::String storage_state_to_string(StorageState st);

struct StoreConfig {
    std::filesystem::path data_dir;
    bool read_only = false;
    bool start_detached = false;
    forkfs::String initial_attach_profile;
    forkfs::String initial_fencing_mode = "fail_if_active";
    int64_t initial_recovery_pin_grace_seconds = 900;
    int64_t writer_lease_ttl_seconds = 120;
    int64_t writer_lease_renew_interval_ms = 0; // 0 => default (max(1s, writer_lease_ttl/3))
    int remount_delay_ms = 0;
    int data_plane_delay_ms = 0; // optional testing delay inside data-plane ops (e.g. drain timeout tests)
    forkfs::String instance_id;
    std::map<forkfs::String, BackendProfile> backend_profiles;
    size_t max_object_bytes = kRevMaxObjectBytes;
    size_t max_pack_records = kRevMaxPackRecords;
    size_t max_pack_payload_bytes = kRevMaxPackPayloadBytes;
    size_t max_missing_query_ids = kRevMaxMissingQueryIds;
    size_t max_pin_revisions = 64;
    int64_t default_lease_seconds = 900;
    int64_t max_lease_seconds = 3600;
    int64_t max_upload_lifetime_seconds = 86400;
    int64_t idempotency_ttl_seconds = 2592000;
    int64_t ref_view_ttl_seconds = 1800;
    size_t max_ref_views_per_repo = 256;
    size_t max_scope_cache_revisions = 32;
    size_t max_scope_cache_entries = 262144;
    size_t max_inv_node_cache_revisions = 128;
    size_t inventory_leaf_limit = kRevMaxInventoryLeafEntries;
};

struct StoredResponse {
    int http_status = 200;
    forkfs::String content_type = "application/json";
    Bytes body;
    std::map<forkfs::String, forkfs::String> extra_headers;
};

struct ValidatedClosure {
    ObjectId revision_id{};
    ObjectId manifest_id{};
    ObjectId parent_revision_id{};
    uint64_t source_sequence = 0;
    uint64_t object_count = 0;
    uint64_t payload_bytes = 0;
    std::vector<RevInventoryEntry> sorted_entries;
    std::vector<forkfs::String> codecs_used;
};

bool is_valid_ref_name(std::string_view name);
bool is_valid_idempotency_key(std::string_view key);
std::optional<int64_t> parse_rfc3339_utc_seconds(std::string_view s);
forkfs::String format_rfc3339_utc(int64_t epoch_seconds);
int64_t now_utc_seconds();

class RevSvcStore {
public:
    explicit RevSvcStore(StoreConfig cfg);
    ~RevSvcStore();

    RevSvcStore(const RevSvcStore&) = delete;
    RevSvcStore& operator=(const RevSvcStore&) = delete;
    RevSvcStore(RevSvcStore&&) = delete;
    RevSvcStore& operator=(RevSvcStore&&) = delete;

    const StoreConfig& config() const { return cfg_; }

    // Standalone closure validation helper (also directly unit-testable).
    // `lookup_object` fetches raw bytes by ObjectId (from staging + committed store).
    // `is_parent_verified` checks whether a non-zero parent revision is already verified.
    ValidatedClosure validate_closure(
        const ObjectId& revision_id,
        const std::function<std::optional<Bytes>(const ObjectId&)>& lookup_object,
        const std::function<bool(const ObjectId&)>& is_parent_verified,
        std::optional<uint64_t> expected_object_count = std::nullopt,
        std::optional<uint64_t> expected_payload_bytes = std::nullopt) const;

    // --- Repository API operations ---
    RevJson get_capabilities(const forkfs::String& repo_id,
                             const forkfs::String& principal_id,
                             const std::vector<forkfs::String>& roles);

    RevJson list_refs(const forkfs::String& repo_id,
                      const forkfs::String& prefix,
                      const forkfs::String& cursor,
                      size_t limit);

    RevJson get_ref(const forkfs::String& repo_id,
                    const forkfs::String& ref_name,
                    const forkfs::String& at_timestamp);

    RevJson get_reflog(const forkfs::String& repo_id,
                       const forkfs::String& ref_name,
                       const forkfs::String& since_ts,
                       const forkfs::String& until_ts,
                       const forkfs::String& cursor,
                       size_t limit);

    StoredResponse cas_ref(const forkfs::String& repo_id,
                           const forkfs::String& principal_id,
                           const forkfs::String& ref_name,
                           const forkfs::String& idempotency_key,
                           const RevJson& body);

    RevJson get_receipt_by_id(const forkfs::String& repo_id, const forkfs::String& receipt_id);
    RevJson get_receipt_by_request(const forkfs::String& repo_id,
                                   const forkfs::String& principal_id,
                                   const forkfs::String& ref_name,
                                   const forkfs::String& request_id);

    StoredResponse create_upload(const forkfs::String& repo_id,
                                 const forkfs::String& principal_id,
                                 const forkfs::String& idempotency_key,
                                 const RevJson& body);

    RevJson get_upload(const forkfs::String& repo_id, const forkfs::String& upload_id);

    RevJson renew_upload(const forkfs::String& repo_id,
                         const forkfs::String& upload_id,
                         const RevJson& body);

    RevJson delete_upload(const forkfs::String& repo_id, const forkfs::String& upload_id);

    RevJson query_missing_objects(const forkfs::String& repo_id,
                                  const forkfs::String& upload_id,
                                  const RevJson& body);

    StoredResponse upload_pack(const forkfs::String& repo_id,
                               const forkfs::String& principal_id,
                               const forkfs::String& upload_id,
                               const forkfs::String& idempotency_key,
                               const Bytes& pack_bytes);

    StoredResponse commit_upload(const forkfs::String& repo_id,
                                 const forkfs::String& principal_id,
                                 const forkfs::String& upload_id,
                                 const forkfs::String& idempotency_key,
                                 const RevJson& body);

    RevJson get_revision_meta(const forkfs::String& repo_id, const forkfs::String& rev_hex);

    RevJson get_revision_ancestry(const forkfs::String& repo_id,
                                  const forkfs::String& rev_hex,
                                  const forkfs::String& cursor,
                                  size_t limit);

    Bytes get_inventory_node(const forkfs::String& repo_id,
                             const forkfs::String& rev_hex,
                             const forkfs::String& node_hex);

    Bytes batch_get_objects(const forkfs::String& repo_id, const RevJson& body);

    StoredResponse create_pin(const forkfs::String& repo_id,
                              const forkfs::String& principal_id,
                              const forkfs::String& idempotency_key,
                              const RevJson& body);

    RevJson get_pin(const forkfs::String& repo_id, const forkfs::String& pin_id);

    RevJson renew_pin(const forkfs::String& repo_id,
                      const forkfs::String& pin_id,
                      const RevJson& body);

    RevJson delete_pin(const forkfs::String& repo_id, const forkfs::String& pin_id);

    // --- Admin storage mount / remount / detach / verify API (/v1/admin/storage/*) ---
    void register_backend_profile(BackendProfile profile);

    RevJson get_storage_status();

    StoredResponse admin_storage_attach(const forkfs::String& principal_id,
                                        const forkfs::String& idempotency_key,
                                        const RevJson& body);

    StoredResponse admin_storage_remount(const forkfs::String& principal_id,
                                         const forkfs::String& idempotency_key,
                                         const RevJson& body);

    StoredResponse admin_storage_detach(const forkfs::String& principal_id,
                                        const forkfs::String& idempotency_key,
                                        const RevJson& body);

    StoredResponse admin_storage_verify(const forkfs::String& principal_id,
                                        const forkfs::String& idempotency_key,
                                        const RevJson& body);

    RevJson get_storage_operation(const forkfs::String& op_id);

    bool is_in_gc_grace_window() const;
    int64_t gc_grace_until() const;
    StorageState storage_state() const;

private:
    using SortedIdList = std::vector<ObjectId>;

    struct DataPlaneGuard {
        RevSvcStore* store = nullptr;
        std::shared_ptr<CloudObjectBackend> backend;
        uint64_t mount_generation = 0;
        uint64_t incarnation_epoch = 0;
        uint64_t mount_session_id = 0;
        bool write_op = false;
        bool read_only = false;

        DataPlaneGuard() = default;
        DataPlaneGuard(RevSvcStore* s,
                       std::shared_ptr<CloudObjectBackend> be,
                       uint64_t mgen,
                       uint64_t iepoch,
                       uint64_t msid,
                       bool w,
                       bool ro)
            : store(s),
              backend(std::move(be)),
              mount_generation(mgen),
              incarnation_epoch(iepoch),
              mount_session_id(msid),
              write_op(w),
              read_only(ro) {}
        ~DataPlaneGuard();
        DataPlaneGuard(const DataPlaneGuard&) = delete;
        DataPlaneGuard& operator=(const DataPlaneGuard&) = delete;
        DataPlaneGuard(DataPlaneGuard&& o) noexcept;
        DataPlaneGuard& operator=(DataPlaneGuard&&) = delete;

        // Verifies this mount session is still active (not invalidated by forced detach/remount/degrade).
        void assert_session_active() const;
    };

    struct StorageOperation {
        forkfs::String operation_id;
        forkfs::String kind;          // attach, remount, detach, verify
        forkfs::String state;         // running, succeeded, failed
        forkfs::String storage_state; // current/final storage state string
        uint64_t mount_generation = 0;
        uint64_t incarnation_epoch = 0;
        uint64_t recovered_repositories = 0;
        uint64_t verified_revisions = 0;
        uint64_t verified_objects = 0;
        std::vector<RevJson> corrupt_entries;
        forkfs::String started_at;
        forkfs::String finished_at;
        forkfs::String error_code;
        forkfs::String error_message;

        RevJson to_json() const;
    };

    struct AdminIdempotencyRecord {
        forkfs::String request_hash;
        StoredResponse response;
    };

    struct RecoverySummary {
        uint64_t recovered_repositories = 0;
        uint64_t verified_revisions = 0;
        uint64_t verified_objects = 0;
        std::vector<RevJson> corrupt_entries;
    };

    struct IdListCacheEntry {
        std::shared_ptr<const SortedIdList> ids;
        std::list<ObjectId>::iterator lru_it;
        size_t entry_count = 0;
    };

    struct RefListView {
        forkfs::String prefix;
        std::vector<forkfs::String> names;
        int64_t expires_at = 0;
        uint64_t seq = 0;
    };

    struct RepoState {
        std::mutex mu;
        // Dedicated lightweight bounded LRU cache of inventory node hashes per revision (for GET inventory).
        std::list<ObjectId> inv_node_lru;
        std::map<ObjectId, IdListCacheEntry> inv_node_cache;
        // Bounded LRU cache of flat sorted closure object IDs per revision (for objects:batch-get).
        std::list<ObjectId> scope_lru;
        std::map<ObjectId, IdListCacheEntry> scope_cache;
        size_t scope_cache_entries = 0;
        // Ephemeral fixed-name snapshot views for paginated GET /refs (cleared on restart/expiry).
        std::map<forkfs::String, RefListView> ref_views;
        uint64_t next_ref_view_seq = 1;
        // Set when an apply_cas_tx() fails mid-flight so subsequent ops replay pending WAL before proceeding.
        bool has_pending_tx = false;
    };

    StoreConfig cfg_;
    forkfs::String instance_id_;
    forkfs::String instance_pin_tag_;
    int data_dir_lock_fd_ = -1;
    forkfs::String locked_data_dir_key_;

    mutable std::mutex storage_mu_;
    std::condition_variable drain_cv_;
    StorageState storage_state_ = StorageState::Ready;
    forkfs::String storage_mode_ = "read_write";
    std::optional<BackendProfile> active_profile_;
    std::shared_ptr<CloudObjectBackend> active_backend_;
    std::optional<BackendManifest> active_manifest_;
    uint64_t mount_generation_ = 1;
    uint64_t incarnation_epoch_ = 1;
    uint64_t mount_session_id_ = 1;
    uint64_t catalog_generation_ = 0;
    uint64_t recovered_repositories_ = 0;
    int64_t gc_grace_until_ = 0;
    forkfs::String last_verified_at_;
    forkfs::String degraded_reason_;
    bool degraded_fenced_ = false;
    bool degraded_corrupt_ = false;
    size_t in_flight_ops_ = 0;
    size_t in_flight_writes_ = 0;
    forkfs::String active_op_id_;
    std::map<forkfs::String, StorageOperation> operations_;
    std::list<forkfs::String> operation_order_;
    std::map<forkfs::String, AdminIdempotencyRecord> admin_idempotency_;
    std::set<forkfs::String> expired_mount_pins_;
    std::set<forkfs::String> expired_mount_uploads_;
    std::mutex op_mgmt_mu_;
    std::thread op_thread_;
    bool stop_lease_thread_ = false;
    std::condition_variable lease_cv_;
    std::thread lease_thread_;

    std::mutex repos_mu_;
    std::map<forkfs::String, std::shared_ptr<RepoState>> repos_;

    void release_data_dir_lock() noexcept;
    void join_op_thread();
    void lease_renew_loop();

    DataPlaneGuard enter_data_plane(bool write_op);
    void transition_to_degraded(const forkfs::String& reason, bool fenced, bool corrupt);
    void verify_cloud_fencing_or_degrade(const DataPlaneGuard& guard);
    uint64_t cloud_append_journal_or_degrade(const DataPlaneGuard& guard, const RevJson& entry);
    void flush_cloud_checkpoint_locked_drain(const std::shared_ptr<CloudObjectBackend>& backend,
                                             uint64_t expected_epoch,
                                             bool release_writer_lease);
    RecoverySummary recover_from_cloud_backend(const std::shared_ptr<CloudObjectBackend>& backend,
                                               const BackendManifest& manifest,
                                               bool wipe_object_cache,
                                               const forkfs::String& verify_level);
    RecoverySummary verify_storage_consistency(const std::shared_ptr<CloudObjectBackend>& backend,
                                               const forkfs::String& scope,
                                               const forkfs::String& repo_filter,
                                               const forkfs::String& level);
    void record_existing_pins_expired();
    bool is_expired_mount_pin(const forkfs::String& repo_id, const forkfs::String& pin_id) const;
    bool is_expired_mount_upload(const forkfs::String& repo_id, const forkfs::String& upload_id) const;
    bool is_prior_incarnation_token(const DataPlaneGuard& guard,
                                    std::string_view token_id,
                                    std::string_view prefix) const;
    bool is_prior_incarnation_pin(const DataPlaneGuard& guard, std::string_view pin_id) const;
    bool is_prior_incarnation_upload(const DataPlaneGuard& guard, std::string_view upload_id) const;
    void finish_storage_op_locked(const forkfs::String& op_id,
                                  const forkfs::String& state,
                                  StorageState final_storage_state,
                                  const RecoverySummary& summary,
                                  const forkfs::String& err_code = {},
                                  const forkfs::String& err_msg = {});

    std::shared_ptr<RepoState> repo_state(const forkfs::String& repo_id);
    void require_writable() const;
    RepoIdBytes parse_repo_id(const forkfs::String& repo_id) const;

    std::filesystem::path repo_dir(const forkfs::String& repo_id) const;
    std::filesystem::path object_path(const forkfs::String& repo_id, const ObjectId& oid) const;
    std::filesystem::path revision_path(const forkfs::String& repo_id, const ObjectId& rev_id) const;
    std::filesystem::path inventory_path(const forkfs::String& repo_id, const ObjectId& node_hash) const;
    std::filesystem::path ref_path(const forkfs::String& repo_id, const forkfs::String& ref_name) const;
    std::filesystem::path reflog_path(const forkfs::String& repo_id, const forkfs::String& ref_name) const;
    std::filesystem::path upload_meta_path(const forkfs::String& repo_id, const forkfs::String& upload_id) const;
    std::filesystem::path upload_stage_dir(const forkfs::String& repo_id, const forkfs::String& upload_id) const;
    std::filesystem::path pin_path(const forkfs::String& repo_id, const forkfs::String& pin_id) const;
    std::filesystem::path receipt_id_path(const forkfs::String& repo_id, const forkfs::String& receipt_id) const;
    std::filesystem::path receipt_req_path(const forkfs::String& repo_id,
                                           const forkfs::String& principal_id,
                                           const forkfs::String& ref_name,
                                           const forkfs::String& request_id) const;
    std::filesystem::path idempotency_path(const forkfs::String& repo_id,
                                           const forkfs::String& principal_id,
                                           const forkfs::String& scope_key,
                                           const forkfs::String& idempotency_key) const;
    std::filesystem::path tx_dir(const forkfs::String& repo_id) const;

    void apply_cas_tx(const forkfs::String& repo_id, const RevJson::Object& tx) const;
    void apply_pin_create_tx(const forkfs::String& repo_id, const RevJson::Object& tx) const;
    void apply_upload_create_tx(const forkfs::String& repo_id, const RevJson::Object& tx) const;
    void reclaim_upload_staging(const forkfs::String& repo_id, const forkfs::String& upload_id) const;
    void sweep_terminal_upload_staging_locked(const forkfs::String& repo_id) const;
    void recover_repo_pending_transactions_locked(RepoState& st, const forkfs::String& repo_id) const;
    void recover_pending_transactions();

    std::optional<Bytes> read_committed_object(const forkfs::String& repo_id,
                                               const ObjectId& oid,
                                               const std::shared_ptr<CloudObjectBackend>& backend = nullptr) const;
    std::optional<Bytes> read_inventory_node_bytes(const forkfs::String& repo_id,
                                                   const ObjectId& node_id,
                                                   const std::shared_ptr<CloudObjectBackend>& backend = nullptr) const;
    void write_committed_object(const forkfs::String& repo_id, const ObjectId& oid, const Bytes& payload) const;
    std::optional<RevJson> read_json_file(const std::filesystem::path& p) const;
    void write_json_file(const std::filesystem::path& p, const RevJson& v) const;

    std::optional<StoredResponse> check_idempotency(const forkfs::String& repo_id,
                                                    const forkfs::String& principal_id,
                                                    const forkfs::String& scope_key,
                                                    const forkfs::String& idempotency_key,
                                                    const forkfs::String& request_hash) const;
    void save_idempotency(const forkfs::String& repo_id,
                          const forkfs::String& principal_id,
                          const forkfs::String& scope_key,
                          const forkfs::String& idempotency_key,
                          const forkfs::String& request_hash,
                          const StoredResponse& resp) const;

    bool is_revision_verified(const forkfs::String& repo_id, const ObjectId& rev_id) const;
    std::shared_ptr<const SortedIdList> load_inventory_nodes(RepoState& st,
                                                             const forkfs::String& repo_id,
                                                             const ObjectId& rev_id,
                                                             const std::shared_ptr<CloudObjectBackend>& backend = nullptr);
    std::shared_ptr<const SortedIdList> load_object_scope(RepoState& st,
                                                          const forkfs::String& repo_id,
                                                          const ObjectId& rev_id,
                                                          const std::shared_ptr<CloudObjectBackend>& backend = nullptr);
    bool is_ancestor(const forkfs::String& repo_id, const ObjectId& ancestor_id, const ObjectId& descendant_id) const;
};

} // namespace forkfs::revsvc
