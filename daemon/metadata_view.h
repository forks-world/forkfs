#pragma once
#include "forkfs_string.h"
#include "journal.h"

namespace forkfs {
// Namespace version view: persistent CoW tree on LevelDB, immutable sorted runs
// or flat roots for the legacy single-file backend.
class MetadataTree;
class MetadataNodeCache;
class AllocationCache;
class TreeHeightCache;
class NamespaceView {
public:
    using ObjectId=std::array<unsigned char,32>;
    using Bytes=std::vector<unsigned char>;
    using Map=std::map<forkfs::String,ObjectId>;
    using Objects=std::map<ObjectId,Bytes>;
    using Changes=std::map<forkfs::String,std::optional<ObjectId>>;
    using Range=std::pair<forkfs::String,forkfs::String>;
    struct Frozen {Map flat;std::vector<Bytes> runs;};
    static constexpr size_t soft_run_limit=16, hard_run_limit=32;
    struct Plan {std::vector<Bytes> objects;Bytes manifest;size_t run_count;};
    NamespaceView(const Journal& journal,const forkfs::String& name,bool revision=false,bool validate_root=true,
                  MetadataNodeCache* shared_nodes=nullptr);
    NamespaceView(const Journal& journal,const ObjectId& manifest,MetadataNodeCache* shared_nodes=nullptr);
    // Read-only view over a candidate namespace and its uncommitted payloads.
    NamespaceView(const Journal& journal,const Map& records,const Objects& objects);
    ~NamespaceView();
    std::vector<forkfs::String> page(const forkfs::String& prefix,const forkfs::String& after,size_t limit) const;
    std::vector<std::pair<forkfs::String,ObjectId>> page_references(const forkfs::String& prefix,const forkfs::String& after,size_t limit) const;
    bool contains(const forkfs::String& key) const;
    Bytes get(const forkfs::String& key) const;
    std::optional<Bytes> get_if_present(const forkfs::String& key) const;
    uint64_t value_size(const forkfs::String& key) const;
    uint64_t object_size(const ObjectId& id) const;
    std::vector<forkfs::String> keys(const forkfs::String& prefix) const;
    Map references() const;
    std::optional<ObjectId> reference(const forkfs::String& key) const {return lookup(key);}
    bool is_remote_backed_deferred(const forkfs::String& key) const {
        auto id=lookup(key);
        if(!id)return false;
        if(pending_ && pending_->contains(*id))return false;
        return !journal_.has_local_object(*id) && journal_.is_remote_backed(*id);
    }
    uint64_t allocated_bytes(const forkfs::String& prefix,AllocationCache& cache) const;
    const std::optional<ObjectId>& manifest_id() const {return manifest_id_;}
    bool legacy() const {return legacy_;}
    size_t run_count() const {return tree_?1:runs_.size();}
    Plan plan(const Changes& changes,bool compact=false,const std::vector<Range>& erased={},TreeHeightCache* heights=nullptr) const;
    Frozen freeze() const;
    static Plan compact_frozen(const Frozen& input);
    static void valid_name(const forkfs::String& name);
private:
    const Journal& journal_;
    const Map* candidate_=nullptr;
    const Objects* pending_=nullptr;
    std::optional<ObjectId> manifest_id_;
    mutable std::unique_ptr<MetadataTree> tree_;
    bool legacy_=false;
    std::vector<ObjectId> runs_;
    mutable std::map<ObjectId,Changes> cache_;
    std::optional<ObjectId> lookup(const forkfs::String& key) const;
    const Changes& run(const ObjectId& id) const;
    void load(const ObjectId& manifest,bool validate_root,MetadataNodeCache* shared_nodes);
    static Changes decode_run(const Bytes& payload);
    static Bytes encode_run(const Changes& changes);
    static Bytes encode_manifest(const std::vector<ObjectId>& runs);
};
}
