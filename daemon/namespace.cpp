#include "namespace.h"
#include "metadata_view.h"
#include "metadata_tree.h"
#include "compaction.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <set>
#include <stdexcept>
#include <system_error>
#include <fcntl.h>
#include <unistd.h>

namespace forkfs {
namespace {
using ObjectId=std::array<unsigned char,32>;
const forkfs::String history("\0forkfs-history/",16);
forkfs::String hex_id(const ObjectId& id) {
    forkfs::String result;result.reserve(64);const char* hex="0123456789abcdef";
    for(auto c:id){result+=hex[c>>4];result+=hex[c&15];}return result;
}
void valid_view_name(const forkfs::String& name) {
    if(name.empty() || name.size()>64 || !std::all_of(name.begin(),name.end(),[](unsigned char c){
        return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.';
    }) || name=="." || name=="..")throw std::runtime_error("invalid World/revision name");
}
ObjectId revision_manifest(const Journal& j,const forkfs::String& name) {
    valid_view_name(name);auto b=j.get(history+"revision/"+name);
    if(b.size()!=80 || memcmp(b.data(),"FFREV001",8))throw std::runtime_error("invalid revision record");
    ObjectId id{};std::copy_n(b.data()+8,32,id.begin());return id;
}
}
namespace {
using Bytes=std::vector<unsigned char>;
const forkfs::String prefix("\0forkfs/",8);
const forkfs::String root_key=prefix+"root",volume_name_key=prefix+"volume-name";
void need(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }
[[noreturn]] void bad_handle(const char* message) { throw std::system_error(EBADF,std::generic_category(),message); }
[[noreturn]] void missing_xattr() {
#ifdef ENOATTR
    throw std::system_error(ENOATTR,std::generic_category(),"extended attribute not found");
#else
    throw std::system_error(ENODATA,std::generic_category(),"extended attribute not found");
#endif
}
[[noreturn]] void existing_xattr() { throw std::system_error(EEXIST,std::generic_category(),"extended attribute already exists"); }
uint64_t load(const unsigned char* p,size_t n) {
    uint64_t v=0;for(size_t i=0;i<n;++i)v|=uint64_t(p[i])<<(8*i);return v;
}
void store(unsigned char* p,uint64_t v,size_t n) {
    for(size_t i=0;i<n;++i)p[i]=static_cast<unsigned char>(v>>(8*i));
}
uint64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
forkfs::String inode_key(const forkfs::String& id) {return prefix+"inode/"+id;}
forkfs::String allocated_key(const forkfs::String& id) {return prefix+"allocated/"+id;}
forkfs::String xattr_prefix(const forkfs::String& id) {return prefix+"xattr/"+id+"/";}
forkfs::String content_key(const forkfs::String& id) {return prefix+"content/"+id;}
forkfs::String prefix_end(forkfs::String value) {
    for(size_t i=value.size();i>0;--i)if(static_cast<unsigned char>(value[i-1])!=255){
        value[i-1]=static_cast<char>(static_cast<unsigned char>(value[i-1])+1);value.resize(i);return value;}
    throw std::runtime_error("invalid unbounded prefix");
}
forkfs::String directory_prefix(const forkfs::String& id) {return prefix+"entry/"+id+"/";}
forkfs::String entry_key(const forkfs::String& id,const forkfs::String& name) {return directory_prefix(id)+name;}
bool valid_id(const forkfs::String& id) {
    return id.size()==32 && std::all_of(id.begin(),id.end(),[](char c){return (c>='0'&&c<='9')||(c>='a'&&c<='f');});
}
Bytes id_bytes(const forkfs::String& id) {need(valid_id(id),"invalid inode identity");return Bytes(id.begin(),id.end());}
forkfs::String decode_id(const Bytes& b) {forkfs::String id(b.begin(),b.end());need(valid_id(id),"invalid inode reference");return id;}
forkfs::String root(const NamespaceView& journal) {
    auto value=journal.get_if_present(root_key);
    need(value.has_value(),"filesystem not initialized; use fs-init");
    return decode_id(*value);
}
InodeInfo decode_inode(const Bytes& b,const forkfs::String& id,bool orphan=false) {
    bool large=b.size()==64 && !memcmp(b.data(),"FFINOD03",8);
    bool socket_format=b.size()==72 && !memcmp(b.data(),"FFINOD05",8);
    bool flagged=(b.size()==72 && !memcmp(b.data(),"FFINOD04",8)) || socket_format;
    bool extended=flagged || large || (b.size()==64 && !memcmp(b.data(),"FFINOD02",8));
    need(extended || (b.size()==48 && !memcmp(b.data(),"FFINOD01",8)),"invalid inode record");
    auto type=load(b.data()+8,4),encoded_mode=load(b.data()+12,4);
    // Older readers reject this mode bit instead of silently losing xattrs.
    bool xattrs=(encoded_mode&0x80000000U)!=0;auto mode=encoded_mode&~uint64_t(0x80000000U);
    need((type==1||type==2||type==3||type==4||type==5||(socket_format&&type==6)) && mode<=supported_mode_bits,"unsupported inode attributes");
    InodeInfo n{id,type==2,static_cast<uint32_t>(mode),load(b.data()+16,8),load(b.data()+24,8),
                load(b.data()+32,8),load(b.data()+40,8),type==3,type==4,xattrs};
    need(n.size<=maximum_file_bytes && (flagged?(n.size<=legacy_file_bytes || n.chunked):large?(n.chunked && n.size>legacy_file_bytes):n.size<=legacy_file_bytes),"invalid inode size/version");
    if(flagged){n.flags=load(b.data()+64,4);need(load(b.data()+68,4)==0 && !(n.flags&~supported_file_flags),"unsupported file flags");}
    n.fifo=type==5;
    n.socket=type==6;
    n.accessed_ns=extended?load(b.data()+48,8):n.modified_ns;n.birth_ns=extended?load(b.data()+56,8):n.changed_ns;
    need(n.accessed_ns<=INT64_MAX && n.birth_ns<=INT64_MAX,"inode time exceeds supported nanosecond range");
    need((orphan?(n.directory?n.links==2:n.links==0):n.links>0) && (!n.directory || (n.links>=2 && n.size==0)) &&
         (!n.fifo || (!n.directory && !n.symlink && !n.socket && !n.chunked && n.size==0)) &&
         (!n.socket || (!n.directory && !n.symlink && !n.fifo && !n.chunked && n.size==0)),"invalid inode state");return n;
}
InodeInfo inode(const NamespaceView& journal,const forkfs::String& id) {return decode_inode(journal.get(inode_key(id)),id);}
forkfs::String orphan_prefix(const forkfs::String& world,const forkfs::String& id) {return history+"orphan/"+world+"/"+id+"/";}
std::unique_ptr<NamespaceView> retained_orphan(const Journal& journal,const forkfs::String& pre) {
    if(!journal.contains(pre+"tree"))return {};
    auto b=journal.get(pre+"tree");need(b.size()==40 && !memcmp(b.data(),"FFTREE01",8),"invalid orphan tree");
    return std::make_unique<NamespaceView>(journal,journal.root_object(pre+"tree"));
}
void mutable_inode(const InodeInfo& n) {
    if(n.flags&file_flag_immutable)throw std::system_error(EPERM,std::generic_category(),"inode is user immutable");
}
void non_append_inode(const InodeInfo& n) {
    if(n.flags&file_flag_append)throw std::system_error(EPERM,std::generic_category(),"inode is append only");
}
void mutable_metadata(const InodeInfo& n) {mutable_inode(n);non_append_inode(n);}
Bytes encode(const InodeInfo& n) {
    Bytes b(n.flags||n.socket?72:64);memcpy(b.data(),n.socket?"FFINOD05":n.flags?"FFINOD04":n.size>legacy_file_bytes?"FFINOD03":"FFINOD02",8);store(b.data()+8,n.socket?6:n.fifo?5:n.symlink?3:n.directory?2:n.chunked?4:1,4);
    store(b.data()+12,uint64_t(n.mode)|(n.xattrs?uint64_t(0x80000000U):0),4);store(b.data()+16,n.links,8);store(b.data()+24,n.size,8);
    store(b.data()+32,n.modified_ns,8);store(b.data()+40,n.changed_ns,8);
    store(b.data()+48,n.accessed_ns,8);store(b.data()+56,n.birth_ns,8);if(n.flags)store(b.data()+64,n.flags,4);return b;
}
void valid_xattr_name(const forkfs::String& name);
forkfs::String chunk_suffix(uint64_t index) {
    need(index<maximum_file_bytes/file_chunk_bytes,"invalid file chunk index");
    auto digits=forkfs::to_string(index);
    // Preserve every old key. Extended keys sort after the old 0000..1023 range
    // and remain numerically ordered without rewriting existing content leaves.
    return index<legacy_file_bytes/file_chunk_bytes?forkfs::String(4-digits.size(),'0')+digits:
        "x"+forkfs::String(8-digits.size(),'0')+digits;
}
bool parse_chunk_suffix(std::string_view suffix,uint64_t& index) {
    bool extended=suffix.size()==9 && suffix[0]=='x';
    if(!extended && suffix.size()!=4)return false;
    if(extended)suffix.remove_prefix(1);
    index=0;for(char c:suffix){if(c<'0'||c>'9')return false;index=index*10+uint64_t(c-'0');}
    return index<maximum_file_bytes/file_chunk_bytes &&
        (extended?index>=legacy_file_bytes/file_chunk_bytes:index<legacy_file_bytes/file_chunk_bytes);
}
bool valid_orphan_field(const forkfs::String& field) {
    if(field=="inode" || field=="content" || field=="tree")return true;
    if(field.starts_with("xattr/")){valid_xattr_name(field.substr(6));return true;}
    uint64_t index;return field.starts_with("chunk/") && parse_chunk_suffix(std::string_view(field).substr(6),index);
}
forkfs::String random_hex_id() {
    unsigned char bytes[16];
#ifdef __APPLE__
    arc4random_buf(bytes,sizeof(bytes));
#else
    int fd=open("/dev/urandom",O_RDONLY|O_CLOEXEC);
    if(fd<0)throw std::system_error(errno,std::generic_category(),"open identity entropy");
    size_t at=0;
    while(at<sizeof(bytes)) {
        auto n=::read(fd,bytes+at,sizeof(bytes)-at);
        if(n<0 && errno==EINTR)continue;
        if(n<=0){int error=n<0?errno:EIO;close(fd);throw std::system_error(error,std::generic_category(),"identity entropy");}
        at+=n;
    }
    close(fd);
#endif
    static constexpr char hex[]="0123456789abcdef";
    forkfs::String id(2*sizeof(bytes),'\0');
    for(size_t i=0;i<sizeof(bytes);++i){
        id[2*i]=hex[bytes[i]>>4];
        id[2*i+1]=hex[bytes[i]&15];
    }
    return id;
}
forkfs::String new_id(const NamespaceView& journal) {
    for(int attempt=0;attempt<8;++attempt) {
        auto id=random_hex_id();
        if(!journal.contains(allocated_key(id)) && !journal.contains(inode_key(id)))return id;
    }
    throw std::runtime_error("inode identity collision");
}
void valid_utf8_text(const forkfs::String& value, bool reject_controls) {
    // Keep original bytes as identity. Decode to reject malformed UTF-8; the
    // strict metadata policy additionally excludes C0/DEL/C1 controls.
    for(size_t at=0;at<value.size();) {
        const auto lead=static_cast<unsigned char>(value[at++]);
        uint32_t scalar=lead,minimum=0;size_t remaining=0;
        if(lead<0x80){}
        else if(lead>=0xc2 && lead<=0xdf){scalar=lead&0x1f;remaining=1;minimum=0x80;}
        else if(lead>=0xe0 && lead<=0xef){scalar=lead&0x0f;remaining=2;minimum=0x800;}
        else if(lead>=0xf0 && lead<=0xf4){scalar=lead&0x07;remaining=3;minimum=0x10000;}
        else need(false,"invalid UTF-8 namespace text");
        need(remaining<=value.size()-at,"invalid UTF-8 namespace text");
        for(size_t i=0;i<remaining;++i) {
            const auto next=static_cast<unsigned char>(value[at++]);
            need((next&0xc0)==0x80,"invalid UTF-8 namespace text");
            scalar=(scalar<<6)|(next&0x3f);
        }
        need(scalar>=minimum && scalar<=0x10ffff && !(scalar>=0xd800 && scalar<=0xdfff),"invalid UTF-8 namespace text");
        need(scalar!=0,"NUL is not valid namespace text");
        if(reject_controls)need(scalar>=0x20 && !(scalar>=0x7f && scalar<=0x9f),"invalid control character in namespace text");
    }
}
void valid_namespace_text(const forkfs::String& value) { valid_utf8_text(value,true); }
void valid_path_text(const forkfs::String& value) { valid_utf8_text(value,false); }
void valid_input_path_text(const forkfs::String& value) {
    try{valid_path_text(value);}catch(const std::runtime_error& error){throw std::system_error(EINVAL,std::generic_category(),error.what());}
}
void valid_input_component(const forkfs::String& name) {
    if(name.size()>255)throw std::system_error(ENAMETOOLONG,std::generic_category(),"path component exceeds 255 bytes");
    valid_input_path_text(name);
}
void validate_mount_child_name(const forkfs::String& name) {
    need(!name.empty() && name!="." && name!=".." && name.find('/')==name.npos,"invalid mount name");
}
void append_mount_child_name(forkfs::String& path,const forkfs::String& name) {
    if(path!="/")path+='/';
    if(path.size()>4096 || name.size()>4096-path.size())
        throw std::system_error(ENAMETOOLONG,std::generic_category(),"path exceeds 4096 bytes");
    valid_input_component(name);
    path+=name;
}
void valid_stored_entry_name(const forkfs::String& name) {
    need(!name.empty() && name!="." && name!=".." && name.find('/')==forkfs::String::npos,
         "invalid directory name");
    need(name.size()<=255,"invalid directory name");
    valid_path_text(name);
}
void valid_volume_name(const forkfs::String& name) {
    if(name.size()>255)throw std::system_error(ENAMETOOLONG,std::generic_category(),"volume name exceeds 255 bytes");
    if(name.empty() || name=="." || name==".." || name.find('/')!=name.npos)throw std::system_error(EINVAL,std::generic_category(),"invalid volume name");
    try{valid_namespace_text(name);}catch(const std::runtime_error& error){throw std::system_error(EINVAL,std::generic_category(),error.what());}
}
forkfs::String read_volume_name(const NamespaceView& view) {
    if(!view.contains(volume_name_key))return "ForkFS";
    auto bytes=view.get(volume_name_key);forkfs::String name(bytes.begin(),bytes.end());valid_volume_name(name);return name;
}
void valid_xattr_name(const forkfs::String& name) {
    need(!name.empty(),"invalid empty extended attribute name");need(name.size()<=255,"extended attribute name exceeds 255 bytes");valid_namespace_text(name);
}
std::vector<forkfs::String> components(const forkfs::String& path,bool allow_trailing=false) {
    need(!path.empty() && path[0]=='/',"path must be absolute");
    if(path.size()>4096)throw std::system_error(ENAMETOOLONG,std::generic_category(),"path exceeds 4096 bytes");
    std::vector<forkfs::String> result;
    if(path=="/")return result;
    const bool trailing=path.back()=='/';
    need(allow_trailing || !trailing,"trailing slash is unsupported");
    size_t begin=1;
    while(begin<path.size()) {
        auto end=path.find('/',begin);if(end==forkfs::String::npos)end=path.size();
        auto name=path.substr(begin,end-begin);
        if(!name.empty()) {
            valid_input_component(name);
            result.push_back(name);
        }
        if(end==path.size())break;
        begin=end+1;
    }
    // Preserve the final slash's requirement that the resolved object be a
    // directory by forcing physical traversal through a synthetic dot.
    if(trailing && !result.empty())result.push_back(".");
    return result;
}
std::vector<forkfs::String> target_components(const forkfs::String& target,bool input=false) {
    need(!target.empty(),"invalid symlink target length");
    if(target.size()>4096)throw std::system_error(ENAMETOOLONG,std::generic_category(),"symlink target exceeds 4096 bytes");
    if(input)valid_input_path_text(target);else valid_path_text(target);
    std::vector<forkfs::String> result;size_t start=0;
    while(start<target.size()) {
        auto end=target.find('/',start);if(end==forkfs::String::npos)end=target.size();auto name=target.substr(start,end-start);
        if(!name.empty()){
            if(name.size()>255)throw std::system_error(ENAMETOOLONG,std::generic_category(),"symlink component exceeds 255 bytes");
            result.push_back(name);
        }start=end+1;
    }
    // Preserve a target's trailing slash requirement during traversal.
    if(target.back()=='/' && !result.empty())result.push_back(".");return result;
}
forkfs::String read_symlink_target(const NamespaceView& view,const InodeInfo& inode) {
    if(!inode.symlink)throw std::system_error(EINVAL,std::generic_category(),"path is not a symbolic link");
    auto bytes=view.get(content_key(inode.id));
    need(bytes.size()==inode.size,"symlink size mismatch");
    forkfs::String target(bytes.begin(),bytes.end());
    target_components(target);
    return target;
}
struct Parent {forkfs::String id,name,key;};
forkfs::String walk(const NamespaceView& journal,const std::vector<forkfs::String>& names,size_t count,
                 std::vector<forkfs::String>* ancestry=nullptr,bool follow_final=true,Parent* missing=nullptr,
                 bool* followed_symlink=nullptr,Parent* physical_parent=nullptr,bool posix_errors=false,
                 bool allow_missing_target_slash=false,InodeInfo* resolved_inode=nullptr) {
    const bool track_physical=physical_parent!=nullptr;
    std::vector<forkfs::String> stack{root(journal)};std::vector<Parent> incoming;if(track_physical)incoming.emplace_back();
    std::deque<forkfs::String> pending(names.begin(),names.begin()+count);
    if(followed_symlink)*followed_symlink=false;
    unsigned follows=0;size_t expanded=0;forkfs::String id=stack.back();
    // Reuse the decoded inode while it still describes the top of the path stack.
    std::optional<InodeInfo> current;
    while(!pending.empty()) {
        auto name=pending.front();pending.pop_front();id=stack.back();
        if(!current)current=inode(journal,id);
        if(!current->directory) {
            if(posix_errors)throw std::system_error(ENOTDIR,std::generic_category(),"path component is not a directory");
            need(false,"path component is not a directory");
        }
        if(name==".")continue;
        if(name==".."){
            if(stack.size()>1){stack.pop_back();if(track_physical)incoming.pop_back();current.reset();}
            id=stack.back();continue;
        }
        auto key=entry_key(id,name);
        auto entry=journal.get_if_present(key);
        if(!entry) {
            if(missing && pending.empty()) {
                *missing={id,name,key};if(physical_parent)*physical_parent=*missing;if(ancestry)*ancestry=stack;return {};
            }
            if(posix_errors)throw std::system_error(ENOENT,std::generic_category(),"path not found");
            need(false,"path not found");
        }
        auto child=decode_id(*entry);auto n=inode(journal,child);
        if(n.symlink && (follow_final || !pending.empty())) {
            if(followed_symlink)*followed_symlink=true;
            if(++follows>40)throw std::system_error(ELOOP,std::generic_category(),"too many symbolic links");
            auto b=journal.get(content_key(child));need(b.size()==n.size,"symlink size mismatch");
            forkfs::String target(b.begin(),b.end());auto parts=target_components(target);expanded+=target.size();need(expanded<=65536,"symlink expansion limit");
            if(allow_missing_target_slash && pending.empty() && target.back()=='/' && !parts.empty() && parts.back()==".")parts.pop_back();
            if(target[0]=='/'){stack.resize(1);if(track_physical)incoming.resize(1);current.reset();}
            for(auto i=parts.rbegin();i!=parts.rend();++i)pending.push_front(*i);id=stack.back();
        } else {
            if(track_physical)incoming.push_back({id,name,key});
            id=child;stack.push_back(child);current=std::move(n);
        }
    }
    if(ancestry)*ancestry=stack;
    if(track_physical && incoming.size()>1)*physical_parent=incoming.back();
    if(resolved_inode)*resolved_inode=current?std::move(*current):inode(journal,id);
    return id;
}
Parent parent(const NamespaceView& journal,const forkfs::String& path,std::vector<forkfs::String>* ancestry=nullptr,bool allow_trailing=false,bool posix_errors=false) {
    auto names=components(path,allow_trailing);
    if(allow_trailing && path.back()=='/' && !names.empty())names.pop_back();
    need(!names.empty(),"cannot modify filesystem root");
    need(names.back()!="." && names.back()!="..","invalid terminal path component");
    auto id=walk(journal,names,names.size()-1,ancestry,true,nullptr,nullptr,nullptr,posix_errors);
    if(!inode(journal,id).directory) {
        if(posix_errors)throw std::system_error(ENOTDIR,std::generic_category(),"parent is not a directory");
        need(false,"parent is not a directory");
    }
    return {id,names.back(),entry_key(id,names.back())};
}
forkfs::String resolve(const NamespaceView& journal,const forkfs::String& path,bool follow=true,Parent* missing=nullptr,
                    bool* followed_symlink=nullptr,bool posix_errors=false,InodeInfo* resolved_inode=nullptr) {
    auto names=components(path,true);
    return walk(journal,names,names.size(),nullptr,follow,missing,followed_symlink,nullptr,posix_errors,false,resolved_inode);
}
struct PhysicalPath { Parent parent;forkfs::String id;std::vector<forkfs::String> ancestry;bool exists=true; };
PhysicalPath physical_path(const NamespaceView& journal,const forkfs::String& path,bool allow_missing=false) {
    auto names=components(path,true);
    if(path.back()=='/' && !names.empty())names.pop_back(); // discard only components()' synthetic dot
    need(!names.empty() && names.back()!="." && names.back()!="..","cannot modify filesystem root or dot entries");
    PhysicalPath result;
    Parent missing;
    auto id=walk(journal,names,names.size(),&result.ancestry,true,allow_missing?&missing:nullptr,
                 nullptr,&result.parent,true,allow_missing);
    if(id.empty()) {result.exists=false;result.parent=std::move(missing);return result;}
    result.id=std::move(id);
    if(result.ancestry.size()>1)result.ancestry.pop_back();
    else result.parent={};
    need(!result.parent.id.empty(),"cannot modify filesystem root");
    if(!inode(journal,result.id).directory)throw std::system_error(ENOTDIR,std::generic_category(),"trailing slash requires a directory");
    return result;
}
InodeInfo created(InodeInfo n){n.accessed_ns=n.modified_ns;n.birth_ns=n.changed_ns;return n;}
void touch(InodeInfo& n) {n.modified_ns=n.changed_ns=now();}
void link_capacity(uint64_t count) {if(count>=maximum_link_count)throw std::system_error(EMLINK,std::generic_category(),"filesystem link count limit reached");}
}
// Type 1 remains the original inline regular file. Type 4 stores sparse 64 KiB
// chunks as ordinary CoW namespace leaves, so revision retention and GC follow
// the same immutable object graph as directory metadata. No payload heuristics.
class FileContent {
    using Changes=Namespace::Changes;
    static constexpr uint64_t chunk_size=file_chunk_bytes;
    InodeInfo& n_;
    std::function<bool(const forkfs::String&)> contains_;
    std::function<Bytes(const forkfs::String&)> get_;
    std::function<std::vector<forkfs::String>(const forkfs::String&)> keys_;
    forkfs::String inline_,chunks_;
    Changes* changes_;
    const NamespaceView* view_=nullptr;
    bool contains(const forkfs::String& key) const {
        if(changes_){auto it=changes_->find(key);if(it!=changes_->end())return bool(it->second);}
        if(changes_)for(const auto& [lower,upper]:changes_->erased)if(lower<=key && key<upper)return false;
        return contains_(key);
    }
    Bytes get(const forkfs::String& key) const {
        if(changes_){auto it=changes_->find(key);if(it!=changes_->end()){need(bool(it->second),"missing file content");return *it->second;}}
        if(changes_)for(const auto& [lower,upper]:changes_->erased)need(key<lower || key>=upper,"missing file content");
        return get_(key);
    }
    std::optional<Bytes> read_chunk(const forkfs::String& key) const {
        if(changes_){
            auto it=changes_->find(key);
            if(it!=changes_->end())return it->second;
            for(const auto& [lower,upper]:changes_->erased)
                if(lower<=key && key<upper)return std::nullopt;
        }
        if(view_)return view_->get_if_present(key);
        if(!contains_(key))return std::nullopt;
        return get_(key);
    }
    forkfs::String chunk_key(uint64_t index) const {
        return chunks_+chunk_suffix(index);
    }
    void put_chunk(const forkfs::String& key,Bytes data) {
        while(!data.empty() && data.back()==0)data.pop_back();
        (*changes_)[key]=data.empty()?std::optional<Bytes>{}:std::move(data);
    }
    void promote() {
        if(n_.chunked)return;
        auto data=get(inline_);need(data.size()==n_.size,"inode size mismatch");
        for(size_t at=0;at<data.size();at+=chunk_size)
            put_chunk(chunk_key(at/chunk_size),Bytes(data.begin()+at,data.begin()+std::min<uint64_t>(data.size(),at+chunk_size)));
        (*changes_)[inline_]=std::nullopt;n_.chunked=true;
    }
public:
    FileContent(InodeInfo& n,const NamespaceView& view,Changes* changes=nullptr)
        :n_(n),contains_([&view](const auto& k){return view.contains(k);}),get_([&view](const auto& k){return view.get(k);}),
         keys_([&view](const auto& k){return view.keys(k);}),inline_(content_key(n.id)),chunks_(prefix+"chunk/"+n.id+"/"),changes_(changes),view_(&view) {}
    FileContent(InodeInfo& n,const Journal& journal,const forkfs::String& pre,Changes* changes=nullptr)
        :n_(n),contains_([&journal](const auto& k){return journal.contains(k);}),get_([&journal](const auto& k){return journal.get(k);}),
         keys_([&journal](const auto& k){return journal.keys(k);}),inline_(pre+"content"),chunks_(pre+"chunk/"),changes_(changes) {}
    uint64_t size() const {return n_.size;}
    uint64_t allocated_bytes(AllocationCache& cache) const {
        if(!n_.chunked)return ((n_.size+511)/512)*512;
        if(view_)return view_->allocated_bytes(chunks_,cache);
        uint64_t result=0;for(const auto& key:keys_(chunks_)){auto length=get(key).size();result+=((length+511)/512)*512;}
        return result;
    }
    uint64_t seek_region(uint64_t offset,bool data) const {
        need(!n_.directory && !n_.symlink,"invalid seek region inode type");
        need(offset<=INT64_MAX,"invalid seek region offset");
        if(offset>=n_.size)throw std::system_error(ENXIO,std::generic_category(),"no file region at or after offset");
        if(!n_.chunked)return data?offset:n_.size;
        auto index=offset/chunk_size;auto key=chunk_key(index);bool present=contains(key);
        if(present==data)return offset;
        // Seek over metadata leaves, never over hole bytes or payload objects.
        auto page=[&](const forkfs::String& after,size_t limit){
            if(view_)return view_->page(chunks_,after,limit);
            auto keys=keys_(chunks_);auto begin=std::upper_bound(keys.begin(),keys.end(),after);
            auto end=begin+std::min<size_t>(limit,keys.end()-begin);return std::vector<forkfs::String>(begin,end);
        };
        if(data){auto keys=page(key,1);if(!keys.empty()){
                uint64_t next;need(parse_chunk_suffix(std::string_view(keys[0]).substr(chunks_.size()),next),"invalid file chunk index");
                if(next*chunk_size<n_.size)return next*chunk_size;
            }
            throw std::system_error(ENXIO,std::generic_category(),"no data region at or after offset");
        }
        uint64_t next=index+1;
        while(next*chunk_size<n_.size){
            auto keys=page(key,128);if(keys.empty())return next*chunk_size;
            for(const auto& candidate:keys){uint64_t found;
                need(parse_chunk_suffix(std::string_view(candidate).substr(chunks_.size()),found),"invalid file chunk index");
                if(found!=next)return next*chunk_size;
                ++next;key=candidate;if(next*chunk_size>=n_.size)return n_.size;
            }
        }
        return n_.size;
    }
    Bytes read(uint64_t offset,uint64_t count) const {
        if(offset>=n_.size || count==0)return {};
        auto length=std::min(count,n_.size-offset);
        need(length<=Namespace::maximum_io_size,"file I/O exceeds 256 KiB");
        if(!n_.chunked){
            auto data=get(inline_);
            need(data.size()==n_.size,"inode size mismatch");
            if(offset==0 && length==data.size())return data;
            return Bytes(data.begin()+offset,data.begin()+offset+length);
        }
        Bytes result(length,0);
        for(uint64_t at=offset;at<offset+length;) {
            auto index=at/chunk_size,start=at%chunk_size,part=std::min(chunk_size-start,offset+length-at);
            if(auto data=read_chunk(chunk_key(index))){
                need(!data->empty() && data->size()<=chunk_size,"invalid file chunk");
                if(start<data->size())
                    std::copy_n(data->begin()+start,std::min<uint64_t>(part,data->size()-start),result.begin()+at-offset);
            }
            at+=part;
        }
        return result;
    }
    bool write(uint64_t offset,const Bytes& value,bool writeback=false) {
        need(value.size()<=Namespace::maximum_io_size,"file I/O exceeds 256 KiB");
        if(value.empty())return false;
        if((n_.flags&file_flag_append) && offset!=n_.size) {
            // Cached FSKit writes can include the preexisting partial page.
            // Verify all overlap before staging anything; never accept a gap
            // or a changed old byte, including on orphan/retained trees.
            bool identical=false;
            if(writeback && offset<n_.size){auto overlap=std::min<uint64_t>(value.size(),n_.size-offset);
                auto old=read(offset,overlap);identical=std::equal(old.begin(),old.end(),value.begin());}
            if(!identical)throw std::system_error(EPERM,std::generic_category(),"append-only write must preserve existing data");
            if(value.size()<=n_.size-offset)return false;
        }
        if(offset>Namespace::maximum_file_size || value.size()>Namespace::maximum_file_size-offset)throw std::system_error(EFBIG,std::generic_category(),"file exceeds 1 TiB");
        auto end=offset+value.size();
        if(!n_.chunked && end<=Namespace::maximum_io_size) {
            auto data=get(inline_);need(data.size()==n_.size,"inode size mismatch");if(end>data.size())data.resize(end,0);
            std::copy(value.begin(),value.end(),data.begin()+offset);(*changes_)[inline_]=std::move(data);
        } else {
            promote();
            for(uint64_t at=offset;at<end;) {
                auto index=at/chunk_size,start=at%chunk_size,part=std::min(chunk_size-start,end-at);auto key=chunk_key(index);
                auto data=read_chunk(key).value_or(Bytes{});
                need(data.size()<=chunk_size,"invalid file chunk");
                if(data.size()<start+part)data.resize(start+part,0);
                std::copy_n(value.begin()+at-offset,part,data.begin()+start);put_chunk(key,std::move(data));at+=part;
            }
        }
        n_.size=std::max(n_.size,end);return true;
    }
    bool resize(uint64_t size) {
        non_append_inode(n_);need(size<=Namespace::maximum_file_size,"file exceeds 1 TiB");if(size==n_.size)return false;
        if(!n_.chunked && size<=Namespace::maximum_io_size){auto data=get(inline_);need(data.size()==n_.size,"inode size mismatch");data.resize(size,0);(*changes_)[inline_]=std::move(data);}
        else {
            promote();
            if(size<n_.size) {
                if(chunks_.starts_with(prefix)) {
                    auto first=(size+chunk_size-1)/chunk_size;
                    if(first<maximum_file_bytes/chunk_size)changes_->erase_range(chunk_key(first),prefix_end(chunks_));
                } else for(const auto& key:keys_(chunks_)) {
                    uint64_t index;need(parse_chunk_suffix(std::string_view(key).substr(chunks_.size()),index),"invalid file chunk key");
                    if(index*chunk_size>=size)(*changes_)[key]=std::nullopt;
                }
                if(size%chunk_size){auto index=size/chunk_size;auto key=chunk_key(index);
                    if(contains(key)){auto data=get(key);if(data.size()>size%chunk_size){data.resize(size%chunk_size);put_chunk(key,std::move(data));}}}
            }
        }
        n_.size=size;return true;
    }
    bool punch(uint64_t offset,uint64_t length) {
        non_append_inode(n_);
        need(offset<=INT64_MAX && length<=INT64_MAX,"invalid hole punch range");
        if(length==0 || offset>=n_.size)return false;
        const uint64_t end=offset+std::min<uint64_t>(length,n_.size-offset);
        if(!n_.chunked) {
            auto data=get(inline_);need(data.size()==n_.size,"inode size mismatch");
            std::fill(data.begin()+offset,data.begin()+end,0);(*changes_)[inline_]=std::move(data);return true;
        }
        const uint64_t first_full=(offset+chunk_size-1)/chunk_size;
        const uint64_t end_full=end/chunk_size;
        if(first_full<end_full) {
            if(chunks_.starts_with(prefix))changes_->erase_range(chunk_key(first_full),end_full>=maximum_file_bytes/chunk_size?prefix_end(chunks_):chunk_key(end_full));
            else for(const auto& key:keys_(chunks_)) {
                uint64_t index;need(parse_chunk_suffix(std::string_view(key).substr(chunks_.size()),index),"invalid file chunk key");
                if(index>=first_full && index<end_full)(*changes_)[key]=std::nullopt;
            }
        }
        auto punch_edge=[&](uint64_t index,uint64_t begin,uint64_t finish) {
            if(begin>=finish)return;
            auto key=chunk_key(index);if(!contains(key))return;
            auto data=get(key);need(!data.empty() && data.size()<=chunk_size,"invalid file chunk");
            const auto chunk_begin=index*chunk_size;
            auto lo=std::max(begin,chunk_begin)-chunk_begin,hi=std::min(finish,chunk_begin+chunk_size)-chunk_begin;
            if(lo<data.size())std::fill(data.begin()+lo,data.begin()+std::min<uint64_t>(hi,data.size()),0);
            put_chunk(key,std::move(data));
        };
        const auto first_index=offset/chunk_size,last_index=(end-1)/chunk_size;
        if(first_index==last_index) {
            if(!(first_index>=first_full && first_index<end_full))punch_edge(first_index,offset,end);
        } else {
            if(offset%chunk_size)punch_edge(first_index,offset,std::min<uint64_t>(end,(first_index+1)*chunk_size));
            if(end%chunk_size)punch_edge(last_index,last_index*chunk_size,end);
        }
        return true;
    }
    std::vector<forkfs::String> records() const {return n_.chunked?keys_(chunks_):std::vector<forkfs::String>{inline_};}
    void verify() const {
        need(n_.size<=Namespace::maximum_file_size,"invalid file size");
        if(!n_.chunked){need(get(inline_).size()==n_.size && n_.size<=Namespace::maximum_io_size,"inode content size mismatch");return;}
        need(!contains(inline_),"chunked inode also has inline content");
        for(const auto& key:keys_(chunks_)) {
            uint64_t index;need(parse_chunk_suffix(std::string_view(key).substr(chunks_.size()),index),"invalid file chunk key");
            need(index*chunk_size<n_.size,"file chunk beyond EOF");
            if(view_ && view_->is_remote_backed_deferred(key)) {
                auto sz=view_->value_size(key);
                need(sz>0 && sz<=std::min<uint64_t>(chunk_size,n_.size-index*chunk_size),"invalid deferred remote chunk size");
                continue;
            }
            auto data=get(key);need(!data.empty() && data.size()<=std::min<uint64_t>(chunk_size,n_.size-index*chunk_size) && data.back()!=0,"invalid file chunk");
        }
    }
};

namespace {
class Xattrs {
    using Changes=std::map<forkfs::String,std::optional<Bytes>>;
    std::function<bool(const forkfs::String&)> contains_;
    std::function<Bytes(const forkfs::String&)> get_;
    std::function<uint64_t(const forkfs::String&)> size_;
    std::function<std::vector<forkfs::String>(const forkfs::String&)> keys_;
    const NamespaceView* view_=nullptr;
    forkfs::String prefix_;
    Changes* changes_;
public:
    Xattrs(const NamespaceView& view,const forkfs::String& id,Changes* changes=nullptr)
        :contains_([&view](const auto& key){return view.contains(key);}),get_([&view](const auto& key){return view.get(key);}),size_([&view](const auto& key){return view.value_size(key);}),
         keys_([&view](const auto& key){return view.keys(key);}),view_(&view),prefix_(xattr_prefix(id)),changes_(changes) {}
    Xattrs(const Journal& journal,const forkfs::String& orphan,Changes* changes=nullptr)
        :contains_([&journal](const auto& key){return journal.contains(key);}),get_([&journal](const auto& key){return journal.get(key);}),size_([&journal](const auto& key){return journal.object_size(journal.root_object(key));}),
         keys_([&journal](const auto& key){return journal.keys(key);}),prefix_(orphan+"xattr/"),changes_(changes) {}
    std::vector<forkfs::String> records() const {return keys_(prefix_);}
    Bytes get(const forkfs::String& name) const {
        valid_xattr_name(name);auto key=prefix_+name;if(!contains_(key))missing_xattr();auto value=get_(key);
        need(value.size()<=maximum_xattr_bytes,"extended attribute exceeds 262143 bytes");return value;
    }
    std::vector<forkfs::String> names() const {
        std::vector<forkfs::String> result;
        uint64_t total=0;
        auto reserve=[&](size_t count) {
            need(count<=Namespace::maximum_xattr_count,"extended attribute count limit reached");
            result.reserve(count);
        };
        auto add=[&](const forkfs::String& key,uint64_t size) {
            auto name=key.substr(prefix_.size());
            valid_xattr_name(name);
            need(size<=Namespace::maximum_xattr_storage_bytes-total,"extended attribute storage limit reached");
            total+=size;
            result.push_back(std::move(name));
        };
        if(view_) {
            const auto entries=view_->page_references(prefix_,{},Namespace::maximum_xattr_count+1);
            reserve(entries.size());
            for(const auto& [key,id]:entries)add(key,view_->object_size(id));
        } else {
            const auto keys=records();
            reserve(keys.size());
            for(const auto& key:keys)add(key,size_(key));
        }
        return result;
    }
    bool edit(const forkfs::String& name,const std::optional<Bytes>& value,Namespace::XattrPolicy policy) {
        valid_xattr_name(name);need(policy==Namespace::XattrPolicy::Upsert || policy==Namespace::XattrPolicy::Create || policy==Namespace::XattrPolicy::Replace,"invalid extended attribute policy");
        auto key=prefix_+name;
        const bool exists=contains_(key);
        if(!value) {
            if(!exists)missing_xattr();
            const auto count=records().size();
            (*changes_)[key]=std::nullopt;
            return count>1;
        }
        need(value->size()<=maximum_xattr_bytes,"extended attribute exceeds 262143 bytes");
        if(policy==Namespace::XattrPolicy::Create && exists)existing_xattr();
        if(policy==Namespace::XattrPolicy::Replace && !exists)missing_xattr();
        uint64_t total=value->size();
        auto add_size=[&](uint64_t length) {
            need(length<=Namespace::maximum_xattr_storage_bytes-total,"extended attribute storage limit reached");
            total+=length;
        };
        auto check_count=[&](size_t count) {
            need(exists || count<Namespace::maximum_xattr_count,"extended attribute count limit reached");
        };
        const auto entries=view_?view_->page_references(prefix_,{},Namespace::maximum_xattr_count+1)
            :std::vector<std::pair<forkfs::String,NamespaceView::ObjectId>>{};
        if(view_ && entries.size()<=Namespace::maximum_xattr_count) {
            check_count(entries.size());
            for(const auto& [other,id]:entries)if(other!=key)add_size(view_->object_size(id));
        } else {
            // Check the full range when replacing an entry in an over-limit namespace.
            const auto keys=records();
            check_count(keys.size());
            for(const auto& other:keys)if(other!=key)add_size(size_(other));
        }
        (*changes_)[key]=value;
        return true;
    }
    void verify(bool flag) const {auto values=names();need(flag==!values.empty(),"invalid extended attribute inode flag");for(const auto& name:values)(void)get(name);}
};
}
Namespace::XattrPolicy Namespace::xattr_policy(const forkfs::String& value) {
    if(value=="upsert")return XattrPolicy::Upsert;if(value=="create")return XattrPolicy::Create;if(value=="replace")return XattrPolicy::Replace;
    throw std::runtime_error("invalid extended attribute policy");
}
std::pair<InodeInfo,bool> Namespace::xattr_inode(const NamespaceView& view,const forkfs::String& target,XattrTarget kind) const {
    if(kind!=XattrTarget::Handle) {
        InodeInfo n{};
        if(kind==XattrTarget::Inode) {
            need(valid_id(target),"invalid inode identity");
            path_for_inode_locked(view,target,&n);
        } else {
            resolve(view,target,false,nullptr,nullptr,true,&n);
        }
        return {std::move(n),true};
    }
    const auto& info=find_handle(target);bool linked=view.contains(inode_key(info.inode));
    return {linked?inode(view,info.inode):decode_inode(container_.journal_->get(orphan_prefix(view_,info.inode)+"inode"),info.inode,true),linked};
}
Bytes Namespace::read_xattr(const forkfs::String& target,const forkfs::String& name,XattrTarget kind) const {
    std::lock_guard lock(container_.mutex_);auto view=read_view_locked();auto [n,linked]=xattr_inode(view,target,kind);
    if(!linked)if(auto retained=retained_orphan(*container_.journal_,orphan_prefix(view_,n.id)))return Xattrs(*retained,n.id).get(name);
    return linked?Xattrs(view,n.id).get(name):Xattrs(*container_.journal_,orphan_prefix(view_,n.id)).get(name);
}
std::vector<forkfs::String> Namespace::read_xattr_names(const forkfs::String& target,XattrTarget kind) const {
    std::lock_guard lock(container_.mutex_);auto view=read_view_locked();auto [n,linked]=xattr_inode(view,target,kind);
    if(!linked)if(auto retained=retained_orphan(*container_.journal_,orphan_prefix(view_,n.id)))return Xattrs(*retained,n.id).names();
    return linked?Xattrs(view,n.id).names():Xattrs(*container_.journal_,orphan_prefix(view_,n.id)).names();
}
void Namespace::edit_xattr(const forkfs::String& target,const forkfs::String& name,const std::optional<Bytes>& value,
                           XattrPolicy policy,XattrTarget kind,InodeInfo* attributes) {
    need(!revision_,"revision view is read-only");
    auto edit=[&](InodeInfo& n,Xattrs attrs) {
        n.xattrs=attrs.edit(name,value,policy);
        n.changed_ns=now();
    };
    if(kind!=XattrTarget::Handle) {
        InodeInfo result{};
        update([&](const NamespaceView& view,Changes& changes) {
            auto n=xattr_inode(view,target,kind).first;
            mutable_inode(n);
            edit(n,Xattrs(view,n.id,&changes));
            changes[inode_key(n.id)]=encode(n);
            if(attributes) {
                // An xattr edit leaves the file's data allocation unchanged.
                allocation_info(n,view);
                result=std::move(n);
            }
        });
        if(attributes)*attributes=std::move(result);
        return;
    }
    std::lock_guard lock(container_.mutex_);NamespaceView view(*container_.journal_,view_,revision_);Changes changes;
    auto [n,linked]=xattr_inode(view,target,kind);
    mutable_inode(n);
    if(linked) {
        edit(n,Xattrs(view,n.id,&changes));
        changes[inode_key(n.id)]=encode(n);
    } else {
        auto pre=orphan_prefix(view_,n.id);
        if(auto retained=retained_orphan(*container_.journal_,pre)) {
            edit(n,Xattrs(*retained,n.id,&changes));
            commit_orphan_changes(*retained,pre,n,changes);
            return;
        }
        edit(n,Xattrs(*container_.journal_,pre,&changes));
        changes[pre+"inode"]=encode(n);
    }
    commit_changes(view,changes);
}

void Namespace::update(const std::function<void(const NamespaceView&,Changes&)>& operation) {
    need(!revision_,"revision view is read-only");
    bool offline_compacted=false;
    for(;;) {
    std::unique_lock lock(container_.mutex_);auto& journal=*container_.journal_;
    NamespaceView view(journal,view_,revision_);
    Changes changes;operation(view,changes);if(changes.empty())return;
    bool background=container_.compaction_running_ && !container_.compaction_stop_;
    if(!background && !offline_compacted && view.run_count()>=NamespaceView::soft_run_limit) {
        lock.unlock();compact();offline_compacted=true;continue; // Offline CLI fallback; no merge under the write lock.
    }
    if(background && view.run_count()>=NamespaceView::hard_run_limit) {
        container_.schedule_compaction_locked(view_);
        auto before=journal.root_object(history+"world/"+view_);
        auto failures=container_.compaction_world_failures_[view_];
        bool progress=container_.compaction_cv_.wait_for(lock,std::chrono::seconds(10),[&] {
            return container_.compaction_stop_ || container_.compaction_world_failures_[view_]!=failures ||
                journal.root_object(history+"world/"+view_)!=before;
        });
        need(progress,"compaction backpressure timeout");
        need(container_.compaction_world_failures_[view_]==failures,"background compaction failed; inspect service status");
        continue;
    }
    need(view.run_count()<NamespaceView::hard_run_limit,"namespace run capacity exhausted");
    commit_changes(view,changes);
    if(background) {
        NamespaceView updated(journal,view_,false,false);
        if(updated.run_count()>=NamespaceView::soft_run_limit)container_.schedule_compaction_locked(view_);
    }
    container_.compaction_cv_.notify_all();return;
    }
}

void Namespace::commit_changes(const NamespaceView& view,Changes& changes) {
    if(changes.empty())return;auto prepare_start=std::chrono::steady_clock::now();
    auto& journal=*container_.journal_;
    std::vector<Mutation> batch;
    std::vector<Mutation> staged_objects;
    // Initialization alone retains compatibility with the original flat format.
    if(view.legacy() && !view.contains(root_key)) {
        need(changes.references.empty(),"cannot publish object references during filesystem initialization");
        for(auto& [key,value]:changes)batch.push_back({key,std::move(value)});
    } else {
        NamespaceView::Changes delta;std::map<forkfs::String,Bytes> new_objects;
        // Apply references first; explicit byte mutations and deletions override them.
        for(const auto& [key,id]:changes.references)delta[key]=id;
        const auto allocated=prefix+"allocated/";
        for(auto& [key,value]:changes) {
            if(key.starts_with(history+"orphan/")){
                if(!value && !journal.contains(key))continue;
                if(value){auto id=Journal::object_id(*value);if(journal.contains(history+"object/"+hex_id(id))){batch.push_back({key,std::nullopt,id});continue;}}
                batch.push_back({key,std::move(value)});continue;}
            if(value) {
                auto id=Journal::object_id(*value);delta[key]=id;
                auto object_key=history+"object/"+hex_id(id);
                if(!journal.contains(object_key))new_objects.try_emplace(std::move(object_key),std::move(*value));
                if(key.starts_with(allocated))new_objects.emplace(history+"allocated/"+key.substr(allocated.size()),Bytes{});
            } else delta[key]=std::nullopt;
        }
        if(!delta.empty() || !changes.erased.empty()) {
            auto plan=view.plan(delta,false,changes.erased,container_.tree_height_cache_.get());
            for(auto& payload:plan.objects) {
                auto id=Journal::object_id(payload);auto key=history+"object/"+hex_id(id);
                if(!journal.contains(key))new_objects.emplace(key,std::move(payload));
            }
            for(auto& [key,value]:new_objects) {
                if(key.starts_with(history+"object/"))staged_objects.push_back({key,std::move(value)});
                else batch.push_back({key,std::move(value)});
            }
            batch.push_back({history+"world/"+view_,std::move(plan.manifest)});
        }
    }
    container_.metadata_prepare_ns_+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-prepare_start).count();
    const size_t max_mutations=journal.is_leveldb()?4096:64;
    const size_t max_value_bytes=journal.is_leveldb()?16*1024*1024:1024*1024;
    auto value_bytes=[](const std::vector<Mutation>& mutations) {
        size_t total=0;
        for(const auto& mutation:mutations)if(mutation.value) {
            need(mutation.value->size()<=SIZE_MAX-total,"transaction value size overflow");
            total+=mutation.value->size();
        }
        return total;
    };
    // Validate the eventual publication batch before writing any staged
    // immutable objects. It contains every mutable root and the new world head.
    need(!batch.empty() && batch.size()<=max_mutations,"namespace publication exceeds transaction mutation limit");
    need(value_bytes(batch)<=max_value_bytes,"namespace publication exceeds transaction value limit");
    bool oversized=batch.size()+staged_objects.size()>max_mutations ||
        value_bytes(batch)+value_bytes(staged_objects)>max_value_bytes;
    if(!oversized) {
        batch.insert(batch.end(),std::make_move_iterator(staged_objects.begin()),std::make_move_iterator(staged_objects.end()));
        journal.transact(journal.sequence(),batch);return;
    }
    // Only content-addressed immutable objects may be committed early. Their
    // roots are not reachable from a world until the final atomic publication.
    for(size_t at=0;at<staged_objects.size();) {
        std::vector<Mutation> stage;size_t bytes=0;
        while(at<staged_objects.size() && stage.size()<max_mutations) {
            const auto size=staged_objects[at].value?staged_objects[at].value->size():0;
            if(!stage.empty() && size>max_value_bytes-bytes)break;
            need(size<=max_value_bytes,"immutable object exceeds staging transaction limit");
            bytes+=size;stage.push_back(std::move(staged_objects[at++]));
        }
        journal.transact(journal.sequence(),stage);
    }
    journal.transact(journal.sequence(),batch);
}

