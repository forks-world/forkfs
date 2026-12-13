#include "remote_revision_provider.h"
#include "namespace.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <set>
#include <thread>

namespace forkfs {
namespace {

std::string bytes_to_str(const Bytes& b) {
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

Bytes str_to_bytes(std::string_view s) {
    return Bytes(reinterpret_cast<const unsigned char*>(s.data()),
                 reinterpret_cast<const unsigned char*>(s.data() + s.size()));
}

std::string req_str_field(const RevJson::Object& obj, const std::string& key, const std::string& ctx) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->second.is_string()) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", ctx + ": missing string field " + key, false);
    }
    return it->second.as_string();
}

uint64_t req_u64_str_field(const RevJson::Object& obj, const std::string& key, const std::string& ctx) {
    std::string s = req_str_field(obj, key, ctx);
    auto parsed = rev_parse_u64_string(s);
    if (!parsed) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", ctx + ": invalid u64 string field " + key, false);
    }
    return *parsed;
}

ObjectId req_hex32_field(const RevJson::Object& obj, const std::string& key, const std::string& ctx) {
    std::string s = req_str_field(obj, key, ctx);
    auto h = rev_hex_decode_32(s);
    if (!h) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", ctx + ": invalid 64-hex field " + key, false);
    }
    return *h;
}

std::optional<int64_t> parse_rfc3339_utc(std::string_view s) {
    // Expect YYYY-MM-DDTHH:MM:SS[.frac]Z
    if (s.size() < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') ||
        s[13] != ':' || s[16] != ':' || (s.back() != 'Z' && s.back() != 'z')) {
        return std::nullopt;
    }
    auto parse_int = [&](size_t pos, size_t len) -> std::optional<int64_t> {
        int64_t v = 0;
        auto r = std::from_chars(s.data() + pos, s.data() + pos + len, v);
        if (r.ec != std::errc{} || r.ptr != s.data() + pos + len) return std::nullopt;
        return v;
    };
    auto y = parse_int(0, 4);
    auto m = parse_int(5, 2);
    auto d = parse_int(8, 2);
    auto H = parse_int(11, 2);
    auto M = parse_int(14, 2);
    auto S = parse_int(17, 2);
    if (!y || !m || !d || !H || !M || !S) return std::nullopt;
    if (*m < 1 || *m > 12 || *d < 1 || *d > 31 || *H < 0 || *H > 23 || *M < 0 || *M > 59 || *S < 0 || *S > 60) {
        return std::nullopt;
    }
    // Howard Hinnant days_from_civil algorithm (portable UTC epoch days).
    int64_t yr = *y - (*m <= 2 ? 1 : 0);
    int64_t era = (yr >= 0 ? yr : yr - 399) / 400;
    int64_t yoe = yr - era * 400;
    int64_t doy = (153 * (*m + (*m > 2 ? -3 : 9)) + 2) / 5 + *d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + (*H) * 3600 + (*M) * 60 + std::min<int64_t>(*S, 59);
}

std::optional<int64_t> opt_expiry_field(const RevJson::Object& obj) {
    auto it = obj.find("expires_at");
    if (it == obj.end() || !it->second.is_string()) return std::nullopt;
    return parse_rfc3339_utc(it->second.as_string());
}

struct LeaseRenewTracker {
    std::chrono::steady_clock::time_point next_renew = std::chrono::steady_clock::time_point::max();

    void reset(std::optional<int64_t> expires_at_utc, int64_t fallback_lease_s = 900) {
        auto now_steady = std::chrono::steady_clock::now();
        int64_t remaining_s = fallback_lease_s;
        if (expires_at_utc) {
            int64_t now_utc = static_cast<int64_t>(std::time(nullptr));
            remaining_s = *expires_at_utc - now_utc;
        }
        if (remaining_s <= 1) {
            next_renew = now_steady;
        } else {
            int64_t wait_s = std::max<int64_t>(1, remaining_s / 2);
            next_renew = now_steady + std::chrono::seconds(wait_s);
        }
    }

    bool should_renew() const {
        return std::chrono::steady_clock::now() >= next_renew;
    }
};

struct RemotePinGuard {
    RemoteRevisionProvider* provider = nullptr;
    std::string pin_id;

    RemotePinGuard() = default;
    RemotePinGuard(RemoteRevisionProvider& p, std::string id) : provider(&p), pin_id(std::move(id)) {}
    RemotePinGuard(RemotePinGuard&& other) noexcept
        : provider(other.provider), pin_id(std::move(other.pin_id)) {
        other.provider = nullptr;
        other.pin_id.clear();
    }
    RemotePinGuard& operator=(RemotePinGuard&& other) noexcept {
        if (this != &other) {
            release();
            provider = other.provider;
            pin_id = std::move(other.pin_id);
            other.provider = nullptr;
            other.pin_id.clear();
        }
        return *this;
    }
    void release() {
        if (provider && !pin_id.empty()) {
            try {
                provider->release_pin(pin_id);
            } catch (...) {
            }
        }
        provider = nullptr;
        pin_id.clear();
    }
    ~RemotePinGuard() { release(); }
    RemotePinGuard(const RemotePinGuard&) = delete;
    RemotePinGuard& operator=(const RemotePinGuard&) = delete;
};

} // namespace

std::string PublishResult::to_json() const {
    RevJson::Object r;
    r["name"] = ref.name;
    r["revision_id"] = rev_hex_encode(ref.revision_id);
    r["manifest_id"] = rev_hex_encode(ref.manifest_id);
    r["generation"] = std::to_string(ref.generation);
    r["updated_at"] = ref.updated_at;
    r["publisher"] = ref.publisher;
    r["durability"] = ref.durability;

    RevJson::Object rc;
    rc["receipt_id"] = receipt.receipt_id;
    rc["request_id"] = receipt.request_id;
    rc["repository_id"] = receipt.repository_id;
    rc["ref"] = receipt.ref;
    rc["revision_id"] = rev_hex_encode(receipt.revision_id);
    rc["manifest_id"] = rev_hex_encode(receipt.manifest_id);
    rc["inventory_root"] = rev_hex_encode(receipt.inventory_root);
    rc["generation"] = std::to_string(receipt.generation);
    rc["durability"] = receipt.durability;
    rc["committed_at"] = receipt.committed_at;

    RevJson::Object out;
    out["ref"] = RevJson(std::move(r));
    out["receipt"] = RevJson(std::move(rc));
    out["uploaded_revisions"] = std::to_string(uploaded_revisions);
    out["skipped_revisions"] = std::to_string(skipped_revisions);
    out["uploaded_objects"] = std::to_string(uploaded_objects);
    out["uploaded_bytes"] = std::to_string(uploaded_bytes);
    return rev_serialize_json(RevJson(std::move(out))) + "\n";
}

std::string PullResult::to_json() const {
    RevJson::Object out;
    out["revision_id"] = rev_hex_encode(revision_id);
    out["local_revision"] = local_revision;
    if (!forked_world.empty()) out["forked_world"] = forked_world;
    out["ancestors_hydrated"] = std::to_string(ancestors_hydrated);
    out["hydrated_objects"] = std::to_string(hydrated_objects);
    out["hydrated_bytes"] = std::to_string(hydrated_bytes);
    out["reused_local_objects"] = std::to_string(reused_local_objects);
    out["cache_hits"] = std::to_string(cache_hits);
    return rev_serialize_json(RevJson(std::move(out))) + "\n";
}

RemoteRevisionProvider::RemoteRevisionProvider(RemoteServiceConfig config)
    : cfg_(std::move(config)),
      http_(cfg_.endpoint,
            RevHttpClient::Options{cfg_.connect_timeout_ms, cfg_.io_timeout_ms, 32 * 1024 * 1024}),
      cache_(cfg_.read_cache_bytes) {
    auto rb = rev_hex_decode_16(cfg_.repository_id);
    if (!rb) {
        throw std::runtime_error("repository_id must be 32 lowercase hex characters");
    }
    repo_bytes_ = *rb;
}

std::string RemoteRevisionProvider::repo_prefix() const {
    return "/v1/repositories/" + cfg_.repository_id;
}

int64_t RemoteRevisionProvider::resolve_lease_seconds(int64_t requested) const {
    std::lock_guard<std::mutex> lk(caps_mu_);
    int64_t def_s = negotiated_limits_ ? negotiated_limits_->default_lease_seconds : 900;
    int64_t max_s = negotiated_limits_ ? negotiated_limits_->max_lease_seconds : 3600;
    int64_t chosen = (requested > 0) ? requested : def_s;
    return std::clamp<int64_t>(chosen, 1, std::max<int64_t>(1, max_s));
}

