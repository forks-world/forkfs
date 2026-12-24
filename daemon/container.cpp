#include "container.h"
#include "level_store.h"
#include "namespace.h"
#include "metadata_tree.h"
#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#ifdef FORKFS_TEST_FAULTS
#include <cstdlib>
#endif
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace forkfs {
namespace {
using Anchor = std::array<unsigned char, 4096>;
struct Fd {
    int n;
    ~Fd() { if (n >= 0) close(n); }
};
[[noreturn]] void fail(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
uint64_t decode_le(const unsigned char* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8*i);
    return v;
}
void encode_le(unsigned char* p, uint64_t v, size_t n) {
    for (size_t i = 0; i < n; ++i) p[i] = static_cast<unsigned char>(v >> (8*i));
}
uint32_t crc(const unsigned char* p, size_t n) {
    uint32_t v = 0xffffffff;
    for (size_t i = 0; i < n; ++i) {
        v ^= p[i];
        for (int b = 0; b < 8; ++b) v = (v >> 1) ^ ((v & 1) ? 0x82f63b78 : 0);
    }
    return v ^ 0xffffffff;
}
void read_at(int fd, void* data, size_t n, off_t offset) {
    auto* p = static_cast<unsigned char*>(data);
    while (n) {
        auto r = pread(fd, p, n, offset);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) fail("pread");
        require(r != 0, "truncated container");
        p += r; n -= r; offset += r;
    }
}
void write_at(int fd, const void* data, size_t n, off_t offset) {
    auto* p = static_cast<const unsigned char*>(data);
    while (n) {
        auto r = pwrite(fd, p, n, offset);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) fail("pwrite");
        require(r != 0, "zero length write");
        p += r; n -= r; offset += r;
    }
}
void durable(int fd) {
    if (fsync(fd) < 0) fail("fsync");
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC) < 0) fail("F_FULLFSYNC");
#endif
}
forkfs::String json_string(const forkfs::String& value) {
    forkfs::String result="\"";const char* hex="0123456789abcdef";
    for(unsigned char c:value) {
        if(c=='"' || c=='\\'){result+='\\';result+=static_cast<char>(c);}
        else if(c<32){result+="\\u00";result+=hex[c>>4];result+=hex[c&15];}
        else result+=static_cast<char>(c);
    }
    return result+'"';
}
bool valid(const Anchor& a) {
    return !memcmp(a.data(), "FORKFS00", 8) &&
        decode_le(a.data()+4092, 4) == crc(a.data(), 4092);
}
void supported(const Anchor& a) {
    require(decode_le(a.data()+8, 2) == 0 && decode_le(a.data()+10, 2) == 0,
            "unsupported container version");
    require(decode_le(a.data()+12, 4) == 4096, "unsupported anchor size");
    require(decode_le(a.data()+40, 8) == 0 && decode_le(a.data()+48, 8) == 0,
            "unsupported container features");
    require(decode_le(a.data()+56, 8) == 16*1024*1024, "unsupported segment span");
    if (decode_le(a.data()+64,8)==0) {
        for (size_t i=64;i<120;++i) require(a[i]==0,"invalid empty checkpoint reference");
        require(decode_le(a.data()+120,8)==65536,"invalid initial replay offset");
    }
    for (size_t i = 136; i < 4092; ++i)
        require(a[i] == 0, "nonzero reserved anchor field");
    bool nonzero = false;
    for (size_t i = 16; i < 32; ++i) nonzero |= a[i] != 0;
    require(nonzero, "invalid repository identity");
}
}

