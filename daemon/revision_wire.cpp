#include "revision_wire.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unistd.h>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>
#endif

namespace forkfs {
namespace {

uint16_t load_le16(const unsigned char* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t load_le32(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t load_le64(const unsigned char* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (i * 8);
    return v;
}

void store_le32(unsigned char* p, uint32_t v) {
    p[0] = static_cast<unsigned char>(v & 0xff);
    p[1] = static_cast<unsigned char>((v >> 8) & 0xff);
    p[2] = static_cast<unsigned char>((v >> 16) & 0xff);
    p[3] = static_cast<unsigned char>((v >> 24) & 0xff);
}

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    return -1;
}

ObjectId pack_digest_bytes(const unsigned char* data, size_t len) {
    constexpr std::string_view domain = "forkfs.revision-service.pack.v1";
    Bytes buf;
    buf.reserve(domain.size() + 1 + len);
    buf.insert(buf.end(), domain.begin(), domain.end());
    buf.push_back(0);
    buf.insert(buf.end(), data, data + len);
    return rev_sha256(buf);
}

// Strict recursive-descent JSON parser (rejects duplicate keys and trailing bytes).
class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {}

    bool parse(RevJson& out, forkfs::String& err) {
        skip_ws();
        if (!parse_value(out, 0, err)) return false;
        skip_ws();
        if (pos_ != s_.size()) {
            err = "trailing characters after JSON value";
            return false;
        }
        return true;
    }

private:
    static constexpr size_t kMaxDepth = 64;
    std::string_view s_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool parse_value(RevJson& out, size_t depth, forkfs::String& err) {
        if (depth > kMaxDepth) {
            err = "JSON nesting exceeds limit";
            return false;
        }
        skip_ws();
        if (pos_ >= s_.size()) {
            err = "unexpected end of JSON input";
            return false;
        }
        char c = s_[pos_];
        if (c == 'n') return parse_literal("null", RevJson(nullptr), out, err);
        if (c == 't') return parse_literal("true", RevJson(true), out, err);
        if (c == 'f') return parse_literal("false", RevJson(false), out, err);
        if (c == '"') {
            forkfs::String str;
            if (!parse_string(str, err)) return false;
            out = RevJson(std::move(str));
            return true;
        }
        if (c == '[') return parse_array(out, depth + 1, err);
        if (c == '{') return parse_object(out, depth + 1, err);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out, err);
        err = "unexpected JSON token";
        return false;
    }

    bool parse_literal(std::string_view lit, RevJson val, RevJson& out, forkfs::String& err) {
        if (s_.substr(pos_, lit.size()) != lit) {
            err = "invalid JSON literal";
            return false;
        }
        pos_ += lit.size();
        out = std::move(val);
        return true;
    }