void Namespace::commit_orphan_changes(const NamespaceView& retained,const forkfs::String& pre,const InodeInfo& n,Changes& changes) {
    auto& journal=*container_.journal_;std::vector<Mutation> batch;
    if(!changes.empty()) {
        NamespaceView::Changes delta;std::map<forkfs::String,Bytes> objects;
        for(auto& [key,value]:changes) {
            if(value){auto id=Journal::object_id(*value);delta[key]=id;
                auto name=history+"object/"+hex_id(id);if(!journal.contains(name))objects.try_emplace(std::move(name),std::move(*value));}
            else delta[key]=std::nullopt;
        }
        auto plan=retained.plan(delta,false,changes.erased,container_.tree_height_cache_.get());
        for(auto& value:plan.objects){auto name=history+"object/"+hex_id(Journal::object_id(value));if(!journal.contains(name))objects.emplace(name,std::move(value));}
        for(auto& [key,value]:objects)batch.push_back({key,std::move(value)});
        batch.push_back({pre+"tree",std::move(plan.manifest)});
    }
    batch.push_back({pre+"inode",encode(n)});journal.transact(journal.sequence(),batch);
}

forkfs::String Namespace::diff(const forkfs::String& before,const forkfs::String& after,const forkfs::String& after_path,size_t limit) const {
    need(limit>=1 && limit<=64,"invalid diff page limit; expected 1..64");
    if(!after_path.empty())components(after_path);
    valid_view_name(before);valid_view_name(after);
    std::lock_guard lock(container_.mutex_);const auto& journal=*container_.journal_;
    auto before_manifest=revision_manifest(journal,before),after_manifest=revision_manifest(journal,after);
    NamespaceView left(journal,before_manifest),right(journal,after_manifest);
    auto quote=[](const forkfs::String& value){forkfs::String result="\"";static constexpr char hex[]="0123456789abcdef";for(unsigned char c:value){if(c=='"' || c=='\\')result+='\\';if(c<0x20){result+="\\u00";result+=hex[c>>4];result+=hex[c&15];}else result+=static_cast<char>(c);}return result+'"';};
    auto type=[&](const std::optional<InodeInfo>& n){return n?quote(n->directory?"directory":n->fifo?"fifo":n->socket?"socket":n->symlink?"symlink":"file"):forkfs::String("null");};
    auto identity=[&](const std::optional<InodeInfo>& n){return n?quote(n->id):forkfs::String("null");};
    auto same_metadata=[](const InodeInfo& a,const InodeInfo& b){return a.id==b.id && a.directory==b.directory && a.symlink==b.symlink && a.fifo==b.fifo && a.socket==b.socket &&
        a.mode==b.mode && a.flags==b.flags && a.links==b.links && a.size==b.size && a.modified_ns==b.modified_ns && a.changed_ns==b.changed_ns && a.accessed_ns==b.accessed_ns && a.birth_ns==b.birth_ns;};
    auto attribute_ids=[](const NamespaceView& view,const std::optional<InodeInfo>& n){
        std::map<forkfs::String,ObjectId> result;if(n){auto pre=xattr_prefix(n->id);for(const auto& key:view.keys(pre))result.emplace(key.substr(pre.size()),*view.reference(key));}return result;
    };
    auto same_content=[&](InodeInfo& a,InodeInfo& b){
        if(a.directory || b.directory || a.fifo || b.fifo || a.socket || b.socket)return a.directory==b.directory && a.fifo==b.fifo && a.socket==b.socket;
        if(a.symlink!=b.symlink || a.size!=b.size)return false;
        need(a.size<=maximum_file_size,"invalid file size");
        // Equal object IDs prove byte equality, independently of inode metadata.
        if(!a.chunked && !b.chunked){auto a_ref=left.reference(content_key(a.id)),b_ref=right.reference(content_key(b.id));
            need(a_ref.has_value() && b_ref.has_value(),"inode content missing");if(a_ref==b_ref)return true;}
        FileContent a_data(a,left),b_data(b,right);
        if(a.chunked && b.chunked) {
            // Holes have no records. Compare only the union of allocated chunk
            // positions, so a 1 TiB sparse file does not require 16M lookups.
            std::map<uint64_t,std::pair<std::optional<ObjectId>,std::optional<ObjectId>>> chunks;
            auto collect=[&](const NamespaceView& view,const InodeInfo& n,bool old){auto pre=prefix+"chunk/"+n.id+"/";
                for(const auto& key:view.keys(pre)){uint64_t index;need(parse_chunk_suffix(std::string_view(key).substr(pre.size()),index),"invalid file chunk key");
                    need(index*file_chunk_bytes<n.size,"file chunk beyond EOF");auto& refs=chunks[index];(old?refs.first:refs.second)=view.reference(key);}};
            collect(left,a,true);collect(right,b,false);
            for(const auto& [index,refs]:chunks)if(refs.first!=refs.second && a_data.read(index*file_chunk_bytes,file_chunk_bytes)!=b_data.read(index*file_chunk_bytes,file_chunk_bytes))return false;
            return true;
        }
        for(uint64_t offset=0;offset<a.size;offset+=file_chunk_bytes) {
            // Inline and chunked representations (or distinct chunk objects)
            // are compared as bounded logical byte ranges, including zero holes.
            if(a_data.read(offset,file_chunk_bytes)!=b_data.read(offset,file_chunk_bytes))return false;
        }
        return true;
    };
    std::vector<forkfs::String> changes;forkfs::String last;bool eof=true;
    if(before_manifest!=after_manifest) {
        using Pair=std::pair<forkfs::String,forkfs::String>;
        std::map<forkfs::String,Pair> pending{{"/",{root(left),root(right)}}};std::set<forkfs::String> left_dirs,right_dirs;
        while(!pending.empty()) {
            auto entry=pending.extract(pending.begin());auto path=std::move(entry.key());auto [a_id,b_id]=std::move(entry.mapped());
            std::optional<InodeInfo> a=a_id.empty()?std::nullopt:std::optional(inode(left,a_id));
            std::optional<InodeInfo> b=b_id.empty()?std::nullopt:std::optional(inode(right,b_id));
            if(path>after_path){bool attrs_changed=attribute_ids(left,a)!=attribute_ids(right,b);bool metadata=attrs_changed || !a || !b || !same_metadata(*a,*b);
                bool content=!a? !b->directory:!b? !a->directory:!same_content(*a,*b);
                if(metadata || content) {
                    if(changes.size()==limit){eof=false;break;}
                    changes.push_back("{\"path\":"+quote(path)+",\"change\":"+quote(!a?"added":!b?"removed":"modified")+
                        ",\"before_inode\":"+identity(a)+",\"after_inode\":"+identity(b)+
                        ",\"before_type\":"+type(a)+",\"after_type\":"+type(b)+
                        ",\"xattrs_changed\":"+(attrs_changed?"true":"false")+",\"metadata_changed\":"+(metadata?"true":"false")+",\"content_changed\":"+(content?"true":"false")+"}");last=path;
                }
            }
            auto children=[&](const NamespaceView& view,const std::optional<InodeInfo>& n,std::set<forkfs::String>& visited,bool old){
                if(!n || !n->directory)return;
                need(visited.insert(n->id).second,"directory cycle or hardlink");auto pre=directory_prefix(n->id);
                for(const auto& key:view.keys(pre)) {
                    auto name=key.substr(pre.size());valid_stored_entry_name(name);
                    auto child_path=path=="/"?path+name:path+"/"+name;need(child_path.size()<=4096,"path exceeds mount protocol limit");
                    auto& pair=pending[child_path];(old?pair.first:pair.second)=decode_id(view.get(key));
                }
            };
            children(left,a,left_dirs,true);children(right,b,right_dirs,false);
        }
    }
    forkfs::String result="{\"before_revision_id\":"+quote(hex_id(journal.root_object(history+"revision/"+before)))+
        ",\"after_revision_id\":"+quote(hex_id(journal.root_object(history+"revision/"+after)))+",\"volume_name_changed\":"+(read_volume_name(left)!=read_volume_name(right)?"true":"false")+
        ",\"before_volume_name\":"+quote(read_volume_name(left))+",\"after_volume_name\":"+quote(read_volume_name(right))+",\"changes\":[";
    for(size_t i=0;i<changes.size();++i){if(i)result+=',';result+=changes[i];}
    return result+"],\"next_after\":"+quote(eof?"":last)+",\"eof\":"+(eof?"true":"false")+"}\n";
}