void Container::create(const forkfs::String& path) {
#ifdef FORKFS_LEGACY_DEFAULT
    create_legacy(path);
#else
    LevelStore::create(path);
#endif
}
void Container::create_legacy(const forkfs::String& path) {
    // O_EXCL prevents destructive reinitialization, including through symlinks.
    Fd fd{open(path.c_str(), O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW, 0600)};
    if (fd.n < 0) fail("create container");
    if (flock(fd.n, LOCK_EX|LOCK_NB) < 0) fail("lock container");
    std::array<unsigned char, 65536> header{};
    Anchor a{};
    memcpy(a.data(), "FORKFS00", 8);
    encode_le(a.data()+12, 4096, 4);
    Fd random{open("/dev/urandom", O_RDONLY|O_CLOEXEC)};
    if (random.n < 0) fail("open entropy source");
    size_t done = 0;
    while (done != 16) {
        auto n = read(random.n, a.data()+16+done, 16-done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("read entropy");
        require(n != 0, "entropy source ended");
        done += n;
    }
    encode_le(a.data()+32, 1, 8);
    encode_le(a.data()+56, 16*1024*1024, 8);
    encode_le(a.data()+120, 65536, 8);
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    encode_le(a.data()+128, static_cast<uint64_t>(now), 8);
    encode_le(a.data()+4092, crc(a.data(), 4092), 4);
    memcpy(header.data(), a.data(), a.size());
    memcpy(header.data()+4096, a.data(), a.size());
    write_at(fd.n, header.data(), header.size(), 0);
    durable(fd.n);
    auto parent = std::filesystem::path(std::string_view(path)).parent_path();
    if (parent.empty()) parent = ".";
    Fd dir{open(parent.c_str(), O_RDONLY|O_DIRECTORY|O_CLOEXEC)};
    if (dir.n < 0) fail("open parent directory");
    if (fsync(dir.n) < 0) fail("sync parent directory");
    // On error the incomplete file remains for inspection; never remove a path
    // that another process might have replaced while initialization was running.
}

Container::Container(const forkfs::String& path)
    :repository_path_(path),allocation_cache_(std::make_unique<AllocationCache>()),
     metadata_node_cache_(std::make_unique<MetadataNodeCache>()),tree_height_cache_(std::make_unique<TreeHeightCache>()),
     gc_(std::make_unique<GcEngine>(*this)) {
    struct stat backing{};
    if(lstat(path.c_str(),&backing)==0 && S_ISDIR(backing.st_mode)) {
        journal_=std::make_unique<Journal>(path);id_=journal_->repository();
        {
            std::lock_guard lock(mutex_);
            reload_remote_backings_locked();
        }
        Namespace::recover_orphans(*this);
        if (const char* env = std::getenv("FORKFS_DURABILITY"); env && forkfs::String(env) == "buffered") {
            uint32_t ms = 50;
            if (const char* fenv = std::getenv("FORKFS_FLUSH_MS"); fenv && *fenv) {
                char* end = nullptr;
                unsigned long v = std::strtoul(fenv, &end, 10);
                if (end && *end == '\0' && v <= 60000) ms = static_cast<uint32_t>(v);
            }
            set_durability(DurabilityMode::Buffered, ms);
        }
        return;
    }
    Fd fd{open(path.c_str(), O_RDWR|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)};
    if (fd.n < 0) fail("open container");
    struct stat st{};
    if (fstat(fd.n, &st) < 0) fail("stat container");
    require(S_ISREG(st.st_mode), "container must be a regular file");
    if (flock(fd.n, LOCK_EX|LOCK_NB) < 0) fail("container already owned");
    require(st.st_size >= 65536, "truncated container header");
    Anchor a{}, b{};
    read_at(fd.n, a.data(), a.size(), 0);
    read_at(fd.n, b.data(), b.size(), 4096);
    bool va = valid(a), vb = valid(b);
    require(va || vb, "no valid container anchor");
    // A checksum-valid unsupported header is never silently downgraded.
    if (va) supported(a);
    if (vb) supported(b);
    if (va && vb) {
        require(!memcmp(a.data()+16, b.data()+16, 16), "anchor identity mismatch");
        if (decode_le(a.data()+32,8) == decode_le(b.data()+32,8))
            require(a == b, "conflicting anchors at the same generation");
    }
    const auto& chosen = !vb || (va && decode_le(a.data()+32,8) >= decode_le(b.data()+32,8)) ? a : b;
    std::array<unsigned char, 57344> reserved{};
    read_at(fd.n, reserved.data(), reserved.size(), 8192);
    for (auto c : reserved) require(c == 0, "nonzero reserved container region");
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 16; i < 32; ++i) {
        id_ += hex[chosen[i] >> 4]; id_ += hex[chosen[i] & 15];
    }
    degraded_ = !va || !vb;
    std::array<unsigned char,16> repository{};
    std::copy_n(chosen.data()+16,16,repository.begin());
    Checkpoint checkpoint;
    checkpoint.offset=decode_le(chosen.data()+64,8);
    checkpoint.length=decode_le(chosen.data()+72,8);
    checkpoint.sequence=decode_le(chosen.data()+80,8);
    std::copy_n(chosen.data()+88,32,checkpoint.hash.begin());
    checkpoint.replay_start=decode_le(chosen.data()+120,8);
    journal_ = std::make_unique<Journal>(fd.n,repository,checkpoint);
    anchor_=chosen;
    anchor_offset_=(&chosen==&a)?0:4096;
    fd_ = fd.n; fd.n = -1;
}
Container::~Container() {
    if (gc_) { gc_->stop_worker(); (void)gc_->cancel(); }
    stop_compaction();
    stop_flush_worker();
    if (journal_) {
        std::shared_ptr<RemoteObjectSource> detached;
        {
            std::lock_guard lock(mutex_);
            detached = journal_->remote_source();
            journal_->set_remote_source(nullptr);
        }
        detached.reset();
    }
    if (journal_ && !journal_->requires_reopen()) {
        try { journal_->sync(); } catch (...) {}
    }
    if (fd_ >= 0) close(fd_);
}
void Container::start_flush_worker(uint32_t interval_ms) {
    stop_flush_worker();
    if (interval_ms == 0 || !journal_ || !journal_->is_leveldb()) return;
    std::lock_guard lock(flush_lifecycle_mutex_);
    flush_stop_ = false;
    flush_interval_ms_ = interval_ms;
    flush_thread_ = std::thread([this]() {
        std::unique_lock lk(flush_lifecycle_mutex_);
        while (!flush_stop_) {
            flush_cv_.wait_for(lk, std::chrono::milliseconds(flush_interval_ms_),
                               [this]() { return flush_stop_; });
            if (flush_stop_) break;
            lk.unlock();
            try {
                if (journal_ && !journal_->requires_reopen()) journal_->sync();
            } catch (...) {}
            lk.lock();
        }
    });
}
void Container::stop_flush_worker() {
    std::thread to_join;
    {
        std::lock_guard lock(flush_lifecycle_mutex_);
        flush_stop_ = true;
        flush_cv_.notify_all();
        to_join = std::move(flush_thread_);
    }
    if (to_join.joinable()) to_join.join();
}
void Container::set_durability(DurabilityMode mode, uint32_t flush_interval_ms) {
    if (!journal_ || !journal_->is_leveldb()) return;
    if (mode == DurabilityMode::Strict) {
        stop_flush_worker();
        journal_->set_durability(DurabilityMode::Strict);
    } else {
        journal_->set_durability(DurabilityMode::Buffered);
        start_flush_worker(flush_interval_ms);
    }
}
DurabilityMode Container::durability() const {
    return journal_ ? journal_->durability() : DurabilityMode::Strict;
}
void Container::sync() {
    if (journal_) journal_->sync();
}
void Container::gc_pin_manifest_locked(const std::array<unsigned char,32>& manifest) {
    if (gc_) gc_->pin_manifest_locked(manifest);
}
GcStatus Container::gc_start(const GcOptions& options) { return gc_->start(options); }
GcStatus Container::gc_step() { return gc_->step(); }
GcStatus Container::gc_run(const GcOptions& options) { return gc_->run(options); }
GcStatus Container::gc_cancel() { return gc_->cancel(); }
GcStatus Container::gc_status() const { return gc_->status(); }
void Container::start_gc_worker() { gc_->start_worker(); }
void Container::stop_gc_worker() { gc_->stop_worker(); }
GcStatus Container::trigger_gc(const GcOptions& options) { return gc_->trigger_background(options); }
bool Container::wait_gc_idle(std::chrono::milliseconds timeout) { return gc_->wait_idle(timeout); }
void Container::put(const forkfs::String& key,const std::vector<unsigned char>& value) {
    require(!key.starts_with(forkfs::String("\0forkfs/",8)) && !key.starts_with(forkfs::String("\0forkfs-history/",16)),"reserved filesystem key");
    std::lock_guard lock(mutex_);
    journal_->put(key,value);
}
std::vector<unsigned char> Container::get(const forkfs::String& key) const {
    std::lock_guard lock(mutex_); return journal_->get(key);
}
void Container::transact(uint64_t expected,const std::vector<Mutation>& mutations) {
    for(const auto& m:mutations)
        require(!m.key.starts_with(forkfs::String("\0forkfs/",8)) && !m.key.starts_with(forkfs::String("\0forkfs-history/",16)),"reserved filesystem key");
    std::lock_guard lock(mutex_); journal_->transact(expected,mutations);
}
std::vector<std::vector<unsigned char>> Container::get_many(const std::vector<forkfs::String>& keys) const {
    std::lock_guard lock(mutex_);
    std::vector<std::vector<unsigned char>> result;
    for(const auto& key:keys) result.push_back(journal_->get(key));
    return result;
}
void Container::verify() const { std::lock_guard lock(mutex_); journal_->verify(); }
void Container::checkpoint() {
    std::lock_guard lock(mutex_);
    if(journal_->is_leveldb()){journal_->compact();return;}
    const auto generation=decode_le(anchor_.data()+32,8);
    require(generation!=UINT64_MAX,"anchor generation exhausted");
    auto c=journal_->checkpoint();
    auto next=anchor_;
    encode_le(next.data()+32,generation+1,8);
    encode_le(next.data()+64,c.offset,8); encode_le(next.data()+72,c.length,8);
    encode_le(next.data()+80,c.sequence,8); memcpy(next.data()+88,c.hash.data(),32);
    encode_le(next.data()+120,c.replay_start,8);
    encode_le(next.data()+4092,crc(next.data(),4092),4);
    auto target=anchor_offset_^4096;
    try {
        write_at(fd_,next.data(),next.size(),target);
#ifdef FORKFS_TEST_FAULTS
        const char* crash=std::getenv("FORKFS_TEST_CRASH");
        if(crash && !strcmp(crash,"anchor_written")) _exit(86);
#endif
        durable(fd_);
#ifdef FORKFS_TEST_FAULTS
        if(crash && !strcmp(crash,"anchor_synced")) _exit(86);
#endif
        anchor_=next; anchor_offset_=target; degraded_=false;
    } catch(...) { journal_->poison(); throw; }
}
forkfs::String Container::storage_engine() const {
    std::lock_guard lock(mutex_);return journal_->is_leveldb()?"leveldb":"legacy";
}
forkfs::String Container::storage_profile() const {
    std::lock_guard lock(mutex_);return "{\"metadata_prepare_ns\":"+forkfs::to_string(metadata_prepare_ns_)+",\"storage_metrics\":"+journal_->metrics_json(true)+"}\n";
}
forkfs::String Container::status() const {
    const auto gcs = gc_ ? gc_->status() : GcStatus{};
    std::lock_guard lock(mutex_);
    auto rsrc = journal_->remote_source();
    RemoteTierStats rstats = rsrc ? rsrc->stats() : RemoteTierStats{};
    const bool offline_complete = (remote_backing_count_ == 0);
    forkfs::String out = "{\"service\":\"forkfsd\",\"state\":\"" +
        (journal_->is_leveldb()?forkfs::String("leveldb"):forkfs::String("object-journal")) + "\",\"storage_engine\":\"" +
        (journal_->is_leveldb()?forkfs::String("leveldb"):forkfs::String("legacy")) + "\",\"storage_format\":\"" +
        (journal_->is_leveldb()?journal_->level_store().format():forkfs::String("legacy")) + "\",\"repository_id\":\"" + id_ +
        "\",\"degraded_anchor\":" + (degraded_ ? "true" : "false") +
        ",\"mounted\":false,\"transactions_supported\":true,\"requires_reopen\":"+(journal_->requires_reopen()?"true":"false")+",\"last_committed_seq\":" +
        forkfs::to_string(journal_->sequence()) + ",\"checkpoint_seq\":" +
        forkfs::to_string(decode_le(anchor_.data()+80,8)) + ",\"replayed_transactions\":" +
        forkfs::to_string(journal_->replayed()) + ",\"indexed_objects\":" +
        forkfs::to_string(journal_->objects()) + ",\"object_roots\":" + forkfs::to_string(journal_->count()) +
        ",\"compaction_running\":" + (compaction_running_ ? "true" : "false") +
        ",\"compaction_queued\":" + forkfs::to_string(compaction_queue_.size()) +
        ",\"compaction_active\":" + (compaction_active_ ? "true" : "false") +
        ",\"compaction_completed\":" + forkfs::to_string(compaction_completed_) +
        ",\"compaction_races\":" + forkfs::to_string(compaction_races_) +
        ",\"compaction_failures\":" + forkfs::to_string(compaction_failures_) +
        ",\"compaction_last_error\":" + json_string(compaction_error_) +
        ",\"gc_active\":" + (gcs.active ? "true" : "false") +
        ",\"gc_phase\":" + json_string(gcs.phase) +
        ",\"gc_rounds_completed\":" + forkfs::to_string(gcs.rounds_completed) +
        ",\"gc_total_collected_objects\":" + forkfs::to_string(gcs.total_collected_objects) +
        ",\"gc_total_reclaimed_bytes\":" + forkfs::to_string(gcs.total_reclaimed_bytes) +
        ",\"offline_complete\":" + (offline_complete ? "true" : "false") +
        ",\"remote_backings\":" + forkfs::to_string(remote_backing_count_) +
        ",\"tiered_remote_attached\":" + (rstats.attached ? "true" : "false");
    if (rstats.attached) {
        out += ",\"read_cache_hits\":" + forkfs::to_string(rstats.cache_hits) +
               ",\"read_cache_misses\":" + forkfs::to_string(rstats.cache_misses) +
               ",\"read_cache_bytes\":" + forkfs::to_string(rstats.cache_bytes) +
               ",\"remote_fetches\":" + forkfs::to_string(rstats.remote_fetches) +
               ",\"remote_errors\":" + forkfs::to_string(rstats.remote_errors) +
               ",\"remote_active_pins\":" + forkfs::to_string(rstats.active_pins) +
               ",\"last_remote_error\":" + json_string(rstats.last_error);
    }
    out += ",\"metadata_prepare_ns\":" + forkfs::to_string(metadata_prepare_ns_) +
        ",\"storage_metrics\":" + journal_->metrics_json() +
        ",\"uncommitted_tail\":" + (journal_->pending_tail() ? "true" : "false") + "}\n";
    return out;
}
}

