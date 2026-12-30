#include "remote_revision_provider.h"
#include "namespace.h"
#include "tiered_revision_service.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <set>
#include <system_error>
#include <thread>

namespace forkfs {
namespace {

forkfs::String bytes_to_str(const Bytes& b) {
    return forkfs::String(reinterpret_cast<const char*>(b.data()), b.size());
}

Bytes str_to_bytes(std::string_view s) {
    return Bytes(reinterpret_cast<const unsigned char*>(s.data()),
                 reinterpret_cast<const unsigned char*>(s.data() + s.size()));
}

forkfs::String req_str_field(const RevJson::Object& obj, const forkfs::String& key, const forkfs::String& ctx) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->second.is_string()) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", ctx + ": missing string field " + key, false);
    }
    return it->second.as_string();
}

uint64_t req_u64_str_field(const RevJson::Object& obj, const forkfs::String& key, const forkfs::String& ctx) {
    forkfs::String s = req_str_field(obj, key, ctx);
    auto parsed = rev_parse_u64_string(s);
    if (!parsed) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", ctx + ": invalid u64 string field " + key, false);
    }
    return *parsed;
}

ObjectId req_hex32_field(const RevJson::Object& obj, const forkfs::String& key, const forkfs::String& ctx) {
    forkfs::String s = req_str_field(obj, key, ctx);
    auto h = rev_hex_decode_32(s);
    if (!h) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", ctx + ": invalid 64-hex field " + key, false);
    }
    return *h;
}

struct ParsedRfc3339 {
    int64_t epoch_s = 0;
    uint32_t subsec_ns = 0;
    bool operator<=(const ParsedRfc3339& o) const {
        return epoch_s < o.epoch_s || (epoch_s == o.epoch_s && subsec_ns <= o.subsec_ns);
    }
};

std::optional<ParsedRfc3339> parse_rfc3339_utc_full(std::string_view s) {
    // Expect YYYY-MM-DDTHH:MM:SS[.frac]Z (strict digits, valid calendar date, optional 1..9 frac digits)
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
    static constexpr int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = ((*y % 4 == 0 && *y % 100 != 0) || (*y % 400 == 0));
    int max_day = kDaysInMonth[*m - 1] + ((*m == 2 && leap) ? 1 : 0);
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

    // Howard Hinnant days_from_civil algorithm (portable UTC epoch days).
    int64_t yr = *y - (*m <= 2 ? 1 : 0);
    int64_t era = (yr >= 0 ? yr : yr - 399) / 400;
    int64_t yoe = yr - era * 400;
    int64_t doy = (153 * (*m + (*m > 2 ? -3 : 9)) + 2) / 5 + *d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    int64_t epoch_s = days * 86400 + (*H) * 3600 + (*M) * 60 + std::min<int64_t>(*S, 59);
    return ParsedRfc3339{epoch_s, subsec_ns};
}

std::optional<int64_t> parse_rfc3339_utc(std::string_view s) {
    auto p = parse_rfc3339_utc_full(s);
    if (!p) return std::nullopt;
    return p->epoch_s;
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
    forkfs::String pin_id;

    RemotePinGuard() = default;
    RemotePinGuard(RemoteRevisionProvider& p, forkfs::String id) : provider(&p), pin_id(std::move(id)) {}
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

forkfs::String utc_now_rfc3339() {
    std::time_t now = std::time(nullptr);
    struct tm tm_utc{};
    gmtime_r(&now, &tm_utc);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return forkfs::String(buf);
}

RevJson receipt_to_json(const PublishReceipt& receipt) {
    RevJson::Object rc;
    rc["receipt_id"] = receipt.receipt_id;
    rc["request_id"] = receipt.request_id;
    rc["repository_id"] = receipt.repository_id;
    rc["ref"] = receipt.ref;
    rc["revision_id"] = rev_hex_encode(receipt.revision_id);
    rc["manifest_id"] = rev_hex_encode(receipt.manifest_id);
    rc["inventory_root"] = rev_hex_encode(receipt.inventory_root);
    rc["generation"] = forkfs::to_string(receipt.generation);
    rc["durability"] = receipt.durability;
    rc["committed_at"] = receipt.committed_at;
    return RevJson(std::move(rc));
}

} // namespace

RevJson PublishJobRecord::to_json() const {
    RevJson::Object o;
    o["job_id"] = job_id;
    o["state"] = state;
    o["endpoint"] = endpoint;
    if (!remote_name.empty()) o["remote_name"] = remote_name;
    o["repository_id"] = repository_id;
    o["ref"] = ref_name;
    o["revision_id"] = rev_hex_encode(revision_id);
    if (expected_generation) o["expected_generation"] = forkfs::to_string(*expected_generation);
    else o["expected_generation"] = nullptr;
    o["idempotency_key"] = idempotency_key;
    if (!publish_pin_id.empty()) o["publish_pin_id"] = publish_pin_id;
    if (!active_upload_id.empty()) o["active_upload_id"] = active_upload_id;
    if (!receipt_id.empty()) o["receipt_id"] = receipt_id;
    if (!last_error.empty()) o["last_error"] = last_error;
    if (cas_attempted) o["cas_attempted"] = true;
    o["created_at"] = created_at;
    o["updated_at"] = updated_at;
    return RevJson(std::move(o));
}

PublishJobRecord PublishJobRecord::from_json(const RevJson& v) {
    if (!v.is_object()) throw std::runtime_error("corrupt publish job JSON");
    const auto& o = v.as_object();
    auto get_req = [&](const char* k) -> forkfs::String {
        auto it = o.find(k);
        if (it == o.end() || !it->second.is_string()) {
            throw std::runtime_error((forkfs::String("corrupt publish job missing ") + k).c_str());
        }
        return it->second.as_string();
    };
    auto get_opt = [&](const char* k) -> forkfs::String {
        auto it = o.find(k);
        if (it == o.end() || it->second.is_null()) return {};
        if (!it->second.is_string()) {
            throw std::runtime_error((forkfs::String("corrupt publish job field ") + k).c_str());
        }
        return it->second.as_string();
    };
    PublishJobRecord job;
    job.job_id = get_req("job_id");
    job.state = get_req("state");
    job.endpoint = get_req("endpoint");
    job.remote_name = get_opt("remote_name");
    job.repository_id = get_req("repository_id");
    job.ref_name = get_req("ref");
    auto rev = rev_hex_decode_32(get_req("revision_id"));
    if (!rev) throw std::runtime_error("corrupt publish job revision_id");
    job.revision_id = *rev;
    if (auto it = o.find("expected_generation"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_string()) throw std::runtime_error("corrupt publish job expected_generation");
        auto g = rev_parse_u64_string(it->second.as_string());
        if (!g) throw std::runtime_error("corrupt publish job expected_generation");
        job.expected_generation = *g;
    }
    job.idempotency_key = get_req("idempotency_key");
    job.publish_pin_id = get_opt("publish_pin_id");
    job.active_upload_id = get_opt("active_upload_id");
    job.receipt_id = get_opt("receipt_id");
    job.last_error = get_opt("last_error");
    if (auto it = o.find("cas_attempted"); it != o.end() && !it->second.is_null()) {
        if (!it->second.is_bool()) throw std::runtime_error("corrupt publish job field cas_attempted");
        job.cas_attempted = it->second.as_bool();
    }
    job.created_at = get_opt("created_at");
    job.updated_at = get_opt("updated_at");
    return job;
}

forkfs::String PublishResult::to_json() const {
    RevJson::Object r;
    r["name"] = ref.name;
    r["revision_id"] = rev_hex_encode(ref.revision_id);
    r["manifest_id"] = rev_hex_encode(ref.manifest_id);
    r["generation"] = forkfs::to_string(ref.generation);
    r["updated_at"] = ref.updated_at;
    r["publisher"] = ref.publisher;
    r["durability"] = ref.durability;

    RevJson::Object out;
    if (!job_id.empty()) out["job_id"] = job_id;
    out["ref"] = RevJson(std::move(r));
    out["receipt"] = receipt_to_json(receipt);
    out["uploaded_revisions"] = forkfs::to_string(uploaded_revisions);
    out["skipped_revisions"] = forkfs::to_string(skipped_revisions);
    out["uploaded_objects"] = forkfs::to_string(uploaded_objects);
    out["uploaded_bytes"] = forkfs::to_string(uploaded_bytes);
    return rev_serialize_json(RevJson(std::move(out))) + "\n";
}

forkfs::String PullResult::to_json() const {
    RevJson::Object out;
    out["revision_id"] = rev_hex_encode(revision_id);
    out["local_revision"] = local_revision;
    if (!forked_world.empty()) out["forked_world"] = forked_world;
    out["ancestors_hydrated"] = forkfs::to_string(ancestors_hydrated);
    out["hydrated_objects"] = forkfs::to_string(hydrated_objects);
    out["hydrated_bytes"] = forkfs::to_string(hydrated_bytes);
    out["reused_local_objects"] = forkfs::to_string(reused_local_objects);
    out["cache_hits"] = forkfs::to_string(cache_hits);
    return rev_serialize_json(RevJson(std::move(out))) + "\n";
}

RemoteRevisionProvider::RemoteRevisionProvider(RemoteServiceConfig config)
    : cfg_(std::move(config)),
      http_(cfg_.endpoint,
            RevHttpClient::Options{cfg_.connect_timeout_ms, cfg_.io_timeout_ms, 32 * 1024 * 1024,
                                   cfg_.ca_cert_path, cfg_.client_cert_path, cfg_.client_key_path}),
      cache_(cfg_.read_cache_bytes) {
    auto rb = rev_hex_decode_16(cfg_.repository_id);
    if (!rb) {
        throw std::runtime_error("repository_id must be 32 lowercase hex characters");
    }
    repo_bytes_ = *rb;
}

forkfs::String RemoteRevisionProvider::repo_prefix() const {
    return "/v1/repositories/" + cfg_.repository_id;
}

int64_t RemoteRevisionProvider::resolve_lease_seconds(int64_t requested) const {
    std::lock_guard<std::mutex> lk(caps_mu_);
    int64_t def_s = negotiated_limits_ ? negotiated_limits_->default_lease_seconds : 900;
    int64_t max_s = negotiated_limits_ ? negotiated_limits_->max_lease_seconds : 3600;
    int64_t chosen = (requested > 0) ? requested : def_s;
    return std::clamp<int64_t>(chosen, 1, std::max<int64_t>(1, max_s));
}

ServiceLimits RemoteRevisionProvider::parse_and_cache_capabilities(const RevJson& j) {
    const auto& o = j.as_object();

    forkfs::String proto = req_str_field(o, "protocol", "GET capabilities");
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
    auto require_codec = [&](const forkfs::String& group, const forkfs::String& needed) {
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
    auto parse_pos_limit = [&](const forkfs::String& key, size_t client_max) -> size_t {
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

RevJson RemoteRevisionProvider::get_capabilities_json() {
    auto resp = do_request_with_retry("GET", repo_prefix() + "/capabilities", {}, {}, true);
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "GET capabilities");
    }
    RevJson j = parse_json_response(resp, "GET capabilities");
    (void)parse_and_cache_capabilities(j);
    return j;
}

ServiceLimits RemoteRevisionProvider::negotiate_capabilities() {
    {
        std::lock_guard<std::mutex> lk(caps_mu_);
        if (negotiated_limits_) return *negotiated_limits_;
    }
    RevJson j = get_capabilities_json();
    std::lock_guard<std::mutex> lk(caps_mu_);
    return *negotiated_limits_;
}

RevHttpResponse RemoteRevisionProvider::do_request_with_retry(
    const forkfs::String& method,
    const forkfs::String& path_and_query,
    const std::map<forkfs::String, forkfs::String>& extra_headers,
    const Bytes& body,
    bool allow_retry) const {
    std::map<forkfs::String, forkfs::String> hdrs = extra_headers;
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
            int sleep_ms = backoff_ms;
            if (auto rait = last.headers.find("retry-after"); rait != last.headers.end()) {
                if (auto secs = rev_parse_u64_string(rait->second); secs && *secs > 0) {
                    sleep_ms = static_cast<int>(std::min<uint64_t>(*secs * 1000ULL, 5000ULL));
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
            backoff_ms = std::min(backoff_ms * 2, 2000);
        }
    }
    return last;
}

void RemoteRevisionProvider::throw_api_error(const RevHttpResponse& resp, const forkfs::String& context) {
    if (!resp.transport_error.empty()) {
        throw RevisionServiceError(resp.client_error ? 400 : 0,
                                   resp.client_error ? "INVALID_ARGUMENT" : "TRANSPORT_ERROR",
                                   context + ": " + resp.transport_error,
                                   !resp.client_error);
    }
    forkfs::String code = "HTTP_" + forkfs::to_string(resp.status);
    forkfs::String msg = context + " failed (HTTP " + forkfs::to_string(resp.status) + ")";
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
            if (auto dit = eo.find("details"); dit != eo.end() && dit->second.is_object()) {
                const auto& det = dit->second.as_object();
                if (auto cr = det.find("current_ref"); cr != det.end() && cr->second.is_object()) {
                    const auto& cro = cr->second.as_object();
                    forkfs::String gen_str = (cro.count("generation") && cro.at("generation").is_string())
                                              ? cro.at("generation").as_string()
                                              : "?";
                    forkfs::String rev_str = (cro.count("revision_id") && cro.at("revision_id").is_string())
                                              ? cro.at("revision_id").as_string()
                                              : "?";
                    msg += " (current_ref generation=" + gen_str + ", revision_id=" + rev_str + ")";
                }
            }
        }
    }
    throw RevisionServiceError(resp.status, std::move(code), msg, retryable);
}

