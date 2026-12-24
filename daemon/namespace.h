#pragma once
#include "forkfs_string.h"
#include "container.h"
#include "filesystem_limits.h"
#include <functional>
#include <map>

namespace forkfs {
struct InodeInfo {
    forkfs::String id;
    bool directory;
    uint32_t mode;
    uint64_t links, size, modified_ns, changed_ns;
    bool symlink=false;
    bool chunked=false;
    bool xattrs=false;
    uint64_t accessed_ns=0, birth_ns=0;
    // Derived backed data allocation in 512-byte units, not exclusive ownership
    // of LevelDB/SST bytes. Not serialized into the inode record.
    uint64_t allocated_size=0;
    uint32_t flags=0;
    bool fifo=false;
    bool socket=false;
};
class NamespaceView;
class FileContent;
class Namespace {
    enum class XattrTarget {Path,Handle,Inode};
public:
    static constexpr uint64_t maximum_file_size=maximum_file_bytes;
    static constexpr size_t maximum_io_size=256*1024;
    static constexpr size_t maximum_xattr_count=128;
    static constexpr uint64_t maximum_xattr_storage_bytes=8*1024*1024;
    struct Attributes {std::optional<uint32_t> mode;std::optional<uint64_t> modified_ns;std::optional<uint64_t> size;std::optional<uint64_t> accessed_ns,birth_ns;std::optional<uint32_t> flags;};
    class DirectoryCursor {
        friend class Namespace;
        std::weak_ptr<const int> lifetime_;
        std::shared_ptr<const std::array<unsigned char,32>> gc_pin_;
        forkfs::String view_,prefix_,after_;bool revision_=false,done_=false;
        std::array<unsigned char,32> manifest_{};
    };
    struct DirectoryEntry {forkfs::String name;InodeInfo inode;};
    struct DirectoryPage {std::vector<forkfs::String> names;bool eof;std::vector<DirectoryEntry> entries;};
    DirectoryCursor open_directory(const forkfs::String& path) const;
    DirectoryCursor open_directory_inode(const forkfs::String& id) const;
    DirectoryPage read_directory(DirectoryCursor& cursor,size_t limit,bool attributes=false) const;
    void rewind_directory(DirectoryCursor& cursor) const;
    enum class Access {Read,Write,ReadWrite};
    struct OpenOptions {bool create=false,exclusive=false,truncate=false;uint32_t mode=0644;bool append=false,nofollow=false,symlink=false;
        // Frontends supply already positioned writes; they must still pass EOF checks.
        bool positioned_append=false,fifo=false,directory=false;};
    explicit Namespace(Container& container,forkfs::String view="main",bool revision=false)
        :container_(container),view_(std::move(view)),revision_(revision) {}
    // Stateless page over two immutable revisions with an exclusive path cursor.
    forkfs::String diff(const forkfs::String& before,const forkfs::String& after,
                     const forkfs::String& after_path="",size_t limit=64) const;
    forkfs::String revision_history(const forkfs::String& tip,const forkfs::String& after_id="",size_t limit=64) const;
    forkfs::String snapshot(const forkfs::String& name);
    forkfs::String restore(const forkfs::String& revision,const forkfs::String& safety_revision);
    forkfs::String merge(const forkfs::String& base,const forkfs::String& source,
                      const std::optional<forkfs::String>& expected_token=std::nullopt);
    forkfs::String discard_plan(const forkfs::String& name) const;
    // The RPC dispatcher excludes mounts and directory cursors before online removal.
    forkfs::String drop_world(const forkfs::String& name,
                           const std::optional<forkfs::String>& expected_token = std::nullopt);
    // Offline or online (token-fenced) retention; descendants and other roots keep their data.
    forkfs::String forget_revision_plan(const forkfs::String& name) const;
    forkfs::String forget_revision(const forkfs::String& name,
                                const std::optional<forkfs::String>& expected_token = std::nullopt);
    void fork(const forkfs::String& revision,const forkfs::String& world);
    std::vector<forkfs::String> worlds() const;
    std::vector<forkfs::String> revisions() const;
    void initialize();
    forkfs::String volume_name() const;
    void set_volume_name(const forkfs::String& name);
    void compact();
    size_t run_count() const;
    void mkdir(const forkfs::String& path,uint32_t mode=0755);
    std::pair<InodeInfo,InodeInfo> mkdir_inode(const forkfs::String& parent_id,const forkfs::String& name,uint64_t mode);
    void mkfifo(const forkfs::String& path,uint32_t mode=0644);
    void mksocket(const forkfs::String& path,uint32_t mode=0777);
    forkfs::String path_for_inode(const forkfs::String& id) const;
    InodeInfo stat_inode(const forkfs::String& id) const;
    InodeInfo lookup_inode(const forkfs::String& parent_id,const forkfs::String& name) const;
    std::pair<InodeInfo,InodeInfo> create_file_inode(const forkfs::String& parent_id,const forkfs::String& name,uint64_t mode);
    void write(const forkfs::String& path,const std::vector<unsigned char>& value);
    void clone_file(const forkfs::String& source,const forkfs::String& target);
    void replace_file(const forkfs::String& path,const std::vector<unsigned char>& value);
    void write_at(const forkfs::String& path,uint64_t offset,const std::vector<unsigned char>& value);
    uint64_t append(const forkfs::String& path,const std::vector<unsigned char>& value);
    void truncate(const forkfs::String& path,uint64_t size);
    void punch_hole(const forkfs::String& path,uint64_t offset,uint64_t length);
    std::vector<unsigned char> read(const forkfs::String& path) const;
    // Query only: kernel/caller owns the file position. Data is conservative at 64 KiB chunk granularity.
    uint64_t seek_region(const forkfs::String& path,uint64_t offset,bool data) const;
    uint64_t handle_seek_region(const forkfs::String& handle,uint64_t offset,bool data) const;
    std::vector<unsigned char> read_at(const forkfs::String& path,uint64_t offset,uint64_t count) const;
    std::vector<forkfs::String> list(const forkfs::String& path) const;
    InodeInfo stat(const forkfs::String& path) const;
    void set_attributes(const forkfs::String& path,const Attributes& attributes);
    void set_link_attributes(const forkfs::String& path,const Attributes& attributes);
    void handle_set_attributes(const forkfs::String& handle,const Attributes& attributes);
    InodeInfo lstat(const forkfs::String& path) const;
    void symlink(const forkfs::String& target,const forkfs::String& path);
    forkfs::String readlink(const forkfs::String& path) const;
    forkfs::String readlink_inode(const forkfs::String& id,InodeInfo* attributes=nullptr) const;
    enum class XattrPolicy {Upsert,Create,Replace};
    static XattrPolicy xattr_policy(const forkfs::String& value);
    std::vector<unsigned char> get_xattr(const forkfs::String& path,const forkfs::String& name) const {return read_xattr(path,name,XattrTarget::Path);}
    std::vector<forkfs::String> list_xattrs(const forkfs::String& path) const {return read_xattr_names(path,XattrTarget::Path);}
    void set_xattr(const forkfs::String& path,const forkfs::String& name,const std::vector<unsigned char>& value,XattrPolicy policy=XattrPolicy::Upsert) {edit_xattr(path,name,value,policy,XattrTarget::Path);}
    void remove_xattr(const forkfs::String& path,const forkfs::String& name) {edit_xattr(path,name,std::nullopt,XattrPolicy::Upsert,XattrTarget::Path);}
    std::vector<unsigned char> handle_get_xattr(const forkfs::String& handle,const forkfs::String& name) const {return read_xattr(handle,name,XattrTarget::Handle);}
    std::vector<forkfs::String> handle_list_xattrs(const forkfs::String& handle) const {return read_xattr_names(handle,XattrTarget::Handle);}
    void handle_set_xattr(const forkfs::String& handle,const forkfs::String& name,const std::vector<unsigned char>& value,XattrPolicy policy=XattrPolicy::Upsert) {edit_xattr(handle,name,value,policy,XattrTarget::Handle);}
    void handle_remove_xattr(const forkfs::String& handle,const forkfs::String& name) {edit_xattr(handle,name,std::nullopt,XattrPolicy::Upsert,XattrTarget::Handle);}
    std::vector<unsigned char> get_xattr_inode(const forkfs::String& id,const forkfs::String& name) const {return read_xattr(id,name,XattrTarget::Inode);}
    std::vector<forkfs::String> list_xattrs_inode(const forkfs::String& id) const {return read_xattr_names(id,XattrTarget::Inode);}
    void set_xattr_inode(const forkfs::String& id,const forkfs::String& name,const std::vector<unsigned char>& value,
                         XattrPolicy policy,InodeInfo* attributes=nullptr) {edit_xattr(id,name,value,policy,XattrTarget::Inode,attributes);}
    void remove_xattr_inode(const forkfs::String& id,const forkfs::String& name,InodeInfo* attributes=nullptr) {
        edit_xattr(id,name,std::nullopt,XattrPolicy::Upsert,XattrTarget::Inode,attributes);
    }