namespace forkfs {
size_t Container::collect_garbage() {
    require(!gc_ || !gc_->status().active,"GC round already active");
    size_t removed = 0;
    bool pruned_backings = false;
    {
    std::lock_guard lock(mutex_);auto& j=*journal_;
    require(j.is_leveldb(),"physical GC requires LevelDB");
    require(handles_.empty() && !compaction_running_,"GC requires an idle offline repository");
    for(const auto& pin:directory_pins_)require(pin.expired(),"GC requires closed directory cursors");
    j.verify();
    const forkfs::String h("\0forkfs-history/",16);
    using Id=std::array<unsigned char,32>;std::set<Id> live;std::set<Id> live_remote_refs;std::set<std::pair<Id,int>> expanded;
    auto mark=[&](const Id& id){auto payload=j.get_object(id);live.insert(id);return payload;};
    auto extract=[](const std::vector<unsigned char>& b,size_t at){
        require(at<=b.size() && b.size()-at>=32,"truncated GC reference");Id id{};std::copy_n(b.data()+at,32,id.begin());return id;
    };
    std::vector<std::pair<Id,int>> pending;
    auto trace=[&](Id id,int kind){if(id!=Id{})pending.emplace_back(id,kind);};
    std::vector<forkfs::String> registry;
    for(const auto& key:j.keys("")) {
        if(key.starts_with(h+"object/")){registry.push_back(key);continue;}
        auto id=j.root_object(key);auto b=mark(id);
        if(key.starts_with(h+"world/"))trace(id,1);
        else if(key.starts_with(h+"orphan/") && key.ends_with("/tree"))trace(id,1);
        else if(key.starts_with(h+"revision/"))trace(id,0);
        else if(key.starts_with(h+"base/")){require(b.size()==32,"invalid GC base");trace(extract(b,0),0);}
        else if(key.starts_with(h+"publish_pin/")){require(b.size()==32,"invalid GC publish pin");trace(extract(b,0),0);}
    }
    for(const auto& [_, oids]:hydration_pins_) {
        for(const auto& oid:oids)if(oid!=Id{})mark(oid);
    }
    while(!pending.empty()) {
        auto [id,kind]=pending.back();pending.pop_back();
        if(!expanded.insert({id,kind}).second)continue;
        auto b=mark(id);
        if(kind==0) {
            require(b.size()==80 && !memcmp(b.data(),"FFREV001",8),"invalid GC revision");
            auto manifest=extract(b,8);
            if(manifest!=Id{}) {
                if(j.has_local_object(manifest) || !j.is_remote_backed(manifest)) trace(manifest,1);
                else live_remote_refs.insert(manifest);
            }
            auto parent=extract(b,40);
            if(parent!=Id{}) {
                if(j.has_local_object(parent) || !j.is_remote_backed(parent)) trace(parent,0);
                else live_remote_refs.insert(parent);
            }
        } else if(kind==1) {
            require(b.size()==40 && !memcmp(b.data(),"FFTREE01",8),"GC requires CoW tree manifests");
            trace(extract(b,8),2);
        } else {
            require(b.size()>=108 && !memcmp(b.data(),"FFTRNO01",8) &&
                    decode_le(b.data()+8,4)==b.size()-108,"invalid GC tree node");
            auto val_id=extract(b,12);
            if(j.has_local_object(val_id) || !j.is_remote_backed(val_id)) mark(val_id);
            else live_remote_refs.insert(val_id);
            trace(extract(b,44),2);trace(extract(b,76),2);
        }
    }
    // Registry names are internal staging/index roots, not user retention pins.
    // Remove only unreachable entries; live indices remain usable for dedup.
    std::vector<forkfs::String> obsolete;
    for(const auto& key:registry)if(!live.contains(j.root_object(key)))obsolete.push_back(key);
    removed=j.collect(j.sequence(),live,obsolete);
    pruned_backings = prune_unreachable_remote_backings_locked(live, live_remote_refs);
    allocation_cache_->prune();
    metadata_node_cache_->prune();
    tree_height_cache_->prune();
    (void)j.level_store().reclaim_segments(true,true);
    j.compact();
    }
    if (pruned_backings) {
        if (auto src = remote_source()) src->refresh_backings();
    }
    return removed;
}
}