RevJson RemoteRevisionProvider::parse_json_response(const RevHttpResponse& resp, const forkfs::String& context) {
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

std::optional<RefHead> RemoteRevisionProvider::resolve_ref(const forkfs::String& ref_name) {
    auto resp = do_request_with_retry("GET", repo_prefix() + "/refs/" + rev_url_encode(ref_name), {}, {}, true);
    if (resp.transport_error.empty() && resp.status == 404) return std::nullopt;
    if (!resp.transport_error.empty() || resp.status != 200) throw_api_error(resp, "GET ref " + ref_name);
    return parse_ref_json(parse_json_response(resp, "GET ref"));
}

std::optional<RefHead> RemoteRevisionProvider::resolve_ref_at(const forkfs::String& ref_name,
                                                              const forkfs::String& at_rfc3339) {
    if (ref_name.empty()) {
        throw std::runtime_error("resolve_ref_at requires non-empty ref name");
    }
    if (!parse_rfc3339_utc_full(at_rfc3339)) {
        throw std::runtime_error(("invalid RFC3339 UTC timestamp for --at: " + at_rfc3339).c_str());
    }
    forkfs::String path = repo_prefix() + "/refs/" + rev_url_encode(ref_name) +
                       "?at=" + rev_url_encode(at_rfc3339);
    auto resp = do_request_with_retry("GET", path, {}, {}, true);
    if (resp.transport_error.empty() && resp.status == 404) return std::nullopt;
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "GET ref " + ref_name + " at " + at_rfc3339);
    }
    return parse_ref_json(parse_json_response(resp, "GET ref?at"));
}

RemoteReflogPage RemoteRevisionProvider::get_reflog_page(const forkfs::String& ref_name,
                                                         size_t limit,
                                                         const forkfs::String& cursor,
                                                         const forkfs::String& since_rfc3339,
                                                         const forkfs::String& until_rfc3339) {
    if (ref_name.empty()) throw std::runtime_error("reflog requires non-empty ref name");
    if (limit == 0 || limit > 256) throw std::runtime_error("reflog limit must be 1..256");
    std::optional<ParsedRfc3339> since_parsed;
    if (!since_rfc3339.empty()) {
        since_parsed = parse_rfc3339_utc_full(since_rfc3339);
        if (!since_parsed) {
            throw std::runtime_error(("invalid RFC3339 UTC timestamp for --since: " + since_rfc3339).c_str());
        }
    }
    std::optional<ParsedRfc3339> until_parsed;
    if (!until_rfc3339.empty()) {
        until_parsed = parse_rfc3339_utc_full(until_rfc3339);
        if (!until_parsed) {
            throw std::runtime_error(("invalid RFC3339 UTC timestamp for --until: " + until_rfc3339).c_str());
        }
    }
    if (since_parsed && until_parsed && !(*since_parsed <= *until_parsed)) {
        throw std::runtime_error("--since must be <= --until");
    }
    forkfs::String path = repo_prefix() + "/refs/" + rev_url_encode(ref_name) +
                       ":log?limit=" + forkfs::to_string(limit);
    if (!cursor.empty()) path += "&cursor=" + rev_url_encode(cursor);
    if (!since_rfc3339.empty()) path += "&since=" + rev_url_encode(since_rfc3339);
    if (!until_rfc3339.empty()) path += "&until=" + rev_url_encode(until_rfc3339);

    auto resp = do_request_with_retry("GET", path, {}, {}, true);
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "GET reflog " + ref_name);
    }
    RevJson j = parse_json_response(resp, "GET reflog");
    const auto& o = j.as_object();
    auto iit = o.find("items");
    if (iit == o.end() || !iit->second.is_array()) {
        throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET reflog missing items array", false);
    }

    RemoteReflogPage page;
    page.ref = (o.count("ref") && o.at("ref").is_string()) ? o.at("ref").as_string() : ref_name;
    const auto& arr = iit->second.as_array();
    page.items.reserve(arr.size());
    for (const auto& elem : arr) {
        if (!elem.is_object()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "invalid reflog entry", false);
        }
        const auto& eo = elem.as_object();
        RemoteReflogEntry item;
        item.generation = req_u64_str_field(eo, "generation", "reflog");
        item.action = req_str_field(eo, "action", "reflog");
        if (item.action != "cas" && item.action != "delete") {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "unknown reflog action: " + item.action, false);
        }
        if (item.action == "cas") {
            item.revision_id = req_hex32_field(eo, "revision_id", "reflog");
            item.manifest_id = req_hex32_field(eo, "manifest_id", "reflog");
            if (item.revision_id == ObjectId{} || item.manifest_id == ObjectId{}) {
                throw RevisionServiceError(502, "PROTOCOL_ERROR", "reflog cas entry has zero revision_id/manifest_id", false);
            }
        } else {
            if (auto it = eo.find("revision_id"); it != eo.end() && !it->second.is_null()) {
                throw RevisionServiceError(502, "PROTOCOL_ERROR", "reflog delete entry must have null revision_id", false);
            }
            if (auto it = eo.find("manifest_id"); it != eo.end() && !it->second.is_null()) {
                throw RevisionServiceError(502, "PROTOCOL_ERROR", "reflog delete entry must have null manifest_id", false);
            }
        }
        if (auto it = eo.find("previous_revision_id"); it != eo.end() && !it->second.is_null()) {
            item.previous_revision_id = req_hex32_field(eo, "previous_revision_id", "reflog");
        }
        item.publisher = req_str_field(eo, "publisher", "reflog");
        item.timestamp = req_str_field(eo, "timestamp", "reflog");
        if (auto it = eo.find("receipt_id"); it != eo.end() && !it->second.is_null()) {
            item.receipt_id = req_str_field(eo, "receipt_id", "reflog");
        }
        auto ait = eo.find("available");
        if (ait == eo.end() || !ait->second.is_bool()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "reflog entry missing boolean available field", false);
        }
        item.available = ait->second.as_bool();
        page.items.push_back(std::move(item));
    }
    if (auto nit = o.find("next_cursor"); nit != o.end() && !nit->second.is_null()) {
        if (!nit->second.is_string()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET reflog next_cursor must be string or null", false);
        }
        page.next_cursor = nit->second.as_string();
    }
    return page;
}

std::vector<RefHead> RemoteRevisionProvider::list_refs(const forkfs::String& prefix) {
    std::vector<RefHead> out;
    forkfs::String cursor;
    std::set<forkfs::String> seen_cursors;
    constexpr size_t kMaxPages = 10000;
    for (size_t page = 0; page < kMaxPages; ++page) {
        forkfs::String path = repo_prefix() + "/refs?limit=200";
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
        forkfs::String next = nit->second.as_string();
        if (arr.empty() || !seen_cursors.insert(next).second) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET refs pagination stalled or cycled", false);
        }
        cursor = std::move(next);
    }
    throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET refs exceeded pagination limit", false);
}

std::optional<RevisionMeta> RemoteRevisionProvider::get_revision_meta(const ObjectId& revision_id) {
    forkfs::String rhex = rev_hex_encode(revision_id);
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

Bytes RemoteRevisionProvider::get_object_scoped(const forkfs::String& scope_kind,
                                                const forkfs::String& scope_id,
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
    std::set<forkfs::String> seen_cursors;
    forkfs::String cursor;
    constexpr size_t kMaxPages = 10000;

    for (size_t page = 0; page < kMaxPages; ++page) {
        auto pg = get_ancestry_page(tip_revision, 256, cursor);
        for (const auto& entry : pg.items) {
            if (!seen.insert(entry.revision_id).second) {
                throw RevisionServiceError(502, "PROTOCOL_ERROR", "cycle in remote ancestry response", false);
            }
            chain.push_back(entry.revision_id);
        }
        if (pg.next_cursor.empty()) {
            return chain;
        }
        if (pg.items.empty() || !seen_cursors.insert(pg.next_cursor).second) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET ancestry pagination stalled or cycled", false);
        }
        cursor = std::move(pg.next_cursor);
    }
    throw RevisionServiceError(502, "PROTOCOL_ERROR", "GET ancestry exceeded pagination limit", false);
}

RemoteAncestryPage RemoteRevisionProvider::get_ancestry_page(const ObjectId& tip_revision,
                                                             size_t limit,
                                                             const forkfs::String& cursor) {
    if (limit == 0 || limit > 256) {
        throw std::runtime_error("ancestry limit must be 1..256");
    }
    forkfs::String rhex = rev_hex_encode(tip_revision);
    forkfs::String path = repo_prefix() + "/revisions/" + rhex + "/ancestry?limit=" + forkfs::to_string(limit);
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

    RemoteAncestryPage page;
    const auto& items = rit->second.as_array();
    page.items.reserve(items.size());
    for (const auto& entry : items) {
        if (!entry.is_object()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "invalid ancestry entry", false);
        }
        const auto& eo = entry.as_object();
        RemoteAncestryItem item;
        item.revision_id = req_hex32_field(eo, "revision_id", "ancestry");
        if (auto it = eo.find("manifest_id"); it != eo.end() && !it->second.is_null()) {
            item.manifest_id = req_hex32_field(eo, "manifest_id", "ancestry");
        }
        if (auto it = eo.find("parent_revision_id"); it != eo.end() && !it->second.is_null()) {
            item.parent_revision_id = req_hex32_field(eo, "parent_revision_id", "ancestry");
        }
        if (auto it = eo.find("source_sequence"); it != eo.end() && !it->second.is_null()) {
            item.source_sequence = req_u64_str_field(eo, "source_sequence", "ancestry");
        }
        if (auto it = eo.find("object_count"); it != eo.end() && !it->second.is_null()) {
            item.object_count = req_u64_str_field(eo, "object_count", "ancestry");
        }
        if (auto it = eo.find("payload_bytes"); it != eo.end() && !it->second.is_null()) {
            item.payload_bytes = req_u64_str_field(eo, "payload_bytes", "ancestry");
        }
        if (auto it = eo.find("verified_at"); it != eo.end() && !it->second.is_null()) {
            item.verified_at = req_str_field(eo, "verified_at", "ancestry");
        }
        page.items.push_back(std::move(item));
    }
    if (auto nit = o.find("next_cursor"); nit != o.end() && nit->second.is_string()) {
        page.next_cursor = nit->second.as_string();
    }
    return page;
}

std::optional<PublishReceipt> RemoteRevisionProvider::get_receipt_by_id(const forkfs::String& receipt_id) {
    if (receipt_id.empty()) throw std::runtime_error("receipt_id must be non-empty");
    auto resp = do_request_with_retry("GET", repo_prefix() + "/receipts/" + rev_url_encode(receipt_id), {}, {}, true);
    if (resp.transport_error.empty() && resp.status == 404) return std::nullopt;
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "GET receipt " + receipt_id);
    }
    return parse_receipt_json(parse_json_response(resp, "GET receipt"));
}

std::optional<PublishReceipt> RemoteRevisionProvider::get_receipt_by_request(const forkfs::String& ref_name,
                                                                             const forkfs::String& request_id) {
    if (ref_name.empty() || request_id.empty()) {
        throw std::runtime_error("receipt lookup requires non-empty ref and request_id");
    }
    forkfs::String path = repo_prefix() + "/receipts?ref=" + rev_url_encode(ref_name) +
                       "&request_id=" + rev_url_encode(request_id);
    auto resp = do_request_with_retry("GET", path, {}, {}, true);
    if (resp.transport_error.empty() && resp.status == 404) return std::nullopt;
    if (!resp.transport_error.empty() || resp.status != 200) {
        throw_api_error(resp, "GET receipt by request_id");
    }
    return parse_receipt_json(parse_json_response(resp, "GET receipt"));
}

