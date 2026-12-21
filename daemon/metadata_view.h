#pragma once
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
    using Map=std::map<std::string,ObjectId>;
    using Objects=std::map<ObjectId,Bytes>;
    using Changes=std::map<std::string,std::optional<ObjectId>>;
    using Range=std::pair<std::string,std::string>;
    struct Frozen {Map flat;std::vector<Bytes> runs;};
    static constexpr size_t soft_run_limit=16, hard_run_limit=32;
    struct Plan {std::vector<Bytes> objects;Bytes manifest;size_t run_count;};
    NamespaceView(const Journal& journal,const std::string& name,bool revision=false,bool validate_root=true,
                  MetadataNodeCache* shared_nodes=nullptr);
    NamespaceView(const Journal& journal,const ObjectId& manifest,MetadataNodeCache* shared_nodes=nullptr);
    // Read-only view over a candidate namespace and its uncommitted payloads.
    NamespaceView(const Journal& journal,const Map& records,const Objects& objects);
    ~NamespaceView();
    std::vector<std::string> page(const std::string& prefix,const std::string& after,size_t limit) const;
    std::vector<std::pair<std::string,ObjectId>> page_references(const std::string& prefix,const std::string& after,size_t limit) const;
    bool contains(const std::string& key) const;
    Bytes get(const std::string& key) const;
    std::optional<Bytes> get_if_present(const std::string& key) const;
    uint64_t value_size(const std::string& key) const;
    uint64_t object_size(const ObjectId& id) const;
    std::vector<std::string> keys(const std::string& prefix) const;
    Map references() const;
    std::optional<ObjectId> reference(const std::string& key) const {return lookup(key);}
    bool is_remote_backed_deferred(const std::string& key) const {
        auto id=lookup(key);
        if(!id)return false;
        if(pending_ && pending_->contains(*id))return false;
        return !journal_.has_local_object(*id) && journal_.is_remote_backed(*id);
    }
    uint64_t allocated_bytes(const std::string& prefix,AllocationCache& cache) const;
    const std::optional<ObjectId>& manifest_id() const {return manifest_id_;}
    bool legacy() const {return legacy_;}
    size_t run_count() const {return tree_?1:runs_.size();}
    Plan plan(const Changes& changes,bool compact=false,const std::vector<Range>& erased={},TreeHeightCache* heights=nullptr) const;
    Frozen freeze() const;
    static Plan compact_frozen(const Frozen& input);
    static void valid_name(const std::string& name);
private:
    const Journal& journal_;
    const Map* candidate_=nullptr;
    const Objects* pending_=nullptr;
    std::optional<ObjectId> manifest_id_;
    mutable std::unique_ptr<MetadataTree> tree_;
    bool legacy_=false;
    std::vector<ObjectId> runs_;
    mutable std::map<ObjectId,Changes> cache_;
    std::optional<ObjectId> lookup(const std::string& key) const;
    const Changes& run(const ObjectId& id) const;
    void load(const ObjectId& manifest,bool validate_root,MetadataNodeCache* shared_nodes);
    static Changes decode_run(const Bytes& payload);
    static Bytes encode_run(const Changes& changes);
    static Bytes encode_manifest(const std::vector<ObjectId>& runs);
};
}