forkfs::String Namespace::revision_history(const forkfs::String& tip,const forkfs::String& after_id,size_t limit) const {
    valid_view_name(tip);need(limit>=1 && limit<=64,"invalid history page limit; expected 1..64");
    need(after_id.empty() || (after_id.size()==64 && std::all_of(after_id.begin(),after_id.end(),[](char c){
        return (c>='0' && c<='9') || (c>='a' && c<='f');})),"invalid history cursor");
    std::lock_guard lock(container_.mutex_);const auto& journal=*container_.journal_;
    auto tip_id=journal.root_object(history+"revision/"+tip),current=tip_id;
    std::set<ObjectId> visited;
    bool found=after_id.empty(),eof=true;std::vector<forkfs::String> entries;forkfs::String last;
    while(current!=ObjectId{}) {
        need(visited.insert(current).second,"invalid revision ancestry cycle");
        auto descriptor=journal.get_object(current);
        need(descriptor.size()==80 && !memcmp(descriptor.data(),"FFREV001",8),"invalid revision record");
        ObjectId manifest{},parent{};std::copy_n(descriptor.data()+8,32,manifest.begin());std::copy_n(descriptor.data()+40,32,parent.begin());
        auto sequence=load(descriptor.data()+72,8);
        need(manifest!=ObjectId{},"invalid revision manifest");
        auto id=hex_id(current);
        if(!found){if(id==after_id)found=true;current=parent;continue;}
        if(entries.size()==limit){eof=false;break;}
        entries.push_back("{\"revision_id\":\""+id+"\",\"parent_revision_id\":"+(parent==ObjectId{}?"null":"\""+hex_id(parent)+"\"")+
            ",\"manifest_id\":\""+hex_id(manifest)+"\",\"captured_sequence\":"+forkfs::to_string(sequence)+"}");
        last=id;current=parent;
    }
    need(found,"invalid history cursor; revision is not in tip ancestry");
    forkfs::String result="{\"tip_revision_id\":\""+hex_id(tip_id)+"\",\"entries\":[";
    for(size_t i=0;i<entries.size();++i){if(i)result+=',';result+=entries[i];}
    return result+"],\"next_after\":\""+(eof?"":last)+"\",\"eof\":"+(eof?"true":"false")+"}\n";
}