namespace forkfs {
forkfs::String Container::space_json() const {
    std::lock_guard lock(mutex_);struct statvfs st{};if(statvfs(repository_path_.c_str(),&st))fail("statvfs");
    return "{\"block_size\":"+forkfs::to_string(st.f_frsize)+",\"blocks\":"+forkfs::to_string(st.f_blocks)+
        ",\"free_blocks\":"+forkfs::to_string(st.f_bfree)+",\"available_blocks\":"+forkfs::to_string(st.f_bavail)+
        ",\"files\":"+forkfs::to_string(st.f_files)+",\"free_files\":"+forkfs::to_string(st.f_ffree)+"}\n";
}

forkfs::String Container::acquire_publish_pin_locked(const std::array<unsigned char,32>& revision_id) {
    auto descriptor = journal_->get_object(revision_id);
    require(descriptor.size() == 80 && !memcmp(descriptor.data(), "FFREV001", 8),
            "cannot pin invalid or missing revision");
    std::array<unsigned char, 16> raw_pin{};
    Fd rnd{open("/dev/urandom", O_RDONLY | O_CLOEXEC)};
    if (rnd.n < 0) fail("open /dev/urandom");
    size_t got = 0;
    while (got < raw_pin.size()) {
        auto r = read(rnd.n, raw_pin.data() + got, raw_pin.size() - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) fail("read /dev/urandom");
        got += static_cast<size_t>(r);
    }
    const char* hex = "0123456789abcdef";
    forkfs::String pin_id;
    pin_id.reserve(32);
    for (unsigned char c : raw_pin) {
        pin_id.push_back(hex[c >> 4]);
        pin_id.push_back(hex[c & 15]);
    }
    const forkfs::String h("\0forkfs-history/", 16);
    std::vector<unsigned char> payload(revision_id.begin(), revision_id.end());
    journal_->transact(journal_->sequence(), {{h + "publish_pin/" + pin_id, std::move(payload)}});
    return pin_id;
}

forkfs::String Container::acquire_publish_pin(const std::array<unsigned char,32>& revision_id) {
    std::lock_guard lock(mutex_);
    return acquire_publish_pin_locked(revision_id);
}

uint64_t Container::begin_hydration_pin() {
    std::lock_guard lock(mutex_);
    uint64_t id = next_hydration_pin_id_++;
    hydration_pins_.emplace(id, std::vector<std::array<unsigned char, 32>>{});
    return id;
}

void Container::add_hydration_pin_objects_locked(
    uint64_t pin_id, const std::vector<std::array<unsigned char, 32>>& objects) {
    if (objects.empty()) return;
    auto it = hydration_pins_.find(pin_id);
    if (it != hydration_pins_.end()) {
        it->second.insert(it->second.end(), objects.begin(), objects.end());
    }
    if (gc_) gc_->pin_objects_locked(objects);
}

void Container::end_hydration_pin(uint64_t pin_id) {
    std::lock_guard lock(mutex_);
    hydration_pins_.erase(pin_id);
}

void Container::release_publish_pin(const forkfs::String& pin_id) {
    require(!pin_id.empty() && pin_id.size() <= 64 &&
            std::all_of(pin_id.begin(), pin_id.end(), [](unsigned char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            }),
            "invalid publish pin id");
    std::lock_guard lock(mutex_);
    const forkfs::String key = forkfs::String("\0forkfs-history/", 16) + "publish_pin/" + pin_id;
    if (!journal_->contains(key)) return;
    journal_->transact(journal_->sequence(), {{key, std::nullopt}});
}

std::vector<std::pair<forkfs::String,std::array<unsigned char,32>>> Container::list_publish_pins() const {
    std::lock_guard lock(mutex_);
    const forkfs::String pfx = forkfs::String("\0forkfs-history/", 16) + "publish_pin/";
    std::vector<std::pair<forkfs::String, std::array<unsigned char,32>>> out;
    for (const auto& key : journal_->keys(pfx)) {
        auto b = journal_->get(key);
        require(b.size() == 32, "invalid publish pin record");
        std::array<unsigned char, 32> rev{};
        std::copy_n(b.data(), 32, rev.begin());
        out.emplace_back(key.substr(pfx.size()), rev);
    }
    return out;
}

namespace {
void validate_remote_name(const forkfs::String& name) {
    require(!name.empty() && name.size() <= 64 && name != "." && name != ".." &&
            std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            }),
            "invalid remote name");
}

