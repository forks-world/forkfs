#include "revsvc/server.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace forkfs::revsvc {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxRequestBodyBytes = 20 * 1024 * 1024; // 20 MiB (covers 16 MiB FFPK0001 + framing)

forkfs::String to_lower_ascii(std::string_view s) {
    forkfs::String out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

forkfs::String trim_ascii(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return forkfs::String(s.substr(a, b - a));
}

Bytes str_to_bytes(std::string_view s) {
    return Bytes(reinterpret_cast<const unsigned char*>(s.data()),
                 reinterpret_cast<const unsigned char*>(s.data() + s.size()));
}

forkfs::String bytes_to_str(const Bytes& b) {
    return forkfs::String(reinterpret_cast<const char*>(b.data()), b.size());
}

const char* http_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default: return "OK";
    }
}

struct HttpRequest {
    forkfs::String method;
    forkfs::String raw_path;
    forkfs::String query;
    std::map<forkfs::String, forkfs::String> headers;
    Bytes body;
};

std::map<forkfs::String, forkfs::String> parse_query(std::string_view q) {
    std::map<forkfs::String, forkfs::String> out;
    size_t pos = 0;
    while (pos < q.size()) {
        size_t amp = q.find('&', pos);
        if (amp == std::string_view::npos) amp = q.size();
        std::string_view pair = q.substr(pos, amp - pos);
        if (!pair.empty()) {
            size_t eq = pair.find('=');
            std::string_view k = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
            std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : pair.substr(eq + 1);
            auto dk = rev_url_decode(k);
            auto dv = rev_url_decode(v);
            if (!dk || !dv) {
                throw ApiError(400, "INVALID_ARGUMENT", "malformed percent-encoding in query string");
            }
            out[*dk] = *dv;
        }
        if (amp == q.size()) break;
        pos = amp + 1;
    }
    return out;
}

bool wait_fd(int fd, short events, int timeout_ms) {
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    while (true) {
        int r = ::poll(&pfd, 1, timeout_ms);
        if (r < 0 && errno == EINTR) continue;
        return r > 0 && (pfd.revents & (events | POLLHUP | POLLERR)) != 0;
    }
}

