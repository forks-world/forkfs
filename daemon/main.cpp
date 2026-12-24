#include "container.h"
#include "namespace.h"
#include "remote_revision_provider.h"
#include "rpc.h"
#include "tiered_revision_service.h"
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <vector>
#include <stdexcept>
#include <string>
#include <system_error>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
volatile sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }
[[noreturn]] void fail(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}
struct Socket {
    int fd = -1;
    forkfs::String path;
    dev_t dev{};
    ino_t ino{};
    ~Socket() {
        if (fd >= 0) close(fd);
        struct stat st{};
        if (!path.empty() && lstat(path.c_str(), &st) == 0 &&
            st.st_dev == dev && st.st_ino == ino) unlink(path.c_str());
    }
};
uint64_t file_number(const forkfs::String& text,int base=10) {
    uint64_t value=0;auto parsed=std::from_chars(text.data(),text.data()+text.size(),value,base);
    if(parsed.ec!=std::errc{} || parsed.ptr!=text.data()+text.size())throw std::runtime_error("invalid file offset/count");
    return value;
}
std::vector<unsigned char> load_file(const char* path) {
    std::ifstream input(path,std::ios::binary);
    if(!input)throw std::runtime_error("cannot open file input");
    std::vector<unsigned char> data(256*1024+1);input.read(reinterpret_cast<char*>(data.data()),data.size());
    if(input.bad() || input.gcount()>256*1024)throw std::runtime_error("invalid or oversized file input");
    data.resize(input.gcount());return data;
}
std::vector<forkfs::Mutation> load_batch(const char* path) {
    std::ifstream input(path,std::ios::binary);
    if(!input) throw std::runtime_error("cannot open batch input");
    std::vector<unsigned char> b(2*1024*1024+1);
    input.read(reinterpret_cast<char*>(b.data()),b.size());
    if(input.bad() || input.gcount()>2*1024*1024) throw std::runtime_error("invalid or oversized batch input");
    b.resize(static_cast<size_t>(input.gcount()));
    if(b.size()<12 || memcmp(b.data(),"FFBATCH1",8)) throw std::runtime_error("invalid batch input magic");
    size_t pos=8;
    auto u32=[&]() -> uint32_t {
        if(b.size()-pos<4) throw std::runtime_error("truncated batch input");
        uint32_t n=0; for(unsigned i=0;i<4;++i) n|=uint32_t(b[pos++])<<(8*i); return n;
    };
    auto count=u32();
    if(count==0 || count>64) throw std::runtime_error("batch requires 1..64 mutations");
    std::vector<forkfs::Mutation> result;
    for(uint32_t i=0;i<count;++i) {
        auto op=u32(),keylen=u32(),vallen=u32();
        if((op!=1 && op!=2) || keylen==0 || keylen>1024 || vallen>256*1024 ||
           (op==2 && vallen!=0) || b.size()-pos<uint64_t(keylen)+vallen)
            throw std::runtime_error("invalid batch input entry");
        forkfs::Mutation m;
        m.key.assign(b.begin()+pos,b.begin()+pos+keylen); pos+=keylen;
        if(op==1) m.value=std::vector<unsigned char>(b.begin()+pos,b.begin()+pos+vallen);
        pos+=vallen; result.push_back(std::move(m));
    }
    if(pos!=b.size()) throw std::runtime_error("trailing batch input bytes");
    return result;
}
void serve(forkfs::Container& container, const forkfs::String& path,bool rpc=false) {
    // Use a private, pre-created runtime directory. Never unlink an existing
    // socket: it may be the control endpoint of a live service.
    auto parent = std::filesystem::path(std::string_view(path)).parent_path();
    struct stat st{};
    if (parent.empty() || lstat(parent.c_str(), &st) < 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 077) != 0)
        throw std::runtime_error("socket parent must be a private directory owned by this user (0700)");
    sockaddr_un addr{};
    if (path.size() >= sizeof(addr.sun_path)) throw std::runtime_error("socket path too long");
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path.c_str(), path.size()+1);
    Socket listener;
    listener.fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener.fd < 0) fail("socket");
    if (fcntl(listener.fd, F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(listener.fd, F_SETFL, O_NONBLOCK) < 0) fail("socket flags");
    if (bind(listener.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) fail("bind");
    if (lstat(path.c_str(), &st) < 0) fail("stat socket");
    listener.path = path; listener.dev = st.st_dev; listener.ino = st.st_ino;
    if (listen(listener.fd, 16) < 0) fail("listen");
    container.start_compaction();
    if(rpc && container.storage_engine()=="leveldb")container.start_gc_worker();
    std::cout << container.status() << std::flush;
    if(rpc){forkfs::serve_rpc(listener.fd,container,stopping);return;}
    while (!stopping) {
        pollfd p{listener.fd, POLLIN, 0};
        int r = poll(&p, 1, 100);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) fail("poll");
        if (!r) continue;
        if (!(p.revents & POLLIN)) throw std::runtime_error("listener failed");
        Socket client;
        client.fd = accept(listener.fd, nullptr, nullptr);
        if (client.fd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (client.fd < 0) fail("accept");
        if (fcntl(client.fd, F_SETFD, FD_CLOEXEC) < 0 ||
            fcntl(client.fd, F_SETFL, O_NONBLOCK) < 0) fail("client flags");
        // Bootstrap protocol is a one-shot status greeting, no client input.
        // The reply is bounded; a slow/disconnected client never stalls shutdown.
        auto reply = container.status();
        size_t offset = 0;
        for (int attempts = 0; offset < reply.size() && attempts < 10 && !stopping; ++attempts) {
            auto n = send(client.fd, reply.data()+offset, reply.size()-offset, 0);
            if (n > 0) { offset += n; continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd out{client.fd, POLLOUT, 0};
                poll(&out, 1, 10);
                continue;
            }
            break;
        }
    }
}
}
int main(int argc, char** argv) {
    try {
        if (argc == 2 && forkfs::String(argv[1]) == "--help") {
            std::cout << "forkfsd init REPOSITORY_DIRECTORY\nforkfsd check CONTAINER\n"
                         "forkfsd serve CONTAINER --socket PATH [--rpc] [--buffered] [--flush-ms MS]\n"
                         "forkfsd request SOCKET COMMAND [ARGS...]\n"
                         "RPC sessions: session-open LEASE_MS, session-keepalive TOKEN, session-close TOKEN\n"
                         "RPC handle and inode-* FSKit operations require --session TOKEN.\n"
                         "FSKit: inode-root acquires a view lease; see docs/FSKIT.md.\n"
                         "RPC handles: fs-open PATH MODE[,create][,exclusive][,truncate][,append][,nofollow], fs-close HANDLE, fs-hstat HANDLE\n"
                         "fs-hread HANDLE OFFSET COUNT, fs-hwrite HANDLE OFFSET INPUT_FILE\n"
                         "fs-hwriteback HANDLE OFFSET INPUT_FILE (FSKit cached writeback)\n"
                         "fs-happend HANDLE INPUT_FILE, fs-htruncate HANDLE SIZE\n"
                         "fs-dup HANDLE, fs-hseek HANDLE SIGNED_OFFSET set|cur|end\n"
                         "fs-hread-next HANDLE COUNT, fs-hwrite-next HANDLE INPUT_FILE\n"
                         "RPC: fs-dir-open PATH, fs-dir-page CURSOR LIMIT, fs-dir-entries CURSOR LIMIT, fs-dir-close CURSOR\n"
                         "forkfsd gc CONTAINER (offline LevelDB physical collection)\n"
                         "RPC GC: gc-status, gc-run [MARK SCAN BATCH COMPACT], gc-start [MARK SCAN BATCH COMPACT PACE_MS]\n"
                         "RPC GC: gc-begin [MARK SCAN BATCH COMPACT MAX_LIVE_BYTES], gc-step, gc-cancel\n"
                         "RPC retention: fs-discard-plan WORLD, fs-discard WORLD TOKEN\n"
                         "RPC retention: fs-forget-revision-plan REVISION, fs-forget-revision REVISION TOKEN\n"
                         "forkfsd checkpoint CONTAINER\n"
                         "forkfsd object-put CONTAINER KEY INPUT_FILE\n"
                         "forkfsd object-get CONTAINER KEY\n"
                         "forkfsd object-batch CONTAINER EXPECTED_SEQUENCE BATCH_FILE\n"
                         "forkfsd fs-init CONTAINER\n"
                         "forkfsd fs-volume-name CONTAINER [--world WORLD|--revision REVISION]\n"
                         "forkfsd fs-set-volume-name CONTAINER NAME [--world WORLD]\n"
                         "forkfsd fs-mkdir CONTAINER PATH\n"
                         "forkfsd fs-mkfifo CONTAINER PATH [MODE]\n"
                         "forkfsd fs-mksocket CONTAINER PATH [MODE]\n"
                         "forkfsd fs-write CONTAINER PATH INPUT_FILE\n"
                         "forkfsd fs-clone-file CONTAINER SOURCE TARGET\n"
                         "forkfsd fs-save CONTAINER PATH INPUT_FILE\n"
                         "forkfsd fs-cat CONTAINER PATH\n"
                         "forkfsd fs-xattr-list CONTAINER PATH\n"
                         "forkfsd fs-xattr-get CONTAINER PATH NAME\n"
                         "forkfsd fs-xattr-set CONTAINER PATH NAME upsert|create|replace INPUT_FILE\n"
                         "forkfsd fs-xattr-remove CONTAINER PATH NAME\n"
                         "forkfsd fs-diff CONTAINER BEFORE_REVISION AFTER_REVISION [AFTER_PATH LIMIT]\n"
                         "forkfsd fs-history CONTAINER TIP_REVISION [AFTER_REVISION_ID LIMIT]\n"
                         "forkfsd fs-read-at CONTAINER PATH OFFSET COUNT\n"
                         "forkfsd fs-write-at CONTAINER PATH OFFSET INPUT_FILE\n"
                         "forkfsd fs-append CONTAINER PATH INPUT_FILE\n"
                         "forkfsd fs-truncate CONTAINER PATH SIZE\n"
                         "forkfsd fs-punch-hole CONTAINER PATH OFFSET LENGTH\n"
                         "forkfsd fs-ls CONTAINER PATH\n"
                         "forkfsd fs-stat CONTAINER PATH\n"
                         "forkfsd fs-lstat CONTAINER PATH\n"
                         "forkfsd fs-symlink CONTAINER TARGET PATH\n"
                         "forkfsd fs-readlink CONTAINER PATH\n"
                         "forkfsd fs-chmod CONTAINER PATH OCTAL_MODE\n"
                         "forkfsd fs-lchmod CONTAINER PATH OCTAL_MODE (nofollow final entry)\n"
                         "forkfsd fs-setflags|fs-lsetflags CONTAINER PATH FLAGS_DECIMAL\n"
                         "forkfsd fs-setmtime CONTAINER PATH NANOSECONDS\n"
                         "forkfsd fs-settimes CONTAINER PATH ATIME_OR_DASH MTIME_OR_DASH BIRTH_OR_DASH\n"
                         "forkfsd fs-lsettimes CONTAINER PATH ATIME_OR_DASH MTIME_OR_DASH BIRTH_OR_DASH\n"
                         "RPC: fs-hlock HANDLE shared|exclusive|unlock\n"
                         "RPC: fs-hrange-lock HANDLE shared|exclusive|unlock START:LENGTH\n"
                         "RPC: fs-hchmod HANDLE OCTAL_MODE, fs-hsetmtime HANDLE NANOSECONDS\n"
                         "forkfsd fs-rename CONTAINER SOURCE TARGET\n"
                         "forkfsd fs-rename-excl CONTAINER SOURCE TARGET\n"
                         "forkfsd fs-exchange CONTAINER SOURCE TARGET\n"
                         "forkfsd fs-link CONTAINER SOURCE TARGET\n"
                         "forkfsd fs-unlink CONTAINER PATH\n"
                         "forkfsd fs-rmdir CONTAINER PATH\n"
                         "forkfsd fs-check CONTAINER\n"
                         "forkfsd fs-snapshot CONTAINER REVISION_NAME [--world WORLD]\n"
                         "forkfsd fs-fork CONTAINER REVISION_NAME NEW_WORLD\n"
                         "forkfsd fs-restore CONTAINER REVISION_NAME SAFETY_REVISION_NAME [--world NAME]\n"
                         "forkfsd fs-worlds CONTAINER\n"
                         "forkfsd fs-revisions CONTAINER\n"
                         "forkfsd fs-drop-world CONTAINER WORLD_NAME (offline; main is protected)\n"
                         "forkfsd fs-forget-revision CONTAINER REVISION_NAME (offline; removes label only)\n"
                         "forkfsd fs-remote-set CONTAINER NAME ENDPOINT [--repo-id HEX32]\n"
                         "forkfsd fs-remote-list CONTAINER\n"
                         "forkfsd fs-remote-remove CONTAINER NAME\n"
                         "forkfsd fs-remote-backings CONTAINER\n"
                         "forkfsd fs-remote-status CONTAINER [--remote NAME | --endpoint URL] [--repo-id HEX32] [--token TOK|--token-env VAR]\n"
                         "forkfsd fs-remote-refs CONTAINER [--remote NAME | --endpoint URL] [--repo-id HEX32] [--token TOK|--token-env VAR] [--prefix PFX]\n"
                         "forkfsd fs-remote-reflog CONTAINER REF [--since RFC3339] [--until RFC3339] [--limit N] [--cursor C] [--remote NAME | --endpoint URL] ...\n"
                         "forkfsd fs-remote-history CONTAINER REF_OR_REV [--by-id | --at RFC3339] [--limit N] [--cursor C] [--remote NAME | --endpoint URL] ...\n"
                         "forkfsd fs-remote-receipt CONTAINER (--receipt-id ID | --ref REF --request-id ID) [--remote NAME | --endpoint URL] ...\n"
                         "forkfsd fs-remote-ls CONTAINER REF_OR_REV PATH [--by-id | --at RFC3339] [--remote NAME | --endpoint URL] ...\n"
                         "forkfsd fs-remote-stat CONTAINER REF_OR_REV PATH [--by-id | --at RFC3339] [--lstat] [--remote NAME | --endpoint URL] ...\n"
                         "forkfsd fs-remote-cat CONTAINER REF_OR_REV PATH [--by-id | --at RFC3339] [--offset N] [--length N] [--remote NAME | --endpoint URL] ...\n"
                         "forkfsd fs-publish CONTAINER REVISION_NAME REF [--remote NAME | --endpoint URL] [--repo-id HEX32] [--token TOK|--token-env VAR] [--expected-generation N|null] [--idempotency-key KEY]\n"
                         "forkfsd fs-publish-list CONTAINER\n"
                         "forkfsd fs-publish-status CONTAINER JOB_ID\n"
                         "forkfsd fs-publish-receipts CONTAINER\n"
                         "forkfsd fs-publish-resume CONTAINER JOB_ID [--remote NAME | --endpoint URL] [--repo-id HEX32] [--token TOK|--token-env VAR]\n"
                         "forkfsd fs-publish-cancel CONTAINER JOB_ID [--remote NAME | --endpoint URL] [--repo-id HEX32] [--token TOK|--token-env VAR]\n"
                         "forkfsd fs-pull CONTAINER REF LOCAL_REVISION_NAME [--lazy] [--at RFC3339] [--remote NAME | --endpoint URL] [--repo-id HEX32] [--token TOK|--token-env VAR] [--fork WORLD]\n"
                         "forkfsd fs-hydrate CONTAINER REVISION_ID LOCAL_REVISION_NAME [--remote NAME | --endpoint URL] [--repo-id HEX32] [--token TOK|--token-env VAR] [--fork WORLD]\n"
                         "fs-* read commands accept --world NAME or --revision NAME.\n"
                         "fs-* write commands accept --world NAME.\n"
                         "fs-diff/fs-history take explicit revisions and accept no view selector.\n"
                         "forkfsd fs-compact CONTAINER [--world WORLD]\n"
                         "forkfsd fs-layout CONTAINER [--world WORLD | --revision REVISION]\n"
                         "LevelDB directory backend; experimental namespace, no OS mount yet.\n";
            return 0;
        }
        if (argc < 3) throw std::runtime_error("use forkfsd --help");
        forkfs::String command = argv[1];
        if(command=="request") {
            if(argc<4)throw std::runtime_error("request requires socket and command");
            std::vector<forkfs::String> fields(argv+3,argv+argc);
            if(fields[0]=="fs-write" || fields[0]=="fs-save" || fields[0]=="fs-write-at" || fields[0]=="fs-append" || fields[0]=="fs-hwrite" || fields[0]=="fs-hwriteback" || fields[0]=="fs-happend" || fields[0]=="fs-hwrite-next" || fields[0]=="fs-xattr-set" || fields[0]=="fs-hxattr-set" || fields[0]=="inode-xattr-set") {
                size_t index=(fields[0]=="fs-xattr-set" || fields[0]=="fs-hxattr-set" || fields[0]=="inode-xattr-set")?4:(fields[0]=="fs-write-at" || fields[0]=="fs-hwrite" || fields[0]=="fs-hwriteback")?3:2;
                if(fields.size()!=index+1 && fields.size()!=index+3 && fields.size()!=index+5)throw std::runtime_error("write command requires input file");
                auto data=load_file(fields[index].c_str());fields[index].assign(data.begin(),data.end());
            }
            auto result=forkfs::request_rpc(argv[2],fields);
            std::cout.write(result.data(),result.size());
            if(!std::cout)throw std::runtime_error("cannot write RPC output");return 0;
        }
        if (forkfs::is_remote_revision_command(command)) {
            forkfs::Container container(argv[2]);
            std::vector<forkfs::String> remote_args;
            remote_args.reserve(static_cast<size_t>(argc - 2));
            remote_args.push_back(command);
            for (int i = 3; i < argc; ++i) remote_args.emplace_back(argv[i]);
            auto result = forkfs::run_remote_revision_command(container, remote_args, true);
            std::cout.write(result.data(), static_cast<std::streamsize>(result.size()));
            if (!std::cout) throw std::runtime_error("cannot write remote revision output");
            return 0;
        }
        forkfs::String view="main";bool revision_view=false;
        int base_argc=4;
        if((command=="fs-mkfifo" || command=="fs-mksocket") && argc>=5 && forkfs::String(argv[4])!="--world" && forkfs::String(argv[4])!="--revision")base_argc=5;
        if(command=="fs-init" || command=="fs-check" || command=="fs-worlds" || command=="fs-revisions" || command=="fs-compact" || command=="fs-layout" || command=="fs-volume-name")base_argc=3;
        if(command=="fs-write" || command=="fs-save" || command=="fs-clone-file" || command=="fs-link" || command=="fs-rename" || command=="fs-rename-excl" || command=="fs-exchange" || command=="fs-fork" || command=="fs-restore" || command=="fs-append" || command=="fs-truncate" || command=="fs-symlink" || command=="fs-lchmod" || command=="fs-chmod" || command=="fs-setmtime")base_argc=5;
        if(command=="fs-setflags" || command=="fs-lsetflags")base_argc=5;
        if(command=="fs-read-at" || command=="fs-write-at" || command=="fs-punch-hole")base_argc=6;
        if(command=="fs-xattr-get" || command=="fs-xattr-remove")base_argc=5;
        if(command=="fs-xattr-set")base_argc=7;
        if(command=="fs-settimes" || command=="fs-lsettimes")base_argc=7;
        if(command!="fs-diff" && command!="fs-history" && command!="fs-drop-world" && command!="fs-forget-revision" && command.starts_with("fs-") && argc==base_argc+2) {
            forkfs::String selector=argv[argc-2];
            if(selector=="--world" || selector=="--revision") {
                view=argv[argc-1];revision_view=selector=="--revision";argc-=2;
            }
        }
        if (command == "init" && argc == 3) {
            forkfs::Container::create(argv[2]);
            forkfs::Container container(argv[2]);
            std::cout << container.status();
        } else if (command == "check" && argc == 3) {
            forkfs::Container container(argv[2]);
            container.verify();
            std::cout << container.status();
        } else if (command == "gc" && argc == 3) {
            forkfs::Container container(argv[2]);
            auto removed=container.collect_garbage();
            std::cout << "{\"collected_objects\":" << removed << "}\n";
        } else if (command == "checkpoint" && argc == 3) {
            forkfs::Container container(argv[2]);
            container.checkpoint();
            std::cout << container.status();
        } else if (command == "object-put" && argc == 5) {
            std::ifstream input(argv[4], std::ios::binary);
            if (!input) throw std::runtime_error("cannot open object input");
            std::vector<unsigned char> value(256*1024+1);
            input.read(reinterpret_cast<char*>(value.data()), value.size());
            auto count = input.gcount();
            if (input.bad()) throw std::runtime_error("cannot read object input");
            if (count > 256*1024) throw std::runtime_error("object exceeds 256 KiB");
            value.resize(static_cast<size_t>(count));
            forkfs::Container container(argv[2]);
            container.put(argv[3],value);
            std::cout << container.status();
        } else if (command == "object-batch" && argc == 5) {
            uint64_t expected=0;
            const char* end=argv[3]+strlen(argv[3]);
            auto parsed=std::from_chars(argv[3],end,expected);
            if(parsed.ec!=std::errc{} || parsed.ptr!=end) throw std::runtime_error("invalid expected sequence");
            auto mutations=load_batch(argv[4]);
            forkfs::Container container(argv[2]);
            container.transact(expected,mutations);
            std::cout << container.status();
        } else if (command == "object-get" && argc == 4) {
            forkfs::Container container(argv[2]);
            const auto value = container.get(argv[3]);
            std::cout.write(reinterpret_cast<const char*>(value.data()),value.size());
            if (!std::cout) throw std::runtime_error("cannot write object output");
        } else if (command.starts_with("fs-")) {
            forkfs::Container container(argv[2]);forkfs::Namespace fs(container,view,revision_view);
            if(command=="fs-diff" && (argc==5 || argc==7)) {
                auto limit=argc==7?file_number(argv[6]):uint64_t(64);
                if(limit<1 || limit>64)throw std::runtime_error("invalid diff page limit; expected 1..64");
                std::cout<<fs.diff(argv[3],argv[4],argc==7?argv[5]:"",static_cast<size_t>(limit));return 0;
            }
            else if(command=="fs-history" && (argc==4 || argc==6)) {
                auto limit=argc==6?file_number(argv[5]):uint64_t(64);
                if(limit<1 || limit>64)throw std::runtime_error("invalid history page limit; expected 1..64");
                std::cout<<fs.revision_history(argv[3],argc==6?argv[4]:"",static_cast<size_t>(limit));return 0;
            }
            else if(command=="fs-xattr-get" && argc==5){auto value=fs.get_xattr(argv[3],argv[4]);std::cout.write(reinterpret_cast<const char*>(value.data()),value.size());if(!std::cout)throw std::runtime_error("cannot write xattr output");return 0;}
            else if(command=="fs-xattr-list" && argc==4){for(const auto& name:fs.list_xattrs(argv[3]))std::cout<<name<<'\n';return 0;}
            else if(command=="fs-xattr-set" && argc==7)fs.set_xattr(argv[3],argv[4],load_file(argv[6]),forkfs::Namespace::xattr_policy(argv[5]));
            else if(command=="fs-xattr-remove" && argc==5)fs.remove_xattr(argv[3],argv[4]);
            else if(command=="fs-restore" && argc==5){std::cout<<fs.restore(argv[3],argv[4]);return 0;}
            else if(command=="fs-drop-world" && argc==4){std::cout<<fs.drop_world(argv[3]);return 0;}
            else if(command=="fs-forget-revision" && argc==4){std::cout<<fs.forget_revision(argv[3]);return 0;}
            else if(command=="fs-compact" && argc==3) fs.compact();
            else if(command=="fs-layout" && argc==3) {
                if(container.storage_engine()=="leveldb") {fs.stat("/");std::cout<<"{\"layout\":\"cow-tree\",\"storage_engine\":\"leveldb\"}\n";return 0;}
                auto runs=fs.run_count();std::cout<<"{\"runs\":"<<runs<<",\"layout\":\""<<(runs?"sorted-runs":"flat")<<"\"}\n";return 0;
            } else if(command=="fs-snapshot" && argc==4) {
                auto id=fs.snapshot(argv[3]);std::cout<<"{\"revision_id\":\""<<id<<"\"}\n";return 0;
            } else if(command=="fs-fork" && argc==5) fs.fork(argv[3],argv[4]);
            else if(command=="fs-worlds" && argc==3) {for(const auto& name:fs.worlds())std::cout<<name<<'\n';return 0;}
            else if(command=="fs-revisions" && argc==3) {for(const auto& name:fs.revisions())std::cout<<name<<'\n';return 0;}
            else if(command=="fs-volume-name" && argc==3){std::cout<<fs.volume_name()<<'\n';return 0;}
            else if(command=="fs-set-volume-name" && argc==4)fs.set_volume_name(argv[3]);
            else if(command=="fs-init" && argc==3) fs.initialize();
            else if(command=="fs-check" && argc==3) {container.verify();fs.verify();}
            else if((command=="fs-settimes" || command=="fs-lsettimes") && argc==7) {
                forkfs::Namespace::Attributes a;if(forkfs::String(argv[4])!="-")a.accessed_ns=file_number(argv[4]);
                if(forkfs::String(argv[5])!="-")a.modified_ns=file_number(argv[5]);if(forkfs::String(argv[6])!="-")a.birth_ns=file_number(argv[6]);if(command=="fs-lsettimes")fs.set_link_attributes(argv[3],a);else fs.set_attributes(argv[3],a);
            }
            else if((command=="fs-setflags" || command=="fs-lsetflags") && argc==5) {
                auto flags=file_number(argv[4]);if(flags>UINT32_MAX || (flags&~uint64_t(forkfs::supported_file_flags)))throw std::runtime_error("unsupported file flags");
                forkfs::Namespace::Attributes a;a.flags=static_cast<uint32_t>(flags);if(command=="fs-lsetflags")fs.set_link_attributes(argv[3],a);else fs.set_attributes(argv[3],a);
            }
            else if((command=="fs-chmod" || command=="fs-lchmod" || command=="fs-setmtime") && argc==5) {
                forkfs::Namespace::Attributes a;
                if(command=="fs-chmod" || command=="fs-lchmod"){auto mode=file_number(argv[4],8);if(mode>forkfs::supported_mode_bits)throw std::runtime_error("unsupported mode bits");a.mode=static_cast<uint32_t>(mode);}
                else a.modified_ns=file_number(argv[4]);if(command=="fs-lchmod")fs.set_link_attributes(argv[3],a);else fs.set_attributes(argv[3],a);
            }
            else if(command=="fs-symlink" && argc==5)fs.symlink(argv[3],argv[4]);
            else if(command=="fs-readlink" && argc==4){std::cout<<fs.readlink(argv[3]);return 0;}
            else if(command=="fs-mkdir" && argc==4) fs.mkdir(argv[3]);
            else if(command=="fs-mkfifo" && (argc==4 || argc==5)) {auto mode=argc==5?file_number(argv[4],8):0644; if(mode>forkfs::supported_mode_bits)throw std::runtime_error("unsupported mode bits");fs.mkfifo(argv[3],static_cast<uint32_t>(mode));}
            else if(command=="fs-mksocket" && (argc==4 || argc==5)) {auto mode=argc==5?file_number(argv[4],8):0777; if(mode>forkfs::supported_mode_bits)throw std::runtime_error("unsupported mode bits");fs.mksocket(argv[3],static_cast<uint32_t>(mode));}
            else if(command=="fs-unlink" && argc==4) fs.remove(argv[3],false);
            else if(command=="fs-rmdir" && argc==4) fs.remove(argv[3],true);
            else if(command=="fs-rename" && argc==5) fs.rename(argv[3],argv[4]);
            else if(command=="fs-rename-excl" && argc==5) fs.rename_exclusive(argv[3],argv[4]);
            else if(command=="fs-exchange" && argc==5) fs.exchange(argv[3],argv[4]);
            else if(command=="fs-link" && argc==5) fs.link(argv[3],argv[4]);
            else if(command=="fs-truncate" && argc==5)fs.truncate(argv[3],file_number(argv[4]));
            else if(command=="fs-punch-hole" && argc==6)fs.punch_hole(argv[3],file_number(argv[4]),file_number(argv[5]));
            else if(command=="fs-write-at" && argc==6)fs.write_at(argv[3],file_number(argv[4]),load_file(argv[5]));
            else if(command=="fs-append" && argc==5) {
                auto data=load_file(argv[4]);auto offset=fs.append(argv[3],data);
                std::cout<<"{\"offset\":"<<offset<<",\"written\":"<<data.size()<<"}\n";return 0;
            } else if(command=="fs-read-at" && argc==6) {
                auto data=fs.read_at(argv[3],file_number(argv[4]),file_number(argv[5]));
                std::cout.write(reinterpret_cast<const char*>(data.data()),data.size());
                if(!std::cout)throw std::runtime_error("cannot write file output");return 0;
            } else if(command=="fs-save" && argc==5) {fs.replace_file(argv[3],load_file(argv[4]));
            } else if(command=="fs-write" && argc==5) {
                fs.write(argv[3],load_file(argv[4]));
            } else if(command=="fs-clone-file" && argc==5) {
                fs.clone_file(argv[3],argv[4]);
            } else if(command=="fs-cat" && argc==4) {
                for(uint64_t offset=0;;) {
                    auto value=fs.read_at(argv[3],offset,forkfs::Namespace::maximum_io_size);
                    if(value.empty())break;
                    std::cout.write(reinterpret_cast<const char*>(value.data()),value.size());offset+=value.size();
                    if(!std::cout)throw std::runtime_error("cannot write file output");
                }
                if(!std::cout)throw std::runtime_error("cannot write file output");return 0;
            } else if(command=="fs-ls" && argc==4) {
                for(const auto& name:fs.list(argv[3]))std::cout<<name<<'\n';return 0;
            } else if((command=="fs-stat" || command=="fs-lstat") && argc==4) {
                auto n=command=="fs-lstat"?fs.lstat(argv[3]):fs.stat(argv[3]);
                std::cout<<"{\"inode_id\":\""<<n.id<<"\",\"directory\":"<<(n.directory?"true":"false")
                         <<",\"symlink\":"<<(n.symlink?"true":"false")<<",\"fifo\":"<<(n.fifo?"true":"false")<<",\"socket\":"<<(n.socket?"true":"false")<<",\"mode\":"<<n.mode<<",\"links\":"<<n.links<<",\"size\":"<<n.size
                         <<",\"allocated_size\":"<<n.allocated_size<<",\"flags\":"<<n.flags<<",\"modified_ns\":"<<n.modified_ns<<",\"changed_ns\":"<<n.changed_ns
                         <<",\"accessed_ns\":"<<n.accessed_ns<<",\"birth_ns\":"<<n.birth_ns<<"}\n";
                return 0;
            } else throw std::runtime_error("invalid filesystem command arguments");
            std::cout<<container.status();
        } else if (command == "serve" && argc >= 5 && forkfs::String(argv[3]) == "--socket") {
            bool use_rpc = false;
            bool buffered = false;
            uint32_t flush_ms = 50;
            forkfs::String remote_name;
            forkfs::String endpoint;
            forkfs::String repo_id;
            forkfs::String token;
            forkfs::String ca_cert_path;
            forkfs::String client_cert_path;
            forkfs::String client_key_path;
            size_t read_cache_bytes = 64 * 1024 * 1024;
            for (int i = 5; i < argc; ++i) {
                forkfs::String arg = argv[i];
                if (arg == "--rpc") { use_rpc = true; }
                else if (arg == "--buffered") { buffered = true; }
                else if (arg == "--flush-ms" && i + 1 < argc) {
                    char* end = nullptr;
                    unsigned long v = std::strtoul(argv[++i], &end, 10);
                    if (!end || *end != '\0' || v > 60000) throw std::runtime_error("invalid --flush-ms value");
                    flush_ms = static_cast<uint32_t>(v);
                } else if (arg == "--remote" && i + 1 < argc) {
                    remote_name = argv[++i];
                } else if (arg == "--endpoint" && i + 1 < argc) {
                    endpoint = argv[++i];
                } else if (arg == "--repo-id" && i + 1 < argc) {
                    repo_id = argv[++i];
                } else if (arg == "--token" && i + 1 < argc) {
                    token = argv[++i];
                } else if (arg == "--token-env" && i + 1 < argc) {
                    const char* env_val = std::getenv(argv[++i]);
                    if (!env_val || *env_val == '\0') throw std::runtime_error("serve --token-env variable unset or empty");
                    token = env_val;
                } else if (arg == "--ca-cert" && i + 1 < argc) {
                    ca_cert_path = argv[++i];
                } else if (arg == "--client-cert" && i + 1 < argc) {
                    client_cert_path = argv[++i];
                } else if (arg == "--client-key" && i + 1 < argc) {
                    client_key_path = argv[++i];
                } else if (arg == "--read-cache-bytes" && i + 1 < argc) {
                    char* end = nullptr;
                    unsigned long long v = std::strtoull(argv[++i], &end, 10);
                    if (!end || *end != '\0' || v < 65536) throw std::runtime_error("invalid --read-cache-bytes value");
                    read_cache_bytes = static_cast<size_t>(v);
                } else {
                    throw std::runtime_error(("invalid serve option: " + arg).c_str());
                }
            }
            umask(0077);
            struct sigaction action{};
            action.sa_handler = stop;
            sigemptyset(&action.sa_mask);
            if (sigaction(SIGINT, &action, nullptr) < 0 || sigaction(SIGTERM, &action, nullptr) < 0)
                fail("install signal handlers");
            signal(SIGPIPE, SIG_IGN);
            forkfs::Container container(argv[2]);
            if (buffered) container.set_durability(forkfs::DurabilityMode::Buffered, flush_ms);

            std::shared_ptr<forkfs::TieredRevisionService> tiered;
            if (!remote_name.empty() && !endpoint.empty()) {
                throw std::runtime_error("serve accepts either --remote or --endpoint, not both");
            }
            if (!remote_name.empty()) {
                auto prof = container.get_remote(remote_name);
                if (!prof) throw std::runtime_error(("remote not found: " + remote_name).c_str());
                endpoint = prof->endpoint;
                if (repo_id.empty()) repo_id = prof->repository_id;
            }
            if (!endpoint.empty()) {
                if (token.empty()) {
                    if (const char* env_tok = std::getenv("FORKFS_REVISION_TOKEN"); env_tok && *env_tok != '\0') {
                        token = env_tok;
                    }
                }
                if (ca_cert_path.empty()) {
                    if (const char* env_ca = std::getenv("FORKFS_CA_CERT"); env_ca && *env_ca != '\0') {
                        ca_cert_path = env_ca;
                    }
                }
                if (client_cert_path.empty()) {
                    if (const char* env_cc = std::getenv("FORKFS_CLIENT_CERT"); env_cc && *env_cc != '\0') {
                        client_cert_path = env_cc;
                    }
                }
                if (client_key_path.empty()) {
                    if (const char* env_ck = std::getenv("FORKFS_CLIENT_KEY"); env_ck && *env_ck != '\0') {
                        client_key_path = env_ck;
                    }
                }
                forkfs::RemoteServiceConfig rcfg;
                rcfg.endpoint = endpoint;
                rcfg.repository_id = repo_id.empty() ? container.repository_id() : repo_id;
                rcfg.bearer_token = token;
                rcfg.ca_cert_path = ca_cert_path;
                rcfg.client_cert_path = client_cert_path;
                rcfg.client_key_path = client_key_path;
                rcfg.read_cache_bytes = read_cache_bytes;
                tiered = forkfs::TieredRevisionService::create(container, std::move(rcfg), remote_name);
                tiered->attach();
            }
            serve(container, argv[4], use_rpc);
            if (tiered) tiered->detach();
        } else throw std::runtime_error("invalid arguments; use forkfsd --help");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "forkfsd: " << e.what() << '\n';
        return 1;
    }
}