forkfs::String normalize_remote_endpoint(forkfs::String ep) {
    while (!ep.empty() && ep.back() == '/') ep.pop_back();
    require(!ep.empty() && ep.size() <= 1024, "invalid remote endpoint length");
    require(ep.starts_with("http://") || ep.starts_with("https://"),
            "remote endpoint must start with http:// or https://");
    for (unsigned char c : ep) {
        require(c > 0x20 && c < 0x7f && c != '?' && c != '#',
                "remote endpoint contains invalid characters");
    }
    size_t scheme_end = ep.find("://") + 3;
    require(scheme_end < ep.size() && ep[scheme_end] != '/', "remote endpoint missing host");
    size_t path_pos = ep.find('/', scheme_end);
    forkfs::String authority = (path_pos == forkfs::String::npos) ? ep.substr(scheme_end) : ep.substr(scheme_end, path_pos - scheme_end);
    require(authority.find('@') == forkfs::String::npos, "remote endpoint must not contain userinfo credentials");
    return ep;
}

void validate_remote_repo_id(const forkfs::String& repo_id) {
    require(repo_id.size() == 32 &&
            std::all_of(repo_id.begin(), repo_id.end(), [](unsigned char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            }),
            "remote repository_id must be 32 lowercase hex characters");
}

RemoteProfile decode_remote_profile(const forkfs::String& name, const std::vector<unsigned char>& raw) {
    forkfs::String s(raw.begin(), raw.end());
    require(s.size() >= 10 && s.starts_with("FFREM001\n"), "corrupt remote profile record");
    size_t nl = s.find('\n', 9);
    require(nl != forkfs::String::npos, "corrupt remote profile record");
    forkfs::String ep = normalize_remote_endpoint(s.substr(9, nl - 9));
    forkfs::String rid = s.substr(nl + 1);
    require(rid.find('\n') == forkfs::String::npos, "corrupt remote profile record");
    validate_remote_repo_id(rid);
    return RemoteProfile{name, std::move(ep), std::move(rid)};
}
} // namespace

RemoteProfile Container::set_remote(const forkfs::String& name, const forkfs::String& endpoint, const forkfs::String& repository_id) {
    validate_remote_name(name);
    forkfs::String ep = normalize_remote_endpoint(endpoint);
    forkfs::String rid = repository_id.empty() ? id_ : repository_id;
    validate_remote_repo_id(rid);
    forkfs::String encoded = "FFREM001\n" + ep + "\n" + rid;
    std::vector<unsigned char> payload(encoded.begin(), encoded.end());
    const forkfs::String key = forkfs::String("\0forkfs-history/", 16) + "remote/" + name;
    std::lock_guard lock(mutex_);
    journal_->transact(journal_->sequence(), {{key, std::move(payload)}});
    return RemoteProfile{name, std::move(ep), std::move(rid)};
}

void Container::remove_remote(const forkfs::String& name) {
    validate_remote_name(name);
    const forkfs::String key = forkfs::String("\0forkfs-history/", 16) + "remote/" + name;
    std::lock_guard lock(mutex_);
    require(journal_->contains(key), "remote not found");
    journal_->transact(journal_->sequence(), {{key, std::nullopt}});
}

std::optional<RemoteProfile> Container::get_remote(const forkfs::String& name) const {
    validate_remote_name(name);
    const forkfs::String key = forkfs::String("\0forkfs-history/", 16) + "remote/" + name;
    std::lock_guard lock(mutex_);
    if (!journal_->contains(key)) return std::nullopt;
    return decode_remote_profile(name, journal_->get(key));
}

std::vector<RemoteProfile> Container::list_remotes() const {
    const forkfs::String pfx = forkfs::String("\0forkfs-history/", 16) + "remote/";
    std::lock_guard lock(mutex_);
    std::vector<RemoteProfile> out;
    for (const auto& key : journal_->keys(pfx)) {
        forkfs::String name = key.substr(pfx.size());
        validate_remote_name(name);
        out.push_back(decode_remote_profile(name, journal_->get(key)));
    }
    return out;
}