    static bool append_utf8(uint32_t cp, forkfs::String& out) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            return false;
        }
        return true;
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            int d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
            else if (c >= 'A' && c <= 'F') d = 10 + (c - 'A');
            if (d < 0) return false;
            v = (v << 4) | static_cast<uint32_t>(d);
        }
        out = v;
        return true;
    }

    bool parse_string(forkfs::String& out, forkfs::String& err) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            err = "expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            unsigned char ch = static_cast<unsigned char>(s_[pos_++]);
            if (ch == '"') return true;
            if (ch < 0x20) {
                err = "unescaped control character in JSON string";
                return false;
            }
            if (ch != '\\') {
                out.push_back(static_cast<char>(ch));
                continue;
            }
            if (pos_ >= s_.size()) {
                err = "truncated JSON escape sequence";
                return false;
            }
            char esc = s_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) {
                        err = "invalid \\u escape";
                        return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                            err = "unpaired UTF-16 high surrogate";
                            return false;
                        }
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!parse_hex4(low) || low < 0xDC00 || low > 0xDFFF) {
                            err = "invalid UTF-16 low surrogate";
                            return false;
                        }
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        err = "unexpected UTF-16 low surrogate";
                        return false;
                    }
                    if (!append_utf8(cp, out)) {
                        err = "invalid unicode code point";
                        return false;
                    }
                    break;
                }
                default:
                    err = "unknown JSON escape";
                    return false;
            }
        }
        err = "unterminated JSON string";
        return false;
    }

    bool parse_number(RevJson& out, forkfs::String& err) {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) {
            err = "invalid JSON number";
            return false;
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            err = "invalid JSON number";
            return false;
        }
        bool is_float = false;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                err = "invalid JSON fractional number";
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                err = "invalid JSON exponent";
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        std::string_view tok = s_.substr(start, pos_ - start);
        if (!is_float) {
            int64_t v = 0;
            auto r = std::from_chars(tok.data(), tok.data() + tok.size(), v);
            if (r.ec == std::errc{} && r.ptr == tok.data() + tok.size()) {
                out = RevJson(v);
                return true;
            }
        }
        forkfs::String tmp(tok);
        char* endp = nullptr;
        errno = 0;
        double d = std::strtod(tmp.c_str(), &endp);
        if (errno != 0 || endp != tmp.c_str() + tmp.size() || !std::isfinite(d)) {
            err = "JSON number out of range";
            return false;
        }
        out = RevJson(d);
        return true;
    }

    bool parse_array(RevJson& out, size_t depth, forkfs::String& err) {
        ++pos_; // '['
        RevJson::Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            out = RevJson(std::move(arr));
            return true;
        }
        while (true) {
            RevJson elem;
            if (!parse_value(elem, depth, err)) return false;
            arr.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= s_.size()) {
                err = "unterminated JSON array";
                return false;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                out = RevJson(std::move(arr));
                return true;
            }
            if (s_[pos_] != ',') {
                err = "expected ',' or ']' in JSON array";
                return false;
            }
            ++pos_;
        }
    }

    bool parse_object(RevJson& out, size_t depth, forkfs::String& err) {
        ++pos_; // '{'
        RevJson::Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            out = RevJson(std::move(obj));
            return true;
        }
        while (true) {
            skip_ws();
            forkfs::String key;
            if (!parse_string(key, err)) return false;
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                err = "expected ':' after JSON object key";
                return false;
            }
            ++pos_;
            RevJson val;
            if (!parse_value(val, depth, err)) return false;
            auto [_, inserted] = obj.emplace(std::move(key), std::move(val));
            if (!inserted) {
                err = "duplicate key in JSON object";
                return false;
            }
            skip_ws();
            if (pos_ >= s_.size()) {
                err = "unterminated JSON object";
                return false;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                out = RevJson(std::move(obj));
                return true;
            }
            if (s_[pos_] != ',') {
                err = "expected ',' or '}' in JSON object";
                return false;
            }
            ++pos_;
        }
    }
};

void serialize_json_str(std::string_view s, forkfs::String& out) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void serialize_json_into(const RevJson& v, forkfs::String& out) {
    if (v.is_null()) {
        out += "null";
    } else if (v.is_bool()) {
        out += v.as_bool() ? "true" : "false";
    } else if (v.is_int()) {
        out += forkfs::to_string(v.as_int());
    } else if (std::holds_alternative<double>(v.data)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.17g", std::get<double>(v.data));
        out += buf;
    } else if (v.is_string()) {
        serialize_json_str(v.as_string(), out);
    } else if (v.is_array()) {
        out.push_back('[');
        bool first = true;
        for (const auto& elem : v.as_array()) {
            if (!first) out.push_back(',');
            first = false;
            serialize_json_into(elem, out);
        }
        out.push_back(']');
    } else if (v.is_object()) {
        out.push_back('{');
        bool first = true;
        for (const auto& [k, val] : v.as_object()) {
            if (!first) out.push_back(',');
            first = false;
            serialize_json_str(k, out);
            out.push_back(':');
            serialize_json_into(val, out);
        }
        out.push_back('}');
    }
}

} // namespace