std::vector<RevInventoryEntry> RemoteRevisionProvider::walk_inventory(const ObjectId& revision_id,
                                                                      const ObjectId& inventory_root,
                                                                      uint64_t expected_object_count,
                                                                      uint64_t expected_payload_bytes,
                                                                      const std::function<void()>& on_progress) {
    forkfs::String rhex = rev_hex_encode(revision_id);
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
        forkfs::String expected_prefix;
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

        forkfs::String nhex = rev_hex_encode(item.hash);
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
    const forkfs::String& scope_kind,
    const forkfs::String& scope_id,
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
    const forkfs::String& scope_kind,
    const forkfs::String& scope_id,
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

std::pair<forkfs::String, std::optional<int64_t>> RemoteRevisionProvider::create_pin_with_expiry(
    const std::vector<ObjectId>& revision_ids,
    const forkfs::String& reason,
    int64_t ttl_seconds) {
    RevJson::Array sels;
    for (const auto& rev : revision_ids) {
        RevJson::Object s;
        s["revision_id"] = rev_hex_encode(rev);
        sels.emplace_back(std::move(s));
    }
    RevJson::Object body;
    body["selectors"] = RevJson(std::move(sels));
    body["ttl_seconds"] = forkfs::to_string(resolve_lease_seconds(ttl_seconds));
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
    forkfs::String pid = req_str_field(j.as_object(), "pin_id", "POST pins");
    return {std::move(pid), opt_expiry_field(j.as_object())};
}

forkfs::String RemoteRevisionProvider::create_pin(const std::vector<ObjectId>& revision_ids,
                                               const forkfs::String& reason) {
    return create_pin_with_expiry(revision_ids, reason).first;
}

std::optional<int64_t> RemoteRevisionProvider::renew_pin_with_expiry(const forkfs::String& pin_id,
                                                                     int64_t ttl_seconds) {
    RevJson::Object body;
    body["ttl_seconds"] = forkfs::to_string(resolve_lease_seconds(ttl_seconds));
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

void RemoteRevisionProvider::renew_pin(const forkfs::String& pin_id) {
    (void)renew_pin_with_expiry(pin_id);
}

std::optional<int64_t> RemoteRevisionProvider::renew_upload_with_expiry(const forkfs::String& upload_id,
                                                                        int64_t lease_seconds) {
    RevJson::Object body;
    body["lease_seconds"] = forkfs::to_string(resolve_lease_seconds(lease_seconds));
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

void RemoteRevisionProvider::release_pin(const forkfs::String& pin_id) {
    auto resp = do_request_with_retry("DELETE", repo_prefix() + "/pins/" + rev_url_encode(pin_id),
                                      {}, {}, true);
    if (!resp.transport_error.empty() || (resp.status != 200 && resp.status != 204 && resp.status != 404)) {
        throw_api_error(resp, "DELETE pin " + pin_id);
    }
}

void RemoteRevisionProvider::abort_upload(const forkfs::String& upload_id) {
    if (upload_id.empty()) return;
    auto resp = do_request_with_retry("DELETE", repo_prefix() + "/uploads/" + rev_url_encode(upload_id),
                                      {}, {}, true);
    if (!resp.transport_error.empty() ||
        (resp.status != 200 && resp.status != 204 && resp.status != 404 && resp.status != 409 && resp.status != 410)) {
        throw_api_error(resp, "DELETE upload " + upload_id);
    }
}

namespace {
struct PublishJobCancelledError : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Process-wide per-(Container, job_id) coordinator synchronizing active publish/resume workers
// with concurrent fs-publish-cancel calls over RPC.
class ActivePublishCoordinator {
public:
    static ActivePublishCoordinator& instance() {
        static ActivePublishCoordinator inst;
        return inst;
    }

    struct Slot {
        bool active = false;
        bool cancelling = false;
        bool cancel_requested = false;
        size_t waiters = 0;
    };

    using Key = std::pair<const Container*, forkfs::String>;

    bool try_acquire(const Container& c, const forkfs::String& job_id) {
        std::lock_guard lock(mu_);
        Key key{&c, job_id};
        auto it = slots_.find(key);
        if (it != slots_.end() &&
            (it->second.active || it->second.cancelling || it->second.waiters > 0)) {
            return false;
        }
        auto& slot = slots_[key];
        slot.active = true;
        slot.cancel_requested = false;
        return true;
    }

    void release(const Container& c, const forkfs::String& job_id) {
        {
            std::lock_guard lock(mu_);
            auto it = slots_.find({&c, job_id});
            if (it != slots_.end()) {
                it->second.active = false;
                if (!it->second.cancelling && it->second.waiters == 0) {
                    slots_.erase(it);
                }
            }
        }
        cv_.notify_all();
    }

    bool cancel_requested(const Container& c, const forkfs::String& job_id) const {
        std::lock_guard lock(mu_);
        auto it = slots_.find({&c, job_id});
        return it != slots_.end() && it->second.cancel_requested;
    }

    // Reserves exclusive cancellation ownership for (c, job_id), signalling and awaiting any
    // active worker (and serializing behind any concurrent cancel) until release_cancel() runs.
    void acquire_cancel(const Container& c, const forkfs::String& job_id) {
        std::unique_lock lock(mu_);
        Key key{&c, job_id};
        auto& slot = slots_[key];
        ++slot.waiters;
        cv_.wait(lock, [&] {
            auto cur = slots_.find(key);
            return cur == slots_.end() || !cur->second.cancelling;
        });
        auto& owned = slots_[key];
        owned.cancelling = true;
        --owned.waiters;
        if (owned.active) {
            owned.cancel_requested = true;
            cv_.wait(lock, [&] {
                auto cur = slots_.find(key);
                return cur == slots_.end() || !cur->second.active;
            });
        }
    }

    void release_cancel(const Container& c, const forkfs::String& job_id) {
        {
            std::lock_guard lock(mu_);
            auto it = slots_.find({&c, job_id});
            if (it != slots_.end()) {
                it->second.cancelling = false;
                it->second.cancel_requested = false;
                if (!it->second.active && it->second.waiters == 0) {
                    slots_.erase(it);
                }
            }
        }
        cv_.notify_all();
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::map<Key, Slot> slots_;
};

struct ActivePublishJobGuard {
    const Container* container = nullptr;
    forkfs::String job_id;

    ActivePublishJobGuard(const Container& c, forkfs::String id) : container(&c), job_id(std::move(id)) {
        if (!ActivePublishCoordinator::instance().try_acquire(c, job_id)) {
            throw std::runtime_error(("publish job is already active or cancelling: " + job_id).c_str());
        }
    }
    ~ActivePublishJobGuard() {
        if (container) ActivePublishCoordinator::instance().release(*container, job_id);
    }
    ActivePublishJobGuard(const ActivePublishJobGuard&) = delete;
    ActivePublishJobGuard& operator=(const ActivePublishJobGuard&) = delete;
};

struct CancelPublishJobGuard {
    const Container* container = nullptr;
    forkfs::String job_id;

    CancelPublishJobGuard(const Container& c, forkfs::String id) : container(&c), job_id(std::move(id)) {
        ActivePublishCoordinator::instance().acquire_cancel(c, job_id);
    }
    ~CancelPublishJobGuard() {
        if (container) ActivePublishCoordinator::instance().release_cancel(*container, job_id);
    }
    CancelPublishJobGuard(const CancelPublishJobGuard&) = delete;
    CancelPublishJobGuard& operator=(const CancelPublishJobGuard&) = delete;
};

PublishJobRecord load_publish_job(Container& container, const forkfs::String& job_id) {
    auto raw = container.get_publish_job(job_id);
    if (!raw) throw std::runtime_error(("publish job not found: " + job_id).c_str());
    auto parsed = rev_parse_json_strict(*raw);
    if (!parsed.ok) throw std::runtime_error(("corrupt publish job JSON: " + parsed.error).c_str());
    return PublishJobRecord::from_json(parsed.value);
}

forkfs::String normalize_endpoint(forkfs::String ep) {
    while (!ep.empty() && ep.back() == '/') ep.pop_back();
    return ep;
}

forkfs::String publish_receipt_scope(const PublishJobRecord& job) {
    forkfs::String norm_ep = normalize_endpoint(job.endpoint);
    return forkfs::to_string(norm_ep.size()) + ":" + norm_ep + "|" +
           forkfs::to_string(job.repository_id.size()) + ":" + job.repository_id;
}

void save_publish_job(Container& container,
                      PublishJobRecord& job,
                      const forkfs::String& release_pin_id = "",
                      const forkfs::String& receipt_id = "",
                      const forkfs::String& receipt_json = "") {
    job.updated_at = utc_now_rfc3339();
    container.commit_publish_job_transition(job.job_id, rev_serialize_json(job.to_json()),
                                            release_pin_id, receipt_id, receipt_json,
                                            receipt_id.empty() ? forkfs::String{} : publish_receipt_scope(job));
}

bool has_local_pin(const Container& container, const forkfs::String& pin_id) {
    if (pin_id.empty()) return false;
    for (const auto& [id, _] : container.list_publish_pins()) {
        if (id == pin_id) return true;
    }
    return false;
}
} // namespace

PublishResult RemoteRevisionProvider::publish_revision(LocalRevisionProvider& local,
                                                       const PublishOptions& opts) {
    if (opts.ref_name.empty()) {
        throw std::runtime_error("publish requires non-empty ref_name");
    }
    forkfs::String base_ikey = opts.idempotency_key.empty() ? ("pub-" + rev_random_hex(16)) : opts.idempotency_key;
    if (base_ikey.size() > 128) {
        throw std::runtime_error("idempotency_key exceeds 128 characters");
    }

    ObjectId target_rev = local.resolve_revision_selector(opts.revision_selector);

    // Acquire a persistent local publish_pin and persist the publish_job before network I/O
    // so local GC (online or offline) cannot reclaim the revision or ancestors across crashes.
    forkfs::String pin_id = local.container().acquire_publish_pin(target_rev);
    PublishJobRecord job;
    job.job_id = "pj-" + rev_random_hex(12);
    job.state = "PINNED";
    job.endpoint = normalize_endpoint(cfg_.endpoint);
    job.remote_name = opts.remote_name;
    job.repository_id = cfg_.repository_id;
    job.ref_name = opts.ref_name;
    job.revision_id = target_rev;
    job.expected_generation = opts.expected_generation;
    job.idempotency_key = base_ikey;
    job.publish_pin_id = pin_id;
    job.created_at = utc_now_rfc3339();
    job.updated_at = job.created_at;
    try {
        local.container().put_publish_job(job.job_id, rev_serialize_json(job.to_json()));
    } catch (...) {
        local.container().release_publish_pin(pin_id);
        throw;
    }
    return resume_publish_job(local, job.job_id);
}

PublishResult RemoteRevisionProvider::resume_publish_job(LocalRevisionProvider& local,
                                                         const forkfs::String& job_id) {
    ActivePublishJobGuard active_guard(local.container(), job_id);

    PublishJobRecord job = load_publish_job(local.container(), job_id);
    if ((!job.endpoint.empty() && normalize_endpoint(cfg_.endpoint) != normalize_endpoint(job.endpoint)) ||
        (!job.repository_id.empty() && cfg_.repository_id != job.repository_id)) {
        throw std::runtime_error((
            "cannot resume publish job " + job_id + " against different destination (" +
            cfg_.endpoint + ", repo " + cfg_.repository_id + "); job is bound to (" +
            job.endpoint + ", repo " + job.repository_id + ")").c_str());
    }
    if (job.state == "CANCELLED") {
        throw std::runtime_error(("cannot resume cancelled publish job: " + job_id).c_str());
    }
    if (job.state == "REMOTE_PUBLISHED") {
        PublishResult done;
        done.job_id = job.job_id;
        if (!job.receipt_id.empty()) {
            auto rraw = local.container().get_publish_receipt(job.receipt_id, publish_receipt_scope(job));
            if (!rraw) rraw = local.container().get_publish_receipt(job.receipt_id);
            if (rraw) {
                auto rp = rev_parse_json_strict(*rraw);
                if (rp.ok && rp.value.is_object()) {
                    done.receipt = parse_receipt_json(rp.value);
                    done.ref.name = done.receipt.ref;
                    done.ref.revision_id = done.receipt.revision_id;
                    done.ref.manifest_id = done.receipt.manifest_id;
                    done.ref.generation = done.receipt.generation;
                    done.ref.updated_at = done.receipt.committed_at;
                    done.ref.durability = done.receipt.durability;
                }
            }
        }
        return done;
    }

    const ObjectId target_rev = job.revision_id;
    const forkfs::String& base_ikey = job.idempotency_key;
    // Keep derived sub-request idempotency keys strictly <= 128 chars per API spec §1.3.
    forkfs::String ikey_prefix = (base_ikey.size() <= 64)
                                  ? base_ikey
                                  : ("ik-" + rev_hex_encode(rev_sha256(base_ikey)).substr(0, 32));

    auto finalize_published = [&](const RefHead& ref, const PublishReceipt& receipt, PublishResult& res) {
        res.job_id = job.job_id;
        res.ref = ref;
        res.receipt = receipt;
        forkfs::String pin_to_release = job.publish_pin_id;
        forkfs::String rcpt_id = receipt.receipt_id;
        forkfs::String rcpt_json = rcpt_id.empty() ? "" : rev_serialize_json(receipt_to_json(receipt));
        job.state = "REMOTE_PUBLISHED";
        job.receipt_id = rcpt_id;
        job.active_upload_id.clear();
        job.last_error.clear();
        job.publish_pin_id.clear();
        job.cas_attempted = false;
        // Atomically commit terminal state, durable receipt, and pin removal in one transaction.
        save_publish_job(local.container(), job, pin_to_release, rcpt_id, rcpt_json);
    };

    auto finalize_cancelled = [&]() {
        if (!job.active_upload_id.empty()) {
            try {
                abort_upload(job.active_upload_id);
            } catch (...) {
            }
        }
        forkfs::String pin_to_release = job.publish_pin_id;
        job.state = "CANCELLED";
        job.active_upload_id.clear();
        job.publish_pin_id.clear();
        job.cas_attempted = false;
        save_publish_job(local.container(), job, pin_to_release);
    };

    auto check_cancelled = [&]() {
        if (ActivePublishCoordinator::instance().cancel_requested(local.container(), job.job_id)) {
            if (!job.cas_attempted && job.state != "SERVER_VERIFIED") {
                finalize_cancelled();
            }
            throw PublishJobCancelledError(("publish job cancelled: " + job.job_id).c_str());
        }
    };

    auto record_failure = [&](const forkfs::String& msg, bool release_pin) {
        try {
            if (!job.cas_attempted && job.state != "SERVER_VERIFIED" &&
                ActivePublishCoordinator::instance().cancel_requested(local.container(), job.job_id)) {
                finalize_cancelled();
                return;
            }
            forkfs::String pin_to_release;
            if (release_pin && !job.publish_pin_id.empty()) {
                pin_to_release = job.publish_pin_id;
                job.publish_pin_id.clear();
            }
            job.state = "FAILED";
            job.last_error = msg.size() > 1024 ? msg.substr(0, 1024) : msg;
            save_publish_job(local.container(), job, pin_to_release);
        } catch (...) {
        }
    };

    bool in_cas_request = false;
    try {
        check_cancelled();
        // Negotiate service capabilities and limits before constructing any transfer batches (§4.1).
        const ServiceLimits limits = negotiate_capabilities();
        check_cancelled();

        // If a previous attempt may have committed CAS before response loss, reconcile by request_id
        // BEFORE requiring the local revision/pin so an already-committed job always recovers.
        if (job.cas_attempted || job.state == "UPLOADING" || job.state == "SERVER_VERIFIED" || job.state == "FAILED") {
            if (auto existing_rc = get_receipt_by_request(job.ref_name, base_ikey)) {
                if (existing_rc->revision_id == target_rev) {
                    RefHead ref;
                    if (auto live_ref = resolve_ref(job.ref_name);
                        live_ref && live_ref->generation == existing_rc->generation) {
                        ref = *live_ref;
                    } else {
                        ref.name = existing_rc->ref;
                        ref.revision_id = existing_rc->revision_id;
                        ref.manifest_id = existing_rc->manifest_id;
                        ref.generation = existing_rc->generation;
                        ref.updated_at = existing_rc->committed_at;
                        ref.durability = existing_rc->durability;
                    }
                    PublishResult reconciled;
                    finalize_published(ref, *existing_rc, reconciled);
                    return reconciled;
                }
            }
        }

        // Ensure local publish_pin is active before resuming network transfer.
        if (!has_local_pin(local.container(), job.publish_pin_id)) {
            job.publish_pin_id = local.container().acquire_publish_pin(target_rev);
            save_publish_job(local.container(), job);
        }

        // Parent-first ancestor chain: oldest ancestor -> ... -> target_rev.
        std::vector<ObjectId> chain = local.ancestor_chain_parent_first(target_rev);

        PublishResult result;
        result.job_id = job.job_id;
        for (const auto& rev_id : chain) {
            check_cancelled();
            forkfs::String rhex = rev_hex_encode(rev_id);

            // Skip revisions already verified on the Revision Service.
            if (get_revision_meta(rev_id).has_value()) {
                ++result.skipped_revisions;
                continue;
            }

            ClosureSummary closure = local.collect_closure(rev_id);

            // Allow one retry with a fresh upload attempt key if the saved upload tombstone expired/closed.
            forkfs::String attempt_suffix;
            for (int upload_attempt = 0; upload_attempt < 2; ++upload_attempt) {
                check_cancelled();
                forkfs::String create_ikey = attempt_suffix.empty()
                                              ? (ikey_prefix + "-u-" + rhex.substr(0, 12))
                                              : (ikey_prefix + "-u-" + rhex.substr(0, 8) + "-" + attempt_suffix);

                // 1. Create upload session
                RevJson::Object ubody;
                ubody["revision_id"] = rhex;
                auto uresp = do_request_with_retry(
                    "POST", repo_prefix() + "/uploads",
                    {{"Content-Type", "application/json"},
                     {"Idempotency-Key", create_ikey}},
                    str_to_bytes(rev_serialize_json(RevJson(std::move(ubody)))),
                    true);
                if (!uresp.transport_error.empty() || (uresp.status != 200 && uresp.status != 201)) {
                    throw_api_error(uresp, "POST uploads for " + rhex);
                }
                RevJson uj = parse_json_response(uresp, "POST uploads");
                forkfs::String upload_id = req_str_field(uj.as_object(), "upload_id", "POST uploads");
                forkfs::String ustate = "open";
                if (auto sit = uj.as_object().find("state"); sit != uj.as_object().end() && sit->second.is_string()) {
                    ustate = sit->second.as_string();
                }
                if (ustate == "committed") {
                    ++result.skipped_revisions;
                    break;
                }
                if (ustate != "open" && ustate != "verifying") {
                    // Saved upload tombstone is expired/failed/cancelled (§1.3: tombstones never revive);
                    // start a fresh upload attempt while preserving the original CAS idempotency key.
                    if (upload_attempt == 0) {
                        attempt_suffix = rev_random_hex(4);
                        continue;
                    }
                    throw RevisionServiceError(410, "UPLOAD_EXPIRED",
                                               "remote upload session is in terminal state: " + ustate, true);
                }

                job.state = "UPLOADING";
                job.active_upload_id = upload_id;
                save_publish_job(local.container(), job);

                LeaseRenewTracker upload_lease;
                upload_lease.reset(opt_expiry_field(uj.as_object()), limits.default_lease_seconds);
                auto maybe_renew_upload = [&]() {
                    check_cancelled();
                    if (upload_lease.should_renew()) {
                        upload_lease.reset(renew_upload_with_expiry(upload_id), limits.default_lease_seconds);
                    }
                };

                bool retry_fresh_upload = false;
                try {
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
                        forkfs::String pack_sig = rev_hex_encode(pack_bytes.data() + pack_bytes.size() - 32, 16);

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
                    forkfs::String commit_ikey = attempt_suffix.empty()
                                                  ? (ikey_prefix + "-c-" + rhex.substr(0, 12))
                                                  : (ikey_prefix + "-c-" + rhex.substr(0, 8) + "-" + attempt_suffix);
                    RevJson::Object cbody;
                    cbody["expected_object_count"] = forkfs::to_string(closure.object_count);
                    cbody["expected_payload_bytes"] = forkfs::to_string(closure.payload_bytes);
                    auto cresp = do_request_with_retry(
                        "POST", repo_prefix() + "/uploads/" + rev_url_encode(upload_id) + ":commit",
                        {{"Content-Type", "application/json"},
                         {"Idempotency-Key", commit_ikey}},
                        str_to_bytes(rev_serialize_json(RevJson(std::move(cbody)))),
                        true);
                    if (!cresp.transport_error.empty() || (cresp.status != 200 && cresp.status != 202)) {
                        throw_api_error(cresp, "POST upload:commit for " + rhex);
                    }
                    if (cresp.status == 202) {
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
                            check_cancelled();
                            if (renew_closed || !upload_lease.should_renew()) return;
                            try {
                                upload_lease.reset(renew_upload_with_expiry(upload_id), limits.default_lease_seconds);
                            } catch (const RevisionServiceError& e) {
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
                            check_cancelled();

                            auto gresp = do_request_with_retry(
                                "GET", repo_prefix() + "/uploads/" + rev_url_encode(upload_id), {}, {}, true);
                            if (!gresp.transport_error.empty() || gresp.status != 200) {
                                throw_api_error(gresp, "GET upload status " + upload_id);
                            }
                            RevJson gj = parse_json_response(gresp, "GET upload status");
                            const auto& go = gj.as_object();
                            forkfs::String st = req_str_field(go, "state", "GET upload status");
                            if (st == "committed") {
                                committed = true;
                                break;
                            }
                            if (st == "failed" || st == "cancelled" || st == "expired") {
                                forkfs::String detail = "upload verification ended in state: " + st;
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
                } catch (const RevisionServiceError& e) {
                    if (upload_attempt == 0 && (e.http_status == 410 || e.code == "UPLOAD_EXPIRED")) {
                        attempt_suffix = rev_random_hex(4);
                        retry_fresh_upload = true;
                    } else {
                        throw;
                    }
                }
                if (!retry_fresh_upload) break;
            }
        }

        check_cancelled();
        job.state = "SERVER_VERIFIED";
        job.active_upload_id.clear();
        job.cas_attempted = true;
        save_publish_job(local.container(), job);

        // 5. Atomically CAS-advance the target ref and obtain durable PublishReceipt
        RevJson::Object cas_body;
        cas_body["revision_id"] = rev_hex_encode(target_rev);
        if (job.expected_generation) {
            cas_body["expected_generation"] = forkfs::to_string(*job.expected_generation);
        } else {
            cas_body["expected_generation"] = nullptr;
        }

        in_cas_request = true;
        auto cas_resp = do_request_with_retry(
            "POST", repo_prefix() + "/refs/" + rev_url_encode(job.ref_name) + ":cas",
            {{"Content-Type", "application/json"},
             {"Idempotency-Key", base_ikey}},
            str_to_bytes(rev_serialize_json(RevJson(std::move(cas_body)))),
            true);
        if (!cas_resp.transport_error.empty() || cas_resp.status != 200) {
            throw_api_error(cas_resp, "POST refs:cas " + job.ref_name);
        }
        in_cas_request = false;
        RevJson cas_j = parse_json_response(cas_resp, "POST refs:cas");
        const auto& co = cas_j.as_object();
        auto rfit = co.find("ref");
        auto rcit = co.find("receipt");
        if (rfit == co.end() || rcit == co.end()) {
            throw RevisionServiceError(502, "PROTOCOL_ERROR", "refs:cas response missing ref or receipt", false);
        }
        finalize_published(parse_ref_json(rfit->second), parse_receipt_json(rcit->second), result);
        return result;
    } catch (const PublishJobCancelledError&) {
        throw;
    } catch (const RevisionServiceError& e) {
        // Keep publish_pin alive for retryable/transient failures AND whenever CAS outcome is uncertain
        // (e.g., proxy 502/504, malformed CAS response after commit, or a pre-CAS 4xx error when
        // resuming a job with a prior uncertain CAS); clear cas_attempted and release pin atomically
        // only when the CAS request itself returned a definitive non-retryable 4xx rejection
        // (or when no CAS has ever been attempted).
        if (in_cas_request && !e.retryable && e.http_status >= 400 && e.http_status < 500) {
            job.cas_attempted = false;
        }
        record_failure(e.what(), !e.retryable && !job.cas_attempted);
        throw;
    } catch (const std::exception& e) {
        record_failure(e.what(), false);
        throw;
    }
}

PublishJobRecord RemoteRevisionProvider::cancel_publish_job(Container& container,
                                                            const forkfs::String& job_id,
                                                            RemoteRevisionProvider* remote) {
    // Hold exclusive cancellation ownership for (container, job_id) across active-worker drain,
    // remote receipt reconciliation/abort, and durable CANCELLED transition so a concurrent
    // resume_publish_job() cannot interleave.
    CancelPublishJobGuard cancel_guard(container, job_id);

    PublishJobRecord job = load_publish_job(container, job_id);
    if (remote &&
        ((!job.endpoint.empty() && normalize_endpoint(remote->cfg_.endpoint) != normalize_endpoint(job.endpoint)) ||
         (!job.repository_id.empty() && remote->cfg_.repository_id != job.repository_id))) {
        throw std::runtime_error((
            "cannot cancel publish job " + job_id + " against different destination (" +
            remote->cfg_.endpoint + ", repo " + remote->cfg_.repository_id +
            "); job is bound to (" + job.endpoint + ", repo " + job.repository_id + ")").c_str());
    }
    if (job.state == "CANCELLED") {
        return job;
    }
    if (job.state == "REMOTE_PUBLISHED") {
        throw std::runtime_error(("cannot cancel already published job: " + job_id).c_str());
    }

    // If CAS may already have been sent to the service (e.g. response lost or request timed out
    // while still in flight), reconcile by (ref, idempotency_key) first. An absent receipt alone
    // does NOT prove an in-flight CAS failed: only allow CANCELLED once the ref has monotonically
    // moved past job.expected_generation (fencing out the in-flight CAS) AND a follow-up receipt
    // check confirms this job's request did not cause that advance.
    if (job.cas_attempted || job.state == "SERVER_VERIFIED") {
        if (!remote) {
            throw std::runtime_error((
                "cannot cancel publish job " + job_id +
                ": CAS outcome is uncertain and remote endpoint is unavailable for receipt reconciliation").c_str());
        }
        auto reconcile_committed = [&](const PublishReceipt& rc) {
            forkfs::String pin_to_release = job.publish_pin_id;
            forkfs::String rcpt_id = rc.receipt_id;
            forkfs::String rcpt_json = rcpt_id.empty() ? "" : rev_serialize_json(receipt_to_json(rc));
            job.state = "REMOTE_PUBLISHED";
            job.receipt_id = rcpt_id;
            job.active_upload_id.clear();
            job.last_error.clear();
            job.publish_pin_id.clear();
            job.cas_attempted = false;
            save_publish_job(container, job, pin_to_release, rcpt_id, rcpt_json);
            throw std::runtime_error(("cannot cancel already published job (reconciled receipt " + rcpt_id +
                                     "): " + job_id).c_str());
        };
        auto check_existing_receipt = [&]() {
            auto existing_rc = remote->get_receipt_by_request(job.ref_name, job.idempotency_key);
            if (existing_rc) {
                if (existing_rc->revision_id == job.revision_id) {
                    reconcile_committed(*existing_rc);
                }
                throw std::runtime_error(("cannot cancel publish job " + job_id +
                                         ": idempotency_key already bound to a different revision receipt").c_str());
            }
        };

        check_existing_receipt();

        // Check whether the ref has monotonically moved past expected_generation, permanently
        // fencing any in-flight CAS for this job.
        auto live_ref = remote->resolve_ref(job.ref_name);
        const bool cas_fenced =
            live_ref.has_value() &&
            (!job.expected_generation.has_value() || live_ref->generation > *job.expected_generation);
        if (!cas_fenced) {
            throw std::runtime_error((
                "cannot cancel publish job " + job_id +
                ": CAS request may still be in flight and ref has not moved past expected_generation; "
                "resume to reconcile or retry after the ref advances").c_str());
        }
        // Re-check receipt AFTER observing the ref advance in case our own CAS just committed it.
        check_existing_receipt();
    }

    if (remote && !job.active_upload_id.empty()) {
        try {
            remote->abort_upload(job.active_upload_id);
        } catch (...) {
            // Best-effort remote staging abort; local pin cleanup still proceeds.
        }
    }
    forkfs::String pin_to_release = job.publish_pin_id;
    job.state = "CANCELLED";
    job.active_upload_id.clear();
    job.publish_pin_id.clear();
    job.cas_attempted = false;
    save_publish_job(container, job, pin_to_release);
    return job;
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
        if (!opts.at_timestamp.empty()) {
            throw std::runtime_error("cannot combine --by-id with --at");
        }
        auto parsed = rev_hex_decode_32(opts.ref_or_revision);
        if (!parsed) throw std::runtime_error(("invalid 64-hex revision_id: " + opts.ref_or_revision).c_str());
        target_rev = *parsed;
    } else if (!opts.at_timestamp.empty()) {
        auto head = resolve_ref_at(opts.ref_or_revision, opts.at_timestamp);
        if (!head) {
            throw RevisionServiceError(404, "NOT_FOUND",
                                       "remote ref '" + opts.ref_or_revision + "' had no state at " + opts.at_timestamp,
                                       false);
        }
        target_rev = head->revision_id;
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
                        forkfs::String scope_kind = use_pin_scope ? "pin" : "revision";
                        forkfs::String scope_id = use_pin_scope ? remote_pin.pin_id : rev_hex_encode(rev_id);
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

    // Clear any deferred lazy remote backings for fully hydrated revisions so offline_complete becomes true,
    // and refresh any attached RemoteObjectSource BEFORE the optional fork so stale remote pins are
    // released even if Namespace::fork() throws (e.g., target World already exists).
    for (const auto& rev_id : verified_chain) {
        local.container().remove_remote_backing(rev_hex_encode(rev_id));
    }
    if (auto attached = local.container().remote_source()) {
        attached->refresh_backings();
    }

    // 6. Optional: fork a writable World directly from the newly hydrated revision
    if (!opts.fork_world_name.empty()) {
        Namespace(local.container()).fork(opts.local_revision_name, opts.fork_world_name);
        result.forked_world = opts.fork_world_name;
    }

    return result;
}

namespace {

const forkfs::String kFsPrefix("\0forkfs/", 8);

uint64_t load_le_u64(const unsigned char* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

bool valid_inode_id(std::string_view id) {
    if (id.size() != 32) return false;
    for (char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

forkfs::String decode_inode_ref(const Bytes& b) {
    forkfs::String id(reinterpret_cast<const char*>(b.data()), b.size());
    if (!valid_inode_id(id)) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote inode reference", false);
    }
    return id;
}

forkfs::String remote_chunk_suffix(uint64_t index) {
    if (index >= maximum_file_bytes / file_chunk_bytes) {
        throw std::runtime_error("invalid file chunk index");
    }
    forkfs::String digits = forkfs::to_string(index);
    if (index < legacy_file_bytes / file_chunk_bytes) {
        return forkfs::String(4 - digits.size(), '0') + digits;
    }
    return "x" + forkfs::String(8 - digits.size(), '0') + digits;
}

void valid_remote_utf8(std::string_view value) {
    for (size_t at = 0; at < value.size();) {
        unsigned char lead = static_cast<unsigned char>(value[at++]);
        uint32_t scalar = lead;
        uint32_t minimum = 0;
        size_t remaining = 0;
        if (lead < 0x80) {
        } else if (lead >= 0xc2 && lead <= 0xdf) {
            scalar = lead & 0x1f;
            remaining = 1;
            minimum = 0x80;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            scalar = lead & 0x0f;
            remaining = 2;
            minimum = 0x800;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            scalar = lead & 0x07;
            remaining = 3;
            minimum = 0x10000;
        } else {
            throw std::system_error(EINVAL, std::generic_category(), "invalid UTF-8 path");
        }
        if (remaining > value.size() - at) {
            throw std::system_error(EINVAL, std::generic_category(), "invalid UTF-8 path");
        }
        for (size_t i = 0; i < remaining; ++i) {
            unsigned char next = static_cast<unsigned char>(value[at++]);
            if ((next & 0xc0) != 0x80) {
                throw std::system_error(EINVAL, std::generic_category(), "invalid UTF-8 path");
            }
            scalar = (scalar << 6) | (next & 0x3f);
        }
        if (scalar < minimum || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff) || scalar == 0) {
            throw std::system_error(EINVAL, std::generic_category(), "invalid UTF-8 path");
        }
    }
}

std::vector<forkfs::String> split_remote_path(const forkfs::String& path) {
    if (path.empty() || path[0] != '/') {
        throw std::system_error(EINVAL, std::generic_category(), "path must be absolute");
    }
    if (path.size() > 4096) {
        throw std::system_error(ENAMETOOLONG, std::generic_category(), "path exceeds 4096 bytes");
    }
    std::vector<forkfs::String> parts;
    if (path == "/") return parts;
    bool trailing = (path.back() == '/');
    size_t begin = 1;
    while (begin < path.size()) {
        size_t end = path.find('/', begin);
        if (end == forkfs::String::npos) end = path.size();
        forkfs::String name = path.substr(begin, end - begin);
        if (!name.empty()) {
            if (name.size() > 255) {
                throw std::system_error(ENAMETOOLONG, std::generic_category(), "path component exceeds 255 bytes");
            }
            valid_remote_utf8(name);
            parts.push_back(std::move(name));
        }
        if (end == path.size()) break;
        begin = end + 1;
    }
    if (trailing && !parts.empty()) parts.emplace_back(".");
    return parts;
}

std::vector<forkfs::String> split_remote_symlink_target(const forkfs::String& target) {
    if (target.empty()) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "empty remote symlink target", false);
    }
    if (target.size() > 4096) {
        throw std::system_error(ENAMETOOLONG, std::generic_category(), "symlink target exceeds 4096 bytes");
    }
    valid_remote_utf8(target);
    std::vector<forkfs::String> parts;
    size_t start = 0;
    while (start < target.size()) {
        size_t end = target.find('/', start);
        if (end == forkfs::String::npos) end = target.size();
        forkfs::String name = target.substr(start, end - start);
        if (!name.empty()) {
            if (name.size() > 255) {
                throw std::system_error(ENAMETOOLONG, std::generic_category(), "symlink component exceeds 255 bytes");
            }
            parts.push_back(std::move(name));
        }
        if (end == target.size()) break;
        start = end + 1;
    }
    if (target.back() == '/' && !parts.empty()) parts.emplace_back(".");
    return parts;
}

RemoteStatInfo decode_remote_inode(const Bytes& b, const forkfs::String& id) {
    bool large = (b.size() == 64 && std::memcmp(b.data(), "FFINOD03", 8) == 0);
    bool socket_format = (b.size() == 72 && std::memcmp(b.data(), "FFINOD05", 8) == 0);
    bool flagged = (b.size() == 72 && std::memcmp(b.data(), "FFINOD04", 8) == 0) || socket_format;
    bool extended = flagged || large || (b.size() == 64 && std::memcmp(b.data(), "FFINOD02", 8) == 0);
    bool v1 = (b.size() == 48 && std::memcmp(b.data(), "FFINOD01", 8) == 0);
    if (!extended && !v1) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote inode record", false);
    }
    uint64_t type = load_le_u64(b.data() + 8, 4);
    uint64_t encoded_mode = load_le_u64(b.data() + 12, 4);
    bool xattrs = (encoded_mode & 0x80000000U) != 0;
    uint64_t mode = encoded_mode & ~uint64_t(0x80000000U);
    if (!((type == 1 || type == 2 || type == 3 || type == 4 || type == 5 || (socket_format && type == 6)) &&
          mode <= supported_mode_bits)) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "unsupported remote inode attributes", false);
    }
    RemoteStatInfo n;
    n.inode_id = id;
    n.directory = (type == 2);
    n.symlink = (type == 3);
    n.chunked = (type == 4);
    n.fifo = (type == 5);
    n.socket = (type == 6);
    n.xattrs = xattrs;
    n.mode = static_cast<uint32_t>(mode);
    n.links = load_le_u64(b.data() + 16, 8);
    n.size = load_le_u64(b.data() + 24, 8);
    n.modified_ns = load_le_u64(b.data() + 32, 8);
    n.changed_ns = load_le_u64(b.data() + 40, 8);
    if (n.size > maximum_file_bytes ||
        !(flagged ? (n.size <= legacy_file_bytes || n.chunked)
                  : large ? (n.chunked && n.size > legacy_file_bytes)
                          : (n.size <= legacy_file_bytes))) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote inode size/version", false);
    }
    if (flagged) {
        n.flags = static_cast<uint32_t>(load_le_u64(b.data() + 64, 4));
        if (load_le_u64(b.data() + 68, 4) != 0 || (n.flags & ~supported_file_flags) != 0) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "unsupported remote inode flags", false);
        }
    }
    n.accessed_ns = extended ? load_le_u64(b.data() + 48, 8) : n.modified_ns;
    n.birth_ns = extended ? load_le_u64(b.data() + 56, 8) : n.changed_ns;
    if (n.accessed_ns > static_cast<uint64_t>(INT64_MAX) || n.birth_ns > static_cast<uint64_t>(INT64_MAX)) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote inode timestamp out of range", false);
    }
    if (n.links == 0 || (n.directory && (n.links < 2 || n.size != 0)) ||
        (n.fifo && (n.directory || n.symlink || n.socket || n.chunked || n.size != 0)) ||
        (n.socket && (n.directory || n.symlink || n.fifo || n.chunked || n.size != 0))) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote inode state", false);
    }
    return n;
}