ServiceLimits RemoteRevisionProvider::negotiate_capabilities() {
    {
        std::lock_guard<std::mutex> lk(caps_mu_);
        if (negotiated_limits_) return *negotiated_limits_;
    }

    auto resp = do_request_with_retry("GET", repo_prefix() + "/capabilities", {}, {}, true);
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "GET capabilities");
    }
    RevJson j = parse_json_response(resp, "GET capabilities");
    const auto& o = j.as_object();

    std::string proto = req_str_field(o, "protocol", "GET capabilities");
    if (proto != "forkfs.revision-service/1") {
        throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                   "unsupported revision service protocol: " + proto, false);
    }
    if (auto rit = o.find("repository_id"); rit != o.end()) {
        if (!rit->second.is_string() || rit->second.as_string() != cfg_.repository_id) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "capabilities repository_id mismatch", false);
        }
    }

    auto cit = o.find("codecs");
    if (cit == o.end() || !cit->second.is_object()) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET capabilities missing codecs object", false);
    }
    const auto& codecs = cit->second.as_object();
    auto require_codec = [&](const std::string& group, const std::string& needed) {
        auto git = codecs.find(group);
        if (git == codecs.end() || !git->second.is_array()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities missing codecs." + group, false);
        }
        for (const auto& entry : git->second.as_array()) {
            if (entry.is_string() && entry.as_string() == needed) return;
        }
        throw RevisionServiceError(502, "UNSUPPORTED_CODEC",
                                   "revision service does not support required codec " + needed +
                                       " in codecs." + group,
                                   false);
    };
    require_codec("revisions", "FFREV001");
    require_codec("manifests", "FFTREE01");
    require_codec("tree_nodes", "FFTRNO01");
    require_codec("packs", "FFPK0001");
    require_codec("inventory", "FFIN0001");

    auto lit = o.find("limits");
    if (lit == o.end() || !lit->second.is_object()) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET capabilities missing limits object", false);
    }
    const auto& lo = lit->second.as_object();
    auto parse_pos_limit = [&](const std::string& key, size_t client_max) -> size_t {
        uint64_t v = req_u64_str_field(lo, key, "GET capabilities limits");
        if (v == 0) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities limit must be > 0: " + key, false);
        }
        return static_cast<size_t>(std::min<uint64_t>(v, client_max));
    };

    ServiceLimits limits;
    limits.max_object_bytes = parse_pos_limit("max_object_bytes", kRevMaxObjectBytes);
    limits.max_pack_records = parse_pos_limit("max_pack_records", kRevMaxPackRecords);
    limits.max_pack_payload_bytes = parse_pos_limit("max_pack_payload_bytes", kRevMaxPackPayloadBytes);
    limits.max_missing_query_ids = parse_pos_limit("max_missing_query_ids", kRevMaxMissingQueryIds);
    limits.max_pin_revisions = parse_pos_limit("max_pin_revisions", 64);

    if (auto dit = lo.find("default_lease_seconds"); dit != lo.end()) {
        if (!dit->second.is_string()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities default_lease_seconds must be u64 string", false);
        }
        auto v = rev_parse_u64_string(dit->second.as_string());
        if (!v || *v == 0) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities invalid default_lease_seconds", false);
        }
        limits.default_lease_seconds = static_cast<int64_t>(std::min<uint64_t>(*v, 86400));
    }
    if (auto xit = lo.find("max_lease_seconds"); xit != lo.end()) {
        if (!xit->second.is_string()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities max_lease_seconds must be u64 string", false);
        }
        auto v = rev_parse_u64_string(xit->second.as_string());
        if (!v || *v == 0) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities invalid max_lease_seconds", false);
        }
        limits.max_lease_seconds = static_cast<int64_t>(std::min<uint64_t>(*v, 86400));
    }
    limits.default_lease_seconds = std::min(limits.default_lease_seconds, limits.max_lease_seconds);
    if (auto mit = lo.find("max_upload_lifetime_seconds"); mit != lo.end()) {
        if (!mit->second.is_string()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities max_upload_lifetime_seconds must be u64 string", false);
        }
        auto v = rev_parse_u64_string(mit->second.as_string());
        if (!v || *v == 0) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "GET capabilities invalid max_upload_lifetime_seconds", false);
        }
        limits.max_upload_lifetime_seconds = static_cast<int64_t>(std::min<uint64_t>(*v, 7ULL * 86400ULL));
    }

    std::lock_guard<std::mutex> lk(caps_mu_);
    negotiated_limits_ = limits;
    return limits;
}

RevHttpResponse RemoteRevisionProvider::do_request_with_retry(
    const std::string& method,
    const std::string& path_and_query,
    const std::map<std::string, std::string>& extra_headers,
    const Bytes& body,
    bool allow_retry) const {
    std::map<std::string, std::string> hdrs = extra_headers;
    hdrs["X-ForkFS-Protocol"] = "forkfs.revision-service/1";
    if (!cfg_.bearer_token.empty()) {
        hdrs["Authorization"] = "Bearer " + cfg_.bearer_token;
    }

    int attempts = allow_retry ? std::max(1, cfg_.max_retries + 1) : 1;
    int backoff_ms = 100;
    RevHttpResponse last;

    for (int i = 0; i < attempts; ++i) {
        last = http_.request(method, path_and_query, hdrs, body);
        if (last.client_error) {
            return last;
        }
        if (last.transport_error.empty() && last.status > 0) {
            bool retryable_status = (last.status == 429 || last.status == 502 ||
                                     last.status == 503 || last.status == 504);
            if (!retryable_status) return last;
            // Respect non-retryable 503 error envelopes (e.g. STORAGE_READ_ONLY, STORAGE_FENCED, BACKEND_CORRUPT).
            auto parsed = rev_parse_json_strict(bytes_to_str(last.body));
            if (parsed.ok && parsed.value.is_object()) {
                const auto& o = parsed.value.as_object();
                if (auto eit = o.find("error"); eit != o.end() && eit->second.is_object()) {
                    const auto& eo = eit->second.as_object();
                    if (auto rit = eo.find("retryable"); rit != eo.end() && rit->second.is_bool() &&
                        !rit->second.as_bool()) {
                        return last;
                    }
                }
            }
        }
        if (i + 1 < attempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, 2000);
        }
    }
    return last;
}

void RemoteRevisionProvider::throw_api_error(const RevHttpResponse& resp, const std::string& context) {
    if (!resp.transport_error.empty()) {
        throw RevisionServiceError(resp.client_error ? 400 : 0,
                                   resp.client_error ? "INVALID_ARGUMENT" : "TRANSPORT_ERROR",
                                   context + ": " + resp.transport_error,
                                   !resp.client_error);
    }
    std::string code = "HTTP_" + std::to_string(resp.status);
    std::string msg = context + " failed (HTTP " + std::to_string(resp.status) + ")";
    bool retryable = (resp.status == 429 || resp.status == 503);

    auto parsed = rev_parse_json_strict(bytes_to_str(resp.body));
    if (parsed.ok && parsed.value.is_object()) {
        const auto& o = parsed.value.as_object();
        if (auto eit = o.find("error"); eit != o.end() && eit->second.is_object()) {
            const auto& eo = eit->second.as_object();
            if (auto cit = eo.find("code"); cit != eo.end() && cit->second.is_string()) {
                code = cit->second.as_string();
            }
            if (auto mit = eo.find("message"); mit != eo.end() && mit->second.is_string()) {
                msg = context + " [" + code + "]: " + mit->second.as_string();
            }
            if (auto rit = eo.find("retryable"); rit != eo.end() && rit->second.is_bool()) {
                retryable = rit->second.as_bool();
            }
        }
    }
    throw RevisionServiceError(resp.status, std::move(code), msg, retryable);
}

RevJson RemoteRevisionProvider::parse_json_response(const RevHttpResponse& resp, const std::string& context) {
    auto parsed = rev_parse_json_strict(bytes_to_str(resp.body));
    if (!parsed.ok || !parsed.value.is_object()) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                   context + ": invalid JSON response: " + parsed.error, false);
    }
    return std::move(parsed.value);
}

