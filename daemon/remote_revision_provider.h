#pragma once
#include "revision_http.h"
#include "revision_service.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include "forkfs_string.h"
#include <vector>

namespace forkfs {

struct RemoteServiceConfig {
    forkfs::String endpoint;      // e.g. "https://revsvc.example.com" or "http://127.0.0.1:8080"
    forkfs::String repository_id; // 32 lowercase hex chars
    forkfs::String bearer_token;  // optional Bearer token
    forkfs::String ca_cert_path;     // optional PEM CA bundle overriding system trust roots
    forkfs::String client_cert_path; // optional PEM client cert for mTLS
    forkfs::String client_key_path;  // optional PEM client private key for mTLS
    size_t read_cache_bytes = 64 * 1024 * 1024;
    int max_retries = 4;
    int connect_timeout_ms = 5000;
    int io_timeout_ms = 30000;
    int64_t verify_timeout_ms = 0; // 0 = poll until terminal state (bounded by server max_upload_lifetime_seconds)
};

struct ServiceLimits {
    size_t max_object_bytes = kRevMaxObjectBytes;
    size_t max_pack_records = kRevMaxPackRecords;
    size_t max_pack_payload_bytes = kRevMaxPackPayloadBytes;
    size_t max_missing_query_ids = kRevMaxMissingQueryIds;
    size_t max_pin_revisions = 64;
    int64_t default_lease_seconds = 900;
    int64_t max_lease_seconds = 3600;
    int64_t max_upload_lifetime_seconds = 86400;
};

struct PublishOptions {
    forkfs::String revision_selector; // local revision name or 64-hex ID
    forkfs::String ref_name;          // target remote ref, e.g. "main" or "release/v1"
    std::optional<uint64_t> expected_generation;
    forkfs::String idempotency_key;   // auto-generated if empty
    forkfs::String remote_name;       // optional named remote recorded on persisted publish_job
};

struct PublishJobRecord {
    forkfs::String job_id;
    forkfs::String state; // PINNED, UPLOADING, SERVER_VERIFIED, REMOTE_PUBLISHED, FAILED, CANCELLED
    forkfs::String endpoint;
    forkfs::String remote_name;
    forkfs::String repository_id;
    forkfs::String ref_name;
    ObjectId revision_id{};
    std::optional<uint64_t> expected_generation;
    forkfs::String idempotency_key;
    forkfs::String publish_pin_id;
    forkfs::String active_upload_id;
    forkfs::String receipt_id;
    forkfs::String last_error;
    bool cas_attempted = false;
    forkfs::String created_at;
    forkfs::String updated_at;

    RevJson to_json() const;
    static PublishJobRecord from_json(const RevJson& v);
};

struct PublishResult {
    forkfs::String job_id;
    RefHead ref;
    PublishReceipt receipt;
    uint64_t uploaded_revisions = 0;
    uint64_t skipped_revisions = 0;
    uint64_t uploaded_objects = 0;
    uint64_t uploaded_bytes = 0;

    forkfs::String to_json() const;
};

struct PullOptions {
    forkfs::String ref_or_revision;   // remote ref name (if !by_id) or 64-hex revision_id (if by_id)
    bool by_id = false;
    forkfs::String at_timestamp;      // optional RFC3339 UTC timestamp for point-in-time ref resolution
    forkfs::String local_revision_name;
    forkfs::String fork_world_name;   // optional: fork a writable World immediately after hydration
};

struct PullResult {
    ObjectId revision_id{};
    forkfs::String local_revision;
    forkfs::String forked_world;
    uint64_t ancestors_hydrated = 0;
    uint64_t hydrated_objects = 0;
    uint64_t hydrated_bytes = 0;
    uint64_t reused_local_objects = 0;
    uint64_t cache_hits = 0;

    forkfs::String to_json() const;
};

struct RemoteAncestryItem {
    ObjectId revision_id{};
    ObjectId manifest_id{};
    ObjectId parent_revision_id{};
    uint64_t source_sequence = 0;
    uint64_t object_count = 0;
    uint64_t payload_bytes = 0;
    forkfs::String verified_at;
};

struct RemoteAncestryPage {
    std::vector<RemoteAncestryItem> items;
    forkfs::String next_cursor;
};

struct RemoteReflogEntry {
    uint64_t generation = 0;
    forkfs::String action; // "cas" or "delete"
    ObjectId revision_id{};
    ObjectId manifest_id{};
    ObjectId previous_revision_id{};
    forkfs::String publisher;
    forkfs::String timestamp;
    forkfs::String receipt_id;
    bool available = false;
};

struct RemoteReflogPage {
    forkfs::String ref;
    std::vector<RemoteReflogEntry> items;
    forkfs::String next_cursor;
};

struct RemoteReadStats {
    uint64_t remote_fetches = 0;
    uint64_t cache_hits = 0;
};

struct RemoteStatInfo {
    forkfs::String inode_id;
    bool directory = false;
    bool symlink = false;
    bool chunked = false;
    bool fifo = false;
    bool socket = false;
    bool xattrs = false;
    uint32_t mode = 0;
    uint64_t links = 0;
    uint64_t size = 0;
    uint32_t flags = 0;
    uint64_t modified_ns = 0;
    uint64_t changed_ns = 0;
    uint64_t accessed_ns = 0;
    uint64_t birth_ns = 0;
    forkfs::String symlink_target;
};

// Phase 3 remote revision provider speaking the ForkFS Revision Service HTTP v1 API.
class RemoteRevisionProvider : public RevisionProvider {
public:
    explicit RemoteRevisionProvider(RemoteServiceConfig config);