struct ParsedTreeNode {
    forkfs::String key;
    ObjectId value_id{};
    ObjectId left_id{};
    ObjectId right_id{};
};

ParsedTreeNode decode_tree_node(const Bytes& raw) {
    if (raw.size() < 108 || std::memcmp(raw.data(), "FFTRNO01", 8) != 0) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFTRNO01 tree node header", false);
    }
    uint64_t key_len = load_le_u64(raw.data() + 8, 4);
    if (key_len != raw.size() - 108 || key_len < kFsPrefix.size() || key_len > 1024) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFTRNO01 key length", false);
    }
    ParsedTreeNode node;
    std::copy_n(raw.data() + 12, 32, node.value_id.begin());
    if (node.value_id == ObjectId{}) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote FFTRNO01 tree node has zero value_id", false);
    }
    std::copy_n(raw.data() + 44, 32, node.left_id.begin());
    std::copy_n(raw.data() + 76, 32, node.right_id.begin());
    node.key.assign(reinterpret_cast<const char*>(raw.data() + 108), static_cast<size_t>(key_len));
    if (!node.key.starts_with(kFsPrefix)) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote FFTRNO01 key outside namespace prefix", false);
    }
    return node;
}

std::optional<forkfs::String> compute_prefix_upper_bound(forkfs::String value) {
    for (size_t i = value.size(); i > 0; --i) {
        unsigned char c = static_cast<unsigned char>(value[i - 1]);
        if (c != 255) {
            value[i - 1] = static_cast<char>(c + 1);
            value.resize(i);
            return value;
        }
    }
    return std::nullopt;
}

