#include "revision_http.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <Network/Network.h>
#include <Security/Security.h>
#include <dispatch/dispatch.h>
#else
#include <csignal>
#include <ctime>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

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

forkfs::String to_lower(std::string_view s) {
    forkfs::String out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

forkfs::String trim(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return forkfs::String(s.substr(b, e - b));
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

bool is_ip_literal(const forkfs::String& host) {
    struct in_addr v4{};
    struct in6_addr v6{};
    return ::inet_pton(AF_INET, host.c_str(), &v4) == 1 ||
           ::inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

int remaining_ms(std::chrono::steady_clock::time_point deadline) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

bool wait_fd(int fd, short events, std::chrono::steady_clock::time_point deadline, forkfs::String& err) {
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
            err = forkfs::String("poll failed: ") + std::strerror(errno);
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

class HttpStream {
public:
    virtual ~HttpStream() = default;
    virtual bool send_all(const void* data,
                          size_t len,
                          std::chrono::steady_clock::time_point deadline,
                          forkfs::String& err) = 0;
    virtual bool recv_chunk(forkfs::String& buf,
                            size_t max_total_bytes,
                            std::chrono::steady_clock::time_point deadline,
                            bool& eof_out,
                            forkfs::String& err) = 0;
};

bool connect_tcp_socket(const forkfs::String& host,
                        uint16_t port,
                        std::chrono::steady_clock::time_point deadline,
                        ScopedFd& out_sock,
                        forkfs::String& err) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    forkfs::String port_str = forkfs::to_string(port);
    int gai = ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        err = forkfs::String("DNS resolution failed for ") + host + ": " + gai_strerror(gai);
        return false;
    }

    forkfs::String last_err = "connect failed";
    for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = forkfs::String("socket failed: ") + std::strerror(errno);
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
            last_err = forkfs::String("fcntl failed: ") + std::strerror(errno);
            continue;
        }
        int cr = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (cr == 0) {
            out_sock.fd = cand.fd;
            cand.fd = -1;
            break;
        }
        if (errno == EINPROGRESS) {
            if (!wait_fd(fd, POLLOUT, deadline, last_err)) continue;
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                out_sock.fd = cand.fd;
                cand.fd = -1;
                break;
            }
            last_err = forkfs::String("connect error: ") + std::strerror(so_err ? so_err : errno);
        } else {
            last_err = forkfs::String("connect failed: ") + std::strerror(errno);
        }
    }
    ::freeaddrinfo(res);
    if (out_sock.fd < 0) {
        err = last_err;
        return false;
    }
    return true;
}

class PlainTcpStream final : public HttpStream {
public:
    explicit PlainTcpStream(ScopedFd&& sock) : sock_(sock.fd) { sock.fd = -1; }