ObjectId rev_sha256(const unsigned char* data, size_t len) {
    ObjectId out{};
    static constexpr unsigned char kEmpty = 0;
    const unsigned char* ptr = (len == 0) ? &kEmpty : data;
#ifdef __APPLE__
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    size_t off = 0;
    constexpr size_t kChunk = 1U << 30;
    while (off < len) {
        size_t n = std::min(kChunk, len - off);
        CC_SHA256_Update(&ctx, ptr + off, static_cast<CC_LONG>(n));
        off += n;
    }
    CC_SHA256_Final(out.data(), &ctx);
#else
    SHA256(ptr, len, out.data());
#endif
    return out;
}

ObjectId rev_sha256(std::string_view data) {
    return rev_sha256(reinterpret_cast<const unsigned char*>(data.data()), data.size());
}

ObjectId rev_sha256(const Bytes& data) {
    return rev_sha256(data.data(), data.size());
}

ObjectId rev_canonical_object_id(const unsigned char* data, size_t len) {
    constexpr char kDomain[] = "forkfs.object.v0";
    constexpr size_t kTagSize = sizeof(kDomain) - 1;
    constexpr size_t kFrameSize = kTagSize + 12;
    unsigned char hdr[kFrameSize];
    std::memcpy(hdr, kDomain, kTagSize);
    hdr[kTagSize + 0] = 4;
    hdr[kTagSize + 1] = 0;
    hdr[kTagSize + 2] = 0;
    hdr[kTagSize + 3] = 0;
    for (int i = 0; i < 8; ++i) {
        hdr[kTagSize + 4 + i] = static_cast<unsigned char>((static_cast<uint64_t>(len) >> (i * 8)) & 0xff);
    }
    if (len <= 512 - kFrameSize) {
        unsigned char buf[512];
        std::memcpy(buf, hdr, kFrameSize);
        if (len > 0) std::memcpy(buf + kFrameSize, data, len);
        return rev_sha256(buf, kFrameSize + len);
    }
    Bytes large;
    large.reserve(kFrameSize + len);
    large.insert(large.end(), hdr, hdr + kFrameSize);
    if (len > 0) large.insert(large.end(), data, data + len);
    return rev_sha256(large);
}

ObjectId rev_canonical_object_id(std::string_view data) {
    return rev_canonical_object_id(reinterpret_cast<const unsigned char*>(data.data()), data.size());
}

ObjectId rev_canonical_object_id(const Bytes& data) {
    return rev_canonical_object_id(data.data(), data.size());
}

forkfs::String rev_hex_encode(const unsigned char* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    forkfs::String out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[data[i] >> 4];
        out[i * 2 + 1] = kHex[data[i] & 0x0f];
    }
    return out;
}

forkfs::String rev_hex_encode(const ObjectId& id) {
    return rev_hex_encode(id.data(), id.size());
}

forkfs::String rev_hex_encode(const RepoIdBytes& id) {
    return rev_hex_encode(id.data(), id.size());
}

std::optional<ObjectId> rev_hex_decode_32(std::string_view hex) {
    if (hex.size() != 64) return std::nullopt;
    ObjectId out{};
    for (size_t i = 0; i < 32; ++i) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    return out;
}

std::optional<RepoIdBytes> rev_hex_decode_16(std::string_view hex) {
    if (hex.size() != 32) return std::nullopt;
    RepoIdBytes out{};
    for (size_t i = 0; i < 16; ++i) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    return out;
}

forkfs::String rev_random_hex(size_t num_bytes) {
    Bytes buf(num_bytes);
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("failed to open /dev/urandom");
    size_t got = 0;
    while (got < num_bytes) {
        ssize_t r = ::read(fd, buf.data() + got, num_bytes - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            ::close(fd);
            throw std::runtime_error("failed to read /dev/urandom");
        }
        got += static_cast<size_t>(r);
    }
    ::close(fd);
    return rev_hex_encode(buf.data(), buf.size());
}