ObjectId Namespace::prepare_snapshot_locked(const NamespaceView& view,const forkfs::String& name,std::vector<Mutation>& batch) {
    auto& j=*container_.journal_;
    need(!j.contains(history+"revision/"+name),"revision name already exists");
    root(view);
    ObjectId manifest_id{};
    if(view.legacy()) {
        auto plan=view.plan({});
        for(auto& payload:plan.objects) {
            auto id=Journal::object_id(payload);auto key=history+"object/"+hex_id(id);
            if(!j.contains(key))batch.push_back({key,std::move(payload)});
        }
        manifest_id=Journal::object_id(plan.manifest);auto key=history+"object/"+hex_id(manifest_id);
        if(!j.contains(key))batch.push_back({key,std::move(plan.manifest)});
    } else manifest_id=j.root_object(history+"world/"+view_);
    ObjectId parent_id{};auto base=history+"base/"+view_;
    if(j.contains(base)) {
        auto parent=j.get(base);need(parent.size()==32,"invalid revision ancestry");
        std::copy_n(parent.data(),32,parent_id.begin());
        auto descriptor=j.get_object(parent_id);
        need(descriptor.size()==80 && !memcmp(descriptor.data(),"FFREV001",8),"invalid parent revision");
    }
    Bytes descriptor(80);memcpy(descriptor.data(),"FFREV001",8);
    memcpy(descriptor.data()+8,manifest_id.data(),32);memcpy(descriptor.data()+40,parent_id.data(),32);
    store(descriptor.data()+72,j.sequence(),8);auto revision_id=Journal::object_id(descriptor);
    batch.push_back({history+"revision/"+name,std::move(descriptor)});
    batch.push_back({base,Bytes(revision_id.begin(),revision_id.end())});
    return revision_id;
}
forkfs::String Namespace::snapshot(const forkfs::String& name) {
    valid_view_name(name);need(!revision_,"revision view is read-only");
    std::lock_guard lock(container_.mutex_);auto& j=*container_.journal_;NamespaceView view(j,view_,false);std::vector<Mutation> batch;
    auto id=prepare_snapshot_locked(view,name,batch);j.transact(j.sequence(),batch,true);return hex_id(id);
}
forkfs::String Namespace::restore(const forkfs::String& revision,const forkfs::String& safety_revision) {
    valid_view_name(revision);valid_view_name(safety_revision);need(!revision_,"revision view is read-only");
    std::lock_guard lock(container_.mutex_);auto& j=*container_.journal_;
    for(const auto& [owner,count]:container_.open_counts_)
        need(owner.first!=view_ || count==0,"World restore has outstanding handles; close them first");
    // Verify and publish under one lock. Directory cursors retain their captured
    // immutable trees; mutable file handles must close before a World reset.
    Namespace target(container_,revision,true);target.verify_locked();auto manifest=revision_manifest(j,revision);
    auto target_id=j.root_object(history+"revision/"+revision);NamespaceView current(j,view_,false);std::vector<Mutation> batch;
    auto safety_id=prepare_snapshot_locked(current,safety_revision,batch);
    batch.push_back({history+"world/"+view_,std::nullopt,manifest});
    // prepare_snapshot_locked advances base to the safety revision, preserving
    // the World timeline. A later snapshot records restored data as its child.
    j.transact(j.sequence(),batch,true);container_.compaction_cv_.notify_all();
    return "{\"safety_revision_id\":\""+hex_id(safety_id)+"\",\"target_revision_id\":\""+hex_id(target_id)+"\",\"restored_manifest_id\":\""+hex_id(manifest)+"\"}\n";
}
void Namespace::fork(const forkfs::String& revision,const forkfs::String& world) {
    valid_view_name(revision);valid_view_name(world);need(world!="main","main World already exists");
    need(!revision_,"revision view is read-only");
    std::lock_guard lock(container_.mutex_);auto& j=*container_.journal_;
    need(!j.contains(history+"world/"+world) && !j.contains(history+"base/"+world),"World already exists");
    auto manifest=revision_manifest(j,revision);NamespaceView validated(j,revision,true);root(validated);
    auto revision_id=j.root_object(history+"revision/"+revision);
    j.transact(j.sequence(),{{history+"world/"+world,std::nullopt,manifest},
                            {history+"base/"+world,Bytes(revision_id.begin(),revision_id.end())}},true);
}
void Namespace::require_offline_locked() const {
    need(view_=="main" && !revision_,"retention commands take explicit names, not view selectors");
    need(container_.handles_.empty() && !container_.compaction_running_,"retention requires an idle offline repository");
    for(const auto& pin:container_.directory_pins_)need(pin.expired(),"retention requires closed directory cursors");
}
namespace {
struct WorldRoots {
    forkfs::String head_key;
    forkfs::String base_key;
    ObjectId manifest;
    ObjectId base;

    forkfs::String describe(const forkfs::String& name) const {
        return "{\"world\":\"" + name + "\",\"manifest_id\":\"" + hex_id(manifest)
            + "\",\"base_revision_id\":\"" + hex_id(base) + "\"";
    }

    forkfs::String token(const Journal& journal, const forkfs::String& repository,
                      const forkfs::String& name) const {
        // The sequence distinguishes a recreated name even with identical roots.
        const auto fields = "FFDISCARD01/" + repository + "/" + name + "/"
            + forkfs::to_string(journal.sequence()) + "/" + hex_id(manifest) + "/" + hex_id(base);
        return hex_id(Journal::object_id(Bytes(fields.begin(), fields.end())));
    }
};

WorldRoots world_roots(const Journal& journal, const forkfs::String& name) {
    WorldRoots roots{history + "world/" + name, history + "base/" + name, {}, {}};
    const bool has_head = journal.contains(roots.head_key);
    const bool has_base = journal.contains(roots.base_key);
    if (!has_head && !has_base) {
        throw std::system_error(ENOENT, std::generic_category(), "World does not exist");
    }
    need(has_head && has_base, "World has incomplete roots");
    roots.manifest = journal.root_object(roots.head_key);
    const auto base = journal.get(roots.base_key);
    need(base.size() == roots.base.size(), "invalid World base");
    std::copy(base.begin(), base.end(), roots.base.begin());
    return roots;
}

void validate_discard_name(const forkfs::String& name) {
    valid_view_name(name);
    if (name == "main") {
        throw std::system_error(EPERM, std::generic_category(), "cannot drop main World");
    }
}
}

forkfs::String Namespace::discard_plan(const forkfs::String& name) const {
    validate_discard_name(name);
    std::lock_guard lock(container_.mutex_);
    const auto& journal = *container_.journal_;
    need(view_ == "main" && !revision_ && journal.is_leveldb(),
         "online discard requires a LevelDB repository and explicit World name");
    const auto roots = world_roots(journal, name);
    return roots.describe(name) + ",\"token\":\""
        + roots.token(journal, container_.id_, name) + "\"}\n";
}

forkfs::String Namespace::drop_world(const forkfs::String& name,
                                  const std::optional<forkfs::String>& expected_token) {
    validate_discard_name(name);
    std::lock_guard lock(container_.mutex_);
    auto& journal = *container_.journal_;
    if (expected_token) {
        need(view_ == "main" && !revision_ && journal.is_leveldb(),
             "online discard requires a LevelDB repository and explicit World name");
        for (const auto& [owner, count] : container_.open_counts_) {
            if (owner.first == name && count != 0) {
                throw std::system_error(EBUSY, std::generic_category(), "World has open file handles");
            }
        }
    } else {
        require_offline_locked();
    }
    const auto roots = world_roots(journal, name);
    if (expected_token && *expected_token != roots.token(journal, container_.id_, name)) {
        throw std::system_error(ESTALE, std::generic_category(), "discard plan is stale");
    }
    auto result = roots.describe(name) + ",\"collected_objects\":0}\n";
    journal.transact(journal.sequence(), {{roots.head_key, std::nullopt}, {roots.base_key, std::nullopt}}, true);
    return result;
}

