#pragma once
#include "revision_http.h"
#include "revision_service.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace forkfs {

struct RemoteServiceConfig {
    std::string endpoint;      // e.g. "http://127.0.0.1:8080"
    std::string repository_id; // 32 lowercase hex chars
    std::string bearer_token;  // optional Bearer token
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
    std::string revision_selector; // local revision name or 64-hex ID
    std::string ref_name;          // target remote ref, e.g. "main" or "release/v1"
    std::optional<uint64_t> expected_generation;
    std::string idempotency_key;   // auto-generated if empty
};

struct PublishResult {
    RefHead ref;
    PublishReceipt receipt;
    uint64_t uploaded_revisions = 0;
    uint64_t skipped_revisions = 0;
    uint64_t uploaded_objects = 0;
    uint64_t uploaded_bytes = 0;

    std::string to_json() const;
};

struct PullOptions {
    std::string ref_or_revision;   // remote ref name (if !by_id) or 64-hex revision_id (if by_id)
    bool by_id = false;
    std::string local_revision_name;
    std::string fork_world_name;   // optional: fork a writable World immediately after hydration
};

struct PullResult {
    ObjectId revision_id{};
    std::string local_revision;
    std::string forked_world;
    uint64_t ancestors_hydrated = 0;
    uint64_t hydrated_objects = 0;
    uint64_t hydrated_bytes = 0;
    uint64_t reused_local_objects = 0;
    uint64_t cache_hits = 0;

    std::string to_json() const;
};

// Phase 3 remote revision provider speaking the ForkFS Revision Service HTTP v1 API.
class RemoteRevisionProvider : public RevisionProvider {
public:
    explicit RemoteRevisionProvider(RemoteServiceConfig config);

    bool is_remote() const override { return true; }
    std::optional<RefHead> resolve_ref(const std::string& ref_name) override;
    std::vector<RefHead> list_refs(const std::string& prefix = "") override;
    std::optional<RevisionMeta> get_revision_meta(const ObjectId& revision_id) override;
    Bytes get_object(const ObjectId& id) override;

    // Fetches a single object scoped to an explicit revision or pin (populates ReadCache with singleflight).
    Bytes get_object_scoped(const std::string& scope_kind,
                            const std::string& scope_id,
                            const ObjectId& id);

    // Walks remote revision ancestry from tip -> oldest via GET /revisions/{rev}/ancestry.
    std::vector<ObjectId> get_ancestry_tip_first(const ObjectId& tip_revision);

    // Walks and cryptographically verifies the complete FFIN0001 Merkle inventory tree.
    std::vector<RevInventoryEntry> walk_inventory(const ObjectId& revision_id,
                                                  const ObjectId& inventory_root,
                                                  uint64_t expected_object_count,
                                                  uint64_t expected_payload_bytes,
                                                  const std::function<void()>& on_progress = {});

    // Fetches verified objects via POST /objects:batch-get (chunked <= 1024 records, <= 16 MiB payload).
    std::vector<RevPackRecord> batch_get_objects(const std::string& scope_kind,
                                                 const std::string& scope_id,
                                                 const std::vector<RevInventoryEntry>& entries,
                                                 uint64_t* cache_hits_out = nullptr);

    // Streams verified <= 16 MiB batches directly to `on_batch` so large hydrations stay bounded in RAM.
    void batch_get_objects_stream(const std::string& scope_kind,
                                  const std::string& scope_id,
                                  const std::vector<RevInventoryEntry>& entries,
                                  const std::function<void(std::vector<RevPackRecord>&&)>& on_batch,
                                  uint64_t* cache_hits_out = nullptr,
                                  const std::function<void()>& on_progress = {});

    // Negotiates and validates protocol/codecs/limits via GET /capabilities (cached per instance).
    ServiceLimits negotiate_capabilities();

    // Server-side lease/pin management.
    std::string create_pin(const std::vector<ObjectId>& revision_ids,
                           const std::string& reason = "hydrate");
    void renew_pin(const std::string& pin_id);
    void release_pin(const std::string& pin_id);

    // Internal lease-aware renewal helpers (return optional RFC3339 UTC expiry epoch seconds).
    std::pair<std::string, std::optional<int64_t>> create_pin_with_expiry(
        const std::vector<ObjectId>& revision_ids,
        const std::string& reason = "hydrate",
        int64_t ttl_seconds = 0);
    std::optional<int64_t> renew_pin_with_expiry(const std::string& pin_id, int64_t ttl_seconds = 0);
    std::optional<int64_t> renew_upload_with_expiry(const std::string& upload_id, int64_t lease_seconds = 0);

    // End-to-end parent-first publish (acquires local PublishPinGuard during transfer).
    PublishResult publish_revision(LocalRevisionProvider& local, const PublishOptions& opts);

    // End-to-end pull / hydrate with remote Pin + parent-first ancestor hydration + local verification.
    PullResult pull_revision(LocalRevisionProvider& local, const PullOptions& opts);

    ReadCache& read_cache() { return cache_; }
    const ReadCache& read_cache() const { return cache_; }

private:
    RevHttpResponse do_request_with_retry(const std::string& method,
                                          const std::string& path_and_query,
                                          const std::map<std::string, std::string>& extra_headers,
                                          const Bytes& body,
                                          bool allow_retry) const;
    static void throw_api_error(const RevHttpResponse& resp, const std::string& context);
    static RevJson parse_json_response(const RevHttpResponse& resp, const std::string& context);
    static RefHead parse_ref_json(const RevJson& v);
    static RevisionMeta parse_revision_meta_json(const RevJson& v);
    static PublishReceipt parse_receipt_json(const RevJson& v);

    std::string repo_prefix() const;
    int64_t resolve_lease_seconds(int64_t requested) const;

    RemoteServiceConfig cfg_;
    RepoIdBytes repo_bytes_{};
    RevHttpClient http_;
    ReadCache cache_;
    mutable std::mutex caps_mu_;
    mutable std::optional<ServiceLimits> negotiated_limits_;
};

// Shared CLI and RPC command dispatcher for fs-publish, fs-pull, fs-hydrate, and fs-remote-refs.
// `args` starts with the command name (e.g. "fs-publish") and excludes the container path.
bool is_remote_revision_command(const std::string& command);
std::string run_remote_revision_command(Container& container,
                                        const std::vector<std::string>& args,
                                        bool allow_token_env_flag = true);

} // namespace forkfs