RefHead RemoteRevisionProvider::parse_ref_json(const RevJson& v) {
    if (!v.is_object()) throw RevisionServiceError(502, "PROTOCOL_ERROR", "ref entry is not an object", false);
    const auto& o = v.as_object();
    RefHead head;
    head.name = req_str_field(o, "name", "ref");
    head.revision_id = req_hex32_field(o, "revision_id", "ref");
    head.manifest_id = req_hex32_field(o, "manifest_id", "ref");
    head.generation = req_u64_str_field(o, "generation", "ref");
    if (auto it = o.find("updated_at"); it != o.end() && it->second.is_string()) head.updated_at = it->second.as_string();
    if (auto it = o.find("publisher"); it != o.end() && it->second.is_string()) head.publisher = it->second.as_string();
    if (auto it = o.find("durability"); it != o.end() && it->second.is_string()) head.durability = it->second.as_string();
    return head;
}

RevisionMeta RemoteRevisionProvider::parse_revision_meta_json(const RevJson& v) {
    if (!v.is_object()) throw RevisionServiceError(502, "PROTOCOL_ERROR", "revision metadata is not an object", false);
    const auto& o = v.as_object();
    RevisionMeta m;
    m.revision_id = req_hex32_field(o, "revision_id", "revision");
    m.manifest_id = req_hex32_field(o, "manifest_id", "revision");
    if (auto pit = o.find("parent_revision_id"); pit != o.end() && pit->second.is_null()) {
        m.parent_revision_id = ObjectId{};
    } else {
        m.parent_revision_id = req_hex32_field(o, "parent_revision_id", "revision");
    }
    m.source_sequence = req_u64_str_field(o, "source_sequence", "revision");
    m.inventory_root = req_hex32_field(o, "inventory_root", "revision");
    m.object_count = req_u64_str_field(o, "object_count", "revision");
    m.payload_bytes = req_u64_str_field(o, "payload_bytes", "revision");
    if (auto it = o.find("codecs_used"); it != o.end() && it->second.is_array()) {
        for (const auto& c : it->second.as_array()) {
            if (c.is_string()) m.codecs_used.push_back(c.as_string());
        }
    }
    if (auto it = o.find("verified_at"); it != o.end() && it->second.is_string()) {
        m.verified_at = it->second.as_string();
    }
    return m;
}

PublishReceipt RemoteRevisionProvider::parse_receipt_json(const RevJson& v) {
    if (!v.is_object()) throw RevisionServiceError(502, "PROTOCOL_ERROR", "receipt is not an object", false);
    const auto& o = v.as_object();
    PublishReceipt r;
    r.receipt_id = req_str_field(o, "receipt_id", "receipt");
    r.request_id = req_str_field(o, "request_id", "receipt");
    r.repository_id = req_str_field(o, "repository_id", "receipt");
    r.ref = req_str_field(o, "ref", "receipt");
    r.revision_id = req_hex32_field(o, "revision_id", "receipt");
    r.manifest_id = req_hex32_field(o, "manifest_id", "receipt");
    r.inventory_root = req_hex32_field(o, "inventory_root", "receipt");
    r.generation = req_u64_str_field(o, "generation", "receipt");
    r.durability = req_str_field(o, "durability", "receipt");
    r.committed_at = req_str_field(o, "committed_at", "receipt");
    return r;
}

std::optional<RefHead> RemoteRevisionProvider::resolve_ref(const std::string& ref_name) {
    auto resp = do_request_with_retry("GET", repo_prefix() + "/refs/" + rev_url_encode(ref_name), {}, {}, true);
    if (resp.transport_error.empty() && resp.status == 404) return std::nullopt;
    if (!resp.transport_error.empty() || resp.status != 200) throw_api_error(resp, "GET ref " + ref_name);
    return parse_ref_json(parse_json_response(resp, "GET ref"));
}

std::vector<RefHead> RemoteRevisionProvider::list_refs(const std::string& prefix) {
    std::vector<RefHead> out;
    std::string cursor;
    std::set<std::string> seen_cursors;
    constexpr size_t kMaxPages = 10000;
    for (size_t page = 0; page < kMaxPages; ++page) {
        std::string path = repo_prefix() + "/refs?limit=200";
        if (!prefix.empty()) path += "&prefix=" + rev_url_encode(prefix);
        if (!cursor.empty()) path += "&cursor=" + rev_url_encode(cursor);

        auto resp = do_request_with_retry("GET", path, {}, {}, true);
        if (!resp.transport_error.empty() || resp.status != 200) throw_api_error(resp, "GET refs");
        RevJson j = parse_json_response(resp, "GET refs");
        const auto& o = j.as_object();
        auto rit = o.find("refs");
        if (rit == o.end() || !rit->second.is_array()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET refs missing refs array", false);
        }
        const auto& arr = rit->second.as_array();
        for (const auto& item : arr) {
            out.push_back(parse_ref_json(item));
        }
        auto nit = o.find("next_cursor");
        if (nit == o.end() || nit->second.is_null() || !nit->second.is_string() || nit->second.as_string().empty()) {
            return out;
        }
        std::string next = nit->second.as_string();
        if (arr.empty() || !seen_cursors.insert(next).second) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET refs pagination stalled or cycled", false);
        }
        cursor = std::move(next);
    }
    throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET refs exceeded pagination limit", false);
}

std::optional<RevisionMeta> RemoteRevisionProvider::get_revision_meta(const ObjectId& revision_id) {
    std::string rhex = rev_hex_encode(revision_id);
    auto resp = do_request_with_retry("GET", repo_prefix() + "/revisions/" + rhex, {}, {}, true);
    if (resp.transport_error.empty() && resp.status == 404) return std::nullopt;
    if (!resp.transport_error.empty() || resp.status != 200) throw_api_error(resp, "GET revision " + rhex);
    RevisionMeta meta = parse_revision_meta_json(parse_json_response(resp, "GET revision"));
    if (meta.revision_id != revision_id) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", "server returned mismatched revision_id", false);
    }
    return meta;
}

Bytes RemoteRevisionProvider::get_object(const ObjectId& id) {
    if (auto hit = cache_.try_get(id)) return *hit;
    throw RevisionServiceError(400, "SCOPE_REQUIRED",
                               "remote object reads require a revision or pin scope", false);
}

Bytes RemoteRevisionProvider::get_object_scoped(const std::string& scope_kind,
                                                const std::string& scope_id,
                                                const ObjectId& id) {
    return cache_.get_or_fetch(id, [&](const ObjectId& oid) -> Bytes {
        auto recs = batch_get_objects(scope_kind, scope_id, {{oid, 0}}, nullptr);
        if (recs.size() != 1 || recs[0].object_id != oid) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                       "batch-get did not return requested object " + rev_hex_encode(oid), false);
        }
        return std::move(recs[0].payload);
    });
}

std::vector<ObjectId> RemoteRevisionProvider::get_ancestry_tip_first(const ObjectId& tip_revision) {
    std::vector<ObjectId> chain;
    std::set<ObjectId> seen;
    std::set<std::string> seen_cursors;
    std::string rhex = rev_hex_encode(tip_revision);
    std::string cursor;
    constexpr size_t kMaxPages = 10000;

    for (size_t page = 0; page < kMaxPages; ++page) {
        std::string path = repo_prefix() + "/revisions/" + rhex + "/ancestry?limit=256";
        if (!cursor.empty()) path += "&cursor=" + rev_url_encode(cursor);

        auto resp = do_request_with_retry("GET", path, {}, {}, true);
        if (!resp.transport_error.empty() || resp.status != 200) {
            throw_api_error(resp, "GET ancestry " + rhex);
        }
        RevJson j = parse_json_response(resp, "GET ancestry");
        const auto& o = j.as_object();
        auto rit = o.find("items");
        if (rit == o.end() || !rit->second.is_array()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET ancestry missing items array", false);
        }
        const auto& items = rit->second.as_array();
        for (const auto& entry : items) {
            if (!entry.is_object()) {
                throw RevisionServiceError(502, "PROTOCOL_ERROR", "invalid ancestry entry", false);
            }
            ObjectId id = req_hex32_field(entry.as_object(), "revision_id", "ancestry");
            if (!seen.insert(id).second) {
                throw RevisionServiceError(502, "PROTOCOL_ERROR", "cycle in remote ancestry response", false);
            }
            chain.push_back(id);
        }
        auto nit = o.find("next_cursor");
        if (nit == o.end() || nit->second.is_null() || !nit->second.is_string() || nit->second.as_string().empty()) {
            return chain;
        }
        std::string next = nit->second.as_string();
        if (items.empty() || !seen_cursors.insert(next).second) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET ancestry pagination stalled or cycled", false);
        }
        cursor = std::move(next);
    }
    throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET ancestry exceeded pagination limit", false);
}

