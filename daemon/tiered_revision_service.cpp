#include "tiered_revision_service.h"
#include "namespace.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <deque>
#include <set>
#include <stdexcept>
#include <system_error>

namespace forkfs {
namespace {

const forkfs::String kFsPrefix("\0forkfs/", 8);
const forkfs::String kChunkPrefix = kFsPrefix + "chunk/";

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

std::chrono::steady_clock::time_point compute_next_renew(std::optional<int64_t> expires_epoch,
                                                         int64_t default_lease_seconds) {
    int64_t ttl = std::max<int64_t>(10, default_lease_seconds);
    if (expires_epoch) {
        int64_t now_sys = static_cast<int64_t>(std::time(nullptr));
        int64_t rem = *expires_epoch - now_sys;
        if (rem > 4) ttl = rem;
        else ttl = 2;
    }
    int64_t renew_in = std::max<int64_t>(1, (ttl * 2) / 3);
    return std::chrono::steady_clock::now() + std::chrono::seconds(renew_in);
}

} // namespace

forkfs::String LazyPullResult::to_json() const {
    RevJson::Object o;
    o["revision_id"] = rev_hex_encode(revision_id);
    o["local_revision"] = local_revision;
    if (!forked_world.empty()) o["forked_world"] = forked_world;
    o["metadata_objects_imported"] = forkfs::to_string(metadata_objects_imported);
    o["metadata_bytes_imported"] = forkfs::to_string(metadata_bytes_imported);
    o["deferred_chunk_objects"] = forkfs::to_string(deferred_chunk_objects);
    o["deferred_chunk_bytes"] = forkfs::to_string(deferred_chunk_bytes);
    o["offline_complete"] = offline_complete;
    return rev_serialize_json(RevJson(std::move(o))) + "\n";
}

std::shared_ptr<TieredRevisionService> TieredRevisionService::create(Container& container,
                                                                     RemoteServiceConfig remote_cfg,
                                                                     forkfs::String remote_name) {
    return std::shared_ptr<TieredRevisionService>(
        new TieredRevisionService(container, std::move(remote_cfg), std::move(remote_name)));
}

TieredRevisionService::TieredRevisionService(Container& container,
                                             RemoteServiceConfig remote_cfg,
                                             forkfs::String remote_name)
    : container_(container),
      remote_(std::move(remote_cfg)),
      remote_name_(std::move(remote_name)) {}

TieredRevisionService::~TieredRevisionService() {
    std::thread to_join;
    {
        std::lock_guard lock(mu_);
        attached_ = false;
        stop_renew_ = true;
        renew_cv_.notify_all();
        to_join = std::move(renew_thread_);
    }
    if (to_join.joinable()) to_join.join();
    release_all_pins_best_effort();
}

TieredRevisionService::BackingSnapshot TieredRevisionService::read_backing_snapshot_unlocked() const {
    // Acquire ONLY Container::mutex_ (never mu_) to preserve strict lock order: Container::mutex_ -> mu_.
    // Reads both headers and shards plus journal sequence under one Container::mutex_ lock.
    BackingSnapshot snap;
    const forkfs::String h("\0forkfs-history/", 16);
    const forkfs::String hdr_pfx = h + "remote_backing/";
    const forkfs::String shd_pfx = h + "remote_backing_shard/";

    std::lock_guard clock(container_.mutex_);
    snap.journal_sequence = container_.journal_->sequence();
    for (const auto& hdr_key : container_.journal_->keys(hdr_pfx)) {
        forkfs::String rhex = hdr_key.substr(hdr_pfx.size());
        auto rev_opt = rev_hex_decode_32(rhex);
        if (!rev_opt) continue;
        auto hraw = container_.journal_->get(hdr_key);
        forkfs::String hs(hraw.begin(), hraw.end());
        if (hs.size() <= 9 || !hs.starts_with("FFRBAK01\n")) continue;
        auto parsed = rev_parse_json_strict(hs.substr(9));
        if (parsed.ok && parsed.value.is_object()) {
            auto rit = parsed.value.as_object().find("repository_id");
            if (rit != parsed.value.as_object().end() && rit->second.is_string() &&
                !remote_.config().repository_id.empty() &&
                rit->second.as_string() != remote_.config().repository_id) {
                continue;
            }
        }
        snap.active_revisions.insert(*rev_opt);
        const forkfs::String rev_shd_pfx = shd_pfx + rhex + "/";
        for (const auto& sk : container_.journal_->keys(rev_shd_pfx)) {
            auto raw = container_.journal_->get(sk);
            if (raw.size() < 12 || std::memcmp(raw.data(), "FFRSHD01", 8) != 0) continue;
            uint32_t cnt = load_le32(raw.data() + 8);
            if (raw.size() != 12 + static_cast<size_t>(cnt) * 36) continue;
            size_t pos = 12;
            for (uint32_t i = 0; i < cnt; ++i) {
                ObjectId oid{};
                std::memcpy(oid.data(), raw.data() + pos, 32);
                snap.object_to_revision[oid] = *rev_opt;
                pos += 36;
            }
        }
    }
    return snap;
}

void TieredRevisionService::acquire_pin_unlocked(const std::vector<ObjectId>& revs,
                                                 const forkfs::String& reason,
                                                 PinEntry& out) {
    ServiceLimits lim = remote_.negotiate_capabilities();
    out.revisions = revs;
    out.pin_id.clear();
    out.read_only_fallback = false;
    try {
        auto [pid, exp] = remote_.create_pin_with_expiry(revs, reason);
        out.pin_id = std::move(pid);
        out.next_renew = compute_next_renew(exp, lim.default_lease_seconds);
    } catch (const RevisionServiceError& e) {
        if (e.code == "STORAGE_READ_ONLY") {
            out.read_only_fallback = true;
            out.next_renew = std::chrono::steady_clock::now() + std::chrono::hours(24);
            return;
        }
        throw;
    }
}

void TieredRevisionService::attach() {
    std::vector<ObjectId> to_pin;
    {
        std::lock_guard rlock(refresh_mu_);
        {
            std::lock_guard lock(mu_);
            if (attached_) return;
        }
        // Read persisted backings WITHOUT holding mu_ to respect refresh_mu_ -> Container::mutex_ -> mu_.
        BackingSnapshot snap = read_backing_snapshot_unlocked();
        {
            std::lock_guard lock(mu_);
            if (attached_) return;
            object_to_revision_ = std::move(snap.object_to_revision);
            applied_backing_seq_ = snap.journal_sequence;
            has_applied_backing_seq_ = true;
            for (const auto& rev_id : snap.active_revisions) {
                if (!rev_pins_.contains(rev_id)) {
                    PinEntry pe;
                    pe.revisions = {rev_id};
                    rev_pins_[rev_id] = std::move(pe);
                }
            }
            for (const auto& [rev_id, _] : rev_pins_) to_pin.push_back(rev_id);
            attached_ = true;
            stop_renew_ = false;
        }
    }

    // Best-effort initial pin acquisition (if remote is currently offline, attach still succeeds
    // so cached reads work offline, and renewal_loop retries pin acquisition with bounded backoff).
    for (const auto& rev_id : to_pin) {
        try {
            PinEntry pe;
            acquire_pin_unlocked({rev_id}, "fork_lazy", pe);
            install_pin_entry(rev_id, std::move(pe), true);
        } catch (const std::exception& e) {
            schedule_pin_backoff(rev_id, "", e.what());
        }
    }

    container_.set_remote_source(shared_from_this());

    std::lock_guard lock(mu_);
    renew_thread_ = std::thread(&TieredRevisionService::renewal_loop, this);
}

void TieredRevisionService::refresh_backings() {
    std::vector<ObjectId> newly_backed;
    std::vector<forkfs::String> stale_pins;
    {
        // Serialize snapshot capture + installation under refresh_mu_ (strict lock order:
        // refresh_mu_ -> Container::mutex_ -> mu_) and reject any stale journal_sequence so
        // concurrent refreshes can never replace newer mappings with an older snapshot.
        std::lock_guard rlock(refresh_mu_);
        {
            std::lock_guard lock(mu_);
            if (!attached_) return;
        }
        BackingSnapshot snap = read_backing_snapshot_unlocked();
        {
            std::lock_guard lock(mu_);
            if (!attached_) return;
            if (has_applied_backing_seq_ && snap.journal_sequence < applied_backing_seq_) {
                return;
            }
            applied_backing_seq_ = snap.journal_sequence;
            has_applied_backing_seq_ = true;

            object_to_revision_ = std::move(snap.object_to_revision);

            for (auto it = rev_pins_.begin(); it != rev_pins_.end();) {
                if (!snap.active_revisions.contains(it->first)) {
                    if (!it->second.pin_id.empty()) stale_pins.push_back(it->second.pin_id);
                    it = rev_pins_.erase(it);
                } else {
                    ++it;
                }
            }
            for (const auto& rev_id : snap.active_revisions) {
                if (!rev_pins_.contains(rev_id) ||
                    (rev_pins_[rev_id].pin_id.empty() && !rev_pins_[rev_id].read_only_fallback)) {
                    PinEntry pe;
                    pe.revisions = {rev_id};
                    rev_pins_[rev_id] = std::move(pe);
                    newly_backed.push_back(rev_id);
                }
            }
        }
    }

    for (const auto& pid : stale_pins) {
        try {
            remote_.release_pin(pid);
        } catch (...) {
        }
    }
    for (const auto& rev_id : newly_backed) {
        try {
            PinEntry pe;
            acquire_pin_unlocked({rev_id}, "fork_lazy", pe);
            install_pin_entry(rev_id, std::move(pe), true);
        } catch (const std::exception& e) {
            schedule_pin_backoff(rev_id, "", e.what());
        }
    }
    renew_cv_.notify_all();
}

void TieredRevisionService::detach() {
    std::thread to_join;
    {
        std::lock_guard lock(mu_);
        if (!attached_) return;
        attached_ = false;
        stop_renew_ = true;
        renew_cv_.notify_all();
        to_join = std::move(renew_thread_);
    }
    if (to_join.joinable()) to_join.join();
    if (container_.remote_source().get() == this) {
        container_.set_remote_source(nullptr);
    }
    release_all_pins_best_effort();
}

void TieredRevisionService::release_all_pins_best_effort() {
    std::vector<forkfs::String> pin_ids;
    {
        std::lock_guard lock(mu_);
        for (auto& [_, pe] : rev_pins_) {
            if (!pe.pin_id.empty()) {
                pin_ids.push_back(pe.pin_id);
                pe.pin_id.clear();
            }
        }
    }
    for (const auto& pid : pin_ids) {
        try {
            remote_.release_pin(pid);
        } catch (...) {
        }
    }
}

void TieredRevisionService::install_pin_entry(const ObjectId& rev_id,
                                              PinEntry pe,
                                              bool require_existing) {
    forkfs::String to_release;
    {
        std::lock_guard lock(mu_);
        auto it = rev_pins_.find(rev_id);
        if (require_existing && it == rev_pins_.end()) {
            to_release = pe.pin_id;
        } else {
            if (it != rev_pins_.end() && !it->second.pin_id.empty() && it->second.pin_id != pe.pin_id) {
                to_release = it->second.pin_id;
            }
            rev_pins_[rev_id] = std::move(pe);
        }
    }
    if (!to_release.empty()) {
        try {
            remote_.release_pin(to_release);
        } catch (...) {
        }
    }
}

void TieredRevisionService::schedule_pin_backoff(const ObjectId& rev_id,
                                                 const forkfs::String& expected_pin_id,
                                                 const forkfs::String& err) {
    std::lock_guard lk(mu_);
    last_error_ = err;
    auto it = rev_pins_.find(rev_id);
    if (it != rev_pins_.end() && it->second.pin_id == expected_pin_id) {
        it->second.renew_failures = std::min<uint32_t>(it->second.renew_failures + 1, 6);
        int64_t delay_s = std::min<int64_t>(1LL << it->second.renew_failures, 60LL);
        it->second.next_renew = std::chrono::steady_clock::now() + std::chrono::seconds(delay_s);
    }
}

void TieredRevisionService::renewal_loop() {
    std::unique_lock lock(mu_);
    while (!stop_renew_) {
        auto now = std::chrono::steady_clock::now();
        auto next_wake = now + std::chrono::seconds(5);
        std::vector<std::pair<ObjectId, forkfs::String>> due;
        for (const auto& [rev_id, pe] : rev_pins_) {
            if (pe.read_only_fallback) continue;
            if (pe.next_renew <= now) {
                due.emplace_back(rev_id, pe.pin_id);
            } else if (pe.next_renew < next_wake) {
                next_wake = pe.next_renew;
            }
        }
        if (due.empty()) {
            renew_cv_.wait_until(lock, next_wake, [&] { return stop_renew_; });
            continue;
        }
        lock.unlock();
        for (const auto& [rev_id, pid] : due) {
            if (pid.empty()) {
                try {
                    PinEntry fresh;
                    acquire_pin_unlocked({rev_id}, "fork_lazy", fresh);
                    install_pin_entry(rev_id, std::move(fresh), true);
                } catch (const std::exception& re) {
                    schedule_pin_backoff(rev_id, "", re.what());
                }
                continue;
            }
            try {
                ServiceLimits lim = remote_.negotiate_capabilities();
                auto exp = remote_.renew_pin_with_expiry(pid);
                std::lock_guard lk(mu_);
                auto it = rev_pins_.find(rev_id);
                if (it != rev_pins_.end() && it->second.pin_id == pid) {
                    it->second.renew_failures = 0;
                    it->second.next_renew = compute_next_renew(exp, lim.default_lease_seconds);
                }
            } catch (const RevisionServiceError& e) {
                if (e.code == "PIN_EXPIRED" || e.http_status == 404 || e.http_status == 410) {
                    try {
                        PinEntry fresh;
                        acquire_pin_unlocked({rev_id}, "fork_lazy", fresh);
                        install_pin_entry(rev_id, std::move(fresh), true);
                    } catch (const std::exception& re) {
                        schedule_pin_backoff(rev_id, pid, re.what());
                    }
                } else {
                    schedule_pin_backoff(rev_id, pid, e.what());
                }
            } catch (const std::exception& e) {
                schedule_pin_backoff(rev_id, pid, e.what());
            }
        }
        lock.lock();
    }
}

std::optional<Bytes> TieredRevisionService::fetch_object(const ObjectId& id) {
    // 1. Check isolated ReadCache FIRST (succeeds 100% offline!).
    if (auto cached = remote_.read_cache().try_get(id)) {
        cache_hits_.fetch_add(1, std::memory_order_relaxed);
        return *cached;
    }
    cache_misses_.fetch_add(1, std::memory_order_relaxed);

    // 2. Determine owning remote revision and active pin/scope.
    ObjectId rev_id{};
    forkfs::String pin_id;
    bool ro_fallback = false;
    {
        std::lock_guard lock(mu_);
        auto oit = object_to_revision_.find(id);
        if (oit == object_to_revision_.end()) {
            return std::nullopt;
        }
        rev_id = oit->second;
        if (auto pit = rev_pins_.find(rev_id); pit != rev_pins_.end()) {
            pin_id = pit->second.pin_id;
            ro_fallback = pit->second.read_only_fallback;
        }
    }

    // 3. Ensure pin exists if not in read-only fallback mode.
    if (pin_id.empty() && !ro_fallback) {
        try {
            PinEntry pe;
            acquire_pin_unlocked({rev_id}, "fork_lazy", pe);
            pin_id = pe.pin_id;
            ro_fallback = pe.read_only_fallback;
            install_pin_entry(rev_id, std::move(pe), false);
        } catch (const std::exception& e) {
            remote_errors_.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard lock(mu_);
                last_error_ = e.what();
            }
            throw std::system_error(EIO, std::generic_category(),
                                    (forkfs::String("REMOTE_UNAVAILABLE: ") + e.what()).c_str());
        }
    }

