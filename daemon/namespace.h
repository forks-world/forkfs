#pragma once
#include "container.h"
#include "filesystem_limits.h"
#include <functional>
#include <map>

namespace forkfs {
struct InodeInfo {
    std::string id;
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
        std::string view_,prefix_,after_;bool revision_=false,done_=false;
        std::array<unsigned char,32> manifest_{};
    };
    struct DirectoryEntry {std::string name;InodeInfo inode;};
    struct DirectoryPage {std::vector<std::string> names;bool eof;std::vector<DirectoryEntry> entries;};
    DirectoryCursor open_directory(const std::string& path) const;
    DirectoryCursor open_directory_inode(const std::string& id) const;
    DirectoryPage read_directory(DirectoryCursor& cursor,size_t limit,bool attributes=false) const;
    void rewind_directory(DirectoryCursor& cursor) const;
    enum class Access {Read,Write,ReadWrite};
    struct OpenOptions {bool create=false,exclusive=false,truncate=false;uint32_t mode=0644;bool append=false,nofollow=false,symlink=false;
        // Frontends supply already positioned writes; they must still pass EOF checks.
        bool positioned_append=false,fifo=false,directory=false;};
    explicit Namespace(Container& container,std::string view="main",bool revision=false)
        :container_(container),view_(std::move(view)),revision_(revision) {}
    // Stateless page over two immutable revisions with an exclusive path cursor.
    std::string diff(const std::string& before,const std::string& after,
                     const std::string& after_path="",size_t limit=64) const;
    std::string revision_history(const std::string& tip,const std::string& after_id="",size_t limit=64) const;
    std::string snapshot(const std::string& name);
    std::string restore(const std::string& revision,const std::string& safety_revision);
    std::string merge(const std::string& base,const std::string& source,
                      const std::optional<std::string>& expected_token=std::nullopt);
    std::string discard_plan(const std::string& name) const;
    // The RPC dispatcher excludes mounts and directory cursors before online removal.
    std::string drop_world(const std::string& name,
                           const std::optional<std::string>& expected_token = std::nullopt);
    // Offline or online (token-fenced) retention; descendants and other roots keep their data.
    std::string forget_revision_plan(const std::string& name) const;
    std::string forget_revision(const std::string& name,
                                const std::optional<std::string>& expected_token = std::nullopt);
    void fork(const std::string& revision,const std::string& world);
    std::vector<std::string> worlds() const;
    std::vector<std::string> revisions() const;
    void initialize();
    std::string volume_name() const;
    void set_volume_name(const std::string& name);
    void compact();
    size_t run_count() const;
    void mkdir(const std::string& path,uint32_t mode=0755);
    std::pair<InodeInfo,InodeInfo> mkdir_inode(const std::string& parent_id,const std::string& name,uint64_t mode);
    void mkfifo(const std::string& path,uint32_t mode=0644);
    void mksocket(const std::string& path,uint32_t mode=0777);
    std::string path_for_inode(const std::string& id) const;
    InodeInfo stat_inode(const std::string& id) const;
    InodeInfo lookup_inode(const std::string& parent_id,const std::string& name) const;
    std::pair<InodeInfo,InodeInfo> create_file_inode(const std::string& parent_id,const std::string& name,uint64_t mode);
    void write(const std::string& path,const std::vector<unsigned char>& value);
    void clone_file(const std::string& source,const std::string& target);
    void replace_file(const std::string& path,const std::vector<unsigned char>& value);
    void write_at(const std::string& path,uint64_t offset,const std::vector<unsigned char>& value);
    uint64_t append(const std::string& path,const std::vector<unsigned char>& value);
    void truncate(const std::string& path,uint64_t size);
    void punch_hole(const std::string& path,uint64_t offset,uint64_t length);
    std::vector<unsigned char> read(const std::string& path) const;
    // Query only: kernel/caller owns the file position. Data is conservative at 64 KiB chunk granularity.
    uint64_t seek_region(const std::string& path,uint64_t offset,bool data) const;
    uint64_t handle_seek_region(const std::string& handle,uint64_t offset,bool data) const;
    std::vector<unsigned char> read_at(const std::string& path,uint64_t offset,uint64_t count) const;
    std::vector<std::string> list(const std::string& path) const;
    InodeInfo stat(const std::string& path) const;
    void set_attributes(const std::string& path,const Attributes& attributes);
    void set_link_attributes(const std::string& path,const Attributes& attributes);
    void handle_set_attributes(const std::string& handle,const Attributes& attributes);
    InodeInfo lstat(const std::string& path) const;
    void symlink(const std::string& target,const std::string& path);
    std::string readlink(const std::string& path) const;
    std::string readlink_inode(const std::string& id,InodeInfo* attributes=nullptr) const;
    enum class XattrPolicy {Upsert,Create,Replace};
    static XattrPolicy xattr_policy(const std::string& value);
    std::vector<unsigned char> get_xattr(const std::string& path,const std::string& name) const {return read_xattr(path,name,XattrTarget::Path);}
    std::vector<std::string> list_xattrs(const std::string& path) const {return read_xattr_names(path,XattrTarget::Path);}
    void set_xattr(const std::string& path,const std::string& name,const std::vector<unsigned char>& value,XattrPolicy policy=XattrPolicy::Upsert) {edit_xattr(path,name,value,policy,XattrTarget::Path);}
    void remove_xattr(const std::string& path,const std::string& name) {edit_xattr(path,name,std::nullopt,XattrPolicy::Upsert,XattrTarget::Path);}
    std::vector<unsigned char> handle_get_xattr(const std::string& handle,const std::string& name) const {return read_xattr(handle,name,XattrTarget::Handle);}
    std::vector<std::string> handle_list_xattrs(const std::string& handle) const {return read_xattr_names(handle,XattrTarget::Handle);}
    void handle_set_xattr(const std::string& handle,const std::string& name,const std::vector<unsigned char>& value,XattrPolicy policy=XattrPolicy::Upsert) {edit_xattr(handle,name,value,policy,XattrTarget::Handle);}
    void handle_remove_xattr(const std::string& handle,const std::string& name) {edit_xattr(handle,name,std::nullopt,XattrPolicy::Upsert,XattrTarget::Handle);}
    std::vector<unsigned char> get_xattr_inode(const std::string& id,const std::string& name) const {return read_xattr(id,name,XattrTarget::Inode);}
    std::vector<std::string> list_xattrs_inode(const std::string& id) const {return read_xattr_names(id,XattrTarget::Inode);}
    void set_xattr_inode(const std::string& id,const std::string& name,const std::vector<unsigned char>& value,
                         XattrPolicy policy,InodeInfo* attributes=nullptr) {edit_xattr(id,name,value,policy,XattrTarget::Inode,attributes);}
    void remove_xattr_inode(const std::string& id,const std::string& name,InodeInfo* attributes=nullptr) {
        edit_xattr(id,name,std::nullopt,XattrPolicy::Upsert,XattrTarget::Inode,attributes);
    }