    bool send_all(const void* data,
                  size_t len,
                  std::chrono::steady_clock::time_point deadline,
                  forkfs::String& err) override {
        const auto* p = static_cast<const unsigned char*>(data);
        size_t sent = 0;
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        while (sent < len) {
            if (!wait_fd(sock_.fd, POLLOUT, deadline, err)) return false;
            ssize_t n = ::send(sock_.fd, p + sent, len - sent, flags);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                err = forkfs::String("send failed: ") + std::strerror(errno);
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

    bool recv_chunk(forkfs::String& buf,
                    size_t max_total_bytes,
                    std::chrono::steady_clock::time_point deadline,
                    bool& eof_out,
                    forkfs::String& err) override {
        eof_out = false;
        if (!wait_fd(sock_.fd, POLLIN, deadline, err)) return false;
        char tmp[16384];
        ssize_t n = ::recv(sock_.fd, tmp, sizeof(tmp), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return true;
            err = forkfs::String("recv failed: ") + std::strerror(errno);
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

private:
    ScopedFd sock_;
};

#ifdef __APPLE__

bool decode_base64_pem_body(std::string_view b64, std::vector<unsigned char>& out) {
    out.clear();
    static constexpr int8_t kTable[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    uint32_t acc = 0;
    int bits = 0;
    bool seen_pad = false;
    for (unsigned char c : b64) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        int8_t v = kTable[c];
        if (v == -1) return false;
        if (v == -2) {
            seen_pad = true;
            continue;
        }
        if (seen_pad) return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((acc >> bits) & 0xFF));
        }
    }
    return !out.empty();
}

// Loads one or more PEM X.509 certificates directly into CFArrayRef without touching any keychain.
CFArrayRef load_pem_ca_anchors(const forkfs::String& path, forkfs::String& err) {
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) {
        err = "failed to open CA certificate file: " + path;
        return nullptr;
    }
    in.seekg(0, std::ios::end);
    std::streamoff sz = in.tellg();
    if (sz <= 0 || sz > 4 * 1024 * 1024) {
        err = "CA certificate file is empty or exceeds 4 MiB: " + path;
        return nullptr;
    }
    in.seekg(0, std::ios::beg);
    forkfs::String pem(static_cast<size_t>(sz), '\0');
    if (!in.read(pem.data(), sz)) {
        err = "failed to read CA certificate file: " + path;
        return nullptr;
    }

    CFMutableArrayRef anchors = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
    if (!anchors) {
        err = "failed to allocate CA anchor array";
        return nullptr;
    }

    constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----";
    constexpr std::string_view kEnd = "-----END CERTIFICATE-----";
    size_t pos = 0;
    std::vector<unsigned char> der;
    while (true) {
        size_t b = pem.find(kBegin, pos);
        if (b == forkfs::String::npos) break;
        b += kBegin.size();
        size_t e = pem.find(kEnd, b);
        if (e == forkfs::String::npos) {
            CFRelease(anchors);
            err = "unterminated PEM certificate block in CA file: " + path;
            return nullptr;
        }
        if (!decode_base64_pem_body(std::string_view(pem).substr(b, e - b), der)) {
            CFRelease(anchors);
            err = "invalid base64 in PEM certificate block: " + path;
            return nullptr;
        }
        CFDataRef der_data = CFDataCreate(kCFAllocatorDefault, der.data(), static_cast<CFIndex>(der.size()));
        if (!der_data) {
            CFRelease(anchors);
            err = "failed to allocate DER buffer";
            return nullptr;
        }
        SecCertificateRef cert = SecCertificateCreateWithData(kCFAllocatorDefault, der_data);
        CFRelease(der_data);
        if (!cert) {
            CFRelease(anchors);
            err = "invalid X.509 DER certificate in CA file: " + path;
            return nullptr;
        }
        CFArrayAppendValue(anchors, cert);
        CFRelease(cert);
        pos = e + kEnd.size();
    }

    if (CFArrayGetCount(anchors) == 0) {
        CFRelease(anchors);
        err = "no PEM CERTIFICATE blocks found in CA file: " + path;
        return nullptr;
    }
    return anchors;
}

forkfs::String cf_string_to_std(CFStringRef s) {
    if (!s) return {};
    CFIndex len = CFStringGetLength(s);
    CFIndex max_size = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    forkfs::String out(static_cast<size_t>(max_size), '\0');
    if (CFStringGetCString(s, out.data(), max_size, kCFStringEncodingUTF8)) {
        out.resize(std::strlen(out.c_str()));
        return out;
    }
    return {};
}

class AppleTlsStream final : public HttpStream {
public:
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        bool ready = false;
        bool failed = false;
        bool tls_verify_failed = false;
        forkfs::String error_msg;
        CFArrayRef custom_anchors = nullptr;
        ~State() {
            if (custom_anchors) CFRelease(custom_anchors);
        }
    };

    AppleTlsStream(nw_connection_t conn, dispatch_queue_t queue, std::shared_ptr<State> state)
        : conn_(conn), queue_(queue), state_(std::move(state)) {}

    ~AppleTlsStream() override {
        if (conn_) {
            nw_connection_cancel(conn_);
            nw_release(conn_);
        }
        if (queue_) {
            dispatch_release(queue_);
        }
    }

