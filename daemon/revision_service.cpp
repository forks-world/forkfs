#include "revision_service.h"
#include "journal.h"
#include "level_store.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace forkfs {
namespace {

const forkfs::String kHistoryPrefix("\0forkfs-history/", 16);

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

void validate_local_revision_name(const forkfs::String& name) {
    if (name.empty() || name.size() > 64 || name == "." || name == ".." ||
        !std::all_of(name.begin(), name.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        })) {
        throw std::runtime_error(("invalid local revision name: " + name).c_str());
    }
}

} // namespace

// ==================== PublishPinGuard ====================

PublishPinGuard::PublishPinGuard(Container& container, const ObjectId& revision_id)
    : container_(&container), pin_id_(container.acquire_publish_pin(revision_id)) {}

PublishPinGuard PublishPinGuard::adopt(Container& container, forkfs::String existing_pin_id) {
    PublishPinGuard g;
    g.container_ = &container;
    g.pin_id_ = std::move(existing_pin_id);
    return g;
}

PublishPinGuard::~PublishPinGuard() {
    try {
        release();
    } catch (...) {
        // Destructor must never throw; stale pins can still be inspected or cleaned up later.
    }
}

PublishPinGuard::PublishPinGuard(PublishPinGuard&& other) noexcept
    : container_(other.container_), pin_id_(std::move(other.pin_id_)) {
    other.container_ = nullptr;
    other.pin_id_.clear();
}

PublishPinGuard& PublishPinGuard::operator=(PublishPinGuard&& other) noexcept {
    if (this != &other) {
        try {
            release();
        } catch (...) {
        }
        container_ = other.container_;
        pin_id_ = std::move(other.pin_id_);
        other.container_ = nullptr;
        other.pin_id_.clear();
    }
    return *this;
}

void PublishPinGuard::release() {
    if (container_ && !pin_id_.empty()) {
        forkfs::String id = std::move(pin_id_);
        pin_id_.clear();
        container_->release_publish_pin(id);
    }
    container_ = nullptr;
}

HydrationPinGuard::HydrationPinGuard(Container& container)
    : container_(&container), id_(container.begin_hydration_pin()) {}

HydrationPinGuard::~HydrationPinGuard() {
    release();
}

HydrationPinGuard::HydrationPinGuard(HydrationPinGuard&& other) noexcept
    : container_(other.container_), id_(other.id_) {
    other.container_ = nullptr;
    other.id_ = 0;
}

HydrationPinGuard& HydrationPinGuard::operator=(HydrationPinGuard&& other) noexcept {
    if (this != &other) {
        release();
        container_ = other.container_;
        id_ = other.id_;
        other.container_ = nullptr;
        other.id_ = 0;
    }
    return *this;
}

void HydrationPinGuard::release() {
    if (container_ && id_ != 0) {
        try {
            container_->end_hydration_pin(id_);
        } catch (...) {
        }
    }
    container_ = nullptr;
    id_ = 0;
}

// ==================== LocalRevisionProvider ====================

std::optional<RefHead> LocalRevisionProvider::resolve_ref(const forkfs::String& ref_name) {
    std::lock_guard lock(container_.mutex_);
    const forkfs::String key = kHistoryPrefix + "revision/" + ref_name;
    if (!container_.journal_->contains(key)) return std::nullopt;
    ObjectId rev_id = container_.journal_->root_object(key);
    Bytes desc_bytes = container_.journal_->get_object(rev_id);
    auto desc = rev_decode_descriptor(desc_bytes);
    if (!desc) throw std::runtime_error(("corrupt local revision descriptor: " + ref_name).c_str());
    RefHead head;
    head.name = ref_name;
    head.revision_id = rev_id;
    head.manifest_id = desc->manifest_id;
    head.generation = desc->source_sequence;
    head.durability = "local";
    return head;
}