bool send_all(int fd, const unsigned char* data, size_t len, int timeout_ms) {
    size_t off = 0;
    while (off < len) {
        if (!wait_fd(fd, POLLOUT, timeout_ms)) return false;
        ssize_t n = ::send(fd, data + off, len - off,
#ifdef MSG_NOSIGNAL
                           MSG_NOSIGNAL
#else
                           0
#endif
        );
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

void write_http_response(int fd,
                         int status,
                         const forkfs::String& content_type,
                         const Bytes& body,
                         const forkfs::String& request_id,
                         const std::map<forkfs::String, forkfs::String>& extra_headers,
                         int timeout_ms) {
    forkfs::String hdr = "HTTP/1.1 " + forkfs::to_string(status) + " " + http_reason(status) + "\r\n";
    hdr += "X-ForkFS-Protocol: forkfs.revision-service/1\r\n";
    hdr += "X-Request-Id: " + request_id + "\r\n";
    if (!content_type.empty()) {
        hdr += "Content-Type: " + content_type + "\r\n";
    }
    for (const auto& [k, v] : extra_headers) {
        hdr += k + ": " + v + "\r\n";
    }
    hdr += "Content-Length: " + forkfs::to_string(body.size()) + "\r\n";
    hdr += "Connection: close\r\n\r\n";
    if (!send_all(fd, reinterpret_cast<const unsigned char*>(hdr.data()), hdr.size(), timeout_ms)) return;
    if (!body.empty()) {
        (void)send_all(fd, body.data(), body.size(), timeout_ms);
    }
}

Bytes make_error_body(const forkfs::String& code,
                      const forkfs::String& message,
                      bool retryable,
                      const forkfs::String& request_id,
                      const std::optional<RevJson>& details = std::nullopt) {
    RevJson::Object e;
    e["code"] = code;
    e["message"] = message;
    e["retryable"] = retryable;
    e["request_id"] = request_id;
    if (details) e["details"] = *details;
    RevJson::Object root;
    root["error"] = RevJson(std::move(e));
    return str_to_bytes(rev_serialize_json(RevJson(std::move(root))));
}

bool read_http_request(int fd, HttpRequest& out, int timeout_ms, int& fail_status, forkfs::String& fail_code, forkfs::String& fail_msg) {
    forkfs::String raw;
    char buf[8192];
    size_t hdr_end = forkfs::String::npos;
    while ((hdr_end = raw.find("\r\n\r\n")) == forkfs::String::npos) {
        if (raw.size() > kMaxHeaderBytes) {
            fail_status = 400;
            fail_code = "INVALID_ARGUMENT";
            fail_msg = "HTTP headers exceed limit";
            return false;
        }
        if (!wait_fd(fd, POLLIN, timeout_ms)) return false;
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        raw.append(buf, static_cast<size_t>(n));
    }

    size_t line_end = raw.find("\r\n");
    forkfs::String req_line = raw.substr(0, line_end);
    size_t sp1 = req_line.find(' ');
    size_t sp2 = (sp1 == forkfs::String::npos) ? forkfs::String::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == forkfs::String::npos || sp2 == forkfs::String::npos) {
        fail_status = 400;
        fail_code = "INVALID_ARGUMENT";
        fail_msg = "malformed HTTP request line";
        return false;
    }
    out.method = req_line.substr(0, sp1);
    forkfs::String target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qpos = target.find('?');
    if (qpos == forkfs::String::npos) {
        out.raw_path = target;
    } else {
        out.raw_path = target.substr(0, qpos);
        out.query = target.substr(qpos + 1);
    }

    size_t pos = line_end + 2;
    while (pos < hdr_end) {
        size_t next = raw.find("\r\n", pos);
        if (next == forkfs::String::npos || next > hdr_end) next = hdr_end;
        std::string_view hline(raw.data() + pos, next - pos);
        size_t colon = hline.find(':');
        if (colon == std::string_view::npos) {
            fail_status = 400;
            fail_code = "INVALID_ARGUMENT";
            fail_msg = "malformed HTTP header";
            return false;
        }
        forkfs::String k = to_lower_ascii(trim_ascii(hline.substr(0, colon)));
        forkfs::String v = trim_ascii(hline.substr(colon + 1));
        out.headers[std::move(k)] = std::move(v);
        pos = next + 2;
    }

    forkfs::String leftover = raw.substr(hdr_end + 4);
    auto te_it = out.headers.find("transfer-encoding");
    bool is_chunked = (te_it != out.headers.end() && to_lower_ascii(te_it->second).find("chunked") != forkfs::String::npos);

    if (is_chunked) {
        forkfs::String buf_str = std::move(leftover);
        auto ensure_bytes = [&](size_t need) -> bool {
            while (buf_str.size() < need) {
                if (!wait_fd(fd, POLLIN, timeout_ms)) return false;
                ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return false;
                buf_str.append(buf, static_cast<size_t>(n));
            }
            return true;
        };
        while (true) {
            size_t crlf = forkfs::String::npos;
            while ((crlf = buf_str.find("\r\n")) == forkfs::String::npos) {
                if (buf_str.size() > 64) {
                    fail_status = 400;
                    fail_code = "INVALID_ARGUMENT";
                    fail_msg = "invalid chunk header";
                    return false;
                }
                if (!wait_fd(fd, POLLIN, timeout_ms)) return false;
                ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return false;
                buf_str.append(buf, static_cast<size_t>(n));
            }
            forkfs::String sz_line = buf_str.substr(0, crlf);
            if (size_t semi = sz_line.find(';'); semi != forkfs::String::npos) sz_line.resize(semi);
            size_t chunk_sz = 0;
            try {
                chunk_sz = std::stoull(std::string(sz_line), nullptr, 16);
            } catch (...) {
                fail_status = 400;
                fail_code = "INVALID_ARGUMENT";
                fail_msg = "invalid chunk size";
                return false;
            }
            buf_str.erase(0, crlf + 2);
            if (chunk_sz == 0) break;
            if (out.body.size() + chunk_sz > kMaxRequestBodyBytes) {
                fail_status = 413;
                fail_code = "PAYLOAD_TOO_LARGE";
                fail_msg = "request body exceeds server limit";
                return false;
            }
            if (!ensure_bytes(chunk_sz + 2)) return false;
            out.body.insert(out.body.end(),
                            reinterpret_cast<const unsigned char*>(buf_str.data()),
                            reinterpret_cast<const unsigned char*>(buf_str.data() + chunk_sz));
            buf_str.erase(0, chunk_sz + 2);
        }
        return true;
    }

    size_t content_len = 0;
    if (auto cl_it = out.headers.find("content-length"); cl_it != out.headers.end()) {
        auto parsed = rev_parse_u64_string(cl_it->second);
        if (!parsed) {
            fail_status = 400;
            fail_code = "INVALID_ARGUMENT";
            fail_msg = "invalid Content-Length header";
            return false;
        }
        if (*parsed > kMaxRequestBodyBytes) {
            fail_status = 413;
            fail_code = "PAYLOAD_TOO_LARGE";
            fail_msg = "request body exceeds server limit";
            return false;
        }
        content_len = static_cast<size_t>(*parsed);
    }

    out.body.reserve(content_len);
    size_t take = std::min(content_len, leftover.size());
    out.body.insert(out.body.end(),
                    reinterpret_cast<const unsigned char*>(leftover.data()),
                    reinterpret_cast<const unsigned char*>(leftover.data() + take));
    while (out.body.size() < content_len) {
        if (!wait_fd(fd, POLLIN, timeout_ms)) return false;
        size_t rem = content_len - out.body.size();
        ssize_t n = ::recv(fd, buf, std::min(sizeof(buf), rem), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        out.body.insert(out.body.end(),
                        reinterpret_cast<const unsigned char*>(buf),
                        reinterpret_cast<const unsigned char*>(buf + n));
    }
    return true;
}

RevJson parse_json_body(const Bytes& body, const forkfs::String& ctx) {
    if (body.empty()) {
        throw ApiError(400, "INVALID_ARGUMENT", ctx + ": empty JSON request body");
    }
    auto p = rev_parse_json_strict(bytes_to_str(body));
    if (!p.ok) {
        throw ApiError(400, "INVALID_ARGUMENT", ctx + ": invalid JSON: " + p.error);
    }
    return std::move(p.value);
}

forkfs::String get_header(const std::map<forkfs::String, forkfs::String>& hdrs, const forkfs::String& key) {
    auto it = hdrs.find(key);
    return (it == hdrs.end()) ? forkfs::String{} : it->second;
}

size_t parse_limit_param(const std::map<forkfs::String, forkfs::String>& qs, size_t default_val) {
    auto it = qs.find("limit");
    if (it == qs.end() || it->second.empty()) return default_val;
    auto v = rev_parse_u64_string(it->second);
    if (!v) throw ApiError(400, "INVALID_ARGUMENT", "invalid limit query parameter");
    return static_cast<size_t>(*v);
}

} // namespace

RevSvcServer::RevSvcServer(ServerConfig cfg, RevSvcStore& store, const AuthManager& auth, AuditLogger& audit)
    : cfg_(std::move(cfg)), store_(store), auth_(auth), audit_(audit) {}

RevSvcServer::~RevSvcServer() {
    stop();
}

forkfs::String RevSvcServer::listen_url() const {
    bool is_v6 = (cfg_.bind_host.find(':') != forkfs::String::npos);
    if (is_v6) return "http://[" + cfg_.bind_host + "]:" + forkfs::to_string(bound_port_);
    return "http://" + cfg_.bind_host + ":" + forkfs::to_string(bound_port_);
}

void RevSvcServer::start() {
    if (running_.load()) return;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    forkfs::String port_str = forkfs::to_string(cfg_.bind_port);
    addrinfo* res = nullptr;
    int gai = ::getaddrinfo(cfg_.bind_host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        throw std::runtime_error(("failed resolving bind address " + cfg_.bind_host + ": " + gai_strerror(gai)).c_str());
    }

    int fd = -1;
    int last_err = 0;
    for (addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) {
            last_err = errno;
            continue;
        }
        int opt = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (::bind(fd, rp->ai_addr, rp->ai_addrlen) == 0 && ::listen(fd, 128) == 0) {
            sockaddr_storage ss{};
            socklen_t slen = sizeof(ss);
            if (::getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) {
                if (ss.ss_family == AF_INET) {
                    bound_port_ = ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
                } else if (ss.ss_family == AF_INET6) {
                    bound_port_ = ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
                }
            }
            break;
        }
        last_err = errno;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) {
        throw std::runtime_error(("failed binding/listening on " + cfg_.bind_host + ":" + port_str +
                                 ": " + std::strerror(last_err)).c_str());
    }

    listen_fd_ = fd;
    running_.store(true);

    size_t nworkers = std::max<size_t>(1, cfg_.worker_threads);
    workers_.reserve(nworkers);
    for (size_t i = 0; i < nworkers; ++i) {
        workers_.emplace_back(&RevSvcServer::worker_loop, this);
    }
    accept_thread_ = std::thread(&RevSvcServer::accept_loop, this);
}

