#include "namespace.h"
#include "metadata_view.h"
#include <filesystem>
#include <iostream>
#include <cerrno>
#include <system_error>
#include <unistd.h>
using forkfs::Container;using forkfs::Namespace;using Bytes=std::vector<unsigned char>;
static void check(bool ok){if(!ok)throw std::runtime_error("xattr check failed");}
template<class F> static void rejects(F f){bool failed=false;try{f();}catch(const std::exception&){failed=true;}check(failed);}
static forkfs::String logical_state(const forkfs::String& status){
    forkfs::String result;for(const auto* field:{"last_committed_seq","object_roots","indexed_objects"}){
        auto key=forkfs::String("\"")+field+"\":";auto p=status.find(key);check(p!=status.npos);p+=key.size();auto e=status.find_first_of(",}",p);check(e!=status.npos);result.append(status,p,e-p);result.push_back('|');
    }return result;
}
static int missing_error(){
#ifdef ENOATTR
    return ENOATTR;
#else
    return ENODATA;
#endif
}
template<class F> static void rejects_errno(F f,int expected){int error=0;try{f();}catch(const std::system_error& e){if(e.code().category()==std::generic_category())error=e.code().value();}check(error==expected);}
// Freeze inode bytes while changing an xattr leaf: diff must use object IDs,
// including when a clock has not advanced between metadata publications.
static void attribute_identity(const forkfs::String& path){
    Container::create(path);forkfs::InodeInfo before;
    {Container store(path);Namespace fs(store);fs.initialize();fs.write("/f",{});fs.set_xattr("/f","user.test",Bytes{1});fs.snapshot("a");before=fs.stat("/f");}
    {forkfs::Journal journal(path);forkfs::NamespaceView view(journal,"main");
        const forkfs::String history("\0forkfs-history/",16),prefix("\0forkfs/",8);Bytes value{2};
        forkfs::NamespaceView::Changes delta{{prefix+"xattr/"+before.id+"/user.test",forkfs::Journal::object_id(value)}};auto plan=view.plan(delta);
        std::map<forkfs::String,Bytes> objects;
        auto add=[&](const Bytes& bytes){auto hash=forkfs::Journal::object_id(bytes);forkfs::String key=history+"object/";const char* digits="0123456789abcdef";
            for(auto c:hash){key+=digits[c>>4];key+=digits[c&15];}objects.emplace(key,bytes);};
        add(value);for(const auto& object:plan.objects)add(object);std::vector<forkfs::Mutation> batch;
        for(auto& [key,bytes]:objects)batch.push_back({key,std::move(bytes)});batch.push_back({history+"world/main",std::move(plan.manifest)});journal.transact(journal.sequence(),batch);
    }
    {Container store(path);Namespace fs(store);auto after=fs.stat("/f");check(after.id==before.id && after.changed_ns==before.changed_ns && after.modified_ns==before.modified_ns);
        fs.snapshot("b");auto diff=fs.diff("a","b");check(diff.find("\"path\":\"/f\"")!=diff.npos && diff.find("\"xattrs_changed\":true")!=diff.npos && diff.find("\"content_changed\":true")==diff.npos);fs.verify();store.verify();}
}
static void large_values(const forkfs::String& path,bool legacy){
    if(legacy)Container::create_legacy(path);else Container::create(path);
    Bytes value(forkfs::maximum_xattr_bytes);for(size_t i=0;i<value.size();++i)value[i]=i%251;
    {
        Container store(path);Namespace fs(store);fs.initialize();fs.write("/f",Bytes{'D'});fs.link("/f","/alias");
        fs.set_xattr("/f","com.apple.ResourceFork",value);fs.snapshot("large");fs.fork("large","work");
        Namespace old(store,"large",true),work(store,"work");auto stable=store.status();
        rejects([&]{fs.set_xattr("/alias","com.apple.ResourceFork",Bytes(value.size()+1),Namespace::XattrPolicy::Replace);});
        check(store.status()==stable && fs.get_xattr("/alias","com.apple.ResourceFork")==value);
        work.set_xattr("/f","com.apple.ResourceFork",Bytes{7});work.snapshot("changed");
        check(fs.diff("large","changed").find("\"xattrs_changed\":true")!=forkfs::String::npos);
        auto changed=value;changed.back()^=1;
        if(!legacy){
            auto fd=fs.open("/f",Namespace::Access::ReadWrite);fs.remove("/f",false);fs.remove("/alias",false);
            check(fs.handle_get_xattr(fd,"com.apple.ResourceFork")==value);
            fs.handle_set_xattr(fd,"com.apple.ResourceFork",changed);check(fs.handle_get_xattr(fd,"com.apple.ResourceFork")==changed);
            fs.close(fd);
        }else fs.set_xattr("/f","com.apple.ResourceFork",changed);
        check(old.get_xattr("/f","com.apple.ResourceFork")==value);fs.verify();old.verify();store.verify();
        if(!legacy)store.collect_garbage();
    }
    {Container store(path);Namespace old(store,"large",true);check(old.get_xattr("/alias","com.apple.ResourceFork")==value);old.verify();store.verify();}
}
static void attribute_capacity(const forkfs::String& path,bool legacy){
    if(legacy)Container::create_legacy(path);else Container::create(path);
    {Container store(path);Namespace fs(store);fs.initialize();fs.write("/count",{});
        for(size_t i=0;i<Namespace::maximum_xattr_count;++i)fs.set_xattr("/count","a"+forkfs::to_string(i),{});
        check(fs.list_xattrs("/count").size()==Namespace::maximum_xattr_count);auto stable=store.status();
        rejects([&]{fs.set_xattr("/count","overflow",{});});check(store.status()==stable);
        fs.set_xattr("/count","a0",Bytes{1},Namespace::XattrPolicy::Replace);fs.snapshot("count");fs.verify();store.verify();}
    {Container store(path);Namespace fs(store,"count",true);check(fs.list_xattrs("/count").size()==Namespace::maximum_xattr_count);fs.verify();}
}
static void attribute_budget(const forkfs::String& path){
    Container::create(path);
    {Container store(path);Namespace fs(store);fs.initialize();fs.write("/budget",{});
        // Equal immutable payload IDs still consume the per-name logical budget.
        Bytes large(forkfs::maximum_xattr_bytes,0x5a);
        for(unsigned i=0;i<32;++i)fs.set_xattr("/budget","large"+forkfs::to_string(i),large);
        fs.set_xattr("/budget","pad",Bytes(32));fs.snapshot("full");auto stable=store.status();
        rejects([&]{fs.set_xattr("/budget","extra",Bytes{1});});check(store.status()==stable);
        auto fd=fs.open("/budget");fs.remove("/budget",false);stable=store.status();
        rejects([&]{fs.handle_set_xattr(fd,"extra",Bytes{1});});check(store.status()==stable);
        fs.handle_set_xattr(fd,"pad",Bytes(31));fs.handle_set_xattr(fd,"extra",Bytes{1});
        check(fs.handle_get_xattr(fd,"extra")==Bytes{1});Namespace old(store,"full",true);
        check(old.get_xattr("/budget","pad")==Bytes(32));rejects([&]{old.get_xattr("/budget","extra");});
        fs.verify();old.verify();fs.close(fd);store.collect_garbage();store.verify();}
    {Container store(path);Namespace old(store,"full",true);check(old.list_xattrs("/budget").size()==33);old.verify();}
}
int main(){
    char pattern[]="/tmp/ff-attr-XXXXXX";auto tmp=mkdtemp(pattern);if(!tmp)return 1;auto path=forkfs::String(tmp)+"/db";
    try {
        attribute_capacity(path+"-count",false);attribute_capacity(path+"-count-legacy",true);attribute_budget(path+"-budget");
        large_values(path+"-large",false);large_values(path+"-legacy",true);
        attribute_identity(path+"-identity");Container::create(path);
        {
            Container store(path);Namespace fs(store);fs.initialize();fs.write("/file",Bytes{'D'});fs.link("/file","/alias");fs.mkdir("/dir");fs.symlink("/file","/link");
            check(fs.list_xattrs("/file").empty());rejects_errno([&]{fs.get_xattr("/file","user.test");},missing_error());
            auto before=fs.stat("/file");Bytes binary{'a',0,0xff};fs.set_xattr("/file","user.test",binary,Namespace::XattrPolicy::Create);
            auto after=fs.stat("/file");check(after.xattrs && after.mode==before.mode && after.size==before.size && after.modified_ns==before.modified_ns);
            check(fs.get_xattr("/alias","user.test")==binary);auto stable=store.status();
            auto before_missing=fs.stat("/file");auto bytes_before=fs.read("/file");auto logical_before=logical_state(store.status());
            rejects_errno([&]{fs.set_xattr("/file","user.test",{},Namespace::XattrPolicy::Create);},EEXIST);
            rejects_errno([&]{fs.set_xattr("/file","user.missing",{},Namespace::XattrPolicy::Replace);},missing_error());
            rejects_errno([&]{fs.remove_xattr("/file","user.missing");},missing_error());
            auto after_missing=fs.stat("/file");check(logical_state(store.status())==logical_before && fs.read("/file")==bytes_before && fs.get_xattr("/file","user.test")==binary);
            check(fs.list_xattrs("/file")==std::vector<forkfs::String>{"user.test"} && before_missing.changed_ns==after_missing.changed_ns && before_missing.modified_ns==after_missing.modified_ns && before_missing.accessed_ns==after_missing.accessed_ns && before_missing.birth_ns==after_missing.birth_ns && before_missing.size==after_missing.size);
            fs.set_xattr("/file","empty",{});check(fs.get_xattr("/file","empty").empty());fs.remove_xattr("/alias","empty");
            fs.set_xattr("/dir","目录📄",binary);fs.set_xattr("/link","user.test",Bytes{'L'});fs.set_xattr("/","root.attr",{});
            rejects_errno([&]{fs.get_xattr("/dir","absent");},missing_error());rejects_errno([&]{fs.get_xattr("/link","absent");},missing_error());
            check(fs.get_xattr("/file","user.test")==binary && fs.get_xattr("/link","user.test")==Bytes{'L'});
            fs.verify();fs.snapshot("base");fs.fork("base","work");Namespace old(store,"base",true),work(store,"work");
            work.set_xattr("/alias","user.test",Bytes{'W'},Namespace::XattrPolicy::Replace);work.remove_xattr("/dir","目录📄");
            check(old.get_xattr("/alias","user.test")==binary && work.get_xattr("/file","user.test")==Bytes{'W'});
            rejects([&]{old.set_xattr("/file","new",{});});rejects([&]{old.remove_xattr("/file","user.test");});
            work.snapshot("changed");auto diff=fs.diff("base","changed");
            check(diff.find("\"xattrs_changed\":true")!=diff.npos && diff.find("\"content_changed\":true")==diff.npos);
            fs.write("/quota",{});for(unsigned i=0;i<Namespace::maximum_xattr_count;++i)fs.set_xattr("/quota","a"+forkfs::to_string(i),Bytes{static_cast<unsigned char>(i)});
            stable=store.status();rejects([&]{fs.set_xattr("/quota","overflow",{});});rejects([&]{fs.set_xattr("/quota","a0",Bytes(forkfs::maximum_xattr_bytes+1));});
            for(const auto& name:std::vector<forkfs::String>{"",forkfs::String(256,'n'),forkfs::String("bad\0name",8),forkfs::String("\xc0\x80",2)})rejects([&]{fs.set_xattr("/quota",name,{});});
            check(store.status()==stable);fs.set_xattr("/quota","a0",Bytes(forkfs::maximum_xattr_bytes,0xff),Namespace::XattrPolicy::Replace);check(fs.get_xattr("/quota","a0")==Bytes(forkfs::maximum_xattr_bytes,0xff));
            fs.remove_xattr("/quota","a1");fs.set_xattr("/quota",forkfs::String(255,'n'),{});check(fs.list_xattrs("/quota").size()==Namespace::maximum_xattr_count);
            auto quota=fs.open("/quota",Namespace::Access::Read);fs.remove("/quota",false);check(fs.handle_list_xattrs(quota).size()==Namespace::maximum_xattr_count);fs.verify();fs.close(quota);
            auto linked_ro=fs.open("/file",Namespace::Access::Read);rejects_errno([&]{fs.handle_get_xattr(linked_ro,"absent");},missing_error());fs.close(linked_ro);
            auto handle=fs.open("/file",Namespace::Access::Read);fs.remove("/file",false);fs.remove("/alias",false);
            auto orphan_before=fs.handle_stat(handle);auto orphan_state=logical_state(store.status());auto cursor_before=fs.seek(handle,0,Namespace::Seek::Current);
            rejects_errno([&]{fs.handle_get_xattr(handle,"absent");},missing_error());
            rejects_errno([&]{fs.handle_remove_xattr(handle,"absent");},missing_error());
            rejects_errno([&]{fs.handle_set_xattr(handle,"absent",{},Namespace::XattrPolicy::Replace);},missing_error());
            rejects_errno([&]{fs.handle_set_xattr(handle,"user.test",{},Namespace::XattrPolicy::Create);},EEXIST);
            auto orphan_after=fs.handle_stat(handle);
            check(logical_state(store.status())==orphan_state && fs.seek(handle,0,Namespace::Seek::Current)==cursor_before && fs.handle_read(handle,0,UINT64_MAX)==Bytes{'D'});
            check(orphan_before.changed_ns==orphan_after.changed_ns && orphan_before.modified_ns==orphan_after.modified_ns && orphan_before.accessed_ns==orphan_after.accessed_ns && orphan_before.size==orphan_after.size && fs.handle_get_xattr(handle,"user.test")==binary && fs.handle_list_xattrs(handle)==std::vector<forkfs::String>{"user.test"});
            check(fs.handle_get_xattr(handle,"user.test")==binary);fs.handle_set_xattr(handle,"user.test",Bytes{'O'});fs.handle_remove_xattr(handle,"user.test");
            check(fs.handle_list_xattrs(handle).empty() && !fs.handle_stat(handle).xattrs);fs.handle_set_xattr(handle,"new.orphan",{});
            check(fs.handle_get_xattr(handle,"new.orphan").empty() && fs.handle_stat(handle).xattrs);fs.write("/file",Bytes{'N'});check(fs.list_xattrs("/file").empty());fs.verify();fs.close(handle);
            fs.write("/source",{});fs.write("/destination",{});fs.set_xattr("/source","attr",Bytes{'S'});fs.set_xattr("/destination","attr",Bytes{'D'});
            auto replaced=fs.open("/destination");fs.rename("/source","/destination");check(fs.get_xattr("/destination","attr")==Bytes{'S'} && fs.handle_get_xattr(replaced,"attr")==Bytes{'D'});fs.close(replaced);
            replaced=fs.open("/destination");fs.replace_file("/destination",Bytes{'R'});check(fs.list_xattrs("/destination").empty() && fs.handle_get_xattr(replaced,"attr")==Bytes{'S'});fs.close(replaced);
            fs.remove("/dir",true);fs.remove("/link",false);fs.remove_xattr("/","root.attr");check(!fs.stat("/").xattrs);fs.verify();old.verify();work.verify();store.verify();
            auto dead=fs.open("/file");fs.handle_set_xattr(dead,"expired",binary);fs.remove("/file",false); // recovery releases xattr roots
        }
        {
            Container store(path);Namespace fs(store),old(store,"base",true),work(store,"work");fs.verify();old.verify();work.verify();
            check(old.get_xattr("/dir","目录📄")==Bytes({'a',0,0xff}) && old.get_xattr("/file","user.test")==Bytes({'a',0,0xff}));
            store.collect_garbage();check(work.get_xattr("/file","user.test")==Bytes{'W'});store.verify();
        }
        std::filesystem::remove_all(tmp);std::cout<<"xattrs, binary/empty values, bounds, policies, inode flags, revisions, diff, orphan lifetime, restart and GC passed\n";return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';std::filesystem::remove_all(tmp);return 1;}
}
