#include "rpc.h"
#include "namespace.h"
#include "remote_revision_provider.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace forkfs {
namespace {
constexpr size_t limit=1024*1024,header=12;
using Clock=std::chrono::steady_clock;
void need(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
uint32_t u32(const forkfs::String& b,size_t at){
    need(at<=b.size() && b.size()-at>=4,"truncated RPC integer");uint32_t n=0;
    for(unsigned i=0;i<4;++i)n|=uint32_t(static_cast<unsigned char>(b[at+i]))<<(8*i);return n;
}
void put32(forkfs::String& b,uint32_t n){for(unsigned i=0;i<4;++i)b+=static_cast<char>(n>>(8*i));}
forkfs::String response(uint32_t code,std::string_view value){
    need(value.size()<=limit-4,"RPC payload exceeds 1 MiB");
    forkfs::String result;
    result.reserve(header+4+value.size());
    result+="FFRSP001";
    put32(result,static_cast<uint32_t>(value.size()+4));
    put32(result,code);
    result+=value;
    return result;
}
std::vector<forkfs::String> decode(const forkfs::String& b){
    size_t at=header;auto count=u32(b,at);at+=4;need(count>0 && count<=16,"RPC requires 1..16 fields");
    std::vector<forkfs::String> result;
    result.reserve(count);
    for(uint32_t i=0;i<count;++i){auto n=u32(b,at);at+=4;need(n<=b.size()-at,"truncated RPC field");result.push_back(b.substr(at,n));at+=n;}
    need(at==b.size(),"trailing RPC bytes");return result;
}
uint64_t number(const forkfs::String& text,int base=10){
    uint64_t value=0;auto parsed=std::from_chars(text.data(),text.data()+text.size(),value,base);
    need(parsed.ec==std::errc{} && parsed.ptr==text.data()+text.size(),"invalid file offset/count");return value;
}
uint32_t parse_file_flags(const forkfs::String& text){
    auto flags=number(text);
    if(flags>UINT32_MAX || (flags&~uint64_t(supported_file_flags)))throw RpcError(ENOTSUP,"unsupported file flags");
    return static_cast<uint32_t>(flags);
}
int64_t signed_number(const forkfs::String& text){
    int64_t value=0;auto parsed=std::from_chars(text.data(),text.data()+text.size(),value);
    need(parsed.ec==std::errc{} && parsed.ptr==text.data()+text.size(),"invalid signed offset");return value;
}
forkfs::String names(const std::vector<forkfs::String>& values){forkfs::String out;for(const auto& s:values)out+=s+'\n';return out;}
forkfs::String quoted(const forkfs::String& value){
    forkfs::String out="\"";static constexpr char hex[]="0123456789abcdef";
    for(unsigned char c:value){if(c=='\"' || c=='\\')out+='\\';if(c<0x20){out+="\\u00";out+=hex[c>>4];out+=hex[c&15];}else out+=static_cast<char>(c);}return out+"\"";
}
forkfs::String hex_encode(std::string_view value){
    static constexpr char hex[]="0123456789abcdef";
    forkfs::String out;out.reserve(value.size()*2);
    for(unsigned char c:value){out+=hex[c>>4];out+=hex[c&15];}
    return out;
}
void append_inode_json(forkfs::String& out,const InodeInfo& n){
    auto integer=[&](std::string_view field,uint64_t value){
        char digits[std::numeric_limits<uint64_t>::digits10+1];
        const auto end=std::to_chars(digits,digits+sizeof(digits),value).ptr;
        out+=field;
        out.append(digits,end);
    };
    out+="{\"inode_id\":\"";
    out+=n.id;
    out+="\",\"directory\":";
    out+=n.directory?"true":"false";
    out+=",\"symlink\":";
    out+=n.symlink?"true":"false";
    out+=",\"fifo\":";
    out+=n.fifo?"true":"false";
    out+=",\"socket\":";
    out+=n.socket?"true":"false";
    integer(",\"mode\":",n.mode);
    integer(",\"links\":",n.links);
    integer(",\"size\":",n.size);
    integer(",\"allocated_size\":",n.allocated_size);
    integer(",\"flags\":",n.flags);
    integer(",\"modified_ns\":",n.modified_ns);
    integer(",\"changed_ns\":",n.changed_ns);
    integer(",\"accessed_ns\":",n.accessed_ns);
    integer(",\"birth_ns\":",n.birth_ns);
    out+='}';
}
forkfs::String inode_json(const InodeInfo& n){
    forkfs::String out;
    out.reserve(320);
    append_inode_json(out,n);
    return out;
}
forkfs::String random_token(){
    unsigned char bytes[16];
#ifdef __APPLE__
    arc4random_buf(bytes,sizeof(bytes));
#else
    int fd=open("/dev/urandom",O_RDONLY|O_CLOEXEC);need(fd>=0,"session entropy unavailable");
    size_t done=0;
    while(done<sizeof(bytes)) {
        auto n=read(fd,bytes+done,sizeof(bytes)-done);
        if(n<0 && errno==EINTR)continue;
        if(n<=0){close(fd);throw std::runtime_error("session entropy unavailable");}done+=n;
    }
    close(fd);
#endif
    return hex_encode(std::string_view(reinterpret_cast<const char*>(bytes),sizeof(bytes)));
}
struct OwnedHandle {forkfs::String view;bool revision;};
struct OwnedDirectory {forkfs::String view;bool revision;Namespace::DirectoryCursor cursor;};
struct Session {
    std::chrono::milliseconds lease;Clock::time_point deadline;bool closing=false;
    std::map<forkfs::String,OwnedHandle> handles;
    std::optional<OwnedHandle> mount;
    std::map<forkfs::String,OwnedDirectory> directories;
};
class Sessions {
public:
    explicit Sessions(Container& store):store_(store){}
    forkfs::String create(uint64_t lease){
        need(lease>=100 && lease<=300000,"session lease must be 100..300000 ms");
        need(values_.size()<128,"session limit reached");auto token=random_token();
        while(values_.contains(token))token=random_token();
        auto duration=std::chrono::milliseconds(lease);
        values_.emplace(token,Session{duration,Clock::now()+duration,false,{},{},{}});return token;
    }
    Session& acquire(const forkfs::String& token){
        auto it=values_.find(token);need(it!=values_.end() && !it->second.closing && Clock::now()<it->second.deadline,"invalid or expired session");
        it->second.deadline=Clock::now()+it->second.lease;return it->second;
    }
    void close(const forkfs::String& token){
        auto it=values_.find(token);need(it!=values_.end(),"invalid or expired session");auto& session=it->second;session.closing=true;
        while(!session.handles.empty()){
            auto h=session.handles.begin();Namespace fs(store_,h->second.view,h->second.revision);
            fs.close(h->first);session.handles.erase(h);
        }
        values_.erase(it);
    }
    void expire(){
        std::vector<forkfs::String> dead;
        for(const auto& [token,s]:values_)if(s.closing || Clock::now()>=s.deadline)dead.push_back(token);
        for(const auto& token:dead)cleanup(token);
    }
    void mount_acquire(const forkfs::String& token,const forkfs::String& view,bool revision) {
        auto& selected=acquire(token);
        if(selected.mount)need(selected.mount->view==view && selected.mount->revision==revision,"invalid mount view");
        if(!revision)for(const auto& [other,s]:values_)if(other!=token) {
            need(!s.mount || s.mount->revision || s.mount->view!=view,"mount view is busy");
            for(const auto& [h,owner]:s.handles)need(owner.revision || owner.view!=view,"mount view has outstanding handles");
        }
        selected.mount=OwnedHandle{view,revision};
    }
    void mount_require(const forkfs::String& token,const forkfs::String& view,bool revision) {
        auto& s=acquire(token);need(s.mount && s.mount->view==view && s.mount->revision==revision,"invalid mount view/session");
    }
    void authorize(const forkfs::String& token,const forkfs::String& view,bool revision,bool writes) const {
        if(!writes || revision)return;
        for(const auto& [other,s]:values_)if(other!=token && s.mount && !s.mount->revision && s.mount->view==view)
            throw RpcError(EBUSY,"World is exclusively leased to a mounted filesystem");
    }
    void require_unmounted(const forkfs::String& view) const {
        for(const auto& [token,s]:values_)if(s.mount && !s.mount->revision && s.mount->view==view)
            throw RpcError(EBUSY,"World restore requires an unmounted filesystem");
    }
    void require_idle_world(const forkfs::String& view) const {
        for (const auto& [token, session] : values_) {
            if (session.mount && !session.mount->revision && session.mount->view == view) {
                throw RpcError(EBUSY, "World has an active mount");
            }
            for (const auto& [cursor, owner] : session.directories) {
                if (!owner.revision && owner.view == view) {
                    throw RpcError(EBUSY, "World has an open directory cursor");
                }
            }
        }
    }
    void require_idle_revision(const forkfs::String& view) const {
        for (const auto& [token, session] : values_) {
            if (session.mount && session.mount->revision && session.mount->view == view) {
                throw RpcError(EBUSY, "revision has an active mount");
            }
            for (const auto& [cursor, owner] : session.directories) {
                if (owner.revision && owner.view == view) {
                    throw RpcError(EBUSY, "revision has an open directory cursor");
                }
            }
        }
    }
    size_t directory_count() const {size_t n=0;for(const auto& [token,s]:values_)n+=s.directories.size();return n;}
    void shutdown(){
        std::vector<forkfs::String> pending;pending.reserve(values_.size());
        for(const auto& [token,s]:values_)pending.push_back(token);
        for(const auto& token:pending)cleanup(token);
    }
private:
    void cleanup(const forkfs::String& token){
        try{close(token);}
        catch(const std::exception&){if(!store_.requires_reopen())throw;}
    }
    Container& store_;std::map<forkfs::String,Session> values_;
};
struct Activity {
    Session* session;
    ~Activity(){if(session && !session->closing)session->deadline=Clock::now()+session->lease;}
};
forkfs::String dispatch(Container& store,Sessions& sessions,std::vector<forkfs::String> args){
    auto op=args[0];forkfs::String view="main";bool revision=false;
    size_t count=2;
    if(op=="fs-mkfifo" || op=="fs-mksocket")count=args.size()>=3 && args[2]!="--world" && args[2]!="--revision" && args[2]!="--session"?3:2;
    if(op=="status" || op=="storage-profile" || op=="gc-status" || op=="gc-step" || op=="gc-cancel" || op=="fs-init" || op=="fs-check" || op=="fs-worlds" || op=="fs-revisions" || op=="fs-compact" || op=="fs-volume-name")count=1;
    if(op=="gc-run")count=args.size()==5?5:1;
    if(op=="gc-start" || op=="gc-begin")count=args.size()==6?6:1;
    if(op=="fs-write" || op=="fs-save" || op=="fs-clone-file" || op=="fs-rename" || op=="fs-rename-excl" || op=="fs-exchange" || op=="fs-link" || op=="fs-fork" || op=="fs-restore" || op=="fs-append" || op=="fs-truncate" || op=="fs-open" || op=="fs-happend" || op=="fs-htruncate" || op=="fs-hread-next" || op=="fs-hwrite-next" || op=="fs-symlink" || op=="fs-chmod" || op=="fs-lchmod" || op=="fs-setmtime" || op=="fs-hchmod" || op=="fs-hsetmtime" || op=="fs-dir-page" || op=="fs-dir-entries" || op=="fs-hlock")count=3;
    if(op=="fs-read-at" || op=="fs-write-at" || op=="fs-hread" || op=="fs-hwrite" || op=="fs-hwriteback" || op=="inode-hwriteback-stat" || op=="fs-hseek" || op=="fs-hrange-lock" || op=="fs-punch-hole" || op=="fs-hpunch-hole")count=4;
    if(op=="fs-hmkdir" || op=="fs-hmkdir-attrs")count=4;
    if(op=="fs-history")count=4;
    if(op=="fs-discard" || op=="fs-forget-revision")count=3;
    if(op=="fs-forget-revision-plan")count=2;
    if(op=="fs-merge-plan")count=4;
    if(op=="fs-merge")count=5;
    if(op=="inode-root" || op=="inode-sync" || op=="inode-space" || op=="fs-sync")count=1;
    if(op=="inode-stat" || op=="inode-dir-open" || op=="inode-readlink" || op=="inode-readlink-attrs")count=2;
    if(op=="inode-lookup" || op=="inode-open")count=3;
    if(op=="inode-create" || op=="inode-create-file" || op=="inode-mkdir" || op=="inode-mkdir-attrs" || op=="inode-symlink" || op=="inode-symlink-attrs" || op=="inode-link" || op=="inode-link-attrs")count=4;
    if(op=="inode-mkfifo" || op=="inode-mkfifo-attrs")count=4;
    if(op=="inode-mksocket" || op=="inode-mksocket-attrs")count=4;
    if(op=="inode-remove" || op=="fs-diff")count=5;
    if(op=="inode-remove-attrs")count=6;
    if(op=="inode-setattr")count=6;
    if(op=="inode-setattr-times")count=8;
    if(op=="fs-settimes" || op=="fs-lsettimes" || op=="fs-hsettimes")count=5;
    if(op=="inode-rename")count=7;
    if(op=="inode-rename-attrs")count=8;
    if(op=="fs-xattr-get" || op=="fs-xattr-remove" || op=="fs-hxattr-get" || op=="fs-hxattr-remove" || op=="fs-hxattr-remove-attrs" || op=="inode-xattr-get" || op=="inode-xattr-remove" || op=="inode-xattr-remove-attrs")count=3;
    if(op=="fs-xattr-set" || op=="fs-hxattr-set" || op=="fs-hxattr-set-attrs" || op=="inode-xattr-set" || op=="inode-xattr-set-attrs")count=5;
    if(op=="inode-setattr-flags")count=9;
    if(op=="fs-setflags" || op=="fs-lsetflags" || op=="fs-hsetflags")count=3;
    if(op=="inode-seek-region")count=5;
    if(op=="fs-seek-region" || op=="fs-hseek-region")count=4;
    uint32_t creation_mode=0644;
    forkfs::String session_token;bool selected_view=false;
    while(args.size()>=count+2) {
        const auto& selector=args[args.size()-2];const auto& value=args.back();
        if(selector=="--world" || selector=="--revision") {
            need((op.starts_with("fs-") || op.starts_with("inode-")) && !selected_view,"invalid or duplicate view selector");
            view=value;revision=selector=="--revision";selected_view=true;
        } else if(selector=="--session") {
            need(!op.starts_with("session-") && session_token.empty(),"invalid or duplicate session selector");
            need(!value.empty(),"empty session token");session_token=value;
        } else break;
        args.resize(args.size()-2);
    }
    need(args.size()==count,"invalid RPC command arguments");
    if(op=="fs-set-volume-name" && args[1].find('\0')!=args[1].npos)throw RpcError(EINVAL,"NUL in volume name");
    need((op!="fs-diff" && op!="fs-history") || !selected_view,"invalid view selector for revision query");
    for(size_t i=0;i<args.size();++i) {
        const bool binary=((op=="fs-xattr-set" || op=="fs-hxattr-set" || op=="fs-hxattr-set-attrs" || op=="inode-xattr-set" || op=="inode-xattr-set-attrs") && i==4) ||
                          ((op=="fs-write" || op=="fs-save" || op=="fs-append" || op=="fs-happend" || op=="fs-hwrite-next") && i==2) ||
                          ((op=="fs-write-at" || op=="fs-hwrite" || op=="fs-hwriteback" || op=="inode-hwriteback-stat") && i==3);
        if(!binary && args[i].find('\0')!=forkfs::String::npos)throw RpcError(EINVAL,"NUL in RPC argument");
    }
    if(op=="session-open") {
        auto lease=number(args[1]);auto token=sessions.create(lease);
        return "{\"session\":\""+token+"\",\"lease_ms\":"+forkfs::to_string(lease)+"}\n";
    }
    if(op=="session-keepalive"){sessions.acquire(args[1]);if(store.requires_reopen())throw RpcError(EIO,"storage requires reopen after write failure");return store.status();}
    if(op=="session-close"){sessions.acquire(args[1]);sessions.close(args[1]);return store.status();}
    if (op == "fs-merge-plan" || op == "fs-merge") {
        need(!selected_view && session_token.empty(), "merge takes explicit World and checkpoint names");
        if (op == "fs-merge-plan") return Namespace(store, args[1]).merge(args[2], args[3]);
        need(args[4].size() == 64 && std::all_of(args[4].begin(), args[4].end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }), "invalid merge token");
        sessions.require_idle_world(args[1]);
        return Namespace(store, args[1]).merge(args[2], args[3], args[4]);
    }
    if (op == "fs-discard-plan" || op == "fs-discard") {
        need(!selected_view && session_token.empty(), "discard takes explicit World names without selectors");
        Namespace fs(store);
        if (op == "fs-discard-plan") return fs.discard_plan(args[1]);
        need(args[2].size() == 64 && std::all_of(args[2].begin(), args[2].end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }), "invalid discard token");
        // The dispatcher is serial, so no RPC can open the view before the commit.
        sessions.require_idle_world(args[1]);
        return fs.drop_world(args[1], args[2]);
    }
    if (op == "fs-forget-revision-plan" || op == "fs-forget-revision") {
        need(!selected_view && session_token.empty(), "forget-revision takes explicit revision names without selectors");
        Namespace fs(store);
        if (op == "fs-forget-revision-plan") return fs.forget_revision_plan(args[1]);
        need(args[2].size() == 64 && std::all_of(args[2].begin(), args[2].end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }), "invalid forget-revision token");
        sessions.require_idle_revision(args[1]);
        return fs.forget_revision(args[1], args[2]);
    }
    if (op == "gc-status" || op == "gc-run" || op == "gc-start" || op == "gc-begin" || op == "gc-step" || op == "gc-cancel") {
        need(!selected_view && session_token.empty(), "GC commands do not take view or session selectors");
        if (op == "gc-status") return store.gc_status().to_json();
        if (op == "gc-step") return store.gc_step().to_json();
        if (op == "gc-cancel") return store.gc_cancel().to_json();
        GcOptions opts;
        auto parse_compact = [&](const forkfs::String& text) {
            need(text == "0" || text == "1", "GC compact flag must be 0 or 1");
            return text == "1";
        };
        if (op == "gc-run") {
            if (args.size() == 5) {
                opts.mark_budget = static_cast<size_t>(number(args[1]));
                opts.scan_budget = static_cast<size_t>(number(args[2]));
                opts.sweep_batch_size = static_cast<size_t>(number(args[3]));
                opts.compact = parse_compact(args[4]);
            }
            return store.gc_run(opts).to_json();
        }
        if (op == "gc-start") {
            if (args.size() == 6) {
                opts.mark_budget = static_cast<size_t>(number(args[1]));
                opts.scan_budget = static_cast<size_t>(number(args[2]));
                opts.sweep_batch_size = static_cast<size_t>(number(args[3]));
                opts.compact = parse_compact(args[4]);
                opts.pace_ms = static_cast<uint32_t>(number(args[5]));
            }
            return store.trigger_gc(opts).to_json();
        }
        if (args.size() == 6) {
            opts.mark_budget = static_cast<size_t>(number(args[1]));
            opts.scan_budget = static_cast<size_t>(number(args[2]));
            opts.sweep_batch_size = static_cast<size_t>(number(args[3]));
            opts.compact = parse_compact(args[4]);
            opts.max_live_bytes = static_cast<size_t>(number(args[5]));
        }
        return store.gc_start(opts).to_json();
    }
    bool handle_op=op=="fs-open" || op=="fs-close" || op=="fs-dup" || op=="inode-hwriteback-stat" || (op.starts_with("fs-h") && op!="fs-history");
    bool dir_op=op.starts_with("fs-dir-");
    need(!(handle_op || dir_op || op.starts_with("inode-")) || !session_token.empty(),"handle operations require --session TOKEN");
    Activity activity{session_token.empty()?nullptr:&sessions.acquire(session_token)};
    auto require_owned_handle=[&](const forkfs::String& handle) {
        if(!activity.session->handles.contains(handle))throw RpcError(EBADF,"handle belongs to another session or is closed");
    };
    if(handle_op && op!="fs-open")require_owned_handle(args[1]);
    if(dir_op && op!="fs-dir-open") {
        auto i=activity.session->directories.find(args[1]);need(i!=activity.session->directories.end(),"invalid directory cursor/session");
        need(i->second.view==view && i->second.revision==revision,"directory cursor belongs to another view");
    }
    if(op=="status")return store.status();
    if(op=="storage-profile")return store.storage_profile();
    static const std::set<forkfs::String> reads{"fs-volume-name","fs-seek-region","fs-hseek-region","inode-seek-region","inode-readlink-attrs","fs-xattr-get","fs-xattr-list","fs-hxattr-get","fs-hxattr-list","inode-xattr-get","inode-xattr-list","fs-history","fs-diff","fs-cat","fs-read-at","fs-ls","fs-stat","fs-lstat","fs-readlink","fs-check","fs-worlds","fs-revisions","fs-snapshot","fs-fork",
        "fs-hstat","fs-hread","fs-hread-next","fs-hseek","fs-close","fs-dup","fs-hlock","fs-hrange-lock","fs-dir-open","fs-dir-page","fs-dir-entries","fs-dir-rewind","fs-dir-close"};
    sessions.authorize(session_token,view,revision,!reads.contains(op));
    if(op.starts_with("inode-") && op!="inode-root")sessions.mount_require(session_token,view,revision);
    Namespace fs(store,view,revision);
    if(op=="fs-hmkdir") {
        return inode_json(fs.handle_mkdir(args[1],args[2],number(args[3])))+"\n";
    }
    if(op=="fs-hmkdir-attrs") {
        auto created=fs.handle_mkdir(args[1],args[2],number(args[3]));
        auto parent=fs.handle_stat(args[1]);
        return "{\"inode\":"+inode_json(created)+",\"parent\":"+inode_json(parent)+"}\n";
    }
    if(op=="inode-hwriteback-stat") {
        fs.handle_writeback(args[1],number(args[2]),std::vector<unsigned char>(args[3].begin(),args[3].end()));
        return inode_json(fs.handle_stat(args[1]))+"\n";
    }
    // RPC dispatch is serial. Resolve inode identities and mutate under the same
    // dispatch turn; another RPC cannot retarget the path between these steps.
    auto child=[&](const forkfs::String& parent,const forkfs::String& name) {
        need(!name.empty() && name!="." && name!=".." && name.find('/')==name.npos,"invalid mount name");
        auto path=fs.path_for_inode(parent);need(fs.lstat(path).directory,"parent is not a directory");
        return path=="/"?path+name:path+"/"+name;
    };
    if(op=="inode-root") {
        need(store.storage_engine()=="leveldb","mount requires LevelDB");
        auto root_info=fs.lstat("/");auto cursor=fs.open_directory("/");(void)fs.read_directory(cursor,1);sessions.mount_acquire(session_token,view,revision);
        return "{\"inode\":"+inode_json(root_info)+",\"repository\":"+quoted(store.repository_id())+
            ",\"uid\":"+forkfs::to_string(geteuid())+",\"gid\":"+forkfs::to_string(getegid())+"}\n";
    }
    const bool set_inode_xattr=op=="inode-xattr-set" || op=="inode-xattr-set-attrs";
    if(set_inode_xattr || op=="inode-xattr-remove" || op=="inode-xattr-remove-attrs") {
        InodeInfo result{};
        auto* attributes=op.ends_with("-attrs")?&result:nullptr;
        if(set_inode_xattr){
            auto policy=Namespace::xattr_policy(args[3]);std::vector<unsigned char> value(args[4].begin(),args[4].end());
            fs.set_xattr_inode(args[1],args[2],value,policy,attributes);
        } else {
            fs.remove_xattr_inode(args[1],args[2],attributes);
        }
        return attributes?inode_json(result)+"\n":store.status();
    }
    if(op=="fs-hxattr-set-attrs" || op=="fs-hxattr-remove-attrs") {
        if(op=="fs-hxattr-set-attrs"){
            auto policy=Namespace::xattr_policy(args[3]);std::vector<unsigned char> value(args[4].begin(),args[4].end());
            fs.handle_set_xattr(args[1],args[2],value,policy);
        } else {
            fs.handle_remove_xattr(args[1],args[2]);
        }
        return inode_json(fs.handle_stat(args[1]))+"\n";
    }
    if(op=="inode-seek-region" || op=="fs-seek-region" || op=="fs-hseek-region") {
        need(args[3]=="data" || args[3]=="hole","invalid seek region");auto offset=number(args[2]);uint64_t result;
        if(op=="inode-seek-region" && args[4]!="-"){
            const auto& handle=args[4];require_owned_handle(handle);
            need(fs.handle_stat(handle).id==args[1],"invalid inode/handle pairing");result=fs.handle_seek_region(handle,offset,args[3]=="data");
        } else if(op=="fs-hseek-region")result=fs.handle_seek_region(args[1],offset,args[3]=="data");
        else result=fs.seek_region(op=="inode-seek-region"?fs.path_for_inode(args[1]):args[1],offset,args[3]=="data");
        return "{\"offset\":"+forkfs::to_string(result)+"}";
    }
    if(op=="fs-volume-name")return "{\"name\":"+quoted(fs.volume_name())+"}\n";
    if(op=="fs-set-volume-name"){fs.set_volume_name(args[1]);return "{\"name\":"+quoted(fs.volume_name())+"}\n";}
    if(op=="inode-space")return store.space_json();
    if(op=="inode-sync" || op=="fs-sync") {
        if(store.requires_reopen())throw RpcError(EIO,"storage requires reopen after write failure");
        store.sync();
        return store.status();
    }
    if(op=="inode-readlink")return fs.readlink_inode(args[1]);
    if(op=="inode-readlink-attrs") {
        InodeInfo info{};
        auto target=fs.readlink_inode(args[1],&info);
        return "{\"target_hex\":\""+hex_encode(target)+"\",\"inode\":"+inode_json(info)+"}\n";
    }
    if(op=="inode-create-file") {
        auto [created,parent]=fs.create_file_inode(args[1],args[2],number(args[3]));
        return "{\"inode\":"+inode_json(created)+",\"parent\":"+inode_json(parent)+"}\n";
    }
    if(op=="inode-mkdir" || op=="inode-mkdir-attrs") {
        auto [created,parent]=fs.mkdir_inode(args[1],args[2],number(args[3]));
        if(op=="inode-mkdir")return inode_json(created);
        return "{\"inode\":"+inode_json(created)+",\"parent\":"+inode_json(parent)+"}\n";
    }
    if(op=="inode-mkfifo-attrs" || op=="inode-mksocket-attrs") {
        auto parent_path=fs.path_for_inode(args[1]);need(fs.lstat(parent_path).directory,"parent is not a directory");
        need(!args[2].empty() && args[2]!="." && args[2]!=".." && args[2].find('/')==args[2].npos,"invalid mount name");
        auto path=parent_path=="/"?parent_path+args[2]:parent_path+"/"+args[2];
        auto mode=number(args[3]);need(mode<=supported_mode_bits,"unsupported mode bits");
        if(op=="inode-mkfifo-attrs")fs.mkfifo(path,static_cast<uint32_t>(mode));
        else fs.mksocket(path,static_cast<uint32_t>(mode));
        return "{\"inode\":"+inode_json(fs.lstat(path))+",\"parent\":"+inode_json(fs.lstat(parent_path))+"}\n";
    }
    if(op=="inode-symlink-attrs") {
        auto parent_path=fs.path_for_inode(args[1]);need(fs.lstat(parent_path).directory,"parent is not a directory");
        need(!args[2].empty() && args[2]!="." && args[2]!=".." && args[2].find('/')==args[2].npos,"invalid mount name");
        auto path=parent_path=="/"?parent_path+args[2]:parent_path+"/"+args[2];
        fs.symlink(args[3],path);
        return "{\"inode\":"+inode_json(fs.lstat(path))+",\"parent\":"+inode_json(fs.lstat(parent_path))+"}\n";
    }
    if(op=="inode-link-attrs") {
        auto source=fs.path_for_inode(args[1]);
        auto parent_path=fs.path_for_inode(args[2]);need(fs.lstat(parent_path).directory,"parent is not a directory");
        need(!args[3].empty() && args[3]!="." && args[3]!=".." && args[3].find('/')==args[3].npos,"invalid mount name");
        auto target=parent_path=="/"?parent_path+args[3]:parent_path+"/"+args[3];
        fs.link(source,target);
        return "{\"inode\":"+inode_json(fs.lstat(target))+",\"parent\":"+inode_json(fs.lstat(parent_path))+"}\n";
    }
    if(op=="inode-remove-attrs") {
        auto parent_path=fs.path_for_inode(args[1]);need(fs.lstat(parent_path).directory,"parent is not a directory");
        need(!args[2].empty() && args[2]!="." && args[2]!=".." && args[2].find('/')==args[2].npos,"invalid mount name");
        auto path=parent_path=="/"?parent_path+args[2]:parent_path+"/"+args[2];
        auto pre=fs.lstat(path);need(pre.id==args[3],"invalid stale directory entry");
        need(args[4]=="file" || args[4]=="directory","invalid removal type");
        if(args[5]!="-"){require_owned_handle(args[5]);need(fs.handle_stat(args[5]).id==args[3],"invalid inode/handle pairing");}
        fs.remove(path,args[4]=="directory");
        InodeInfo post{};
        if(args[5]!="-"){post=fs.handle_stat(args[5]);}
        else {
            bool live=false;
            try{auto other=fs.path_for_inode(args[3]);post=fs.lstat(other);live=true;}catch(...){}
            if(!live){post=pre;post.links=pre.directory?0:(pre.links>0?pre.links-1:0);}
        }
        return "{\"item\":"+inode_json(post)+",\"parent\":"+inode_json(fs.lstat(parent_path))+"}\n";
    }
    if(op=="inode-rename-attrs") {
        auto src_parent=fs.path_for_inode(args[1]);need(fs.lstat(src_parent).directory,"parent is not a directory");
        need(!args[2].empty() && args[2]!="." && args[2]!=".." && args[2].find('/')==args[2].npos,"invalid mount name");
        auto source=src_parent=="/"?src_parent+args[2]:src_parent+"/"+args[2];
        auto dst_parent=fs.path_for_inode(args[3]);need(fs.lstat(dst_parent).directory,"parent is not a directory");
        need(!args[4].empty() && args[4]!="." && args[4]!=".." && args[4].find('/')==args[4].npos,"invalid mount name");
        auto target=dst_parent=="/"?dst_parent+args[4]:dst_parent+"/"+args[4];
        need(fs.lstat(source).id==args[5],"invalid stale source entry");
        std::optional<InodeInfo> over_pre;
        if(args[6]!="-"){over_pre=fs.lstat(target);need(over_pre->id==args[6],"invalid stale target entry");}
        else {bool missing=false;try{(void)fs.lstat(target);}catch(const std::system_error& e){if(e.code()==std::error_code(ENOENT,std::generic_category()))missing=true;else throw;}
            catch(const std::runtime_error& e){if(std::string_view(e.what())=="path not found")missing=true;else throw;}
            need(missing,"target already exists");}
        if(args[7]!="-"){require_owned_handle(args[7]);need(args[6]!="-" && fs.handle_stat(args[7]).id==args[6],"invalid inode/handle pairing");}
        fs.rename(source,target);
        auto moved=fs.lstat(target);
        auto src_info=fs.lstat(src_parent);
        auto dst_info=dst_parent==src_parent?src_info:fs.lstat(dst_parent);
        forkfs::String over_json="null";
        if(over_pre && args[6]!=args[5]){
            InodeInfo over_post{};
            if(args[7]!="-"){over_post=fs.handle_stat(args[7]);}
            else {
                bool live=false;
                try{auto other=fs.path_for_inode(args[6]);over_post=fs.lstat(other);live=true;}catch(...){}
                if(!live){over_post=*over_pre;over_post.links=over_pre->directory?0:(over_pre->links>0?over_pre->links-1:0);}
            }
            over_json=inode_json(over_post);
        }
        return "{\"item\":"+inode_json(moved)+",\"source_parent\":"+inode_json(src_info)+",\"destination_parent\":"+inode_json(dst_info)+",\"over\":"+over_json+"}\n";
    }
    if(op=="inode-lookup")return inode_json(fs.lookup_inode(args[1],args[2]))+"\n";
    if(op=="inode-stat")return inode_json(fs.stat_inode(args[1]))+"\n";
    // The mount frontends use these modes to open an existing inode.
    const bool open_existing_inode=op=="inode-open" &&
        (args[2]=="r" || args[2]=="w" || args[2]=="rw" || args[2]=="rw,positioned-append");
    if(op=="inode-open" && !open_existing_inode) {
        auto path=fs.path_for_inode(args[1]);
        auto inode=fs.lstat(path);
        auto mode=args[2]+(inode.directory?",directory,nofollow":inode.symlink?",symlink":inode.fifo?",fifo,nofollow":",nofollow");
        op="fs-open";args={op,std::move(path),std::move(mode)};
    } else if(op=="inode-create") {
        auto path=child(args[1],args[2]);auto mode=number(args[3]);need(mode<=supported_mode_bits,"unsupported mode bits");creation_mode=static_cast<uint32_t>(mode);
        op="fs-open";args={op,path,"rw,create,exclusive,nofollow"};
    } else if(op=="inode-mkfifo") {
        auto path=child(args[1],args[2]);auto mode=number(args[3]);need(mode<=supported_mode_bits,"unsupported mode bits");
        fs.mkfifo(path,static_cast<uint32_t>(mode));return inode_json(fs.lstat(path));
    } else if(op=="inode-mksocket") {
        auto path=child(args[1],args[2]);
        auto mode=number(args[3]);need(mode<=supported_mode_bits,"unsupported mode bits");
        fs.mksocket(path,static_cast<uint32_t>(mode));return inode_json(fs.lstat(path));
    } else if(op=="inode-symlink") {
        auto path=child(args[1],args[2]);fs.symlink(args[3],path);return inode_json(fs.lstat(path));
    } else if(op=="inode-link") {
        auto source=fs.path_for_inode(args[1]),target=child(args[2],args[3]);fs.link(source,target);return inode_json(fs.lstat(target));
    } else if(op=="inode-remove") {
        auto path=child(args[1],args[2]);need(fs.lstat(path).id==args[3],"invalid stale directory entry");
        need(args[4]=="file" || args[4]=="directory","invalid removal type");fs.remove(path,args[4]=="directory");return store.status();
    } else if(op=="inode-rename") {
        auto source=child(args[1],args[2]),target=child(args[3],args[4]);need(fs.lstat(source).id==args[5],"invalid stale source entry");
        if(args[6]!="-")need(fs.lstat(target).id==args[6],"invalid stale target entry");
        else {bool missing=false;try{(void)fs.lstat(target);}catch(const std::system_error& e){if(e.code()==std::error_code(ENOENT,std::generic_category()))missing=true;else throw;}
            catch(const std::runtime_error& e){if(std::string_view(e.what())=="path not found")missing=true;else throw;}
            need(missing,"target already exists");}
        fs.rename(source,target);return inode_json(fs.lstat(target));
    } else if(op=="inode-setattr" || op=="inode-setattr-times" || op=="inode-setattr-flags") {
        Namespace::Attributes a;if(args[2]!="-"){auto mode=number(args[2]);need(mode<=supported_mode_bits,"unsupported mode bits");a.mode=static_cast<uint32_t>(mode);}
        if(args[3]!="-")a.size=number(args[3]);if(args[4]!="-")a.modified_ns=number(args[4]);
        size_t handle_index=5;
        if(op=="inode-setattr-times" || op=="inode-setattr-flags"){if(args[5]!="-")a.accessed_ns=number(args[5]);if(args[6]!="-")a.birth_ns=number(args[6]);handle_index=7;}
        if(op=="inode-setattr-flags"){
            if(args[7]!="-")a.flags=parse_file_flags(args[7]);
            handle_index=8;
        }
        if(args[handle_index]!="-") {
            const auto& handle=args[handle_index];require_owned_handle(handle);
            need(fs.handle_stat(handle).id==args[1],"invalid inode/handle pairing");fs.handle_set_attributes(handle,a);return inode_json(fs.handle_stat(handle));
        }
        auto path=fs.path_for_inode(args[1]);fs.set_link_attributes(path,a);return inode_json(fs.lstat(path));
    }
    if(op=="fs-dir-open" || op=="inode-dir-open") {
        need(activity.session->directories.size()<64 && sessions.directory_count()<1024,"directory cursor limit reached");
        auto cursor=op=="inode-dir-open"?fs.open_directory_inode(args[1]):fs.open_directory(args[1]);
        auto token=random_token();
        while(activity.session->directories.contains(token))token=random_token();
        activity.session->directories.emplace(token,OwnedDirectory{view,revision,std::move(cursor)});
        return "{\"cursor\":\""+token+"\"}\n";
    }
    if(op=="fs-dir-rewind"){fs.rewind_directory(activity.session->directories.at(args[1]).cursor);return store.status();}
    if(op=="fs-dir-close"){activity.session->directories.erase(args[1]);return store.status();}
    if(op=="fs-dir-page" || op=="fs-dir-entries") {
        const auto requested=number(args[2]);need(requested>=1 && requested<=1024,"directory page limit must be 1..1024");
        const bool attrs=op=="fs-dir-entries";auto& stored=activity.session->directories.at(args[1]).cursor;
        size_t attempt_count=static_cast<size_t>(requested);
        for(unsigned attempt=0;attempt<11;++attempt) {
            auto candidate=stored;auto page=fs.read_directory(candidate,attempt_count,attrs);
            forkfs::String result=attrs?"{\"entries\":[":"{\"names\":[";bool first=true;
            if(attrs)for(const auto& entry:page.entries){
                if(!first)result+=',';
                first=false;
                result+="{\"name\":";
                result+=quoted(entry.name);
                result+=",\"inode\":";
                append_inode_json(result,entry.inode);
                result+='}';
            }
            else for(const auto& name:page.names){if(!first)result+=',';first=false;result+=quoted(name);}
            result+= "],\"eof\":";
            result+=(page.eof?"true":"false");
            result+="}\n";
            if(result.size()<=limit-4){stored=std::move(candidate);return result;}
            if(attempt_count==1)throw std::runtime_error("directory entry exceeds RPC payload limit");
            attempt_count=std::max<size_t>(1,attempt_count/2);
        }
        throw std::runtime_error("directory page exceeds RPC payload limit");
    }
    if(op=="fs-xattr-get" || op=="fs-hxattr-get" || op=="inode-xattr-get"){
        auto value=op=="inode-xattr-get"?fs.get_xattr_inode(args[1],args[2])
            :op=="fs-hxattr-get"?fs.handle_get_xattr(args[1],args[2]):fs.get_xattr(args[1],args[2]);
        return forkfs::String(value.begin(),value.end());
    }
    if(op=="fs-xattr-list" || op=="fs-hxattr-list" || op=="inode-xattr-list"){
        const auto names=op=="inode-xattr-list"?fs.list_xattrs_inode(args[1])
            :op=="fs-hxattr-list"?fs.handle_list_xattrs(args[1]):fs.list_xattrs(args[1]);
        forkfs::String result="{\"names\":[";
        for(size_t i=0;i<names.size();++i){if(i)result+=',';result+=quoted(names[i]);}return result+"]}\n";
    }
    if(op=="fs-xattr-set" || op=="fs-hxattr-set"){
        auto policy=Namespace::xattr_policy(args[3]);std::vector<unsigned char> value(args[4].begin(),args[4].end());
        if(op=="fs-xattr-set")fs.set_xattr(args[1],args[2],value,policy);else fs.handle_set_xattr(args[1],args[2],value,policy);return store.status();
    }
    if(op=="fs-xattr-remove" || op=="fs-hxattr-remove"){
        if(op=="fs-xattr-remove")fs.remove_xattr(args[1],args[2]);else fs.handle_remove_xattr(args[1],args[2]);return store.status();
    }
    if(op=="fs-restore"){sessions.require_unmounted(view);return fs.restore(args[1],args[2]);}
    if(op=="fs-history"){auto limit=number(args[3]);need(limit>=1 && limit<=64,"invalid history page limit; expected 1..64");return fs.revision_history(args[1],args[2],static_cast<size_t>(limit));}
    if(op=="fs-diff"){
        const auto requested=number(args[4]);need(requested>=1 && requested<=64,"invalid diff page limit; expected 1..64");
        size_t attempt_limit=static_cast<size_t>(requested);
        for(unsigned attempt=0;attempt<7;++attempt) {
            auto result=fs.diff(args[1],args[2],args[3],attempt_limit);
            if(result.size()<=limit-4)return result;
            if(attempt_limit==1)throw std::runtime_error("diff entry exceeds RPC payload limit");
            attempt_limit=std::max<size_t>(1,attempt_limit/2);
        }
        throw std::runtime_error("diff page exceeds RPC payload limit");
    }
    if(op=="fs-cat"){auto b=fs.read(args[1]);return forkfs::String(b.begin(),b.end());}
    if(op=="fs-read-at"){auto b=fs.read_at(args[1],number(args[2]),number(args[3]));return forkfs::String(b.begin(),b.end());}
    if(op=="fs-open" || open_existing_inode) {
        auto comma=args[2].find(',');auto mode=args[2].substr(0,comma);
        need(mode=="r" || mode=="w" || mode=="rw","invalid handle access mode");
        auto access=mode=="r"?Namespace::Access::Read:mode=="w"?Namespace::Access::Write:Namespace::Access::ReadWrite;
        Namespace::OpenOptions options;options.mode=creation_mode;std::set<forkfs::String> flags;
        while(comma!=forkfs::String::npos) {
            auto start=comma+1;comma=args[2].find(',',start);auto flag=args[2].substr(start,comma==forkfs::String::npos?comma:comma-start);
            need(flags.insert(flag).second,"duplicate open flag");
            if(flag=="positioned-append")options.positioned_append=true;
            else if(flag=="create")options.create=true;
            else if(flag=="exclusive")options.exclusive=true;
            else if(flag=="truncate")options.truncate=true;
            else if(flag=="append")options.append=true;
            else if(flag=="nofollow")options.nofollow=true;
            else if(flag=="symlink")options.symlink=true;
            else if(flag=="fifo")options.fifo=true;
            else if(flag=="directory")options.directory=true;
            else throw std::runtime_error("unsupported open flag");
        }
        need(activity.session->handles.size()<256,"session handle limit reached");
        auto handle=open_existing_inode?fs.open_inode(args[1],access,options.positioned_append):fs.open(args[1],access,options);
        try{activity.session->handles.emplace(handle,OwnedHandle{view,revision});}catch(...){fs.close(handle);throw;}
        return "{\"handle\":\""+handle+"\"}\n";
    }
    if(op=="fs-dup") {
        need(activity.session->handles.size()<256,"session handle limit reached");auto handle=fs.dup(args[1]);
        try{activity.session->handles.emplace(handle,OwnedHandle{view,revision});}catch(...){fs.close(handle);throw;}
        return "{\"handle\":\""+handle+"\"}\n";
    }
    if(op=="fs-hlock") {
        need(args[2]=="shared" || args[2]=="exclusive" || args[2]=="unlock","invalid lock mode");
        auto mode=args[2]=="shared"?Namespace::Lock::Shared:args[2]=="exclusive"?Namespace::Lock::Exclusive:Namespace::Lock::Unlock;
        return forkfs::String("{\"granted\":")+(fs.try_lock(args[1],mode)?"true":"false")+"}\n";
    }
    if(op=="fs-hrange-lock") {
        need(args[2]=="shared" || args[2]=="exclusive" || args[2]=="unlock","invalid lock mode");
        auto colon=args[3].find(':');need(colon!=forkfs::String::npos && colon==args[3].rfind(':'),"lock range must be START:LENGTH");
        auto start=number(args[3].substr(0,colon)),length=number(args[3].substr(colon+1));
        auto mode=args[2]=="shared"?Namespace::Lock::Shared:args[2]=="exclusive"?Namespace::Lock::Exclusive:Namespace::Lock::Unlock;
        return forkfs::String("{\"granted\":")+(fs.try_lock_range(args[1],mode,start,length)?"true":"false")+"}\n";
    }
    if(op=="fs-hseek") {
        need(args[3]=="set" || args[3]=="cur" || args[3]=="end","invalid seek origin");
        auto origin=args[3]=="set"?Namespace::Seek::Set:args[3]=="cur"?Namespace::Seek::Current:Namespace::Seek::End;
        return "{\"offset\":"+forkfs::to_string(fs.seek(args[1],signed_number(args[2]),origin))+"}\n";
    }
    if(op=="fs-hread-next"){auto b=fs.handle_read_next(args[1],number(args[2]));return forkfs::String(b.begin(),b.end());}
    if(op=="fs-hwrite-next") {
        auto written=fs.handle_write_next(args[1],std::vector<unsigned char>(args[2].begin(),args[2].end()));
        return "{\"written\":"+forkfs::to_string(written)+"}\n";
    }
    if(op=="fs-hread"){auto b=fs.handle_read(args[1],number(args[2]),number(args[3]));return forkfs::String(b.begin(),b.end());}
    if(op=="fs-punch-hole"){fs.punch_hole(args[1],number(args[2]),number(args[3]));return store.status();}
    if(op=="fs-hpunch-hole"){fs.handle_punch_hole(args[1],number(args[2]),number(args[3]));return store.status();}
    if(op=="fs-happend") {
        auto offset=fs.handle_append(args[1],std::vector<unsigned char>(args[2].begin(),args[2].end()));
        return "{\"offset\":"+forkfs::to_string(offset)+",\"written\":"+forkfs::to_string(args[2].size())+"}\n";
    }
    if(op=="fs-readlink")return fs.readlink(args[1]);
    if(op=="fs-clone-file"){fs.clone_file(args[1],args[2]);return store.status();}
    if(op=="fs-ls")return names(fs.list(args[1]));
    if(op=="fs-worlds")return names(fs.worlds());
    if(op=="fs-revisions")return names(fs.revisions());
    if(op=="fs-stat" || op=="fs-hstat" || op=="fs-lstat"){
        auto n=op=="fs-stat"?fs.stat(args[1]):op=="fs-lstat"?fs.lstat(args[1]):fs.handle_stat(args[1]);return inode_json(n)+"\n";
    }
    if(op=="fs-snapshot")return "{\"revision_id\":\""+fs.snapshot(args[1])+"\"}\n";
    if(op=="fs-append") {
        auto offset=fs.append(args[1],std::vector<unsigned char>(args[2].begin(),args[2].end()));
        return "{\"offset\":"+forkfs::to_string(offset)+",\"written\":"+forkfs::to_string(args[2].size())+"}\n";
    }
    if(op=="fs-setflags" || op=="fs-lsetflags" || op=="fs-hsetflags") {
        auto flags=parse_file_flags(args[2]);
        Namespace::Attributes a;a.flags=flags;
        if(op=="fs-hsetflags")fs.handle_set_attributes(args[1],a);else if(op=="fs-lsetflags")fs.set_link_attributes(args[1],a);else fs.set_attributes(args[1],a);return store.status();
    }
    if(op=="fs-settimes" || op=="fs-lsettimes" || op=="fs-hsettimes") {
        Namespace::Attributes a;if(args[2]!="-")a.accessed_ns=number(args[2]);if(args[3]!="-")a.modified_ns=number(args[3]);if(args[4]!="-")a.birth_ns=number(args[4]);
        if(op=="fs-hsettimes")fs.handle_set_attributes(args[1],a);else if(op=="fs-lsettimes")fs.set_link_attributes(args[1],a);else fs.set_attributes(args[1],a);return store.status();
    }
    if(op=="fs-chmod" || op=="fs-lchmod" || op=="fs-hchmod" || op=="fs-setmtime" || op=="fs-hsetmtime") {
        Namespace::Attributes a;
        if(op=="fs-chmod" || op=="fs-lchmod" || op=="fs-hchmod"){auto mode=number(args[2],8);need(mode<=supported_mode_bits,"unsupported mode bits");a.mode=static_cast<uint32_t>(mode);}
        else a.modified_ns=number(args[2]);
        if(op=="fs-hchmod" || op=="fs-hsetmtime")fs.handle_set_attributes(args[1],a);else if(op=="fs-lchmod")fs.set_link_attributes(args[1],a);else fs.set_attributes(args[1],a);
        return store.status();
    }
    if(op=="fs-symlink")fs.symlink(args[1],args[2]);
    else if(op=="fs-close"){fs.close(args[1]);activity.session->handles.erase(args[1]);}
    else if(op=="fs-hwrite")fs.handle_write(args[1],number(args[2]),std::vector<unsigned char>(args[3].begin(),args[3].end()));
    else if(op=="fs-hwriteback")fs.handle_writeback(args[1],number(args[2]),std::vector<unsigned char>(args[3].begin(),args[3].end()));
    else if(op=="fs-htruncate")fs.handle_truncate(args[1],number(args[2]));
    else if(op=="fs-init")fs.initialize();
    else if(op=="fs-write-at")fs.write_at(args[1],number(args[2]),std::vector<unsigned char>(args[3].begin(),args[3].end()));
    else if(op=="fs-truncate")fs.truncate(args[1],number(args[2]));
    else if(op=="fs-save")fs.replace_file(args[1],std::vector<unsigned char>(args[2].begin(),args[2].end()));
    else if(op=="fs-write")fs.write(args[1],std::vector<unsigned char>(args[2].begin(),args[2].end()));
    else if(op=="fs-mkdir")fs.mkdir(args[1]);
    else if(op=="fs-mkfifo"){auto mode=args.size()>2?number(args[2],8):0644;need(mode<=supported_mode_bits,"unsupported mode bits");fs.mkfifo(args[1],static_cast<uint32_t>(mode));}
    else if(op=="fs-mksocket"){auto mode=args.size()>2?number(args[2],8):0777;need(mode<=supported_mode_bits,"unsupported mode bits");fs.mksocket(args[1],static_cast<uint32_t>(mode));}
    else if(op=="fs-unlink")fs.remove(args[1],false);
    else if(op=="fs-rmdir")fs.remove(args[1],true);
    else if(op=="fs-rename")fs.rename(args[1],args[2]);
    else if(op=="fs-rename-excl")fs.rename_exclusive(args[1],args[2]);
    else if(op=="fs-exchange")fs.exchange(args[1],args[2]);
    else if(op=="fs-link")fs.link(args[1],args[2]);
    else if(op=="fs-fork")fs.fork(args[1],args[2]);
    else if(op=="fs-compact")fs.compact();
    else if(op=="fs-check"){store.verify();fs.verify();}
    else throw std::runtime_error("unsupported RPC command");
    return store.status();
}
struct AsyncRemoteJob {
    std::atomic<bool> finished{false};
    forkfs::String reply;
    std::thread worker;
};
struct WakePipe {
    int fds[2]{-1,-1};
    WakePipe(){
        need(pipe(fds)==0,"RPC wake pipe failed");
        for(int fd:fds)need(fcntl(fd,F_SETFD,FD_CLOEXEC)==0 && fcntl(fd,F_SETFL,O_NONBLOCK)==0,"RPC wake pipe flags failed");
    }
    ~WakePipe(){for(int fd:fds)if(fd>=0)close(fd);}
    void signal() const {char b=1;while(write(fds[1],&b,1)<0 && errno==EINTR){}}
    void drain() const {char buf[64];while(read(fds[0],buf,sizeof(buf))>0){}}
};
struct Peer {
    int fd;forkfs::String in,out;size_t sent=0;bool done=false,close_after_reply=false;
    std::shared_ptr<AsyncRemoteJob> async_job;
    Clock::time_point deadline=Clock::now()+std::chrono::seconds(30);
    explicit Peer(int n):fd(n){}
    ~Peer(){if(fd>=0)close(fd);}
};
ssize_t send_nosigpipe(int fd,const char* data,size_t size){
#ifdef __APPLE__
    return send(fd,data,size,0);
#else
    return send(fd,data,size,MSG_NOSIGNAL);
#endif
}
bool owner(int fd){
#ifdef __APPLE__
    uid_t uid;gid_t gid;return getpeereid(fd,&uid,&gid)==0 && uid==geteuid();
#else
    struct ucred creds{};socklen_t n=sizeof(creds);
    return getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&creds,&n)==0 && creds.uid==geteuid();
