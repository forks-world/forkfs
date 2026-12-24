#include "namespace.h"
#include "metadata_view.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <system_error>
#include <unistd.h>
using forkfs::Container;using forkfs::Namespace;using Bytes=std::vector<unsigned char>;
static void check(bool ok,int line=__builtin_LINE()){if(!ok)throw std::runtime_error("timestamp check failed at line "+std::to_string(line));}
template<class F> static void rejects(F f){bool failed=false;try{f();}catch(const std::exception&){failed=true;}check(failed);}
template<class F> static void errno_is(F f,int expected){try{f();}catch(const std::system_error& e){check(e.code()==std::error_code(expected,std::generic_category()));return;}check(false);}
static forkfs::String committed_seq(const Container& store){auto s=store.status();auto p=s.find("\"last_committed_seq\":");check(p!=s.npos);p+=21;auto e=s.find_first_not_of("0123456789",p);return s.substr(p,e-p);}
// Publish exact inode bytes independently of the namespace encoder. This tests
// old-format reads and diff's timestamp comparisons with unchanged ctime/mtime.
static void publish(const forkfs::String& path,bool legacy,bool access_only=false){
    forkfs::Journal j(path);forkfs::NamespaceView view(j,"main");const forkfs::String h("\0forkfs-history/",16),p("\0forkfs/",8);
    std::map<forkfs::String,Bytes> objects;forkfs::NamespaceView::Changes delta;
    auto add=[&](const Bytes& b){auto hash=forkfs::Journal::object_id(b);forkfs::String key=h+"object/";const char* hex="0123456789abcdef";for(auto c:hash){key+=hex[c>>4];key+=hex[c&15];}objects.emplace(key,b);};
    for(const auto& key:view.keys(p+"inode/")){
        auto b=view.get(key);if(legacy){b.resize(48);memcpy(b.data(),"FFINOD01",8);}else{check(b.size()==64);b[access_only?48:56]^=1;}
        add(b);delta.emplace(key,forkfs::Journal::object_id(b));
    }
    auto plan=view.plan(delta);for(const auto& b:plan.objects)add(b);
    std::vector<forkfs::Mutation> batch;for(auto& [key,b]:objects)batch.push_back({key,std::move(b)});batch.push_back({h+"world/main",std::move(plan.manifest)});j.transact(j.sequence(),batch);
}
int main(){
    char pattern[]="/tmp/ff-times-XXXXXX";auto tmp=mkdtemp(pattern);if(!tmp)return 1;auto path=forkfs::String(tmp)+"/db";
    try{
        Container::create(path);forkfs::InodeInfo original;
        {Container store(path);Namespace fs(store);fs.initialize();fs.write("/f",Bytes{'A'});original=fs.stat("/f");check(original.accessed_ns>0 && original.birth_ns>0 && original.accessed_ns<=original.modified_ns && original.birth_ns<=original.changed_ns);}
        publish(path,true);
        {
            Container store(path);Namespace fs(store);auto n=fs.stat("/f");check(n.accessed_ns==n.modified_ns && n.birth_ns==n.changed_ns);fs.snapshot("old");
            // Sticky mode is persisted on all inode types, including orphan
            // handles, while unsupported special and type bits reject atomically.
            fs.mkdir("/sticky-dir",01777);fs.mkfifo("/sticky-fifo",01000);
            fs.write("/sticky-file",Bytes{'S'});Namespace::Attributes initial_sticky;initial_sticky.mode=01000;fs.set_attributes("/sticky-file",initial_sticky);
            fs.link("/sticky-file","/sticky-alias");check(fs.stat("/sticky-alias").mode==01000);
            fs.snapshot("sticky-base");fs.fork("sticky-base","sticky-work");
            Namespace::Attributes sticky;sticky.mode=01777;sticky.size=2;sticky.modified_ns=987;fs.set_attributes("/sticky-file",sticky);
            check(fs.stat("/sticky-alias").mode==01777 && fs.stat("/sticky-file").size==2 && fs.stat("/sticky-file").modified_ns==987);
            auto sticky_handle=fs.open("/sticky-file");fs.remove("/sticky-file",false);fs.remove("/sticky-alias",false);
            sticky={};sticky.mode=01000;fs.handle_set_attributes(sticky_handle,sticky);check(fs.handle_stat(sticky_handle).mode==01000 && fs.handle_stat(sticky_handle).links==0);fs.close(sticky_handle);
            check(Namespace(store,"sticky-base",true).stat("/sticky-file").mode==01000 && Namespace(store,"sticky-work").stat("/sticky-file").mode==01000);
            fs.restore("sticky-base","sticky-safety");check(fs.stat("/sticky-file").mode==01000);fs.verify();store.collect_garbage();fs.verify();
            auto stable_mode=committed_seq(store);auto stable_inode=fs.stat("/sticky-file");for(uint32_t bad:{02000u,04000u,010000u,0x80000000u}){Namespace::Attributes invalid;invalid.mode=bad;invalid.size=99;invalid.modified_ns=42;rejects([&]{fs.set_attributes("/sticky-file",invalid);});auto unchanged=fs.stat("/sticky-file");check(committed_seq(store)==stable_mode && unchanged.mode==stable_inode.mode && unchanged.size==stable_inode.size && unchanged.modified_ns==stable_inode.modified_ns && unchanged.changed_ns==stable_inode.changed_ns && unchanged.links==stable_inode.links && fs.read("/sticky-file")==Bytes{'S'});}
            Namespace::Attributes a;a.accessed_ns=0;a.birth_ns=42;a.modified_ns=123;a.mode=0700;a.size=2;fs.set_attributes("/f",a);
            n=fs.stat("/f");check(n.accessed_ns==0 && n.birth_ns==42 && n.modified_ns==123 && n.mode==0700 && n.size==2);
            fs.link("/f","/alias");check(fs.stat("/alias").birth_ns==42);fs.snapshot("base");fs.fork("base","work");
            auto stable=store.status();fs.read("/f");fs.stat("/f");check(store.status()==stable && fs.stat("/f").accessed_ns==0);
            a={};a.accessed_ns=uint64_t(INT64_MAX)+1;rejects([&]{fs.set_attributes("/f",a);});check(store.status()==stable);
            a={};a.birth_ns=uint64_t(INT64_MAX)+1;a.mode=0777;rejects([&]{fs.set_attributes("/f",a);});check(store.status()==stable);
            Namespace old(store,"old",true),base(store,"base",true),work(store,"work");check(old.stat("/f").birth_ns==original.changed_ns);
            a={};a.accessed_ns=456;a.birth_ns=789;work.set_attributes("/f",a);check(base.stat("/f").accessed_ns==0 && work.stat("/f").birth_ns==789);rejects([&]{base.set_attributes("/f",a);});
            auto handle=fs.open("/f");fs.remove("/f",false);fs.remove("/alias",false);fs.handle_set_attributes(handle,a);check(fs.handle_stat(handle).birth_ns==789 && fs.handle_stat(handle).links==0);fs.close(handle);
            fs.restore("base","safety");check(fs.stat("/f").accessed_ns==0 && fs.stat("/f").birth_ns==42);fs.snapshot("before");fs.verify();store.verify();
        }
        publish(path,false,true);
        {Container store(path);Namespace fs(store);fs.snapshot("atime");auto diff=fs.diff("before","atime");check(diff.find("\"metadata_changed\":true")!=diff.npos && diff.find("\"content_changed\":true")==diff.npos);}
        publish(path,false);
        {Container store(path);Namespace fs(store);fs.snapshot("birth");auto diff=fs.diff("atime","birth");check(diff.find("\"metadata_changed\":true")!=diff.npos && diff.find("\"content_changed\":true")==diff.npos);store.collect_garbage();fs.verify();Namespace(store,"old",true).verify();}
        {Container store(path);Namespace fs(store);check(fs.stat("/f").accessed_ns==1 && fs.stat("/f").birth_ns==43);fs.verify();store.verify();}
        auto dirs_path=forkfs::String(tmp)+"/dirs";Container::create(dirs_path);
        {Container store(dirs_path);Namespace fs(store);fs.initialize();fs.mkdir("/dir",0700);fs.mkdir("/dir/child",0700);fs.symlink("/dir","/dir-link");
            for(const auto& target:{forkfs::String("/"),forkfs::String("/dir"),forkfs::String("/dir/child")})for(bool link_api:{false,true})for(uint64_t size:{0,1}){
                auto old=fs.lstat(target);auto entries=fs.list(target);
                for(bool mixed:{false,true}){auto before=committed_seq(store);Namespace::Attributes a;a.size=size;if(mixed){a.mode=0711;a.modified_ns=99;a.accessed_ns=88;a.birth_ns=77;a.flags=1;}
                    errno_is([&]{if(link_api)fs.set_link_attributes(target,a);else fs.set_attributes(target,a);},EISDIR);
                    check(committed_seq(store)==before);auto now=fs.lstat(target);check(now.id==old.id && now.links==old.links && now.mode==old.mode && now.size==old.size && now.modified_ns==old.modified_ns && now.changed_ns==old.changed_ns && now.accessed_ns==old.accessed_ns && now.birth_ns==old.birth_ns && now.flags==old.flags);check(fs.list(target)==entries);
                }
            }
            Namespace::Attributes a;a.mode=0711;a.modified_ns=99;fs.set_attributes("/dir",a);check(fs.stat("/dir").mode==0711 && fs.stat("/dir").modified_ns==99);
            a={};a.size=0;errno_is([&]{fs.set_attributes("/dir-link",a);},EISDIR);rejects([&]{fs.set_link_attributes("/dir-link",a);});
            a={};a.size=0;fs.write("/file",Bytes{'x'});fs.set_attributes("/file",a);check(fs.stat("/file").size==0);
            fs.verify();store.collect_garbage();fs.verify();store.verify();
        }
        {Container store(dirs_path);Namespace fs(store);check(fs.stat("/dir").mode==0711 && fs.stat("/file").size==0);fs.verify();store.verify();}
        std::filesystem::remove_all(tmp);std::cout<<"timestamp v1 migration, v2 persistence, metadata diff, snapshots, handles, restore, noatime reads and GC passed\n";return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';std::filesystem::remove_all(tmp);return 1;}
}