    // 4. Fetch through ReadCache singleflight + verified FFPK0001 batch-get (retry once on 410 PIN_EXPIRED).
    for (int attempt = 0; attempt < 2; ++attempt) {
        forkfs::String scope_kind = (!pin_id.empty() && !ro_fallback) ? "pin" : "revision";
        forkfs::String scope_id = (!pin_id.empty() && !ro_fallback) ? pin_id : rev_hex_encode(rev_id);
        try {
            Bytes data = remote_.get_object_scoped(scope_kind, scope_id, id);
            remote_fetches_.fetch_add(1, std::memory_order_relaxed);
            return data;
        } catch (const RevisionServiceError& e) {
            if (attempt == 0 && scope_kind == "pin" && (e.code == "PIN_EXPIRED" || e.http_status == 410)) {
                try {
                    PinEntry pe;
                    acquire_pin_unlocked({rev_id}, "fork_lazy", pe);
                    pin_id = pe.pin_id;
                    ro_fallback = pe.read_only_fallback;
                    install_pin_entry(rev_id, std::move(pe), false);
                    continue;
                } catch (...) {
                }
            }
            remote_errors_.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard lock(mu_);
                last_error_ = e.what();
            }
            throw std::system_error(EIO, std::generic_category(),
                                    (forkfs::String("REMOTE_UNAVAILABLE: ") + e.what()).c_str());
        } catch (const std::exception& e) {
            remote_errors_.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard lock(mu_);
                last_error_ = e.what();
            }
            throw std::system_error(EIO, std::generic_category(),
                                    (forkfs::String("REMOTE_UNAVAILABLE: ") + e.what()).c_str());
        }
    }

    throw std::system_error(EIO, std::generic_category(), "REMOTE_UNAVAILABLE: exhausted remote fetch retries");
}

