#include "metadata_tree.h"
#include <cstring>
#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>
#include <leveldb/cache.h>
namespace forkfs {
AllocationCache::AllocationCache():cache_(leveldb::NewLRUCache(1024*1024)) {}
AllocationCache::~AllocationCache()=default;
bool AllocationCache::get(const std::array<unsigned char,32>& id,Summary& value) {
    auto key=leveldb::Slice(reinterpret_cast<const char*>(id.data()),id.size());auto handle=cache_->Lookup(key);
    if(!handle)return false;value=*static_cast<Summary*>(cache_->Value(handle));cache_->Release(handle);return true;
}
void AllocationCache::put(const std::array<unsigned char,32>& id,Summary value) {
    auto owned=std::make_unique<Summary>(value);auto key=leveldb::Slice(reinterpret_cast<const char*>(id.data()),id.size());
    auto handle=cache_->Insert(key,owned.get(),sizeof(Summary)+32,[](const leveldb::Slice&,void* p){delete static_cast<Summary*>(p);});
    owned.release();cache_->Release(handle);
}
void AllocationCache::prune(){cache_->Prune();}
TreeHeightCache::TreeHeightCache(size_t bytes):cache_(leveldb::NewLRUCache(bytes)) {}
TreeHeightCache::~TreeHeightCache()=default;
std::optional<unsigned> TreeHeightCache::get(const std::array<unsigned char,32>& id) {
    auto handle=cache_->Lookup(leveldb::Slice(reinterpret_cast<const char*>(id.data()),id.size()));
    if(!handle){++misses_;return std::nullopt;}
    auto height=*static_cast<unsigned*>(cache_->Value(handle));cache_->Release(handle);++hits_;return height;
}
void TreeHeightCache::put(const std::array<unsigned char,32>& id,unsigned height) {
    if(!height || height>256)throw std::runtime_error("invalid metadata height summary");
    auto owned=std::make_unique<unsigned>(height);
    auto handle=cache_->Insert(leveldb::Slice(reinterpret_cast<const char*>(id.data()),id.size()),owned.get(),sizeof(unsigned)+32+128,
        [](const leveldb::Slice&,void* p){delete static_cast<unsigned*>(p);});
    owned.release();cache_->Release(handle);
}
void TreeHeightCache::prune(){cache_->Prune();}
size_t TreeHeightCache::charge() const {return cache_->TotalCharge();}
MetadataNodeCache::MetadataNodeCache():cache_(leveldb::NewLRUCache(4*1024*1024)) {}
MetadataNodeCache::~MetadataNodeCache()=default;
void MetadataNodeCache::prune(){cache_->Prune();}
MetadataTree::NodePtr MetadataNodeCache::get(const MetadataTree::Id& id) const {
    auto key=leveldb::Slice(reinterpret_cast<const char*>(id.data()),id.size());
    auto handle=cache_->Lookup(key);
    if(!handle)return {};
    auto node=*static_cast<const MetadataTree::NodePtr*>(cache_->Value(handle));
    cache_->Release(handle);
    return node;
}
void MetadataNodeCache::put(const MetadataTree::Id& id,const MetadataTree::NodePtr& node) {
    auto owned=std::make_unique<MetadataTree::NodePtr>(node);
    auto key=leveldb::Slice(reinterpret_cast<const char*>(id.data()),id.size());
    size_t charge=sizeof(MetadataTree::Node)+node->key.capacity()+id.size()+128;
    auto handle=cache_->Insert(key,owned.get(),charge,[](const leveldb::Slice&,void* value){
        delete static_cast<MetadataTree::NodePtr*>(value);
    });
    owned.release();
    cache_->Release(handle);
}
namespace {
using Id=MetadataTree::Id;
using Bytes=MetadataTree::Bytes;
void need(bool ok,const char* message) {if(!ok)throw std::runtime_error(message);}
uint32_t u32(const unsigned char* p) {uint32_t n=0;for(unsigned i=0;i<4;++i)n|=uint32_t(p[i])<<(8*i);return n;}
bool valid_key(const forkfs::String& key) {
    return key.size()>=8 && key.size()<=1024 && key.starts_with(forkfs::String("\0forkfs/",8));
}
Id priority(const forkfs::String& key) {
    forkfs::String input="forkfs.metadata.priority.v1"+key;return Journal::object_id(Bytes(input.begin(),input.end()));
}
}
const MetadataTree::Node& MetadataTree::node(const Id& id) const {
    auto cached=cache_.find(id);if(cached!=cache_.end())return cached->second;
    if(shared_nodes_){
        auto pinned=pinned_nodes_.find(id);
        if(pinned!=pinned_nodes_.end())return *pinned->second;
        auto node=shared_nodes_->get(id);
        if(!node){
            node=std::make_shared<const Node>(load_node(id));
            shared_nodes_->put(id,node);
        }
        return *pinned_nodes_.emplace(id,std::move(node)).first->second;
    }
    return cache_.emplace(id,load_node(id)).first->second;
}
MetadataTree::Node MetadataTree::load_node(const Id& id) const {
    auto b=store_.get_object(id);need(b.size()>=108 && !memcmp(b.data(),"FFTRNO01",8),"invalid metadata tree node");
    auto n=u32(b.data()+8);need(n>=8 && n<=1024 && b.size()==108+uint64_t(n),"invalid metadata node length");
    Node result;result.key.assign(b.begin()+108,b.end());
    need(valid_key(result.key),"invalid metadata node key");
    memcpy(result.value.data(),b.data()+12,32);memcpy(result.left.data(),b.data()+44,32);memcpy(result.right.data(),b.data()+76,32);
    need(result.value!=Id{},"zero metadata value reference");return result;
}
bool MetadataTree::higher(const Node& a,const Node& b) {
    auto pa=priority(a.key),pb=priority(b.key);return pa==pb?a.key>b.key:pa>pb;
}
Id MetadataTree::make(const Node& n) {
    need(valid_key(n.key) && n.value!=Id{},"invalid metadata node");
    Bytes b(108+n.key.size());memcpy(b.data(),"FFTRNO01",8);
    for(unsigned i=0;i<4;++i)b[8+i]=static_cast<unsigned char>(n.key.size()>>(8*i));
    memcpy(b.data()+12,n.value.data(),32);memcpy(b.data()+44,n.left.data(),32);memcpy(b.data()+76,n.right.data(),32);
    memcpy(b.data()+108,n.key.data(),n.key.size());auto id=Journal::object_id(b);
    cache_[id]=n;pending_.emplace(id,std::move(b));return id;
}
unsigned MetadataTree::height(Id root,unsigned depth,TreeHeightCache* shared) const {
    if(root==Id{})return 0;
    need(depth<256,"metadata tree depth limit");
    auto known=heights_.find(root);
    if(known!=heights_.end()){need(known->second<=256-depth,"metadata tree depth limit");return known->second;}
    if(shared)if(auto cached=shared->get(root)){
        need(*cached<=256-depth,"metadata tree depth limit");heights_.emplace(root,*cached);return *cached;
    }
    const auto& n=node(root);
    auto result=1+std::max(height(n.left,depth+1,shared),height(n.right,depth+1,shared));
    heights_.emplace(root,result);if(shared)shared->put(root,result);return result;
}
Id MetadataTree::merge(Id left,Id right) {
    struct Step {Node node;bool replace_right;};
    std::vector<Step> path;std::set<Id> visited;
    while(left!=Id{} && right!=Id{}) {
        auto a=node(left),b=node(right);
        if(higher(a,b)) {
            need(visited.insert(left).second,"metadata tree cycle");
            path.push_back({a,true});left=a.right;
        } else {
            need(visited.insert(right).second,"metadata tree cycle");
            path.push_back({b,false});right=b.left;
        }
    }
    auto result=left==Id{}?right:left;
    for(auto i=path.rbegin();i!=path.rend();++i) {
        if(i->replace_right)i->node.right=result;else i->node.left=result;
        result=make(i->node);
    }
    return result;
}
Id MetadataTree::set(Id root,const forkfs::String& key,const std::optional<Id>& value) {
    struct Step {Node node;bool went_left;};
    std::vector<Step> path;std::set<Id> visited;auto current=root;Id result{};
    while(current!=Id{}) {
        need(visited.insert(current).second,"metadata tree cycle");auto n=node(current);
        if(key==n.key) {
            if(value && n.value==*value)return root;
            if(!value)result=merge(n.left,n.right);
            else {n.value=*value;result=make(n);}
            break;
        }
        auto left=key<n.key;path.push_back({n,left});current=left?n.left:n.right;
    }
    if(current==Id{}) {if(!value)return root;result=make({key,*value,{},{}});}
    for(auto i=path.rbegin();i!=path.rend();++i) {
        auto n=i->node;
        if(i->went_left) {
            n.left=result;
            if(n.left!=Id{} && higher(node(n.left),n)) {
                auto top=node(n.left);n.left=top.right;top.right=make(n);result=make(top);continue;
            }
        } else {
            n.right=result;
            if(n.right!=Id{} && higher(node(n.right),n)) {
                auto top=node(n.right);n.right=top.left;top.left=make(n);result=make(top);continue;
            }
        }
        result=make(n);
    }
    return result;
}
std::pair<Id,Id> MetadataTree::split(Id root,const forkfs::String& boundary) {
    struct Step {Node node;bool below;};std::vector<Step> path;std::set<Id> visited;
    while(root!=Id{}) {
        need(visited.insert(root).second,"metadata tree cycle");auto n=node(root);bool below=n.key<boundary;
        path.push_back({n,below});root=below?n.right:n.left;
    }
    Id left{},right{};
    for(auto i=path.rbegin();i!=path.rend();++i) {
        auto n=i->node;if(i->below){n.right=left;left=make(n);}else{n.left=right;right=make(n);}
    }
    return {left,right};
}
std::optional<Id> MetadataTree::lookup(const forkfs::String& key) const {
    Id current=root_;unsigned depth=0;
    while(current!=Id{}) {
        need(depth++<256,"metadata tree depth limit");const auto& n=node(current);
        if(key==n.key)return n.value;current=key<n.key?n.left:n.right;
    }
    return std::nullopt;
}
std::vector<forkfs::String> MetadataTree::keys(const forkfs::String& prefix) const {
    forkfs::String upper=prefix;bool bounded=false;
    for(size_t i=upper.size();i>0;--i) {
        auto c=static_cast<unsigned char>(upper[i-1]);
        if(c!=255){upper[i-1]=static_cast<char>(c+1);upper.resize(i);bounded=true;break;}
    }
    std::vector<forkfs::String> result;
    std::function<void(Id,unsigned)> walk=[&](Id id,unsigned depth) {
        if(id==Id{})return;need(depth<256,"metadata tree depth limit");const auto& n=node(id);
        if(n.key>=prefix)walk(n.left,depth+1);
        if(n.key.starts_with(prefix))result.push_back(n.key);
        if(!bounded || n.key<upper)walk(n.right,depth+1);
    };
    walk(root_,0);return result;
}
std::vector<forkfs::String> MetadataTree::page(const forkfs::String& prefix,const forkfs::String& after,size_t limit) const {
    std::vector<forkfs::String> result;
    visit_page(prefix,after,limit,[&](const Node& n){result.push_back(n.key);});
    return result;
}
std::vector<std::pair<forkfs::String,MetadataTree::Id>> MetadataTree::page_references(
    const forkfs::String& prefix,const forkfs::String& after,size_t limit) const {
    std::vector<std::pair<forkfs::String,Id>> result;
    visit_page(prefix,after,limit,[&](const Node& n){result.emplace_back(n.key,n.value);});
    return result;
}
template<class Collect>
void MetadataTree::visit_page(const forkfs::String& prefix,const forkfs::String& after,size_t limit,Collect collect) const {
    need(limit>0 && limit<=1025 && (after.empty() || after.starts_with(prefix)),"invalid metadata page request");
    auto lower=after.empty()?prefix:after;forkfs::String upper=prefix;bool bounded=false;
    for(size_t i=upper.size();i>0;--i){auto c=static_cast<unsigned char>(upper[i-1]);if(c!=255){upper[i-1]=static_cast<char>(c+1);upper.resize(i);bounded=true;break;}}
    auto walk=[&](auto&& self,const Id& id,unsigned depth) -> void {
        if(id==Id{} || limit==0)return;
        need(depth<256,"metadata tree depth limit");
        const auto& n=node(id);
        if(n.key>lower)self(self,n.left,depth+1);
        if(limit==0)return;
        if(n.key.starts_with(prefix) && (after.empty() || n.key>after)){
            collect(n);
            --limit;
        }
        if(!bounded || n.key<upper)self(self,n.right,depth+1);
    };
    walk(walk,root_,0);
}
MetadataTree::Map MetadataTree::entries() const {
    Map result;std::set<Id> visited;
    std::function<void(Id,const forkfs::String*,const forkfs::String*,unsigned)> walk=[&](Id id,const forkfs::String* lo,const forkfs::String* hi,unsigned depth) {
        if(id==Id{})return;need(depth<256 && visited.insert(id).second,"metadata tree cycle/depth");const auto& n=node(id);
        need((!lo || *lo<n.key) && (!hi || n.key<*hi),"metadata tree ordering mismatch");
        if(n.left!=Id{})need(!higher(node(n.left),n),"metadata tree heap mismatch");
        if(n.right!=Id{})need(!higher(node(n.right),n),"metadata tree heap mismatch");
        walk(n.left,lo,&n.key,depth+1);result.emplace(n.key,n.value);walk(n.right,&n.key,hi,depth+1);
    };
    walk(root_,nullptr,nullptr,0);return result;
}
MetadataTree::Plan MetadataTree::apply(const Changes& changes,const std::vector<Range>& erased,TreeHeightCache* shared) {
    const forkfs::String namespace_root("\0forkfs/root",12);
    // Reject malformed batches before changing the editor, including absent
    // deletes and no-op updates that never reach make().
    for(const auto& [key,value]:changes) {
        need(valid_key(key),"invalid metadata change key");
        need(!value || *value!=Id{},"zero metadata value reference");
        need(key!=namespace_root || value.has_value(),"cannot delete namespace root");
    }
    need(changes.contains(namespace_root) || lookup(namespace_root).has_value(),"metadata tree missing namespace root");
    for(const auto& [lower,upper]:erased) {
        need(valid_key(lower) && valid_key(upper) && lower<upper,"invalid metadata erase range");
        need(namespace_root<lower || namespace_root>=upper,"cannot delete namespace root");
    }
    // Validate the complete candidate: rotations can deepen untouched subtrees.
    // A shared cache reuses immutable heights across editors. Every reuse still
    // checks the subtree height against its NEW depth after rotations/merges.
    auto candidate=root_;
    for(const auto& [lower,upper]:erased) {
        auto [left,tail]=split(candidate,lower);auto [removed,right]=split(tail,upper);
        (void)removed;candidate=merge(left,right);
    }
    for(const auto& [key,value]:changes)candidate=set(candidate,key,value);
    if(candidate!=root_)height(candidate,0,shared);
    Plan result;result.manifest.resize(40);memcpy(result.manifest.data(),"FFTREE01",8);memcpy(result.manifest.data()+8,candidate.data(),32);
    std::set<Id> visited;
    std::function<void(Id)> collect=[&](Id id) {
        auto it=pending_.find(id);if(it==pending_.end() || !visited.insert(id).second)return;
        auto n=node(id);collect(n.left);collect(n.right);result.objects.push_back(it->second);
    };
    collect(candidate);root_=candidate;return result;
}
uint64_t MetadataTree::allocated_bytes(const forkfs::String& prefix,AllocationCache& cache) const {
    forkfs::String upper=prefix;bool bounded=false;
    for(size_t i=upper.size();i>0;--i)if(static_cast<unsigned char>(upper[i-1])!=255){
        upper[i-1]=static_cast<char>(static_cast<unsigned char>(upper[i-1])+1);upper.resize(i);bounded=true;break;}
    auto add=[](uint64_t a,uint64_t b){need(b<=UINT64_MAX-a,"allocation size overflow");return a+b;};
    auto weight=[&](const Id& value){auto length=store_.object_size(value);need(length<=UINT64_MAX-511,"allocation size overflow");return ((length+511)/512)*512;};
    std::function<AllocationCache::Summary(Id,unsigned)> total=[&](Id id,unsigned depth)->AllocationCache::Summary {
        if(id==Id{})return {0,0};need(depth<256,"metadata tree depth limit");AllocationCache::Summary result{};
        if(cache.get(id,result)){need(result.height<=256-depth,"metadata tree depth limit");return result;}
        const auto& n=node(id);auto left=total(n.left,depth+1),right=total(n.right,depth+1);
        result={add(add(left.bytes,right.bytes),weight(n.value)),1+std::max(left.height,right.height)};cache.put(id,result);return result;
    };
    std::function<uint64_t(Id,const forkfs::String*,const forkfs::String*,unsigned)> range=[&](Id id,const forkfs::String* lower_bound,const forkfs::String* upper_bound,unsigned depth)->uint64_t {
        if(id==Id{})return 0;need(depth<256,"metadata tree depth limit");
        if(lower_bound && *lower_bound>=prefix && (!bounded || (upper_bound && *upper_bound<=upper)))return total(id,depth).bytes;
        const auto& n=node(id);
        if(n.key<prefix)return range(n.right,&n.key,upper_bound,depth+1);
        if(bounded && n.key>=upper)return range(n.left,lower_bound,&n.key,depth+1);
        return add(add(weight(n.value),range(n.left,lower_bound,&n.key,depth+1)),range(n.right,&n.key,upper_bound,depth+1));
    };
    return range(root_,nullptr,nullptr,0);
}
}