std::vector<RefHead> LocalRevisionProvider::list_refs(const forkfs::String& prefix) {
    std::lock_guard lock(container_.mutex_);
    const forkfs::String base = kHistoryPrefix + "revision/";
    std::vector<RefHead> out;
    for (const auto& key : container_.journal_->keys(base + prefix)) {
        forkfs::String name = key.substr(base.size());
        ObjectId rev_id = container_.journal_->root_object(key);
        Bytes desc_bytes = container_.journal_->get_object(rev_id);
        auto desc = rev_decode_descriptor(desc_bytes);
        if (!desc) continue;
        RefHead head;
        head.name = std::move(name);
        head.revision_id = rev_id;
        head.manifest_id = desc->manifest_id;
        head.generation = desc->source_sequence;
        head.durability = "local";
        out.push_back(std::move(head));
    }
    return out;
}

std::optional<RevisionMeta> LocalRevisionProvider::get_revision_meta(const ObjectId& revision_id) {
    if (!has_revision_descriptor(revision_id)) return std::nullopt;
    ClosureSummary sum = collect_closure(revision_id);
    RevisionMeta meta;
    meta.revision_id = revision_id;
    meta.manifest_id = sum.descriptor.manifest_id;
    meta.parent_revision_id = sum.descriptor.parent_revision_id;
    meta.source_sequence = sum.descriptor.source_sequence;
    meta.object_count = sum.object_count;
    meta.payload_bytes = sum.payload_bytes;
    return meta;
}

Bytes LocalRevisionProvider::get_object(const ObjectId& id) {
    std::lock_guard lock(container_.mutex_);
    return container_.journal_->get_object(id);
}

ObjectId LocalRevisionProvider::resolve_revision_selector(const forkfs::String& name_or_hex) const {
    std::lock_guard lock(container_.mutex_);
    const forkfs::String named_key = kHistoryPrefix + "revision/" + name_or_hex;
    if (container_.journal_->contains(named_key)) {
        return container_.journal_->root_object(named_key);
    }
    if (auto decoded = rev_hex_decode_32(name_or_hex)) {
        Bytes desc = container_.journal_->get_object(*decoded);
        if (rev_decode_descriptor(desc)) {
            return *decoded;
        }
        throw std::runtime_error(("object is not a valid FFREV001 revision: " + name_or_hex).c_str());
    }
    throw std::runtime_error(("local revision not found: " + name_or_hex).c_str());
}

std::vector<ObjectId> LocalRevisionProvider::ancestor_chain_parent_first(const ObjectId& target_revision) const {
    std::lock_guard lock(container_.mutex_);
    std::vector<ObjectId> chain;
    std::set<ObjectId> visited;
    ObjectId cur = target_revision;
    constexpr size_t kMaxAncestryDepth = 100000;
    while (!is_zero_id(cur)) {
        if (chain.size() >= kMaxAncestryDepth) {
            throw std::runtime_error("local revision ancestry depth exceeds limit");
        }
        if (!visited.insert(cur).second) {
            throw std::runtime_error("local revision ancestry cycle detected");
        }
        Bytes raw = container_.journal_->get_object(cur);
        auto desc = rev_decode_descriptor(raw);
        if (!desc) {
            throw std::runtime_error(("invalid FFREV001 revision descriptor in ancestry: " + rev_hex_encode(cur)).c_str());
        }
        // Note: source_sequence is repository-local provenance and need not be monotonic
        // across imported revisions pulled from another container and forked locally.
        chain.push_back(cur);
        cur = desc->parent_revision_id;
    }
    std::reverse(chain.begin(), chain.end());
    return chain;
}