    static std::unique_ptr<AppleTlsStream> connect(const RevHttpEndpoint& ep,
                                                   const RevHttpClient::Options& opts,
                                                   std::chrono::steady_clock::time_point deadline,
                                                   forkfs::String& err,
                                                   bool& client_err_out) {
        if (!opts.client_cert_path.empty() || !opts.client_key_path.empty()) {
            err = "PEM mTLS client certificates are not supported via macOS Network.framework; use Linux/OpenSSL or a local TLS proxy";
            client_err_out = true;
            return nullptr;
        }

        CFArrayRef custom_anchors = nullptr;
        if (!opts.ca_cert_path.empty()) {
            custom_anchors = load_pem_ca_anchors(opts.ca_cert_path, err);
            if (!custom_anchors) {
                client_err_out = true;
                return nullptr;
            }
        }

        dispatch_queue_t queue = dispatch_queue_create("world.forks.revhttp.tls", DISPATCH_QUEUE_SERIAL);
        if (!queue) {
            if (custom_anchors) CFRelease(custom_anchors);
            err = "failed to create dispatch queue for TLS";
            return nullptr;
        }

        auto state = std::make_shared<State>();
        state->custom_anchors = custom_anchors;
        const forkfs::String host_copy = ep.host;
        const bool host_is_ip = is_ip_literal(ep.host);

        nw_parameters_t params = nw_parameters_create_secure_tcp(
            ^(nw_protocol_options_t tls_options) {
                sec_protocol_options_t sec = nw_tls_copy_sec_protocol_options(tls_options);
                sec_protocol_options_set_min_tls_protocol_version(sec, tls_protocol_version_TLSv12);
                if (!host_is_ip) {
                    sec_protocol_options_set_tls_server_name(sec, host_copy.c_str());
                }
                if (state->custom_anchors) {
                    sec_protocol_options_set_verify_block(
                        sec,
                        ^(sec_protocol_metadata_t /*metadata*/,
                          sec_trust_t sec_trust,
                          sec_protocol_verify_complete_t complete) {
                            SecTrustRef trust = sec_trust_copy_ref(sec_trust);
                            if (!trust) {
                                {
                                    std::lock_guard lock(state->mu);
                                    state->tls_verify_failed = true;
                                    state->failed = true;
                                    state->error_msg = "TLS trust object unavailable";
                                }
                                state->cv.notify_all();
                                complete(false);
                                return;
                            }
                            CFStringRef host_cf = CFStringCreateWithBytes(
                                kCFAllocatorDefault,
                                reinterpret_cast<const UInt8*>(host_copy.data()),
                                static_cast<CFIndex>(host_copy.size()),
                                kCFStringEncodingUTF8,
                                false);
                            SecPolicyRef policy = SecPolicyCreateSSL(true, host_cf);
                            if (host_cf) CFRelease(host_cf);
                            if (policy) {
                                SecTrustSetPolicies(trust, policy);
                                CFRelease(policy);
                            }
                            SecTrustSetAnchorCertificates(trust, state->custom_anchors);
                            SecTrustSetAnchorCertificatesOnly(trust, true);
                            CFErrorRef cf_err = nullptr;
                            bool ok = SecTrustEvaluateWithError(trust, &cf_err);
                            if (!ok) {
                                forkfs::String detail = "TLS certificate verification failed";
                                if (cf_err) {
                                    CFStringRef desc = CFErrorCopyDescription(cf_err);
                                    forkfs::String s = cf_string_to_std(desc);
                                    if (desc) CFRelease(desc);
                                    if (!s.empty()) detail += ": " + s;
                                    CFRelease(cf_err);
                                }
                                {
                                    std::lock_guard lock(state->mu);
                                    state->tls_verify_failed = true;
                                    state->failed = true;
                                    state->error_msg = std::move(detail);
                                }
                                state->cv.notify_all();
                            }
                            CFRelease(trust);
                            complete(ok);
                        },
                        queue);
                }
                nw_release(sec);
            },
            NW_PARAMETERS_DEFAULT_CONFIGURATION);

        if (!params) {
            dispatch_release(queue);
            err = "failed to create TLS network parameters";
            return nullptr;
        }

        forkfs::String port_str = forkfs::to_string(ep.port);
        nw_endpoint_t endpoint = nw_endpoint_create_host(ep.host.c_str(), port_str.c_str());
        if (!endpoint) {
            nw_release(params);
            dispatch_release(queue);
            err = "failed to create network endpoint";
            return nullptr;
        }

        nw_connection_t conn = nw_connection_create(endpoint, params);
        nw_release(endpoint);
        nw_release(params);
        if (!conn) {
            dispatch_release(queue);
            err = "failed to create TLS connection";
            return nullptr;
        }

        nw_connection_set_queue(conn, queue);
        nw_connection_set_state_changed_handler(conn, ^(nw_connection_state_t nw_state, nw_error_t nw_err) {
            std::lock_guard lock(state->mu);
            if (nw_state == nw_connection_state_ready) {
                state->ready = true;
                state->cv.notify_all();
            } else if (nw_state == nw_connection_state_failed || nw_state == nw_connection_state_waiting) {
                nw_error_domain_t dom = nw_err ? nw_error_get_error_domain(nw_err) : nw_error_domain_invalid;
                int code = nw_err ? nw_error_get_error_code(nw_err) : 0;
                if (dom == nw_error_domain_tls) {
                    state->tls_verify_failed = true;
                    state->failed = true;
                    if (state->error_msg.empty()) {
                        state->error_msg = "TLS handshake/certificate verification failed (status " +
                                           forkfs::to_string(code) + ")";
                    }
                    state->cv.notify_all();
                } else if (nw_state == nw_connection_state_failed ||
                           (dom == nw_error_domain_posix && code == ECONNREFUSED) ||
                           dom == nw_error_domain_dns) {
                    state->failed = true;
                    if (state->error_msg.empty()) {
                        if (dom == nw_error_domain_posix) {
                            state->error_msg = forkfs::String("connect failed: ") + std::strerror(code);
                        } else if (dom == nw_error_domain_dns) {
                            state->error_msg = "DNS resolution failed (code " + forkfs::to_string(code) + ")";
                        } else {
                            state->error_msg = "TLS connection failed (code " + forkfs::to_string(code) + ")";
                        }
                    }
                    state->cv.notify_all();
                }
            }
        });

        nw_connection_start(conn);

        auto stream = std::make_unique<AppleTlsStream>(conn, queue, state);
        {
            std::unique_lock lock(state->mu);
            bool done = state->cv.wait_until(lock, deadline, [&] { return state->ready || state->failed; });
            if (!done) {
                err = "TLS connect/handshake timed out";
                return nullptr;
            }
            if (state->failed) {
                err = state->error_msg.empty() ? "TLS connection failed" : state->error_msg;
                if (state->tls_verify_failed) client_err_out = true;
                return nullptr;
            }
        }
        return stream;
    }

