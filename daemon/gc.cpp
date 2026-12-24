#include "gc.h"
#include "container.h"
#include "metadata_tree.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace forkfs {
namespace {
using Id = std::array<unsigned char, 32>;
const forkfs::String history_prefix("\0forkfs-history/", 16);
const forkfs::String registry_prefix("\0forkfs-history/object/", 23);

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

uint64_t decode_le(const unsigned char* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

Id extract_id(const std::vector<unsigned char>& b, size_t at) {
    require(at <= b.size() && b.size() - at >= 32, "truncated GC reference");
    Id id{};
    std::copy_n(b.data() + at, 32, id.begin());
    return id;
}

forkfs::String hex_id(const Id& id) {
    static constexpr char hex[] = "0123456789abcdef";
    forkfs::String out;
    out.reserve(64);
    for (unsigned char c : id) {
        out += hex[c >> 4];
        out += hex[c & 15];
    }
    return out;
}

forkfs::String json_escape(const forkfs::String& value) {
    static constexpr char hex[] = "0123456789abcdef";
    forkfs::String out = "\"";
    for (unsigned char c : value) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20) {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + '"';
}
}

forkfs::String GcStatus::to_json() const {
    std::ostringstream out;
    out << "{\"phase\":" << json_escape(phase)
        << ",\"active\":" << (active ? "true" : "false")
        << ",\"background_running\":" << (background_running ? "true" : "false")
        << ",\"round\":" << round
        << ",\"start_sequence\":" << start_sequence
        << ",\"live_objects\":" << live_objects
        << ",\"live_bytes_estimate\":" << live_bytes_estimate
        << ",\"pending_marks\":" << pending_marks
        << ",\"scanned_objects\":" << scanned_objects
        << ",\"scanned_registry_roots\":" << scanned_registry_roots
        << ",\"collected_objects\":" << collected_objects
        << ",\"collected_roots\":" << collected_roots
        << ",\"reclaimed_bytes\":" << reclaimed_bytes
        << ",\"segments_unlinked\":" << segments_unlinked
        << ",\"segments_compacted\":" << segments_compacted
        << ",\"segment_bytes_reclaimed\":" << segment_bytes_reclaimed
        << ",\"sweep_batches\":" << sweep_batches
        << ",\"barrier_remarks\":" << barrier_remarks
        << ",\"rounds_completed\":" << rounds_completed
        << ",\"rounds_cancelled\":" << rounds_cancelled
        << ",\"rounds_failed\":" << rounds_failed
        << ",\"total_collected_objects\":" << total_collected_objects
        << ",\"total_collected_roots\":" << total_collected_roots
        << ",\"total_reclaimed_bytes\":" << total_reclaimed_bytes
        << ",\"total_segments_unlinked\":" << total_segments_unlinked
        << ",\"total_segments_compacted\":" << total_segments_compacted
        << ",\"total_segment_bytes_reclaimed\":" << total_segment_bytes_reclaimed
        << ",\"last_duration_ns\":" << last_duration_ns
        << ",\"last_error\":" << json_escape(last_error)
        << "}\n";
    return out.str();
}

const char* GcEngine::phase_name(Phase p) {
    switch (p) {
        case Phase::Idle: return "idle";
        case Phase::Marking: return "marking";
        case Phase::ReMarking: return "remarking";
        case Phase::SweepingRegistry: return "sweeping_registry";
        case Phase::SweepingObjects: return "sweeping_objects";
        case Phase::Compacting: return "compacting";
    }
    return "idle";
}

GcEngine::GcEngine(Container& container) : container_(container) {}

GcEngine::~GcEngine() {
    stop_worker();
    try {
        (void)cancel();
    } catch (...) {
    }
}

void GcEngine::validate_options(const GcOptions& options) const {
    if (options.mark_budget < 1 || options.mark_budget > 65536) {
        throw std::system_error(EINVAL, std::generic_category(), "GC mark_budget must be 1..65536");
    }
    if (options.scan_budget < 1 || options.scan_budget > 65536) {
        throw std::system_error(EINVAL, std::generic_category(), "GC scan_budget must be 1..65536");
    }
    if (options.sweep_batch_size < 1 || options.sweep_batch_size > 4096) {
        throw std::system_error(EINVAL, std::generic_category(), "GC sweep_batch_size must be 1..4096");
    }
    if (options.pace_ms > 5000) {
        throw std::system_error(EINVAL, std::generic_category(), "GC pace_ms must be 0..5000");
    }
}

void GcEngine::check_memory_budget() const {
    if (options_.max_live_bytes == 0) return;
    const size_t est = live_.size() * 72 + expanded_.size() * 80 + pending_.size() * 40;
    if (est > options_.max_live_bytes) {
        throw std::system_error(ENOMEM, std::generic_category(), "GC mark memory budget exceeded");
    }
}

void GcEngine::enqueue_root(const forkfs::String& key, const Id& id, const std::vector<unsigned char>& payload) {
    if (key.starts_with(history_prefix + "world/")) {
        if (id != Id{}) pending_.emplace_back(id, 1);
    } else if (key.starts_with(history_prefix + "orphan/") && key.ends_with("/tree")) {
        if (id != Id{}) pending_.emplace_back(id, 1);
    } else if (key.starts_with(history_prefix + "revision/")) {
        if (id != Id{}) pending_.emplace_back(id, 0);
    } else if (key.starts_with(history_prefix + "base/")) {
        require(payload.size() == 32, "invalid GC base");
        auto rev = extract_id(payload, 0);
        if (rev != Id{}) pending_.emplace_back(rev, 0);
    } else if (key.starts_with(history_prefix + "publish_pin/")) {
        require(payload.size() == 32, "invalid GC publish pin");
        auto rev = extract_id(payload, 0);
        if (rev != Id{}) pending_.emplace_back(rev, 0);
    }
}

void GcEngine::trace_items(const LevelStore::Snapshot& snap, size_t budget) {
    auto& store = container_.journal_->level_store();
    size_t work = 0;
    while (!pending_.empty() && work < budget) {
        auto [id, kind] = pending_.back();
        pending_.pop_back();
        if (!expanded_.insert({id, kind}).second) continue;
        ++work;
        auto b = store.object_at(snap, id);
        live_.insert(id);
        if (kind == 0) {
            require(b.size() == 80 && !memcmp(b.data(), "FFREV001", 8), "invalid GC revision");
            auto manifest = extract_id(b, 8);
            auto parent = extract_id(b, 40);
            if (manifest != Id{}) {
                if (store.has_object_at(snap, manifest) || !remote_backed_ids_.contains(manifest)) {
                    pending_.emplace_back(manifest, 1);
                } else {
                    live_remote_refs_.insert(manifest);
                }
            }
            if (parent != Id{}) {
                if (store.has_object_at(snap, parent) || !remote_backed_ids_.contains(parent)) {
                    pending_.emplace_back(parent, 0);
                } else {
                    live_remote_refs_.insert(parent);
                }
            }
        } else if (kind == 1) {
            require(b.size() == 40 && !memcmp(b.data(), "FFTREE01", 8), "GC requires CoW tree manifests");
            auto root_node = extract_id(b, 8);
            if (root_node != Id{}) pending_.emplace_back(root_node, 2);
        } else {
            require(b.size() >= 108 && !memcmp(b.data(), "FFTRNO01", 8) &&
                    decode_le(b.data() + 8, 4) == b.size() - 108, "invalid GC tree node");
            auto value_id = extract_id(b, 12);
            if (!live_.contains(value_id)) {
                if (store.has_object_at(snap, value_id) || !remote_backed_ids_.contains(value_id)) {
                    (void)store.object_at(snap, value_id);
                    live_.insert(value_id);
                } else {
                    live_remote_refs_.insert(value_id);
                }
            }
            auto left = extract_id(b, 44);
            auto right = extract_id(b, 76);
            if (left != Id{}) pending_.emplace_back(left, 2);
            if (right != Id{}) pending_.emplace_back(right, 2);
        }
        check_memory_budget();
    }
}

void GcEngine::drain_barrier_into_remark(LevelStore::Snapshot& remark_snap,
                                         std::vector<forkfs::String>& dirty_roots,
                                         std::vector<Id>& dirty_manifests,
                                         std::vector<Id>& dirty_objects) {
    std::lock_guard lock(container_.mutex_);
    auto& store = container_.journal_->level_store();
    dirty_roots = store.take_gc_dirty_roots();
    {
        std::lock_guard slock(state_mutex_);
        dirty_manifests.assign(dirty_manifests_.begin(), dirty_manifests_.end());
        dirty_manifests_.clear();
        dirty_objects.assign(dirty_objects_.begin(), dirty_objects_.end());
        dirty_objects_.clear();
    }
    if (!dirty_roots.empty() || !dirty_manifests.empty() || !dirty_objects.empty()) {
        remark_snap = store.gc_snapshot();
        auto latest_remote = container_.journal_->snapshot_remote_backed_ids();
        remote_backed_ids_.insert(latest_remote.begin(), latest_remote.end());
    }
}

void GcEngine::cleanup_round_locked() {
    if (container_.journal_ && container_.journal_->is_leveldb()) {
        try {
            container_.journal_->level_store().set_gc_barrier(false);
        } catch (...) {
        }
    }
    {
        std::lock_guard slock(state_mutex_);
        barrier_enabled_ = false;
        dirty_manifests_.clear();
        dirty_objects_.clear();
    }
    start_snap_ = {};
    remark_snap_ = {};
    live_.clear();
    remote_backed_ids_.clear();
    expanded_.clear();
    pending_.clear();
    pending_sweep_objects_.clear();
    pending_sweep_roots_.clear();
    root_cursor_.clear();
    registry_cursor_.clear();
    object_cursor_.clear();
    roots_eof_ = false;
    registry_eof_ = false;
    object_eof_ = false;
    phase_ = Phase::Idle;
}

void GcEngine::fail_round_locked(const forkfs::String& error) {
    cleanup_round_locked();
    {
        std::lock_guard slock(state_mutex_);
        ++snapshot_status_.rounds_failed;
        snapshot_status_.last_error = error;
    }
    sync_status_locked();
    state_cv_.notify_all();
}

void GcEngine::sync_status_locked() {
    std::lock_guard slock(state_mutex_);
    snapshot_status_.phase = phase_name(phase_);
    snapshot_status_.active = phase_ != Phase::Idle;
    snapshot_status_.background_running = worker_running_;
    snapshot_status_.start_sequence = start_snap_.sequence;
    snapshot_status_.live_objects = live_.size();
    snapshot_status_.live_bytes_estimate = live_.size() * 72 + expanded_.size() * 80 + pending_.size() * 40;
    snapshot_status_.pending_marks = pending_.size();
    snapshot_status_.scanned_objects = scanned_objects_;
    snapshot_status_.scanned_registry_roots = scanned_registry_roots_;
    snapshot_status_.collected_objects = collected_objects_;
    snapshot_status_.collected_roots = collected_roots_;
    snapshot_status_.reclaimed_bytes = reclaimed_bytes_;
    snapshot_status_.segments_unlinked = segments_unlinked_;
    snapshot_status_.segments_compacted = segments_compacted_;
    snapshot_status_.segment_bytes_reclaimed = segment_bytes_reclaimed_;
    snapshot_status_.sweep_batches = sweep_batches_;
    snapshot_status_.barrier_remarks = barrier_remarks_;
}

void GcEngine::pin_manifest_locked(const Id& manifest) {
    std::lock_guard slock(state_mutex_);
    if (barrier_enabled_) dirty_manifests_.insert(manifest);
}

void GcEngine::pin_objects_locked(const std::vector<Id>& objects) {
    std::lock_guard slock(state_mutex_);
    if (!barrier_enabled_) return;
    for (const auto& id : objects) {
        if (id != Id{}) dirty_objects_.insert(id);
    }
}

GcStatus GcEngine::start(const GcOptions& options) {
    validate_options(options);
    std::lock_guard exec_lock(exec_mutex_);
    if (phase_ != Phase::Idle) {
        throw std::system_error(EBUSY, std::generic_category(), "GC round already active");
    }
    std::vector<Id> pinned_manifests;
    std::vector<Id> pinned_objects;
    {
        std::lock_guard lock(container_.mutex_);
        auto& j = *container_.journal_;
        require(j.is_leveldb(), "online physical GC requires LevelDB");
        if (j.requires_reopen()) {
            throw std::system_error(EIO, std::generic_category(), "storage requires reopen after write failure");
        }
        auto& store = j.level_store();
        start_snap_ = store.gc_snapshot();
        remote_backed_ids_ = j.snapshot_remote_backed_ids();
        start_backing_revs_.clear();
        const forkfs::String hdr_pfx = history_prefix + "remote_backing/";
        for (const auto& k : j.keys(hdr_pfx)) {
            start_backing_revs_.insert(k.substr(hdr_pfx.size()));
        }
        store.set_gc_barrier(true);
        {
            std::lock_guard slock(state_mutex_);
            barrier_enabled_ = true;
            dirty_manifests_.clear();
            dirty_objects_.clear();
        }
        std::erase_if(container_.directory_pins_, [](const auto& pin) { return pin.expired(); });
        for (const auto& pin : container_.directory_pins_) {
            if (auto m = pin.lock(); m && *m != Id{}) pinned_manifests.push_back(*m);
        }
        for (const auto& [_, oids] : container_.hydration_pins_) {
            for (const auto& oid : oids) {
                if (oid != Id{}) pinned_objects.push_back(oid);
            }
        }
    }

    options_ = options;
    live_.clear();
    live_remote_refs_.clear();
    expanded_.clear();
    pending_.clear();
    pending_sweep_objects_.clear();
    pending_sweep_roots_.clear();
    root_cursor_.clear();
    registry_cursor_.clear();
    object_cursor_.clear();
    roots_eof_ = false;
    registry_eof_ = false;
    object_eof_ = false;
    scanned_objects_ = 0;
    scanned_registry_roots_ = 0;
    collected_objects_ = 0;
    collected_roots_ = 0;
    reclaimed_bytes_ = 0;
    segments_unlinked_ = 0;
    segments_compacted_ = 0;
    segment_bytes_reclaimed_ = 0;
    sweep_batches_ = 0;
    barrier_remarks_ = 0;
    round_start_ = std::chrono::steady_clock::now();

    try {
        for (const auto& m : pinned_manifests) {
            pending_.emplace_back(m, 1);
            check_memory_budget();
        }
        for (const auto& oid : pinned_objects) {
            live_.insert(oid);
            check_memory_budget();
        }
        phase_ = Phase::Marking;
        {
            std::lock_guard slock(state_mutex_);
            ++snapshot_status_.round;
            snapshot_status_.last_error.clear();
        }
        sync_status_locked();
        return status();
    } catch (const std::exception& e) {
        fail_round_locked(e.what());
        throw;
    }
}

GcStatus GcEngine::step() {
    std::lock_guard exec_lock(exec_mutex_);
    if (phase_ == Phase::Idle) return status();

    try {
        auto& store = container_.journal_->level_store();
        auto resume_sweep_phase = [&]() {
            if (!registry_eof_ || !pending_sweep_roots_.empty()) return Phase::SweepingRegistry;
            if (!object_eof_ || !pending_sweep_objects_.empty()) return Phase::SweepingObjects;
            return Phase::SweepingObjects;
        };

        if (phase_ == Phase::Marking) {
            size_t remaining = options_.mark_budget;
            if (!roots_eof_) {
                const size_t root_limit = std::min(remaining, options_.scan_budget);
                auto page = store.scan_roots_at(start_snap_, "", root_cursor_, root_limit, registry_prefix);
                root_cursor_ = page.next_cursor;
                roots_eof_ = page.eof;
                for (const auto& [key, id] : page.roots) {
                    auto payload = store.object_at(start_snap_, id);
                    live_.insert(id);
                    enqueue_root(key, id, payload);
                    check_memory_budget();
                }
                remaining = remaining > page.roots.size() ? remaining - page.roots.size() : 0;
            }
            if (remaining > 0 && !pending_.empty()) {
                trace_items(start_snap_, remaining);
            }
            if (roots_eof_ && pending_.empty()) phase_ = Phase::ReMarking;
        } else if (phase_ == Phase::ReMarking) {
            if (!pending_.empty()) {
                trace_items(remark_snap_, options_.mark_budget);
                if (pending_.empty()) {
                    remark_snap_ = {};
                    if (!store.has_gc_dirty_roots()) {
                        bool barrier_empty = false;
                        {
                            std::lock_guard slock(state_mutex_);
                            barrier_empty = dirty_manifests_.empty() && dirty_objects_.empty();
                        }
                        if (barrier_empty) phase_ = resume_sweep_phase();
                    }
                }
            } else {
                std::vector<forkfs::String> dirty_roots;
                std::vector<Id> dirty_manifests;
                std::vector<Id> dirty_objects;
                drain_barrier_into_remark(remark_snap_, dirty_roots, dirty_manifests, dirty_objects);
                if (dirty_roots.empty() && dirty_manifests.empty() && dirty_objects.empty()) {
                    phase_ = resume_sweep_phase();
                } else {
                    ++barrier_remarks_;
                    for (const auto& key : dirty_roots) {
                        auto ref = store.root_at(remark_snap_, key);
                        if (!ref) continue;
                        bool needs_payload = !live_.contains(*ref) ||
                            key.starts_with(history_prefix + "world/") ||
                            key.starts_with(history_prefix + "revision/") ||
                            key.starts_with(history_prefix + "base/") ||
                            key.starts_with(history_prefix + "publish_pin/") ||
                            (key.starts_with(history_prefix + "orphan/") && key.ends_with("/tree"));
                        if (needs_payload) {
                            auto payload = store.object_at(remark_snap_, *ref);
                            live_.insert(*ref);
                            enqueue_root(key, *ref, payload);
                            check_memory_budget();
                        }
                    }
                    for (const auto& m : dirty_manifests) {
                        if (!expanded_.contains({m, 1})) {
                            pending_.emplace_back(m, 1);
                            check_memory_budget();
                        }
                    }
                    for (const auto& oid : dirty_objects) {
                        live_.insert(oid);
                        check_memory_budget();
                    }
                    trace_items(remark_snap_, options_.mark_budget);
                    if (pending_.empty()) {
                        remark_snap_ = {};
                        phase_ = resume_sweep_phase();
                    }
                }
            }
        } else if (phase_ == Phase::SweepingRegistry) {
            if (pending_sweep_roots_.empty() && !registry_eof_) {
                auto page = store.scan_roots_at(start_snap_, registry_prefix, registry_cursor_, options_.scan_budget);
                scanned_registry_roots_ += page.roots.size();
                registry_cursor_ = page.next_cursor;
                registry_eof_ = page.eof;
                for (auto& [key, ref] : page.roots) {
                    if (!live_.contains(ref)) pending_sweep_roots_.emplace_back(std::move(key), ref);
                }
            }
            std::vector<std::pair<forkfs::String, Id>> batch;
            while (!pending_sweep_roots_.empty() && batch.size() < options_.sweep_batch_size) {
                auto entry = std::move(pending_sweep_roots_.back());
                pending_sweep_roots_.pop_back();
                if (!live_.contains(entry.second)) batch.push_back(std::move(entry));
            }
            if (!batch.empty()) {
                std::lock_guard lock(container_.mutex_);
                bool dirty = store.has_gc_dirty_roots();
                if (!dirty) {
                    std::lock_guard slock(state_mutex_);
                    dirty = !dirty_manifests_.empty() || !dirty_objects_.empty();
                }
                if (dirty) {
                    for (auto& entry : batch) pending_sweep_roots_.push_back(std::move(entry));
                    phase_ = Phase::ReMarking;
                } else {
                    std::vector<forkfs::String> keys;
                    keys.reserve(batch.size());
                    for (const auto& [key, ref] : batch) {
                        (void)ref;
                        keys.push_back(key);
                    }
                    auto res = store.sweep_batch(store.sequence(), {}, keys);
                    collected_roots_ += res.removed_roots;
                    if (res.removed_roots > 0) ++sweep_batches_;
                }
            }
            if (phase_ == Phase::SweepingRegistry && pending_sweep_roots_.empty() && registry_eof_) {
                phase_ = Phase::SweepingObjects;
            }
        } else if (phase_ == Phase::SweepingObjects) {
            if (pending_sweep_objects_.empty() && !object_eof_) {
                auto page = store.scan_objects_at(start_snap_, object_cursor_, options_.scan_budget);
                scanned_objects_ += page.objects.size();
                object_cursor_ = page.next_cursor;
                object_eof_ = page.eof;
                for (const auto& id : page.objects) {
                    if (!live_.contains(id)) pending_sweep_objects_.push_back(id);
                }
            }
            std::vector<Id> batch;
            while (!pending_sweep_objects_.empty() && batch.size() < options_.sweep_batch_size) {
                auto id = pending_sweep_objects_.back();
                pending_sweep_objects_.pop_back();
                if (!live_.contains(id)) batch.push_back(id);
            }
            if (!batch.empty()) {
                std::lock_guard lock(container_.mutex_);
                bool dirty = store.has_gc_dirty_roots();
                if (!dirty) {
                    std::lock_guard slock(state_mutex_);
                    dirty = !dirty_manifests_.empty() || !dirty_objects_.empty();
                }
                if (dirty) {
                    for (const auto& id : batch) pending_sweep_objects_.push_back(id);
                    phase_ = Phase::ReMarking;
                } else {
                    // Co-delete any matching staging/dedup registry key atomically with O/<id>.
                    std::vector<forkfs::String> co_roots;
                    co_roots.reserve(batch.size());
                    for (const auto& id : batch) co_roots.push_back(registry_prefix + hex_id(id));
                    auto res = store.sweep_batch(store.sequence(), batch, co_roots);
                    collected_objects_ += res.removed_objects;
                    collected_roots_ += res.removed_roots;
                    reclaimed_bytes_ += res.reclaimed_bytes;
                    if (res.removed_objects > 0 || res.removed_roots > 0) ++sweep_batches_;
                }
            }
            if (phase_ == Phase::SweepingObjects && pending_sweep_objects_.empty() && object_eof_) {
                bool pruned_backings = false;
                {
                    std::lock_guard lock(container_.mutex_);
                    pruned_backings = container_.prune_unreachable_remote_backings_locked(
                        live_, live_remote_refs_, &start_backing_revs_);
                    store.set_gc_barrier(false);
                    {
                        std::lock_guard slock(state_mutex_);
                        barrier_enabled_ = false;
                        dirty_manifests_.clear();
                        dirty_objects_.clear();
                    }
                    container_.allocation_cache_->prune();
                    container_.metadata_node_cache_->prune();
                    container_.tree_height_cache_->prune();
                }
                if (pruned_backings) {
                    if (auto src = container_.remote_source()) src->refresh_backings();
                }
                // Release snapshots before compaction so LevelDB physically drops tombstones.
                start_snap_ = {};
                remark_snap_ = {};
                live_.clear();
                live_remote_refs_.clear();
                start_backing_revs_.clear();
                expanded_.clear();
                pending_.clear();
                if (options_.compact && (collected_objects_ > 0 || collected_roots_ > 0 || store.segmented())) {
                    phase_ = Phase::Compacting;
                } else {
                    const auto dur = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - round_start_).count());
                    phase_ = Phase::Idle;
                    {
                        std::lock_guard slock(state_mutex_);
                        ++snapshot_status_.rounds_completed;
                        snapshot_status_.total_collected_objects += collected_objects_;
                        snapshot_status_.total_collected_roots += collected_roots_;
                        snapshot_status_.total_reclaimed_bytes += reclaimed_bytes_;
                        snapshot_status_.last_duration_ns = dur;
                    }
                    sync_status_locked();
                    state_cv_.notify_all();
                    return status();
                }
            }
        } else if (phase_ == Phase::Compacting) {
            const bool swept_any = collected_objects_ > 0 || collected_roots_ > 0;
            if (store.segmented()) {
                auto seg_res = store.reclaim_segments(true, swept_any);
                segments_unlinked_ += seg_res.segments_unlinked;
                segments_compacted_ += seg_res.segments_compacted;
                segment_bytes_reclaimed_ += seg_res.segment_bytes_reclaimed;
            }
            if (swept_any || segments_compacted_ > 0) {
                store.compact_gc_ranges();
            }
            const auto dur = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - round_start_).count());
            phase_ = Phase::Idle;
            {
                std::lock_guard slock(state_mutex_);
                ++snapshot_status_.rounds_completed;
                snapshot_status_.total_collected_objects += collected_objects_;
                snapshot_status_.total_collected_roots += collected_roots_;
                snapshot_status_.total_reclaimed_bytes += reclaimed_bytes_;
                snapshot_status_.total_segments_unlinked += segments_unlinked_;
                snapshot_status_.total_segments_compacted += segments_compacted_;
                snapshot_status_.total_segment_bytes_reclaimed += segment_bytes_reclaimed_;
                snapshot_status_.last_duration_ns = dur;
            }
            sync_status_locked();
            state_cv_.notify_all();
            return status();
        }
        sync_status_locked();
        return status();
    } catch (const std::exception& e) {
        fail_round_locked(e.what());
        throw;
    }
}