    void rename(const forkfs::String& source,const forkfs::String& target);
    void rename_exclusive(const forkfs::String& source,const forkfs::String& target);
    void exchange(const forkfs::String& source,const forkfs::String& target);
    void link(const forkfs::String& source,const forkfs::String& target);
    void remove(const forkfs::String& path,bool directory);
    void verify() const;
    forkfs::String open(const forkfs::String& path,Access access=Access::Read);
    forkfs::String open(const forkfs::String& path,Access access,const OpenOptions& options);
    forkfs::String open_inode(const forkfs::String& id,Access access,bool positioned_append);
    forkfs::String dup(const forkfs::String& handle);
    enum class Seek {Set,Current,End};
    enum class Lock {Shared,Exclusive,Unlock};
    bool try_lock(const forkfs::String& handle,Lock mode);
    bool try_lock_range(const forkfs::String& handle,Lock mode,uint64_t start,uint64_t length);
    uint64_t seek(const forkfs::String& handle,int64_t offset,Seek origin);
    std::vector<unsigned char> handle_read_next(const forkfs::String& handle,uint64_t count);
    size_t handle_write_next(const forkfs::String& handle,const std::vector<unsigned char>& value);
    void close(const forkfs::String& handle);
    InodeInfo handle_stat(const forkfs::String& handle) const;
    InodeInfo handle_mkdir(const forkfs::String& handle,const forkfs::String& name,uint64_t mode=0777);
    std::vector<unsigned char> handle_read(const forkfs::String& handle,uint64_t offset,uint64_t count) const;
    void handle_write(const forkfs::String& handle,uint64_t offset,const std::vector<unsigned char>& value);
    void handle_writeback(const forkfs::String& handle,uint64_t offset,const std::vector<unsigned char>& value);
    uint64_t handle_append(const forkfs::String& handle,const std::vector<unsigned char>& value);
    void handle_truncate(const forkfs::String& handle,uint64_t size);
    void handle_punch_hole(const forkfs::String& handle,uint64_t offset,uint64_t length);
private:
    NamespaceView read_view_locked() const;
    DirectoryCursor pin_directory_locked(const NamespaceView& view,const InodeInfo& directory) const;
    InodeInfo stat_path(const forkfs::String& path,bool follow_final) const;
    forkfs::String path_for_inode_locked(const NamespaceView& view,const forkfs::String& id,
                                      InodeInfo* resolved_inode=nullptr) const;
    friend class Container;
    void remember_path(const forkfs::String& id,const forkfs::String& path) const noexcept;
    void set_path_attributes(const forkfs::String& path,const Attributes& attributes,bool follow_final);
    void require_offline_locked() const;
    static void recover_orphans(Container& container);
    void verify_locked() const;
    void allocation_info(InodeInfo& inode,const NamespaceView& view) const;
    std::array<unsigned char,32> prepare_snapshot_locked(const NamespaceView& view,const forkfs::String& name,std::vector<Mutation>& batch);
    const Container::OpenHandle& find_handle(const forkfs::String& handle) const;
    forkfs::String new_handle_token_locked(const forkfs::String& inode_id) const;
    void edit_handle(const forkfs::String& handle,const std::function<bool(FileContent&,bool)>& edit,const std::function<void()>& committed={});
    std::vector<unsigned char> read_handle_locked(const Container::OpenHandle& info,uint64_t offset,uint64_t count) const;
    friend class FileContent;
    struct Changes:std::map<forkfs::String,std::optional<std::vector<unsigned char>>> {
        std::vector<std::pair<forkfs::String,forkfs::String>> erased;
        std::map<forkfs::String,std::array<unsigned char,32>> references;
        bool empty() const {return std::map<forkfs::String,std::optional<std::vector<unsigned char>>>::empty() && references.empty() && erased.empty();}
        void erase_range(const forkfs::String& lower,const forkfs::String& upper) {
            erase(lower_bound(lower),lower_bound(upper));
            for(auto it=references.lower_bound(lower);it!=references.end() && it->first<upper;)it=references.erase(it);
            erased.emplace_back(lower,upper);
        }
    };
    InodeInfo stage_empty_file(const NamespaceView& view,InodeInfo& parent,const forkfs::String& key,uint32_t mode,
                               Changes& changes);
    InodeInfo stage_directory(const NamespaceView& view,InodeInfo& parent,const forkfs::String& key,uint32_t mode,
                              Changes& changes);
    void validate_open_options(Access access,const OpenOptions& options) const;
    forkfs::String finish_open_locked(const NamespaceView& view,const forkfs::String& path,const forkfs::String& id,
                                   Access access,const OpenOptions& options,Changes& changes,InodeInfo* existing);
    std::pair<InodeInfo,bool> xattr_inode(const NamespaceView& view,const forkfs::String& target,XattrTarget kind) const;
    std::vector<unsigned char> read_xattr(const forkfs::String& target,const forkfs::String& name,XattrTarget kind) const;
    std::vector<forkfs::String> read_xattr_names(const forkfs::String& target,XattrTarget kind) const;
    void edit_xattr(const forkfs::String& target,const forkfs::String& name,const std::optional<std::vector<unsigned char>>& value,
                    XattrPolicy policy,XattrTarget kind,InodeInfo* attributes=nullptr);
    void retire(const NamespaceView& view,Changes& changes,const InodeInfo& inode);
    // Publication consumes staged payloads in changes.
    void commit_changes(const NamespaceView& view,Changes& changes);
    void commit_orphan_changes(const NamespaceView& retained,const forkfs::String& prefix,const InodeInfo& inode,Changes& changes);
    Container& container_;
    forkfs::String view_;
    bool revision_;
    void update(const std::function<void(const NamespaceView&,Changes&)>& operation);
    void rename_impl(const forkfs::String& source,const forkfs::String& target,bool exclusive);
    void edit_content(const forkfs::String& path,const std::function<bool(FileContent&)>& edit);
};
}