    bool send_all(const void* data,
                  size_t len,
                  std::chrono::steady_clock::time_point deadline,
                  forkfs::String& err) override {
        if (len == 0) return true;
        struct SendWait {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
            forkfs::String error_msg;
        };
        auto sw = std::make_shared<SendWait>();
        dispatch_data_t payload = dispatch_data_create(data, len, queue_, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        nw_connection_send(conn_, payload, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true, ^(nw_error_t nw_err) {
            std::lock_guard lock(sw->mu);
            sw->done = true;
            if (nw_err) {
                sw->error_msg = "TLS send failed (code " + forkfs::to_string(nw_error_get_error_code(nw_err)) + ")";
            }
            sw->cv.notify_all();
        });
        dispatch_release(payload);

        std::unique_lock lock(sw->mu);
        if (!sw->cv.wait_until(lock, deadline, [&] { return sw->done; })) {
            err = "TLS send timed out";
            return false;
        }
        if (!sw->error_msg.empty()) {
            err = sw->error_msg;
            return false;
        }
        return true;
    }

    bool recv_chunk(forkfs::String& buf,
                    size_t max_total_bytes,
                    std::chrono::steady_clock::time_point deadline,
                    bool& eof_out,
                    forkfs::String& err) override {
        eof_out = false;
        if (eof_) {
            eof_out = true;
            return true;
        }
        struct RecvWait {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
            bool eof = false;
            forkfs::String chunk;
            forkfs::String error_msg;
        };
        auto rw = std::make_shared<RecvWait>();
        nw_connection_receive(conn_, 1, 16384,
                              ^(dispatch_data_t content,
                                nw_content_context_t /*context*/,
                                bool is_complete,
                                nw_error_t nw_err) {
                                  std::lock_guard lock(rw->mu);
                                  if (content) {
                                      dispatch_data_apply(content,
                                                          ^bool(dispatch_data_t /*region*/,
                                                                size_t /*offset*/,
                                                                const void* buffer,
                                                                size_t size) {
                                                              rw->chunk.append(static_cast<const char*>(buffer), size);
                                                              return true;
                                                          });
                                  }
                                  if (nw_err) {
                                      nw_error_domain_t dom = nw_error_get_error_domain(nw_err);
                                      int code = nw_error_get_error_code(nw_err);
                                      if (is_complete && rw->chunk.empty()) {
                                          rw->eof = true;
                                      } else if (dom == nw_error_domain_posix && code == ECONNRESET && is_complete) {
                                          rw->eof = true;
                                      } else {
                                          rw->error_msg = "TLS receive failed (code " + forkfs::to_string(code) + ")";
                                      }
                                  } else if (is_complete) {
                                      rw->eof = true;
                                  }
                                  rw->done = true;
                                  rw->cv.notify_all();
                              });

        std::unique_lock lock(rw->mu);
        if (!rw->cv.wait_until(lock, deadline, [&] { return rw->done; })) {
            err = "TLS receive timed out";
            return false;
        }
        if (!rw->error_msg.empty()) {
            err = rw->error_msg;
            return false;
        }
        if (rw->eof) eof_ = true;
        if (!rw->chunk.empty()) {
            if (buf.size() + rw->chunk.size() > max_total_bytes) {
                err = "HTTP response exceeded max allowed size";
                return false;
            }
            buf.append(rw->chunk);
            return true;
        }
        if (rw->eof) {
            eof_out = true;
        }
        return true;
    }

private:
    nw_connection_t conn_ = nullptr;
    dispatch_queue_t queue_ = nullptr;
    std::shared_ptr<State> state_;
    bool eof_ = false;
};

#else // Linux / OpenSSL

// Per-thread SIGPIPE suppression around OpenSSL socket I/O so peer disconnects
// surface as transport errors (for retry logic) instead of terminating CLI processes.
struct ScopedSigpipeSuppress {
    sigset_t old_mask{};
    bool active = false;
    bool was_pending = false;