std::vector<RevInventoryEntry> RemoteRevisionProvider::walk_inventory(const ObjectId& revision_id,
                                                                      const ObjectId& inventory_root,
                                                                      uint64_t expected_object_count,
                                                                      uint64_t expected_payload_bytes,
                                                                      const std::function<void()>& on_progress) {
    std::string rhex = rev_hex_encode(revision_id);
    std::vector<RevInventoryEntry> entries;
    entries.reserve(static_cast<size_t>(std::min<uint64_t>(expected_object_count, 65536)));

    struct BranchAcc {
        uint64_t expected_count = 0;
        uint64_t expected_bytes = 0;
        uint64_t seen_count = 0;
        uint64_t seen_bytes = 0;
        size_t remaining_children = 0;
    };
    struct StackItem {
        ObjectId hash{};
        std::string expected_prefix;
        size_t parent_acc = static_cast<size_t>(-1);
    };
    std::vector<BranchAcc> branch_accs;
    std::vector<StackItem> stack;
    stack.push_back({inventory_root, "", static_cast<size_t>(-1)});
    std::set<ObjectId> visited_nodes;
    const size_t max_nodes = static_cast<size_t>(
        std::min<uint64_t>(500000ULL, expected_object_count * 4ULL + 256ULL));

    uint64_t total_bytes = 0;
    while (!stack.empty()) {
        auto item = std::move(stack.back());
        stack.pop_back();
        if (visited_nodes.size() >= max_nodes) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                       "remote Merkle inventory node count exceeded safe bound", false);
        }
        if (!visited_nodes.insert(item.hash).second) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "cycle in remote Merkle inventory", false);
        }
        if (on_progress) on_progress();

        std::string nhex = rev_hex_encode(item.hash);
        auto resp = do_request_with_retry(
            "GET", repo_prefix() + "/revisions/" + rhex + "/inventory/" + nhex,
            {{"Accept", "application/vnd.forkfs.inventory.v1"}}, {}, true);
        if (!resp.transport_error.empty() || resp.status != 200) {
            throw_api_error(resp, "GET inventory " + nhex);
        }

        auto ver = rev_decode_and_verify_inventory_node(resp.body, item.hash);
        if (!ver.ok) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                       "remote inventory node verification failed: " + ver.error, false);
        }
        if (ver.node.prefix != item.expected_prefix) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                       "remote inventory node prefix mismatch", false);
        }
        if (item.expected_prefix.empty()) {
            if (ver.node.subtree_object_count != expected_object_count ||
                ver.node.subtree_payload_bytes != expected_payload_bytes) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                           "inventory root summary does not match revision metadata", false);
            }
        }
        if (item.parent_acc != static_cast<size_t>(-1)) {
            auto& acc = branch_accs[item.parent_acc];
            if (ver.node.subtree_object_count > acc.expected_count - acc.seen_count ||
                ver.node.subtree_payload_bytes > acc.expected_bytes - acc.seen_bytes) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                           "inventory child subtree exceeds parent branch summary", false);
            }
            acc.seen_count += ver.node.subtree_object_count;
            acc.seen_bytes += ver.node.subtree_payload_bytes;
            --acc.remaining_children;
            if (acc.remaining_children == 0 &&
                (acc.seen_count != acc.expected_count || acc.seen_bytes != acc.expected_bytes)) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                           "inventory branch children sum does not match parent summary", false);
            }
        }

        if (!ver.node.is_branch) {
            for (const auto& e : ver.node.entries) {
                if (entries.size() >= expected_object_count ||
                    e.payload_len > expected_payload_bytes - total_bytes) {
                    throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                               "inventory entries exceed advertised count/bytes", false);
                }
                total_bytes += e.payload_len;
                entries.push_back(e);
            }
        } else {
            static constexpr char kHex[] = "0123456789abcdef";
            size_t acc_idx = branch_accs.size();
            branch_accs.push_back({ver.node.subtree_object_count,
                                   ver.node.subtree_payload_bytes,
                                   0,
                                   0,
                                   ver.node.child_hashes.size()});
            std::vector<StackItem> children;
            size_t idx = 0;
            for (int b = 0; b < 16; ++b) {
                if (ver.node.child_bitmap & (1U << b)) {
                    children.push_back({ver.node.child_hashes[idx++],
                                        item.expected_prefix + kHex[b],
                                        acc_idx});
                }
            }
            // Push in reverse so lexicographical order is preserved when popping.
            for (auto it = children.rbegin(); it != children.rend(); ++it) {
                stack.push_back(std::move(*it));
            }
        }
    }

    if (entries.size() != expected_object_count || total_bytes != expected_payload_bytes) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                   "walked inventory entries do not match revision count/bytes", false);
    }
    return entries;
}

void RemoteRevisionProvider::batch_get_objects_stream(
    const std::string& scope_kind,
    const std::string& scope_id,
    const std::vector<RevInventoryEntry>& entries,
    const std::function<void(std::vector<RevPackRecord>&&)>& on_batch,
    uint64_t* cache_hits_out,
    const std::function<void()>& on_progress) {
    const ServiceLimits limits = negotiate_capabilities();

    std::vector<RevPackRecord> cached_batch;
    uint64_t cached_bytes = 0;
    auto flush_cached = [&]() {
        if (cached_batch.empty()) return;
        on_batch(std::move(cached_batch));
        cached_batch.clear();
        cached_bytes = 0;
    };

    std::vector<RevInventoryEntry> uncached;
    uncached.reserve(entries.size());
    for (const auto& e : entries) {
        if (auto hit = cache_.try_get(e.object_id)) {
            if (cache_hits_out) ++(*cache_hits_out);
            size_t hsz = hit->size();
            if (!cached_batch.empty() &&
                (cached_batch.size() >= limits.max_pack_records || cached_bytes + hsz > limits.max_pack_payload_bytes)) {
                flush_cached();
            }
            cached_bytes += hsz;
            cached_batch.push_back({e.object_id, std::move(*hit)});
        } else {
            uncached.push_back(e);
        }
    }
    flush_cached();

    if (uncached.empty()) return;

    // Sort and deduplicate uncached requests for strictly ascending object_ids contract.
    std::sort(uncached.begin(), uncached.end(),
              [](const RevInventoryEntry& a, const RevInventoryEntry& b) { return a.object_id < b.object_id; });
    uncached.erase(std::unique(uncached.begin(), uncached.end(),
                               [](const RevInventoryEntry& a, const RevInventoryEntry& b) {
                                   return a.object_id == b.object_id;
                               }),
                   uncached.end());

    ObjectId expected_ctx = rev_pack_context_hash(repo_bytes_, scope_kind, scope_id);
    const uint64_t fallback_obj_est =
        std::min<uint64_t>(limits.max_object_bytes, limits.max_pack_payload_bytes);

    size_t pos = 0;
    while (pos < uncached.size()) {
        if (on_progress) on_progress();
        std::vector<ObjectId> batch_ids;
        uint64_t batch_bytes = 0;
        while (pos < uncached.size() && batch_ids.size() < limits.max_pack_records) {
            if (uncached[pos].payload_len > limits.max_object_bytes ||
                uncached[pos].payload_len > limits.max_pack_payload_bytes) {
                throw RevisionServiceError(413, "OBJECT_TOO_LARGE",
                                           "remote object payload exceeds negotiated service pack limit", false);
            }
            uint64_t est = (uncached[pos].payload_len > 0) ? uncached[pos].payload_len : fallback_obj_est;
            if (!batch_ids.empty() && batch_bytes + est > limits.max_pack_payload_bytes) break;
            batch_bytes += est;
            batch_ids.push_back(uncached[pos].object_id);
            ++pos;
        }

        RevJson::Object scope_obj;
        if (scope_kind == "pin") {
            scope_obj["pin_id"] = scope_id;
        } else {
            scope_obj["revision_id"] = scope_id;
        }
        RevJson::Array id_arr;
        id_arr.reserve(batch_ids.size());
        for (const auto& oid : batch_ids) id_arr.emplace_back(rev_hex_encode(oid));

        RevJson::Object body_obj;
        body_obj["scope"] = RevJson(std::move(scope_obj));
        body_obj["object_ids"] = RevJson(std::move(id_arr));

        auto resp = do_request_with_retry("POST", repo_prefix() + "/objects:batch-get",
                                          {{"Content-Type", "application/json"},
                                           {"Accept", "application/vnd.forkfs.pack.v1"}},
                                          str_to_bytes(rev_serialize_json(RevJson(std::move(body_obj)))),
                                          true);
        if (!resp.transport_error.empty() || resp.status != 200) {
            throw_api_error(resp, "POST objects:batch-get");
        }
        auto dec = rev_decode_and_verify_pack(resp.body, expected_ctx,
                                              limits.max_object_bytes,
                                              limits.max_pack_records,
                                              limits.max_pack_payload_bytes);
        if (!dec.ok) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                       "FFPK0001 verification failed on batch-get: " + dec.error, false);
        }
        if (dec.records.size() != batch_ids.size()) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                       "batch-get returned unexpected record count", false);
        }
        for (size_t i = 0; i < dec.records.size(); ++i) {
            if (dec.records[i].object_id != batch_ids[i]) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                           "batch-get returned mismatched object_id", false);
            }
            cache_.put_verified(dec.records[i].object_id, dec.records[i].payload);
        }
        on_batch(std::move(dec.records));
    }
}