RevJson receipt_to_json_obj(const PublishReceipt& receipt) {
    RevJson::Object rc;
    rc["receipt_id"] = receipt.receipt_id;
    rc["request_id"] = receipt.request_id;
    rc["repository_id"] = receipt.repository_id;
    rc["ref"] = receipt.ref;
    rc["revision_id"] = rev_hex_encode(receipt.revision_id);
    rc["manifest_id"] = rev_hex_encode(receipt.manifest_id);
    rc["inventory_root"] = rev_hex_encode(receipt.inventory_root);
    rc["generation"] = forkfs::to_string(receipt.generation);
    rc["durability"] = receipt.durability;
    rc["committed_at"] = receipt.committed_at;
    return RevJson(std::move(rc));
}

} // namespace

RemoteTreeReader::RemoteTreeReader(RemoteRevisionProvider& remote, const ObjectId& revision_id)
    : remote_(remote), revision_id_(revision_id) {
    limits_ = remote_.negotiate_capabilities();
    acquire_read_pin();
    try {
        Bytes rev_bytes = fetch_object(revision_id_);
        if (rev_bytes.size() != 80 || std::memcmp(rev_bytes.data(), "FFREV001", 8) != 0) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFREV001 revision descriptor", false);
        }
        std::copy_n(rev_bytes.data() + 8, 32, manifest_id_.begin());
        if (manifest_id_ == ObjectId{}) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote revision has empty manifest_id", false);
        }
        Bytes man_bytes = fetch_object(manifest_id_);
        if (man_bytes.size() != 40 || std::memcmp(man_bytes.data(), "FFTREE01", 8) != 0) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFTREE01 tree manifest", false);
        }
        std::copy_n(man_bytes.data() + 8, 32, root_node_id_.begin());
    } catch (...) {
        if (!pin_id_.empty()) {
            try {
                remote_.release_pin(pin_id_);
            } catch (...) {
            }
            pin_id_.clear();
        }
        throw;
    }
}

RemoteTreeReader::~RemoteTreeReader() {
    if (!pin_id_.empty()) {
        try {
            remote_.release_pin(pin_id_);
        } catch (...) {
        }
        pin_id_.clear();
    }
}

void RemoteTreeReader::acquire_read_pin() {
    if (!pin_id_.empty()) {
        try {
            remote_.release_pin(pin_id_);
        } catch (...) {
        }
        pin_id_.clear();
    }
    use_pin_scope_ = false;
    next_renew_at_ = std::chrono::steady_clock::time_point::max();
    try {
        auto [pid, exp] = remote_.create_pin_with_expiry({revision_id_}, "mount_ro");
        pin_id_ = std::move(pid);
        use_pin_scope_ = true;
        int64_t now_utc = static_cast<int64_t>(std::time(nullptr));
        int64_t rem = exp ? (*exp - now_utc) : limits_.default_lease_seconds;
        next_renew_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<int64_t>(1, rem / 2));
    } catch (const RevisionServiceError& e) {
        if (e.code != "STORAGE_READ_ONLY") throw;
    }
}

void RemoteTreeReader::maybe_renew_pin() {
    if (!use_pin_scope_ || pin_id_.empty()) return;
    auto now_steady = std::chrono::steady_clock::now();
    if (now_steady < next_renew_at_) return;
    try {
        auto exp = remote_.renew_pin_with_expiry(pin_id_);
        int64_t now_utc = static_cast<int64_t>(std::time(nullptr));
        int64_t rem = exp ? (*exp - now_utc) : limits_.default_lease_seconds;
        next_renew_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<int64_t>(1, rem / 2));
    } catch (const RevisionServiceError& e) {
        if (e.code == "PIN_EXPIRED") {
            acquire_read_pin();
        } else {
            throw;
        }
    }
}

Bytes RemoteTreeReader::fetch_object(const ObjectId& id) {
    if (auto hit = remote_.read_cache().try_get(id)) {
        ++stats_.cache_hits;
        return *hit;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        maybe_renew_pin();
        forkfs::String scope_kind = use_pin_scope_ ? "pin" : "revision";
        forkfs::String scope_id = use_pin_scope_ ? pin_id_ : rev_hex_encode(revision_id_);
        try {
            Bytes data = remote_.get_object_scoped(scope_kind, scope_id, id);
            ++stats_.remote_fetches;
            return data;
        } catch (const RevisionServiceError& e) {
            if (use_pin_scope_ && e.code == "PIN_EXPIRED" && attempt == 0) {
                acquire_read_pin();
                continue;
            }
            throw;
        }
    }
    throw RevisionServiceError(410, "PIN_EXPIRED", "remote read pin expired", true);
}

std::map<ObjectId, Bytes> RemoteTreeReader::fetch_objects_batch(const std::vector<ObjectId>& ids) {
    std::map<ObjectId, Bytes> out;
    std::vector<RevInventoryEntry> remaining;
    std::set<ObjectId> seen;
    for (const auto& id : ids) {
        if (!seen.insert(id).second) continue;
        if (auto hit = remote_.read_cache().try_get(id)) {
            ++stats_.cache_hits;
            out.emplace(id, std::move(*hit));
        } else {
            remaining.push_back({id, 0});
        }
    }
    if (remaining.empty()) return out;

    auto renew_in_stream = [&]() {
        if (!use_pin_scope_ || pin_id_.empty()) return;
        if (std::chrono::steady_clock::now() < next_renew_at_) return;
        // Let PIN_EXPIRED propagate out of batch_get_objects_stream so we re-acquire
        // a fresh pin and recompute scope_id / pack_context_hash cleanly.
        auto exp = remote_.renew_pin_with_expiry(pin_id_);
        int64_t now_utc = static_cast<int64_t>(std::time(nullptr));
        int64_t rem = exp ? (*exp - now_utc) : limits_.default_lease_seconds;
        next_renew_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(std::max<int64_t>(1, rem / 2));
    };

    int stalled_retries = 0;
    while (!remaining.empty()) {
        maybe_renew_pin();
        forkfs::String scope_kind = use_pin_scope_ ? "pin" : "revision";
        forkfs::String scope_id = use_pin_scope_ ? pin_id_ : rev_hex_encode(revision_id_);
        const size_t before_count = out.size();
        uint64_t stream_cache_hits = 0;
        try {
            remote_.batch_get_objects_stream(
                scope_kind, scope_id, remaining,
                [&](std::vector<RevPackRecord>&& batch) {
                    for (auto& rec : batch) {
                        out.emplace(rec.object_id, std::move(rec.payload));
                    }
                },
                &stream_cache_hits,
                renew_in_stream);
            const uint64_t added = static_cast<uint64_t>(out.size() - before_count);
            stats_.cache_hits += stream_cache_hits;
            if (added > stream_cache_hits) stats_.remote_fetches += (added - stream_cache_hits);
            return out;
        } catch (const RevisionServiceError& e) {
            const uint64_t added = static_cast<uint64_t>(out.size() - before_count);
            stats_.cache_hits += stream_cache_hits;
            if (added > stream_cache_hits) stats_.remote_fetches += (added - stream_cache_hits);
            if (use_pin_scope_ && e.code == "PIN_EXPIRED") {
                if (out.size() > before_count) {
                    stalled_retries = 0;
                } else if (++stalled_retries > 2) {
                    throw;
                }
                std::vector<RevInventoryEntry> next_remaining;
                next_remaining.reserve(remaining.size());
                for (const auto& entry : remaining) {
                    if (!out.contains(entry.object_id)) next_remaining.push_back(entry);
                }
                remaining = std::move(next_remaining);
                acquire_read_pin();
                continue;
            }
            throw;
        }
    }
    return out;
}

