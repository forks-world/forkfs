#define FUSE_USE_VERSION 312
#include <fuse3/fuse_lowlevel.h>

#include "rpc.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/falloc.h>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

using namespace forkfs;

// ---- Minimal JSON parser for forkfsd RPC replies ----
struct JsonCursor {
    std::string_view s;
    size_t pos = 0;

    void skip_ws() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) ++pos;
    }
    bool consume(char c) {
        skip_ws();
        if (pos < s.size() && s[pos] == c) { ++pos; return true; }
        return false;
    }
    bool parse_string(forkfs::String &out) {
        skip_ws();
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= s.size()) return false;
                char e = s[pos++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos + 4 > s.size()) return false;
                        unsigned cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = s[pos++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                            else return false;
                        }
                        if (cp < 0x80) out.push_back((char)cp);
                        else if (cp < 0x800) {
                            out.push_back((char)(0xC0 | (cp >> 6)));
                            out.push_back((char)(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back((char)(0xE0 | (cp >> 12)));
                            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back((char)(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool parse_u64(uint64_t &out) {
        skip_ws();
        if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
        uint64_t v = 0;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            v = v * 10 + (uint64_t)(s[pos++] - '0');
        }
        out = v;
        return true;
    }
    bool parse_bool(bool &out) {
        skip_ws();
        if (s.substr(pos, 4) == "true") { pos += 4; out = true; return true; }
        if (s.substr(pos, 5) == "false") { pos += 5; out = false; return true; }
        return false;
    }
    bool skip_value() {
        skip_ws();
        if (pos >= s.size()) return false;
        char c = s[pos];
        if (c == '"') { forkfs::String tmp; return parse_string(tmp); }
        if (c == '{') {
            ++pos;
            if (consume('}')) return true;
            while (true) {
                forkfs::String k;
                if (!parse_string(k) || !consume(':') || !skip_value()) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos;
            if (consume(']')) return true;
            while (true) {
                if (!skip_value()) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == 't') { bool b; return parse_bool(b); }
        if (c == 'f') { bool b; return parse_bool(b); }
        if (s.substr(pos, 4) == "null") { pos += 4; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            if (c == '-') ++pos;
            while (pos < s.size() && ((s[pos] >= '0' && s[pos] <= '9') || s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E' || s[pos] == '+' || s[pos] == '-')) ++pos;
            return true;
        }
        return false;
    }
};

struct ParsedInode {
    forkfs::String inode_id;
    bool directory = false;
    bool symlink = false;
    bool fifo = false;
    bool socket = false;
    uint32_t mode = 0644;
    uint64_t links = 1;
    uint64_t size = 0;
    uint64_t allocated_size = 0;
    uint64_t modified_ns = 0;
    uint64_t changed_ns = 0;
    uint64_t accessed_ns = 0;
    uint64_t birth_ns = 0;
};

bool parse_inode_obj(JsonCursor &c, ParsedInode &out) {
    if (!c.consume('{')) return false;
    if (c.consume('}')) return true;
    while (true) {
        forkfs::String key;
        if (!c.parse_string(key) || !c.consume(':')) return false;
        if (key == "inode_id") { if (!c.parse_string(out.inode_id)) return false; }
        else if (key == "directory") { if (!c.parse_bool(out.directory)) return false; }
        else if (key == "symlink") { if (!c.parse_bool(out.symlink)) return false; }
        else if (key == "fifo") { if (!c.parse_bool(out.fifo)) return false; }
        else if (key == "socket") { if (!c.parse_bool(out.socket)) return false; }
        else if (key == "mode") { uint64_t v = 0; if (!c.parse_u64(v)) return false; out.mode = (uint32_t)v; }
        else if (key == "links") { if (!c.parse_u64(out.links)) return false; }
        else if (key == "size") { if (!c.parse_u64(out.size)) return false; }
        else if (key == "allocated_size") { if (!c.parse_u64(out.allocated_size)) return false; }
        else if (key == "modified_ns") { if (!c.parse_u64(out.modified_ns)) return false; }
        else if (key == "changed_ns") { if (!c.parse_u64(out.changed_ns)) return false; }
        else if (key == "accessed_ns") { if (!c.parse_u64(out.accessed_ns)) return false; }
        else if (key == "birth_ns") { if (!c.parse_u64(out.birth_ns)) return false; }
        else { if (!c.skip_value()) return false; }
        if (c.consume('}')) return true;
        if (!c.consume(',')) return false;
    }
}

bool parse_string_field(std::string_view json, std::string_view field, forkfs::String &out) {
    JsonCursor c{json, 0};
    if (!c.consume('{')) return false;
    if (c.consume('}')) return false;
    while (true) {
        forkfs::String key;
        if (!c.parse_string(key) || !c.consume(':')) return false;
        if (key == field) return c.parse_string(out);
        if (!c.skip_value()) return false;
        if (c.consume('}')) return false;
        if (!c.consume(',')) return false;
    }
}

bool parse_u64_field(std::string_view json, std::string_view field, uint64_t &out) {
    JsonCursor c{json, 0};
    if (!c.consume('{')) return false;
    if (c.consume('}')) return false;
    while (true) {
        forkfs::String key;
        if (!c.parse_string(key) || !c.consume(':')) return false;
        if (key == field) return c.parse_u64(out);
        if (!c.skip_value()) return false;
        if (c.consume('}')) return false;
        if (!c.consume(',')) return false;
    }
}

bool parse_string_array_field(std::string_view json, std::string_view field, std::vector<forkfs::String> &out) {
    JsonCursor c{json, 0};
    if (!c.consume('{')) return false;
    if (c.consume('}')) return false;
    while (true) {
        forkfs::String key;
        if (!c.parse_string(key) || !c.consume(':')) return false;
        if (key == field) {
            if (!c.consume('[')) return false;
            out.clear();
            if (c.consume(']')) return true;
            while (true) {
                forkfs::String s;
                if (!c.parse_string(s)) return false;
                out.push_back(std::move(s));
                if (c.consume(']')) return true;
                if (!c.consume(',')) return false;
            }
        }
        if (!c.skip_value()) return false;
        if (c.consume('}')) return false;
        if (!c.consume(',')) return false;
    }
}

struct DirPage {
    std::vector<std::pair<forkfs::String, ParsedInode>> entries;
    bool eof = true;
};

bool parse_dir_page(std::string_view json, DirPage &out) {
    JsonCursor c{json, 0};
    if (!c.consume('{')) return false;
    if (c.consume('}')) return true;
    while (true) {
        forkfs::String key;
        if (!c.parse_string(key) || !c.consume(':')) return false;
        if (key == "entries") {
            if (!c.consume('[')) return false;
            if (!c.consume(']')) {
                while (true) {
                    if (!c.consume('{')) return false;
                    forkfs::String name;
                    ParsedInode ino;
                    if (!c.consume('}')) {
                        while (true) {
                            forkfs::String ek;
                            if (!c.parse_string(ek) || !c.consume(':')) return false;
                            if (ek == "name") { if (!c.parse_string(name)) return false; }
                            else if (ek == "inode") { if (!parse_inode_obj(c, ino)) return false; }
                            else { if (!c.skip_value()) return false; }
                            if (c.consume('}')) break;
                            if (!c.consume(',')) return false;
                        }
                    }
                    out.entries.emplace_back(std::move(name), std::move(ino));
                    if (c.consume(']')) break;
                    if (!c.consume(',')) return false;
                }
            }
        } else if (key == "eof") {
            if (!c.parse_bool(out.eof)) return false;
        } else {
            if (!c.skip_value()) return false;
        }
        if (c.consume('}')) return true;
        if (!c.consume(',')) return false;
    }
}

struct State {
    forkfs::String socket_path;
    forkfs::String view = "main";
    bool revision = false;
    forkfs::String session_token;
    uint64_t lease_ms = 30000;
    double timeout = 1.0;
    bool writeback = false;
    uid_t uid = 0;
    gid_t gid = 0;

    std::mutex ino_mu;
    std::unordered_map<fuse_ino_t, forkfs::String> fuse_to_id;
    std::unordered_map<forkfs::String, fuse_ino_t> id_to_fuse;
    fuse_ino_t next_ino = 2;

    std::mutex keepalive_mu;
    std::condition_variable keepalive_cv;
    std::thread keepalive_thread;
    bool keepalive_stop = false;

    static constexpr size_t max_io_chunk = 256 * 1024;

    forkfs::String rpc(std::vector<forkfs::String> args, bool attach_session = true, bool attach_view = true) {
        if (attach_view) {
            args.push_back(revision ? "--revision" : "--world");
            args.push_back(view);
        }
        if (attach_session) {
            args.push_back("--session");
            args.push_back(session_token);
        }
        return request_rpc(socket_path, args);
    }

    fuse_ino_t intern_id(const forkfs::String &id) {
        std::lock_guard<std::mutex> lk(ino_mu);
        auto it = id_to_fuse.find(id);
        if (it != id_to_fuse.end()) return it->second;
        fuse_ino_t fino = next_ino++;
        id_to_fuse[id] = fino;
        fuse_to_id[fino] = id;
        return fino;
    }

    forkfs::String id_for(fuse_ino_t fino) {
        std::lock_guard<std::mutex> lk(ino_mu);
        auto it = fuse_to_id.find(fino);
        return it == fuse_to_id.end() ? forkfs::String() : it->second;
    }

    void fill_stat(fuse_ino_t fino, const ParsedInode &info, struct stat *sb) const {
        std::memset(sb, 0, sizeof(*sb));
        sb->st_ino = fino;
        mode_t type = S_IFREG;
        if (info.directory) type = S_IFDIR;
        else if (info.symlink) type = S_IFLNK;
        else if (info.fifo) type = S_IFIFO;
        else if (info.socket) type = S_IFSOCK;
        sb->st_mode = type | (info.mode & 07777);
        sb->st_nlink = info.links ? info.links : 1;
        sb->st_uid = uid;
        sb->st_gid = gid;
        sb->st_size = (off_t)info.size;
        sb->st_blksize = 4096;
        sb->st_blocks = (blkcnt_t)((info.allocated_size ? info.allocated_size : (info.size + 511) / 512));
        sb->st_mtim.tv_sec = (time_t)(info.modified_ns / 1000000000ULL);
        sb->st_mtim.tv_nsec = (long)(info.modified_ns % 1000000000ULL);
        sb->st_ctim.tv_sec = (time_t)(info.changed_ns / 1000000000ULL);
        sb->st_ctim.tv_nsec = (long)(info.changed_ns % 1000000000ULL);
        sb->st_atim.tv_sec = (time_t)(info.accessed_ns / 1000000000ULL);
        sb->st_atim.tv_nsec = (long)(info.accessed_ns % 1000000000ULL);
    }

    void start_keepalive() {
        uint64_t interval = lease_ms / 3;
        if (interval < 500) interval = 500;
        keepalive_thread = std::thread([this, interval]() {
            std::unique_lock<std::mutex> lk(keepalive_mu);
            while (!keepalive_stop) {
                keepalive_cv.wait_for(lk, std::chrono::milliseconds(interval),
                                      [this]() { return keepalive_stop; });
                if (keepalive_stop) break;
                lk.unlock();
                try {
                    (void)rpc({"session-keepalive", session_token}, false, false);
                } catch (...) {}
                lk.lock();
            }
        });
    }

    void stop_keepalive() {
        {
            std::lock_guard<std::mutex> lk(keepalive_mu);
            keepalive_stop = true;
            keepalive_cv.notify_all();
        }
        if (keepalive_thread.joinable()) keepalive_thread.join();
    }
};

State *get_state(fuse_req_t req) { return static_cast<State *>(fuse_req_userdata(req)); }

int map_error(const std::exception &ex) {
    if (auto *re = dynamic_cast<const RpcError *>(&ex)) {
        if (re->code > 0) return re->code;
    }
    return rpc_posix_error(ex.what());
}

struct OpenFile {
    forkfs::String handle;
    forkfs::String inode_id;
};

struct OpenDir {
    std::vector<std::pair<forkfs::String, struct stat>> entries;
};

void ll_init(void *userdata, struct fuse_conn_info *conn) {
    auto *st = static_cast<State *>(userdata);
    if (st->writeback && !st->revision && (conn->capable & FUSE_CAP_WRITEBACK_CACHE)) {
        conn->want |= FUSE_CAP_WRITEBACK_CACHE;
    }
    if (conn->capable & FUSE_CAP_FLOCK_LOCKS) {
        conn->want |= FUSE_CAP_FLOCK_LOCKS;
    }
}

void ll_lookup(fuse_req_t req, fuse_ino_t parent, const char *name) {
    auto *st = get_state(req);
    forkfs::String pid = st->id_for(parent);
    if (pid.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String reply = st->rpc({"inode-lookup", pid, name});
        ParsedInode info;
        JsonCursor c{reply, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        fuse_ino_t fino = st->intern_id(info.inode_id);
        fuse_entry_param e{};
        e.ino = fino;
        st->fill_stat(fino, info, &e.attr);
        e.attr_timeout = st->timeout;
        e.entry_timeout = st->timeout;
        fuse_reply_entry(req, &e);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    try {
        forkfs::String reply;
        if (fi && fi->fh) {
            auto *of = reinterpret_cast<OpenFile *>(fi->fh);
            reply = st->rpc({"fs-hstat", of->handle});
        } else {
            forkfs::String id = st->id_for(ino);
            if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
            reply = st->rpc({"inode-stat", id});
        }
        ParsedInode info;
        JsonCursor c{reply, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        struct stat sb {};
        st->fill_stat(ino, info, &sb);
        fuse_reply_attr(req, &sb, st->timeout);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

uint64_t now_ns() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void ll_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr, int valid, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String mode_s = (valid & FUSE_SET_ATTR_MODE) ? forkfs::to_string(attr->st_mode & 07777) : "-";
        forkfs::String size_s = (valid & FUSE_SET_ATTR_SIZE) ? forkfs::to_string((uint64_t)attr->st_size) : "-";
        forkfs::String mtime_s = "-";
        if (valid & FUSE_SET_ATTR_MTIME_NOW) mtime_s = forkfs::to_string(now_ns());
        else if (valid & FUSE_SET_ATTR_MTIME) {
            mtime_s = forkfs::to_string((uint64_t)attr->st_mtim.tv_sec * 1000000000ULL + (uint64_t)attr->st_mtim.tv_nsec);
        }
        forkfs::String atime_s = "-";
        if (valid & FUSE_SET_ATTR_ATIME_NOW) atime_s = forkfs::to_string(now_ns());
        else if (valid & FUSE_SET_ATTR_ATIME) {
            atime_s = forkfs::to_string((uint64_t)attr->st_atim.tv_sec * 1000000000ULL + (uint64_t)attr->st_atim.tv_nsec);
        }
        forkfs::String handle_s = (fi && fi->fh) ? reinterpret_cast<OpenFile *>(fi->fh)->handle : "-";
        forkfs::String reply = st->rpc({"inode-setattr-times", id, mode_s, size_s, mtime_s, atime_s, "-", handle_s});
        ParsedInode info;
        JsonCursor c{reply, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        struct stat sb {};
        st->fill_stat(ino, info, &sb);
        fuse_reply_attr(req, &sb, st->timeout);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    int acc = fi->flags & O_ACCMODE;
    if (st->revision && acc != O_RDONLY) { fuse_reply_err(req, EROFS); return; }
    forkfs::String mode = "r";
    if (acc == O_WRONLY) mode = st->writeback ? "rw" : "w";
    else if (acc == O_RDWR) mode = "rw";
    try {
        forkfs::String reply = st->rpc({"inode-open", id, mode});
        forkfs::String handle;
        if (!parse_string_field(reply, "handle", handle)) { fuse_reply_err(req, EIO); return; }
        if ((fi->flags & O_TRUNC) && acc != O_RDONLY) {
            try {
                (void)st->rpc({"fs-htruncate", handle, "0"});
            } catch (...) {
                try { (void)st->rpc({"fs-close", handle}); } catch (...) {}
                throw;
            }
        }
        fi->fh = (uint64_t)new OpenFile{std::move(handle), std::move(id)};
        fi->keep_cache = 1;
        fuse_reply_open(req, fi);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_create(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String pid = st->id_for(parent);
    if (pid.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String reply = st->rpc({"inode-create", pid, name, forkfs::to_string(mode & 07777)});
        forkfs::String handle;
        if (!parse_string_field(reply, "handle", handle)) { fuse_reply_err(req, EIO); return; }
        forkfs::String stat_reply = st->rpc({"fs-hstat", handle});
        ParsedInode info;
        JsonCursor c{stat_reply, 0};
        if (!parse_inode_obj(c, info)) {
            try { (void)st->rpc({"fs-close", handle}); } catch (...) {}
            fuse_reply_err(req, EIO);
            return;
        }
        fuse_ino_t fino = st->intern_id(info.inode_id);
        fuse_entry_param e{};
        e.ino = fino;
        st->fill_stat(fino, info, &e.attr);
        e.attr_timeout = st->timeout;
        e.entry_timeout = st->timeout;
        fi->fh = (uint64_t)new OpenFile{std::move(handle), info.inode_id};
        fi->keep_cache = 1;
        fuse_reply_create(req, &e, fi);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_read(fuse_req_t req, fuse_ino_t, size_t size, off_t off, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    auto *of = reinterpret_cast<OpenFile *>(fi->fh);
    if (!of) { fuse_reply_err(req, EBADF); return; }
    try {
        forkfs::String out;
        out.reserve(size);
        uint64_t pos = (uint64_t)off;
        size_t rem = size;
        while (rem > 0) {
            size_t chunk = rem > State::max_io_chunk ? State::max_io_chunk : rem;
            forkfs::String part = st->rpc({"fs-hread", of->handle, forkfs::to_string(pos), forkfs::to_string(chunk)});
            if (part.empty()) break;
            out.append(part);
            pos += part.size();
            rem -= part.size();
            if (part.size() < chunk) break;
        }
        fuse_reply_buf(req, out.data(), out.size());
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_write(fuse_req_t req, fuse_ino_t, const char *buf, size_t size, off_t off, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    auto *of = reinterpret_cast<OpenFile *>(fi->fh);
    if (!of) { fuse_reply_err(req, EBADF); return; }
    try {
        uint64_t pos = (uint64_t)off;
        size_t done = 0;
        while (done < size) {
            size_t chunk = (size - done) > State::max_io_chunk ? State::max_io_chunk : (size - done);
            forkfs::String data(buf + done, chunk);
            (void)st->rpc({"fs-hwrite", of->handle, forkfs::to_string(pos), std::move(data)});
            pos += chunk;
            done += chunk;
        }
        fuse_reply_write(req, done);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_flush(fuse_req_t req, fuse_ino_t, struct fuse_file_info *) { fuse_reply_err(req, 0); }

void ll_fsync(fuse_req_t req, fuse_ino_t, int, struct fuse_file_info *) {
    auto *st = get_state(req);
    try {
        (void)st->rpc({"inode-sync"});
        fuse_reply_err(req, 0);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_release(fuse_req_t req, fuse_ino_t, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    auto *of = reinterpret_cast<OpenFile *>(fi->fh);
    if (of) {
        try { (void)st->rpc({"fs-close", of->handle}); } catch (...) {}
        delete of;
    }
    fuse_reply_err(req, 0);
}

void ll_mkdir(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String pid = st->id_for(parent);
    if (pid.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String reply = st->rpc({"inode-mkdir", pid, name, forkfs::to_string(mode & 07777)});
        ParsedInode info;
        JsonCursor c{reply, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        fuse_ino_t fino = st->intern_id(info.inode_id);
        fuse_entry_param e{};
        e.ino = fino;
        st->fill_stat(fino, info, &e.attr);
        e.attr_timeout = st->timeout;
        e.entry_timeout = st->timeout;
        fuse_reply_entry(req, &e);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_mknod(fuse_req_t req, fuse_ino_t parent, const char *name, mode_t mode, dev_t) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String pid = st->id_for(parent);
    if (pid.empty()) { fuse_reply_err(req, ENOENT); return; }
    forkfs::String op;
    if (S_ISFIFO(mode)) op = "inode-mkfifo";
    else if (S_ISSOCK(mode)) op = "inode-mksocket";
    else { fuse_reply_err(req, EOPNOTSUPP); return; }
    try {
        forkfs::String reply = st->rpc({op, pid, name, forkfs::to_string(mode & 07777)});
        ParsedInode info;
        JsonCursor c{reply, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        fuse_ino_t fino = st->intern_id(info.inode_id);
        fuse_entry_param e{};
        e.ino = fino;
        st->fill_stat(fino, info, &e.attr);
        e.attr_timeout = st->timeout;
        e.entry_timeout = st->timeout;
        fuse_reply_entry(req, &e);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void remove_common(fuse_req_t req, fuse_ino_t parent, const char *name, const char *kind) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String pid = st->id_for(parent);
    if (pid.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String lu = st->rpc({"inode-lookup", pid, name});
        ParsedInode info;
        JsonCursor c{lu, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        (void)st->rpc({"inode-remove", pid, name, info.inode_id, kind});
        fuse_reply_err(req, 0);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_unlink(fuse_req_t req, fuse_ino_t parent, const char *name) { remove_common(req, parent, name, "file"); }
void ll_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name) { remove_common(req, parent, name, "directory"); }

void ll_rename(fuse_req_t req, fuse_ino_t parent, const char *name, fuse_ino_t newparent, const char *newname, unsigned int flags) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    if (flags & ~(unsigned int)(RENAME_NOREPLACE)) {
        fuse_reply_err(req, EINVAL);
        return;
    }
    forkfs::String p1 = st->id_for(parent), p2 = st->id_for(newparent);
    if (p1.empty() || p2.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String lu1 = st->rpc({"inode-lookup", p1, name});
        ParsedInode src_info;
        JsonCursor c1{lu1, 0};
        if (!parse_inode_obj(c1, src_info)) { fuse_reply_err(req, EIO); return; }

        forkfs::String dst_id = "-";
        try {
            forkfs::String lu2 = st->rpc({"inode-lookup", p2, newname});
            ParsedInode dst_info;
            JsonCursor c2{lu2, 0};
            if (parse_inode_obj(c2, dst_info)) dst_id = dst_info.inode_id;
        } catch (const std::exception &ex) {
            int e = map_error(ex);
            if (e != ENOENT) throw;
        }
        if ((flags & RENAME_NOREPLACE) && dst_id != "-") {
            fuse_reply_err(req, EEXIST);
            return;
        }
        (void)st->rpc({"inode-rename", p1, name, p2, newname, src_info.inode_id, dst_id});
        fuse_reply_err(req, 0);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_symlink(fuse_req_t req, const char *link, fuse_ino_t parent, const char *name) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String pid = st->id_for(parent);
    if (pid.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String reply = st->rpc({"inode-symlink", pid, name, link});
        ParsedInode info;
        JsonCursor c{reply, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        fuse_ino_t fino = st->intern_id(info.inode_id);
        fuse_entry_param e{};
        e.ino = fino;
        st->fill_stat(fino, info, &e.attr);
        e.attr_timeout = st->timeout;
        e.entry_timeout = st->timeout;
        fuse_reply_entry(req, &e);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_readlink(fuse_req_t req, fuse_ino_t ino) {
    auto *st = get_state(req);
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String target = st->rpc({"inode-readlink", id});
        fuse_reply_readlink(req, target.c_str());
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_link(fuse_req_t req, fuse_ino_t ino, fuse_ino_t newparent, const char *newname) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String id = st->id_for(ino), pid = st->id_for(newparent);
    if (id.empty() || pid.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String reply = st->rpc({"inode-link", id, pid, newname});
        ParsedInode info;
        JsonCursor c{reply, 0};
        if (!parse_inode_obj(c, info)) { fuse_reply_err(req, EIO); return; }
        fuse_ino_t fino = st->intern_id(info.inode_id);
        fuse_entry_param e{};
        e.ino = fino;
        st->fill_stat(fino, info, &e.attr);
        e.attr_timeout = st->timeout;
        e.entry_timeout = st->timeout;
        fuse_reply_entry(req, &e);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    forkfs::String cursor;
    try {
        forkfs::String open_reply = st->rpc({"inode-dir-open", id});
        if (!parse_string_field(open_reply, "cursor", cursor)) { fuse_reply_err(req, EIO); return; }
        auto *od = new OpenDir();
        struct stat dot {};
        dot.st_ino = ino; dot.st_mode = S_IFDIR | 0755;
        od->entries.emplace_back(".", dot);
        od->entries.emplace_back("..", dot);
        while (true) {
            forkfs::String page_reply = st->rpc({"fs-dir-entries", cursor, "256"});
            DirPage page;
            if (!parse_dir_page(page_reply, page)) {
                delete od;
                try { (void)st->rpc({"fs-dir-close", cursor}); } catch (...) {}
                fuse_reply_err(req, EIO);
                return;
            }
            for (const auto &ent : page.entries) {
                fuse_ino_t cino = st->intern_id(ent.second.inode_id);
                struct stat sb {};
                st->fill_stat(cino, ent.second, &sb);
                od->entries.emplace_back(ent.first, sb);
            }
            if (page.eof) break;
        }
        try { (void)st->rpc({"fs-dir-close", cursor}); } catch (...) {}
        fi->fh = (uint64_t)od;
        fuse_reply_open(req, fi);
    } catch (const std::exception &ex) {
        if (!cursor.empty()) { try { (void)st->rpc({"fs-dir-close", cursor}); } catch (...) {} }
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_readdir(fuse_req_t req, fuse_ino_t, size_t size, off_t off, struct fuse_file_info *fi) {
    auto *od = reinterpret_cast<OpenDir *>(fi->fh);
    if (!od) { fuse_reply_err(req, EBADF); return; }
    std::vector<char> buf(size);
    size_t pos = 0;
    for (size_t i = (size_t)off; i < od->entries.size(); ++i) {
        size_t entsize = fuse_add_direntry(req, buf.data() + pos, size - pos,
                                           od->entries[i].first.c_str(), &od->entries[i].second, (off_t)(i + 1));
        if (entsize > size - pos) break;
        pos += entsize;
    }
    fuse_reply_buf(req, buf.data(), pos);
}

void ll_releasedir(fuse_req_t req, fuse_ino_t, struct fuse_file_info *fi) {
    delete reinterpret_cast<OpenDir *>(fi->fh);
    fuse_reply_err(req, 0);
}

void ll_getxattr(fuse_req_t req, fuse_ino_t ino, const char *name, size_t size) {
    auto *st = get_state(req);
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String val = st->rpc({"inode-xattr-get", id, name});
        if (size == 0) fuse_reply_xattr(req, val.size());
        else if (size < val.size()) fuse_reply_err(req, ERANGE);
        else fuse_reply_buf(req, val.data(), val.size());
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size) {
    auto *st = get_state(req);
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        forkfs::String reply = st->rpc({"inode-xattr-list", id});
        std::vector<forkfs::String> names;
        if (!parse_string_array_field(reply, "names", names)) { fuse_reply_err(req, EIO); return; }
        forkfs::String packed;
        for (const auto &n : names) { packed.append(n); packed.push_back('\0'); }
        if (size == 0) fuse_reply_xattr(req, packed.size());
        else if (size < packed.size()) fuse_reply_err(req, ERANGE);
        else fuse_reply_buf(req, packed.data(), packed.size());
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_setxattr(fuse_req_t req, fuse_ino_t ino, const char *name, const char *value, size_t size, int flags) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    forkfs::String policy = "upsert";
    if (flags & XATTR_CREATE) policy = "create";
    else if (flags & XATTR_REPLACE) policy = "replace";
    try {
        (void)st->rpc({"inode-xattr-set", id, name, policy, forkfs::String(value, size)});
        fuse_reply_err(req, 0);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_removexattr(fuse_req_t req, fuse_ino_t ino, const char *name) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    try {
        (void)st->rpc({"inode-xattr-remove", id, name});
        fuse_reply_err(req, 0);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_fallocate(fuse_req_t req, fuse_ino_t, int mode, off_t offset, off_t length, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    if (st->revision) { fuse_reply_err(req, EROFS); return; }
    auto *of = reinterpret_cast<OpenFile *>(fi->fh);
    if (!of) { fuse_reply_err(req, EBADF); return; }
    if ((mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)) == (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)) {
        try {
            (void)st->rpc({"fs-hpunch-hole", of->handle, forkfs::to_string((uint64_t)offset), forkfs::to_string((uint64_t)length)});
            fuse_reply_err(req, 0);
        } catch (const std::exception &ex) {
            fuse_reply_err(req, map_error(ex));
        }
        return;
    }
    fuse_reply_err(req, EOPNOTSUPP);
}

void ll_lseek(fuse_req_t req, fuse_ino_t ino, off_t off, int whence, struct fuse_file_info *fi) {
    auto *st = get_state(req);
    if (whence != SEEK_DATA && whence != SEEK_HOLE) { fuse_reply_err(req, EINVAL); return; }
    if (off < 0) { fuse_reply_err(req, EINVAL); return; }
    forkfs::String id = st->id_for(ino);
    if (id.empty()) { fuse_reply_err(req, ENOENT); return; }
    forkfs::String handle = (fi && fi->fh) ? reinterpret_cast<OpenFile *>(fi->fh)->handle : "-";
    try {
        forkfs::String reply = st->rpc({"inode-seek-region", id, forkfs::to_string((uint64_t)off),
                                     whence == SEEK_DATA ? "data" : "hole", handle});
        uint64_t out_off = 0;
        if (!parse_u64_field(reply, "offset", out_off)) { fuse_reply_err(req, EIO); return; }
        fuse_reply_lseek(req, (off_t)out_off);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_flock(fuse_req_t req, fuse_ino_t, struct fuse_file_info *fi, int op) {
    auto *st = get_state(req);
    auto *of = reinterpret_cast<OpenFile *>(fi->fh);
    if (!of) { fuse_reply_err(req, EBADF); return; }
    forkfs::String mode;
    int kind = op & (LOCK_SH | LOCK_EX | LOCK_UN);
    if (kind == LOCK_SH) mode = "shared";
    else if (kind == LOCK_EX) mode = "exclusive";
    else if (kind == LOCK_UN) mode = "unlock";
    else { fuse_reply_err(req, EINVAL); return; }
    try {
        (void)st->rpc({"fs-hlock", of->handle, mode});
        fuse_reply_err(req, 0);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void ll_statfs(fuse_req_t req, fuse_ino_t) {
    auto *st = get_state(req);
    try {
        forkfs::String reply = st->rpc({"inode-space"});
        struct statvfs sv {};
        uint64_t bs = 4096, blocks = 0, bfree = 0, bavail = 0, files = 0, ffree = 0;
        parse_u64_field(reply, "block_size", bs);
        parse_u64_field(reply, "blocks", blocks);
        parse_u64_field(reply, "free_blocks", bfree);
        parse_u64_field(reply, "available_blocks", bavail);
        parse_u64_field(reply, "files", files);
        parse_u64_field(reply, "free_files", ffree);
        sv.f_bsize = bs ? bs : 4096;
        sv.f_frsize = sv.f_bsize;
        sv.f_blocks = blocks;
        sv.f_bfree = bfree;
        sv.f_bavail = bavail;
        sv.f_files = files;
        sv.f_ffree = ffree;
        sv.f_namemax = 255;
        fuse_reply_statfs(req, &sv);
    } catch (const std::exception &ex) {
        fuse_reply_err(req, map_error(ex));
    }
}

void usage(const char *prog) {
    std::fprintf(stderr,
        "usage: %s --socket PATH --mount DIR [--world NAME | --revision NAME]\n"
        "          [--writeback] [--timeout SEC] [--lease-ms MS] [--threads N]\n", prog);
}

} // namespace

int main(int argc, char **argv) {
    State st;
    forkfs::String mountpoint;
    bool selected_view = false;
    int max_threads = 8;

    for (int i = 1; i < argc; ++i) {
        forkfs::String a = argv[i];
        if (a == "--socket" && i + 1 < argc) st.socket_path = argv[++i];
        else if (a == "--mount" && i + 1 < argc) mountpoint = argv[++i];
        else if (a == "--world" && i + 1 < argc) {
            if (selected_view) { usage(argv[0]); return 2; }
            st.view = argv[++i]; st.revision = false; selected_view = true;
        } else if (a == "--revision" && i + 1 < argc) {
            if (selected_view) { usage(argv[0]); return 2; }
            st.view = argv[++i]; st.revision = true; selected_view = true;
        } else if (a == "--writeback") st.writeback = true;
        else if (a == "--timeout" && i + 1 < argc) st.timeout = std::atof(argv[++i]);
        else if (a == "--lease-ms" && i + 1 < argc) st.lease_ms = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--threads" && i + 1 < argc) max_threads = std::atoi(argv[++i]);
        else if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 2; }
    }
    if (st.socket_path.empty() || mountpoint.empty()) { usage(argv[0]); return 2; }
    if (st.lease_ms < 5000) st.lease_ms = 5000;
    if (max_threads < 1) max_threads = 1;

    try {
        forkfs::String sess_reply = st.rpc({"session-open", forkfs::to_string(st.lease_ms)}, false, false);
        if (!parse_string_field(sess_reply, "session", st.session_token)) {
            std::fprintf(stderr, "forkfs-fuse: failed to parse session-open reply\n");
            return 1;
        }
        forkfs::String root_reply = st.rpc({"inode-root"});
        uint64_t uid = (uint64_t)::geteuid(), gid = (uint64_t)::getegid();
        parse_u64_field(root_reply, "uid", uid);
        parse_u64_field(root_reply, "gid", gid);
        st.uid = (uid_t)uid;
        st.gid = (gid_t)gid;

        // Parse nested "inode" object in inode-root reply.
        JsonCursor c{root_reply, 0};
        ParsedInode root_info;
        bool got_root = false;
        if (c.consume('{') && !c.consume('}')) {
            while (true) {
                forkfs::String k;
                if (!c.parse_string(k) || !c.consume(':')) break;
                if (k == "inode") { got_root = parse_inode_obj(c, root_info); }
                else { if (!c.skip_value()) break; }
                if (c.consume('}')) break;
                if (!c.consume(',')) break;
            }
        }
        if (!got_root || root_info.inode_id.empty()) {
            std::fprintf(stderr, "forkfs-fuse: failed to parse inode-root reply\n");
            try { (void)st.rpc({"session-close", st.session_token}, false, false); } catch (...) {}
            return 1;
        }
        st.fuse_to_id[FUSE_ROOT_ID] = root_info.inode_id;
        st.id_to_fuse[root_info.inode_id] = FUSE_ROOT_ID;
    } catch (const std::exception &ex) {
        std::fprintf(stderr, "forkfs-fuse: startup failed: %s\n", ex.what());
        return 1;
    }

    struct fuse_lowlevel_ops ops {};
    ops.init = ll_init;
    ops.lookup = ll_lookup;
    ops.getattr = ll_getattr;
    ops.setattr = ll_setattr;
    ops.open = ll_open;
    ops.create = ll_create;
    ops.read = ll_read;
    ops.write = ll_write;
    ops.flush = ll_flush;
    ops.fsync = ll_fsync;
    ops.release = ll_release;
    ops.mkdir = ll_mkdir;
    ops.mknod = ll_mknod;
    ops.unlink = ll_unlink;
    ops.rmdir = ll_rmdir;
    ops.rename = ll_rename;
    ops.symlink = ll_symlink;
    ops.readlink = ll_readlink;
    ops.link = ll_link;
    ops.opendir = ll_opendir;
    ops.readdir = ll_readdir;
    ops.releasedir = ll_releasedir;
    ops.getxattr = ll_getxattr;
    ops.listxattr = ll_listxattr;
    ops.setxattr = ll_setxattr;
    ops.removexattr = ll_removexattr;
    ops.fallocate = ll_fallocate;
    ops.lseek = ll_lseek;
    ops.flock = ll_flock;
    ops.statfs = ll_statfs;

    forkfs::String opts = "default_permissions,fsname=forkfs,subtype=forkfs";
    if (st.revision) opts += ",ro";
    char *fuse_argv[] = {argv[0], (char *)"-o", const_cast<char *>(opts.c_str())};
    struct fuse_args args = FUSE_ARGS_INIT(3, fuse_argv);
    struct fuse_session *se = fuse_session_new(&args, &ops, sizeof(ops), &st);
    fuse_opt_free_args(&args);
    if (!se) {
        try { (void)st.rpc({"session-close", st.session_token}, false, false); } catch (...) {}
        return 1;
    }
    if (fuse_set_signal_handlers(se) != 0) {
        fuse_session_destroy(se);
        try { (void)st.rpc({"session-close", st.session_token}, false, false); } catch (...) {}
        return 1;
    }
    if (fuse_session_mount(se, mountpoint.c_str()) != 0) {
        fuse_remove_signal_handlers(se);
        fuse_session_destroy(se);
        try { (void)st.rpc({"session-close", st.session_token}, false, false); } catch (...) {}
        return 1;
    }

    st.start_keepalive();

    struct fuse_loop_config *cfg = fuse_loop_cfg_create();
    fuse_loop_cfg_set_max_threads(cfg, max_threads);
    int rc = fuse_session_loop_mt(se, cfg);
    fuse_loop_cfg_destroy(cfg);

    st.stop_keepalive();
    fuse_session_unmount(se);
    fuse_remove_signal_handlers(se);
    fuse_session_destroy(se);
    try { (void)st.rpc({"session-close", st.session_token}, false, false); } catch (...) {}
    return rc ? 1 : 0;
}