std::vector<RevPackRecord> RemoteRevisionProvider::batch_get_objects(
    const std::string& scope_kind,
    const std::string& scope_id,
    const std::vector<RevInventoryEntry>& entries,
    uint64_t* cache_hits_out) {
    std::vector<RevPackRecord> result;
    result.reserve(entries.size());
    batch_get_objects_stream(
        scope_kind, scope_id, entries,
        [&](std::vector<RevPackRecord>&& batch) {
            for (auto& rec : batch) result.push_back(std::move(rec));
        },
        cache_hits_out);
    return result;
}

std::pair<std::string, std::optional<int64_t>> RemoteRevisionProvider::create_pin_with_expiry(
    const std::vector<ObjectId>& revision_ids,
    const std::string& reason,
    int64_t ttl_seconds) {
    RevJson::Array sels;
    for (const auto& rev : revision_ids) {
        RevJson::Object s;
        s["revision_id"] = rev_hex_encode(rev);
        sels.emplace_back(std::move(s));
    }
    RevJson::Object body;
    body["selectors"] = RevJson(std::move(sels));
    body["ttl_seconds"] = std::to_string(resolve_lease_seconds(ttl_seconds));
    body["reason"] = reason;

    auto resp = do_request_with_retry("POST", repo_prefix() + "/pins",
                                      {{"Content-Type", "application/json"},
                                       {"Idempotency-Key", "pin-" + rev_random_hex(12)}},
                                      str_to_bytes(rev_serialize_json(RevJson(std::move(body)))),
                                      true);
    if (!resp.transport_error.empty() || (resp.status != 200 && resp.status != 201)) {
        throw_api_error(resp, "POST pins");
    }
    RevJson j = parse_json_response(resp, "POST pins");
    std::string pid = req_str_field(j.as_object(), "pin_id", "POST pins");
    return {std::move(pid), opt_expiry_field(j.as_object())};
}

std::string RemoteRevisionProvider::create_pin(const std::vector<ObjectId>& revision_ids,
                                               const std::string& reason) {
    return create_pin_with_expiry(revision_ids, reason).first;
}

std::optional<int64_t> RemoteRevisionProvider::renew_pin_with_expiry(const std::string& pin_id,
                                                                     int64_t ttl_seconds) {
    RevJson::Object body;
    body["ttl_seconds"] = std::to_string(resolve_lease_seconds(ttl_seconds));
    auto resp = do_request_with_retry("POST", repo_prefix() + "/pins/" + rev_url_encode(pin_id) + "/renew",
                                      {{"Content-Type", "application/json"}},
                                      str_to_bytes(rev_serialize_json(RevJson(std::move(body)))), true);
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "POST pins/renew");
    }
    auto parsed = rev_parse_json_strict(bytes_to_str(resp.body));
    if (parsed.ok && parsed.value.is_object()) {
        return opt_expiry_field(parsed.value.as_object());
    }
    return std::nullopt;
}

void RemoteRevisionProvider::renew_pin(const std::string& pin_id) {
    (void)renew_pin_with_expiry(pin_id);
}

std::optional<int64_t> RemoteRevisionProvider::renew_upload_with_expiry(const std::string& upload_id,
                                                                        int64_t lease_seconds) {
    RevJson::Object body;
    body["lease_seconds"] = std::to_string(resolve_lease_seconds(lease_seconds));
    auto resp = do_request_with_retry("POST", repo_prefix() + "/uploads/" + rev_url_encode(upload_id) + "/renew",
                                      {{"Content-Type", "application/json"}},
                                      str_to_bytes(rev_serialize_json(RevJson(std::move(body)))), true);
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "POST uploads/renew");
    }
    auto parsed = rev_parse_json_strict(bytes_to_str(resp.body));
    if (parsed.ok && parsed.value.is_object()) {
        return opt_expiry_field(parsed.value.as_object());
    }
    return std::nullopt;
}

void RemoteRevisionProvider::release_pin(const std::string& pin_id) {
    auto resp = do_request_with_retry("DELETE", repo_prefix() + "/pins/" + rev_url_encode(pin_id),
                                      {}, {}, true);
    if (!resp.transport_error.empty() || (resp.status != 200 && resp.status != 204 && resp.status != 404)) {
        throw_api_error(resp, "DELETE pin " + pin_id);
    }
}