    bool is_remote() const override { return true; }
    std::optional<RefHead> resolve_ref(const forkfs::String& ref_name) override;
    std::optional<RefHead> resolve_ref_at(const forkfs::String& ref_name, const forkfs::String& at_rfc3339);
    RemoteReflogPage get_reflog_page(const forkfs::String& ref_name,
                                     size_t limit = 64,
                                     const forkfs::String& cursor = "",
                                     const forkfs::String& since_rfc3339 = "",
                                     const forkfs::String& until_rfc3339 = "");
    std::vector<RefHead> list_refs(const forkfs::String& prefix = "") override;
    std::optional<RevisionMeta> get_revision_meta(const ObjectId& revision_id) override;
    Bytes get_object(const ObjectId& id) override;

    // Fetches a single object scoped to an explicit revision or pin (populates ReadCache with singleflight).
    Bytes get_object_scoped(const forkfs::String& scope_kind,
                            const forkfs::String& scope_id,
                            const ObjectId& id);

    // Walks remote revision ancestry from tip -> oldest via GET /revisions/{rev}/ancestry.
    std::vector<ObjectId> get_ancestry_tip_first(const ObjectId& tip_revision);

    // Fetches a single page of detailed remote ancestry records without downloading file trees.
    RemoteAncestryPage get_ancestry_page(const ObjectId& tip_revision,
                                         size_t limit = 64,
                                         const forkfs::String& cursor = "");

    // Fetches full validated capabilities JSON from GET /capabilities.
    RevJson get_capabilities_json();

    // Receipt reconciliation via GET /receipts/{receipt_id} or GET /receipts?ref=...&request_id=...
    std::optional<PublishReceipt> get_receipt_by_id(const forkfs::String& receipt_id);
    std::optional<PublishReceipt> get_receipt_by_request(const forkfs::String& ref_name,
                                                         const forkfs::String& request_id);

    // Walks and cryptographically verifies the complete FFIN0001 Merkle inventory tree.
    std::vector<RevInventoryEntry> walk_inventory(const ObjectId& revision_id,
                                                  const ObjectId& inventory_root,
                                                  uint64_t expected_object_count,
                                                  uint64_t expected_payload_bytes,
                                                  const std::function<void()>& on_progress = {});

    // Fetches verified objects via POST /objects:batch-get (chunked <= 1024 records, <= 16 MiB payload).
    std::vector<RevPackRecord> batch_get_objects(const forkfs::String& scope_kind,
                                                 const forkfs::String& scope_id,
                                                 const std::vector<RevInventoryEntry>& entries,
                                                 uint64_t* cache_hits_out = nullptr);

    // Streams verified <= 16 MiB batches directly to `on_batch` so large hydrations stay bounded in RAM.
    void batch_get_objects_stream(const forkfs::String& scope_kind,
                                  const forkfs::String& scope_id,
                                  const std::vector<RevInventoryEntry>& entries,
                                  const std::function<void(std::vector<RevPackRecord>&&)>& on_batch,
                                  uint64_t* cache_hits_out = nullptr,
                                  const std::function<void()>& on_progress = {});

    // Negotiates and validates protocol/codecs/limits via GET /capabilities (cached per instance).
    ServiceLimits negotiate_capabilities();

    // Server-side lease/pin management.
    forkfs::String create_pin(const std::vector<ObjectId>& revision_ids,
                           const forkfs::String& reason = "hydrate");
    void renew_pin(const forkfs::String& pin_id);
    void release_pin(const forkfs::String& pin_id);

    // Internal lease-aware renewal helpers (return optional RFC3339 UTC expiry epoch seconds).
    std::pair<forkfs::String, std::optional<int64_t>> create_pin_with_expiry(
        const std::vector<ObjectId>& revision_ids,
        const forkfs::String& reason = "hydrate",
        int64_t ttl_seconds = 0);
    std::optional<int64_t> renew_pin_with_expiry(const forkfs::String& pin_id, int64_t ttl_seconds = 0);
    std::optional<int64_t> renew_upload_with_expiry(const forkfs::String& upload_id, int64_t lease_seconds = 0);

