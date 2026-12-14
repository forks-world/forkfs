#include "revision_http.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace forkfs {
namespace {

struct ScopedFd {
    int fd = -1;
    ~ScopedFd() {
        if (fd >= 0) ::close(fd);
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd() = default;
    explicit ScopedFd(int f) : fd(f) {}
};

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string trim(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return std::string(s.substr(b, e - b));
}

bool has_ctl_or_space(std::string_view s) {
    for (unsigned char c : s) {
        if (c <= 0x20 || c == 0x7F) return true;
    }
    return false;
}

bool is_valid_http_token(std::string_view s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' ||
                  c == '*' || c == '+' || c == '-' || c == '.' || c == '^' || c == '_' ||
                  c == '`' || c == '|' || c == '~';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_header_value(std::string_view s) {
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\0' || (c < 0x20 && c != '\t') || c == 0x7F) {
            return false;
        }
    }
    return true;
}

int remaining_ms(std::chrono::steady_clock::time_point deadline) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

bool wait_fd(int fd, short events, std::chrono::steady_clock::time_point deadline, std::string& err) {
    while (true) {
        int timeout = remaining_ms(deadline);
        if (timeout <= 0) {
            err = "HTTP socket operation timed out";
            return false;
        }
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = events;
        int r = ::poll(&pfd, 1, timeout);
        if (r < 0) {
            if (errno == EINTR) continue;
            err = std::string("poll failed: ") + std::strerror(errno);
            return false;
        }
        if (r == 0) {
            err = "HTTP socket operation timed out";
            return false;
        }
        if (pfd.revents & POLLNVAL) {
            err = "invalid socket descriptor";
            return false;
        }
        return true;
    }
}

bool send_all_deadline(int fd,
                       const void* data,
                       size_t len,
                       std::chrono::steady_clock::time_point deadline,
                       std::string& err) {
    const auto* p = static_cast<const unsigned char*>(data);
    size_t sent = 0;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (sent < len) {
        if (!wait_fd(fd, POLLOUT, deadline, err)) return false;
        ssize_t n = ::send(fd, p + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            err = std::string("send failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            err = "connection closed during send";
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_chunk_deadline(int fd,
                         std::string& buf,
                         size_t max_total_bytes,
                         std::chrono::steady_clock::time_point deadline,
                         bool& eof_out,
                         std::string& err) {
    eof_out = false;
    if (!wait_fd(fd, POLLIN, deadline, err)) return false;
    char tmp[16384];
    ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return true;
        err = std::string("recv failed: ") + std::strerror(errno);
        return false;
    }
    if (n == 0) {
        eof_out = true;
        return true;
    }
    if (buf.size() + static_cast<size_t>(n) > max_total_bytes) {
        err = "HTTP response exceeded max allowed size";
        return false;
    }
    buf.append(tmp, static_cast<size_t>(n));
    return true;
}

bool decode_chunked_body(int fd,
                         std::string& raw_buf,
                         size_t& pos,
                         size_t max_body_bytes,
                         std::chrono::steady_clock::time_point deadline,
                         Bytes& body_out,
                         std::string& err) {
    body_out.clear();
    const size_t max_wire = max_body_bytes + 65536;
    constexpr size_t kMaxChunkLineBytes = 4096;
    size_t total_wire_bytes = raw_buf.size() - pos;

    auto recv_more = [&](bool& eof_out) -> bool {
        size_t before = raw_buf.size();
        if (!recv_chunk_deadline(fd, raw_buf, max_wire, deadline, eof_out, err)) return false;
        size_t added = raw_buf.size() - before;
        if (added > max_wire || total_wire_bytes > max_wire - added) {
            err = "chunked HTTP wire payload exceeds max allowed size";
            return false;
        }
        total_wire_bytes += added;
        return true;
    };

    auto ensure_line = [&](std::string& line_out) -> bool {
        while (true) {
            size_t crlf = raw_buf.find("\r\n", pos);
            if (crlf != std::string::npos) {
                if (crlf - pos > kMaxChunkLineBytes) {
                    err = "chunked HTTP line exceeds 4 KiB limit";
                    return false;
                }
                line_out = raw_buf.substr(pos, crlf - pos);
                pos = crlf + 2;
                return true;
            }
            if (raw_buf.size() - pos > kMaxChunkLineBytes) {
                err = "chunked HTTP line exceeds 4 KiB limit";
                return false;
            }
            bool eof = false;
            if (!recv_more(eof)) return false;
            if (eof) {
                err = "unexpected EOF while reading chunked HTTP body";
                return false;
            }
        }
    };

    auto ensure_bytes = [&](size_t need) -> bool {
        while (raw_buf.size() - pos < need) {
            bool eof = false;
            if (!recv_more(eof)) return false;
            if (eof) {
                err = "unexpected EOF inside chunked HTTP payload";
                return false;
            }
        }
        return true;
    };

    while (true) {
        std::string size_line;
        if (!ensure_line(size_line)) return false;
        size_t semi = size_line.find(';');
        std::string hex_part = trim(semi == std::string::npos ? std::string_view(size_line)
                                                              : std::string_view(size_line).substr(0, semi));
        if (hex_part.empty()) {
            err = "empty chunk size in chunked HTTP response";
            return false;
        }
        uint64_t chunk_len = 0;
        auto parsed = std::from_chars(hex_part.data(), hex_part.data() + hex_part.size(), chunk_len, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != hex_part.data() + hex_part.size()) {
            err = "invalid chunk size in chunked HTTP response";
            return false;
        }
        if (chunk_len == 0) {
            // Drain optional trailer headers until empty CRLF line.
            while (true) {
                std::string trailer;
                if (!ensure_line(trailer)) return false;
                if (trailer.empty()) break;
            }
            return true;
        }
        if (chunk_len > max_body_bytes || body_out.size() + chunk_len > max_body_bytes) {
            err = "chunked HTTP response exceeds max response size";
            return false;
        }
        if (!ensure_bytes(static_cast<size_t>(chunk_len) + 2)) return false;
        body_out.insert(body_out.end(),
                        reinterpret_cast<const unsigned char*>(raw_buf.data() + pos),
                        reinterpret_cast<const unsigned char*>(raw_buf.data() + pos + chunk_len));
        pos += static_cast<size_t>(chunk_len);
        if (raw_buf[pos] != '\r' || raw_buf[pos + 1] != '\n') {
            err = "missing CRLF after chunk payload";
            return false;
        }
        pos += 2;
        if (pos > 65536) {
            raw_buf.erase(0, pos);
            pos = 0;
        }
    }
}

} // namespace

RevHttpEndpoint rev_parse_http_endpoint(std::string_view url) {
    if (has_ctl_or_space(url)) {
        throw std::runtime_error("endpoint URL contains whitespace or control characters");
    }
    if (url.find('?') != std::string_view::npos || url.find('#') != std::string_view::npos) {
        throw std::runtime_error("endpoint URL must not contain query or fragment");
    }
    constexpr std::string_view kHttp = "http://";
    constexpr std::string_view kHttps = "https://";
    if (url.starts_with(kHttps)) {
        throw std::runtime_error("https:// endpoints require a local TLS proxy; direct http:// is supported");
    }
    if (!url.starts_with(kHttp)) {
        throw std::runtime_error("revision service endpoint must start with http://");
    }
    std::string_view rest = url.substr(kHttp.size());
    size_t slash = rest.find('/');
    std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    std::string_view path = (slash == std::string_view::npos) ? std::string_view{} : rest.substr(slash);

    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        throw std::runtime_error("invalid authority in revision service endpoint URL");
    }

    RevHttpEndpoint ep;
    if (authority.front() == '[') {
        size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            throw std::runtime_error("unterminated IPv6 literal in endpoint URL");
        }
        ep.host = std::string(authority.substr(1, close - 1));
        std::string_view tail = authority.substr(close + 1);
        if (!tail.empty()) {
            if (tail.front() != ':') throw std::runtime_error("invalid port in endpoint URL");
            auto p = rev_parse_u64_string(tail.substr(1));
            if (!p || *p == 0 || *p > 65535) throw std::runtime_error("port out of range in endpoint URL");
            ep.port = static_cast<uint16_t>(*p);
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            ep.host = std::string(authority.substr(0, colon));
            auto p = rev_parse_u64_string(authority.substr(colon + 1));
            if (!p || *p == 0 || *p > 65535) throw std::runtime_error("port out of range in endpoint URL");
            ep.port = static_cast<uint16_t>(*p);
        } else {
            ep.host = std::string(authority);
        }
    }

    if (ep.host.empty()) {
        throw std::runtime_error("empty host in revision service endpoint URL");
    }
    while (!path.empty() && path.back() == '/') path.remove_suffix(1);
    ep.base_path = std::string(path);
    return ep;
}

RevHttpClient::RevHttpClient(const std::string& endpoint_url)
    : RevHttpClient(endpoint_url, Options{}) {}

RevHttpClient::RevHttpClient(const std::string& endpoint_url, const Options& options)
    : ep_(rev_parse_http_endpoint(endpoint_url)), opts_(options) {}

RevHttpResponse RevHttpClient::request(const std::string& method,
                                       const std::string& path_and_query,
                                       const std::map<std::string, std::string>& headers,
                                       const Bytes& body) const {
    RevHttpResponse resp;
    if (!is_valid_http_token(method) || has_ctl_or_space(path_and_query) ||
        path_and_query.find('#') != std::string::npos) {
        resp.transport_error = "invalid HTTP method or request target";
        resp.client_error = true;
        return resp;
    }
    for (const auto& [k, v] : headers) {
        if (!is_valid_http_token(k) || !is_valid_header_value(v)) {
            resp.transport_error = "invalid HTTP header name or value";
            resp.client_error = true;
            return resp;
        }
    }

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string port_str = std::to_string(ep_.port);
    int gai = ::getaddrinfo(ep_.host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        resp.transport_error = std::string("DNS resolution failed for ") + ep_.host + ": " + gai_strerror(gai);
        return resp;
    }

    ScopedFd sock;
    auto connect_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(opts_.connect_timeout_ms);
    std::string last_err = "connect failed";

    for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = std::string("socket failed: ") + std::strerror(errno);
            continue;
        }
        ScopedFd cand(fd);
        (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
            last_err = std::string("fcntl failed: ") + std::strerror(errno);
            continue;
        }
        int cr = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (cr == 0) {
            sock.fd = cand.fd;
            cand.fd = -1;
            break;
        }
        if (errno == EINPROGRESS) {
            if (!wait_fd(fd, POLLOUT, connect_deadline, last_err)) continue;
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                sock.fd = cand.fd;
                cand.fd = -1;
                break;
            }
            last_err = std::string("connect error: ") + std::strerror(so_err ? so_err : errno);
        } else {
            last_err = std::string("connect failed: ") + std::strerror(errno);
        }
    }
    ::freeaddrinfo(res);

    if (sock.fd < 0) {
        resp.transport_error = last_err;
        return resp;
    }

    std::string full_target = ep_.base_path;
    if (path_and_query.empty() || path_and_query.front() != '/') full_target.push_back('/');
    full_target += path_and_query;

    std::string host_hdr = (ep_.host.find(':') != std::string::npos)
                               ? ("[" + ep_.host + "]:" + port_str)
                               : (ep_.host + ":" + port_str);

    std::string req_head = method + " " + full_target + " HTTP/1.1\r\n";
    req_head += "Host: " + host_hdr + "\r\n";
    req_head += "Connection: close\r\n";
    req_head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    for (const auto& [k, v] : headers) {
        std::string lk = to_lower(k);
        if (lk == "host" || lk == "connection" || lk == "content-length") continue;
        req_head += k + ": " + v + "\r\n";
    }
    req_head += "\r\n";

    auto io_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opts_.io_timeout_ms);
    if (!send_all_deadline(sock.fd, req_head.data(), req_head.size(), io_deadline, resp.transport_error)) {
        return resp;
    }
    if (!body.empty() &&
        !send_all_deadline(sock.fd, body.data(), body.size(), io_deadline, resp.transport_error)) {
        return resp;
    }

    std::string raw;
    size_t hdr_end = std::string::npos;
    constexpr size_t kMaxHeaderBytes = 65536;
    while (hdr_end == std::string::npos) {
        bool eof = false;
        if (!recv_chunk_deadline(sock.fd, raw, opts_.max_response_bytes + kMaxHeaderBytes,
                                 io_deadline, eof, resp.transport_error)) {
            return resp;
        }
        hdr_end = raw.find("\r\n\r\n");
        if ((hdr_end == std::string::npos && raw.size() > kMaxHeaderBytes) ||
            (hdr_end != std::string::npos && hdr_end > kMaxHeaderBytes)) {
            resp.transport_error = "HTTP response headers exceed 64 KiB";
            return resp;
        }
        if (hdr_end == std::string::npos && eof) {
            resp.transport_error = "unexpected EOF before HTTP response headers completed";
            return resp;
        }
    }

    std::string_view hdr_block(raw.data(), hdr_end);
    size_t first_crlf = hdr_block.find("\r\n");
    std::string_view status_line =
        (first_crlf == std::string_view::npos) ? hdr_block : hdr_block.substr(0, first_crlf);
    size_t sp1 = status_line.find(' ');
    if (sp1 == std::string_view::npos || !status_line.starts_with("HTTP/1.")) {
        resp.transport_error = "malformed HTTP status line";
        return resp;
    }
    size_t sp2 = status_line.find(' ', sp1 + 1);
    std::string_view code_sv = (sp2 == std::string_view::npos)
                                   ? status_line.substr(sp1 + 1)
                                   : status_line.substr(sp1 + 1, sp2 - sp1 - 1);
    auto parsed_status = rev_parse_u64_string(code_sv);
    if (!parsed_status || *parsed_status < 100 || *parsed_status > 599) {
        resp.transport_error = "invalid HTTP status code";
        return resp;
    }
    resp.status = static_cast<int>(*parsed_status);

    if (first_crlf != std::string_view::npos) {
        size_t pos = first_crlf + 2;
        while (pos < hdr_block.size()) {
            size_t nl = hdr_block.find("\r\n", pos);
            std::string_view line =
                (nl == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, nl - pos);
            size_t colon = line.find(':');
            if (colon != std::string_view::npos) {
                resp.headers[to_lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 2;
        }
    }

    size_t body_pos = hdr_end + 4;
    if (method == "HEAD" || resp.status == 204 || resp.status == 304) {
        return resp;
    }

    if (auto te = resp.headers.find("transfer-encoding");
        te != resp.headers.end() && to_lower(te->second).find("chunked") != std::string::npos) {
        raw.erase(0, body_pos);
        body_pos = 0;
        if (!decode_chunked_body(sock.fd, raw, body_pos, opts_.max_response_bytes,
                                 io_deadline, resp.body, resp.transport_error)) {
            return resp;
        }
        return resp;
    }

    if (auto cl = resp.headers.find("content-length"); cl != resp.headers.end()) {
        auto expected_len = rev_parse_u64_string(cl->second);
        if (!expected_len) {
            resp.transport_error = "invalid Content-Length in HTTP response";
            return resp;
        }
        if (*expected_len > opts_.max_response_bytes) {
            resp.transport_error = "HTTP response Content-Length exceeds max allowed size";
            return resp;
        }
        while (raw.size() - body_pos < *expected_len) {
            bool eof = false;
            if (!recv_chunk_deadline(sock.fd, raw, body_pos + static_cast<size_t>(*expected_len),
                                     io_deadline, eof, resp.transport_error)) {
                return resp;
            }
            if (eof && raw.size() - body_pos < *expected_len) {
                resp.transport_error = "truncated HTTP response body";
                return resp;
            }
        }
        resp.body.assign(reinterpret_cast<const unsigned char*>(raw.data() + body_pos),
                         reinterpret_cast<const unsigned char*>(raw.data() + body_pos + *expected_len));
        return resp;
    }

    // Read until connection close (Connection: close was sent)
    while (true) {
        bool eof = false;
        if (!recv_chunk_deadline(sock.fd, raw, body_pos + opts_.max_response_bytes,
                                 io_deadline, eof, resp.transport_error)) {
            return resp;
        }
        if (eof) break;
    }
    resp.body.assign(reinterpret_cast<const unsigned char*>(raw.data() + body_pos),
                     reinterpret_cast<const unsigned char*>(raw.data() + raw.size()));
    return resp;
}

} // namespace forkfs