ClosureSummary LocalRevisionProvider::collect_closure(const ObjectId& revision_id) const {
    std::lock_guard lock(container_.mutex_);
    auto& j = *container_.journal_;

    ClosureSummary out;
    out.revision_id = revision_id;

    Bytes rev_bytes = j.get_object(revision_id);
    auto desc = rev_decode_descriptor(rev_bytes);
    if (!desc) {
        throw std::runtime_error(("invalid FFREV001 revision descriptor: " + rev_hex_encode(revision_id)).c_str());
    }
    if (is_zero_id(desc->manifest_id)) {
        throw std::runtime_error("zero manifest_id in FFREV001 descriptor");
    }
    out.descriptor = *desc;
    out.objects[revision_id] = static_cast<uint32_t>(rev_bytes.size());

    Bytes man_bytes = j.get_object(desc->manifest_id);
    if (man_bytes.size() != 40 || std::memcmp(man_bytes.data(), "FFTREE01", 8) != 0) {
        throw std::runtime_error("revision manifest must be CoW tree FFTREE01 (40 bytes)");
    }
    out.objects[desc->manifest_id] = static_cast<uint32_t>(man_bytes.size());

    ObjectId root_node{};
    std::memcpy(root_node.data(), man_bytes.data() + 8, 32);
    if (!is_zero_id(root_node)) {
        // Iterative DFS to avoid deep stack frames and retain zero object payloads across traversal.
        // Track expanded FFTRNO01 nodes separately from out.objects so a file chunk whose arbitrary
        // bytes happen to match a later metadata node cannot suppress expanding that node.
        std::set<ObjectId> expanded_nodes;
        std::vector<std::pair<ObjectId, size_t>> stack;
        stack.emplace_back(root_node, 1);
        while (!stack.empty()) {
            auto [nid, depth] = stack.back();
            stack.pop_back();
            if (depth > kRevMaxTreeDepth) {
                throw std::runtime_error("metadata tree depth exceeds 256");
            }
            if (!expanded_nodes.insert(nid).second) continue;

            Bytes node_bytes = j.get_object(nid);
            if (node_bytes.size() < 108 || std::memcmp(node_bytes.data(), "FFTRNO01", 8) != 0) {
                throw std::runtime_error(("invalid FFTRNO01 metadata node: " + rev_hex_encode(nid)).c_str());
            }
            uint32_t klen = load_le32(node_bytes.data() + 8);
            if (node_bytes.size() != 108ULL + klen) {
                throw std::runtime_error(("invalid FFTRNO01 node length: " + rev_hex_encode(nid)).c_str());
            }
            if (node_bytes.size() > kRevMaxObjectBytes) {
                throw std::runtime_error(("metadata node exceeds 256 KiB: " + rev_hex_encode(nid)).c_str());
            }
            out.objects[nid] = static_cast<uint32_t>(node_bytes.size());

            ObjectId val_id{}, left_id{}, right_id{};
            std::memcpy(val_id.data(), node_bytes.data() + 12, 32);
            std::memcpy(left_id.data(), node_bytes.data() + 44, 32);
            std::memcpy(right_id.data(), node_bytes.data() + 76, 32);

            if (!is_zero_id(val_id) && !out.objects.contains(val_id)) {
                if (!j.has_local_object(val_id)) {
                    throw std::runtime_error(("referenced leaf object is not locally hydrated: " + rev_hex_encode(val_id)).c_str());
                }
                uint64_t vsz = j.object_size(val_id);
                if (vsz > kRevMaxObjectBytes) {
                    throw std::runtime_error(("referenced leaf object exceeds 256 KiB: " + rev_hex_encode(val_id)).c_str());
                }
                out.objects[val_id] = static_cast<uint32_t>(vsz);
            }
            if (!is_zero_id(right_id)) stack.emplace_back(right_id, depth + 1);
            if (!is_zero_id(left_id)) stack.emplace_back(left_id, depth + 1);
        }
    }

    uint64_t total_bytes = 0;
    for (const auto& [_, sz] : out.objects) total_bytes += sz;
    out.object_count = out.objects.size();
    out.payload_bytes = total_bytes;
    return out;
}

bool LocalRevisionProvider::has_object(const ObjectId& id) const {
    std::lock_guard lock(container_.mutex_);
    if (container_.journal_->contains(kHistoryPrefix + "object/" + rev_hex_encode(id))) {
        return true;
    }
    return container_.journal_->has_local_object(id);
}

bool LocalRevisionProvider::has_revision_descriptor(const ObjectId& revision_id) const {
    std::lock_guard lock(container_.mutex_);
    if (!container_.journal_->has_local_object(revision_id)) return false;
    try {
        Bytes raw = container_.journal_->get_object(revision_id);
        return rev_decode_descriptor(raw).has_value();
    } catch (...) {
        return false;
    }
}

