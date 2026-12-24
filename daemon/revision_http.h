#pragma once
#include "revision_wire.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include "forkfs_string.h"
#include <string_view>

namespace forkfs {

struct RevHttpResponse {
    int status = 0;
    std::map<forkfs::String, forkfs::String> headers; // lower-case header names
    Bytes body;
    forkfs::String transport_error;
    bool client_error = false; // true for local request validation failures (must not be retried)
};

struct RevHttpEndpoint {
    bool tls = false;
    forkfs::String host;
    uint16_t port = 80;
    forkfs::String base_path; // empty or leading '/' without trailing '/'
};

// Parses "http://host[:port][/base_path]" or "https://host[:port][/base_path]" strictly
// (rejects unsupported schemes, userinfo credentials, query/fragment, or control chars).
RevHttpEndpoint rev_parse_http_endpoint(std::string_view url);

// Zero-external-runtime HTTP/1.1 + HTTPS/TLS client (Network.framework/Security on macOS,
// system OpenSSL on Linux).
class RevHttpClient {
public:
    struct Options {
        int connect_timeout_ms = 5000;
        int io_timeout_ms = 30000;
        size_t max_response_bytes = 32 * 1024 * 1024; // 32 MiB (accommodates 16 MiB FFPK0001 + framing)
        forkfs::String ca_cert_path;     // optional PEM CA bundle overriding system trust anchors
        forkfs::String client_cert_path; // optional PEM client certificate for mTLS
        forkfs::String client_key_path;  // optional PEM client private key for mTLS
    };

    explicit RevHttpClient(const forkfs::String& endpoint_url);
    RevHttpClient(const forkfs::String& endpoint_url, const Options& options);

    RevHttpResponse request(const forkfs::String& method,
                            const forkfs::String& path_and_query,
                            const std::map<forkfs::String, forkfs::String>& headers = {},
                            const Bytes& body = {}) const;

private:
    RevHttpEndpoint ep_;
    Options opts_;
};

} // namespace forkfs
