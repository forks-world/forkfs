#pragma once
#include "revision_wire.h"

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

struct StoreConfig {
    std::filesystem::path data_dir;
    bool read_only = false;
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

private:
    using SortedIdList = std::vector<ObjectId>;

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
    int data_dir_lock_fd_ = -1;
    forkfs::String locked_data_dir_key_;
    std::mutex repos_mu_;
    std::map<forkfs::String, std::shared_ptr<RepoState>> repos_;

    void release_data_dir_lock() noexcept;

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

    std::optional<Bytes> read_committed_object(const forkfs::String& repo_id, const ObjectId& oid) const;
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
                                                             const ObjectId& rev_id);
    std::shared_ptr<const SortedIdList> load_object_scope(RepoState& st,
                                                          const forkfs::String& repo_id,
                                                          const ObjectId& rev_id);
    bool is_ancestor(const forkfs::String& repo_id, const ObjectId& ancestor_id, const ObjectId& descendant_id) const;
};

} // namespace forkfs::revsvc