bool LocalRevisionProvider::has_complete_revision_closure(const ObjectId& revision_id) const {
    try {
        (void)collect_closure(revision_id);
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<ObjectId> LocalRevisionProvider::filter_missing_objects(const std::vector<ObjectId>& ids) const {
    std::lock_guard lock(container_.mutex_);
    std::vector<ObjectId> missing;
    auto& j = *container_.journal_;
    for (const auto& id : ids) {
        if (j.contains(kHistoryPrefix + "object/" + rev_hex_encode(id))) continue;
        if (!j.has_local_object(id)) missing.push_back(id);
    }
    return missing;
}

std::vector<RevPackRecord> LocalRevisionProvider::read_objects_batch(const std::vector<ObjectId>& ids) const {
    std::lock_guard lock(container_.mutex_);
    std::vector<RevPackRecord> out;
    out.reserve(ids.size());
    for (const auto& id : ids) {
        Bytes payload = container_.journal_->get_object(id);
        if (Journal::object_id(payload) != id) {
            throw std::runtime_error(("local object hash mismatch for " + rev_hex_encode(id)).c_str());
        }
        out.push_back({id, std::move(payload)});
    }
    return out;
}

size_t LocalRevisionProvider::import_objects(const std::vector<RevPackRecord>& records) {
    return import_objects_pinned(records, 0);
}

size_t LocalRevisionProvider::import_objects_pinned(const std::vector<RevPackRecord>& records,
                                                    uint64_t hydration_pin_id) {
    // Verify hashes before acquiring Container::mutex_ so hashing stays off the lock.
    for (const auto& rec : records) {
        if (rec.payload.size() > kRevMaxObjectBytes) {
            throw std::runtime_error("imported object exceeds 256 KiB");
        }
        if (Journal::object_id(rec.payload) != rec.object_id) {
            throw std::runtime_error(("imported object hash mismatch: " + rev_hex_encode(rec.object_id)).c_str());
        }
    }

    std::lock_guard lock(container_.mutex_);
    auto& j = *container_.journal_;
    const size_t max_muts = j.is_leveldb() ? 2048 : 32;
    const size_t max_bytes = j.is_leveldb() ? (8 * 1024 * 1024) : (512 * 1024);

    size_t imported = 0;
    std::vector<Mutation> batch;
    std::set<ObjectId> batch_seen;
    std::vector<ObjectId> pinned_ids;
    if (hydration_pin_id != 0) pinned_ids.reserve(records.size());
    size_t batch_bytes = 0;

    auto flush = [&]() {
        if (batch.empty()) return;
        j.transact(j.sequence(), batch);
        batch.clear();
        batch_seen.clear();
        batch_bytes = 0;
    };

    for (const auto& rec : records) {
        if (hydration_pin_id != 0) pinned_ids.push_back(rec.object_id);
        if (batch_seen.contains(rec.object_id)) continue;
        forkfs::String key = kHistoryPrefix + "object/" + rev_hex_encode(rec.object_id);
        if (j.contains(key)) continue;
        if (!batch.empty() && (batch.size() >= max_muts || batch_bytes + rec.payload.size() > max_bytes)) {
            flush();
        }
        batch_seen.insert(rec.object_id);
        batch_bytes += rec.payload.size();
        batch.push_back({std::move(key), rec.payload});
        ++imported;
    }
    flush();
    if (hydration_pin_id != 0 && !pinned_ids.empty()) {
        container_.add_hydration_pin_objects_locked(hydration_pin_id, pinned_ids);
    }
    return imported;
}

std::vector<ObjectId> LocalRevisionProvider::pin_existing_and_find_missing(
    const std::vector<ObjectId>& candidates,
    uint64_t hydration_pin_id) {
    std::lock_guard lock(container_.mutex_);
    auto& j = *container_.journal_;
    std::vector<ObjectId> present;
    std::vector<ObjectId> missing;
    present.reserve(candidates.size());
    for (const auto& oid : candidates) {
        forkfs::String key = kHistoryPrefix + "object/" + rev_hex_encode(oid);
        if (j.contains(key)) {
            present.push_back(oid);
        } else {
            missing.push_back(oid);
        }
    }
    if (hydration_pin_id != 0 && !present.empty()) {
        container_.add_hydration_pin_objects_locked(hydration_pin_id, present);
    }
    return missing;
}

std::pair<std::vector<RevPackRecord>, std::vector<ObjectId>>
LocalRevisionProvider::read_and_pin_existing_objects(const std::vector<ObjectId>& ids,
                                                     uint64_t hydration_pin_id) {
    std::lock_guard lock(container_.mutex_);
    auto& j = *container_.journal_;
    std::vector<RevPackRecord> found;
    std::vector<ObjectId> present_ids;
    std::vector<ObjectId> missing;
    found.reserve(ids.size());
    present_ids.reserve(ids.size());
    for (const auto& oid : ids) {
        forkfs::String key = kHistoryPrefix + "object/" + rev_hex_encode(oid);
        if (j.contains(key)) {
            found.push_back({oid, j.get_object(oid)});
            present_ids.push_back(oid);
        } else {
            missing.push_back(oid);
        }
    }
    if (hydration_pin_id != 0 && !present_ids.empty()) {
        container_.add_hydration_pin_objects_locked(hydration_pin_id, present_ids);
    }
    return {std::move(found), std::move(missing)};
}

std::vector<ObjectId> LocalRevisionProvider::import_and_pin_revision(
    const std::vector<RevPackRecord>& records,
    const std::vector<ObjectId>& required_ids,
    const ObjectId& revision_id,
    PublishPinGuard& pin_out) {
    // Verify hashes off the lock, and release any prior pin before acquiring Container::mutex_.
    pin_out.release();
    for (const auto& rec : records) {
        if (rec.payload.size() > kRevMaxObjectBytes) {
            throw std::runtime_error("imported object exceeds 256 KiB");
        }
        if (Journal::object_id(rec.payload) != rec.object_id) {
            throw std::runtime_error(("imported object hash mismatch: " + rev_hex_encode(rec.object_id)).c_str());
        }
    }

    std::lock_guard lock(container_.mutex_);
    auto& j = *container_.journal_;
    const size_t max_muts = j.is_leveldb() ? 2048 : 32;
    const size_t max_bytes = j.is_leveldb() ? (8 * 1024 * 1024) : (512 * 1024);

    std::vector<Mutation> batch;
    std::set<ObjectId> batch_seen;
    size_t batch_bytes = 0;
    auto flush = [&]() {
        if (batch.empty()) return;
        j.transact(j.sequence(), batch);
        batch.clear();
        batch_seen.clear();
        batch_bytes = 0;
    };

    for (const auto& rec : records) {
        if (batch_seen.contains(rec.object_id)) continue;
        forkfs::String key = kHistoryPrefix + "object/" + rev_hex_encode(rec.object_id);
        if (j.contains(key)) continue;
        if (!batch.empty() && (batch.size() >= max_muts || batch_bytes + rec.payload.size() > max_bytes)) {
            flush();
        }
        batch_seen.insert(rec.object_id);
        batch_bytes += rec.payload.size();
        batch.push_back({std::move(key), rec.payload});
    }
    flush();

    // Re-check all required_ids while STILL holding Container::mutex_ so online GC cannot
    // sweep anything between presence check and publish_pin acquisition.
    std::vector<ObjectId> still_missing;
    for (const auto& id : required_ids) {
        if (j.contains(kHistoryPrefix + "object/" + rev_hex_encode(id))) continue;
        if (!j.has_local_object(id)) still_missing.push_back(id);
    }
    if (!still_missing.empty()) {
        return still_missing;
    }

    // Acquire persistent publish_pin under the exact same Container::mutex_ lock.
    forkfs::String pin_id = container_.acquire_publish_pin_locked(revision_id);
    pin_out = PublishPinGuard::adopt(container_, std::move(pin_id));
    return {};
}

bool LocalRevisionProvider::bind_local_revision(const forkfs::String& local_name, const ObjectId& revision_id) {
    validate_local_revision_name(local_name);
    std::lock_guard lock(container_.mutex_);
    auto& j = *container_.journal_;
    Bytes desc_bytes = j.get_object(revision_id);
    if (!rev_decode_descriptor(desc_bytes)) {
        throw std::runtime_error(("cannot bind non-FFREV001 object as local revision: " + rev_hex_encode(revision_id)).c_str());
    }
    const forkfs::String key = kHistoryPrefix + "revision/" + local_name;
    if (j.contains(key)) {
        if (j.root_object(key) == revision_id) return false; // Idempotent re-bind to identical revision
        throw std::runtime_error(("local revision name already exists: " + local_name).c_str());
    }
    j.transact(j.sequence(), {{key, std::nullopt, revision_id}});
    return true;
}

void LocalRevisionProvider::unbind_local_revision(const forkfs::String& local_name,
                                                  const ObjectId& expected_revision_id) {
    std::lock_guard lock(container_.mutex_);
    auto& j = *container_.journal_;
    const forkfs::String key = kHistoryPrefix + "revision/" + local_name;
    if (j.contains(key) && j.root_object(key) == expected_revision_id) {
        j.transact(j.sequence(), {{key, std::nullopt, std::nullopt}});
    }
}

// ==================== ReadCache ====================

ReadCache::ReadCache(size_t max_bytes) : max_bytes_(max_bytes) {}

std::optional<Bytes> ReadCache::try_get(const ObjectId& id) {
    std::lock_guard lock(mutex_);
    auto it = index_.find(id);
    if (it == index_.end()) return std::nullopt;
    lru_.splice(lru_.begin(), lru_, it->second);
    ++hits_;
    return it->second->payload;
}

void ReadCache::insert_locked(const ObjectId& id, Bytes payload) {
    if (max_bytes_ == 0 || payload.size() > max_bytes_) return;
    if (auto it = index_.find(id); it != index_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        return;
    }
    size_t sz = payload.size();
    while (sz > max_bytes_ - bytes_used_ && !lru_.empty()) {
        const auto& victim = lru_.back();
        bytes_used_ -= victim.payload.size();
        index_.erase(victim.id);
        lru_.pop_back();
        ++evictions_;
    }
    lru_.push_front(Entry{id, std::move(payload)});
    index_[id] = lru_.begin();
    bytes_used_ += sz;
}

void ReadCache::put_verified(const ObjectId& id, Bytes payload) {
    if (Journal::object_id(payload) != id) {
        throw std::runtime_error(("ReadCache refused object with hash mismatch: " + rev_hex_encode(id)).c_str());
    }
    std::lock_guard lock(mutex_);
    insert_locked(id, std::move(payload));
}

Bytes ReadCache::get_or_fetch(const ObjectId& id, const std::function<Bytes(const ObjectId&)>& fetcher) {
    std::shared_ptr<InFlight> flight;
    bool leader = false;

    {
        std::unique_lock lock(mutex_);
        if (auto it = index_.find(id); it != index_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            ++hits_;
            return it->second->payload;
        }
        if (auto fit = inflight_.find(id); fit != inflight_.end()) {
            ++coalesced_;
            flight = fit->second;
            flight->cv.wait(lock, [&] { return flight->done; });
            if (flight->error) std::rethrow_exception(flight->error);
            return flight->payload;
        }
        ++misses_;
        flight = std::make_shared<InFlight>();
        inflight_[id] = flight;
        leader = true;
    }

    (void)leader;
    try {
        Bytes fetched = fetcher(id);
        if (Journal::object_id(fetched) != id) {
            throw std::runtime_error(("fetched object hash mismatch: " + rev_hex_encode(id)).c_str());
        }
        {
            std::lock_guard lock(mutex_);
            insert_locked(id, fetched);
            flight->payload = fetched;
            flight->done = true;
            inflight_.erase(id);
        }
        flight->cv.notify_all();
        return fetched;
    } catch (...) {
        {
            std::lock_guard lock(mutex_);
            flight->error = std::current_exception();
            flight->done = true;
            inflight_.erase(id);
        }
        flight->cv.notify_all();
        throw;
    }
}

void ReadCache::clear() {
    std::lock_guard lock(mutex_);
    lru_.clear();
    index_.clear();
    bytes_used_ = 0;
}

ReadCache::Stats ReadCache::stats() const {
    std::lock_guard lock(mutex_);
    return Stats{hits_, misses_, coalesced_, evictions_, bytes_used_, index_.size()};
}

} // namespace forkfs