    ScopedSigpipeSuppress() {
        sigset_t pending{};
        if (::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
            was_pending = true;
        }
        sigset_t pipe_set{};
        sigemptyset(&pipe_set);
        sigaddset(&pipe_set, SIGPIPE);
        if (::pthread_sigmask(SIG_BLOCK, &pipe_set, &old_mask) == 0) {
            active = true;
        }
    }

    ~ScopedSigpipeSuppress() {
        if (!active) return;
        if (!was_pending) {
            sigset_t pipe_set{};
            sigemptyset(&pipe_set);
            sigaddset(&pipe_set, SIGPIPE);
            struct timespec zero{0, 0};
            while (::sigtimedwait(&pipe_set, nullptr, &zero) < 0 && errno == EINTR) {
            }
        }
        (void)::pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    }

    ScopedSigpipeSuppress(const ScopedSigpipeSuppress&) = delete;
    ScopedSigpipeSuppress& operator=(const ScopedSigpipeSuppress&) = delete;
};

forkfs::String openssl_last_error(const forkfs::String& fallback) {
    unsigned long code = ERR_get_error();
    if (code == 0) return fallback;
    char buf[256];
    ERR_error_string_n(code, buf, sizeof(buf));
    return forkfs::String(buf);
}

class OpenSslStream final : public HttpStream {
public:
    OpenSslStream(ScopedFd&& sock, SSL_CTX* ctx, SSL* ssl) : sock_(sock.fd), ctx_(ctx), ssl_(ssl) {
        sock.fd = -1;
    }

    ~OpenSslStream() override {
        if (ssl_) {
            ScopedSigpipeSuppress sigpipe_guard;
            (void)SSL_shutdown(ssl_);
            SSL_free(ssl_);
        }
        if (ctx_) SSL_CTX_free(ctx_);
    }

    static std::unique_ptr<OpenSslStream> connect(const RevHttpEndpoint& ep,
                                                  const RevHttpClient::Options& opts,
                                                  std::chrono::steady_clock::time_point deadline,
                                                  forkfs::String& err,
                                                  bool& client_err_out) {
        SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
        if (!ctx) {
            err = openssl_last_error("SSL_CTX_new failed");
            return nullptr;
        }
        auto free_ctx = [&]() {
            if (ctx) {
                SSL_CTX_free(ctx);
                ctx = nullptr;
            }
        };

        if (SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1) {
            err = openssl_last_error("failed to set minimum TLS 1.2 version");
            free_ctx();
            return nullptr;
        }
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);

        if (!opts.ca_cert_path.empty()) {
            if (SSL_CTX_load_verify_locations(ctx, opts.ca_cert_path.c_str(), nullptr) != 1) {
                err = "failed to load CA certificate file '" + opts.ca_cert_path +
                      "': " + openssl_last_error("invalid CA file");
                client_err_out = true;
                free_ctx();
                return nullptr;
            }
        } else {
            if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
                err = openssl_last_error("failed to load default system CA certificates");
                free_ctx();
                return nullptr;
            }
        }