forkfs::String rev_url_encode(std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    forkfs::String out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

std::optional<forkfs::String> rev_url_decode(std::string_view value) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    forkfs::String out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%') {
            if (i + 2 >= value.size()) return std::nullopt;
            int hi = hex_val(value[i + 1]);
            int lo = hex_val(value[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

std::optional<uint64_t> rev_parse_u64_string(std::string_view text) {
    if (text.empty()) return std::nullopt;
    for (char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    uint64_t v = 0;
    auto r = std::from_chars(text.data(), text.data() + text.size(), v);
    if (r.ec != std::errc{} || r.ptr != text.data() + text.size()) return std::nullopt;
    return v;
}

RevJsonParseResult rev_parse_json_strict(std::string_view text) {
    RevJsonParseResult res;
    JsonParser p(text);
    res.ok = p.parse(res.value, res.error);
    return res;
}

forkfs::String rev_serialize_json(const RevJson& v) {
    forkfs::String out;
    serialize_json_into(v, out);
    return out;
}

std::optional<RevDescriptor> rev_decode_descriptor(const Bytes& raw) {
    if (raw.size() != 80 || std::memcmp(raw.data(), "FFREV001", 8) != 0) {
        return std::nullopt;
    }
    RevDescriptor d;
    std::memcpy(d.manifest_id.data(), raw.data() + 8, 32);
    std::memcpy(d.parent_revision_id.data(), raw.data() + 40, 32);
    d.source_sequence = load_le64(raw.data() + 72);
    return d;
}

ObjectId rev_pack_context_hash(const RepoIdBytes& repo_id,
                               std::string_view scope_kind,
                               std::string_view scope_id) {
    constexpr std::string_view domain = "forkfs.revision-service.pack-ctx.v1";
    Bytes buf;
    buf.reserve(domain.size() + 1 + 16 + scope_kind.size() + 1 + scope_id.size());
    buf.insert(buf.end(), domain.begin(), domain.end());
    buf.push_back(0);
    buf.insert(buf.end(), repo_id.begin(), repo_id.end());
    buf.insert(buf.end(), scope_kind.begin(), scope_kind.end());
    buf.push_back(0);
    buf.insert(buf.end(), scope_id.begin(), scope_id.end());
    return rev_sha256(buf);
}

Bytes rev_encode_pack(const ObjectId& context_hash, const std::vector<RevPackRecord>& records) {
    if (records.empty() || records.size() > kRevMaxPackRecords) {
        throw std::runtime_error("pack record count must be 1..1024");
    }
    std::vector<const RevPackRecord*> sorted;
    sorted.reserve(records.size());
    for (const auto& r : records) sorted.push_back(&r);
    std::sort(sorted.begin(), sorted.end(),
              [](const RevPackRecord* a, const RevPackRecord* b) { return a->object_id < b->object_id; });

    size_t total_payload = 0;
    for (size_t i = 0; i < sorted.size(); ++i) {
        if (i > 0 && sorted[i - 1]->object_id == sorted[i]->object_id) {
            throw std::runtime_error("duplicate object_id in pack");
        }
        if (sorted[i]->payload.size() > kRevMaxObjectBytes) {
            throw std::runtime_error("pack object exceeds 256 KiB");
        }
        total_payload += sorted[i]->payload.size();
        if (total_payload > kRevMaxPackPayloadBytes) {
            throw std::runtime_error("pack payload exceeds 16 MiB");
        }
    }

    Bytes out;
    out.reserve(48 + sorted.size() * 36 + total_payload + 32);
    out.insert(out.end(), {'F', 'F', 'P', 'K', '0', '0', '0', '1'});
    out.insert(out.end(), context_hash.begin(), context_hash.end());
    size_t hdr_at = out.size();
    out.resize(hdr_at + 8);
    store_le32(out.data() + hdr_at, static_cast<uint32_t>(sorted.size()));
    store_le32(out.data() + hdr_at + 4, 0);

    for (const RevPackRecord* rec : sorted) {
        out.insert(out.end(), rec->object_id.begin(), rec->object_id.end());
        size_t len_at = out.size();
        out.resize(len_at + 4);
        store_le32(out.data() + len_at, static_cast<uint32_t>(rec->payload.size()));
        out.insert(out.end(), rec->payload.begin(), rec->payload.end());
    }

    ObjectId digest = pack_digest_bytes(out.data(), out.size());
    out.insert(out.end(), digest.begin(), digest.end());
    return out;
}

RevPackDecodeResult rev_decode_and_verify_pack(const Bytes& raw,
                                               const ObjectId& expected_context_hash,
                                               size_t max_object_bytes,
                                               size_t max_records,
                                               size_t max_payload_bytes) {
    RevPackDecodeResult res;
    if (raw.size() < 48 + 32) {
        res.error = "pack truncated below minimum header+trailer size";
        return res;
    }
    if (std::memcmp(raw.data(), "FFPK0001", 8) != 0) {
        res.error = "invalid FFPK0001 magic";
        return res;
    }
    ObjectId expected_digest = pack_digest_bytes(raw.data(), raw.size() - 32);
    if (std::memcmp(expected_digest.data(), raw.data() + raw.size() - 32, 32) != 0) {
        res.error = "pack trailing digest mismatch";
        return res;
    }
    if (std::memcmp(raw.data() + 8, expected_context_hash.data(), 32) != 0) {
        res.error = "pack context_hash mismatch";
        return res;
    }
    uint32_t rec_count = load_le32(raw.data() + 40);
    uint32_t flags = load_le32(raw.data() + 44);
    if (flags != 0) {
        res.error = "unsupported FFPK0001 flags";
        return res;
    }
    if (rec_count == 0 || rec_count > max_records) {
        res.error = "pack record_count out of bounds";
        return res;
    }

    size_t pos = 48;
    size_t end_body = raw.size() - 32;
    res.records.reserve(rec_count);
    ObjectId prev_id{};
    uint64_t total_payload = 0;

    for (uint32_t i = 0; i < rec_count; ++i) {
        if (pos + 36 > end_body) {
            res.error = "truncated pack record header";
            return res;
        }
        ObjectId oid{};
        std::memcpy(oid.data(), raw.data() + pos, 32);
        uint32_t plen = load_le32(raw.data() + pos + 32);
        pos += 36;

        if (i > 0 && !(prev_id < oid)) {
            res.error = "pack object_ids not strictly ascending and distinct";
            return res;
        }
        prev_id = oid;
        if (plen > max_object_bytes) {
            res.error = "pack record exceeds max object size";
            return res;
        }
        total_payload += plen;
        if (total_payload > max_payload_bytes) {
            res.error = "pack payload exceeds max payload limit";
            return res;
        }
        if (pos + plen > end_body) {
            res.error = "truncated pack record payload";
            return res;
        }
        Bytes payload(raw.begin() + static_cast<std::ptrdiff_t>(pos),
                      raw.begin() + static_cast<std::ptrdiff_t>(pos + plen));
        pos += plen;

        if (rev_canonical_object_id(payload) != oid) {
            res.error = "pack object hash mismatch for " + rev_hex_encode(oid);
            return res;
        }
        res.records.push_back({oid, std::move(payload)});
    }
    if (pos != end_body) {
        res.error = "trailing bytes inside FFPK0001 body";
        return res;
    }
    res.total_payload_bytes = total_payload;
    res.ok = true;
    return res;
}

ObjectId rev_inventory_node_hash(const Bytes& node_bytes) {
    constexpr std::string_view domain = "forkfs.revision-service.inventory.v1";
    Bytes buf;
    buf.reserve(domain.size() + 1 + node_bytes.size());
    buf.insert(buf.end(), domain.begin(), domain.end());
    buf.push_back(0);
    buf.insert(buf.end(), node_bytes.begin(), node_bytes.end());
    return rev_sha256(buf);
}

RevBuiltInventoryTree rev_build_inventory_tree(const std::vector<RevInventoryEntry>& sorted_entries,
                                               size_t leaf_limit) {
    if (leaf_limit == 0 || leaf_limit > kRevMaxInventoryLeafEntries) {
        throw std::invalid_argument("invalid FFIN0001 leaf limit");
    }
    for (size_t i = 1; i < sorted_entries.size(); ++i) {
        if (!(sorted_entries[i - 1].object_id < sorted_entries[i].object_id)) {
            throw std::invalid_argument("inventory entries must be strictly ascending and distinct");
        }
    }
    auto append_le64 = [](Bytes& out, uint64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<unsigned char>((v >> (i * 8)) & 0xff));
    };
    auto append_le32 = [](Bytes& out, uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<unsigned char>((v >> (i * 8)) & 0xff));
    };
    static constexpr char kHex[] = "0123456789abcdef";

    RevBuiltInventoryTree built;
    std::function<ObjectId(const forkfs::String&, size_t, size_t)> build_node =
        [&](const forkfs::String& prefix, size_t lo, size_t hi) -> ObjectId {
        size_t count = hi - lo;
        uint64_t total_bytes = 0;
        for (size_t i = lo; i < hi; ++i) {
            if (total_bytes > std::numeric_limits<uint64_t>::max() - sorted_entries[i].payload_len) {
                throw std::overflow_error("inventory payload_bytes overflow");
            }
            total_bytes += sorted_entries[i].payload_len;
        }
        Bytes raw;
        raw.insert(raw.end(), {'F', 'F', 'I', 'N', '0', '0', '0', '1'});
        if (count <= leaf_limit || prefix.size() == 64) {
            raw.push_back(0); // leaf
            raw.push_back(static_cast<unsigned char>(prefix.size()));
            raw.insert(raw.end(), prefix.begin(), prefix.end());
            append_le64(raw, static_cast<uint64_t>(count));
            append_le64(raw, total_bytes);
            append_le32(raw, static_cast<uint32_t>(count));
            for (size_t i = lo; i < hi; ++i) {
                raw.insert(raw.end(), sorted_entries[i].object_id.begin(), sorted_entries[i].object_id.end());
                append_le32(raw, sorted_entries[i].payload_len);
            }
        } else {
            size_t depth = prefix.size();
            uint16_t bitmap = 0;
            std::vector<ObjectId> child_hashes;
            size_t cur = lo;
            for (int nib = 0; nib < 16 && cur < hi; ++nib) {
                size_t bucket_start = cur;
                while (cur < hi) {
                    unsigned char byte = sorted_entries[cur].object_id[depth / 2];
                    int actual = (depth % 2 == 0) ? (byte >> 4) : (byte & 0x0f);
                    if (actual != nib) break;
                    ++cur;
                }
                if (cur > bucket_start) {
                    bitmap |= static_cast<uint16_t>(1U << nib);
                    forkfs::String child_prefix = prefix;
                    child_prefix.push_back(kHex[nib]);
                    child_hashes.push_back(build_node(child_prefix, bucket_start, cur));
                }
            }
            raw.push_back(1); // branch
            raw.push_back(static_cast<unsigned char>(prefix.size()));
            raw.insert(raw.end(), prefix.begin(), prefix.end());
            append_le64(raw, static_cast<uint64_t>(count));
            append_le64(raw, total_bytes);
            raw.push_back(static_cast<unsigned char>(bitmap & 0xff));
            raw.push_back(static_cast<unsigned char>((bitmap >> 8) & 0xff));
            for (const auto& ch : child_hashes) {
                raw.insert(raw.end(), ch.begin(), ch.end());
            }
        }
        ObjectId h = rev_inventory_node_hash(raw);
        built.nodes.emplace(h, std::move(raw));
        return h;
    };

    built.root_hash = build_node("", 0, sorted_entries.size());
    return built;
}

RevInventoryVerifyResult rev_decode_and_verify_inventory_node(const Bytes& raw,
                                                              const ObjectId& expected_hash) {
    RevInventoryVerifyResult res;
    if (rev_inventory_node_hash(raw) != expected_hash) {
        res.error = "inventory node hash mismatch";
        return res;
    }
    if (raw.size() < 26 || std::memcmp(raw.data(), "FFIN0001", 8) != 0) {
        res.error = "invalid inventory node magic or header";
        return res;
    }
    uint8_t kind = raw[8];
    uint8_t plen = raw[9];
    if ((kind != 0 && kind != 1) || plen > 64 || (kind == 1 && plen >= 64) ||
        raw.size() < static_cast<size_t>(10 + plen + 16)) {
        res.error = "invalid inventory kind or prefix length";
        return res;
    }
    forkfs::String prefix(reinterpret_cast<const char*>(raw.data() + 10), plen);
    for (char c : prefix) {
        if (hex_nibble(c) < 0) {
            res.error = "invalid hex character in inventory prefix";
            return res;
        }
    }
    size_t pos = 10 + plen;
    uint64_t sub_count = load_le64(raw.data() + pos);
    uint64_t sub_bytes = load_le64(raw.data() + pos + 8);
    pos += 16;

    res.node.is_branch = (kind == 1);
    res.node.prefix_nibbles = plen;
    res.node.prefix = prefix;
    res.node.subtree_object_count = sub_count;
    res.node.subtree_payload_bytes = sub_bytes;

    if (kind == 0) {
        if (pos + 4 > raw.size()) {
            res.error = "truncated leaf entry_count";
            return res;
        }
        uint32_t ecount = load_le32(raw.data() + pos);
        pos += 4;
        if (ecount != sub_count || ecount > kRevMaxInventoryLeafEntries) {
            res.error = "invalid leaf entry_count";
            return res;
        }
        if (ecount == 0 && plen != 0) {
            res.error = "non-root empty leaf";
            return res;
        }
        if (pos + static_cast<size_t>(ecount) * 36 != raw.size()) {
            res.error = "leaf byte length mismatch";
            return res;
        }
        uint64_t sum_bytes = 0;
        ObjectId prev{};
        res.node.entries.reserve(ecount);
        for (uint32_t i = 0; i < ecount; ++i) {
            ObjectId oid{};
            std::memcpy(oid.data(), raw.data() + pos, 32);
            uint32_t len = load_le32(raw.data() + pos + 32);
            pos += 36;
            if (len > kRevMaxObjectBytes) {
                res.error = "inventory leaf entry exceeds max object size";
                return res;
            }
            if (i > 0 && !(prev < oid)) {
                res.error = "inventory leaf entries not strictly sorted";
                return res;
            }
            prev = oid;
            forkfs::String ohex = rev_hex_encode(oid);
            if (ohex.compare(0, prefix.size(), prefix) != 0) {
                res.error = "inventory leaf entry outside node prefix";
                return res;
            }
            sum_bytes += len;
            res.node.entries.push_back({oid, len});
        }
        if (sum_bytes != sub_bytes) {
            res.error = "inventory leaf payload_bytes sum mismatch";
            return res;
        }
    } else {
        if (sub_count == 0) {
            res.error = "inventory branch node has zero subtree_object_count";
            return res;
        }
        if (pos + 2 > raw.size()) {
            res.error = "truncated branch bitmap";
            return res;
        }
        uint16_t bitmap = load_le16(raw.data() + pos);
        pos += 2;
        size_t nchildren = 0;
        for (int b = 0; b < 16; ++b) {
            if (bitmap & (1U << b)) ++nchildren;
        }
        if (nchildren == 0 || pos + nchildren * 32 != raw.size()) {
            res.error = "branch child hash length mismatch";
            return res;
        }
        res.node.child_bitmap = bitmap;
        res.node.child_hashes.reserve(nchildren);
        for (size_t i = 0; i < nchildren; ++i) {
            ObjectId ch{};
            std::memcpy(ch.data(), raw.data() + pos, 32);
            pos += 32;
            res.node.child_hashes.push_back(ch);
        }
    }

    res.ok = true;
    return res;
}

} // namespace forkfs