PublishResult RemoteRevisionProvider::publish_revision(LocalRevisionProvider& local,
                                                       const PublishOptions& opts) {
    if (opts.ref_name.empty()) {
        throw std::runtime_error("publish requires non-empty ref_name");
    }
    std::string base_ikey = opts.idempotency_key.empty() ? ("pub-" + rev_random_hex(16)) : opts.idempotency_key;
    if (base_ikey.size() > 128) {
        throw std::runtime_error("idempotency_key exceeds 128 characters");
    }
    // Keep derived sub-request idempotency keys strictly <= 128 chars per API spec §1.3.
    std::string ikey_prefix = (base_ikey.size() <= 64)
                                  ? base_ikey
                                  : ("ik-" + rev_hex_encode(rev_sha256(base_ikey)).substr(0, 32));

    ObjectId target_rev = local.resolve_revision_selector(opts.revision_selector);

    // Negotiate service capabilities and limits before constructing any transfer batches (§4.1).
    const ServiceLimits limits = negotiate_capabilities();

    // Hold a persistent local publish_pin across the entire upload/commit/CAS sequence so local GC
    // (online or offline) cannot reclaim the revision or any ancestor while transferring.
    PublishPinGuard local_pin(local.container(), target_rev);

    // Parent-first ancestor chain: oldest ancestor -> ... -> target_rev.
    std::vector<ObjectId> chain = local.ancestor_chain_parent_first(target_rev);

    PublishResult result;
    for (const auto& rev_id : chain) {
        std::string rhex = rev_hex_encode(rev_id);

        // Skip revisions already verified on the Revision Service.
        if (get_revision_meta(rev_id).has_value()) {
            ++result.skipped_revisions;
            continue;
        }

        ClosureSummary closure = local.collect_closure(rev_id);

        // 1. Create upload session
        RevJson::Object ubody;
        ubody["revision_id"] = rhex;
        auto uresp = do_request_with_retry(
            "POST", repo_prefix() + "/uploads",
            {{"Content-Type", "application/json"},
             {"Idempotency-Key", ikey_prefix + "-u-" + rhex.substr(0, 12)}},
            str_to_bytes(rev_serialize_json(RevJson(std::move(ubody)))),
            true);
        if (!uresp.transport_error.empty() || (uresp.status != 200 && uresp.status != 201)) {
            throw_api_error(uresp, "POST uploads for " + rhex);
        }
        RevJson uj = parse_json_response(uresp, "POST uploads");
        std::string upload_id = req_str_field(uj.as_object(), "upload_id", "POST uploads");
        if (auto sit = uj.as_object().find("state");
            sit != uj.as_object().end() && sit->second.is_string() && sit->second.as_string() == "committed") {
            ++result.skipped_revisions;
            continue;
        }
        LeaseRenewTracker upload_lease;
        upload_lease.reset(opt_expiry_field(uj.as_object()), limits.default_lease_seconds);
        auto maybe_renew_upload = [&]() {
            if (upload_lease.should_renew()) {
                upload_lease.reset(renew_upload_with_expiry(upload_id), limits.default_lease_seconds);
            }
        };

        // 2. Query missing objects in sorted chunks bounded by negotiated max_missing_query_ids
        std::vector<ObjectId> all_ids;
        all_ids.reserve(closure.objects.size());
        for (const auto& [oid, _] : closure.objects) all_ids.push_back(oid);

        std::vector<ObjectId> missing_ids;
        std::set<ObjectId> missing_seen;
        for (size_t off = 0; off < all_ids.size(); off += limits.max_missing_query_ids) {
            maybe_renew_upload();
            size_t end = std::min(off + limits.max_missing_query_ids, all_ids.size());
            RevJson::Array arr;
            arr.reserve(end - off);
            for (size_t i = off; i < end; ++i) arr.emplace_back(rev_hex_encode(all_ids[i]));
            RevJson::Object mbody;
            mbody["object_ids"] = RevJson(std::move(arr));

            auto mresp = do_request_with_retry(
                "POST", repo_prefix() + "/uploads/" + rev_url_encode(upload_id) + "/objects:missing",
                {{"Content-Type", "application/json"}},
                str_to_bytes(rev_serialize_json(RevJson(std::move(mbody)))),
                true);
            if (!mresp.transport_error.empty() || mresp.status != 200) {
                throw_api_error(mresp, "POST objects:missing");
            }
            RevJson mj = parse_json_response(mresp, "POST objects:missing");
            auto mit = mj.as_object().find("missing_object_ids");
            if (mit == mj.as_object().end() || !mit->second.is_array()) {
                throw RevisionServiceError(502, "PROTOCOL_ERROR", "objects:missing response missing array", false);
            }
            for (const auto& mv : mit->second.as_array()) {
                if (!mv.is_string()) {
                    throw RevisionServiceError(502, "PROTOCOL_ERROR", "invalid object_id in objects:missing", false);
                }
                auto oh = rev_hex_decode_32(mv.as_string());
                if (!oh) {
                    throw RevisionServiceError(502, "PROTOCOL_ERROR", "malformed object_id in objects:missing", false);
                }
                if (!closure.objects.contains(*oh)) {
                    throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                               "objects:missing returned object_id not in closure", false);
                }
                if (missing_seen.insert(*oh).second) {
                    missing_ids.push_back(*oh);
                }
            }
        }

        // 3. Upload missing objects in FFPK0001 packs bounded by negotiated service limits
        ObjectId pack_ctx = rev_pack_context_hash(repo_bytes_, "upload", upload_id);
        size_t pos = 0;
        while (pos < missing_ids.size()) {
            maybe_renew_upload();
            std::vector<ObjectId> batch_ids;
            uint64_t batch_bytes = 0;
            while (pos < missing_ids.size() && batch_ids.size() < limits.max_pack_records) {
                uint64_t sz = closure.objects.at(missing_ids[pos]);
                if (sz > limits.max_object_bytes || sz > limits.max_pack_payload_bytes) {
                    throw RevisionServiceError(413, "OBJECT_TOO_LARGE",
                                               "object payload exceeds negotiated service limit", false);
                }
                if (!batch_ids.empty() && batch_bytes + sz > limits.max_pack_payload_bytes) break;
                batch_bytes += sz;
                batch_ids.push_back(missing_ids[pos]);
                ++pos;
            }
            std::vector<RevPackRecord> recs = local.read_objects_batch(batch_ids);
            Bytes pack_bytes = rev_encode_pack(pack_ctx, recs);
            // Derive pack Idempotency-Key from the pack's own trailing FFPK0001 digest so an
            // interrupted publish retrying with a smaller missing set never collides on pack_idx.
            std::string pack_sig = rev_hex_encode(pack_bytes.data() + pack_bytes.size() - 32, 16);

            auto presp = do_request_with_retry(
                "POST", repo_prefix() + "/uploads/" + rev_url_encode(upload_id) + "/packs",
                {{"Content-Type", "application/vnd.forkfs.pack.v1"},
                 {"Idempotency-Key", ikey_prefix + "-p-" + pack_sig}},
                pack_bytes,
                true);
            if (!presp.transport_error.empty() || presp.status != 200) {
                throw_api_error(presp, "POST upload pack");
            }
            result.uploaded_objects += recs.size();
            result.uploaded_bytes += batch_bytes;
        }

        // 4. Commit upload (triggers strict server-side closure validation + Merkle inventory generation)
        maybe_renew_upload();
        RevJson::Object cbody;
        cbody["expected_object_count"] = std::to_string(closure.object_count);
        cbody["expected_payload_bytes"] = std::to_string(closure.payload_bytes);
        auto cresp = do_request_with_retry(
            "POST", repo_prefix() + "/uploads/" + rev_url_encode(upload_id) + ":commit",
            {{"Content-Type", "application/json"},
             {"Idempotency-Key", ikey_prefix + "-c-" + rhex.substr(0, 12)}},
            str_to_bytes(rev_serialize_json(RevJson(std::move(cbody)))),
            true);
        if (!cresp.transport_error.empty() || (cresp.status != 200 && cresp.status != 202)) {
            throw_api_error(cresp, "POST upload:commit for " + rhex);
        }
        if (cresp.status == 202) {
            // Poll GET /uploads/{upload_id} until async server verification reaches a terminal
            // state, maintaining the upload lease independently of per-request HTTP I/O timeouts (§5.6).
            auto parse_retry_after_ms = [](const RevHttpResponse& r) -> std::optional<int64_t> {
                auto it = r.headers.find("retry-after");
                if (it == r.headers.end()) return std::nullopt;
                auto secs = rev_parse_u64_string(it->second);
                if (!secs) return std::nullopt;
                uint64_t clamped_secs = std::min<uint64_t>(*secs, 30ULL);
                return static_cast<int64_t>(std::clamp<uint64_t>(clamped_secs * 1000ULL, 50ULL, 30000ULL));
            };
            bool renew_closed = false;
            auto maybe_renew_during_verify = [&]() {
                if (renew_closed || !upload_lease.should_renew()) return;
                try {
                    upload_lease.reset(renew_upload_with_expiry(upload_id), limits.default_lease_seconds);
                } catch (const RevisionServiceError& e) {
                    // Verification may have reached a terminal state between polls; suppress
                    // further renews and let GET /uploads/{upload_id} observe the terminal state.
                    if (e.code == "UPLOAD_CLOSED") {
                        renew_closed = true;
                        return;
                    }
                    throw;
                }
            };

            constexpr int64_t kMaxVerifyTimeoutMs = 7LL * 86400LL * 1000LL;
            int64_t budget_ms = (cfg_.verify_timeout_ms > 0)
                                    ? std::min<int64_t>(cfg_.verify_timeout_ms, kMaxVerifyTimeoutMs)
                                    : (limits.max_upload_lifetime_seconds * 1000LL);
            auto poll_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
            int64_t backoff_ms = 100;
            int64_t wait_ms = parse_retry_after_ms(cresp).value_or(backoff_ms);
            bool committed = false;
            for (;;) {
                maybe_renew_during_verify();
                auto now = std::chrono::steady_clock::now();
                auto wake_at = std::min(poll_deadline, now + std::chrono::milliseconds(wait_ms));
                if (!renew_closed && upload_lease.next_renew > now && upload_lease.next_renew < wake_at) {
                    wake_at = upload_lease.next_renew;
                }
                if (wake_at > now) {
                    std::this_thread::sleep_for(wake_at - now);
                }

                auto gresp = do_request_with_retry(
                    "GET", repo_prefix() + "/uploads/" + rev_url_encode(upload_id), {}, {}, true);
                if (!gresp.transport_error.empty() || gresp.status != 200) {
                    throw_api_error(gresp, "GET upload status " + upload_id);
                }
                RevJson gj = parse_json_response(gresp, "GET upload status");
                const auto& go = gj.as_object();
                std::string st = req_str_field(go, "state", "GET upload status");
                if (st == "committed") {
                    committed = true;
                    break;
                }
                if (st == "failed" || st == "cancelled" || st == "expired") {
                    std::string detail = "upload verification ended in state: " + st;
                    if (auto eit = go.find("error"); eit != go.end() && eit->second.is_object()) {
                        const auto& eo = eit->second.as_object();
                        if (auto mit = eo.find("message"); mit != eo.end() && mit->second.is_string()) {
                            detail += " (" + mit->second.as_string() + ")";
                        }
                    }
                    throw RevisionServiceError(422, "UPLOAD_" + st, detail, false);
                }
                if (st != "verifying" && st != "open") {
                    throw RevisionServiceError(502, "PROTOCOL_ERROR",
                                               "unexpected upload state during verification: " + st, false);
                }
                if (std::chrono::steady_clock::now() >= poll_deadline) break;
                if (auto ra = parse_retry_after_ms(gresp)) {
                    wait_ms = *ra;
                } else {
                    backoff_ms = std::min<int64_t>(backoff_ms * 2, 2000);
                    wait_ms = backoff_ms;
                }
            }
            if (!committed) {
                throw RevisionServiceError(504, "UPLOAD_VERIFY_TIMEOUT",
                                           "timed out waiting for async upload commit", true);
            }
        }
        ++result.uploaded_revisions;
    }

    // 5. Atomically CAS-advance the target ref and obtain durable PublishReceipt
    RevJson::Object cas_body;
    cas_body["revision_id"] = rev_hex_encode(target_rev);
    if (opts.expected_generation) {
        cas_body["expected_generation"] = std::to_string(*opts.expected_generation);
    } else {
        cas_body["expected_generation"] = nullptr;
    }

    auto cas_resp = do_request_with_retry(
        "POST", repo_prefix() + "/refs/" + rev_url_encode(opts.ref_name) + ":cas",
        {{"Content-Type", "application/json"},
         {"Idempotency-Key", base_ikey}},
        str_to_bytes(rev_serialize_json(RevJson(std::move(cas_body)))),
        true);
    if (!cas_resp.transport_error.empty() || cas_resp.status != 200) {
        throw_api_error(cas_resp, "POST refs:cas " + opts.ref_name);
    }
    RevJson cas_j = parse_json_response(cas_resp, "POST refs:cas");
    const auto& co = cas_j.as_object();
    auto rfit = co.find("ref");
    auto rcit = co.find("receipt");
    if (rfit == co.end() || rcit == co.end()) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", "refs:cas response missing ref or receipt", false);
    }
    result.ref = parse_ref_json(rfit->second);
    result.receipt = parse_receipt_json(rcit->second);
    local_pin.release();
    return result;
}