        if (!opts.client_cert_path.empty()) {
            if (SSL_CTX_use_certificate_chain_file(ctx, opts.client_cert_path.c_str()) != 1) {
                err = "failed to load client certificate '" + opts.client_cert_path +
                      "': " + openssl_last_error("invalid client cert");
                client_err_out = true;
                free_ctx();
                return nullptr;
            }
            if (SSL_CTX_use_PrivateKey_file(ctx, opts.client_key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
                err = "failed to load client key '" + opts.client_key_path +
                      "': " + openssl_last_error("invalid client key");
                client_err_out = true;
                free_ctx();
                return nullptr;
            }
            if (SSL_CTX_check_private_key(ctx) != 1) {
                err = "client private key does not match client certificate";
                client_err_out = true;
                free_ctx();
                return nullptr;
            }
        }

        SSL* ssl = SSL_new(ctx);
        if (!ssl) {
            err = openssl_last_error("SSL_new failed");
            free_ctx();
            return nullptr;
        }
        auto free_all = [&]() {
            if (ssl) {
                SSL_free(ssl);
                ssl = nullptr;
            }
            free_ctx();
        };

        X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (is_ip_literal(ep.host)) {
            if (X509_VERIFY_PARAM_set1_ip_asc(param, ep.host.c_str()) != 1) {
                err = "failed to configure TLS IP verification for " + ep.host;
                client_err_out = true;
                free_all();
                return nullptr;
            }
        } else {
            if (SSL_set_tlsext_host_name(ssl, ep.host.c_str()) != 1 ||
                X509_VERIFY_PARAM_set1_host(param, ep.host.c_str(), ep.host.size()) != 1) {
                err = "failed to configure TLS SNI/hostname verification for " + ep.host;
                client_err_out = true;
                free_all();
                return nullptr;
            }
        }

        ScopedFd sock;
        if (!connect_tcp_socket(ep.host, ep.port, deadline, sock, err)) {
            free_all();
            return nullptr;
        }

        if (SSL_set_fd(ssl, sock.fd) != 1) {
            err = openssl_last_error("SSL_set_fd failed");
            free_all();
            return nullptr;
        }

        while (true) {
            ERR_clear_error();
            int r = 0;
            {
                ScopedSigpipeSuppress sigpipe_guard;
                r = SSL_connect(ssl);
            }
            if (r == 1) break;
            int ssl_err = SSL_get_error(ssl, r);
            if (ssl_err == SSL_ERROR_WANT_READ) {
                if (!wait_fd(sock.fd, POLLIN, deadline, err)) {
                    free_all();
                    return nullptr;
                }
                continue;
            }
            if (ssl_err == SSL_ERROR_WANT_WRITE) {
                if (!wait_fd(sock.fd, POLLOUT, deadline, err)) {
                    free_all();
                    return nullptr;
                }
                continue;
            }
            long verify_res = SSL_get_verify_result(ssl);
            if (verify_res != X509_V_OK) {
                err = forkfs::String("TLS certificate verification failed: ") +
                      X509_verify_cert_error_string(verify_res);
                client_err_out = true;
            } else {
                err = "TLS handshake failed: " + openssl_last_error("SSL_connect error");
            }
            free_all();
            return nullptr;
        }

        return std::make_unique<OpenSslStream>(std::move(sock), ctx, ssl);
    }

    bool send_all(const void* data,
                  size_t len,
                  std::chrono::steady_clock::time_point deadline,
                  forkfs::String& err) override {
        const auto* p = static_cast<const unsigned char*>(data);
        size_t sent = 0;
        while (sent < len) {
            ERR_clear_error();
            int chunk = static_cast<int>(std::min<size_t>(len - sent, 65536));
            int n = 0;
            {
                ScopedSigpipeSuppress sigpipe_guard;
                n = SSL_write(ssl_, p + sent, chunk);
            }
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            int ssl_err = SSL_get_error(ssl_, n);
            if (ssl_err == SSL_ERROR_WANT_READ) {
                if (!wait_fd(sock_.fd, POLLIN, deadline, err)) return false;
                continue;
            }
            if (ssl_err == SSL_ERROR_WANT_WRITE) {
                if (!wait_fd(sock_.fd, POLLOUT, deadline, err)) return false;
                continue;
            }
            err = "TLS send failed: " + openssl_last_error("SSL_write error");
            return false;
        }
        return true;
    }