GcStatus GcEngine::run(const GcOptions& options) {
    (void)start(options);
    for (;;) {
        auto s = step();
        if (!s.active) return s;
    }
}

GcStatus GcEngine::cancel() {
    {
        std::lock_guard slock(state_mutex_);
        worker_requested_ = false;
    }
    std::lock_guard exec_lock(exec_mutex_);
    if (phase_ != Phase::Idle) {
        cleanup_round_locked();
        {
            std::lock_guard slock(state_mutex_);
            ++snapshot_status_.rounds_cancelled;
            snapshot_status_.total_collected_objects += collected_objects_;
            snapshot_status_.total_collected_roots += collected_roots_;
            snapshot_status_.total_reclaimed_bytes += reclaimed_bytes_;
        }
        sync_status_locked();
        state_cv_.notify_all();
    }
    return status();
}

GcStatus GcEngine::status() const {
    std::lock_guard slock(state_mutex_);
    return snapshot_status_;
}

void GcEngine::start_worker() {
    std::lock_guard slock(state_mutex_);
    if (worker_running_) return;
    worker_stop_ = false;
    worker_running_ = true;
    snapshot_status_.background_running = true;
    worker_thread_ = std::thread([this] { worker_loop(); });
}

void GcEngine::stop_worker() {
    std::thread thread;
    {
        std::lock_guard slock(state_mutex_);
        if (!worker_running_) return;
        worker_stop_ = true;
        worker_requested_ = false;
        state_cv_.notify_all();
        thread = std::move(worker_thread_);
    }
    if (thread.joinable()) thread.join();
    {
        std::lock_guard slock(state_mutex_);
        worker_running_ = false;
        snapshot_status_.background_running = false;
    }
    state_cv_.notify_all();
}