std::optional<ObjectId> RemoteTreeReader::lookup_value_id(const forkfs::String& key) {
    constexpr size_t kMaxTreeDepth = 256;
    ObjectId cur = root_node_id_;
    std::optional<forkfs::String> lower_bound;
    std::optional<forkfs::String> upper_bound;

    for (size_t depth = 0; cur != ObjectId{}; ++depth) {
        if (depth >= kMaxTreeDepth) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote FFTRNO01 tree depth exceeded limit", false);
        }
        ParsedTreeNode node = decode_tree_node(fetch_object(cur));
        if ((lower_bound && node.key <= *lower_bound) || (upper_bound && node.key >= *upper_bound)) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote FFTRNO01 BST ordering violation", false);
        }
        if (key == node.key) return node.value_id;
        if (key < node.key) {
            upper_bound = std::move(node.key);
            cur = node.left_id;
        } else {
            lower_bound = std::move(node.key);
            cur = node.right_id;
        }
    }
    return std::nullopt;
}

std::optional<Bytes> RemoteTreeReader::lookup_bytes(const forkfs::String& key) {
    auto vid = lookup_value_id(key);
    if (!vid) return std::nullopt;
    return fetch_object(*vid);
}

std::vector<std::pair<forkfs::String, ObjectId>> RemoteTreeReader::list_prefix(const forkfs::String& prefix,
                                                                            size_t max_entries) {
    constexpr size_t kMaxTreeDepth = 256;
    std::vector<std::pair<forkfs::String, ObjectId>> results;
    if (root_node_id_ == ObjectId{}) return results;
    auto prefix_upper = compute_prefix_upper_bound(prefix);

    struct Frame {
        bool emit = false;
        ObjectId node_id{};
        size_t depth = 0;
        std::optional<forkfs::String> lower;
        std::optional<forkfs::String> upper;
        forkfs::String emit_key;
        ObjectId emit_val{};
    };
    std::vector<Frame> stack;
    stack.push_back(Frame{false, root_node_id_, 0, std::nullopt, std::nullopt, {}, {}});

    while (!stack.empty()) {
        Frame f = std::move(stack.back());
        stack.pop_back();
        if (f.emit) {
            if (results.size() >= max_entries) {
                throw std::runtime_error("remote prefix listing exceeded maximum entry limit");
            }
            results.emplace_back(std::move(f.emit_key), f.emit_val);
            continue;
        }
        if (f.node_id == ObjectId{}) continue;
        if (f.depth >= kMaxTreeDepth) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote FFTRNO01 tree depth exceeded limit", false);
        }
        ParsedTreeNode node = decode_tree_node(fetch_object(f.node_id));
        if ((f.lower && node.key <= *f.lower) || (f.upper && node.key >= *f.upper)) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote FFTRNO01 BST ordering violation", false);
        }
        bool visit_right = (node.right_id != ObjectId{}) && (!prefix_upper || node.key < *prefix_upper);
        bool in_range = (node.key >= prefix) && (!prefix_upper || node.key < *prefix_upper);
        bool visit_left = (node.left_id != ObjectId{}) && (node.key > prefix);

        // Push in reverse of in-order (right, self, left) so stack yields ascending lexicographical order.
        if (visit_right) {
            stack.push_back(Frame{false, node.right_id, f.depth + 1, node.key, f.upper, {}, {}});
        }
        if (in_range) {
            stack.push_back(Frame{true, ObjectId{}, f.depth, std::nullopt, std::nullopt, node.key, node.value_id});
        }
        if (visit_left) {
            stack.push_back(Frame{false, node.left_id, f.depth + 1, f.lower, node.key, {}, {}});
        }
    }
    return results;
}

RemoteStatInfo RemoteTreeReader::read_inode(const forkfs::String& inode_id) {
    auto raw = lookup_bytes(kFsPrefix + "inode/" + inode_id);
    if (!raw) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "missing remote inode object: " + inode_id, false);
    }
    return decode_remote_inode(*raw, inode_id);
}

forkfs::String RemoteTreeReader::resolve_path(const forkfs::String& path, bool follow_final) {
    auto root_raw = lookup_bytes(kFsPrefix + "root");
    if (!root_raw) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote revision has uninitialized filesystem root", false);
    }
    std::vector<forkfs::String> stack{decode_inode_ref(*root_raw)};
    auto names = split_remote_path(path);
    std::deque<forkfs::String> pending(names.begin(), names.end());

    unsigned follows = 0;
    size_t expanded = 0;
    while (!pending.empty()) {
        forkfs::String name = std::move(pending.front());
        pending.pop_front();
        const forkfs::String& cur_dir = stack.back();
        if (!read_inode(cur_dir).directory) {
            throw std::system_error(ENOTDIR, std::generic_category(), "path component is not a directory");
        }
        if (name == ".") continue;
        if (name == "..") {
            if (stack.size() > 1) stack.pop_back();
            continue;
        }
        auto child_raw = lookup_bytes(kFsPrefix + "entry/" + cur_dir + "/" + name);
        if (!child_raw) {
            throw std::system_error(ENOENT, std::generic_category(), ("path not found: " + path).c_str());
        }
        forkfs::String child_id = decode_inode_ref(*child_raw);
        RemoteStatInfo n = read_inode(child_id);
        if (n.symlink && (follow_final || !pending.empty())) {
            if (++follows > 40) {
                throw std::system_error(ELOOP, std::generic_category(), "too many symbolic links");
            }
            auto target_raw = lookup_bytes(kFsPrefix + "content/" + child_id);
            if (!target_raw || target_raw->size() != n.size) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote symlink target missing or size mismatch", false);
            }
            forkfs::String target(reinterpret_cast<const char*>(target_raw->data()), target_raw->size());
            auto parts = split_remote_symlink_target(target);
            expanded += target.size();
            if (expanded > 65536) {
                throw std::runtime_error("symlink expansion limit");
            }
            if (target[0] == '/') stack.resize(1);
            for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
                pending.push_front(*it);
            }
        } else {
            stack.push_back(std::move(child_id));
        }
    }
    return stack.back();
}

std::vector<forkfs::String> RemoteTreeReader::list_dir(const forkfs::String& path) {
    forkfs::String dir_id = resolve_path(path, true);
    RemoteStatInfo info = read_inode(dir_id);
    if (!info.directory) {
        throw std::system_error(ENOTDIR, std::generic_category(), ("not a directory: " + path).c_str());
    }
    forkfs::String entry_pfx = kFsPrefix + "entry/" + dir_id + "/";
    auto entries = list_prefix(entry_pfx);
    std::vector<forkfs::String> names;
    names.reserve(entries.size());
    for (const auto& [k, _] : entries) {
        names.push_back(k.substr(entry_pfx.size()));
    }
    return names;
}

RemoteStatInfo RemoteTreeReader::stat(const forkfs::String& path, bool follow_final) {
    forkfs::String id = resolve_path(path, follow_final);
    RemoteStatInfo info = read_inode(id);
    if (info.symlink && !follow_final) {
        auto target_raw = lookup_bytes(kFsPrefix + "content/" + id);
        if (!target_raw || target_raw->size() != info.size) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote symlink target missing or size mismatch", false);
        }
        info.symlink_target.assign(reinterpret_cast<const char*>(target_raw->data()), target_raw->size());
    }
    return info;
}

Bytes RemoteTreeReader::read_file(const forkfs::String& path,
                                  uint64_t offset,
                                  std::optional<uint64_t> length,
                                  size_t max_bytes) {
    forkfs::String id = resolve_path(path, true);
    RemoteStatInfo info = read_inode(id);
    if (info.directory) {
        throw std::system_error(EISDIR, std::generic_category(), ("cannot read directory as file: " + path).c_str());
    }
    if (info.symlink || info.fifo || info.socket) {
        throw std::system_error(EINVAL, std::generic_category(), ("not a regular file: " + path).c_str());
    }
    if (offset >= info.size) return {};
    uint64_t available = info.size - offset;
    uint64_t to_read = length ? std::min(*length, available) : available;
    if (to_read == 0) return {};
    if (to_read > max_bytes) {
        throw std::runtime_error(("remote read size (" + forkfs::to_string(to_read) +
                                 " bytes) exceeds limit (" + forkfs::to_string(max_bytes) +
                                 " bytes); pass --offset and --length").c_str());
    }

    if (!info.chunked) {
        auto data = lookup_bytes(kFsPrefix + "content/" + info.inode_id);
        if (!data || data->size() != info.size) {
            throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote inline file content missing or size mismatch", false);
        }
        return Bytes(data->begin() + static_cast<std::ptrdiff_t>(offset),
                     data->begin() + static_cast<std::ptrdiff_t>(offset + to_read));
    }

    const uint64_t first_chunk = offset / file_chunk_bytes;
    const uint64_t last_chunk = (offset + to_read - 1) / file_chunk_bytes;
    const forkfs::String chunk_pfx = kFsPrefix + "chunk/" + info.inode_id + "/";

    std::map<uint64_t, ObjectId> chunk_oids;
    std::vector<ObjectId> oids_to_fetch;
    for (uint64_t idx = first_chunk; idx <= last_chunk; ++idx) {
        auto vid = lookup_value_id(chunk_pfx + remote_chunk_suffix(idx));
        if (vid) {
            chunk_oids.emplace(idx, *vid);
            oids_to_fetch.push_back(*vid);
        }
    }

    std::map<ObjectId, Bytes> fetched;
    if (!oids_to_fetch.empty()) {
        fetched = fetch_objects_batch(oids_to_fetch);
    }

    Bytes result(static_cast<size_t>(to_read), 0);
    for (uint64_t at = offset; at < offset + to_read;) {
        uint64_t idx = at / file_chunk_bytes;
        uint64_t start = at % file_chunk_bytes;
        uint64_t part = std::min(file_chunk_bytes - start, offset + to_read - at);
        if (auto it = chunk_oids.find(idx); it != chunk_oids.end()) {
            const uint64_t max_chunk_len = std::min<uint64_t>(file_chunk_bytes, info.size - idx * file_chunk_bytes);
            auto fit = fetched.find(it->second);
            if (fit == fetched.end() || fit->second.empty() || fit->second.size() > max_chunk_len) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid or missing remote file chunk", false);
            }
            const Bytes& chunk = fit->second;
            if (start < chunk.size()) {
                uint64_t copy_n = std::min<uint64_t>(part, chunk.size() - start);
                std::copy_n(chunk.begin() + static_cast<std::ptrdiff_t>(start),
                            static_cast<std::ptrdiff_t>(copy_n),
                            result.begin() + static_cast<std::ptrdiff_t>(at - offset));
            }
        }
        at += part;
    }
    return result;
}

bool is_remote_revision_command(const forkfs::String& command) {
    return command == "fs-publish" || command == "fs-publish-list" ||
           command == "fs-publish-status" || command == "fs-publish-resume" ||
           command == "fs-publish-cancel" || command == "fs-publish-receipts" ||
           command == "fs-pull" || command == "fs-hydrate" ||
           command == "fs-remote-set" || command == "fs-remote-list" || command == "fs-remote-remove" ||
           command == "fs-remote-backings" ||
           command == "fs-remote-status" || command == "fs-remote-refs" ||
           command == "fs-remote-reflog" || command == "fs-remote-history" ||
           command == "fs-remote-receipt" ||
           command == "fs-remote-ls" || command == "fs-remote-stat" || command == "fs-remote-cat";
}