    bool recv_chunk(forkfs::String& buf,
                    size_t max_total_bytes,
                    std::chrono::steady_clock::time_point deadline,
                    bool& eof_out,
                    forkfs::String& err) override {
        eof_out = false;
        char tmp[16384];
        while (true) {
            ERR_clear_error();
            int n = 0;
            {
                ScopedSigpipeSuppress sigpipe_guard;
                n = SSL_read(ssl_, tmp, sizeof(tmp));
            }
            if (n > 0) {
                if (buf.size() + static_cast<size_t>(n) > max_total_bytes) {
                    err = "HTTP response exceeded max allowed size";
                    return false;
                }
                buf.append(tmp, static_cast<size_t>(n));
                return true;
            }
            int ssl_err = SSL_get_error(ssl_, n);
            if (ssl_err == SSL_ERROR_ZERO_RETURN) {
                eof_out = true;
                return true;
            }
            if (ssl_err == SSL_ERROR_WANT_READ) {
                if (!wait_fd(sock_.fd, POLLIN, deadline, err)) return false;
                continue;
            }
            if (ssl_err == SSL_ERROR_WANT_WRITE) {
                if (!wait_fd(sock_.fd, POLLOUT, deadline, err)) return false;
                continue;
            }
            if (ssl_err == SSL_ERROR_SYSCALL && errno == 0 && ERR_peek_error() == 0) {
                eof_out = true;
                return true;
            }
            err = "TLS receive failed: " + openssl_last_error("SSL_read error");
            return false;
        }
    }

private:
    ScopedFd sock_;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
};

#endif