RemoteTierStats TieredRevisionService::stats() const {
    RemoteTierStats s;
    std::lock_guard lock(mu_);
    s.attached = attached_;
    s.cache_hits = cache_hits_.load(std::memory_order_relaxed);
    s.cache_misses = cache_misses_.load(std::memory_order_relaxed);
    s.remote_fetches = remote_fetches_.load(std::memory_order_relaxed);
    s.remote_errors = remote_errors_.load(std::memory_order_relaxed);
    s.cache_bytes = remote_.read_cache().stats().bytes_used;
    for (const auto& [_, pe] : rev_pins_) {
        if (!pe.pin_id.empty()) ++s.active_pins;
    }
    s.last_error = last_error_;
    return s;
}

bool TieredRevisionService::serves_remote(const forkfs::String& endpoint,
                                          const forkfs::String& repository_id) const {
    auto norm_ep = [](forkfs::String ep) {
        while (!ep.empty() && ep.back() == '/') ep.pop_back();
        return ep;
    };
    if (!remote_.config().repository_id.empty() && !repository_id.empty() &&
        remote_.config().repository_id != repository_id) {
        return false;
    }
    if (!remote_.config().endpoint.empty() && !endpoint.empty() &&
        norm_ep(remote_.config().endpoint) != norm_ep(endpoint)) {
        return false;
    }
    return true;
}