forkfs::String Namespace::forget_revision_plan(const forkfs::String& name) const {
    valid_view_name(name);
    std::lock_guard lock(container_.mutex_);
    const auto& j=*container_.journal_;
    need(view_=="main" && !revision_ && j.is_leveldb(),
         "online forget-revision requires a LevelDB repository and explicit revision name");
    auto key=history+"revision/"+name;
    if(!j.contains(key))throw std::system_error(ENOENT,std::generic_category(),"revision does not exist");
    auto id=j.root_object(key);
    const auto fields="FFFORGET01/"+container_.id_+"/"+name+"/"+forkfs::to_string(j.sequence())+"/"+hex_id(id);
    auto token=hex_id(Journal::object_id(Bytes(fields.begin(),fields.end())));
    return "{\"revision\":\""+name+"\",\"revision_id\":\""+hex_id(id)+"\",\"token\":\""+token+"\"}\n";
}
forkfs::String Namespace::forget_revision(const forkfs::String& name,
                                       const std::optional<forkfs::String>& expected_token) {
    valid_view_name(name);
    std::lock_guard lock(container_.mutex_);
    auto& j=*container_.journal_;
    if(expected_token) {
        need(view_=="main" && !revision_ && j.is_leveldb(),
             "online forget-revision requires a LevelDB repository and explicit revision name");
        for(const auto& [handle_id,info]:container_.handles_) {
            (void)handle_id;
            if(info.revision && info.view==name) {
                throw std::system_error(EBUSY,std::generic_category(),"revision has open file handles");
            }
        }
    } else {
        require_offline_locked();
    }
    auto key=history+"revision/"+name;
    if(!j.contains(key)) {
        if(expected_token)throw std::system_error(ENOENT,std::generic_category(),"revision does not exist");
        throw std::runtime_error("revision does not exist");
    }
    auto id=j.root_object(key);
    if(expected_token) {
        const auto fields="FFFORGET01/"+container_.id_+"/"+name+"/"+forkfs::to_string(j.sequence())+"/"+hex_id(id);
        auto current_token=hex_id(Journal::object_id(Bytes(fields.begin(),fields.end())));
        if(*expected_token!=current_token) {
            throw std::system_error(ESTALE,std::generic_category(),"forget-revision plan is stale");
        }
    }
    // Only the label is removed. Immutable parent IDs and World bases remain
    // intact, and the collector continues tracing all surviving roots.
    j.transact(j.sequence(),{{key,std::nullopt}},true);
    return "{\"revision\":\""+name+"\",\"revision_id\":\""+hex_id(id)+"\",\"collected_objects\":0}\n";
}
std::vector<forkfs::String> Namespace::worlds() const {
    std::lock_guard lock(container_.mutex_);const auto& j=*container_.journal_;std::vector<forkfs::String> result;
    if(j.contains(root_key))result.push_back("main");auto p=history+"world/";
    for(const auto& key:j.keys(p)){auto name=key.substr(p.size());valid_view_name(name);if(name!="main")result.push_back(name);}
    return result;
}
std::vector<forkfs::String> Namespace::revisions() const {
    std::lock_guard lock(container_.mutex_);const auto& j=*container_.journal_;std::vector<forkfs::String> result;
    auto p=history+"revision/";
    for(const auto& key:j.keys(p)){auto name=key.substr(p.size());valid_view_name(name);result.push_back(name);}
    return result;
}
void Namespace::compact() {
    need(!revision_,"revision view is read-only");
    {
        std::lock_guard lock(container_.mutex_);
        if(container_.journal_->is_leveldb()) {
            NamespaceView view(*container_.journal_,view_,false);root(view);
            container_.journal_->compact();return;
        }
    }
    for(unsigned retry=0;retry<8;++retry) {
        Compaction task(container_,view_);task.prepare();task.build();
        if(task.install())return;
    }
    throw std::runtime_error("compaction busy: World head keeps changing");
}
size_t Namespace::run_count() const {
    std::lock_guard lock(container_.mutex_);NamespaceView view(*container_.journal_,view_,revision_);root(view);return view.run_count();
}
void Namespace::initialize() {
    need(view_=="main" && !revision_,"fs-init initializes main only");
    update([](const NamespaceView& j,Changes& changes) {
        need(!j.contains(root_key),"filesystem already initialized");
        need(j.keys(prefix).empty(),"orphan filesystem records prevent initialization");
        auto id=new_id(j);InodeInfo n=created({id,true,0755,2,0,now(),now()});
        changes[root_key]=id_bytes(id);changes[inode_key(id)]=encode(n);changes[allocated_key(id)]=Bytes{};
    });
}
forkfs::String Namespace::volume_name() const {
    std::lock_guard lock(container_.mutex_);NamespaceView view(*container_.journal_,view_,revision_);root(view);return read_volume_name(view);
}
void Namespace::set_volume_name(const forkfs::String& name) {
    if(revision_)throw std::system_error(EROFS,std::generic_category(),"revision view is read-only");
    valid_volume_name(name);
    update([&](const NamespaceView& view,Changes& changes){root(view);if(read_volume_name(view)==name)return;
        changes[volume_name_key]=name=="ForkFS"?std::optional<Bytes>{}:Bytes(name.begin(),name.end());});
}
InodeInfo Namespace::stage_directory(const NamespaceView& view,InodeInfo& parent,const forkfs::String& key,
                                    uint32_t mode,Changes& changes) {
    auto id=new_id(view);
    auto child=created({id,true,mode,2,0,now(),now()});
    mutable_inode(parent);
    link_capacity(parent.links);
    ++parent.links;
    touch(parent);
    changes[key]=id_bytes(id);
    changes[inode_key(id)]=encode(child);
    changes[inode_key(parent.id)]=encode(parent);
    changes[allocated_key(id)]=Bytes{};
    return child;
}
void Namespace::mkdir(const forkfs::String& path,uint32_t mode) {
    need(mode<=supported_mode_bits,"invalid creation mode");
    update([&](const NamespaceView& j,Changes& c) {
        auto names=components(path,true);
        const bool trailing=path.back()=='/';
        if(trailing && !names.empty())names.pop_back(); // remove only components()' synthetic dot

        auto existing_error=[] {throw std::system_error(EEXIST,std::generic_category(),"path already exists");};
        auto make_directory=[&](const Parent& p) {
            auto parent_info=inode(j,p.id);
            stage_directory(j,parent_info,p.key,mode,c);
        };

        // Root and explicit terminal dot components name existing objects; they
        // cannot be treated as a missing leaf even when an earlier component is absent.
        if(names.empty() || names.back()=="." || names.back()=="..") {
            (void)walk(j,names,names.size(),nullptr,true,nullptr,nullptr,nullptr,true);
            existing_error();
        }

        if(trailing) {
            // A slash follows the final link and requires its physical target to
            // be a directory. Keeping the full walk local to mkdir lets a
            // dangling final link create its missing target without changing
            // shared mutation rules for root and dot entries.
            Parent missing;
            auto id=walk(j,names,names.size(),nullptr,true,&missing,nullptr,nullptr,true,true);
            if(id.empty()) {
                make_directory(missing);
                return;
            }
            if(!inode(j,id).directory)throw std::system_error(ENOTDIR,std::generic_category(),"trailing slash requires a directory");
            existing_error();
        }

        auto p=parent(j,path,nullptr,false,true);
        if(j.contains(p.key))existing_error();
        make_directory(p);
    });
}
std::pair<InodeInfo,InodeInfo> Namespace::mkdir_inode(
    const forkfs::String& parent_id,const forkfs::String& name,uint64_t mode) {
    need(valid_id(parent_id),"invalid inode identity");
    validate_mount_child_name(name);
    need(mode<=supported_mode_bits,"unsupported mode bits");
    InodeInfo parent_info{},child{};
    forkfs::String path;
    update([&](const NamespaceView& view,Changes& changes) {
        path=path_for_inode_locked(view,parent_id,&parent_info);
        need(parent_info.directory,"parent is not a directory");
        append_mount_child_name(path,name);
        auto key=entry_key(parent_id,name);
        if(view.contains(key))throw std::system_error(EEXIST,std::generic_category(),"path already exists");
        child=stage_directory(view,parent_info,key,static_cast<uint32_t>(mode),changes);
    });
    std::lock_guard lock(container_.mutex_);
    remember_path(child.id,path);
    return {std::move(child),std::move(parent_info)};
}
void Namespace::mkfifo(const forkfs::String& path,uint32_t mode) {
    need(mode<=supported_mode_bits,"invalid creation mode");
    update([&](const NamespaceView& j,Changes& c) {
        auto p=parent(j,path);need(!j.contains(p.key),"path already exists");
        auto id=new_id(j);InodeInfo n=created({id,false,mode,1,0,now(),now()});n.fifo=true;
        auto pn=inode(j,p.id);mutable_inode(pn);touch(pn);
        c[p.key]=id_bytes(id);c[inode_key(id)]=encode(n);c[content_key(id)]=Bytes{};c[allocated_key(id)]=Bytes{};c[inode_key(p.id)]=encode(pn);
    });
}
void Namespace::mksocket(const forkfs::String& path,uint32_t mode) {
    need(mode<=supported_mode_bits,"invalid creation mode");
    update([&](const NamespaceView& j,Changes& c) {
        auto p=parent(j,path);need(!j.contains(p.key),"path already exists");
        auto id=new_id(j);InodeInfo n=created({id,false,mode,1,0,now(),now()});n.socket=true;
        auto pn=inode(j,p.id);mutable_inode(pn);touch(pn);
        c[p.key]=id_bytes(id);c[inode_key(id)]=encode(n);c[content_key(id)]=Bytes{};c[allocated_key(id)]=Bytes{};c[inode_key(p.id)]=encode(pn);
    });
}
void Namespace::write(const forkfs::String& path,const Bytes& value) {
    need(value.size()<=256*1024,"file I/O exceeds 256 KiB");
    update([&](const NamespaceView& j,Changes& c) {
        auto p=parent(j,path);bool exists=j.contains(p.key);auto id=exists?decode_id(j.get(p.key)):new_id(j);
        if(exists && inode(j,id).symlink) {
            Parent destination;id=resolve(j,path,true,&destination);
            if(id.empty()){p=std::move(destination);exists=false;id=new_id(j);}
        }
        auto n=exists?inode(j,id):created({id,false,0644,1,0,now(),now()});
        if(n.fifo||n.socket)throw std::system_error(ENOTSUP,std::generic_category(),"special inode has no byte stream");need(!n.directory && !n.symlink,"cannot write non-regular file");mutable_metadata(n);if(n.chunked){for(const auto& key:FileContent(n,j).records())c[key]=std::nullopt;n.chunked=false;}n.size=value.size();touch(n);
        c[inode_key(id)]=encode(n);c[content_key(id)]=value;
        if(!exists){auto pn=inode(j,p.id);mutable_inode(pn);touch(pn);c[inode_key(p.id)]=encode(pn);c[p.key]=id_bytes(id);c[allocated_key(id)]=Bytes{};}
    });
}
void Namespace::clone_file(const forkfs::String& source,const forkfs::String& target) {
    update([&](const NamespaceView& view,Changes& changes) {
        auto source_id=resolve(view,source);
        auto original=inode(view,source_id);
        if(original.directory)throw std::system_error(EISDIR,std::generic_category(),"cannot clone a directory");
        if(original.fifo||original.socket)throw std::system_error(ENOTSUP,std::generic_category(),"cannot clone a special inode");
        need(!original.symlink,"cannot clone a non-regular file");

        auto destination=parent(view,target);
        mutable_inode(inode(view,destination.id));
        if(view.contains(destination.key))throw std::system_error(EEXIST,std::generic_category(),"clone target already exists");

        auto id=new_id(view);
        InodeInfo copy=original;
        copy.id=id;copy.links=1;copy.changed_ns=now();copy.allocated_size=0;
        changes[inode_key(id)]=encode(copy);
        changes[allocated_key(id)]=Bytes{};
        changes[destination.key]=id_bytes(id);

        auto reference=[&](const forkfs::String& from,const forkfs::String& to) {
            auto object=view.reference(from);
            need(object.has_value(),"clone source object disappeared");
            changes.references[to]=*object;
        };
        if(original.chunked) {
            const auto from=prefix+"chunk/"+source_id+"/";
            const auto to=prefix+"chunk/"+id+"/";
            for(const auto& key:view.keys(from))reference(key,to+key.substr(from.size()));
        } else {
            const auto from=content_key(source_id);
            reference(from,content_key(id));
        }
        const auto from_xattrs=xattr_prefix(source_id),to_xattrs=xattr_prefix(id);
        for(const auto& key:view.keys(from_xattrs))reference(key,to_xattrs+key.substr(from_xattrs.size()));

        auto parent_inode=inode(view,destination.id);touch(parent_inode);
        changes[inode_key(destination.id)]=encode(parent_inode);
    });
}
void Namespace::replace_file(const forkfs::String& path,const Bytes& value) {
    need(value.size()<=256*1024,"file I/O exceeds 256 KiB");
    update([&](const NamespaceView& view,Changes& changes) {
        auto p=parent(view,path);mutable_inode(inode(view,p.id));uint32_t mode=0644;
        if(view.contains(p.key)) {
            non_append_inode(inode(view,p.id));auto old=inode(view,decode_id(view.get(p.key)));mutable_metadata(old);need(!old.directory,"cannot replace directory with a file");
            if(old.fifo||old.socket)throw std::system_error(ENOTSUP,std::generic_category(),"special inode has no byte stream");if(!old.symlink)mode=old.mode;
            if(old.links==1)retire(view,changes,old);
            else {--old.links;old.changed_ns=now();changes[inode_key(old.id)]=encode(old);}
        }
        auto id=new_id(view);InodeInfo n=created({id,false,mode,1,value.size(),now(),now()});auto pn=inode(view,p.id);touch(pn);
        changes[inode_key(id)]=encode(n);changes[content_key(id)]=value;changes[allocated_key(id)]=Bytes{};
        changes[p.key]=id_bytes(id);changes[inode_key(p.id)]=encode(pn);
    });
}
Bytes Namespace::read(const forkfs::String& path) const {return read_at(path,0,UINT64_MAX);}
void Namespace::edit_content(const forkfs::String& path,const std::function<bool(FileContent&)>& edit) {
    update([&](const NamespaceView& view,Changes& changes) {
        auto id=resolve(view,path,true,nullptr,nullptr,true);
        auto n=inode(view,id);
        if(n.fifo || n.socket)
            throw std::system_error(ENOTSUP,std::generic_category(),"special inode has no byte stream");
        if(n.directory)
            throw std::system_error(EISDIR,std::generic_category(),"cannot modify directory content");
        need(!n.symlink,"cannot modify directory content");
        mutable_inode(n);
        FileContent data(n,view,&changes);if(!edit(data))return;
        touch(n);changes[inode_key(id)]=encode(n);
    });
}
void Namespace::write_at(const forkfs::String& path,uint64_t offset,const Bytes& value) {
    need(offset<=INT64_MAX,"file offset exceeds signed 64-bit range");
    edit_content(path,[&](FileContent& data){return data.write(offset,value);});
}
uint64_t Namespace::append(const forkfs::String& path,const Bytes& value) {
    uint64_t offset=0;edit_content(path,[&](FileContent& data){offset=data.size();return data.write(offset,value);});return offset;
}
void Namespace::truncate(const forkfs::String& path,uint64_t size) {
    if(size>maximum_file_size)throw std::system_error(EFBIG,std::generic_category(),"file exceeds 1 TiB");
    edit_content(path,[&](FileContent& data){return data.resize(size);});
}
void Namespace::punch_hole(const forkfs::String& path,uint64_t offset,uint64_t length) {
    need(offset<=INT64_MAX && length<=INT64_MAX,"invalid hole punch range");
    edit_content(path,[&](FileContent& data){return data.punch(offset,length);});
}
Bytes Namespace::read_at(const forkfs::String& path,uint64_t offset,uint64_t count) const {
    need(offset<=INT64_MAX,"file offset exceeds signed 64-bit range");
    std::lock_guard lock(container_.mutex_);auto view=read_view_locked();auto n=inode(view,resolve(view,path,true,nullptr,nullptr,true));
    if(n.fifo||n.socket)throw std::system_error(ENOTSUP,std::generic_category(),"special inode has no byte stream");
    if(n.directory)throw std::system_error(EISDIR,std::generic_category(),"cannot read a directory");
    return FileContent(n,view).read(offset,count);
}
uint64_t Namespace::seek_region(const forkfs::String& path,uint64_t offset,bool data) const {
    std::lock_guard lock(container_.mutex_);NamespaceView view(*container_.journal_,view_,revision_);
    auto n=inode(view,resolve(view,path));if(n.fifo||n.socket)throw std::system_error(ESPIPE,std::generic_category(),"special inode is not seekable");return FileContent(n,view).seek_region(offset,data);
}
uint64_t Namespace::handle_seek_region(const forkfs::String& token,uint64_t offset,bool data) const {
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);const auto& j=*container_.journal_;
    NamespaceView view(j,view_,revision_);
    if(view.contains(inode_key(info.inode))){auto n=inode(view,info.inode);if(n.directory)throw std::system_error(ENOTSUP,std::generic_category(),"directory metadata handles do not support seek regions");if(n.fifo||n.socket)throw std::system_error(ESPIPE,std::generic_category(),"special inode is not seekable");return FileContent(n,view).seek_region(offset,data);}
    need(!revision_,"revision inode missing");auto pre=orphan_prefix(view_,info.inode);
    auto n=decode_inode(j.get(pre+"inode"),info.inode,true);if(n.directory)throw std::system_error(ENOTSUP,std::generic_category(),"directory metadata handles do not support seek regions");if(n.fifo||n.socket)throw std::system_error(ESPIPE,std::generic_category(),"special inode is not seekable");
    if(auto retained=retained_orphan(j,pre))return FileContent(n,*retained).seek_region(offset,data);
    return FileContent(n,j,pre).seek_region(offset,data);
}
std::vector<forkfs::String> Namespace::list(const forkfs::String& path) const {
    std::lock_guard lock(container_.mutex_);auto j=read_view_locked();
    InodeInfo directory{};
    resolve(j,path,true,nullptr,nullptr,true,&directory);
    if(!directory.directory)throw std::system_error(ENOTDIR,std::generic_category(),"path is not a directory");
    auto pre=directory_prefix(directory.id);std::vector<forkfs::String> result;
    for(const auto& key:j.keys(pre))result.push_back(key.substr(pre.size()));return result;
}
Namespace::DirectoryCursor Namespace::open_directory(const forkfs::String& path) const {
    std::lock_guard lock(container_.mutex_);
    need(container_.journal_->is_leveldb(),"directory cursors require LevelDB");
    auto view=read_view_locked();
    InodeInfo directory{};
    resolve(view,path,true,nullptr,nullptr,true,&directory);
    return pin_directory_locked(view,directory);
}
Namespace::DirectoryCursor Namespace::open_directory_inode(const forkfs::String& id) const {
    need(valid_id(id),"invalid inode identity");
    std::lock_guard lock(container_.mutex_);
    need(container_.journal_->is_leveldb(),"directory cursors require LevelDB");
    auto view=read_view_locked();
    InodeInfo directory{};
    auto path=path_for_inode_locked(view,id,&directory);
    if(directory.symlink)resolve(view,path,true,nullptr,nullptr,true,&directory);
    return pin_directory_locked(view,directory);
}
Namespace::DirectoryCursor Namespace::pin_directory_locked(const NamespaceView& view,const InodeInfo& directory) const {
    if(!directory.directory)throw std::system_error(ENOTDIR,std::generic_category(),"path is not a directory");
    DirectoryCursor cursor;
    cursor.lifetime_=container_.lifetime_;
    cursor.view_=view_;
    cursor.revision_=revision_;
    cursor.prefix_=directory_prefix(directory.id);
    if(auto manifest=view.manifest_id())cursor.manifest_=*manifest;
    else {
        need(view.keys(cursor.prefix_).empty(),"flat namespace directory is not empty");
        cursor.done_=true;
    }
    cursor.gc_pin_=std::make_shared<const ObjectId>(cursor.manifest_);
    std::erase_if(container_.directory_pins_,[](const auto& pin){return pin.expired();});
    container_.directory_pins_.push_back(cursor.gc_pin_);
    if(cursor.manifest_!=ObjectId{})container_.gc_pin_manifest_locked(cursor.manifest_);
    return cursor;
}
Namespace::DirectoryPage Namespace::read_directory(DirectoryCursor& cursor,size_t limit,bool attributes) const {
    need(limit>=1 && limit<=1024,"directory page limit must be 1..1024");
    std::lock_guard lock(container_.mutex_);need(cursor.lifetime_.lock()==container_.lifetime_ && cursor.view_==view_ && cursor.revision_==revision_,"directory cursor belongs to another repository/view");
    if(cursor.done_)return {{},true,{}};
    const auto& journal=*container_.journal_;
    NamespaceView snapshot(journal,cursor.manifest_,container_.metadata_node_cache_.get());
    DirectoryPage page{};
    forkfs::String last_key;
    if(attributes){
        auto references=snapshot.page_references(cursor.prefix_,cursor.after_,limit+1);
        const auto count=std::min(limit,references.size());
        page.eof=references.size()<=limit;
        page.names.reserve(count);
        page.entries.reserve(count);
        for(size_t i=0;i<count;++i){
            const auto& [key,reference]=references[i];
            auto name=key.substr(cursor.prefix_.size());
            auto n=inode(snapshot,decode_id(journal.get_object(reference)));
            allocation_info(n,snapshot);
            page.names.push_back(name);
            page.entries.push_back({std::move(name),std::move(n)});
        }
        if(count)last_key=std::move(references[count-1].first);
    } else {
        auto keys=snapshot.page(cursor.prefix_,cursor.after_,limit+1);
        const auto count=std::min(limit,keys.size());
        page.eof=keys.size()<=limit;
        page.names.reserve(count);
        for(size_t i=0;i<count;++i)page.names.push_back(keys[i].substr(cursor.prefix_.size()));
        if(count)last_key=std::move(keys[count-1]);
    }
    if(!last_key.empty())cursor.after_=std::move(last_key);
    cursor.done_=page.eof;
    return page;
}
void Namespace::rewind_directory(DirectoryCursor& cursor) const {
    std::lock_guard lock(container_.mutex_);need(cursor.lifetime_.lock()==container_.lifetime_ && cursor.view_==view_ && cursor.revision_==revision_,"directory cursor belongs to another repository/view");
    cursor.after_.clear();cursor.done_=cursor.manifest_==ObjectId{};
}
InodeInfo Namespace::stat(const forkfs::String& path) const {
    return stat_path(path,true);
}
NamespaceView Namespace::read_view_locked() const {
    return NamespaceView(*container_.journal_,view_,revision_,true,container_.metadata_node_cache_.get());
}
InodeInfo Namespace::stat_path(const forkfs::String& path,bool follow_final) const {
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    InodeInfo result{};
    resolve(view,path,follow_final,nullptr,nullptr,true,&result);
    allocation_info(result,view);
    remember_path(result.id,path);
    return result;
}
void Namespace::allocation_info(InodeInfo& n,const NamespaceView& view) const {
    n.allocated_size=(n.directory||n.fifo||n.socket)?0:FileContent(n,view).allocated_bytes(*container_.allocation_cache_);
    need(n.allocated_size<=maximum_file_bytes,"invalid allocation size");
}
namespace {
void valid_attributes(const Namespace::Attributes& a) {
    need(!a.mode || *a.mode<=supported_mode_bits,"unsupported mode bits");
    if(a.flags && (*a.flags&~supported_file_flags))throw std::system_error(ENOTSUP,std::generic_category(),"unsupported file flags");
    need(!a.size || *a.size<=Namespace::maximum_file_size,"file exceeds 1 TiB");
    need(!a.modified_ns || *a.modified_ns<=INT64_MAX,"mtime exceeds supported nanosecond range");
    need(!a.accessed_ns || *a.accessed_ns<=INT64_MAX,"atime exceeds supported nanosecond range");
    need(!a.birth_ns || *a.birth_ns<=INT64_MAX,"birth time exceeds supported nanosecond range");
}
void mutable_attributes(const InodeInfo& n,const Namespace::Attributes& a,bool admitted_writer=false) {
    // Flag-only changes are owner operations. Existing write descriptions retain
    // their data/size rights, matching Darwin; this is not fd permission revocation.
    if(a.mode || a.modified_ns || a.accessed_ns || a.birth_ns || (a.size && !admitted_writer))mutable_inode(n);
    if(a.mode || a.modified_ns || a.accessed_ns || a.birth_ns || a.size)non_append_inode(n);
}
void apply_attributes(InodeInfo& n,const Namespace::Attributes& a) {
    if(a.flags)n.flags=*a.flags;if(a.mode)n.mode=*a.mode;if(a.modified_ns)n.modified_ns=*a.modified_ns;n.changed_ns=now();
    if(a.accessed_ns)n.accessed_ns=*a.accessed_ns;if(a.birth_ns)n.birth_ns=*a.birth_ns;
}
}
void Namespace::set_attributes(const forkfs::String& path,const Attributes& a) {
    set_path_attributes(path,a,true);
}
void Namespace::set_link_attributes(const forkfs::String& path,const Attributes& a) {
    set_path_attributes(path,a,false);
}
void Namespace::set_path_attributes(const forkfs::String& path,const Attributes& a,bool follow_final) {
    valid_attributes(a);
    update([&](const NamespaceView& view,Changes& changes) {
        auto id=resolve(view,path,follow_final,nullptr,nullptr,true);auto n=inode(view,id);if(n.fifo && a.size)throw std::system_error(EINVAL,std::generic_category(),"FIFO size is fixed at zero");mutable_attributes(n,a);if(n.socket && a.size)throw std::system_error(EINVAL,std::generic_category(),"socket size is fixed at zero");
        need(!n.symlink || !a.size,"invalid symbolic link size change");
        if(n.directory && a.size)throw std::system_error(EISDIR,std::generic_category(),"directory size change");
        if(!a.mode && !a.modified_ns && !a.size && !a.accessed_ns && !a.birth_ns && !a.flags)return;
        if(a.size && *a.size==n.size && !a.mode && !a.modified_ns && !a.accessed_ns && !a.birth_ns && !a.flags)return;
        if(a.size){need(!n.directory && !n.symlink,"only regular files support size changes");
            FileContent data(n,view,&changes);if(data.resize(*a.size))touch(n);}
        apply_attributes(n,a);changes[inode_key(id)]=encode(n);
    });
}
void Namespace::handle_set_attributes(const forkfs::String& token,const Attributes& a) {
    valid_attributes(a);need(!revision_,"revision view is read-only");
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);
    NamespaceView view(*container_.journal_,view_,revision_);bool linked=view.contains(inode_key(info.inode));
    auto key=linked?inode_key(info.inode):orphan_prefix(view_,info.inode)+"inode";
    auto n=linked?inode(view,info.inode):decode_inode(container_.journal_->get(key),info.inode,true);
    if(n.fifo && a.size)throw std::system_error(EINVAL,std::generic_category(),"FIFO size is fixed at zero");
    if(a.size && !info.writable && !n.directory)bad_handle("handle is not writable");
    mutable_attributes(n,a,info.writable);
    if(n.directory && a.size)throw std::system_error(EISDIR,std::generic_category(),"directory size change");
    if(n.socket && a.size)throw std::system_error(EINVAL,std::generic_category(),"socket size is fixed at zero");
    need(!n.symlink || !a.size,"invalid symbolic link size change");
    if(!a.mode && !a.modified_ns && !a.size && !a.accessed_ns && !a.birth_ns && !a.flags)return;
    if(a.size && *a.size==n.size && !a.mode && !a.modified_ns && !a.accessed_ns && !a.birth_ns && !a.flags)return;
    Changes changes;
    auto pre=orphan_prefix(view_,info.inode);auto retained=linked?nullptr:retained_orphan(*container_.journal_,pre);
    if(a.size){FileContent data=retained?FileContent(n,*retained,&changes):linked?FileContent(n,view,&changes):FileContent(n,*container_.journal_,pre,&changes);if(data.resize(*a.size))touch(n);}
    if(retained){apply_attributes(n,a);commit_orphan_changes(*retained,pre,n,changes);return;}
    apply_attributes(n,a);changes[key]=encode(n);commit_changes(view,changes);
}
InodeInfo Namespace::lstat(const forkfs::String& path) const {
    return stat_path(path,false);
}
void Namespace::symlink(const forkfs::String& target,const forkfs::String& path) {
    target_components(target,true);
    update([&](const NamespaceView& view,Changes& c) {
        auto p=parent(view,path,nullptr,false,true);mutable_inode(inode(view,p.id));
        if(view.contains(p.key))throw std::system_error(EEXIST,std::generic_category(),"path already exists");
        auto id=new_id(view);
        InodeInfo n=created({id,false,0777,1,target.size(),now(),now(),true});auto pn=inode(view,p.id);touch(pn);
        c[inode_key(id)]=encode(n);c[content_key(id)]=Bytes(target.begin(),target.end());c[allocated_key(id)]=Bytes{};
        c[p.key]=id_bytes(id);c[inode_key(p.id)]=encode(pn);
    });
}
forkfs::String Namespace::readlink(const forkfs::String& path) const {
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    InodeInfo link{};
    resolve(view,path,false,nullptr,nullptr,true,&link);
    return read_symlink_target(view,link);
}
forkfs::String Namespace::readlink_inode(const forkfs::String& id,InodeInfo* attributes) const {
    need(valid_id(id),"invalid inode identity");
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    InodeInfo link{};
    path_for_inode_locked(view,id,&link);
    auto target=read_symlink_target(view,link);
    if(attributes) {
        allocation_info(link,view);
        *attributes=std::move(link);
    }
    return target;
}
void Namespace::link(const forkfs::String& source,const forkfs::String& target) {
    update([&](const NamespaceView& j,Changes& c) {
        auto id=resolve(j,source,false,nullptr,nullptr,true);auto n=inode(j,id);mutable_metadata(n);
        if(n.directory)throw std::system_error(EPERM,std::generic_category(),"directory hard links are forbidden");
        auto p=parent(j,target,nullptr,false,true);mutable_inode(inode(j,p.id));
        if(j.contains(p.key))throw std::system_error(EEXIST,std::generic_category(),"target already exists");
        link_capacity(n.links);
        ++n.links;n.changed_ns=now();auto pn=inode(j,p.id);touch(pn);
        c[p.key]=id_bytes(id);c[inode_key(id)]=encode(n);c[inode_key(p.id)]=encode(pn);c[allocated_key(id)]=Bytes{};
    });
}
void Namespace::retire(const NamespaceView& j,Changes& c,const InodeInfo& n) {
    c[inode_key(n.id)]=std::nullopt;auto attrs=Xattrs(j,n.id).records();
    auto count=container_.open_counts_.find({view_,n.id});bool pinned=count!=container_.open_counts_.end() && count->second;
    if(n.directory) {
        if(!pinned){for(const auto& key:attrs)c[key]=std::nullopt;return;}
        auto orphan=n;orphan.changed_ns=now();auto pre=orphan_prefix(view_,n.id);c[pre+"inode"]=encode(orphan);
        for(const auto& key:attrs)c[key]=std::nullopt;
        if(!j.legacy()) {
            auto manifest=container_.journal_->get(history+"world/"+view_);
            if(manifest.size()==40 && !memcmp(manifest.data(),"FFTREE01",8)) {
                c[pre+"tree"]=std::move(manifest);return;
            }
        }
        for(const auto& key:attrs)c[pre+"xattr/"+key.substr(xattr_prefix(n.id).size())]=j.get(key);
        return;
    }
    for(const auto& key:attrs)c[key]=std::nullopt;
    auto chunks=prefix+"chunk/"+n.id+"/";
    if(n.chunked)c.erase_range(chunks,prefix_end(chunks));else c[content_key(n.id)]=std::nullopt;
    if(pinned) {
        auto orphan=n;orphan.links=0;orphan.changed_ns=now();auto pre=orphan_prefix(view_,n.id);
        c[pre+"inode"]=encode(orphan);
        if(!j.legacy()) {
            auto manifest=container_.journal_->get(history+"world/"+view_);
            if(manifest.size()==40 && !memcmp(manifest.data(),"FFTREE01",8)) {
                // Pin the immutable origin tree in one root. All orphan edits use
                // its private CoW tree, never the live World's inode or path.
                c[pre+"tree"]=std::move(manifest);return;
            }
        }
        auto copy=n;auto records=FileContent(copy,j).records();
        for(const auto& key:attrs)c[pre+"xattr/"+key.substr(xattr_prefix(n.id).size())]=j.get(key);
        for(const auto& key:records){auto suffix=n.chunked?"chunk/"+key.substr(chunks.size()):"content";c[pre+suffix]=j.get(key);}
    }
}
void Namespace::remove(const forkfs::String& path,bool directory) {
    update([&](const NamespaceView& j,Changes& c) {
        const bool trailing=!path.empty() && path.back()=='/';
        Parent p;forkfs::String id;
        if(trailing) {auto resolved=physical_path(j,path);p=std::move(resolved.parent);id=std::move(resolved.id);}
        else {p=parent(j,path,nullptr,false,true);if(!j.contains(p.key))throw std::system_error(ENOENT,std::generic_category(),"path not found");id=decode_id(j.get(p.key));}
        auto n=inode(j,id),pn=inode(j,p.id);mutable_metadata(n);mutable_metadata(pn);
        if(directory && !n.directory)throw std::system_error(ENOTDIR,std::generic_category(),"path is not a directory");
#ifdef __APPLE__
        if(trailing && !directory && n.directory)throw std::system_error(EPERM,std::generic_category(),"cannot unlink a directory");
#else
        if(trailing && !directory && n.directory)throw std::system_error(EISDIR,std::generic_category(),"cannot unlink a directory");
#endif
        if(!directory && n.directory) {
#ifdef __APPLE__
            throw std::system_error(EPERM,std::generic_category(),"cannot unlink a directory");
#else
            throw std::system_error(EISDIR,std::generic_category(),"cannot unlink a directory");
#endif
        }
        if(directory){if(!j.keys(directory_prefix(id)).empty())throw std::system_error(ENOTEMPTY,std::generic_category(),"directory is not empty");--pn.links;}
        c[p.key]=std::nullopt;
        if(directory || n.links==1)retire(j,c,n);
        else {--n.links;n.changed_ns=now();c[inode_key(id)]=encode(n);}
        touch(pn);c[inode_key(p.id)]=encode(pn);
    });
}
void Namespace::rename(const forkfs::String& source,const forkfs::String& target) {
    rename_impl(source,target,false);
}
void Namespace::rename_exclusive(const forkfs::String& source,const forkfs::String& target) {
    rename_impl(source,target,true);
}
void Namespace::rename_impl(const forkfs::String& source,const forkfs::String& target,bool exclusive) {
    update([&](const NamespaceView& j,Changes& c) {
        const bool source_trailing=!source.empty() && source.back()=='/';
        const bool target_trailing=!target.empty() && target.back()=='/';
        Parent src;forkfs::String id;
        if(source_trailing) {auto resolved=physical_path(j,source);src=std::move(resolved.parent);id=std::move(resolved.id);}
        else {src=parent(j,source,nullptr,false,source_trailing||target_trailing);if(!j.contains(src.key)) {
                if(source_trailing||target_trailing)throw std::system_error(ENOENT,std::generic_category(),"source not found");
                need(false,"source not found");
            }id=decode_id(j.get(src.key));}
        auto n=inode(j,id);
        Parent dst;std::vector<forkfs::String> ancestry;forkfs::String target_id;bool target_exists;
        if(target_trailing) {
            auto resolved=physical_path(j,target,true);dst=std::move(resolved.parent);ancestry=std::move(resolved.ancestry);
            target_exists=resolved.exists;target_id=std::move(resolved.id);
        } else {dst=parent(j,target,&ancestry,false,source_trailing||target_trailing);target_exists=j.contains(dst.key);if(target_exists)target_id=decode_id(j.get(dst.key));}
        mutable_metadata(n);mutable_metadata(inode(j,src.id));mutable_inode(inode(j,dst.id));
        if(exclusive && target_exists)throw std::system_error(EEXIST,std::generic_category(),"rename target already exists");
        if(target_trailing && !target_exists && !n.directory)throw std::system_error(ENOENT,std::generic_category(),"directory target does not exist");
        if(src.key==dst.key)return;
        if(n.directory)need(std::find(ancestry.begin(),ancestry.end(),id)==ancestry.end(),"cannot move directory into itself");
        std::map<forkfs::String,InodeInfo> parents;parents.emplace(src.id,inode(j,src.id));parents.emplace(dst.id,inode(j,dst.id));
        if(target_exists) {
            auto replaced=target_id;if(replaced==id)return;
            non_append_inode(inode(j,dst.id));auto other=inode(j,replaced);mutable_metadata(other);
            if(target_trailing && other.directory && !n.directory)throw std::system_error(EISDIR,std::generic_category(),"rename target is a directory");
            if(other.directory && !n.directory)throw std::system_error(EISDIR,std::generic_category(),"rename target is a directory");
            if(!other.directory && n.directory)throw std::system_error(ENOTDIR,std::generic_category(),"rename target is not a directory");
            if(other.directory){if(!j.keys(directory_prefix(replaced)).empty())throw std::system_error(ENOTEMPTY,std::generic_category(),"target directory is not empty");--parents.at(dst.id).links;}
            if(other.directory || other.links==1)retire(j,c,other);
            else {--other.links;other.changed_ns=now();c[inode_key(replaced)]=encode(other);}
        }
        if(n.directory && src.id!=dst.id){--parents.at(src.id).links;link_capacity(parents.at(dst.id).links);++parents.at(dst.id).links;}
        c[src.key]=std::nullopt;c[dst.key]=id_bytes(id);n.changed_ns=now();c[inode_key(id)]=encode(n);
        for(auto& [parent_id,pn]:parents){touch(pn);c[inode_key(parent_id)]=encode(pn);}
    });
}
void Namespace::exchange(const forkfs::String& source,const forkfs::String& target) {
    update([&](const NamespaceView& j,Changes& c) {
        std::vector<forkfs::String> source_ancestry,target_ancestry;
        auto src=parent(j,source,&source_ancestry);need(j.contains(src.key),"source not found");auto source_id=decode_id(j.get(src.key));auto source_inode=inode(j,source_id);
        auto dst=parent(j,target,&target_ancestry);need(j.contains(dst.key),"target not found");auto target_id=decode_id(j.get(dst.key));auto target_inode=inode(j,target_id);
        mutable_metadata(source_inode);mutable_metadata(target_inode);
        auto source_parent=inode(j,src.id),target_parent=inode(j,dst.id);
        mutable_metadata(source_parent);mutable_metadata(target_parent);
        if(src.key==dst.key || source_id==target_id)return;
        need(!source_inode.directory || std::find(target_ancestry.begin(),target_ancestry.end(),source_id)==target_ancestry.end(),"cannot move directory into itself");
        need(!target_inode.directory || std::find(source_ancestry.begin(),source_ancestry.end(),target_id)==source_ancestry.end(),"cannot move directory into itself");
        const int delta_source=int(target_inode.directory)-int(source_inode.directory);
        const int delta_target=-delta_source;
        if(src.id!=dst.id) {
            if(delta_source>0)link_capacity(source_parent.links+delta_source-1);
            if(delta_target>0)link_capacity(target_parent.links+delta_target-1);
            source_parent.links=static_cast<uint64_t>(int64_t(source_parent.links)+delta_source);
            target_parent.links=static_cast<uint64_t>(int64_t(target_parent.links)+delta_target);
        }
        c[src.key]=id_bytes(target_id);c[dst.key]=id_bytes(source_id);
        auto time=now();source_inode.changed_ns=time;target_inode.changed_ns=time;
        c[inode_key(source_id)]=encode(source_inode);c[inode_key(target_id)]=encode(target_inode);
        if(src.id==dst.id){touch(source_parent);c[inode_key(src.id)]=encode(source_parent);}
        else {touch(source_parent);touch(target_parent);c[inode_key(src.id)]=encode(source_parent);c[inode_key(dst.id)]=encode(target_parent);}
    });
}
void Namespace::verify() const {
    std::lock_guard lock(container_.mutex_);verify_locked();
}
namespace {
void verify_namespace(const NamespaceView& j) {
    auto root_id=root(j);need(inode(j,root_id).directory,"root inode is not a directory");std::set<forkfs::String> expected;std::map<forkfs::String,uint64_t> references;
    std::set<forkfs::String> directories;expected.insert(root_key);
    if(j.contains(volume_name_key)){(void)read_volume_name(j);expected.insert(volume_name_key);}
    std::function<void(const forkfs::String&)> visit=[&](const forkfs::String& id) {
        auto n=inode(j,id);expected.insert(inode_key(id));
        Xattrs attributes(j,id);attributes.verify(n.xattrs);for(const auto& key:attributes.records())expected.insert(key);
        need(j.contains(allocated_key(id)) && j.get(allocated_key(id)).empty(),"inode missing allocation record");
        if(!n.directory){FileContent content(n,j);content.verify();if(n.fifo||n.socket)need(!n.chunked && n.size==0 && j.contains(content_key(id)) && j.get(content_key(id)).empty(),"invalid special inode content marker");
            if(n.symlink){auto data=j.get(content_key(id));target_components(forkfs::String(data.begin(),data.end()));}
            for(const auto& key:content.records())expected.insert(key);return;}
        need(directories.insert(id).second,"directory cycle or hardlink");uint64_t subdirs=0;
        auto pre=directory_prefix(id);
        for(const auto& key:j.keys(pre)) {
            auto name=key.substr(pre.size());valid_stored_entry_name(name);
            expected.insert(key);auto child=decode_id(j.get(key));++references[child];
            if(inode(j,child).directory)++subdirs;visit(child);
        }
        need(n.links==2+subdirs,"directory link count mismatch");
    };
    visit(root_id);
    for(const auto& [id,count]:references){auto n=inode(j,id);if(!n.directory)need(n.links==count,"file link count mismatch");}
    for(const auto& key:j.keys(prefix+"allocated/")) {
        auto id=key.substr((prefix+"allocated/").size());
        need(valid_id(id) && j.get(key).empty(),"invalid allocation record");expected.insert(key);
    }
    auto actual=j.keys(prefix);need(actual.size()==expected.size(),"orphan namespace records");
    for(const auto& key:actual)need(expected.contains(key),"unexpected namespace record");
}
}

