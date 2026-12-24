#include "level_store.h"
#include <leveldb/cache.h>
#include <leveldb/db.h>
#include <leveldb/env.h>
#include <chrono>
#include <leveldb/filter_policy.h>
#include <leveldb/write_batch.h>
#include <cstring>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <system_error>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef FORKFS_TEST_FAULTS
#include <cstdlib>
#endif

namespace forkfs {
struct StoreIoMetrics {
    std::atomic<uint64_t> root_get_calls=0,root_get_ns=0,root_misses=0,root_cache_hits=0,object_get_calls=0,object_get_ns=0,object_misses=0,meta_get_calls=0,meta_get_ns=0;
    std::atomic<uint64_t> transactions=0,prepare_ns=0,write_ns=0,wal_sync_calls=0,wal_sync_ns=0,other_sync_calls=0,other_sync_ns=0,wal_append_bytes=0,wal_append_ns=0,wal_flush_ns=0;
    std::atomic<uint64_t> buffered_commits=0,group_sync_calls=0;
};
namespace {
using Clock=std::chrono::steady_clock;
uint64_t elapsed(Clock::time_point start){return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();}
leveldb::Status injected_io_error(const char* operation) {
#ifdef FORKFS_TEST_FAULTS
    const char* request=std::getenv("FORKFS_TEST_IO_ERROR");const char* armed=std::getenv("FORKFS_TEST_IO_ERROR_FILE");
    if(request && (!armed || access(armed,F_OK)==0))for(int code:{ENOSPC,EDQUOT,EIO}) {
        auto selection=forkfs::String(operation)+":"+forkfs::to_string(code);
        if(selection==request)return leveldb::Status::IOError("injected storage error",std::strerror(code));
    }
#else
    (void)operation;
#endif
    return leveldb::Status::OK();
}
class TimedFile:public leveldb::WritableFile {
    std::unique_ptr<leveldb::WritableFile> file_;StoreIoMetrics& m_;bool wal_;
public:
    TimedFile(std::unique_ptr<leveldb::WritableFile> file,StoreIoMetrics& m,bool wal):file_(std::move(file)),m_(m),wal_(wal){}
    leveldb::Status Append(const leveldb::Slice& data) override {
        auto start=Clock::now();auto s=injected_io_error(wal_?"wal-append":"file-append");if(s.ok())s=file_->Append(data);if(wal_){m_.wal_append_ns+=elapsed(start);m_.wal_append_bytes+=data.size();}return s;
    }
    leveldb::Status Close() override{return file_->Close();}
    leveldb::Status Flush() override{auto start=Clock::now();auto s=file_->Flush();if(wal_)m_.wal_flush_ns+=elapsed(start);return s;}
    leveldb::Status Sync() override {
        auto start=Clock::now();auto s=injected_io_error(wal_?"wal-sync":"file-sync");if(s.ok())s=file_->Sync();if(wal_){++m_.wal_sync_calls;m_.wal_sync_ns+=elapsed(start);}
        else {++m_.other_sync_calls;m_.other_sync_ns+=elapsed(start);}return s;
    }
};
class TimedEnv:public leveldb::EnvWrapper {
    StoreIoMetrics& m_;
    leveldb::Status wrap(const std::string& name,leveldb::WritableFile** out,bool append){
        leveldb::WritableFile* raw=nullptr;auto s=append?target()->NewAppendableFile(name,&raw):target()->NewWritableFile(name,&raw);
        if(!s.ok())return s;std::unique_ptr<leveldb::WritableFile> owned(raw);
        *out=new TimedFile(std::move(owned),m_,name.ends_with(".log"));return s;
    }
public:
    explicit TimedEnv(StoreIoMetrics& m):EnvWrapper(leveldb::Env::Default()),m_(m){}
    leveldb::Status NewWritableFile(const std::string& name,leveldb::WritableFile** out) override{return wrap(name,out,false);}
    leveldb::Status NewAppendableFile(const std::string& name,leveldb::WritableFile** out) override{return wrap(name,out,true);}
};
leveldb::Slice slice(std::string_view value) {return {value.data(),value.size()};}
using Bytes=std::vector<unsigned char>;
using Id=std::array<unsigned char,32>;
void need(bool ok,const char* message) {if(!ok)throw std::runtime_error(message);}
void status(const leveldb::Status& s,const char* operation) {
    if(!s.ok()) {
        auto message=std::string(operation)+": "+s.ToString();
        // The pinned POSIX Env appends strerror(errno) to IOError. Match only
        // the complete suffix, never an error word somewhere in a pathname.
        if(s.IsIOError()) {
            for(int code:{ENOSPC,EDQUOT})if(message.ends_with(std::string(": ")+std::strerror(code)))throw std::system_error(code,std::generic_category(),message);
            throw std::system_error(EIO,std::generic_category(),message);
        }
        throw std::runtime_error(message);
    }
}
forkfs::String integer(uint64_t n) {forkfs::String b(8,'\0');for(unsigned i=0;i<8;++i)b[i]=static_cast<char>(n>>(8*i));return b;}
uint64_t number(std::string_view b) {
    need(b.size()==8,"invalid LevelDB counter");uint64_t n=0;
    for(unsigned i=0;i<8;++i)n|=uint64_t(static_cast<unsigned char>(b[i]))<<(8*i);return n;
}
forkfs::String bytes(const Id& id) {return forkfs::String(reinterpret_cast<const char*>(id.data()),id.size());}
Id id(std::string_view value) {need(value.size()==32,"invalid object reference");Id result{};memcpy(result.data(),value.data(),32);return result;}
void fault(const char* stage) {
#ifdef FORKFS_TEST_FAULTS
    const char* requested=std::getenv("FORKFS_TEST_CRASH");if(requested && !strcmp(requested,stage))_exit(86);
#else
    (void)stage;
#endif
}
}
void LevelStore::create(const forkfs::String& path) {
    if(mkdir(path.c_str(),0700)<0)throw std::system_error(errno,std::generic_category(),"create LevelDB repository");
    SegmentStore::create(path);
    {LevelStore store(path,true,default_object_cache_bytes);}
    // Persist the new repository name as well as LevelDB's own file namespace.
    auto parent=std::filesystem::path(std::string_view(path)).parent_path();if(parent.empty())parent=".";
    for(const auto& dir:{std::filesystem::path(std::string_view(path)),parent}) {
        int fd=open(dir.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
        if(fd<0)throw std::system_error(errno,std::generic_category(),"open repository directory");
        int rc=fsync(fd),saved=errno;close(fd);if(rc<0)throw std::system_error(saved,std::generic_category(),"sync repository directory");
    }
}
LevelStore::LevelStore(const forkfs::String& path,size_t object_cache_bytes,uint64_t segment_limit):LevelStore(path,false,object_cache_bytes,segment_limit) {}
LevelStore::LevelStore(const forkfs::String& path,bool initialize,size_t object_cache_bytes,uint64_t segment_limit):object_cache_bytes_(object_cache_bytes) {
    leveldb::Options options;options.create_if_missing=initialize;options.error_if_exists=initialize;
    metrics_=std::make_unique<StoreIoMetrics>();env_=std::make_unique<TimedEnv>(*metrics_);options.env=env_.get();
    options.paranoid_checks=true;options.compression=leveldb::kNoCompression;
    cache_.reset(leveldb::NewLRUCache(16*1024*1024));filter_.reset(leveldb::NewBloomFilterPolicy(10));
    object_cache_.reset(leveldb::NewLRUCache(object_cache_bytes));
    options.block_cache=cache_.get();options.filter_policy=filter_.get();
    leveldb::DB* raw=nullptr;status(leveldb::DB::Open(options,std::string(path),&raw),"open LevelDB");db_.reset(raw);
    if(initialize) {
        forkfs::String repository(16,'\0');int fd=open("/dev/urandom",O_RDONLY|O_CLOEXEC);
        if(fd<0)throw std::system_error(errno,std::generic_category(),"repository entropy");
        size_t done=0;
        while(done<repository.size()) {
            auto n=::read(fd,repository.data()+done,repository.size()-done);
            if(n<0 && errno==EINTR)continue;
            if(n<=0){int saved=n<0?errno:EIO;close(fd);throw std::system_error(saved,std::generic_category(),"repository entropy");}done+=n;
        }
        close(fd);leveldb::WriteBatch batch;batch.Put("M/format","FFLDB003");batch.Put("M/repository",slice(repository));
        batch.Put("M/sequence",slice(integer(0)));batch.Put("M/objects",slice(integer(0)));batch.Put("M/roots",slice(integer(0)));
        leveldb::WriteOptions write;write.sync=true;status(db_->Write(write,&batch),"initialize LevelDB repository");
    }
    forkfs::String value;need(read("M/format",value) && (value=="FFLDB001" || value=="FFLDB002" || value=="FFLDB003"),"unsupported LevelDB repository format");
    format_=value;
    indexed_sizes_=(value=="FFLDB002" || value=="FFLDB003");
    segmented_=(value=="FFLDB003");
    if(segmented_)segments_=std::make_unique<SegmentStore>(path,segment_limit);
    need(read("M/repository",value) && value.size()==16,"invalid repository identity");
    const char* hex="0123456789abcdef";for(unsigned char c:value){repository_+=hex[c>>4];repository_+=hex[c&15];}
    need(read("M/sequence",value),"missing sequence");sequence_=number(value);
    need(read("M/objects",value),"missing object count");objects_=number(value);
    need(read("M/roots",value),"missing root count");roots_=number(value);
}
LevelStore::~LevelStore() {
    if (!poisoned_) {
        try {
            std::lock_guard lock(mutex_);
            sync_locked();
        } catch (...) {}
    }
}
void LevelStore::set_durability(DurabilityMode mode) {
    std::lock_guard lock(mutex_);
    auto prev = durability_.exchange(mode, std::memory_order_acq_rel);
    if (prev == DurabilityMode::Buffered && mode == DurabilityMode::Strict) {
        sync_locked();
    }
}
void LevelStore::sync() {
    std::lock_guard lock(mutex_);
    sync_locked();
}
void LevelStore::sync_locked() {
    if (!segments_dirty_ && !wal_dirty_) return;
    healthy();
    try {
        if (segments_dirty_ && segments_) {
            segments_->sync();
            segments_dirty_ = false;
        }
        if (wal_dirty_) {
            leveldb::WriteBatch batch;
            batch.Put("M/sequence", slice(integer(sequence_)));
            leveldb::WriteOptions options;
            options.sync = true;
            auto write_begin = Clock::now();
            auto s = db_->Write(options, &batch);
            metrics_->write_ns += elapsed(write_begin);
            if (!s.ok()) { poisoned_ = true; status(s, "sync LevelDB WAL"); }
            wal_dirty_ = false;
            buffered_txs_ = 0;
            buffered_bytes_ = 0;
            ++metrics_->group_sync_calls;
        }
    } catch (const std::system_error&) {
        if (segments_ && segments_dirty_) segments_->abandon();
        poisoned_ = true;
        throw;
    }
}
void LevelStore::healthy() const {
    if(poisoned_)throw std::system_error(EIO,std::generic_category(),"LevelDB store requires reopen after write failure");
}
bool LevelStore::read(const forkfs::String& key,forkfs::String& value) const {
    healthy();uint64_t epoch=0;
    if(key.starts_with("R/")) {
        std::lock_guard lock(root_cache_mutex_);epoch=sequence_.load();
        if(root_cache_sequence_!=epoch){root_cache_.clear();root_cache_sequence_=epoch;}
        auto it=root_cache_.find(key);
        if(it!=root_cache_.end()){++metrics_->root_cache_hits;value=it->second.value;return it->second.found;}
    }
    leveldb::ReadOptions options;options.verify_checksums=true;
    std::string stored;
    auto begin=Clock::now();auto s=db_->Get(options,slice(key),&stored);auto ns=elapsed(begin);
    if(key.starts_with("R/")){++metrics_->root_get_calls;metrics_->root_get_ns+=ns;if(s.IsNotFound())++metrics_->root_misses;}
    else if(key.starts_with("O/")){++metrics_->object_get_calls;metrics_->object_get_ns+=ns;if(s.IsNotFound())++metrics_->object_misses;}
    else {++metrics_->meta_get_calls;metrics_->meta_get_ns+=ns;}
    if(!s.ok() && !s.IsNotFound())status(s,"read LevelDB");
    if(s.ok())value.assign(stored);
    if(key.starts_with("R/") && key.size()<=1026 && (!s.ok() || value.size()==32)) {
        std::lock_guard lock(root_cache_mutex_);
        // A read crossing a successful commit may return its snapshot, but must
        // never install it as a fact in the next commit's epoch.
        if(sequence_.load()==epoch && root_cache_sequence_==epoch) {
            if(root_cache_.size()>=4096)root_cache_.clear();
            root_cache_[key]={s.ok(),s.ok()?value:forkfs::String{}};
        }
    }
    return s.ok();
}
Id LevelStore::root(const forkfs::String& key) const {forkfs::String value;need(read("R/"+key,value),"object root not found");return id(value);}
bool LevelStore::contains(const forkfs::String& key) const {forkfs::String value;return read("R/"+key,value);}
Bytes LevelStore::decode_object_value(const Id& object_id,std::string_view value) const {
    if(segmented_) {
        auto loc=SegmentStore::decode_location(value);
        return segments_->read(object_id,loc);
    }
    Bytes result(value.begin(),value.end());
    need(Journal::object_id(result)==object_id,"LevelDB object hash mismatch");
    return result;
}
Bytes LevelStore::object(const Id& object_id) const {
    auto res=try_object(object_id);
    need(res.has_value(),"object not indexed");
    return std::move(*res);
}
std::optional<Bytes> LevelStore::try_object(const Id& object_id) const {
    healthy();auto key=bytes(object_id);
    // Only verified immutable payloads enter this repository-local cache.
    // RAII releases the pin even if copying the payload throws.
    auto release=[this](leveldb::Cache::Handle* h){object_cache_->Release(h);};
    using Pin=std::unique_ptr<leveldb::Cache::Handle,decltype(release)>;
    if(auto* handle=object_cache_->Lookup(slice(key))) {
        Pin pin(handle,release);++cache_hits_;
        return *static_cast<const Bytes*>(object_cache_->Value(handle));
    }
    ++cache_misses_;
    Bytes result;
    {
        std::shared_lock seg_lock(segment_read_mutex_);
        forkfs::String value;
        if(!read("O/"+bytes(object_id),value))return std::nullopt;
        result=decode_object_value(object_id,value);
    }
    size_t charge=result.size()+sizeof(Bytes)+32;
    // LevelDB shards its LRU into 16 parts. Do not admit objects larger than
    // one shard; a large file must not consume an entire shard by itself.
    if(charge<=object_cache_bytes_/16) {
        auto copy=std::make_unique<Bytes>(result);
        Pin pin(object_cache_->Insert(slice(key),copy.get(),charge,
            [](const leveldb::Slice&,void* p){delete static_cast<Bytes*>(p);}),release);
        copy.release();
    }
    return result;
}
bool LevelStore::has_object(const Id& object_id) const {
    healthy();
    forkfs::String value;
    return read("O/"+bytes(object_id),value);
}
LevelStore::CacheStats LevelStore::cache_stats() const {
    return {cache_hits_.load(),cache_misses_.load(),object_cache_->TotalCharge()};
}
std::optional<uint64_t> LevelStore::try_object_size(const Id& object_id) const {
    healthy();forkfs::String value;
    if(indexed_sizes_ && read("S/"+bytes(object_id),value)) {
        auto length=number(value);need(length<=256*1024,"invalid object size index");return length;
    }
    // Version-1 payloads remain readable without an eager whole-store rewrite.
    auto b=try_object(object_id);
    if(!b)return std::nullopt;
    return b->size();
}
uint64_t LevelStore::object_size(const Id& object_id) const {
    auto sz=try_object_size(object_id);
    need(sz.has_value(),"object not indexed");
    return *sz;
}
std::vector<forkfs::String> LevelStore::keys(const forkfs::String& prefix) const {
    healthy();std::vector<forkfs::String> result;auto search="R/"+prefix;
    leveldb::ReadOptions options;options.verify_checksums=true;
    std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(options));
    for(it->Seek(slice(search));it->Valid();it->Next()) {
        auto key=it->key().ToString();if(!key.starts_with(search))break;result.push_back(key.substr(2));
    }
    status(it->status(),"scan LevelDB roots");return result;
}
void LevelStore::transact(uint64_t expected,const std::vector<Mutation>& changes,bool force_sync) {
    std::lock_guard lock(mutex_);auto begin=Clock::now();healthy();need(expected==sequence_,"transaction conflict: sequence changed");
    need(sequence_!=UINT64_MAX,"transaction sequence exhausted");need(!changes.empty() && changes.size()<=4096,"LevelDB batch requires 1..4096 mutations");
    // transact is synchronous: payload references remain valid until DB::Write
    // has copied the batch. Async queues must own their mutation buffers.
    std::set<forkfs::String> seen;std::map<Id,const Bytes*> values;std::map<forkfs::String,std::optional<Id>> updates;
    size_t total=0;uint64_t roots=roots_,objects=objects_;
    for(const auto& m:changes) {
        need(!m.key.empty() && m.key.size()<=1024 && seen.insert(m.key).second,"invalid or duplicate root key");
        need(!(m.value && m.reference),"mutation has both value and reference");
        bool exists=contains(m.key);
        if(m.reference){object(*m.reference);updates[m.key]=*m.reference;if(!exists)++roots;}
        else if(m.value) {
            need(m.value->size()<=256*1024,"object exceeds 256 KiB");auto hash=Journal::object_id(*m.value);
            if(!values.contains(hash)){total+=m.value->size();values.emplace(hash,&*m.value);}
            need(total<=16*1024*1024,"LevelDB batch exceeds 16 MiB");updates[m.key]=hash;if(!exists)++roots;
        } else {need(exists,"cannot delete absent root");updates[m.key]=std::nullopt;--roots;}
    }
    const bool buffered_mode = durability_.load(std::memory_order_acquire) == DurabilityMode::Buffered;
    const bool do_sync = force_sync || !buffered_mode ||
                         (buffered_txs_ + 1 >= max_buffered_txs) ||
                         (buffered_bytes_ + total >= max_buffered_bytes);
    leveldb::WriteBatch batch;
    bool wrote_segments=false;
    try {
        for(const auto& [hash,value]:values) {
            forkfs::String previous;
            if(read("O/"+bytes(hash),previous)) {
                if(segmented_) {
                    auto existing=decode_object_value(hash,previous);
                    need(existing==*value,"immutable object collision/corruption");
                } else {
                    need(previous.size()==value->size() && (previous.empty() || !memcmp(previous.data(),value->data(),value->size())),"immutable object collision/corruption");
                }
            } else {
                if(segmented_) {
                    auto loc=segments_->append(hash,*value);
                    batch.Put(slice("O/"+bytes(hash)),slice(SegmentStore::encode_location(loc)));
                    wrote_segments=true;
                } else {
                    batch.Put(slice("O/"+bytes(hash)),leveldb::Slice(reinterpret_cast<const char*>(value->data()),value->size()));
                }
                ++objects;
            }
            batch.Put(slice("S/"+bytes(hash)),slice(integer(value->size())));
        }
        if(wrote_segments || (do_sync && segments_dirty_)) {
            if(do_sync) {
                segments_->sync();
                segments_dirty_=false;
            } else {
                segments_dirty_=true;
            }
        }
    } catch(const std::system_error&) {
        if(segments_)segments_->abandon();
        poisoned_=true;
        throw;
    } catch(...) {
        if(wrote_segments && segments_)segments_->abandon();
        throw;
    }
    healthy();
    for(const auto& [key,hash]:updates){if(hash)batch.Put(slice("R/"+key),slice(bytes(*hash)));else batch.Delete(slice("R/"+key));}
    batch.Put("M/sequence",slice(integer(sequence_+1)));batch.Put("M/objects",slice(integer(objects)));batch.Put("M/roots",slice(integer(roots)));
    if(!segmented_)batch.Put("M/format","FFLDB002");
    fault("leveldb_before_write");leveldb::WriteOptions options;options.sync=do_sync;
    metrics_->prepare_ns+=elapsed(begin);auto write_begin=Clock::now();
    auto s=db_->Write(options,&batch);metrics_->write_ns+=elapsed(write_begin);if(!s.ok()){poisoned_=true;status(s,"commit LevelDB batch");}
    if(do_sync) {
        wal_dirty_=false;buffered_txs_=0;buffered_bytes_=0;
        if(buffered_mode)++metrics_->group_sync_calls;
    } else {
        wal_dirty_=true;++buffered_txs_;buffered_bytes_+=total;
        ++metrics_->buffered_commits;
    }
    ++metrics_->transactions;sequence_=sequence_+1;objects_=objects;roots_=roots;indexed_sizes_=true;
    if(!segmented_)format_="FFLDB002";
    last_foreground_tx_ns_=static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
    if(gc_barrier_active_) {
        const forkfs::String registry("\0forkfs-history/object/",23);
        for(const auto& [key,hash]:updates) {
            if(hash && !key.starts_with(registry))gc_dirty_roots_.insert(key);
        }
    }
    fault("leveldb_after_write");
}
forkfs::String LevelStore::metrics_json(bool detailed) const {
    auto& m=*metrics_;forkfs::String result="{\"transactions\":"+forkfs::to_string(m.transactions.load())+
        ",\"prepare_ns\":"+forkfs::to_string(m.prepare_ns.load())+",\"write_ns\":"+forkfs::to_string(m.write_ns.load())+
        ",\"wal_sync_calls\":"+forkfs::to_string(m.wal_sync_calls.load())+",\"wal_sync_ns\":"+forkfs::to_string(m.wal_sync_ns.load())+
        ",\"other_sync_calls\":"+forkfs::to_string(m.other_sync_calls.load())+",\"other_sync_ns\":"+forkfs::to_string(m.other_sync_ns.load())+
        ",\"wal_append_bytes\":"+forkfs::to_string(m.wal_append_bytes.load())+",\"wal_append_ns\":"+forkfs::to_string(m.wal_append_ns.load())+
        ",\"wal_flush_ns\":"+forkfs::to_string(m.wal_flush_ns.load())+
        ",\"durability\":\""+forkfs::String(durability_.load(std::memory_order_acquire)==DurabilityMode::Buffered?"buffered":"strict")+"\""+
        ",\"buffered_commits\":"+forkfs::to_string(m.buffered_commits.load())+
        ",\"group_sync_calls\":"+forkfs::to_string(m.group_sync_calls.load());
    if(detailed){auto c=cache_stats();result+=
        ",\"root_get_calls\":"+forkfs::to_string(m.root_get_calls.load())+",\"root_get_ns\":"+forkfs::to_string(m.root_get_ns.load())+
        ",\"root_misses\":"+forkfs::to_string(m.root_misses.load())+",\"root_cache_hits\":"+forkfs::to_string(m.root_cache_hits.load())+",\"object_get_calls\":"+forkfs::to_string(m.object_get_calls.load())+
        ",\"object_get_ns\":"+forkfs::to_string(m.object_get_ns.load())+",\"object_misses\":"+forkfs::to_string(m.object_misses.load())+
        ",\"meta_get_calls\":"+forkfs::to_string(m.meta_get_calls.load())+",\"meta_get_ns\":"+forkfs::to_string(m.meta_get_ns.load())+
        ",\"object_cache_hits\":"+forkfs::to_string(c.hits)+",\"object_cache_misses\":"+forkfs::to_string(c.misses)+",\"object_cache_charge\":"+forkfs::to_string(c.charge);}
    if(segmented_ && segments_) {
        auto sm=segments_->metrics(detailed);
        result+=",\"segmented_objects\":true,\"segment_files\":"+forkfs::to_string(sm.segment_files)+
            ",\"segment_bytes\":"+forkfs::to_string(sm.segment_bytes)+
            ",\"segment_appends\":"+forkfs::to_string(sm.appends)+
            ",\"segment_sync_calls\":"+forkfs::to_string(sm.sync_calls)+
            ",\"segment_sync_ns\":"+forkfs::to_string(sm.sync_ns)+
            ",\"segments_unlinked\":"+forkfs::to_string(sm.unlinked)+
            ",\"segments_compacted\":"+forkfs::to_string(sm.compacted);
        if(detailed)result+=",\"segment_reads\":"+forkfs::to_string(sm.reads);
    } else {
        result+=",\"segmented_objects\":false";
    }
    return result+"}";
}
void LevelStore::verify() const {
    std::lock_guard lock(mutex_);healthy();uint64_t roots=0,objects=0;
    if(segmented_ && segments_) {
        std::shared_lock seg_lock(segment_read_mutex_);
        segments_->verify_headers();
    }
    leveldb::ReadOptions options;options.verify_checksums=true;std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(options));
    for(it->SeekToFirst();it->Valid();it->Next()) {
        auto key=it->key().ToString(),value=it->value().ToString();
        if(key.starts_with("O/")){
            need(key.size()==34,"invalid object key");
            auto oid=id(key.substr(2));
            std::shared_lock seg_lock(segment_read_mutex_);
            (void)decode_object_value(oid,value);
            ++objects;
        }
        else if(key.starts_with("R/")){object(id(value));++roots;}
        else if(key.starts_with("S/")){need(indexed_sizes_ && key.size()==34,"invalid object size key");
            need(number(value)==object(id(key.substr(2))).size(),"object size index mismatch");}
        else need(key=="M/format" || key=="M/repository" || key=="M/sequence" || key=="M/objects" || key=="M/roots","unknown metadata key");
    }
    status(it->status(),"verify LevelDB");need(roots==roots_ && objects==objects_,"LevelDB count mismatch");
}
void LevelStore::compact() {{std::lock_guard lock(mutex_);healthy();sync_locked();db_->CompactRange(nullptr,nullptr);}verify();}
}