#endif
}

}
void serve_rpc(int listener,Container& container,const volatile sig_atomic_t& stopping){
    constexpr size_t kMaxConcurrentRemoteJobs=4;
    constexpr size_t kMaxPeers=32;
    WakePipe wake;
    std::vector<std::unique_ptr<Peer>> peers;
    std::vector<pollfd> polls;
    polls.reserve(kMaxPeers+2);
    // Read a maximum-sized file write and its RPC fields in one receive when queued.
    std::vector<char> request_buffer(Namespace::maximum_io_size+4096);
    std::vector<std::shared_ptr<AsyncRemoteJob>> active_jobs;
    struct JobJoiner {
        std::vector<std::shared_ptr<AsyncRemoteJob>>& jobs;
        ~JobJoiner() {
            for (auto& job : jobs) {
                if (job && job->worker.joinable()) job->worker.join();
            }
        }
    } join_guard{active_jobs};
    Sessions sessions(container);
    while(!stopping){
        sessions.expire();
        polls.clear();
        polls.push_back({listener,POLLIN,0});
        polls.push_back({wake.fds[0],POLLIN,0});
        for(const auto& p:peers){
            short ev=p->async_job?static_cast<short>(0):static_cast<short>(p->out.empty()?POLLIN:POLLOUT);
            polls.push_back({p->fd,ev,0});
        }
        int n=poll(polls.data(),polls.size(),100);
        if(n<0 && errno==EINTR)continue;need(n>=0,"RPC listener poll failed");
        need(!(polls[0].revents&(POLLERR|POLLHUP|POLLNVAL)),"RPC listener failed");
        if(polls[1].revents&POLLIN)wake.drain();
        // Collect completed async remote revision jobs before handling peer I/O.
        for(auto& p:peers){
            if(p->async_job && p->async_job->finished.load(std::memory_order_acquire)){
                if(p->async_job->worker.joinable())p->async_job->worker.join();
                p->out=std::move(p->async_job->reply);
                p->async_job.reset();
                p->deadline=Clock::now()+std::chrono::seconds(5);
            }
        }
        active_jobs.erase(std::remove_if(active_jobs.begin(),active_jobs.end(),[](const auto& job){
            if(!job->finished.load(std::memory_order_acquire))return false;
            if(job->worker.joinable())job->worker.join();
            return true;
        }),active_jobs.end());
        for(size_t i=0;i<peers.size();++i){auto& p=*peers[i];auto events=polls[i+2].revents;
            if((!p.async_job && Clock::now()>=p.deadline) || (events&(POLLERR|POLLNVAL))){p.done=true;continue;}
            if(p.async_job){continue;}
            if(p.out.empty() && (events&(POLLIN|POLLHUP))){
                auto got=recv(p.fd,request_buffer.data(),request_buffer.size(),0);
                if(got<0){if(errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)p.done=true;}
                else if(got==0){
                    if(p.in.empty()){p.done=true;}
                    else {p.out=response(1,"truncated RPC request");p.close_after_reply=true;}
                } else {
                    if(p.in.empty())p.deadline=Clock::now()+std::chrono::seconds(5);
                    p.in.append(request_buffer.data(),got);
                    bool frame_parsed=false;
                    try{
                        if(p.in.size()>=header){
                            const bool keepalive=!memcmp(p.in.data(),"FFRPC002",8);
                            need(keepalive || !memcmp(p.in.data(),"FFRPC001",8),"unsupported RPC protocol");
                            if(!keepalive)p.close_after_reply=true;
                            auto length=u32(p.in,8);need(length>=4 && length<=limit,"invalid RPC request length");
                            need(p.in.size()<=header+length,"trailing RPC frame");
                            if(p.in.size()==header+length) {
                                auto fields=decode(p.in);
                                frame_parsed=true;
                                if(is_remote_revision_command(fields[0])){
                                    for(const auto& a:fields){
                                        if(a.find('\0')!=forkfs::String::npos)throw RpcError(EINVAL,"NUL in RPC argument");
                                    }
                                    if(active_jobs.size()>=kMaxConcurrentRemoteJobs){
                                        throw RpcError(EBUSY,"too many concurrent remote revision operations");
                                    }
                                    auto job=std::make_shared<AsyncRemoteJob>();
                                    active_jobs.push_back(job);
                                    const WakePipe* wake_ptr=&wake;
                                    auto safe_err=[](uint32_t code,const char* what){
                                        forkfs::String msg=what?what:"error";
                                        if(msg.size()>4096)msg.resize(4096);
                                        return response(code,msg);
                                    };
                                    try{
                                        job->worker=std::thread([job,&container,fields=std::move(fields),wake_ptr,safe_err]() mutable {
                                            try{
                                                if(!container.requires_reopen())container.sync();
                                                auto reply_data=run_remote_revision_command(container,fields,false);
                                                if(!container.requires_reopen())container.sync();
                                                job->reply=response(0,reply_data);
                                            }
                                            catch(const RpcError& e){job->reply=safe_err(static_cast<uint32_t>(e.code)+1,e.what());}
                                            catch(const std::system_error& e){job->reply=safe_err(static_cast<uint32_t>(e.code().value())+1,e.what());}
                                            catch(const std::exception& e){job->reply=safe_err(1,e.what());}
                                            catch(...){job->reply=safe_err(1,"unknown remote revision error");}
                                            job->finished.store(true,std::memory_order_release);
                                            wake_ptr->signal();
                                        });
                                    }catch(...){
                                        active_jobs.pop_back();
                                        throw;
                                    }
                                    p.async_job=job;
                                } else {
                                    bool inode_request=fields[0].starts_with("inode-");
                                    try {p.out=response(0,dispatch(container,sessions,std::move(fields)));}
                                    catch(const RpcError&){throw;}
                                    catch(const std::system_error& e){throw RpcError(e.code().value(),e.what());}
                                    catch(const std::exception& e){if(inode_request)throw RpcError(rpc_posix_error(e.what()),e.what());throw;}
                                }
                            }
                        }
                    }catch(const RpcError& e){p.out=response(static_cast<uint32_t>(e.code)+1,e.what());if(!frame_parsed)p.close_after_reply=true;}
                    catch(const std::exception& e){p.out=response(1,e.what());if(!frame_parsed)p.close_after_reply=true;}
                    if(!p.out.empty()){
                        p.deadline=Clock::now()+std::chrono::seconds(5);
                        auto sent=send_nosigpipe(p.fd,p.out.data()+p.sent,p.out.size()-p.sent);
                        if(sent>0){
                            p.sent+=sent;
                            if(p.sent==p.out.size()){
                                if(p.close_after_reply){p.done=true;}
                                else{p.in.clear();p.out.clear();p.sent=0;p.deadline=Clock::now()+std::chrono::seconds(30);}
                            }
                        } else if(sent==0 || (errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR)){
                            p.done=true;
                        }
                    }
                }
            }
            if(!p.done && !p.out.empty() && (events&POLLOUT)){
                auto sent=send_nosigpipe(p.fd,p.out.data()+p.sent,p.out.size()-p.sent);
                if(sent>0){
                    p.sent+=sent;
                    if(p.sent==p.out.size()){
                        if(p.close_after_reply){p.done=true;}
                        else{p.in.clear();p.out.clear();p.sent=0;p.deadline=Clock::now()+std::chrono::seconds(30);}
                    }
                }
                else if(sent==0 || (errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR))p.done=true;
            }
        }
        peers.erase(std::remove_if(peers.begin(),peers.end(),[](const auto& p){return p->done;}),peers.end());
        if(polls[0].revents&POLLIN){int fd=accept(listener,nullptr,nullptr);
            if(fd>=0){auto p=std::make_unique<Peer>(fd);
                if(peers.size()<kMaxPeers && owner(fd) && fcntl(fd,F_SETFD,FD_CLOEXEC)==0 && fcntl(fd,F_SETFL,O_NONBLOCK)==0){
#ifdef __APPLE__
                    // macOS defaults to an 8 KiB Unix socket buffer. Give a
                    // full file read room to complete without repeated polls.
                    const int send_buffer=Namespace::maximum_io_size+header+4;
                    (void)setsockopt(fd,SOL_SOCKET,SO_SNDBUF,&send_buffer,sizeof(send_buffer));
#endif
                    peers.push_back(std::move(p));
                }
            }else need(errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR,"RPC accept failed");
        }
    }
    if(!container.requires_reopen()){try{container.sync();}catch(...){}}
    sessions.shutdown();
    if(!container.requires_reopen()){try{container.sync();}catch(...){}}
}
}