void Namespace::verify_locked() const {
    const auto& journal=*container_.journal_;NamespaceView j(journal,view_,revision_);
    if(journal.is_leveldb())(void)j.references(); // Validate the full CoW tree before namespace traversal.
    verify_namespace(j);
    if(!revision_) {
        auto pre=history+"orphan/"+view_+"/";auto orphan_keys=journal.keys(pre);std::set<forkfs::String> checked;
        for(const auto& key:orphan_keys) {
            auto relative=key.substr(pre.size());need(relative.size()>=33 && valid_id(relative.substr(0,32)) && relative[32]=='/',"invalid orphan root");
            auto id=relative.substr(0,32);need(valid_orphan_field(relative.substr(33)),"invalid orphan field");
            if(!checked.insert(id).second)continue;
            auto count=container_.open_counts_.find({view_,id});need(count!=container_.open_counts_.end() && count->second>0,"orphan lacks an open handle");
            need(!j.contains(inode_key(id)),"orphan also appears in World tree");
            auto n=decode_inode(journal.get(orphan_prefix(view_,id)+"inode"),id,true);
            if(auto retained=retained_orphan(journal,orphan_prefix(view_,id))) {
                (void)retained->references();Xattrs(*retained,id).verify(n.xattrs);
                if(n.directory)need(n.links==2 && n.size==0 && !n.chunked && !retained->contains(content_key(id)) && retained->keys(directory_prefix(id)).empty(),"invalid orphan directory metadata");
                else {FileContent content(n,*retained);content.verify();
                    if(n.fifo||n.socket)need(!n.chunked && n.size==0 && retained->contains(content_key(id)) && retained->get(content_key(id)).empty(),"invalid orphan special inode content marker");
                    if(n.symlink){auto data=retained->get(content_key(id));target_components(forkfs::String(data.begin(),data.end()));}}
                auto fields=journal.keys(orphan_prefix(view_,id));need(fields.size()==2,"unexpected orphan tree record");continue;
            }
            if(n.directory)need(n.links==2 && n.size==0 && !n.chunked && !journal.contains(orphan_prefix(view_,id)+"content") && !journal.contains(orphan_prefix(view_,id)+"tree"),"invalid flat orphan directory metadata");
            else {FileContent content(n,journal,orphan_prefix(view_,id));content.verify();
                if(n.fifo||n.socket)need(!n.chunked && n.size==0 && journal.contains(orphan_prefix(view_,id)+"content") && journal.get(orphan_prefix(view_,id)+"content").empty(),"invalid orphan special inode content marker");
                if(n.symlink){auto data=journal.get(orphan_prefix(view_,id)+"content");target_components(forkfs::String(data.begin(),data.end()));}}
            Xattrs attributes(journal,orphan_prefix(view_,id));attributes.verify(n.xattrs);
            std::set<forkfs::String> fields;if(!n.directory){FileContent content(n,journal,orphan_prefix(view_,id));for(const auto& record:content.records())fields.insert(record);}for(const auto& record:attributes.records())fields.insert(record);fields.insert(orphan_prefix(view_,id)+"inode");
            for(const auto& record:journal.keys(orphan_prefix(view_,id)))need(fields.contains(record),"unexpected orphan record");
        }
    }
}
namespace {
forkfs::String merge_json_string(const forkfs::String& value) {
    constexpr char hex[] = "0123456789abcdef";
    forkfs::String result = "\"";
    for (unsigned char byte : value) {
        if (byte == '"' || byte == '\\') result += '\\';
        if (byte < 0x20) {
            result += "\\u00";
            result += hex[byte >> 4];
            result += hex[byte & 15];
        } else result += static_cast<char>(byte);
    }
    return result + '"';
}

bool revision_ancestor(const Journal& journal, const ObjectId& base, ObjectId revision) {
    std::set<ObjectId> visited;
    while (revision != ObjectId{}) {
        need(visited.insert(revision).second, "invalid merge ancestry cycle");
        if (revision == base) return true;
        auto record = journal.get_object(revision);
        need(record.size() == 80 && !memcmp(record.data(), "FFREV001", 8), "invalid merge revision");
        std::copy_n(record.data() + 40, revision.size(), revision.begin());
    }
    return false;
}

// Treat an inode and its file content, chunks, and xattrs as one merge unit.
forkfs::String merge_group(const forkfs::String& key) {
    need(key.starts_with(prefix), "invalid merge namespace key");
    auto relative = std::string_view(key).substr(prefix.size());
    for (auto kind : {"content/", "chunk/", "xattr/"}) {
        if (relative.starts_with(kind)) {
            auto id = relative.substr(std::strlen(kind), 32);
            if (valid_id(forkfs::String(id))) return inode_key(forkfs::String(id));
        }
    }
    return key;
}

using MergeInputs = std::array<NamespaceView::Map, 3>;
enum MergeSide { Base, Source, Target };

std::optional<InodeInfo> merge_directory(const Journal& journal, const forkfs::String& key,
                                         const MergeInputs& inputs) {
    if (!key.starts_with(prefix + "inode/")) return std::nullopt;
    auto read = [&](const NamespaceView::Map& records) -> std::optional<InodeInfo> {
        auto it = records.find(key);
        if (it == records.end()) return std::nullopt;
        auto node = decode_inode(journal.get_object(it->second), key.substr((prefix + "inode/").size()));
        if (!node.directory) return std::nullopt;
        return node;
    };
    auto base = read(inputs[Base]), source = read(inputs[Source]), target = read(inputs[Target]);
    if (!base || !source || !target) return std::nullopt;
    auto stable = [](InodeInfo node) {
        node.links = 2;
        node.modified_ns = node.changed_ns = 0;
        return encode(node);
    };
    if (stable(*base) != stable(*source) || stable(*base) != stable(*target)) return std::nullopt;
    auto other = [&](MergeSide side) {
        auto records = inputs[side];
        records.erase(key);
        return records;
    };
    if (other(Base) != other(Source) || other(Base) != other(Target)) return std::nullopt;
    target->modified_ns = std::max(target->modified_ns, source->modified_ns);
    target->changed_ns = std::max(target->changed_ns, source->changed_ns);
    return target;
}

forkfs::String merge_conflict(const forkfs::String& key) {
    auto relative = key.substr(prefix.size());
    if (relative.starts_with("inode/")) {
        return "{\"kind\":\"inode\",\"inode_id\":" + merge_json_string(relative.substr(6)) + "}";
    }
    if (relative.starts_with("entry/") && relative.size() > 39) {
        return "{\"kind\":\"entry\",\"parent_inode_id\":" + merge_json_string(relative.substr(6, 32))
            + ",\"name\":" + merge_json_string(relative.substr(39)) + "}";
    }
    return "{\"kind\":\"metadata\",\"record\":" + merge_json_string(relative) + "}";
}
}