    void rename(const std::string& source,const std::string& target);
    void rename_exclusive(const std::string& source,const std::string& target);
    void exchange(const std::string& source,const std::string& target);
    void link(const std::string& source,const std::string& target);
    void remove(const std::string& path,bool directory);
    void verify() const;
    std::string open(const std::string& path,Access access=Access::Read);
    std::string open(const std::string& path,Access access,const OpenOptions& options);
    std::string open_inode(const std::string& id,Access access,bool positioned_append);
    std::string dup(const std::string& handle);
    enum class Seek {Set,Current,End};
    enum class Lock {Shared,Exclusive,Unlock};
    bool try_lock(const std::string& handle,Lock mode);
    bool try_lock_range(const std::string& handle,Lock mode,uint64_t start,uint64_t length);
    uint64_t seek(const std::string& handle,int64_t offset,Seek origin);
    std::vector<unsigned char> handle_read_next(const std::string& handle,uint64_t count);
    size_t handle_write_next(const std::string& handle,const std::vector<unsigned char>& value);
    void close(const std::string& handle);
    InodeInfo handle_stat(const std::string& handle) const;
    InodeInfo handle_mkdir(const std::string& handle,const std::string& name,uint64_t mode=0777);
    std::vector<unsigned char> handle_read(const std::string& handle,uint64_t offset,uint64_t count) const;
    void handle_write(const std::string& handle,uint64_t offset,const std::vector<unsigned char>& value);
    void handle_writeback(const std::string& handle,uint64_t offset,const std::vector<unsigned char>& value);
    uint64_t handle_append(const std::string& handle,const std::vector<unsigned char>& value);
    void handle_truncate(const std::string& handle,uint64_t size);
    void handle_punch_hole(const std::string& handle,uint64_t offset,uint64_t length);
private:
    NamespaceView read_view_locked() const;
    DirectoryCursor pin_directory_locked(const NamespaceView& view,const InodeInfo& directory) const;
    InodeInfo stat_path(const std::string& path,bool follow_final) const;
    std::string path_for_inode_locked(const NamespaceView& view,const std::string& id,
                                      InodeInfo* resolved_inode=nullptr) const;
    friend class Container;
    void remember_path(const std::string& id,const std::string& path) const noexcept;
    void set_path_attributes(const std::string& path,const Attributes& attributes,bool follow_final);
    void require_offline_locked() const;
    static void recover_orphans(Container& container);
    void verify_locked() const;
    void allocation_info(InodeInfo& inode,const NamespaceView& view) const;
    std::array<unsigned char,32> prepare_snapshot_locked(const NamespaceView& view,const std::string& name,std::vector<Mutation>& batch);
    const Container::OpenHandle& find_handle(const std::string& handle) const;
    std::string new_handle_token_locked(const std::string& inode_id) const;
    void edit_handle(const std::string& handle,const std::function<bool(FileContent&,bool)>& edit,const std::function<void()>& committed={});
    std::vector<unsigned char> read_handle_locked(const Container::OpenHandle& info,uint64_t offset,uint64_t count) const;
    friend class FileContent;
    struct Changes:std::map<std::string,std::optional<std::vector<unsigned char>>> {
        std::vector<std::pair<std::string,std::string>> erased;
        std::map<std::string,std::array<unsigned char,32>> references;
        bool empty() const {return std::map<std::string,std::optional<std::vector<unsigned char>>>::empty() && references.empty() && erased.empty();}
        void erase_range(const std::string& lower,const std::string& upper) {
            erase(lower_bound(lower),lower_bound(upper));
            for(auto it=references.lower_bound(lower);it!=references.end() && it->first<upper;)it=references.erase(it);
            erased.emplace_back(lower,upper);
        }
    };
    InodeInfo stage_empty_file(const NamespaceView& view,InodeInfo& parent,const std::string& key,uint32_t mode,
                               Changes& changes);
    InodeInfo stage_directory(const NamespaceView& view,InodeInfo& parent,const std::string& key,uint32_t mode,
                              Changes& changes);
    void validate_open_options(Access access,const OpenOptions& options) const;
    std::string finish_open_locked(const NamespaceView& view,const std::string& path,const std::string& id,
                                   Access access,const OpenOptions& options,Changes& changes,InodeInfo* existing);
    std::pair<InodeInfo,bool> xattr_inode(const NamespaceView& view,const std::string& target,XattrTarget kind) const;
    std::vector<unsigned char> read_xattr(const std::string& target,const std::string& name,XattrTarget kind) const;
    std::vector<std::string> read_xattr_names(const std::string& target,XattrTarget kind) const;
    void edit_xattr(const std::string& target,const std::string& name,const std::optional<std::vector<unsigned char>>& value,
                    XattrPolicy policy,XattrTarget kind,InodeInfo* attributes=nullptr);
    void retire(const NamespaceView& view,Changes& changes,const InodeInfo& inode);
    // Publication consumes staged payloads in changes.
    void commit_changes(const NamespaceView& view,Changes& changes);
    void commit_orphan_changes(const NamespaceView& retained,const std::string& prefix,const InodeInfo& inode,Changes& changes);
    Container& container_;
    std::string view_;
    bool revision_;
    void update(const std::function<void(const NamespaceView&,Changes&)>& operation);
    void rename_impl(const std::string& source,const std::string& target,bool exclusive);
    void edit_content(const std::string& path,const std::function<bool(FileContent&)>& edit);
};
}