namespace {
void validate_record_id(const forkfs::String& id, const char* kind) {
    require(!id.empty() && id.size() <= 128 && id != "." && id != ".." &&
            std::all_of(id.begin(), id.end(), [](unsigned char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            }),
            kind);
}

// Protocol OpaqueId (§1.2): 1..128 printable ASCII bytes (0x21..0x7e).
void validate_opaque_id(const forkfs::String& id, const char* kind) {
    require(!id.empty() && id.size() <= 128 &&
            std::all_of(id.begin(), id.end(), [](unsigned char c) {
                return c >= 0x21 && c <= 0x7e;
            }),
            kind);
}

forkfs::String encode_opaque_key(const forkfs::String& id) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    forkfs::String out;
    out.reserve(id.size());
    for (unsigned char c : id) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

forkfs::String decode_opaque_key(const forkfs::String& enc, const char* err) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    forkfs::String out;
    out.reserve(enc.size());
    for (size_t i = 0; i < enc.size(); ++i) {
        if (enc[i] == '%') {
            require(i + 2 < enc.size(), err);
            int hi = hex_val(enc[i + 1]);
            int lo = hex_val(enc[i + 2]);
            require(hi >= 0 && lo >= 0, err);
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(enc[i]);
        }
    }
    validate_opaque_id(out, err);
    return out;
}

forkfs::String decode_tagged_json(const std::vector<unsigned char>& raw, std::string_view magic, const char* err) {
    forkfs::String s(raw.begin(), raw.end());
    require(s.size() > magic.size() && s.starts_with(magic), err);
    return s.substr(magic.size());
}

forkfs::String publish_receipt_storage_key(const forkfs::String& receipt_id, const forkfs::String& receipt_scope) {
    validate_opaque_id(receipt_id, "invalid publish receipt id");
    const forkfs::String pfx = forkfs::String("\0forkfs-history/", 16) + "publish_receipt/";
    if (receipt_scope.empty()) {
        return pfx + encode_opaque_key(receipt_id);
    }
    std::vector<unsigned char> sb(receipt_scope.begin(), receipt_scope.end());
    auto h = Journal::object_id(sb);
    static constexpr char kHex[] = "0123456789abcdef";
    forkfs::String scope_hex;
    scope_hex.reserve(32);
    for (size_t i = 0; i < 16; ++i) {
        scope_hex.push_back(kHex[h[i] >> 4]);
        scope_hex.push_back(kHex[h[i] & 0x0f]);
    }
    return pfx + scope_hex + "/" + encode_opaque_key(receipt_id);
}

void validate_hex64(const forkfs::String& h) {
    require(h.size() == 64 &&
            std::all_of(h.begin(), h.end(), [](unsigned char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            }),
            "invalid 64-hex revision identifier");
}

forkfs::String shard_index_str(size_t idx) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%06zu", idx);
    return forkfs::String(buf);
}
} // namespace

void Container::put_publish_job(const forkfs::String& job_id, const forkfs::String& json_payload) {
    commit_publish_job_transition(job_id, json_payload);
}

void Container::commit_publish_job_transition(const forkfs::String& job_id,
                                              const forkfs::String& json_payload,
                                              const forkfs::String& release_pin_id,
                                              const forkfs::String& receipt_id,
                                              const forkfs::String& receipt_json,
                                              const forkfs::String& receipt_scope) {
    validate_record_id(job_id, "invalid publish job id");
    require(!json_payload.empty() && json_payload.size() <= 65536, "publish job payload out of bounds");
    const forkfs::String h("\0forkfs-history/", 16);
    std::vector<Mutation> batch;
    {
        const forkfs::String encoded = "FFPJB001\n" + json_payload;
        batch.push_back({h + "publish_job/" + job_id,
                         std::vector<unsigned char>(encoded.begin(), encoded.end())});
    }
    if (!receipt_id.empty()) {
        require(!receipt_json.empty() && receipt_json.size() <= 65536, "publish receipt payload out of bounds");
        const forkfs::String encoded = "FFRCP001\n" + receipt_json;
        batch.push_back({publish_receipt_storage_key(receipt_id, receipt_scope),
                         std::vector<unsigned char>(encoded.begin(), encoded.end())});
    }
    std::lock_guard lock(mutex_);
    if (!release_pin_id.empty()) {
        const forkfs::String pin_key = h + "publish_pin/" + release_pin_id;
        if (journal_->contains(pin_key)) {
            batch.push_back({pin_key, std::nullopt});
        }
    }
    journal_->transact(journal_->sequence(), batch, true);
}

std::optional<forkfs::String> Container::get_publish_job(const forkfs::String& job_id) const {
    validate_record_id(job_id, "invalid publish job id");
    const forkfs::String key = forkfs::String("\0forkfs-history/", 16) + "publish_job/" + job_id;
    std::lock_guard lock(mutex_);
    if (!journal_->contains(key)) return std::nullopt;
    return decode_tagged_json(journal_->get(key), "FFPJB001\n", "corrupt publish job record");
}

std::vector<std::pair<forkfs::String, forkfs::String>> Container::list_publish_jobs() const {
    const forkfs::String pfx = forkfs::String("\0forkfs-history/", 16) + "publish_job/";
    std::lock_guard lock(mutex_);
    std::vector<std::pair<forkfs::String, forkfs::String>> out;
    for (const auto& key : journal_->keys(pfx)) {
        forkfs::String id = key.substr(pfx.size());
        validate_record_id(id, "corrupt publish job key");
        out.emplace_back(std::move(id), decode_tagged_json(journal_->get(key), "FFPJB001\n", "corrupt publish job record"));
    }
    return out;
}

void Container::delete_publish_job(const forkfs::String& job_id) {
    validate_record_id(job_id, "invalid publish job id");
    const forkfs::String key = forkfs::String("\0forkfs-history/", 16) + "publish_job/" + job_id;
    std::lock_guard lock(mutex_);
    if (!journal_->contains(key)) return;
    journal_->transact(journal_->sequence(), {{key, std::nullopt}});
}