void RevSvcServer::stop() {
    if (!running_.exchange(false)) return;
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    {
        std::lock_guard lock(queue_mu_);
        queue_cv_.notify_all();
    }
    for (auto& w : workers_) {
        if (w.joinable()) w.join();
    }
    workers_.clear();
    std::lock_guard lock(queue_mu_);
    while (!conn_queue_.empty()) {
        ::close(conn_queue_.front());
        conn_queue_.pop_front();
    }
}

void RevSvcServer::accept_loop() {
    while (running_.load()) {
        pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 200);
        if (pr <= 0) continue;
        int cfd = ::accept(listen_fd_, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (!running_.load()) break;
            continue;
        }
#ifdef SO_NOSIGPIPE
        int one = 1;
        ::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        int nodelay = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        {
            std::lock_guard lock(queue_mu_);
            conn_queue_.push_back(cfd);
        }
        queue_cv_.notify_one();
    }
}

void RevSvcServer::worker_loop() {
    while (true) {
        int cfd = -1;
        {
            std::unique_lock lock(queue_mu_);
            queue_cv_.wait(lock, [&] { return !running_.load() || !conn_queue_.empty(); });
            if (!running_.load() && conn_queue_.empty()) return;
            cfd = conn_queue_.front();
            conn_queue_.pop_front();
        }
        handle_connection(cfd);
        ::close(cfd);
    }
}