forkfs::String Namespace::merge(const forkfs::String& base, const forkfs::String& source,
                             const std::optional<forkfs::String>& expected_token) {
    valid_view_name(view_);
    valid_view_name(base);
    valid_view_name(source);
    need(!revision_, "merge target must be a mutable World");
    std::lock_guard lock(container_.mutex_);
    auto& journal = *container_.journal_;
    need(journal.is_leveldb(), "merge requires a LevelDB repository");
    // Leave time in the host's three-second RPC window to commit and reply.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    auto check_budget = [&] {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::system_error(ETIMEDOUT, std::generic_category(), "merge preparation timed out");
        }
    };

    const auto head_key = history + "world/" + view_;
    const auto target_manifest = journal.contains(head_key)?hex_id(journal.root_object(head_key)):"flat";
    const auto base_id = journal.root_object(history + "revision/" + base);
    const auto source_id = journal.root_object(history + "revision/" + source);
    const auto fields = "FFMERGE01/" + container_.repository_id() + "/" + view_ + "/"
        + forkfs::to_string(journal.sequence()) + "/" + target_manifest + "/" + hex_id(base_id) + "/" + hex_id(source_id);
    const auto token = hex_id(Journal::object_id(Bytes(fields.begin(), fields.end())));
    if (expected_token && *expected_token != token) {
        throw std::system_error(ESTALE, std::generic_category(), "merge plan is stale");
    }
    if (expected_token) {
        for (const auto& [owner, count] : container_.open_counts_) {
            if (owner.first == view_ && count != 0) {
                throw std::system_error(EBUSY, std::generic_category(), "World has open file handles");
            }
        }
    }
    const auto target_base = journal.get(history + "base/" + view_);
    ObjectId target_base_id{};
    need(target_base.size() == target_base_id.size(), "invalid target merge base");
    std::copy(target_base.begin(), target_base.end(), target_base_id.begin());
    need(revision_ancestor(journal, base_id, source_id) && revision_ancestor(journal, base_id, target_base_id),
         "base checkpoint must be an ancestor of source checkpoint and target history");

    const auto base_manifest = revision_manifest(journal, base);
    const auto source_manifest = revision_manifest(journal, source);
    const auto response = "{\"world\":" + merge_json_string(view_) + ",\"base_revision_id\":\"" + hex_id(base_id)
        + "\",\"source_revision_id\":\"" + hex_id(source_id) + "\",\"target_manifest_id\":"
        + (target_manifest == "flat"?"null":"\"" + target_manifest + "\"");
    auto finish = [&](const forkfs::String& state, const forkfs::String& manifest = {}) {
        return response + ",\"state\":\"" + state + "\",\"token\":\"" + token + "\""
            + (manifest.empty()?"":",\"manifest_id\":\"" + manifest + "\"") + "}\n";
    };
    if (base_manifest == source_manifest || target_manifest == hex_id(source_manifest)) {
        return finish("unchanged", target_manifest == "flat"?"":target_manifest);
    }

    NamespaceView base_view(journal, base_manifest), source_view(journal, source_manifest), target_view(journal, view_);
    verify_namespace(source_view);
    check_budget();
    if (target_manifest == hex_id(base_manifest)) {
        auto result = finish(expected_token?"merged":"ready", hex_id(source_manifest));
        if (expected_token) journal.transact(journal.sequence(), {{head_key, std::nullopt, source_manifest}}, true);
        return result;
    }

    verify_namespace(base_view);
    check_budget();
    verify_namespace(target_view);
    check_budget();
    std::map<forkfs::String, MergeInputs> groups;
    auto group = [&](const NamespaceView::Map& refs, MergeSide side) {
        for (const auto& [key, id] : refs) groups[merge_group(key)][side].emplace(key, id);
    };
    const auto target = target_view.references();
    group(base_view.references(), Base);
    group(source_view.references(), Source);
    group(target, Target);
    auto candidate = target;
    std::set<forkfs::String> source_directory_edits, target_directory_edits;
    const auto entries = prefix + "entry/";
    for (const auto& [key, inputs] : groups) {
        if (key.starts_with(entries)) {
            auto directory = inode_key(key.substr(entries.size(), 32));
            if (inputs[Source] != inputs[Base]) source_directory_edits.insert(directory);
            if (inputs[Target] != inputs[Base]) target_directory_edits.insert(directory);
        }
    }
    std::map<forkfs::String, InodeInfo> directories;
    std::vector<forkfs::String> conflicts;
    for (const auto& [key, inputs] : groups) {
        check_budget();
        if (inputs[Source] == inputs[Base] || inputs[Source] == inputs[Target]) continue;
        if (inputs[Target] == inputs[Base]) {
            for (const auto& [record, id] : inputs[Target]) candidate.erase(record);
            candidate.insert(inputs[Source].begin(), inputs[Source].end());
        } else if (auto directory = source_directory_edits.contains(key) && target_directory_edits.contains(key)
                        ?merge_directory(journal, key, inputs):std::nullopt) {
            directories.emplace(key, *directory);
        } else {
            conflicts.push_back(merge_conflict(key));
            if (conflicts.size() == 32) break;
        }
    }
    auto conflict_result = [&] {
        auto result = response + ",\"state\":\"conflict\",\"conflicts\":[";
        for (size_t i = 0; i < conflicts.size(); ++i) {
            if (i) result += ',';
            result += conflicts[i];
        }
        if (conflicts.size() == 32) return result + "],\"conflicts_limited\":true}\n";
        return result + "]}\n";
    };
    if (!conflicts.empty()) return conflict_result();

    NamespaceView::Objects pending;
    try {
        NamespaceView proposed(journal, candidate, pending);
        for (auto& [key, directory] : directories) {
            directory.links = 2;
            for (const auto& entry : proposed.keys(directory_prefix(directory.id))) {
                auto child = decode_id(proposed.get(entry));
                if (inode(proposed, child).directory) {
                    link_capacity(directory.links);
                    ++directory.links;
                }
            }
            auto data = encode(directory);
            auto id = Journal::object_id(data);
            candidate[key] = id;
            pending.emplace(id, std::move(data));
        }
        verify_namespace(proposed);
    } catch (const std::system_error& error) {
        if (error.code() != std::error_code(EMLINK, std::generic_category())) throw;
        conflicts.push_back("{\"kind\":\"namespace\",\"detail\":" + merge_json_string(error.what()) + "}");
    } catch (const std::runtime_error& error) {
        conflicts.push_back("{\"kind\":\"namespace\",\"detail\":" + merge_json_string(error.what()) + "}");
    }
    check_budget();
    if (!conflicts.empty()) return conflict_result();

    NamespaceView::Changes changes;
    for (const auto& [key, id] : candidate) {
        auto previous = target.find(key);
        if (previous == target.end() || previous->second != id) changes.emplace(key, id);
    }
    for (const auto& [key, id] : target) if (!candidate.contains(key)) changes.emplace(key, std::nullopt);
    if (changes.empty()) return finish("unchanged", target_manifest == "flat"?"":target_manifest);

    auto plan = target_view.plan(changes, false, {}, container_.tree_height_cache_.get());
    const auto manifest_id = hex_id(Journal::object_id(plan.manifest));
    for (auto& data : plan.objects) {
        auto id = Journal::object_id(data);
        pending.try_emplace(id, std::move(data));
    }
    std::vector<Mutation> batch;
    size_t bytes = plan.manifest.size();
    for (auto& [id, data] : pending) {
        auto key = history + "object/" + hex_id(id);
        if (!journal.contains(key)) {
            bytes += data.size();
            batch.push_back({std::move(key), std::move(data)});
        }
    }
    need(batch.size() < 4096 && bytes <= 16 * 1024 * 1024, "merge exceeds atomic publication batch limit");
    check_budget();
    auto result = finish(expected_token?"merged":"ready", manifest_id);
    if (expected_token) {
        batch.push_back({head_key, std::move(plan.manifest)});
        journal.transact(journal.sequence(), batch, true);
    }
    return result;
}

const Container::OpenHandle& Namespace::find_handle(const forkfs::String& token) const {
    auto it=container_.handles_.find(token);if(it==container_.handles_.end())bad_handle("invalid or expired file handle");
    if(it->second.view!=view_ || it->second.revision!=revision_)bad_handle("file handle belongs to another view");return it->second;
}
forkfs::String Namespace::open(const forkfs::String& path,Access access) {return open(path,access,OpenOptions{});}
InodeInfo Namespace::stage_empty_file(const NamespaceView& view,InodeInfo& parent,const forkfs::String& key,
                                     uint32_t mode,Changes& changes) {
    auto id=new_id(view);
    auto file=created({id,false,mode,1,0,now(),now()});
    mutable_inode(parent);
    touch(parent);
    changes[inode_key(id)]=encode(file);
    changes[content_key(id)]=Bytes{};
    changes[allocated_key(id)]=Bytes{};
    changes[key]=id_bytes(id);
    changes[inode_key(parent.id)]=encode(parent);
    return file;
}
std::pair<InodeInfo,InodeInfo> Namespace::create_file_inode(
    const forkfs::String& parent_id,const forkfs::String& name,uint64_t mode) {
    need(valid_id(parent_id),"invalid inode identity");
    need(mode<=supported_mode_bits,"unsupported mode bits");
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    InodeInfo parent_info{};
    auto path=path_for_inode_locked(view,parent_id,&parent_info);
    need(parent_info.directory,"parent is not a directory");
    validate_mount_child_name(name);
    if(revision_)throw std::system_error(EROFS,std::generic_category(),"revision view is read-only");
    need(container_.journal_->is_leveldb(),"file handles require the LevelDB backend");
    need(container_.handles_.size()<4096,"file handle limit reached");
    append_mount_child_name(path,name);
    auto key=entry_key(parent_id,name);
    if(view.contains(key))throw std::system_error(EEXIST,std::generic_category(),"path already exists");
    Changes changes;
    auto file=stage_empty_file(view,parent_info,key,static_cast<uint32_t>(mode),changes);
    commit_changes(view,changes);
    remember_path(file.id,path);
    container_.compaction_cv_.notify_all();
    return {std::move(file),std::move(parent_info)};
}
void Namespace::validate_open_options(Access access,const OpenOptions& options) const {
    need(access==Access::Read || access==Access::Write || access==Access::ReadWrite,"invalid handle access mode");
    need(!options.exclusive || options.create,"exclusive open requires create");
    need(!options.truncate || access!=Access::Read,"truncate open requires writable access");
    need(!options.append || access!=Access::Read,"append open requires writable access");
    need(!options.symlink || (!options.create && !options.truncate && !options.append && !options.nofollow),"invalid symlink open options");
    need(!options.fifo || (access==Access::Read && !options.create && !options.exclusive && !options.truncate && !options.append && !options.positioned_append && !options.symlink),"invalid FIFO open options");
    need(!options.directory || (access==Access::Read && !options.create && !options.exclusive && !options.truncate && !options.append && !options.positioned_append && !options.fifo && !options.symlink),"invalid directory metadata open options");
    need(options.mode<=supported_mode_bits,"invalid creation mode");
    if(revision_ && (access!=Access::Read || options.create || options.truncate))throw std::system_error(EROFS,std::generic_category(),"revision view is read-only");
}
forkfs::String Namespace::open(const forkfs::String& path,Access access,const OpenOptions& options) {
    validate_open_options(access,options);
    std::lock_guard lock(container_.mutex_);auto& j=*container_.journal_;
    need(j.is_leveldb(),"file handles require the LevelDB backend");
    need(container_.handles_.size()<4096,"file handle limit reached");NamespaceView view(j,view_,revision_);
    Changes changes;forkfs::String id;InodeInfo resolved{};
    if(options.create) {
        auto p=parent(view,path,nullptr,false,true);bool exists=view.contains(p.key);
        if(exists && options.exclusive)throw std::system_error(EEXIST,std::generic_category(),"path already exists");
        if(exists) {
            auto raw=inode(view,decode_id(view.get(p.key)));
            if(options.nofollow && raw.symlink)throw std::system_error(ELOOP,std::generic_category(),"final symbolic link is forbidden");
            Parent destination;id=resolve(view,path,true,&destination,nullptr,true,&resolved);
            if(id.empty()){p=std::move(destination);exists=false;}
        }
        if(!exists) {
            auto parent_info=inode(view,p.id);
            id=stage_empty_file(view,parent_info,p.key,options.mode,changes).id;
        }
    } else {
        id=resolve(view,path,!(options.nofollow || options.symlink),nullptr,nullptr,true,&resolved);
    }
    return finish_open_locked(view,path,id,access,options,changes,changes.empty()?&resolved:nullptr);
}
forkfs::String Namespace::open_inode(const forkfs::String& id,Access access,bool positioned_append) {
    need(valid_id(id),"invalid inode identity");
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    InodeInfo resolved{};
    const auto path=path_for_inode_locked(view,id,&resolved);
    allocation_info(resolved,view);
    OpenOptions options;
    options.directory=resolved.directory;
    options.symlink=resolved.symlink;
    options.fifo=resolved.fifo;
    options.nofollow=!resolved.symlink;
    options.positioned_append=positioned_append;
    validate_open_options(access,options);
    need(container_.journal_->is_leveldb(),"file handles require the LevelDB backend");
    need(container_.handles_.size()<4096,"file handle limit reached");
    Changes changes;
    return finish_open_locked(view,path,id,access,options,changes,&resolved);
}
forkfs::String Namespace::finish_open_locked(const NamespaceView& view,const forkfs::String& path,const forkfs::String& id,
                                          Access access,const OpenOptions& options,Changes& changes,InodeInfo* existing) {
    if(existing){
        auto& n=*existing;
        if(options.nofollow && n.symlink)throw std::system_error(ELOOP,std::generic_category(),"final symbolic link is forbidden");
        if(n.socket)throw std::system_error(ENOTSUP,std::generic_category(),"socket descriptors are kernel managed");
        if(n.fifo && !options.fifo)throw std::system_error(ENOTSUP,std::generic_category(),"FIFO opens are kernel managed");
        if(options.fifo && !n.fifo)throw std::system_error(EINVAL,std::generic_category(),"FIFO metadata open requires a FIFO");
        if(options.directory && !n.directory)throw std::system_error(EINVAL,std::generic_category(),"directory metadata open requires a directory");
        if(!n.fifo && (access!=Access::Read || options.truncate || options.append))mutable_inode(n);
        if(n.directory && !options.directory)throw std::system_error(EISDIR,std::generic_category(),"cannot open directory as a file");need(!n.symlink || options.symlink,"symbolic link open is forbidden");
        if(n.flags&file_flag_append){
            if(options.truncate || (access!=Access::Read && !options.append && !options.positioned_append))non_append_inode(n);
        }
        if(options.truncate && n.size!=0){FileContent(n,view,&changes).resize(0);touch(n);changes[inode_key(id)]=encode(n);}
    }
    auto token=new_handle_token_locked(id);
    // Reserve runtime state before publication. Any failure rolls it back while
    // holding the same lock that protects create/truncate and inode pinning.
    container_.handles_.emplace(token,Container::OpenHandle{view_,id,revision_,access!=Access::Write,access!=Access::Read,options.append,std::make_shared<Container::Cursor>()});
    bool counted=false;
    try {
        if(!revision_){++container_.open_counts_[{view_,id}];counted=true;}
        commit_changes(view,changes);
    } catch(...) {
        if(counted){auto count=container_.open_counts_.find({view_,id});if(--count->second==0)container_.open_counts_.erase(count);}
        container_.handles_.erase(token);throw;
    }
    remember_path(id,path);container_.compaction_cv_.notify_all();return token;
}