void Container::put_publish_receipt(const forkfs::String& receipt_id,
                                    const forkfs::String& json_payload,
                                    const forkfs::String& receipt_scope) {
    require(!json_payload.empty() && json_payload.size() <= 65536, "publish receipt payload out of bounds");
    const forkfs::String encoded = "FFRCP001\n" + json_payload;
    std::vector<unsigned char> payload(encoded.begin(), encoded.end());
    const forkfs::String key = publish_receipt_storage_key(receipt_id, receipt_scope);
    std::lock_guard lock(mutex_);
    journal_->transact(journal_->sequence(), {{key, std::move(payload)}});
}

std::optional<forkfs::String> Container::get_publish_receipt(const forkfs::String& receipt_id,
                                                          const forkfs::String& receipt_scope) const {
    const forkfs::String key = publish_receipt_storage_key(receipt_id, receipt_scope);
    std::lock_guard lock(mutex_);
    if (!journal_->contains(key)) return std::nullopt;
    return decode_tagged_json(journal_->get(key), "FFRCP001\n", "corrupt publish receipt record");
}

std::vector<std::pair<forkfs::String, forkfs::String>> Container::list_publish_receipts() const {
    const forkfs::String pfx = forkfs::String("\0forkfs-history/", 16) + "publish_receipt/";
    std::lock_guard lock(mutex_);
    std::vector<std::pair<forkfs::String, forkfs::String>> out;
    for (const auto& key : journal_->keys(pfx)) {
        forkfs::String tail = key.substr(pfx.size());
        auto slash = tail.find('/');
        forkfs::String enc_id = (slash == forkfs::String::npos) ? tail : tail.substr(slash + 1);
        forkfs::String id = decode_opaque_key(enc_id, "corrupt publish receipt key");
        out.emplace_back(std::move(id), decode_tagged_json(journal_->get(key), "FFRCP001\n", "corrupt publish receipt record"));
    }
    return out;
}

void Container::reload_remote_backings_locked() {
    const forkfs::String h("\0forkfs-history/", 16);
    const forkfs::String hdr_pfx = h + "remote_backing/";
    const forkfs::String shd_pfx = h + "remote_backing_shard/";
    remote_backing_count_ = journal_->keys(hdr_pfx).size();

    std::map<std::array<unsigned char,32>, uint32_t> merged;
    for (const auto& key : journal_->keys(shd_pfx)) {
        auto raw = journal_->get(key);
        require(raw.size() >= 12 && !std::memcmp(raw.data(), "FFRSHD01", 8),
                "corrupt remote backing shard header");
        uint32_t count = static_cast<uint32_t>(decode_le(raw.data() + 8, 4));
        require(raw.size() == 12 + static_cast<size_t>(count) * 36,
                "corrupt remote backing shard length");
        size_t pos = 12;
        for (uint32_t i = 0; i < count; ++i) {
            std::array<unsigned char,32> oid{};
            std::memcpy(oid.data(), raw.data() + pos, 32);
            uint32_t sz = static_cast<uint32_t>(decode_le(raw.data() + pos + 32, 4));
            merged[oid] = sz;
            pos += 36;
        }
    }
    journal_->set_remote_backing_index(std::move(merged));
}

bool Container::prune_unreachable_remote_backings_locked(
    const std::set<std::array<unsigned char,32>>& live_local,
    const std::set<std::array<unsigned char,32>>& live_remote_refs,
    const std::set<forkfs::String>* only_revs) {
    const forkfs::String h("\0forkfs-history/", 16);
    const forkfs::String hdr_pfx = h + "remote_backing/";
    const forkfs::String shd_pfx = h + "remote_backing_shard/";

    auto decode_hex64 = [](const forkfs::String& hex, std::array<unsigned char,32>& out) -> bool {
        if (hex.size() != 64) return false;
        auto hv = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
            return -1;
        };
        for (size_t i = 0; i < 32; ++i) {
            int hi = hv(hex[i * 2]);
            int lo = hv(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) return false;
            out[i] = static_cast<unsigned char>((hi << 4) | lo);
        }
        return true;
    };

    std::vector<Mutation> deletions;
    for (const auto& hdr_key : journal_->keys(hdr_pfx)) {
        forkfs::String rhex = hdr_key.substr(hdr_pfx.size());
        if (only_revs && !only_revs->contains(rhex)) continue;
        std::array<unsigned char,32> rev_id{};
        if (!decode_hex64(rhex, rev_id)) continue;
        if (live_local.contains(rev_id)) continue;
        // During online GC, if the revision object was concurrently re-imported, keep its backing.
        if (only_revs && journal_->has_local_object(rev_id)) continue;

        auto shard_keys = journal_->keys(shd_pfx + rhex + "/");
        bool still_referenced = false;
        for (const auto& sk : shard_keys) {
            auto raw = journal_->get(sk);
            if (raw.size() < 12 || std::memcmp(raw.data(), "FFRSHD01", 8) != 0) {
                still_referenced = true;
                break;
            }
            uint32_t count = static_cast<uint32_t>(decode_le(raw.data() + 8, 4));
            if (raw.size() != 12 + static_cast<size_t>(count) * 36) {
                still_referenced = true;
                break;
            }
            size_t pos = 12;
            for (uint32_t i = 0; i < count; ++i) {
                std::array<unsigned char,32> oid{};
                std::memcpy(oid.data(), raw.data() + pos, 32);
                if (live_remote_refs.contains(oid)) {
                    still_referenced = true;
                    break;
                }
                pos += 36;
            }
            if (still_referenced) break;
        }
        if (still_referenced) continue;

        deletions.push_back({hdr_key, std::nullopt});
        for (auto& sk : shard_keys) deletions.push_back({std::move(sk), std::nullopt});
    }

    if (deletions.empty()) return false;
    for (size_t i = 0; i < deletions.size(); i += 1024) {
        size_t e = std::min(i + 1024, deletions.size());
        std::vector<Mutation> slice(
            std::make_move_iterator(deletions.begin() + static_cast<std::ptrdiff_t>(i)),
            std::make_move_iterator(deletions.begin() + static_cast<std::ptrdiff_t>(e)));
        journal_->transact(journal_->sequence(), slice, true);
    }
    reload_remote_backings_locked();
    return true;
}

bool Container::is_remote_backed_object_locked(const std::array<unsigned char,32>& id) const {
    return journal_->is_remote_backed(id);
}