PullResult RemoteRevisionProvider::pull_revision(LocalRevisionProvider& local, const PullOptions& opts) {
    if (opts.local_revision_name.empty()) {
        throw std::runtime_error("pull requires non-empty local_revision_name");
    }

    // Negotiate service capabilities and limits before acquiring pins or fetching batches (§4.1).
    const ServiceLimits limits = negotiate_capabilities();

    // 1. Resolve target revision_id
    ObjectId target_rev{};
    if (opts.by_id) {
        auto parsed = rev_hex_decode_32(opts.ref_or_revision);
        if (!parsed) throw std::runtime_error("invalid 64-hex revision_id: " + opts.ref_or_revision);
        target_rev = *parsed;
    } else {
        auto head = resolve_ref(opts.ref_or_revision);
        if (!head) {
            throw RevisionServiceError(404, "NOT_FOUND", "remote ref not found: " + opts.ref_or_revision, false);
        }
        target_rev = head->revision_id;
    }

    // 2. Discover remote ancestry and order parent-first so local history/diff remain intact
    std::vector<ObjectId> chain = get_ancestry_tip_first(target_rev);
    if (chain.empty() || chain.front() != target_rev) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", "remote ancestry response did not start at tip revision", false);
    }
    std::reverse(chain.begin(), chain.end());

    // Hydrate any ancestor whose complete local closure is absent, plus always verify target_rev.
    // Pin any skipped already-complete ancestor immediately so concurrent online GC cannot sweep it
    // while target_rev is streaming; fall back to hydrating it if pinning fails.
    std::vector<PublishPinGuard> local_hydration_pins;
    std::vector<ObjectId> to_hydrate;
    for (const auto& rev_id : chain) {
        if (rev_id == target_rev) {
            to_hydrate.push_back(rev_id);
            continue;
        }
        bool pinned_local = false;
        if (local.has_complete_revision_closure(rev_id)) {
            try {
                PublishPinGuard g(local.container(), rev_id);
                if (local.has_complete_revision_closure(rev_id)) {
                    local_hydration_pins.push_back(std::move(g));
                    pinned_local = true;
                }
            } catch (...) {
                pinned_local = false;
            }
        }
        if (!pinned_local) {
            to_hydrate.push_back(rev_id);
        }
    }

    PullResult result;
    result.revision_id = target_rev;
    result.local_revision = opts.local_revision_name;

    // 3. Hydrate in parent-first batches (acquiring remote read pins up to negotiated max_pin_revisions).
    // Atomically import + re-check closure presence + acquire local publish_pin under Container::mutex_
    // so concurrent online GC can never sweep objects mid-pull.
    size_t idx = 0;
    while (idx < to_hydrate.size()) {
        size_t end = std::min(idx + limits.max_pin_revisions, to_hydrate.size());
        std::vector<ObjectId> pin_slice(to_hydrate.begin() + static_cast<std::ptrdiff_t>(idx),
                                        to_hydrate.begin() + static_cast<std::ptrdiff_t>(end));

        RemotePinGuard remote_pin;
        LeaseRenewTracker pin_lease;
        bool use_pin_scope = false;
        auto acquire_slice_pin = [&](size_t from_pos) {
            std::vector<ObjectId> remaining(pin_slice.begin() + static_cast<std::ptrdiff_t>(from_pos),
                                            pin_slice.end());
            remote_pin.release();
            use_pin_scope = false;
            try {
                auto [pid, exp] = create_pin_with_expiry(remaining, "hydrate");
                remote_pin = RemotePinGuard(*this, std::move(pid));
                pin_lease.reset(exp, limits.default_lease_seconds);
                use_pin_scope = true;
            } catch (const RevisionServiceError& e) {
                // Read-only revision service mounts reject pin mutations (no GC runs on read_only mounts);
                // fall back cleanly to revision-scoped batch-get.
                if (e.code != "STORAGE_READ_ONLY") throw;
            }
        };
        acquire_slice_pin(0);

        for (size_t slice_pos = 0; slice_pos < pin_slice.size(); ++slice_pos) {
            const auto& rev_id = pin_slice[slice_pos];
            auto maybe_renew_pin_for_walk = [&]() {
                if (!use_pin_scope || !pin_lease.should_renew()) return;
                try {
                    pin_lease.reset(renew_pin_with_expiry(remote_pin.pin_id), limits.default_lease_seconds);
                } catch (const RevisionServiceError& e) {
                    if (e.code == "PIN_EXPIRED") {
                        acquire_slice_pin(slice_pos);
                    } else {
                        throw;
                    }
                }
            };
            auto maybe_renew_pin_in_stream = [&]() {
                if (!use_pin_scope || !pin_lease.should_renew()) return;
                // Let PIN_EXPIRED propagate out of batch_get_objects_stream so the retry loop
                // re-acquires a fresh pin and recomputes scope_id / pack_context_hash cleanly.
                pin_lease.reset(renew_pin_with_expiry(remote_pin.pin_id), limits.default_lease_seconds);
            };
            maybe_renew_pin_for_walk();

            auto meta_opt = get_revision_meta(rev_id);
            if (!meta_opt) {
                throw RevisionServiceError(404, "NOT_FOUND",
                                           "remote revision missing: " + rev_hex_encode(rev_id), false);
            }
            const auto& meta = *meta_opt;

            // Walk and verify FFIN0001 Merkle inventory (renewing pin lease during large walks)
            std::vector<RevInventoryEntry> inv_entries = walk_inventory(
                rev_id, meta.inventory_root, meta.object_count, meta.payload_bytes, maybe_renew_pin_for_walk);

            std::vector<ObjectId> all_ids;
            all_ids.reserve(inv_entries.size());
            for (const auto& e : inv_entries) all_ids.push_back(e.object_id);

            std::vector<ObjectId> missing_ids = local.filter_missing_objects(all_ids);
            result.reused_local_objects += (all_ids.size() - missing_ids.size());

            PublishPinGuard rev_pin;
            HydrationPinGuard staging_pin(local.container());
            for (int gc_retry = 0; gc_retry < 4; ++gc_retry) {
                if (!missing_ids.empty()) {
                    std::set<ObjectId> missing_set(missing_ids.begin(), missing_ids.end());
                    std::vector<RevInventoryEntry> missing_entries;
                    missing_entries.reserve(missing_ids.size());
                    for (const auto& e : inv_entries) {
                        if (missing_set.contains(e.object_id)) missing_entries.push_back(e);
                    }

                    // Stream each bounded <= 16 MiB pack straight to local storage under staging_pin,
                    // renewing the remote pin lease proactively and re-acquiring on 410 PIN_EXPIRED.
                    bool pin_expired = false;
                    try {
                        maybe_renew_pin_for_walk();
                        std::string scope_kind = use_pin_scope ? "pin" : "revision";
                        std::string scope_id = use_pin_scope ? remote_pin.pin_id : rev_hex_encode(rev_id);
                        batch_get_objects_stream(
                            scope_kind, scope_id, missing_entries,
                            [&](std::vector<RevPackRecord>&& pack_batch) {
                                uint64_t batch_bytes = 0;
                                for (const auto& rec : pack_batch) batch_bytes += rec.payload.size();
                                local.import_objects_pinned(pack_batch, staging_pin.id());
                                result.hydrated_objects += pack_batch.size();
                                result.hydrated_bytes += batch_bytes;
                            },
                            &result.cache_hits,
                            maybe_renew_pin_in_stream);
                    } catch (const RevisionServiceError& e) {
                        if (use_pin_scope && e.code == "PIN_EXPIRED" && gc_retry < 3) {
                            acquire_slice_pin(slice_pos);
                            missing_ids = local.filter_missing_objects(all_ids);
                            pin_expired = true;
                        } else {
                            throw;
                        }
                    }
                    if (pin_expired) continue;
                }

                // Atomically verify every ID in all_ids is present under Container::mutex_ and
                // promote to a persistent publish_pin on rev_id before dropping staging_pin.
                missing_ids = local.import_and_pin_revision({}, all_ids, rev_id, rev_pin);
                if (missing_ids.empty()) break;
            }
            staging_pin.release();
            if (!missing_ids.empty()) {
                throw RevisionServiceError(409, "CONCURRENT_GC_CONFLICT",
                                           "local GC reclaimed objects during hydration; retry pull", true);
            }
            local_hydration_pins.push_back(std::move(rev_pin));
            if (rev_id != target_rev) ++result.ancestors_hydrated;
        }
        idx = end;
    }

    // 4. Verify complete local parent-first ancestry chain & every ancestor's closure before binding.
    std::vector<ObjectId> verified_chain = local.ancestor_chain_parent_first(target_rev);
    if (verified_chain != chain) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                   "hydrated local FFREV001 ancestry does not match remote ancestry response", false);
    }
    for (const auto& rev_id : verified_chain) {
        (void)local.collect_closure(rev_id);
    }

    // 5. Bind local revision label and run full Namespace verification (rolling back label on failure).
    bool newly_bound = local.bind_local_revision(opts.local_revision_name, target_rev);
    local_hydration_pins.clear();
    try {
        Namespace(local.container(), opts.local_revision_name, true).verify();
    } catch (...) {
        if (newly_bound) {
            try {
                local.unbind_local_revision(opts.local_revision_name, target_rev);
            } catch (...) {
            }
        }
        throw;
    }

    // 6. Optional: fork a writable World directly from the newly hydrated revision
    if (!opts.fork_world_name.empty()) {
        Namespace(local.container()).fork(opts.local_revision_name, opts.fork_world_name);
        result.forked_world = opts.fork_world_name;
    }

    return result;
}