bool decode_chunked_body(HttpStream& stream,
                         forkfs::String& raw_buf,
                         size_t& pos,
                         size_t max_body_bytes,
                         std::chrono::steady_clock::time_point deadline,
                         Bytes& body_out,
                         forkfs::String& err) {
    body_out.clear();
    const size_t max_wire = max_body_bytes + 65536;
    constexpr size_t kMaxChunkLineBytes = 4096;
    size_t total_wire_bytes = raw_buf.size() - pos;

    auto recv_more = [&](bool& eof_out) -> bool {
        size_t before = raw_buf.size();
        if (!stream.recv_chunk(raw_buf, max_wire, deadline, eof_out, err)) return false;
        size_t added = raw_buf.size() - before;
        if (added > max_wire || total_wire_bytes > max_wire - added) {
            err = "chunked HTTP wire payload exceeds max allowed size";
            return false;
        }
        total_wire_bytes += added;
        return true;
    };

    auto ensure_line = [&](forkfs::String& line_out) -> bool {
        while (true) {
            size_t crlf = raw_buf.find("\r\n", pos);
            if (crlf != forkfs::String::npos) {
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
        forkfs::String size_line;
        if (!ensure_line(size_line)) return false;
        size_t semi = size_line.find(';');
        forkfs::String hex_part = trim(semi == forkfs::String::npos ? std::string_view(size_line)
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
                forkfs::String trailer;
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
    RevHttpEndpoint ep;
    std::string_view rest;
    if (url.starts_with(kHttps)) {
        ep.tls = true;
        ep.port = 443;
        rest = url.substr(kHttps.size());
    } else if (url.starts_with(kHttp)) {
        ep.tls = false;
        ep.port = 80;
        rest = url.substr(kHttp.size());
    } else {
        throw std::runtime_error("revision service endpoint must start with http:// or https://");
    }

    size_t slash = rest.find('/');
    std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    std::string_view path = (slash == std::string_view::npos) ? std::string_view{} : rest.substr(slash);

    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        throw std::runtime_error("invalid authority in revision service endpoint URL");
    }

    if (authority.front() == '[') {
        size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            throw std::runtime_error("unterminated IPv6 literal in endpoint URL");
        }
        ep.host = forkfs::String(authority.substr(1, close - 1));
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
            ep.host = forkfs::String(authority.substr(0, colon));
            auto p = rev_parse_u64_string(authority.substr(colon + 1));
            if (!p || *p == 0 || *p > 65535) throw std::runtime_error("port out of range in endpoint URL");
            ep.port = static_cast<uint16_t>(*p);
        } else {
            ep.host = forkfs::String(authority);
        }
    }

    if (ep.host.empty()) {
        throw std::runtime_error("empty host in revision service endpoint URL");
    }
    while (!path.empty() && path.back() == '/') path.remove_suffix(1);
    ep.base_path = forkfs::String(path);
    return ep;
}

RevHttpClient::RevHttpClient(const forkfs::String& endpoint_url)
    : RevHttpClient(endpoint_url, Options{}) {}

RevHttpClient::RevHttpClient(const forkfs::String& endpoint_url, const Options& options)
    : ep_(rev_parse_http_endpoint(endpoint_url)), opts_(options) {}

RevHttpResponse RevHttpClient::request(const forkfs::String& method,
                                       const forkfs::String& path_and_query,
                                       const std::map<forkfs::String, forkfs::String>& headers,
                                       const Bytes& body) const {
    RevHttpResponse resp;
    if (!is_valid_http_token(method) || has_ctl_or_space(path_and_query) ||
        path_and_query.find('#') != forkfs::String::npos) {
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
    if (opts_.client_cert_path.empty() != opts_.client_key_path.empty()) {
        resp.transport_error = "both client_cert_path and client_key_path must be specified for mTLS";
        resp.client_error = true;
        return resp;
    }

    auto connect_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(opts_.connect_timeout_ms);
    std::unique_ptr<HttpStream> stream;
    if (ep_.tls) {
#ifdef __APPLE__
        stream = AppleTlsStream::connect(ep_, opts_, connect_deadline, resp.transport_error, resp.client_error);
#else
        stream = OpenSslStream::connect(ep_, opts_, connect_deadline, resp.transport_error, resp.client_error);
#endif
        if (!stream) return resp;
    } else {
        ScopedFd sock;
        if (!connect_tcp_socket(ep_.host, ep_.port, connect_deadline, sock, resp.transport_error)) {
            return resp;
        }
        stream = std::make_unique<PlainTcpStream>(std::move(sock));
    }

    forkfs::String port_str = forkfs::to_string(ep_.port);
    forkfs::String full_target = ep_.base_path;
    if (path_and_query.empty() || path_and_query.front() != '/') full_target.push_back('/');
    full_target += path_and_query;

    forkfs::String host_hdr = (ep_.host.find(':') != forkfs::String::npos)
                               ? ("[" + ep_.host + "]:" + port_str)
                               : (ep_.host + ":" + port_str);

    forkfs::String req_head = method + " " + full_target + " HTTP/1.1\r\n";
    req_head += "Host: " + host_hdr + "\r\n";
    req_head += "Connection: close\r\n";
    req_head += "Content-Length: " + forkfs::to_string(body.size()) + "\r\n";
    for (const auto& [k, v] : headers) {
        forkfs::String lk = to_lower(k);
        if (lk == "host" || lk == "connection" || lk == "content-length") continue;
        req_head += k + ": " + v + "\r\n";
    }
    req_head += "\r\n";

    auto io_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opts_.io_timeout_ms);
    if (!stream->send_all(req_head.data(), req_head.size(), io_deadline, resp.transport_error)) {
        return resp;
    }
    if (!body.empty() &&
        !stream->send_all(body.data(), body.size(), io_deadline, resp.transport_error)) {
        return resp;
    }

    forkfs::String raw;
    size_t hdr_end = forkfs::String::npos;
    constexpr size_t kMaxHeaderBytes = 65536;
    while (hdr_end == forkfs::String::npos) {
        bool eof = false;
        if (!stream->recv_chunk(raw, opts_.max_response_bytes + kMaxHeaderBytes,
                                io_deadline, eof, resp.transport_error)) {
            return resp;
        }
        hdr_end = raw.find("\r\n\r\n");
        if ((hdr_end == forkfs::String::npos && raw.size() > kMaxHeaderBytes) ||
            (hdr_end != forkfs::String::npos && hdr_end > kMaxHeaderBytes)) {
            resp.transport_error = "HTTP response headers exceed 64 KiB";
            return resp;
        }
        if (hdr_end == forkfs::String::npos && eof) {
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
        te != resp.headers.end() && to_lower(te->second).find("chunked") != forkfs::String::npos) {
        raw.erase(0, body_pos);
        body_pos = 0;
        if (!decode_chunked_body(*stream, raw, body_pos, opts_.max_response_bytes,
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
            if (!stream->recv_chunk(raw, body_pos + static_cast<size_t>(*expected_len),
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
        if (!stream->recv_chunk(raw, body_pos + opts_.max_response_bytes,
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