void Container::put_remote_backing(const forkfs::String& revision_hex,
                                   const forkfs::String& metadata_json,
                                   const std::map<std::array<unsigned char,32>, uint32_t>& deferred_objects) {
    validate_hex64(revision_hex);
    require(!metadata_json.empty() && metadata_json.size() <= 200 * 1024, "invalid remote backing metadata size");
    const forkfs::String h("\0forkfs-history/", 16);
    const forkfs::String hdr_key = h + "remote_backing/" + revision_hex;
    const forkfs::String shd_base = h + "remote_backing_shard/" + revision_hex + "/";

    std::lock_guard lock(mutex_);
    // Overwrite retained shard keys directly and delete only obsolete shards so no root key
    // ever appears twice in a single LevelStore::transact() batch.
    auto old_shards = journal_->keys(shd_base);
    std::set<forkfs::String> written_shards;
    std::vector<Mutation> batch;

    forkfs::String encoded_hdr = "FFRBAK01\n" + metadata_json;
    batch.push_back({hdr_key, std::vector<unsigned char>(encoded_hdr.begin(), encoded_hdr.end())});

    // Pack up to 4096 entries per shard (12 + 4096*36 = 147,468 bytes < 256 KiB).
    constexpr size_t kPerShard = 4096;
    std::vector<std::pair<std::array<unsigned char,32>, uint32_t>> items(deferred_objects.begin(), deferred_objects.end());
    size_t shard_idx = 0;
    for (size_t off = 0; off < items.size(); off += kPerShard, ++shard_idx) {
        size_t end = std::min(off + kPerShard, items.size());
        uint32_t cnt = static_cast<uint32_t>(end - off);
        std::vector<unsigned char> sb(12 + static_cast<size_t>(cnt) * 36);
        std::memcpy(sb.data(), "FFRSHD01", 8);
        encode_le(sb.data() + 8, cnt, 4);
        size_t pos = 12;
        for (size_t i = off; i < end; ++i) {
            std::memcpy(sb.data() + pos, items[i].first.data(), 32);
            encode_le(sb.data() + pos + 32, items[i].second, 4);
            pos += 36;
        }
        forkfs::String sk = shd_base + shard_index_str(shard_idx);
        written_shards.insert(sk);
        batch.push_back({std::move(sk), std::move(sb)});
    }
    for (const auto& sk : old_shards) {
        if (!written_shards.contains(sk)) {
            batch.push_back({sk, std::nullopt});
        }
    }

    // Commit in chunks bounded by BOTH mutation count (<= 1024) and cumulative payload bytes (<= 8 MiB,
    // safely under LevelStore::transact()'s 16 MiB transaction payload limit).
    constexpr size_t kMaxBatchMutations = 1024;
    constexpr size_t kMaxBatchPayloadBytes = 8 * 1024 * 1024;
    size_t i = 0;
    while (i < batch.size()) {
        std::vector<Mutation> slice;
        size_t slice_bytes = 0;
        while (i < batch.size() && slice.size() < kMaxBatchMutations) {
            size_t mbytes = batch[i].value ? batch[i].value->size() : 0;
            if (!slice.empty() && slice_bytes + mbytes > kMaxBatchPayloadBytes) break;
            slice_bytes += mbytes;
            slice.push_back(std::move(batch[i]));
            ++i;
        }
        journal_->transact(journal_->sequence(), slice, true);
    }
    reload_remote_backings_locked();
}

void Container::remove_remote_backing(const forkfs::String& revision_hex) {
    validate_hex64(revision_hex);
    const forkfs::String h("\0forkfs-history/", 16);
    const forkfs::String hdr_key = h + "remote_backing/" + revision_hex;
    const forkfs::String shd_base = h + "remote_backing_shard/" + revision_hex + "/";

    std::lock_guard lock(mutex_);
    std::vector<Mutation> batch;
    if (journal_->contains(hdr_key)) batch.push_back({hdr_key, std::nullopt});
    for (const auto& sk : journal_->keys(shd_base)) batch.push_back({sk, std::nullopt});
    if (batch.empty()) return;
    for (size_t i = 0; i < batch.size(); i += 1024) {
        size_t e = std::min(i + 1024, batch.size());
        std::vector<Mutation> slice(std::make_move_iterator(batch.begin() + static_cast<std::ptrdiff_t>(i)),
                                    std::make_move_iterator(batch.begin() + static_cast<std::ptrdiff_t>(e)));
        journal_->transact(journal_->sequence(), slice, true);
    }
    reload_remote_backings_locked();
}

std::optional<forkfs::String> Container::get_remote_backing(const forkfs::String& revision_hex) const {
    validate_hex64(revision_hex);
    const forkfs::String key = forkfs::String("\0forkfs-history/", 16) + "remote_backing/" + revision_hex;
    std::lock_guard lock(mutex_);
    if (!journal_->contains(key)) return std::nullopt;
    auto raw = journal_->get(key);
    forkfs::String s(raw.begin(), raw.end());
    require(s.size() > 9 && s.starts_with("FFRBAK01\n"), "corrupt remote backing record");
    return s.substr(9);
}

std::vector<std::pair<forkfs::String, forkfs::String>> Container::list_remote_backings() const {
    const forkfs::String pfx = forkfs::String("\0forkfs-history/", 16) + "remote_backing/";
    std::lock_guard lock(mutex_);
    std::vector<std::pair<forkfs::String, forkfs::String>> out;
    for (const auto& key : journal_->keys(pfx)) {
        forkfs::String rhex = key.substr(pfx.size());
        auto raw = journal_->get(key);
        forkfs::String s(raw.begin(), raw.end());
        require(s.size() > 9 && s.starts_with("FFRBAK01\n"), "corrupt remote backing record");
        out.emplace_back(std::move(rhex), s.substr(9));
    }
    return out;
}

bool Container::has_remote_backings() const {
    std::lock_guard lock(mutex_);
    return remote_backing_count_ > 0;
}

bool Container::is_offline_complete() const {
    std::lock_guard lock(mutex_);
    return remote_backing_count_ == 0;
}

void Container::set_remote_source(std::shared_ptr<RemoteObjectSource> source) {
    std::lock_guard lock(mutex_);
    journal_->set_remote_source(std::move(source));
}

std::shared_ptr<RemoteObjectSource> Container::remote_source() const {
    std::lock_guard lock(mutex_);
    return journal_->remote_source();
}
}