bool is_remote_revision_command(const std::string& command) {
    return command == "fs-publish" || command == "fs-pull" ||
           command == "fs-hydrate" || command == "fs-remote-refs";
}

std::string run_remote_revision_command(Container& container,
                                        const std::vector<std::string>& args,
                                        bool allow_token_env_flag) {
    if (args.empty() || !is_remote_revision_command(args[0])) {
        throw std::runtime_error("unknown remote revision command");
    }
    const std::string& op = args[0];

    std::vector<std::string> positional;
    std::string endpoint;
    std::string repo_id;
    std::string token;
    bool has_token = false;
    bool has_token_env = false;
    std::optional<uint64_t> expected_gen;
    bool has_expected_gen = false;
    std::string idempotency_key;
    std::string fork_world;
    std::string prefix;

    auto next_val = [&](size_t& i, const std::string& flag) -> const std::string& {
        if (i + 1 >= args.size()) {
            throw std::runtime_error("missing value for flag " + flag);
        }
        return args[++i];
    };

    for (size_t i = 1; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--endpoint") {
            if (!endpoint.empty()) throw std::runtime_error("duplicate --endpoint flag");
            endpoint = next_val(i, a);
        } else if (a == "--repo-id") {
            if (!repo_id.empty()) throw std::runtime_error("duplicate --repo-id flag");
            repo_id = next_val(i, a);
        } else if (a == "--token") {
            if (has_token || has_token_env) throw std::runtime_error("duplicate token flag");
            token = next_val(i, a);
            has_token = true;
        } else if (a == "--token-env") {
            if (!allow_token_env_flag) {
                throw std::runtime_error("--token-env is not supported over RPC; use --token");
            }
            if (has_token || has_token_env) throw std::runtime_error("duplicate token flag");
            const std::string& var = next_val(i, a);
            const char* env_val = std::getenv(var.c_str());
            if (!env_val || *env_val == '\0') {
                throw std::runtime_error("token environment variable is unset or empty: " + var);
            }
            token = env_val;
            has_token_env = true;
        } else if (a == "--expected-generation") {
            if (op != "fs-publish") throw std::runtime_error("--expected-generation is only valid for fs-publish");
            if (has_expected_gen) throw std::runtime_error("duplicate --expected-generation flag");
            const std::string& v = next_val(i, a);
            has_expected_gen = true;
            if (v == "null") {
                expected_gen = std::nullopt;
            } else {
                auto parsed = rev_parse_u64_string(v);
                if (!parsed) throw std::runtime_error("invalid --expected-generation: " + v);
                expected_gen = *parsed;
            }
        } else if (a == "--idempotency-key") {
            if (op != "fs-publish") throw std::runtime_error("--idempotency-key is only valid for fs-publish");
            if (!idempotency_key.empty()) throw std::runtime_error("duplicate --idempotency-key flag");
            idempotency_key = next_val(i, a);
        } else if (a == "--fork") {
            if (op != "fs-pull" && op != "fs-hydrate") {
                throw std::runtime_error("--fork is only valid for fs-pull and fs-hydrate");
            }
            if (!fork_world.empty()) throw std::runtime_error("duplicate --fork flag");
            fork_world = next_val(i, a);
        } else if (a == "--prefix") {
            if (op != "fs-remote-refs") throw std::runtime_error("--prefix is only valid for fs-remote-refs");
            if (!prefix.empty()) throw std::runtime_error("duplicate --prefix flag");
            prefix = next_val(i, a);
        } else if (a.starts_with("--")) {
            throw std::runtime_error("unknown flag: " + a);
        } else {
            positional.push_back(a);
        }
    }

    if (endpoint.empty()) {
        throw std::runtime_error(op + " requires --endpoint URL");
    }
    if (allow_token_env_flag && !has_token && !has_token_env) {
        if (const char* env_tok = std::getenv("FORKFS_REVISION_TOKEN"); env_tok && *env_tok != '\0') {
            token = env_tok;
        }
    }
    if (repo_id.empty()) {
        repo_id = container.repository_id();
    }

    RemoteServiceConfig cfg;
    cfg.endpoint = std::move(endpoint);
    cfg.repository_id = std::move(repo_id);
    cfg.bearer_token = std::move(token);

    RemoteRevisionProvider remote(std::move(cfg));

    if (op == "fs-remote-refs") {
        if (!positional.empty()) {
            throw std::runtime_error("fs-remote-refs takes no positional arguments");
        }
        auto refs = remote.list_refs(prefix);
        RevJson::Array arr;
        arr.reserve(refs.size());
        for (const auto& ref : refs) {
            RevJson::Object r;
            r["name"] = ref.name;
            r["revision_id"] = rev_hex_encode(ref.revision_id);
            r["manifest_id"] = rev_hex_encode(ref.manifest_id);
            r["generation"] = std::to_string(ref.generation);
            r["updated_at"] = ref.updated_at;
            r["publisher"] = ref.publisher;
            r["durability"] = ref.durability;
            arr.emplace_back(std::move(r));
        }
        RevJson::Object out;
        out["refs"] = RevJson(std::move(arr));
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }

    if (op == "fs-publish") {
        if (positional.size() != 2) {
            throw std::runtime_error("fs-publish requires REVISION_NAME and REF");
        }
        LocalRevisionProvider local(container);
        PublishOptions opts;
        opts.revision_selector = positional[0];
        opts.ref_name = positional[1];
        opts.expected_generation = expected_gen;
        opts.idempotency_key = std::move(idempotency_key);
        return remote.publish_revision(local, opts).to_json();
    }

    // fs-pull or fs-hydrate
    if (positional.size() != 2) {
        throw std::runtime_error(op + " requires " +
                                    (op == "fs-pull" ? "REF" : "REVISION_ID") +
                                    " and LOCAL_REVISION_NAME");
    }
    LocalRevisionProvider local(container);
    PullOptions opts;
    opts.ref_or_revision = positional[0];
    opts.by_id = (op == "fs-hydrate");
    opts.local_revision_name = positional[1];
    opts.fork_world_name = std::move(fork_world);
    return remote.pull_revision(local, opts).to_json();
}

} // namespace forkfs
