#pragma once
#include "revision_wire.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace forkfs {

struct RevHttpResponse {
    int status = 0;
    std::map<std::string, std::string> headers; // lower-case header names
    Bytes body;
    std::string transport_error;
    bool client_error = false; // true for local request validation failures (must not be retried)
};

struct RevHttpEndpoint {
    std::string host;
    uint16_t port = 80;
    std::string base_path; // empty or leading '/' without trailing '/'
};

// Parses "http://host[:port][/base_path]" strictly (rejects unsupported schemes/credentials/CRLF).
RevHttpEndpoint rev_parse_http_endpoint(std::string_view url);

// Zero-dependency POSIX TCP HTTP/1.1 client (no external libcurl/runtime dependency).
class RevHttpClient {
public:
    struct Options {
        int connect_timeout_ms = 5000;
        int io_timeout_ms = 30000;
        size_t max_response_bytes = 32 * 1024 * 1024; // 32 MiB (accommodates 16 MiB FFPK0001 + framing)
    };

    explicit RevHttpClient(const std::string& endpoint_url);
    RevHttpClient(const std::string& endpoint_url, const Options& options);

    RevHttpResponse request(const std::string& method,
                            const std::string& path_and_query,
                            const std::map<std::string, std::string>& headers = {},
                            const Bytes& body = {}) const;

private:
    RevHttpEndpoint ep_;
    Options opts_;
};

} // namespace forkfs