GcStatus GcEngine::trigger_background(const GcOptions& options) {
    {
        std::lock_guard slock(state_mutex_);
        if (!worker_running_) {
            throw std::runtime_error("background GC worker is not running");
        }
    }
    auto s = start(options);
    {
        std::lock_guard slock(state_mutex_);
        worker_options_ = options;
        worker_requested_ = true;
    }
    state_cv_.notify_all();
    return s;
}

bool GcEngine::wait_idle(std::chrono::milliseconds timeout) {
    std::unique_lock slock(state_mutex_);
    return state_cv_.wait_for(slock, timeout, [&] {
        return !snapshot_status_.active && !worker_requested_;
    });
}

void GcEngine::worker_loop() {
    for (;;) {
        GcOptions opts{};
        {
            std::unique_lock slock(state_mutex_);
            state_cv_.wait(slock, [&] { return worker_stop_ || worker_requested_; });
            if (worker_stop_) return;
            opts = worker_options_;
            worker_requested_ = false;
        }
        try {
            auto s = status();
            while (s.active) {
                {
                    std::lock_guard slock(state_mutex_);
                    if (worker_stop_) break;
                }
                // Foreground pacing: yield briefly if a foreground transaction ran within 50 ms.
                if (opts.pace_ms > 0 && container_.journal_->is_leveldb()) {
                    const auto now_ns = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    const auto last_fg = container_.journal_->level_store().last_foreground_tx_ns();
                    if (last_fg > 0 && now_ns >= last_fg && now_ns - last_fg < 50'000'000ULL) {
                        std::unique_lock slock(state_mutex_);
                        state_cv_.wait_for(slock, std::chrono::milliseconds(opts.pace_ms),
                                           [&] { return worker_stop_; });
                        if (worker_stop_) break;
                    }
                }
                s = step();
            }
            bool stopping = false;
            {
                std::lock_guard slock(state_mutex_);
                stopping = worker_stop_;
            }
            if (stopping) {
                (void)cancel();
                return;
            }
        } catch (...) {
            // Errors are recorded into snapshot_status_.last_error by step().
        }
    }
}
}