    // End-to-end parent-first publish (persists publish_job + local PublishPinGuard during transfer).
    PublishResult publish_revision(LocalRevisionProvider& local, const PublishOptions& opts);
    // Resumes a persisted PINNED/UPLOADING/SERVER_VERIFIED/FAILED publish_job (with receipt reconciliation).
    PublishResult resume_publish_job(LocalRevisionProvider& local, const forkfs::String& job_id);
    // Cancels a non-published job, optionally aborting its remote staging upload and releasing local publish_pin.
    static PublishJobRecord cancel_publish_job(Container& container,
                                               const forkfs::String& job_id,
                                               RemoteRevisionProvider* remote = nullptr);
    void abort_upload(const forkfs::String& upload_id);

    // End-to-end pull / hydrate with remote Pin + parent-first ancestor hydration + local verification.
    PullResult pull_revision(LocalRevisionProvider& local, const PullOptions& opts);

    ReadCache& read_cache() { return cache_; }
    const ReadCache& read_cache() const { return cache_; }
    const RemoteServiceConfig& config() const { return cfg_; }

private:
    RevHttpResponse do_request_with_retry(const forkfs::String& method,
                                          const forkfs::String& path_and_query,
                                          const std::map<forkfs::String, forkfs::String>& extra_headers,
                                          const Bytes& body,
                                          bool allow_retry) const;
    static void throw_api_error(const RevHttpResponse& resp, const forkfs::String& context);
    static RevJson parse_json_response(const RevHttpResponse& resp, const forkfs::String& context);
    static RefHead parse_ref_json(const RevJson& v);
    static RevisionMeta parse_revision_meta_json(const RevJson& v);
    static PublishReceipt parse_receipt_json(const RevJson& v);
    ServiceLimits parse_and_cache_capabilities(const RevJson& j);

    forkfs::String repo_prefix() const;
    int64_t resolve_lease_seconds(int64_t requested) const;

    RemoteServiceConfig cfg_;
    RepoIdBytes repo_bytes_{};
    RevHttpClient http_;
    ReadCache cache_;
    mutable std::mutex caps_mu_;
    mutable std::optional<ServiceLimits> negotiated_limits_;
};

// Zero-hydration on-demand reader for a remote committed revision.
// Fetches only the exact FFTRNO01 BST nodes, inode records, and file chunks needed
// through RemoteRevisionProvider's verified ReadCache under a remote mount_ro pin.
class RemoteTreeReader {
public:
    RemoteTreeReader(RemoteRevisionProvider& remote, const ObjectId& revision_id);
    ~RemoteTreeReader();
    RemoteTreeReader(const RemoteTreeReader&) = delete;
    RemoteTreeReader& operator=(const RemoteTreeReader&) = delete;

    const ObjectId& revision_id() const { return revision_id_; }
    const ObjectId& manifest_id() const { return manifest_id_; }
    const ObjectId& root_node_id() const { return root_node_id_; }
    RemoteReadStats stats() const { return stats_; }

    std::optional<ObjectId> lookup_value_id(const forkfs::String& key);
    std::optional<Bytes> lookup_bytes(const forkfs::String& key);
    std::vector<std::pair<forkfs::String, ObjectId>> list_prefix(const forkfs::String& prefix,
                                                              size_t max_entries = 100000);

    std::vector<forkfs::String> list_dir(const forkfs::String& path);
    RemoteStatInfo stat(const forkfs::String& path, bool follow_final = true);
    Bytes read_file(const forkfs::String& path,
                    uint64_t offset = 0,
                    std::optional<uint64_t> length = std::nullopt,
                    size_t max_bytes = 16 * 1024 * 1024);

private:
    void acquire_read_pin();
    void maybe_renew_pin();
    Bytes fetch_object(const ObjectId& id);
    std::map<ObjectId, Bytes> fetch_objects_batch(const std::vector<ObjectId>& ids);
    forkfs::String resolve_path(const forkfs::String& path, bool follow_final);
    RemoteStatInfo read_inode(const forkfs::String& inode_id);

    RemoteRevisionProvider& remote_;
    ObjectId revision_id_{};
    ObjectId manifest_id_{};
    ObjectId root_node_id_{};
    ServiceLimits limits_{};
    forkfs::String pin_id_;
    bool use_pin_scope_ = false;
    std::chrono::steady_clock::time_point next_renew_at_ = std::chrono::steady_clock::time_point::max();
    RemoteReadStats stats_{};
};

// Shared CLI and RPC command dispatcher for all remote revision commands.
// `args` starts with the command name (e.g. "fs-publish") and excludes the container path.
bool is_remote_revision_command(const forkfs::String& command);
forkfs::String run_remote_revision_command(Container& container,
                                        const std::vector<forkfs::String>& args,
                                        bool allow_token_env_flag = true);

} // namespace forkfs