void RevSvcServer::handle_connection(int fd) {
    HttpRequest req;
    int fail_status = 0;
    forkfs::String fail_code;
    forkfs::String fail_msg;
    if (!read_http_request(fd, req, cfg_.io_timeout_ms, fail_status, fail_code, fail_msg)) {
        if (fail_status != 0) {
            forkfs::String rid = "req_" + rev_random_hex(8);
            write_http_response(fd, fail_status, "application/json",
                                make_error_body(fail_code, fail_msg, false, rid), rid, {}, cfg_.io_timeout_ms);
        }
        return;
    }

    forkfs::String req_id = get_header(req.headers, "x-request-id");
    if (req_id.empty() || req_id.size() > 128) req_id = "req_" + rev_random_hex(8);

    forkfs::String principal_id = "anonymous";
    forkfs::String repo_id;
    forkfs::String action = req.method + " " + req.raw_path;
    forkfs::String target;

    try {
        if (req.method == "GET" && req.raw_path == "/healthz") {
            RevJson::Object ok;
            ok["status"] = "ok";
            write_http_response(fd, 200, "application/json",
                                str_to_bytes(rev_serialize_json(RevJson(std::move(ok)))),
                                req_id, {}, cfg_.io_timeout_ms);
            return;
        }

        // Authenticate Bearer token for all /v1/* endpoints.
        auto princ = auth_.authenticate_bearer(get_header(req.headers, "authorization"));
        if (!princ) {
            throw ApiError(401, "UNAUTHORIZED", "missing or invalid bearer token");
        }
        principal_id = princ->id;

        if (req.raw_path.starts_with("/v1/admin/")) {
            if (!princ->is_admin()) {
                throw ApiError(403, "FORBIDDEN", "admin role required for /v1/admin/*");
            }
            repo_id = "_admin";
            forkfs::String ikey = get_header(req.headers, "idempotency-key");
            auto send_admin_json = [&](int status, const RevJson& j,
                                       const std::map<forkfs::String, forkfs::String>& extra = {}) {
                write_http_response(fd, status, "application/json",
                                    str_to_bytes(rev_serialize_json(j)), req_id, extra, cfg_.io_timeout_ms);
                audit_.log(req_id, principal_id, repo_id, action, target, status, "OK");
            };
            auto send_admin_stored = [&](const StoredResponse& sr) {
                write_http_response(fd, sr.http_status, sr.content_type, sr.body,
                                    req_id, sr.extra_headers, cfg_.io_timeout_ms);
                audit_.log(req_id, principal_id, repo_id, action, target, sr.http_status, "OK");
            };

            constexpr std::string_view kStoragePfx = "/v1/admin/storage/";
            if (req.raw_path.starts_with(kStoragePfx)) {
                std::string_view sub = std::string_view(req.raw_path).substr(kStoragePfx.size());
                if (req.method == "GET" && sub == "status") {
                    action = "admin.storage.status";
                    send_admin_json(200, store_.get_storage_status());
                    return;
                }
                if (req.method == "POST" && sub == "attach") {
                    action = "admin.storage.attach";
                    RevJson jbody = parse_json_body(req.body, "admin storage attach");
                    if (jbody.is_object() && jbody.as_object().contains("backend_profile") &&
                        jbody.as_object().at("backend_profile").is_string()) {
                        target = jbody.as_object().at("backend_profile").as_string();
                    }
                    send_admin_stored(store_.admin_storage_attach(princ->id, ikey, jbody));
                    return;
                }
                if (req.method == "POST" && sub == "remount") {
                    action = "admin.storage.remount";
                    RevJson jbody = parse_json_body(req.body, "admin storage remount");
                    if (jbody.is_object() && jbody.as_object().contains("backend_profile") &&
                        jbody.as_object().at("backend_profile").is_string()) {
                        target = jbody.as_object().at("backend_profile").as_string();
                    }
                    send_admin_stored(store_.admin_storage_remount(princ->id, ikey, jbody));
                    return;
                }
                if (req.method == "POST" && sub == "detach") {
                    action = "admin.storage.detach";
                    RevJson jbody = req.body.empty() ? RevJson(RevJson::Object{})
                                                     : parse_json_body(req.body, "admin storage detach");
                    send_admin_stored(store_.admin_storage_detach(princ->id, ikey, jbody));
                    return;
                }
                if (req.method == "POST" && sub == "verify") {
                    action = "admin.storage.verify";
                    RevJson jbody = req.body.empty() ? RevJson(RevJson::Object{})
                                                     : parse_json_body(req.body, "admin storage verify");
                    send_admin_stored(store_.admin_storage_verify(princ->id, ikey, jbody));
                    return;
                }
                if (req.method == "GET" && sub.starts_with("operations/")) {
                    action = "admin.storage.operation";
                    auto op_id = rev_url_decode(sub.substr(11));
                    if (!op_id) throw ApiError(400, "INVALID_ARGUMENT", "bad operation_id encoding");
                    target = *op_id;
                    send_admin_json(200, store_.get_storage_operation(*op_id));
                    return;
                }
            }
            throw ApiError(404, "NOT_FOUND", "unknown admin endpoint: " + req.method + " " + req.raw_path);
        }

        constexpr std::string_view kRepoPfx = "/v1/repositories/";
        if (!req.raw_path.starts_with(kRepoPfx)) {
            throw ApiError(404, "NOT_FOUND", "unknown endpoint");
        }
        std::string_view tail = std::string_view(req.raw_path).substr(kRepoPfx.size());
        size_t slash = tail.find('/');
        if (slash == std::string_view::npos || slash == 0) {
            throw ApiError(404, "NOT_FOUND", "missing repository route");
        }
        repo_id = forkfs::String(tail.substr(0, slash));
        std::string_view rest = tail.substr(slash + 1);
        auto qs = parse_query(req.query);
        forkfs::String ikey = get_header(req.headers, "idempotency-key");

        auto require_read = [&]() {
            if (!princ->can_read()) throw ApiError(403, "FORBIDDEN", "reader role required");
        };
        auto require_publish = [&]() {
            if (!princ->can_publish()) throw ApiError(403, "FORBIDDEN", "publisher role required");
        };

        auto send_json = [&](int status, const RevJson& j,
                             const std::map<forkfs::String, forkfs::String>& extra = {}) {
            write_http_response(fd, status, "application/json",
                                str_to_bytes(rev_serialize_json(j)), req_id, extra, cfg_.io_timeout_ms);
            audit_.log(req_id, principal_id, repo_id, action, target, status, "OK");
        };
        auto send_stored = [&](const StoredResponse& sr) {
            write_http_response(fd, sr.http_status, sr.content_type, sr.body,
                                req_id, sr.extra_headers, cfg_.io_timeout_ms);
            audit_.log(req_id, principal_id, repo_id, action, target, sr.http_status, "OK");
        };

        // --- Capabilities ---
        if (req.method == "GET" && rest == "capabilities") {
            require_read();
            action = "capabilities";
            send_json(200, store_.get_capabilities(repo_id, princ->id, princ->role_names()));
            return;
        }

        // --- Refs ---
        if (req.method == "GET" && rest == "refs") {
            require_read();
            action = "refs.list";
            forkfs::String prefix = qs.contains("prefix") ? qs.at("prefix") : "";
            forkfs::String cursor = qs.contains("cursor") ? qs.at("cursor") : "";
            size_t limit = parse_limit_param(qs, 100);
            RevJson res = store_.list_refs(repo_id, prefix, cursor, limit);
            forkfs::String etag = "\"" + rev_hex_encode(rev_sha256(rev_serialize_json(res))).substr(0, 16) + "\"";
            send_json(200, res, {{"ETag", etag}});
            return;
        }
        if (rest.starts_with("refs/")) {
            std::string_view sub = rest.substr(5);
            if (req.method == "GET" && sub.ends_with(":log")) {
                require_read();
                auto decoded = rev_url_decode(sub.substr(0, sub.size() - 4));
                if (!decoded) throw ApiError(400, "INVALID_ARGUMENT", "bad ref encoding");
                target = *decoded;
                action = "refs.log";
                forkfs::String since_ts = qs.contains("since") ? qs.at("since") : "";
                forkfs::String until_ts = qs.contains("until") ? qs.at("until") : "";
                forkfs::String cursor = qs.contains("cursor") ? qs.at("cursor") : "";
                size_t limit = parse_limit_param(qs, 64);
                send_json(200, store_.get_reflog(repo_id, *decoded, since_ts, until_ts, cursor, limit));
                return;
            }
            if (req.method == "POST" && sub.ends_with(":cas")) {
                require_publish();
                auto decoded = rev_url_decode(sub.substr(0, sub.size() - 4));
                if (!decoded) throw ApiError(400, "INVALID_ARGUMENT", "bad ref encoding");
                target = *decoded;
                action = "refs.cas";
                send_stored(store_.cas_ref(repo_id, princ->id, *decoded, ikey, parse_json_body(req.body, "refs:cas")));
                return;
            }
            if (req.method == "GET") {
                require_read();
                auto decoded = rev_url_decode(sub);
                if (!decoded) throw ApiError(400, "INVALID_ARGUMENT", "bad ref encoding");
                target = *decoded;
                action = "refs.get";
                forkfs::String at_ts = qs.contains("at") ? qs.at("at") : "";
                send_json(200, store_.get_ref(repo_id, *decoded, at_ts));
                return;
            }
        }

        // --- Receipts ---
        if (req.method == "GET" && rest == "receipts") {
            require_publish();
            action = "receipts.query";
            forkfs::String ref_q = qs.contains("ref") ? qs.at("ref") : "";
            forkfs::String req_q = qs.contains("request_id") ? qs.at("request_id") : "";
            if (ref_q.empty() || req_q.empty()) {
                throw ApiError(400, "INVALID_ARGUMENT", "GET receipts requires both ref and request_id query params");
            }
            target = ref_q;
            send_json(200, store_.get_receipt_by_request(repo_id, princ->id, ref_q, req_q));
            return;
        }
        if (req.method == "GET" && rest.starts_with("receipts/")) {
            require_publish();
            action = "receipts.get";
            auto decoded = rev_url_decode(rest.substr(9));
            if (!decoded) throw ApiError(400, "INVALID_ARGUMENT", "bad receipt_id encoding");
            target = *decoded;
            send_json(200, store_.get_receipt_by_id(repo_id, *decoded));
            return;
        }

        // --- Uploads ---
        if (req.method == "POST" && rest == "uploads") {
            require_publish();
            action = "uploads.create";
            send_stored(store_.create_upload(repo_id, princ->id, ikey, parse_json_body(req.body, "POST uploads")));
            return;
        }
        if (rest.starts_with("uploads/")) {
            require_publish();
            std::string_view sub = rest.substr(8);
            if (req.method == "POST" && sub.ends_with("/objects:missing")) {
                auto uid = rev_url_decode(sub.substr(0, sub.size() - 16));
                if (!uid) throw ApiError(400, "INVALID_ARGUMENT", "bad upload_id encoding");
                target = *uid;
                action = "uploads.missing";
                send_json(200, store_.query_missing_objects(repo_id, *uid, parse_json_body(req.body, "objects:missing")));
                return;
            }
            if (req.method == "POST" && sub.ends_with("/packs")) {
                auto uid = rev_url_decode(sub.substr(0, sub.size() - 6));
                if (!uid) throw ApiError(400, "INVALID_ARGUMENT", "bad upload_id encoding");
                target = *uid;
                action = "uploads.packs";
                forkfs::String ctype = to_lower_ascii(get_header(req.headers, "content-type"));
                if (!ctype.starts_with("application/vnd.forkfs.pack.v1")) {
                    throw ApiError(415, "INVALID_ARGUMENT",
                                   "Content-Type must be application/vnd.forkfs.pack.v1");
                }
                send_stored(store_.upload_pack(repo_id, princ->id, *uid, ikey, req.body));
                return;
            }
            if (req.method == "POST" && sub.ends_with("/renew")) {
                auto uid = rev_url_decode(sub.substr(0, sub.size() - 6));
                if (!uid) throw ApiError(400, "INVALID_ARGUMENT", "bad upload_id encoding");
                target = *uid;
                action = "uploads.renew";
                send_json(200, store_.renew_upload(repo_id, *uid, parse_json_body(req.body, "uploads/renew")));
                return;
            }
            if (req.method == "POST" && sub.ends_with(":commit")) {
                auto uid = rev_url_decode(sub.substr(0, sub.size() - 7));
                if (!uid) throw ApiError(400, "INVALID_ARGUMENT", "bad upload_id encoding");
                target = *uid;
                action = "uploads.commit";
                RevJson jbody = req.body.empty() ? RevJson(RevJson::Object{}) : parse_json_body(req.body, "upload:commit");
                send_stored(store_.commit_upload(repo_id, princ->id, *uid, ikey, jbody));
                return;
            }
            if (sub.find('/') == std::string_view::npos) {
                auto uid = rev_url_decode(sub);
                if (!uid) throw ApiError(400, "INVALID_ARGUMENT", "bad upload_id encoding");
                target = *uid;
                if (req.method == "GET") {
                    action = "uploads.get";
                    send_json(200, store_.get_upload(repo_id, *uid));
                    return;
                }
                if (req.method == "DELETE") {
                    action = "uploads.delete";
                    send_json(200, store_.delete_upload(repo_id, *uid));
                    return;
                }
            }
        }

        // --- Revisions, Ancestry, Inventory ---
        if (req.method == "GET" && rest.starts_with("revisions/")) {
            require_read();
            std::string_view sub = rest.substr(10);
            size_t s1 = sub.find('/');
            if (s1 == std::string_view::npos) {
                target = forkfs::String(sub);
                action = "revisions.get";
                send_json(200, store_.get_revision_meta(repo_id, target));
                return;
            }
            forkfs::String rev_hex(sub.substr(0, s1));
            std::string_view rem = sub.substr(s1 + 1);
            target = rev_hex;
            if (rem == "ancestry") {
                action = "revisions.ancestry";
                forkfs::String cursor = qs.contains("cursor") ? qs.at("cursor") : "";
                size_t limit = parse_limit_param(qs, 100);
                send_json(200, store_.get_revision_ancestry(repo_id, rev_hex, cursor, limit));
                return;
            }
            if (rem.starts_with("inventory/")) {
                action = "revisions.inventory";
                forkfs::String node_hex(rem.substr(10));
                Bytes node_bytes = store_.get_inventory_node(repo_id, rev_hex, node_hex);
                std::map<forkfs::String, forkfs::String> hdrs = {
                    {"Cache-Control", "private, max-age=31536000, immutable"},
                    {"Vary", "Authorization"},
                };
                write_http_response(fd, 200, "application/vnd.forkfs.inventory.v1",
                                    node_bytes, req_id, hdrs, cfg_.io_timeout_ms);
                audit_.log(req_id, principal_id, repo_id, action, target, 200, "OK");
                return;
            }
        }

        // --- Objects batch-get ---
        if (req.method == "POST" && rest == "objects:batch-get") {
            require_read();
            action = "objects.batch_get";
            Bytes pack = store_.batch_get_objects(repo_id, parse_json_body(req.body, "objects:batch-get"));
            write_http_response(fd, 200, "application/vnd.forkfs.pack.v1",
                                pack, req_id, {}, cfg_.io_timeout_ms);
            audit_.log(req_id, principal_id, repo_id, action, target, 200, "OK");
            return;
        }

        // --- Pins ---
        if (req.method == "POST" && rest == "pins") {
            require_read();
            action = "pins.create";
            send_stored(store_.create_pin(repo_id, princ->id, ikey, parse_json_body(req.body, "POST pins")));
            return;
        }
        if (rest.starts_with("pins/")) {
            require_read();
            std::string_view sub = rest.substr(5);
            if (req.method == "POST" && sub.ends_with("/renew")) {
                auto pid = rev_url_decode(sub.substr(0, sub.size() - 6));
                if (!pid) throw ApiError(400, "INVALID_ARGUMENT", "bad pin_id encoding");
                target = *pid;
                action = "pins.renew";
                send_json(200, store_.renew_pin(repo_id, *pid, parse_json_body(req.body, "pins/renew")));
                return;
            }
            if (sub.find('/') == std::string_view::npos) {
                auto pid = rev_url_decode(sub);
                if (!pid) throw ApiError(400, "INVALID_ARGUMENT", "bad pin_id encoding");
                target = *pid;
                if (req.method == "GET") {
                    action = "pins.get";
                    send_json(200, store_.get_pin(repo_id, *pid));
                    return;
                }
                if (req.method == "DELETE") {
                    action = "pins.delete";
                    send_json(200, store_.delete_pin(repo_id, *pid));
                    return;
                }
            }
        }

        throw ApiError(404, "NOT_FOUND", "unknown route: " + req.method + " " + req.raw_path);
    } catch (const ApiError& e) {
        std::map<forkfs::String, forkfs::String> extra;
        if (e.retry_after_seconds > 0) {
            extra["Retry-After"] = forkfs::to_string(e.retry_after_seconds);
        }
        write_http_response(fd, e.http_status, "application/json",
                            make_error_body(e.code, e.what(), e.retryable, req_id, e.details),
                            req_id, extra, cfg_.io_timeout_ms);
        audit_.log(req_id, principal_id, repo_id, action, target, e.http_status, e.code);
    } catch (const std::exception& e) {
        write_http_response(fd, 500, "application/json",
                            make_error_body("INTEGRITY_ERROR", e.what(), false, req_id),
                            req_id, {}, cfg_.io_timeout_ms);
        audit_.log(req_id, principal_id, repo_id, action, target, 500, "INTEGRITY_ERROR");
    }
}

} // namespace forkfs::revsvc