namespace forkfs {
size_t LevelStore::collect(uint64_t expected,const std::set<Id>& live,const std::vector<forkfs::String>& obsolete_roots) {
    std::lock_guard lock(mutex_);healthy();
    need(sequence_==expected && expected!=UINT64_MAX,"GC sequence conflict");
    // Validate the complete mark before the first deletion. Never use the payload
    // cache here: deleted objects must not be resurrected by a later reference.
    for(const auto& hash:live){forkfs::String value;need(read("O/"+bytes(hash),value),"GC live object missing");}
    leveldb::WriteBatch batch;size_t removed=0;
    leveldb::ReadOptions read_options;read_options.fill_cache=false;
    std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(read_options));
    for(it->Seek("O/");it->Valid() && it->key().starts_with("O/");it->Next()) {
        auto key=it->key().ToString();need(key.size()==34,"invalid object key");
        if(!live.contains(id(key.substr(2)))){batch.Delete(key);batch.Delete("S/"+key.substr(2));++removed;}
    }
    status(it->status(),"scan GC objects");
    for(const auto& key:obsolete_roots){need(contains(key),"GC root disappeared");batch.Delete(slice("R/"+key));}
    need(removed<=objects_ && obsolete_roots.size()<=roots_,"invalid GC counters");
    batch.Put("M/sequence",slice(integer(expected+1)));batch.Put("M/objects",slice(integer(objects_-removed)));
    batch.Put("M/roots",slice(integer(roots_-obsolete_roots.size())));
    if(segments_dirty_ && segments_){segments_->sync();segments_dirty_=false;}
    fault("gc_before_write");leveldb::WriteOptions options;options.sync=true;
    auto result=db_->Write(options,&batch);if(!result.ok()){poisoned_=true;status(result,"commit GC");}
    wal_dirty_=false;buffered_txs_=0;buffered_bytes_=0;
    sequence_=expected+1;objects_-=removed;roots_-=obsolete_roots.size();
    object_cache_->Prune();
    fault("gc_after_write");return removed;
}
void LevelStore::compact_gc_ranges() {
    healthy();
    const forkfs::String o_begin("O/"), o_end("O0");
    const forkfs::String s_begin("S/"), s_end("S0");
    const forkfs::String r_begin("R/\0forkfs-history/object/", 25);
    const forkfs::String r_end("R/\0forkfs-history/object0", 25);
    auto ob=slice(o_begin), oe=slice(o_end);
    auto sb=slice(s_begin), se=slice(s_end);
    auto rb=slice(r_begin), re=slice(r_end);
    db_->CompactRange(&ob, &oe);
    db_->CompactRange(&sb, &se);
    db_->CompactRange(&rb, &re);
}
LevelStore::Snapshot LevelStore::gc_snapshot_locked() const {
    healthy();
    const leveldb::Snapshot* raw=db_->GetSnapshot();
    need(raw!=nullptr,"acquire LevelDB GC snapshot");
    leveldb::DB* db=db_.get();
    std::shared_ptr<const void> handle(raw,[db](const void* p){
        db->ReleaseSnapshot(static_cast<const leveldb::Snapshot*>(p));
    });
    return {std::move(handle),sequence_.load()};
}
LevelStore::Snapshot LevelStore::gc_snapshot() const {
    std::lock_guard lock(mutex_);
    return gc_snapshot_locked();
}
Bytes LevelStore::object_at(const Snapshot& snap,const Id& object_id) const {
    healthy();need(bool(snap.handle),"missing GC snapshot");
    std::shared_lock seg_lock(segment_read_mutex_);
    leveldb::ReadOptions options;
    options.verify_checksums=true;
    options.fill_cache=false;
    options.snapshot=static_cast<const leveldb::Snapshot*>(snap.handle.get());
    std::string value;
    auto s=db_->Get(options,slice("O/"+bytes(object_id)),&value);
    if(s.IsNotFound())throw std::runtime_error("GC object not indexed");
    status(s,"read GC snapshot object");
    return decode_object_value(object_id,value);
}
bool LevelStore::has_object_at(const Snapshot& snap,const Id& object_id) const {
    healthy();need(bool(snap.handle),"missing GC snapshot");
    leveldb::ReadOptions options;
    options.verify_checksums=true;
    options.fill_cache=false;
    options.snapshot=static_cast<const leveldb::Snapshot*>(snap.handle.get());
    std::string value;
    auto s=db_->Get(options,slice("O/"+bytes(object_id)),&value);
    if(s.IsNotFound())return false;
    status(s,"check GC snapshot object");
    return true;
}
std::optional<Id> LevelStore::root_at(const Snapshot& snap,const forkfs::String& key) const {
    healthy();need(bool(snap.handle),"missing GC snapshot");
    leveldb::ReadOptions options;
    options.verify_checksums=true;
    options.fill_cache=false;
    options.snapshot=static_cast<const leveldb::Snapshot*>(snap.handle.get());
    std::string value;
    auto s=db_->Get(options,slice("R/"+key),&value);
    if(s.IsNotFound())return std::nullopt;
    status(s,"read GC snapshot root");
    return id(value);
}
std::vector<std::pair<forkfs::String,Id>> LevelStore::roots_at(const Snapshot& snap,const forkfs::String& prefix) const {
    healthy();need(bool(snap.handle),"missing GC snapshot");
    leveldb::ReadOptions options;
    options.verify_checksums=true;
    options.fill_cache=false;
    options.snapshot=static_cast<const leveldb::Snapshot*>(snap.handle.get());
    std::vector<std::pair<forkfs::String,Id>> result;
    auto search="R/"+prefix;
    std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(options));
    for(it->Seek(slice(search));it->Valid();it->Next()) {
        auto key=it->key().ToString();
        if(!key.starts_with(search))break;
        result.emplace_back(key.substr(2),id(it->value().ToString()));
    }
    status(it->status(),"scan GC snapshot roots");
    return result;
}
LevelStore::ObjectScanPage LevelStore::scan_objects_at(const Snapshot& snap,const forkfs::String& after_raw_id,size_t limit) const {
    healthy();need(bool(snap.handle) && limit>0,"invalid GC object scan");
    leveldb::ReadOptions options;
    options.verify_checksums=true;
    options.fill_cache=false;
    options.snapshot=static_cast<const leveldb::Snapshot*>(snap.handle.get());
    std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(options));
    const forkfs::String start="O/"+after_raw_id;
    it->Seek(slice(start));
    if(!after_raw_id.empty() && it->Valid() && it->key().ToString()==start)it->Next();
    ObjectScanPage page;
    page.objects.reserve(limit);
    while(it->Valid() && it->key().starts_with("O/") && page.objects.size()<limit) {
        auto key=it->key().ToString();
        need(key.size()==34,"invalid object key");
        auto raw=key.substr(2);
        page.objects.push_back(id(raw));
        page.next_cursor=std::move(raw);
        it->Next();
    }
    status(it->status(),"scan GC snapshot objects");
    page.eof=!it->Valid() || !it->key().starts_with("O/");
    return page;
}
namespace {
std::optional<forkfs::String> prefix_upper_bound(const forkfs::String& prefix) {
    for(size_t i=prefix.size();i>0;--i) {
        auto c=static_cast<unsigned char>(prefix[i-1]);
        if(c<0xff) {
            forkfs::String upper=prefix.substr(0,i);
            upper.back()=static_cast<char>(c+1);
            return upper;
        }
    }
    return std::nullopt;
}
}
LevelStore::RootScanPage LevelStore::scan_roots_at(const Snapshot& snap,const forkfs::String& prefix,const forkfs::String& after_key,size_t limit,const forkfs::String& exclude_prefix) const {
    healthy();need(bool(snap.handle) && limit>0,"invalid GC root scan");
    leveldb::ReadOptions options;
    options.verify_checksums=true;
    options.fill_cache=false;
    options.snapshot=static_cast<const leveldb::Snapshot*>(snap.handle.get());
    std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(options));
    const forkfs::String search="R/"+prefix;
    const forkfs::String exclude=exclude_prefix.empty()?forkfs::String():("R/"+exclude_prefix);
    const auto exclude_upper=exclude.empty()?std::nullopt:prefix_upper_bound(exclude);
    auto skip_excluded=[&]() {
        if(!exclude.empty() && it->Valid() && it->key().starts_with(slice(exclude))) {
            if(exclude_upper)it->Seek(slice(*exclude_upper));
            else return false;
        }
        return true;
    };
    const forkfs::String start=after_key.empty()?search:("R/"+after_key);
    it->Seek(slice(start));
    if(!after_key.empty() && it->Valid() && it->key().ToString()==start)it->Next();
    RootScanPage page;
    page.roots.reserve(limit);
    bool exhausted=false;
    while(it->Valid() && it->key().starts_with(slice(search)) && page.roots.size()<limit) {
        if(!skip_excluded()){exhausted=true;break;}
        if(!it->Valid() || !it->key().starts_with(slice(search)))break;
        auto key=it->key().ToString().substr(2);
        auto ref=id(it->value().ToString());
        page.next_cursor=key;
        page.roots.emplace_back(std::move(key),ref);
        it->Next();
    }
    if(!exhausted && !skip_excluded())exhausted=true;
    status(it->status(),"scan GC snapshot roots");
    page.eof=exhausted || !it->Valid() || !it->key().starts_with(slice(search));
    return page;
}
void LevelStore::set_gc_barrier(bool active) {
    std::lock_guard lock(mutex_);
    gc_barrier_active_=active;
    if(!active)gc_dirty_roots_.clear();
}
std::vector<forkfs::String> LevelStore::take_gc_dirty_roots() {
    std::lock_guard lock(mutex_);
    std::vector<forkfs::String> result(gc_dirty_roots_.begin(),gc_dirty_roots_.end());
    gc_dirty_roots_.clear();
    return result;
}
bool LevelStore::has_gc_dirty_roots() const {
    std::lock_guard lock(mutex_);
    return !gc_dirty_roots_.empty();
}
LevelStore::SweepResult LevelStore::sweep_batch(uint64_t expected,const std::vector<Id>& candidate_objects,
                                                const std::vector<forkfs::String>& candidate_obsolete_roots) {
    std::lock_guard lock(mutex_);healthy();
    need(sequence_==expected && expected!=UINT64_MAX,"GC sweep sequence conflict");
    need(gc_dirty_roots_.empty(),"GC write barrier not drained before sweep");
    leveldb::ReadOptions ro;ro.verify_checksums=true;ro.fill_cache=false;
    leveldb::WriteBatch batch;
    SweepResult res{};
    std::set<Id> seen_objects;
    std::vector<forkfs::String> erased_raw;
    erased_raw.reserve(candidate_objects.size());
    for(const auto& hash:candidate_objects) {
        if(!seen_objects.insert(hash).second)continue;
        auto raw=bytes(hash);
        std::string existing;
        auto s=db_->Get(ro,slice("O/"+raw),&existing);
        if(s.IsNotFound())continue;
        status(s,"check GC object before delete");
        batch.Delete(slice("O/"+raw));
        batch.Delete(slice("S/"+raw));
        res.reclaimed_bytes+=segmented_?uint64_t(SegmentStore::decode_location(existing).length):uint64_t(existing.size());
        ++res.removed_objects;
        erased_raw.push_back(std::move(raw));
    }
    std::set<forkfs::String> seen_roots;
    for(const auto& key:candidate_obsolete_roots) {
        if(!seen_roots.insert(key).second)continue;
        std::string existing;
        auto s=db_->Get(ro,slice("R/"+key),&existing);
        if(s.IsNotFound())continue;
        status(s,"check GC root before delete");
        batch.Delete(slice("R/"+key));
        ++res.removed_roots;
    }
    if(res.removed_objects==0 && res.removed_roots==0)return res;
    need(res.removed_objects<=objects_ && res.removed_roots<=roots_,"invalid GC sweep counters");
    batch.Put("M/sequence",slice(integer(expected+1)));
    batch.Put("M/objects",slice(integer(objects_-res.removed_objects)));
    batch.Put("M/roots",slice(integer(roots_-res.removed_roots)));
    if(segments_dirty_ && segments_){segments_->sync();segments_dirty_=false;}
    fault("gc_batch_before_write");
    leveldb::WriteOptions wo;wo.sync=true;
    auto result=db_->Write(wo,&batch);
    if(!result.ok()){poisoned_=true;status(result,"commit GC sweep batch");}
    wal_dirty_=false;buffered_txs_=0;buffered_bytes_=0;
    sequence_=expected+1;
    objects_-=res.removed_objects;
    roots_-=res.removed_roots;
    for(const auto& raw:erased_raw)object_cache_->Erase(slice(raw));
    fault("gc_batch_after_write");
    return res;
}
LevelStore::SegmentReclaimResult LevelStore::reclaim_segments(bool compact_sparse,bool seal_current) {
    SegmentReclaimResult result{};
    if(!segmented_ || !segments_)return result;
    std::lock_guard reclaim_lock(reclaim_mutex_);
    // Capture the sealed-segment ceiling and LevelDB snapshot atomically under mutex_ so:
    // 1. No currently active or future segment can have segment_id <= sealed_ceiling.
    // 2. No in-flight transact() can have appended records to a segment <= sealed_ceiling
    //    without its O/<id> descriptors already being visible in `snap`.
    uint64_t sealed_ceiling=0;
    Snapshot snap{};
    {
        std::lock_guard lock(mutex_);
        healthy();
        sync_locked();
        try {
            sealed_ceiling=seal_current?segments_->seal_active():segments_->sealed_segment_ceiling();
        } catch(const std::system_error&) {
            segments_->abandon();
            poisoned_=true;
            throw;
        }
        if(sealed_ceiling==0)return result;
        snap=gc_snapshot_locked();
    }

    // Scan live O/<id> descriptors at the captured snapshot without holding mutex_.
    struct LiveRef {Id object_id;SegmentStore::Location loc;};
    std::map<uint64_t,uint64_t> live_bytes;
    std::map<uint64_t,std::vector<LiveRef>> live_entries;
    {
        leveldb::ReadOptions ro;
        ro.verify_checksums=true;
        ro.fill_cache=false;
        ro.snapshot=static_cast<const leveldb::Snapshot*>(snap.handle.get());
        std::unique_ptr<leveldb::Iterator> it(db_->NewIterator(ro));
        for(it->Seek("O/");it->Valid() && it->key().starts_with("O/");it->Next()) {
            auto key=it->key().ToString();
            need(key.size()==34,"invalid object key during segment reclaim");
            auto loc=SegmentStore::decode_location(it->value().ToString());
            if(loc.segment_id<=sealed_ceiling) {
                live_bytes[loc.segment_id]+=SegmentStore::record_header_size+loc.length;
                if(compact_sparse)live_entries[loc.segment_id].push_back({id(key.substr(2)),loc});
            }
        }
        status(it->status(),"scan object locations for segment reclaim");
        snap={};
    }

    auto disk_segments=segments_->list_segments();
    // Phase A: unlink completely dead sealed segments (zero live references).
    for(const auto& seg:disk_segments) {
        if(seg.segment_id>sealed_ceiling)continue;
        if(live_bytes.contains(seg.segment_id))continue;
        std::unique_lock seg_lock(segment_read_mutex_);
        if(segments_->unlink_segment(seg.segment_id)) {
            ++result.segments_unlinked;
            result.segment_bytes_reclaimed+=seg.file_bytes;
        }
    }
    if(!compact_sparse)return result;

    // Phase B: relocate live objects out of fragmented sealed segments, publish
    // updated O/<id> descriptors atomically, then unlink the old sealed segment.
    for(const auto& seg:disk_segments) {
        if(seg.segment_id>sealed_ceiling)continue;
        auto it=live_bytes.find(seg.segment_id);
        if(it==live_bytes.end())continue;
        const uint64_t live_used=SegmentStore::header_size+it->second;
        const uint64_t dead_bytes=seg.file_bytes>live_used?seg.file_bytes-live_used:0;
        if(dead_bytes<4096 || live_used*5>seg.file_bytes*3)continue;

        const auto& refs=live_entries[seg.segment_id];
        constexpr size_t relocate_batch=64;
        for(size_t at=0;at<refs.size();) {
            const size_t end=std::min(refs.size(),at+relocate_batch);
            struct Prepared {Id object_id;SegmentStore::Location old_loc;Bytes payload;};
            std::vector<Prepared> prepared;
            prepared.reserve(end-at);
            // Read payloads from the sealed segment outside mutex_ so foreground
            // writes are not blocked by old-segment disk I/O.
            for(size_t i=at;i<end;++i) {
                prepared.push_back({refs[i].object_id,refs[i].loc,
                                    segments_->read(refs[i].object_id,refs[i].loc)});
            }
            {
                // Serialize active-segment append/sync/abandon and descriptor update
                // under mutex_ so Phase B never races with transact() on active_fd_.
                std::lock_guard lock(mutex_);healthy();
                struct Moved {Id object_id;SegmentStore::Location old_loc;SegmentStore::Location new_loc;};
                std::vector<Moved> moved;
                moved.reserve(prepared.size());
                leveldb::ReadOptions ro;ro.verify_checksums=true;ro.fill_cache=false;
                bool wrote_relocated=false;
                try {
                    for(const auto& item:prepared) {
                        std::string cur;
                        auto raw_key="O/"+bytes(item.object_id);
                        auto s=db_->Get(ro,slice(raw_key),&cur);
                        if(s.IsNotFound())continue;
                        status(s,"check object location during segment relocation");
                        if(cur!=SegmentStore::encode_location(item.old_loc))continue;
                        auto new_loc=segments_->append(item.object_id,item.payload);
                        wrote_relocated=true;
                        moved.push_back({item.object_id,item.old_loc,new_loc});
                    }
                    if(wrote_relocated || segments_dirty_){segments_->sync();segments_dirty_=false;}
                } catch(const std::system_error&) {
                    segments_->abandon();
                    poisoned_=true;
                    throw;
                } catch(...) {
                    if(wrote_relocated)segments_->abandon();
                    throw;
                }
                if(!moved.empty()) {
                    fault("segment_relocate_after_sync");
                    leveldb::WriteBatch batch;
                    for(const auto& m:moved) {
                        batch.Put(slice("O/"+bytes(m.object_id)),slice(SegmentStore::encode_location(m.new_loc)));
                    }
                    fault("segment_relocate_before_write");
                    leveldb::WriteOptions wo;wo.sync=true;
                    auto s=db_->Write(wo,&batch);
                    if(!s.ok()){poisoned_=true;status(s,"commit relocated segment locations");}
                    wal_dirty_=false;buffered_txs_=0;buffered_bytes_=0;
                    fault("segment_relocate_after_write");
                }
            }
            at=end;
        }
        // All live descriptors for seg.segment_id now point to newer segments.
        // Hold exclusive segment_read_mutex_ briefly so any in-flight reader has
        // already finished reading seg.segment_id before we unlink it.
        {
            std::unique_lock seg_lock(segment_read_mutex_);
            if(segments_->unlink_segment(seg.segment_id)) {
                ++result.segments_unlinked;
                ++result.segments_compacted;
                segments_->record_compacted(1);
                result.segment_bytes_reclaimed+=dead_bytes;
            }
        }
    }
    return result;
}
}