forkfs::String Namespace::new_handle_token_locked(const forkfs::String& inode_id) const {
    // Handles are process-local, even when the underlying inode is persistent.
    for(int attempt=0;attempt<8;++attempt){
        auto token=random_hex_id();
        if(token!=inode_id && !container_.handles_.contains(token))return token;
    }
    throw std::runtime_error("file handle identity collision");
}
forkfs::String Namespace::dup(const forkfs::String& token) {
    std::lock_guard lock(container_.mutex_);auto info=find_handle(token);
    need(container_.handles_.size()<4096,"file handle limit reached");
    if(container_.journal_->requires_reopen())
        throw std::system_error(EIO,std::generic_category(),"storage requires reopen after write failure");
    auto result=new_handle_token_locked(info.inode);
    container_.handles_.emplace(result,info);
    try{if(!revision_)++container_.open_counts_[{view_,info.inode}];}catch(...){container_.handles_.erase(result);throw;}
    return result;
}
bool Namespace::try_lock(const forkfs::String& token,Lock mode) {return try_lock_range(token,mode,0,0);}
bool Namespace::try_lock_range(const forkfs::String& token,Lock mode,uint64_t start,uint64_t length) {
    need(mode==Lock::Shared || mode==Lock::Exclusive || mode==Lock::Unlock,"invalid lock mode");
    need(start<=INT64_MAX && (length==0 || length<=uint64_t(INT64_MAX)+1-start),"lock range exceeds signed offset space");
    auto end=length?start+length:uint64_t(INT64_MAX)+1;
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);
    unsigned char requested=mode==Lock::Shared?1:2;
    if(mode!=Lock::Unlock)for(const auto& [other_token,other]:container_.handles_) {
        if(other.cursor==info.cursor || other.view!=info.view || other.revision!=info.revision || other.inode!=info.inode)continue;
        for(const auto& range:other.cursor->locks)
            if(start<range.end && range.start<end && (requested==2 || range.mode==2))return false;
    }
    std::vector<Container::LockRange> next;
    for(const auto& range:info.cursor->locks) {
        if(start>=range.end || range.start>=end){next.push_back(range);continue;}
        if(range.start<start)next.push_back({range.start,start,range.mode});
        if(end<range.end)next.push_back({end,range.end,range.mode});
    }
    if(mode!=Lock::Unlock)next.push_back({start,end,requested});
    std::sort(next.begin(),next.end(),[](const auto& a,const auto& b){return a.start<b.start;});
    std::vector<Container::LockRange> normalized;
    for(const auto& range:next) {
        if(!normalized.empty() && normalized.back().end==range.start && normalized.back().mode==range.mode)normalized.back().end=range.end;
        else normalized.push_back(range);
    }
    need(normalized.size()<=128,"open description lock range limit reached");
    info.cursor->locks=std::move(normalized);return true;
}
uint64_t Namespace::seek(const forkfs::String& token,int64_t offset,Seek origin) {
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);uint64_t base=0;
    NamespaceView view(*container_.journal_,view_,revision_);
    auto id_key=inode_key(info.inode);
    bool linked=view.contains(id_key);
    auto opened_inode=linked?inode(view,info.inode):decode_inode(container_.journal_->get(orphan_prefix(view_,info.inode)+"inode"),info.inode,true);
    if(opened_inode.directory)throw std::system_error(ENOTSUP,std::generic_category(),"directory metadata handles do not support seeking");
    if(opened_inode.fifo||opened_inode.socket)throw std::system_error(ESPIPE,std::generic_category(),"special inode is not seekable");
    if(origin==Seek::Current)base=info.cursor->position;
    else if(origin==Seek::End)base=opened_inode.size;
    else need(origin==Seek::Set,"invalid seek origin");
    if(base>INT64_MAX)throw std::system_error(EOVERFLOW,std::generic_category(),"file position overflow");uint64_t result;
    if(offset<0){auto magnitude=uint64_t(-(offset+1))+1;if(magnitude>base)throw std::system_error(EINVAL,std::generic_category(),"negative file position");result=base-magnitude;}
    else {if(uint64_t(offset)>uint64_t(INT64_MAX)-base)throw std::system_error(EOVERFLOW,std::generic_category(),"file position overflow");result=base+uint64_t(offset);}
    info.cursor->position=result;return result;
}
Bytes Namespace::handle_read_next(const forkfs::String& token,uint64_t count) {
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);if(!info.readable)bad_handle("handle is not readable");
    auto data=read_handle_locked(info,info.cursor->position,count);info.cursor->position+=data.size();return data;
}
size_t Namespace::handle_write_next(const forkfs::String& token,const Bytes& value) {
    uint64_t next=0;std::shared_ptr<Container::Cursor> cursor;
    edit_handle(token,[&](FileContent& data,bool append) {
        const auto& info=find_handle(token);cursor=info.cursor;next=cursor->position;
        auto actual=append?data.size():next;if(!data.write(actual,value))return false;next=actual+value.size();return true;
    },[&]{cursor->position=next;});return value.size();
}

void Namespace::close(const forkfs::String& token) {
    std::lock_guard lock(container_.mutex_);auto info=find_handle(token);
    if(!info.revision) {
        auto count=container_.open_counts_.find({info.view,info.inode});need(count!=container_.open_counts_.end() && count->second>0,"invalid open count");
        if(count->second==1) {
            auto& j=*container_.journal_;auto pre=orphan_prefix(info.view,info.inode);
            if(j.contains(pre+"inode")){std::vector<Mutation> batch;for(const auto& key:j.keys(pre))batch.push_back({key,std::nullopt});j.transact(j.sequence(),batch);}
            container_.open_counts_.erase(count);
        } else --count->second;
    }
    container_.handles_.erase(token);
}
InodeInfo Namespace::handle_stat(const forkfs::String& token) const {
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);const auto& j=*container_.journal_;
    NamespaceView view(j,view_,revision_);auto key=inode_key(info.inode);
    if(auto record=view.get_if_present(key)){auto n=decode_inode(*record,info.inode);allocation_info(n,view);return n;}
    need(!revision_,"revision inode missing");auto pre=orphan_prefix(view_,info.inode);auto n=decode_inode(j.get(pre+"inode"),info.inode,true);
    if(n.directory)n.allocated_size=0;
    else if(auto retained=retained_orphan(j,pre))allocation_info(n,*retained);
    else n.allocated_size=FileContent(n,j,pre).allocated_bytes(*container_.allocation_cache_);
    return n;
}
InodeInfo Namespace::handle_mkdir(const forkfs::String& token,const forkfs::String& name,uint64_t mode) {
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);
    if(revision_)throw std::system_error(EROFS,std::generic_category(),"revision view is read-only");
    auto& journal=*container_.journal_;NamespaceView view(journal,view_,revision_);
    auto key=inode_key(info.inode);bool linked=view.contains(key);InodeInfo parent_inode;
    if(linked)parent_inode=inode(view,info.inode);
    else parent_inode=decode_inode(journal.get(orphan_prefix(view_,info.inode)+"inode"),info.inode,true);
    if(!parent_inode.directory)throw std::system_error(ENOTDIR,std::generic_category(),"parent is not a directory");
    if(!linked)throw std::system_error(ENOENT,std::generic_category(),"directory is no longer linked");
    if(name.size()>255)throw std::system_error(ENAMETOOLONG,std::generic_category(),"directory name exceeds 255 bytes");
    valid_stored_entry_name(name);need(mode<=supported_mode_bits,"invalid creation mode");
    auto child_key=entry_key(info.inode,name);
    if(view.contains(child_key))throw std::system_error(EEXIST,std::generic_category(),"path already exists");
    Changes changes;
    auto child=stage_directory(view,parent_inode,child_key,static_cast<uint32_t>(mode),changes);
    commit_changes(view,changes);return child;
}
Bytes Namespace::handle_read(const forkfs::String& token,uint64_t offset,uint64_t count) const {
    need(offset<=INT64_MAX,"file offset exceeds signed 64-bit range");
    std::lock_guard lock(container_.mutex_);const auto& info=find_handle(token);if(!info.readable)bad_handle("handle is not readable");
    return read_handle_locked(info,offset,count);
}
Bytes Namespace::read_handle_locked(const Container::OpenHandle& info,uint64_t offset,uint64_t count) const {
    const auto& j=*container_.journal_;
    auto view=read_view_locked();
    auto record=view.get_if_present(inode_key(info.inode));
    bool linked=record.has_value();
    forkfs::String pre;
    if(!linked){
        need(!revision_,"revision inode missing");
        pre=orphan_prefix(view_,info.inode);
        record=j.get(pre+"inode");
    }
    auto n=decode_inode(*record,info.inode,!linked);
    if(n.fifo||n.socket)throw std::system_error(ENOTSUP,std::generic_category(),"special inode has no byte stream");
    if(n.directory)throw std::system_error(EISDIR,std::generic_category(),"cannot read directory bytes");
    need(!n.symlink,"symbolic link handle forbids data I/O");
    if(linked)return FileContent(n,view).read(offset,count);
    if(auto retained=retained_orphan(j,pre))return FileContent(n,*retained).read(offset,count);
    return FileContent(n,j,pre).read(offset,count);
}
void Namespace::edit_handle(const forkfs::String& token,const std::function<bool(FileContent&,bool)>& edit,const std::function<void()>& committed) {
    need(!revision_,"revision view is read-only");
    std::lock_guard lock(container_.mutex_);NamespaceView view(*container_.journal_,view_,revision_);Changes changes;
    const auto& info=find_handle(token);if(!info.writable)bad_handle("handle is not writable");
    auto key=inode_key(info.inode);
    auto record=view.get_if_present(key);
    const bool linked=record.has_value();
    auto& j=*container_.journal_;
    forkfs::String pre;
    if(!linked){
        pre=orphan_prefix(view_,info.inode);
        record=j.get(pre+"inode");
    }
    auto n=decode_inode(*record,info.inode,!linked);
    if(n.fifo||n.socket)throw std::system_error(ENOTSUP,std::generic_category(),"special inode has no byte stream");if(n.directory)throw std::system_error(EBADF,std::generic_category(),"directory metadata handle is read only");need(!n.symlink,"symbolic link handle forbids data I/O");
    auto retained=linked?nullptr:retained_orphan(j,pre);
    FileContent data=retained?FileContent(n,*retained,&changes):linked?FileContent(n,view,&changes):FileContent(n,j,pre,&changes);
    if(retained) {
        if(edit(data,info.append)){touch(n);commit_orphan_changes(*retained,pre,n,changes);}
        if(committed)committed();return;
    }
    if(edit(data,info.append)){touch(n);changes[linked?key:pre+"inode"]=encode(n);}
    commit_changes(view,changes);if(committed)committed();
}
void Namespace::handle_write(const forkfs::String& token,uint64_t offset,const Bytes& value) {
    need(offset<=INT64_MAX,"file offset exceeds signed 64-bit range");
    edit_handle(token,[&](FileContent& data,bool append){return data.write(append?data.size():offset,value);});
}
void Namespace::handle_writeback(const forkfs::String& token,uint64_t offset,const Bytes& value) {
    need(offset<=INT64_MAX,"file offset exceeds signed 64-bit range");
    edit_handle(token,[&](FileContent& data,bool){return data.write(offset,value,true);});
}
uint64_t Namespace::handle_append(const forkfs::String& token,const Bytes& value) {
    uint64_t offset=0;edit_handle(token,[&](FileContent& data,bool){offset=data.size();return data.write(offset,value);});return offset;
}
void Namespace::handle_truncate(const forkfs::String& token,uint64_t size) {
    if(size>maximum_file_size)throw std::system_error(EFBIG,std::generic_category(),"file exceeds 1 TiB");
    edit_handle(token,[&](FileContent& data,bool){return data.resize(size);});
}
void Namespace::handle_punch_hole(const forkfs::String& token,uint64_t offset,uint64_t length) {
    need(offset<=INT64_MAX && length<=INT64_MAX,"invalid hole punch range");
    edit_handle(token,[&](FileContent& data,bool){return data.punch(offset,length);});
}
void Namespace::recover_orphans(Container& container) {
    // Previous-process handles have expired. Release retention roots, not objects.
    auto& j=*container.journal_;auto pre=history+"orphan/";auto keys=j.keys(pre);
    std::vector<Mutation> batch;
    for(const auto& key:keys) {
        auto relative=key.substr(pre.size());auto slash=relative.find('/');need(slash!=forkfs::String::npos,"invalid orphan root");
        auto world=relative.substr(0,slash);valid_view_name(world);relative=relative.substr(slash+1);
        need(relative.size()>=33 && valid_id(relative.substr(0,32)) && relative[32]=='/' &&
            (valid_orphan_field(relative.substr(33))),"invalid orphan root");
        batch.push_back({key,std::nullopt});
        if(batch.size()==4096){j.transact(j.sequence(),batch);batch.clear();}
    }
    if(!batch.empty())j.transact(j.sequence(),batch);
}

}

namespace forkfs {
void Namespace::remember_path(const forkfs::String& id,const forkfs::String& path) const noexcept {
    // Caller holds the repository mutex. An optional hint must never turn an
    // already committed operation into a failure if allocation is unavailable.
    try {
        Container::InodePathKey key{view_,revision_,id};auto& paths=container_.inode_paths_;
        auto existing=paths.find(key);
        if(existing!=paths.end()){
            auto& hint=existing->second;
            if(hint.path!=path){
                hint.verified_manifest.reset();
                hint.path=path;
            }
            return;
        }
        auto inserted=paths.emplace(key,Container::InodePathHint{path,std::nullopt}).first;
        try{container_.inode_path_order_.push_back(std::move(key));}catch(...){paths.erase(inserted);throw;}
        if(paths.size()>Container::maximum_inode_path_hints){paths.erase(container_.inode_path_order_.front());container_.inode_path_order_.pop_front();}
    }catch(...){} // Optimization only; resolution remains authoritative.
}
forkfs::String Namespace::path_for_inode(const forkfs::String& id) const {
    need(valid_id(id),"invalid inode identity");
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    return path_for_inode_locked(view,id);
}
InodeInfo Namespace::stat_inode(const forkfs::String& id) const {
    need(valid_id(id),"invalid inode identity");
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    InodeInfo result{};
    path_for_inode_locked(view,id,&result);
    allocation_info(result,view);
    return result;
}
InodeInfo Namespace::lookup_inode(const forkfs::String& parent_id,const forkfs::String& name) const {
    validate_mount_child_name(name);
    need(valid_id(parent_id),"invalid inode identity");
    std::lock_guard lock(container_.mutex_);
    auto view=read_view_locked();
    InodeInfo parent_info{};
    auto path=path_for_inode_locked(view,parent_id,&parent_info);
    need(parent_info.directory,"parent is not a directory");
    append_mount_child_name(path,name);
    auto entry=view.get_if_present(entry_key(parent_id,name));
    if(!entry)throw std::system_error(ENOENT,std::generic_category(),"path not found");
    auto result=inode(view,decode_id(*entry));
    allocation_info(result,view);
    remember_path(result.id,path);
    return result;
}
forkfs::String Namespace::path_for_inode_locked(const NamespaceView& view,const forkfs::String& id,
                                             InodeInfo* resolved_inode) const {
    auto hint=container_.inode_paths_.find({view_,revision_,id});
    if(hint!=container_.inode_paths_.end()){
        auto& cached=hint->second;
        if(cached.verified_manifest && cached.verified_manifest==view.manifest_id()){
            if(resolved_inode)*resolved_inode=inode(view,id);
            return cached.path;
        }
        try{
            // Directory RPCs append names within the raw path byte limit.
            // Keep directory hints on physical paths.
            bool followed_symlink=false;
            const auto& path=cached.path;
            bool canonical=path=="/" || (!path.ends_with('/') && path.find("//")==forkfs::String::npos &&
                path.find("/./")==forkfs::String::npos && path.find("/../")==forkfs::String::npos &&
                !path.ends_with("/.") && !path.ends_with("/.."));
            InodeInfo resolved{};
            if(canonical && resolve(view,path,false,nullptr,&followed_symlink,false,&resolved)==id &&
               (!resolved.directory || !followed_symlink)) {
                cached.verified_manifest=view.manifest_id();
                if(resolved_inode)*resolved_inode=std::move(resolved);
                return path;
            }
        }
        catch(const std::system_error& e){if(e.code()!=std::error_code(ELOOP,std::generic_category()))throw;}
        catch(const std::runtime_error& e){auto message=std::string_view(e.what());
            if(message!="path not found" && message!="path component is not a directory" &&
               message!="symlink expansion limit")throw;
        }
        // Rename, link removal, ancestor symlink retargeting and path reuse can
        // stale a hint. Fall back without changing the inode identity requested.
    }
    struct PendingPath {forkfs::String inode,path;bool too_long;};
    // Keep overlong branches in the walk without retaining unbounded path strings.
    std::vector<PendingPath> pending{{root(view),"/",false}};std::set<forkfs::String> visited;bool found_too_long=false;
    while(!pending.empty()) {
        auto entry=std::move(pending.back());pending.pop_back();auto& current=entry.inode;
        // A file may have a short hardlink alias elsewhere, so defer the error.
        if(current==id){
            if(!entry.too_long){
                if(resolved_inode)
                    need(resolve(view,entry.path,false,nullptr,nullptr,true,resolved_inode)==id,"invalid inode reference");
                remember_path(id,entry.path);
                return entry.path;
            }
            found_too_long=true;
        }
        if(!inode(view,current).directory)continue;
        need(visited.insert(current).second,"invalid directory cycle or hardlink");
        auto pre=directory_prefix(current);
        for(const auto& key:view.keys(pre)) {
            auto name=key.substr(pre.size());auto child=decode_id(view.get(key));
            auto separator=entry.path=="/"?size_t(0):size_t(1);
            bool too_long=entry.too_long || entry.path.size()+separator>4096 || name.size()>4096-entry.path.size()-separator;
            if(too_long)pending.push_back({std::move(child),{},true});
            else {auto next=entry.path=="/"?entry.path+name:entry.path+"/"+name;pending.push_back({std::move(child),std::move(next),false});}
        }
    }
    if(found_too_long)throw std::runtime_error("path exceeds mount protocol limit");
    throw std::runtime_error("inode is no longer linked");
}
}