LazyPullResult TieredRevisionService::pull_lazy(const PullOptions& opts) {
    if (opts.local_revision_name.empty()) {
        throw std::runtime_error("lazy pull requires non-empty local_revision_name");
    }
    if (auto attached = container_.remote_source();
        attached && attached.get() != this &&
        !attached->serves_remote(remote_.config().endpoint, remote_.config().repository_id)) {
        throw std::runtime_error((
            "cannot perform lazy pull from remote (" + remote_.config().endpoint + ", repo " +
            remote_.config().repository_id +
            "): container is attached to a different Revision Service; omit --lazy for an offline-complete pull").c_str());
    }

    const ServiceLimits limits = remote_.negotiate_capabilities();

    // 1. Resolve target revision_id (supports ref, --at PITR, or --by-id).
    ObjectId target_rev{};
    if (opts.by_id) {
        if (!opts.at_timestamp.empty()) {
            throw std::runtime_error("cannot combine --by-id with --at");
        }
        auto parsed = rev_hex_decode_32(opts.ref_or_revision);
        if (!parsed) throw std::runtime_error(("invalid 64-hex revision_id: " + opts.ref_or_revision).c_str());
        target_rev = *parsed;
    } else if (!opts.at_timestamp.empty()) {
        auto head = remote_.resolve_ref_at(opts.ref_or_revision, opts.at_timestamp);
        if (!head) {
            throw RevisionServiceError(404, "NOT_FOUND",
                                       "remote ref '" + opts.ref_or_revision + "' had no state at " + opts.at_timestamp,
                                       false);
        }
        target_rev = head->revision_id;
    } else {
        auto head = remote_.resolve_ref(opts.ref_or_revision);
        if (!head) {
            throw RevisionServiceError(404, "NOT_FOUND", "remote ref not found: " + opts.ref_or_revision, false);
        }
        target_rev = head->revision_id;
    }

    forkfs::String pin_reason = opts.fork_world_name.empty() ? "mount_ro" : "fork_lazy";
    PinEntry pe;
    acquire_pin_unlocked({target_rev}, pin_reason, pe);
    forkfs::String scope_kind = (!pe.pin_id.empty() && !pe.read_only_fallback) ? "pin" : "revision";
    forkfs::String scope_id = (!pe.pin_id.empty() && !pe.read_only_fallback) ? pe.pin_id : rev_hex_encode(target_rev);

    // Release temporary pin if lazy pull fails before attaching/committing.
    bool keep_pin = false;
    struct PinCleanup {
        RemoteRevisionProvider& rem;
        forkfs::String& pid;
        bool& keep;
        ~PinCleanup() {
            if (!keep && !pid.empty()) {
                try { rem.release_pin(pid); } catch (...) {}
            }
        }
    } cleanup{remote_, pe.pin_id, keep_pin};

    auto reacquire_pull_pin = [&]() {
        if (!pe.pin_id.empty()) {
            try { remote_.release_pin(pe.pin_id); } catch (...) {}
            pe.pin_id.clear();
        }
        acquire_pin_unlocked({target_rev}, pin_reason, pe);
        scope_kind = (!pe.pin_id.empty() && !pe.read_only_fallback) ? "pin" : "revision";
        scope_id = (!pe.pin_id.empty() && !pe.read_only_fallback) ? pe.pin_id : rev_hex_encode(target_rev);
    };

    auto maybe_renew_pull_pin = [&]() {
        if (pe.read_only_fallback || pe.pin_id.empty()) return;
        if (std::chrono::steady_clock::now() < pe.next_renew) return;
        try {
            auto exp = remote_.renew_pin_with_expiry(pe.pin_id);
            pe.next_renew = compute_next_renew(exp, limits.default_lease_seconds);
        } catch (const RevisionServiceError& e) {
            if (e.code == "PIN_EXPIRED" || e.http_status == 410 || e.http_status == 404) {
                reacquire_pull_pin();
            } else {
                throw;
            }
        }
    };

    auto meta_opt = remote_.get_revision_meta(target_rev);
    if (!meta_opt) {
        throw RevisionServiceError(404, "NOT_FOUND",
                                   "remote revision missing: " + rev_hex_encode(target_rev), false);
    }
    const auto& meta = *meta_opt;

    // 2. Walk & cryptographically verify complete FFIN0001 Merkle inventory (renewing pin on large trees).
    std::vector<RevInventoryEntry> inv_entries = remote_.walk_inventory(
        target_rev, meta.inventory_root, meta.object_count, meta.payload_bytes, maybe_renew_pull_pin);
    std::map<ObjectId, uint32_t> inv_sizes;
    for (const auto& e : inv_entries) inv_sizes[e.object_id] = e.payload_len;

    // Helper to fetch a batch of objects by ID using verified inventory lengths, renewing/reacquiring pin.
    // Acquire HydrationPinGuard before reading any local metadata so reused objects are atomically
    // read + pinned under Container::mutex_ and cannot be swept by overlapping online GC.
    std::map<ObjectId, Bytes> fetched_meta;
    LocalRevisionProvider local(container_);
    HydrationPinGuard staging(container_);

    auto fetch_batch = [&](const std::vector<ObjectId>& ids) {
        std::vector<ObjectId> need;
        for (const auto& id : ids) {
            if (fetched_meta.contains(id)) continue;
            if (!inv_sizes.contains(id)) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                           "metadata references object absent from verified inventory", false);
            }
            need.push_back(id);
        }
        if (need.empty()) return;
        std::sort(need.begin(), need.end());
        need.erase(std::unique(need.begin(), need.end()), need.end());

        auto [local_recs, missing] = local.read_and_pin_existing_objects(need, staging.id());
        for (auto& rec : local_recs) {
            fetched_meta[rec.object_id] = std::move(rec.payload);
        }
        if (!missing.empty()) {
            std::vector<RevInventoryEntry> req;
            req.reserve(missing.size());
            for (const auto& id : missing) req.push_back({id, inv_sizes.at(id)});
            for (int pin_attempt = 0; pin_attempt < 2; ++pin_attempt) {
                maybe_renew_pull_pin();
                try {
                    auto recs = remote_.batch_get_objects(scope_kind, scope_id, req);
                    for (auto& rec : recs) {
                        fetched_meta[rec.object_id] = std::move(rec.payload);
                    }
                    break;
                } catch (const RevisionServiceError& e) {
                    if (pin_attempt == 0 && scope_kind == "pin" &&
                        (e.code == "PIN_EXPIRED" || e.http_status == 410)) {
                        reacquire_pull_pin();
                        continue;
                    }
                    throw;
                }
            }
        }
    };

    // 3. Fetch FFREV001 + FFTREE01
    fetch_batch({target_rev});
    auto desc = rev_decode_descriptor(fetched_meta.at(target_rev));
    if (!desc || is_zero_id(desc->manifest_id)) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFREV001 descriptor", false);
    }
    fetch_batch({desc->manifest_id});
    const Bytes& man_bytes = fetched_meta.at(desc->manifest_id);
    if (man_bytes.size() != 40 || std::memcmp(man_bytes.data(), "FFTREE01", 8) != 0) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFTREE01 manifest", false);
    }
    ObjectId root_node{};
    std::memcpy(root_node.data(), man_bytes.data() + 8, 32);
    if (is_zero_id(root_node)) {
        throw RevisionServiceError(502, "INTEGRITY_ERROR", "remote FFTREE01 has zero root", false);
    }

    // 4. Batched BFS over FFTRNO01 tree nodes; classify leaves strictly by key role:
    //    - `\0forkfs/chunk/*` -> deferred (remote-backed, NOT fetched during lazy pull!)
    //    - all other keys (root, volume-name, inode/*, entry/*, xattr/*, content/*, allocated/*) -> metadata (fetched!)
    std::vector<ObjectId> frontier{root_node};
    std::set<ObjectId> visited_nodes;
    std::vector<ObjectId> meta_leaf_ids;
    std::map<ObjectId, uint32_t> candidate_chunk_sizes;

    while (!frontier.empty()) {
        std::vector<ObjectId> wave;
        for (const auto& nid : frontier) {
            if (visited_nodes.insert(nid).second) wave.push_back(nid);
        }
        frontier.clear();
        if (wave.empty()) break;

        fetch_batch(wave);
        for (const auto& nid : wave) {
            const Bytes& nb = fetched_meta.at(nid);
            if (nb.size() < 108 || std::memcmp(nb.data(), "FFTRNO01", 8) != 0) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFTRNO01 node", false);
            }
            uint32_t klen = load_le32(nb.data() + 8);
            if (klen < 8 || klen > 1024 || nb.size() != 108 + static_cast<size_t>(klen)) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR", "invalid remote FFTRNO01 key length", false);
            }
            forkfs::String key(reinterpret_cast<const char*>(nb.data() + 108), klen);
            ObjectId val_id{}, left_id{}, right_id{};
            std::memcpy(val_id.data(), nb.data() + 12, 32);
            std::memcpy(left_id.data(), nb.data() + 44, 32);
            std::memcpy(right_id.data(), nb.data() + 76, 32);

            if (!inv_sizes.contains(val_id)) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                           "FFTRNO01 value_id missing from verified inventory", false);
            }
            if (key.starts_with(kChunkPrefix)) {
                candidate_chunk_sizes[val_id] = inv_sizes.at(val_id);
            } else {
                meta_leaf_ids.push_back(val_id);
            }
            if (!is_zero_id(left_id)) frontier.push_back(left_id);
            if (!is_zero_id(right_id)) frontier.push_back(right_id);
        }
    }

    // Fetch all metadata / inline / symlink / xattr leaves in bounded batches.
    for (size_t off = 0; off < meta_leaf_ids.size(); off += limits.max_pack_records) {
        size_t end = std::min(off + limits.max_pack_records, meta_leaf_ids.size());
        std::vector<ObjectId> slice(meta_leaf_ids.begin() + static_cast<std::ptrdiff_t>(off),
                                    meta_leaf_ids.begin() + static_cast<std::ptrdiff_t>(end));
        fetch_batch(slice);
    }

    // 4b. Import 80-byte FFREV001 ancestor descriptors so local `fs-history` works without
    //     hydrating ancestor file contents, and collect un-hydrated ancestor manifest IDs
    //     so GC stops cleanly at remote-backed ancestor manifests.
    std::vector<ObjectId> ancestor_manifest_ids;
    ObjectId unhydrated_tail_parent{};
    if (!is_zero_id(desc->parent_revision_id)) {
        std::vector<ObjectId> ancestry = remote_.get_ancestry_tip_first(target_rev);
        ObjectId expected_parent = desc->parent_revision_id;
        for (const auto& anc_id : ancestry) {
            if (anc_id == target_rev) continue;
            if (is_zero_id(expected_parent) || anc_id != expected_parent) break;
            Bytes anc_bytes;
            auto anc_res = local.read_and_pin_existing_objects({anc_id}, staging.id());
            if (!anc_res.first.empty()) {
                anc_bytes = std::move(anc_res.first[0].payload);
            } else {
                maybe_renew_pull_pin();
                anc_bytes = remote_.get_object_scoped("revision", rev_hex_encode(anc_id), anc_id);
            }
            auto anc_desc = rev_decode_descriptor(anc_bytes);
            if (!anc_desc) {
                throw RevisionServiceError(502, "INTEGRITY_ERROR",
                                           "invalid remote ancestor FFREV001 descriptor: " + rev_hex_encode(anc_id),
                                           false);
            }
            fetched_meta.emplace(anc_id, std::move(anc_bytes));
            if (!is_zero_id(anc_desc->manifest_id)) {
                ancestor_manifest_ids.push_back(anc_desc->manifest_id);
            }
            expected_parent = anc_desc->parent_revision_id;
        }
        unhydrated_tail_parent = expected_parent;
    }

    // 5. Import all metadata + ancestor descriptor objects into local LevelStore under HydrationPinGuard,
    //    atomically pin any locally reused chunks/manifests (preventing concurrent online GC from sweeping
    //    them before bind_local_revision) while classifying all non-local chunks and un-hydrated ancestor
    //    manifests as deferred, persist remote_backing metadata + shards, bind local revision, and verify!
    std::vector<RevPackRecord> to_import;
    to_import.reserve(fetched_meta.size());
    uint64_t meta_bytes = 0;
    for (auto& [oid, bytes] : fetched_meta) {
        meta_bytes += bytes.size();
        to_import.push_back({oid, std::move(bytes)});
    }

    local.import_objects_pinned(to_import, staging.id());

    std::vector<ObjectId> all_chunk_ids;
    all_chunk_ids.reserve(candidate_chunk_sizes.size());
    for (const auto& [cid, _] : candidate_chunk_sizes) all_chunk_ids.push_back(cid);
    auto missing_chunk_ids = local.pin_existing_and_find_missing(all_chunk_ids, staging.id());

    std::map<ObjectId, uint32_t> deferred_objects;
    uint64_t deferred_chunk_bytes = 0;
    for (const auto& cid : missing_chunk_ids) {
        uint32_t sz = candidate_chunk_sizes.at(cid);
        deferred_objects[cid] = sz;
        deferred_chunk_bytes += sz;
    }
    uint64_t deferred_chunk_count = deferred_objects.size();

    if (!ancestor_manifest_ids.empty()) {
        auto missing_manifests = local.pin_existing_and_find_missing(ancestor_manifest_ids, staging.id());
        for (const auto& mid : missing_manifests) {
            deferred_objects[mid] = 40;
        }
    }
    if (!is_zero_id(unhydrated_tail_parent)) {
        auto missing_parent = local.pin_existing_and_find_missing({unhydrated_tail_parent}, staging.id());
        if (!missing_parent.empty()) {
            deferred_objects[unhydrated_tail_parent] = 80;
        }
    }

    forkfs::String target_hex = rev_hex_encode(target_rev);
    if (!deferred_objects.empty()) {
        RevJson::Object bmeta;
        bmeta["revision_id"] = target_hex;
        bmeta["endpoint"] = remote_.config().endpoint;
        if (!remote_name_.empty()) bmeta["remote_name"] = remote_name_;
        bmeta["repository_id"] = remote_.config().repository_id;
        bmeta["mode"] = pin_reason;
        bmeta["deferred_chunk_objects"] = forkfs::to_string(deferred_chunk_count);
        bmeta["deferred_chunk_bytes"] = forkfs::to_string(deferred_chunk_bytes);
        container_.put_remote_backing(target_hex, rev_serialize_json(RevJson(std::move(bmeta))), deferred_objects);
    }

    bool newly_bound = local.bind_local_revision(opts.local_revision_name, target_rev);
    staging.release();

    try {
        Namespace(container_, opts.local_revision_name, true).verify();
    } catch (...) {
        if (newly_bound) {
            try { local.unbind_local_revision(opts.local_revision_name, target_rev); } catch (...) {}
        }
        try { container_.remove_remote_backing(target_hex); } catch (...) {}
        throw;
    }

    // Register remote pin and object mapping in this TieredRevisionService (and refresh any
    // separate attached daemon RemoteObjectSource) BEFORE the optional fork so that even if
    // Namespace::fork() throws (e.g., target World already exists), the committed lazy revision
    // remains immediately readable through the attached service.
    forkfs::String displaced_pin;
    {
        std::lock_guard lock(mu_);
        for (const auto& [oid, _] : deferred_objects) {
            object_to_revision_[oid] = target_rev;
        }
        if (attached_ && !deferred_objects.empty()) {
            if (auto it = rev_pins_.find(target_rev);
                it != rev_pins_.end() && !it->second.pin_id.empty() && it->second.pin_id != pe.pin_id) {
                displaced_pin = it->second.pin_id;
            }
            rev_pins_[target_rev] = std::move(pe);
            keep_pin = true;
            renew_cv_.notify_all();
        }
    }
    if (!displaced_pin.empty()) {
        try {
            remote_.release_pin(displaced_pin);
        } catch (...) {
        }
    }
    if (auto src = container_.remote_source(); src && src.get() != this) {
        src->refresh_backings();
    }

    if (!opts.fork_world_name.empty()) {
        Namespace(container_).fork(opts.local_revision_name, opts.fork_world_name);
    }

    LazyPullResult res;
    res.revision_id = target_rev;
    res.local_revision = opts.local_revision_name;
    res.forked_world = opts.fork_world_name;
    res.metadata_objects_imported = to_import.size();
    res.metadata_bytes_imported = meta_bytes;
    res.deferred_chunk_objects = deferred_chunk_count;
    res.deferred_chunk_bytes = deferred_chunk_bytes;
    res.offline_complete = deferred_objects.empty();
    return res;
}