forkfs::String run_remote_revision_command(Container& container,
                                        const std::vector<forkfs::String>& args,
                                        bool allow_token_env_flag) {
    if (args.empty() || !is_remote_revision_command(args[0])) {
        throw std::runtime_error("unknown remote revision command");
    }
    const forkfs::String& op = args[0];

    std::vector<forkfs::String> positional;
    forkfs::String remote_name;
    bool has_remote_flag = false;
    forkfs::String endpoint;
    bool has_endpoint_flag = false;
    forkfs::String repo_id;
    bool has_repo_id_flag = false;
    forkfs::String token;
    bool has_token = false;
    bool has_token_env = false;
    forkfs::String ca_cert_path;
    forkfs::String client_cert_path;
    forkfs::String client_key_path;
    std::optional<uint64_t> expected_gen;
    bool has_expected_gen = false;
    forkfs::String idempotency_key;
    forkfs::String fork_world;
    bool lazy_mode = false;
    forkfs::String prefix;
    bool by_id = false;
    bool lstat_mode = false;
    std::optional<uint64_t> offset;
    std::optional<uint64_t> length;
    std::optional<uint64_t> limit;
    forkfs::String cursor;
    forkfs::String at_timestamp;
    bool has_at_flag = false;
    forkfs::String since_ts;
    bool has_since_flag = false;
    forkfs::String until_ts;
    bool has_until_flag = false;
    forkfs::String receipt_id;
    forkfs::String receipt_ref;
    forkfs::String receipt_request_id;

    auto next_val = [&](size_t& i, const forkfs::String& flag) -> const forkfs::String& {
        if (i + 1 >= args.size()) {
            throw std::runtime_error(("missing value for flag " + flag).c_str());
        }
        return args[++i];
    };

    const bool is_local_remote_mgmt =
        (op == "fs-remote-set" || op == "fs-remote-list" || op == "fs-remote-remove" ||
         op == "fs-remote-backings" ||
         op == "fs-publish-list" || op == "fs-publish-status" || op == "fs-publish-receipts");

    for (size_t i = 1; i < args.size(); ++i) {
        const forkfs::String& a = args[i];
        if (a == "--remote") {
            if (is_local_remote_mgmt) throw std::runtime_error(("--remote is not valid for " + op).c_str());
            if (has_remote_flag) throw std::runtime_error("duplicate --remote flag");
            remote_name = next_val(i, a);
            has_remote_flag = true;
        } else if (a == "--endpoint") {
            if (is_local_remote_mgmt) throw std::runtime_error(("--endpoint is not valid for " + op).c_str());
            if (has_endpoint_flag) throw std::runtime_error("duplicate --endpoint flag");
            endpoint = next_val(i, a);
            has_endpoint_flag = true;
        } else if (a == "--repo-id") {
            if (op == "fs-remote-list" || op == "fs-remote-remove") {
                throw std::runtime_error(("--repo-id is not valid for " + op).c_str());
            }
            if (has_repo_id_flag) throw std::runtime_error("duplicate --repo-id flag");
            repo_id = next_val(i, a);
            has_repo_id_flag = true;
        } else if (a == "--token") {
            if (is_local_remote_mgmt) throw std::runtime_error(("--token is not valid for " + op).c_str());
            if (has_token || has_token_env) throw std::runtime_error("duplicate token flag");
            token = next_val(i, a);
            has_token = true;
        } else if (a == "--token-env") {
            if (is_local_remote_mgmt) throw std::runtime_error(("--token-env is not valid for " + op).c_str());
            if (!allow_token_env_flag) {
                throw std::runtime_error("--token-env is not supported over RPC; use --token");
            }
            if (has_token || has_token_env) throw std::runtime_error("duplicate token flag");
            const forkfs::String& var = next_val(i, a);
            const char* env_val = std::getenv(var.c_str());
            if (!env_val || *env_val == '\0') {
                throw std::runtime_error(("token environment variable is unset or empty: " + var).c_str());
            }
            token = env_val;
            has_token_env = true;
        } else if (a == "--ca-cert") {
            if (is_local_remote_mgmt) throw std::runtime_error(("--ca-cert is not valid for " + op).c_str());
            if (!allow_token_env_flag) {
                throw std::runtime_error("--ca-cert is not supported over RPC");
            }
            if (!ca_cert_path.empty()) throw std::runtime_error("duplicate --ca-cert flag");
            ca_cert_path = next_val(i, a);
        } else if (a == "--client-cert") {
            if (is_local_remote_mgmt) throw std::runtime_error(("--client-cert is not valid for " + op).c_str());
            if (!allow_token_env_flag) {
                throw std::runtime_error("--client-cert is not supported over RPC");
            }
            if (!client_cert_path.empty()) throw std::runtime_error("duplicate --client-cert flag");
            client_cert_path = next_val(i, a);
        } else if (a == "--client-key") {
            if (is_local_remote_mgmt) throw std::runtime_error(("--client-key is not valid for " + op).c_str());
            if (!allow_token_env_flag) {
                throw std::runtime_error("--client-key is not supported over RPC");
            }
            if (!client_key_path.empty()) throw std::runtime_error("duplicate --client-key flag");
            client_key_path = next_val(i, a);
        } else if (a == "--expected-generation") {
            if (op != "fs-publish") throw std::runtime_error("--expected-generation is only valid for fs-publish");
            if (has_expected_gen) throw std::runtime_error("duplicate --expected-generation flag");
            const forkfs::String& v = next_val(i, a);
            has_expected_gen = true;
            if (v == "null") {
                expected_gen = std::nullopt;
            } else {
                auto parsed = rev_parse_u64_string(v);
                if (!parsed) throw std::runtime_error(("invalid --expected-generation: " + v).c_str());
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
        } else if (a == "--lazy") {
            if (op != "fs-pull") {
                throw std::runtime_error("--lazy is only valid for fs-pull");
            }
            lazy_mode = true;
        } else if (a == "--prefix") {
            if (op != "fs-remote-refs") throw std::runtime_error("--prefix is only valid for fs-remote-refs");
            if (!prefix.empty()) throw std::runtime_error("duplicate --prefix flag");
            prefix = next_val(i, a);
        } else if (a == "--by-id") {
            if (op != "fs-remote-history" && op != "fs-remote-ls" &&
                op != "fs-remote-stat" && op != "fs-remote-cat") {
                throw std::runtime_error(("--by-id is not valid for " + op).c_str());
            }
            by_id = true;
        } else if (a == "--lstat") {
            if (op != "fs-remote-stat") throw std::runtime_error("--lstat is only valid for fs-remote-stat");
            lstat_mode = true;
        } else if (a == "--offset") {
            if (op != "fs-remote-cat") throw std::runtime_error("--offset is only valid for fs-remote-cat");
            if (offset) throw std::runtime_error("duplicate --offset flag");
            const forkfs::String& v = next_val(i, a);
            auto parsed = rev_parse_u64_string(v);
            if (!parsed) throw std::runtime_error(("invalid --offset: " + v).c_str());
            offset = *parsed;
        } else if (a == "--length") {
            if (op != "fs-remote-cat") throw std::runtime_error("--length is only valid for fs-remote-cat");
            if (length) throw std::runtime_error("duplicate --length flag");
            const forkfs::String& v = next_val(i, a);
            auto parsed = rev_parse_u64_string(v);
            if (!parsed) throw std::runtime_error(("invalid --length: " + v).c_str());
            length = *parsed;
        } else if (a == "--limit") {
            if (op != "fs-remote-history" && op != "fs-remote-reflog") {
                throw std::runtime_error("--limit is only valid for fs-remote-history and fs-remote-reflog");
            }
            if (limit) throw std::runtime_error("duplicate --limit flag");
            const forkfs::String& v = next_val(i, a);
            auto parsed = rev_parse_u64_string(v);
            if (!parsed || *parsed == 0 || *parsed > 256) throw std::runtime_error(("invalid --limit (1..256): " + v).c_str());
            limit = *parsed;
        } else if (a == "--cursor") {
            if (op != "fs-remote-history" && op != "fs-remote-reflog") {
                throw std::runtime_error("--cursor is only valid for fs-remote-history and fs-remote-reflog");
            }
            if (!cursor.empty()) throw std::runtime_error("duplicate --cursor flag");
            cursor = next_val(i, a);
        } else if (a == "--at") {
            if (op != "fs-pull" && op != "fs-remote-history" && op != "fs-remote-ls" &&
                op != "fs-remote-stat" && op != "fs-remote-cat") {
                throw std::runtime_error(("--at is not valid for " + op).c_str());
            }
            if (has_at_flag) throw std::runtime_error("duplicate --at flag");
            at_timestamp = next_val(i, a);
            has_at_flag = true;
            if (!parse_rfc3339_utc(at_timestamp)) {
                throw std::runtime_error(("invalid RFC3339 UTC timestamp for --at: " + at_timestamp).c_str());
            }
        } else if (a == "--since") {
            if (op != "fs-remote-reflog") throw std::runtime_error("--since is only valid for fs-remote-reflog");
            if (has_since_flag) throw std::runtime_error("duplicate --since flag");
            since_ts = next_val(i, a);
            has_since_flag = true;
            if (!parse_rfc3339_utc(since_ts)) {
                throw std::runtime_error(("invalid RFC3339 UTC timestamp for --since: " + since_ts).c_str());
            }
        } else if (a == "--until") {
            if (op != "fs-remote-reflog") throw std::runtime_error("--until is only valid for fs-remote-reflog");
            if (has_until_flag) throw std::runtime_error("duplicate --until flag");
            until_ts = next_val(i, a);
            has_until_flag = true;
            if (!parse_rfc3339_utc(until_ts)) {
                throw std::runtime_error(("invalid RFC3339 UTC timestamp for --until: " + until_ts).c_str());
            }
        } else if (a == "--receipt-id") {
            if (op != "fs-remote-receipt") throw std::runtime_error("--receipt-id is only valid for fs-remote-receipt");
            if (!receipt_id.empty()) throw std::runtime_error("duplicate --receipt-id flag");
            receipt_id = next_val(i, a);
        } else if (a == "--ref") {
            if (op != "fs-remote-receipt") throw std::runtime_error("--ref is only valid for fs-remote-receipt");
            if (!receipt_ref.empty()) throw std::runtime_error("duplicate --ref flag");
            receipt_ref = next_val(i, a);
        } else if (a == "--request-id") {
            if (op != "fs-remote-receipt") throw std::runtime_error("--request-id is only valid for fs-remote-receipt");
            if (!receipt_request_id.empty()) throw std::runtime_error("duplicate --request-id flag");
            receipt_request_id = next_val(i, a);
        } else if (a.starts_with("--")) {
            throw std::runtime_error(("unknown flag: " + a).c_str());
        } else {
            positional.push_back(a);
        }
    }

    // Local named remote profile management (never stores bearer tokens).
    if (op == "fs-remote-set") {
        if (positional.size() != 2) {
            throw std::runtime_error("fs-remote-set requires NAME and ENDPOINT");
        }
        (void)rev_parse_http_endpoint(positional[1]);
        RemoteProfile prof = container.set_remote(positional[0], positional[1], repo_id);
        RevJson::Object out;
        out["name"] = prof.name;
        out["endpoint"] = prof.endpoint;
        out["repository_id"] = prof.repository_id;
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }
    if (op == "fs-remote-list") {
        if (!positional.empty()) {
            throw std::runtime_error("fs-remote-list takes no positional arguments");
        }
        auto remotes = container.list_remotes();
        RevJson::Array arr;
        arr.reserve(remotes.size());
        for (const auto& r : remotes) {
            RevJson::Object item;
            item["name"] = r.name;
            item["endpoint"] = r.endpoint;
            item["repository_id"] = r.repository_id;
            arr.emplace_back(std::move(item));
        }
        RevJson::Object out;
        out["remotes"] = RevJson(std::move(arr));
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }
    if (op == "fs-remote-remove") {
        if (positional.size() != 1) {
            throw std::runtime_error("fs-remote-remove requires NAME");
        }
        container.remove_remote(positional[0]);
        RevJson::Object out;
        out["removed"] = true;
        out["name"] = positional[0];
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }
    if (op == "fs-remote-backings") {
        if (!positional.empty()) {
            throw std::runtime_error("fs-remote-backings takes no positional arguments");
        }
        auto backings = container.list_remote_backings();
        RevJson::Array arr;
        arr.reserve(backings.size());
        for (const auto& [_, raw] : backings) {
            auto p = rev_parse_json_strict(raw);
            if (p.ok) arr.push_back(std::move(p.value));
        }
        RevJson::Object out;
        out["offline_complete"] = container.is_offline_complete();
        out["backings"] = RevJson(std::move(arr));
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }
    if (op == "fs-publish-list") {
        if (!positional.empty()) {
            throw std::runtime_error("fs-publish-list takes no positional arguments");
        }
        auto jobs = container.list_publish_jobs();
        RevJson::Array arr;
        arr.reserve(jobs.size());
        for (const auto& [_, raw] : jobs) {
            auto p = rev_parse_json_strict(raw);
            if (!p.ok) throw std::runtime_error(("corrupt publish job JSON: " + p.error).c_str());
            arr.push_back(std::move(p.value));
        }
        RevJson::Object out;
        out["jobs"] = RevJson(std::move(arr));
        out["active_publish_pins"] = forkfs::to_string(container.list_publish_pins().size());
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }
    if (op == "fs-publish-status") {
        if (positional.size() != 1) {
            throw std::runtime_error("fs-publish-status requires JOB_ID");
        }
        PublishJobRecord job = load_publish_job(container, positional[0]);
        RevJson::Object out = job.to_json().as_object();
        if (!job.receipt_id.empty()) {
            auto rraw = container.get_publish_receipt(job.receipt_id, publish_receipt_scope(job));
            if (!rraw) rraw = container.get_publish_receipt(job.receipt_id);
            if (rraw) {
                auto rp = rev_parse_json_strict(*rraw);
                if (rp.ok) out["receipt"] = std::move(rp.value);
            }
        }
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }
    if (op == "fs-publish-receipts") {
        if (!positional.empty()) {
            throw std::runtime_error("fs-publish-receipts takes no positional arguments");
        }
        auto receipts = container.list_publish_receipts();
        RevJson::Array arr;
        arr.reserve(receipts.size());
        for (const auto& [_, raw] : receipts) {
            auto p = rev_parse_json_strict(raw);
            if (!p.ok) throw std::runtime_error(("corrupt publish receipt JSON: " + p.error).c_str());
            arr.push_back(std::move(p.value));
        }
        RevJson::Object out;
        out["receipts"] = RevJson(std::move(arr));
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }

    // For fs-publish-resume and fs-publish-cancel, always preserve the persisted job destination
    // rather than silently following a modified named remote profile.
    std::optional<PublishJobRecord> saved_job;
    if (op == "fs-publish-resume" || op == "fs-publish-cancel") {
        if (positional.size() != 1) {
            throw std::runtime_error((op + " requires JOB_ID").c_str());
        }
        saved_job = load_publish_job(container, positional[0]);
        if (!has_remote_flag && !has_endpoint_flag) {
            endpoint = saved_job->endpoint;
            if (endpoint.empty() && !saved_job->remote_name.empty()) {
                if (auto prof = container.get_remote(saved_job->remote_name)) {
                    endpoint = prof->endpoint;
                    if (!has_repo_id_flag && saved_job->repository_id.empty()) repo_id = prof->repository_id;
                }
            }
        }
        if (!has_repo_id_flag && !saved_job->repository_id.empty()) {
            repo_id = saved_job->repository_id;
        }
    }

    // Resolve remote profile -> explicit flags -> environment fallbacks -> container repository_id.
    if (has_remote_flag && has_endpoint_flag) {
        throw std::runtime_error((op + " accepts either --remote NAME or --endpoint URL, not both").c_str());
    }
    if (has_remote_flag) {
        auto prof = container.get_remote(remote_name);
        if (!prof) {
            throw std::runtime_error(("remote not found: " + remote_name).c_str());
        }
        if (saved_job) {
            const bool ep_mismatch = !saved_job->endpoint.empty() &&
                                     normalize_endpoint(prof->endpoint) != normalize_endpoint(saved_job->endpoint);
            const bool repo_mismatch =
                !has_repo_id_flag && !saved_job->repository_id.empty() && prof->repository_id != saved_job->repository_id;
            if (ep_mismatch || repo_mismatch) {
                throw std::runtime_error((
                    op + ": remote '" + remote_name +
                    "' no longer matches publish job's persisted destination (" + saved_job->endpoint +
                    ", repo " + saved_job->repository_id +
                    "); omit --remote to use the persisted destination, or start a new fs-publish").c_str());
            }
        }
        endpoint = prof->endpoint;
        if (!has_repo_id_flag) repo_id = prof->repository_id;
    }
    if (saved_job) {
        forkfs::String norm_ep = normalize_endpoint(endpoint);
        forkfs::String norm_saved_ep = normalize_endpoint(saved_job->endpoint);
        if (has_endpoint_flag && !norm_saved_ep.empty() && norm_ep != norm_saved_ep) {
            throw std::runtime_error((
                op + ": --endpoint '" + endpoint +
                "' does not match publish job's persisted destination (" + saved_job->endpoint +
                "); omit --endpoint to use the persisted destination, or start a new fs-publish").c_str());
        }
        if (has_repo_id_flag && !saved_job->repository_id.empty() && repo_id != saved_job->repository_id) {
            throw std::runtime_error((
                op + ": --repo-id '" + repo_id +
                "' does not match publish job's persisted repository_id (" + saved_job->repository_id +
                "); omit --repo-id to use the persisted destination, or start a new fs-publish").c_str());
        }
    }
    if (allow_token_env_flag) {
        if (endpoint.empty()) {
            if (const char* env_ep = std::getenv("FORKFS_REVISION_ENDPOINT"); env_ep && *env_ep != '\0') {
                endpoint = env_ep;
            }
        }
        if (repo_id.empty()) {
            if (const char* env_repo = std::getenv("FORKFS_REVISION_REPO"); env_repo && *env_repo != '\0') {
                repo_id = env_repo;
            }
        }
        if (!has_token && !has_token_env) {
            if (const char* env_tok = std::getenv("FORKFS_REVISION_TOKEN"); env_tok && *env_tok != '\0') {
                token = env_tok;
            }
        }
        if (ca_cert_path.empty()) {
            if (const char* env_ca = std::getenv("FORKFS_CA_CERT"); env_ca && *env_ca != '\0') {
                ca_cert_path = env_ca;
            }
        }
        if (client_cert_path.empty()) {
            if (const char* env_cc = std::getenv("FORKFS_CLIENT_CERT"); env_cc && *env_cc != '\0') {
                client_cert_path = env_cc;
            }
        }
        if (client_key_path.empty()) {
            if (const char* env_ck = std::getenv("FORKFS_CLIENT_KEY"); env_ck && *env_ck != '\0') {
                client_key_path = env_ck;
            }
        }
    }
    if (op == "fs-publish-cancel") {
        std::unique_ptr<RemoteRevisionProvider> opt_remote;
        if (!endpoint.empty()) {
            RemoteServiceConfig cancel_cfg;
            cancel_cfg.endpoint = endpoint;
            cancel_cfg.repository_id = repo_id.empty() ? container.repository_id() : repo_id;
            cancel_cfg.bearer_token = token;
            cancel_cfg.ca_cert_path = ca_cert_path;
            cancel_cfg.client_cert_path = client_cert_path;
            cancel_cfg.client_key_path = client_key_path;
            cancel_cfg.max_retries = 0;
            cancel_cfg.connect_timeout_ms = 2000;
            cancel_cfg.io_timeout_ms = 5000;
            try {
                opt_remote = std::make_unique<RemoteRevisionProvider>(std::move(cancel_cfg));
            } catch (...) {
            }
        }
        auto cancelled = RemoteRevisionProvider::cancel_publish_job(container, positional[0], opt_remote.get());
        return rev_serialize_json(cancelled.to_json()) + "\n";
    }

    if (endpoint.empty()) {
        throw std::runtime_error((op + " requires --remote NAME or --endpoint URL").c_str());
    }
    if (repo_id.empty()) {
        repo_id = container.repository_id();
    }

    RemoteServiceConfig cfg;
    cfg.endpoint = std::move(endpoint);
    cfg.repository_id = std::move(repo_id);
    cfg.bearer_token = std::move(token);
    cfg.ca_cert_path = std::move(ca_cert_path);
    cfg.client_cert_path = std::move(client_cert_path);
    cfg.client_key_path = std::move(client_key_path);

    RemoteRevisionProvider remote(std::move(cfg));

    if (op == "fs-publish-resume") {
        LocalRevisionProvider local(container);
        return remote.resume_publish_job(local, positional[0]).to_json();
    }

    auto resolve_selector = [&](const forkfs::String& sel) -> ObjectId {
        if (by_id) {
            if (has_at_flag) throw std::runtime_error("cannot combine --by-id with --at");
            auto parsed = rev_hex_decode_32(sel);
            if (!parsed) throw std::runtime_error(("invalid 64-hex revision_id: " + sel).c_str());
            return *parsed;
        }
        if (has_at_flag) {
            auto head = remote.resolve_ref_at(sel, at_timestamp);
            if (!head) {
                throw RevisionServiceError(404, "NOT_FOUND",
                                           "remote ref '" + sel + "' had no state at " + at_timestamp, false);
            }
            return head->revision_id;
        }
        auto head = remote.resolve_ref(sel);
        if (!head) {
            throw RevisionServiceError(404, "NOT_FOUND", "remote ref not found: " + sel, false);
        }
        return head->revision_id;
    };

    if (op == "fs-remote-status") {
        if (!positional.empty()) {
            throw std::runtime_error("fs-remote-status takes no positional arguments");
        }
        return rev_serialize_json(remote.get_capabilities_json()) + "\n";
    }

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
            r["generation"] = forkfs::to_string(ref.generation);
            r["updated_at"] = ref.updated_at;
            r["publisher"] = ref.publisher;
            r["durability"] = ref.durability;
            arr.emplace_back(std::move(r));
        }
        RevJson::Object out;
        out["refs"] = RevJson(std::move(arr));
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }

    if (op == "fs-remote-reflog") {
        if (positional.size() != 1) {
            throw std::runtime_error("fs-remote-reflog requires REF");
        }
        auto page = remote.get_reflog_page(positional[0],
                                           static_cast<size_t>(limit.value_or(64)),
                                           cursor, since_ts, until_ts);
        RevJson::Array arr;
        arr.reserve(page.items.size());
        for (const auto& item : page.items) {
            RevJson::Object e;
            e["generation"] = forkfs::to_string(item.generation);
            e["action"] = item.action;
            e["revision_id"] = (item.revision_id != ObjectId{}) ? RevJson(rev_hex_encode(item.revision_id)) : RevJson(nullptr);
            e["manifest_id"] = (item.manifest_id != ObjectId{}) ? RevJson(rev_hex_encode(item.manifest_id)) : RevJson(nullptr);
            e["previous_revision_id"] =
                (item.previous_revision_id != ObjectId{}) ? RevJson(rev_hex_encode(item.previous_revision_id)) : RevJson(nullptr);
            e["publisher"] = item.publisher;
            e["timestamp"] = item.timestamp;
            e["receipt_id"] = item.receipt_id.empty() ? RevJson(nullptr) : RevJson(item.receipt_id);
            e["available"] = item.available;
            arr.emplace_back(std::move(e));
        }
        RevJson::Object out;
        out["ref"] = page.ref;
        out["items"] = RevJson(std::move(arr));
        out["next_cursor"] = page.next_cursor.empty() ? RevJson(nullptr) : RevJson(page.next_cursor);
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }

    if (op == "fs-remote-history") {
        if (positional.size() != 1) {
            throw std::runtime_error("fs-remote-history requires REF (or REVISION_ID with --by-id)");
        }
        ObjectId tip = resolve_selector(positional[0]);
        auto page = remote.get_ancestry_page(tip, static_cast<size_t>(limit.value_or(64)), cursor);
        RevJson::Array arr;
        arr.reserve(page.items.size());
        for (const auto& item : page.items) {
            RevJson::Object e;
            e["revision_id"] = rev_hex_encode(item.revision_id);
            if (item.manifest_id != ObjectId{}) e["manifest_id"] = rev_hex_encode(item.manifest_id);
            if (item.parent_revision_id != ObjectId{}) {
                e["parent_revision_id"] = rev_hex_encode(item.parent_revision_id);
            } else {
                e["parent_revision_id"] = RevJson(nullptr);
            }
            e["source_sequence"] = forkfs::to_string(item.source_sequence);
            e["object_count"] = forkfs::to_string(item.object_count);
            e["payload_bytes"] = forkfs::to_string(item.payload_bytes);
            if (!item.verified_at.empty()) e["verified_at"] = item.verified_at;
            arr.emplace_back(std::move(e));
        }
        RevJson::Object out;
        out["tip_revision_id"] = rev_hex_encode(tip);
        out["items"] = RevJson(std::move(arr));
        if (page.next_cursor.empty()) {
            out["next_cursor"] = RevJson(nullptr);
        } else {
            out["next_cursor"] = page.next_cursor;
        }
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }

    if (op == "fs-remote-receipt") {
        if (!positional.empty()) {
            throw std::runtime_error("fs-remote-receipt takes no positional arguments");
        }
        bool by_rcpt = !receipt_id.empty();
        bool by_req = !receipt_ref.empty() || !receipt_request_id.empty();
        if (by_rcpt == by_req) {
            throw std::runtime_error("fs-remote-receipt requires either --receipt-id ID or (--ref REF --request-id ID)");
        }
        std::optional<PublishReceipt> rc;
        if (by_rcpt) {
            rc = remote.get_receipt_by_id(receipt_id);
        } else {
            if (receipt_ref.empty() || receipt_request_id.empty()) {
                throw std::runtime_error("fs-remote-receipt requires both --ref and --request-id");
            }
            rc = remote.get_receipt_by_request(receipt_ref, receipt_request_id);
        }
        if (!rc) {
            throw RevisionServiceError(404, "NOT_FOUND", "remote publish receipt not found", false);
        }
        return rev_serialize_json(receipt_to_json_obj(*rc)) + "\n";
    }

    if (op == "fs-remote-ls") {
        if (positional.size() != 2) {
            throw std::runtime_error("fs-remote-ls requires REF_OR_REV and PATH");
        }
        ObjectId rev_id = resolve_selector(positional[0]);
        RemoteTreeReader reader(remote, rev_id);
        auto names = reader.list_dir(positional[1]);
        forkfs::String out;
        const size_t max_out = allow_token_env_flag ? (16 * 1024 * 1024) : (768 * 1024);
        for (const auto& name : names) {
            if (out.size() + name.size() + 1 > max_out) {
                throw std::runtime_error("remote directory listing exceeds maximum output size");
            }
            out += name;
            out += '\n';
        }
        return out;
    }

    if (op == "fs-remote-stat") {
        if (positional.size() != 2) {
            throw std::runtime_error("fs-remote-stat requires REF_OR_REV and PATH");
        }
        ObjectId rev_id = resolve_selector(positional[0]);
        RemoteTreeReader reader(remote, rev_id);
        auto n = reader.stat(positional[1], !lstat_mode);
        auto st = reader.stats();
        RevJson::Object out;
        out["revision_id"] = rev_hex_encode(rev_id);
        out["inode_id"] = n.inode_id;
        out["directory"] = n.directory;
        out["symlink"] = n.symlink;
        out["chunked"] = n.chunked;
        out["fifo"] = n.fifo;
        out["socket"] = n.socket;
        out["mode"] = forkfs::to_string(n.mode);
        out["links"] = forkfs::to_string(n.links);
        out["size"] = forkfs::to_string(n.size);
        out["flags"] = forkfs::to_string(n.flags);
        out["modified_ns"] = forkfs::to_string(n.modified_ns);
        out["changed_ns"] = forkfs::to_string(n.changed_ns);
        out["accessed_ns"] = forkfs::to_string(n.accessed_ns);
        out["birth_ns"] = forkfs::to_string(n.birth_ns);
        if (n.symlink && lstat_mode) {
            out["symlink_target"] = n.symlink_target;
        }
        RevJson::Object cache_obj;
        cache_obj["remote_fetches"] = forkfs::to_string(st.remote_fetches);
        cache_obj["cache_hits"] = forkfs::to_string(st.cache_hits);
        out["cache_stats"] = RevJson(std::move(cache_obj));
        return rev_serialize_json(RevJson(std::move(out))) + "\n";
    }

    if (op == "fs-remote-cat") {
        if (positional.size() != 2) {
            throw std::runtime_error("fs-remote-cat requires REF_OR_REV and PATH");
        }
        ObjectId rev_id = resolve_selector(positional[0]);
        RemoteTreeReader reader(remote, rev_id);
        // Keep RPC responses strictly below the 1 MiB RPC frame cap; CLI allows up to 16 MiB per read.
        const size_t max_bytes = allow_token_env_flag ? (16 * 1024 * 1024) : (512 * 1024);
        Bytes data = reader.read_file(positional[1], offset.value_or(0), length, max_bytes);
        return forkfs::String(reinterpret_cast<const char*>(data.data()), data.size());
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
        opts.remote_name = has_remote_flag ? remote_name : "";
        return remote.publish_revision(local, opts).to_json();
    }

    // fs-pull or fs-hydrate
    if (positional.size() != 2) {
        throw std::runtime_error((op + " requires " +
                                 (op == "fs-pull" ? "REF" : "REVISION_ID") +
                                 " and LOCAL_REVISION_NAME").c_str());
    }
    PullOptions opts;
    opts.ref_or_revision = positional[0];
    opts.by_id = (op == "fs-hydrate");
    opts.at_timestamp = std::move(at_timestamp);
    opts.local_revision_name = positional[1];
    opts.fork_world_name = std::move(fork_world);
    if (lazy_mode) {
        auto tiered = TieredRevisionService::create(container, remote.config(),
                                                    has_remote_flag ? remote_name : "");
        auto json = tiered->pull_lazy(opts).to_json();
        if (auto attached = container.remote_source()) {
            attached->refresh_backings();
        }
        return json;
    }
    LocalRevisionProvider local(container);
    return remote.pull_revision(local, opts).to_json();
}

} // namespace forkfs
