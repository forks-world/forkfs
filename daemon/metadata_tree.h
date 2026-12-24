#pragma once
#include "forkfs_string.h"
#include "journal.h"
namespace leveldb {class Cache;}
namespace forkfs {
class MetadataNodeCache;
// Immutable-node summaries are safe across Worlds/revisions and never use
// size/mtime as content identity. The LRU is bounded to one MiB per repository.
class AllocationCache {
public:
    struct Summary {uint64_t bytes;unsigned height;};
    AllocationCache();
    ~AllocationCache();
    bool get(const std::array<unsigned char,32>& id,Summary& value);
    void put(const std::array<unsigned char,32>& id,Summary value);
    void prune();
private:
    std::unique_ptr<leveldb::Cache> cache_;
};
// Repository-owned, bounded memo of verified immutable subtree heights.
// Container serialization protects use; summaries never retain objects for GC.
class TreeHeightCache {
public:
    explicit TreeHeightCache(size_t bytes=64*1024*1024);
    ~TreeHeightCache();
    std::optional<unsigned> get(const std::array<unsigned char,32>& id);
    void put(const std::array<unsigned char,32>& id,unsigned height);
    void prune();
    size_t charge() const;
    uint64_t hits() const {return hits_;}
    uint64_t misses() const {return misses_;}
private:
    std::unique_ptr<leveldb::Cache> cache_;
    uint64_t hits_=0,misses_=0;
};
// Persistent ordered index above LevelDB. It stores no WAL/SST/compaction logic.
// Content-derived priorities make the CoW treap deterministic across devices.
class MetadataTree {
public:
    using Id=std::array<unsigned char,32>;
    using Bytes=std::vector<unsigned char>;
    using Map=std::map<forkfs::String,Id>;
    using Changes=std::map<forkfs::String,std::optional<Id>>;
    using Range=std::pair<forkfs::String,forkfs::String>;
    MetadataTree(const Journal& store,Id root={},MetadataNodeCache* shared_nodes=nullptr)
        :store_(store),root_(root),shared_nodes_(shared_nodes) {}
    std::optional<Id> lookup(const forkfs::String& key) const;
    std::vector<forkfs::String> keys(const forkfs::String& prefix) const;
    std::vector<forkfs::String> page(const forkfs::String& prefix,const forkfs::String& after,size_t limit) const;
    std::vector<std::pair<forkfs::String,Id>> page_references(const forkfs::String& prefix,const forkfs::String& after,size_t limit) const;
    Map entries() const;
    struct Plan {Bytes manifest;std::vector<Bytes> objects;};
    // One editor per publication session. Plans may be retried or composed
    // before publication; pending nodes must remain available until then.
    // After successful publication, use a fresh editor at the committed root
    // before the next apply. Returning a Plan does not acknowledge a commit.
    // A repository-owned height cache can reuse verified immutable subtree
    // heights across fresh editors. Cold/evicted subtrees are still checked.
    // Erase half-open ranges before applying point changes. Whole subtrees can
    // be detached without generating a mutation for every removed leaf.
    Plan apply(const Changes& changes,const std::vector<Range>& erased={},TreeHeightCache* heights=nullptr);
    // Sum each referenced payload's length rounded to 512-byte units. Missing
    // sparse positions have no leaf and contribute zero; shared positions count
    // per reference, not as exclusive ownership of repository disk blocks.
    uint64_t allocated_bytes(const forkfs::String& prefix,AllocationCache& cache) const;
private:
    friend class MetadataNodeCache;
    struct Node {forkfs::String key;Id value{},left{},right{};};
    using NodePtr=std::shared_ptr<const Node>;
    const Journal& store_;
    Id root_;
    MetadataNodeCache* shared_nodes_;
    mutable std::map<Id,Node> cache_;
    mutable std::map<Id,NodePtr> pinned_nodes_;
    mutable std::map<Id,unsigned> heights_;
    std::map<Id,Bytes> pending_;
    const Node& node(const Id& id) const;
    Node load_node(const Id& id) const;
    template<class Collect>
    void visit_page(const forkfs::String& prefix,const forkfs::String& after,size_t limit,Collect collect) const;
    static bool higher(const Node& a,const Node& b);
    Id make(const Node& node);
    unsigned height(Id root,unsigned depth,TreeHeightCache* shared) const;
    // Editing is iterative: intermediate batch trees may exceed the final limit.
    Id set(Id root,const forkfs::String& key,const std::optional<Id>& value);
    Id merge(Id left,Id right);
    std::pair<Id,Id> split(Id root,const forkfs::String& boundary);
};

// Repository-owned cache of decoded, verified nodes keyed by content ID.
// A tree pins the nodes it uses for that view's lifetime; GC ignores the cache.
class MetadataNodeCache {
public:
    MetadataNodeCache();
    ~MetadataNodeCache();
    void prune();
private:
    friend class MetadataTree;
    MetadataTree::NodePtr get(const MetadataTree::Id& id) const;
    void put(const MetadataTree::Id& id,const MetadataTree::NodePtr& node);
    std::unique_ptr<leveldb::Cache> cache_;
};
}