PullResult TieredRevisionService::hydrate_revision(const forkfs::String& revision_id_or_name,
                                                   const forkfs::String& local_revision_name,
                                                   const forkfs::String& fork_world_name) {
    LocalRevisionProvider local(container_);
    ObjectId target_rev = local.resolve_revision_selector(revision_id_or_name);
    PullOptions opts;
    opts.ref_or_revision = rev_hex_encode(target_rev);
    opts.local_revision_name = local_revision_name.empty() ? revision_id_or_name : local_revision_name;
    opts.by_id = true;
    opts.fork_world_name = fork_world_name;

    PullResult res = remote_.pull_revision(local, opts);
    forkfs::String target_hex = rev_hex_encode(target_rev);
    container_.remove_remote_backing(target_hex);

    forkfs::String old_pin;
    {
        std::lock_guard lock(mu_);
        for (auto it = object_to_revision_.begin(); it != object_to_revision_.end();) {
            if (it->second == target_rev) it = object_to_revision_.erase(it);
            else ++it;
        }
        if (auto pit = rev_pins_.find(target_rev); pit != rev_pins_.end()) {
            old_pin = pit->second.pin_id;
            rev_pins_.erase(pit);
        }
    }
    if (!old_pin.empty()) {
        try { remote_.release_pin(old_pin); } catch (...) {}
    }
    return res;
}

} // namespace forkfs
