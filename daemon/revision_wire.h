#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include "forkfs_string.h"
#include <string_view>
#include <variant>
#include <vector>

namespace forkfs {

using ObjectId = std::array<unsigned char, 32>;
using RepoIdBytes = std::array<unsigned char, 16>;
using Bytes = std::vector<unsigned char>;

// Wire & protocol limits aligned with docs/REVISION_SERVICE_API.md.
inline constexpr size_t kRevMaxObjectBytes = 256 * 1024;           // 256 KiB
inline constexpr size_t kRevMaxPackRecords = 1024;
inline constexpr size_t kRevMaxPackPayloadBytes = 16 * 1024 * 1024; // 16 MiB
inline constexpr size_t kRevMaxMissingQueryIds = 4096;
inline constexpr size_t kRevMaxInventoryLeafEntries = 1024;
inline constexpr size_t kRevMaxTreeDepth = 256;

// --- Crypto & encoding helpers ---
ObjectId rev_sha256(const unsigned char* data, size_t len);
ObjectId rev_sha256(std::string_view data);
ObjectId rev_sha256(const Bytes& data);
ObjectId rev_canonical_object_id(const unsigned char* data, size_t len);
ObjectId rev_canonical_object_id(std::string_view data);
ObjectId rev_canonical_object_id(const Bytes& data);

forkfs::String rev_hex_encode(const unsigned char* data, size_t len);
forkfs::String rev_hex_encode(const ObjectId& id);
forkfs::String rev_hex_encode(const RepoIdBytes& id);
std::optional<ObjectId> rev_hex_decode_32(std::string_view hex);
std::optional<RepoIdBytes> rev_hex_decode_16(std::string_view hex);
forkfs::String rev_random_hex(size_t num_bytes);
forkfs::String rev_url_encode(std::string_view value);
std::optional<forkfs::String> rev_url_decode(std::string_view value);
std::optional<uint64_t> rev_parse_u64_string(std::string_view text);

// --- Strict JSON DOM (zero third-party dependencies) ---
struct RevJson {
    using Null = std::nullptr_t;
    using Array = std::vector<RevJson>;
    using Object = std::map<forkfs::String, RevJson>;
    using Storage = std::variant<Null, bool, int64_t, double, forkfs::String, Array, Object>;

    Storage data = nullptr;

    RevJson() = default;
    RevJson(std::nullptr_t) : data(nullptr) {}
    RevJson(bool v) : data(v) {}
    RevJson(int64_t v) : data(v) {}
    RevJson(int v) : data(static_cast<int64_t>(v)) {}
    RevJson(double v) : data(v) {}
    RevJson(forkfs::String v) : data(std::move(v)) {}
    RevJson(const char* v) : data(forkfs::String(v)) {}
    RevJson(Array v) : data(std::move(v)) {}
    RevJson(Object v) : data(std::move(v)) {}

    bool is_null() const { return std::holds_alternative<Null>(data); }
    bool is_bool() const { return std::holds_alternative<bool>(data); }
    bool is_int() const { return std::holds_alternative<int64_t>(data); }
    bool is_string() const { return std::holds_alternative<forkfs::String>(data); }
    bool is_array() const { return std::holds_alternative<Array>(data); }
    bool is_object() const { return std::holds_alternative<Object>(data); }

    bool as_bool() const { return std::get<bool>(data); }
    int64_t as_int() const { return std::get<int64_t>(data); }
    const forkfs::String& as_string() const { return std::get<forkfs::String>(data); }
    const Array& as_array() const { return std::get<Array>(data); }
    const Object& as_object() const { return std::get<Object>(data); }
};

struct RevJsonParseResult {
    bool ok = false;
    RevJson value;
    forkfs::String error;
};

RevJsonParseResult rev_parse_json_strict(std::string_view text);
forkfs::String rev_serialize_json(const RevJson& v);

// --- Revision Descriptor (FFREV001) ---
struct RevDescriptor {
    ObjectId manifest_id{};
    ObjectId parent_revision_id{};
    uint64_t source_sequence = 0;
};

std::optional<RevDescriptor> rev_decode_descriptor(const Bytes& raw);

// --- FFPK0001 binary pack ---
struct RevPackRecord {
    ObjectId object_id{};
    Bytes payload;
};

struct RevPackDecodeResult {
    bool ok = false;
    forkfs::String error;
    std::vector<RevPackRecord> records;
    uint64_t total_payload_bytes = 0;
};

ObjectId rev_pack_context_hash(const RepoIdBytes& repo_id,
                               std::string_view scope_kind,
                               std::string_view scope_id);
Bytes rev_encode_pack(const ObjectId& context_hash, const std::vector<RevPackRecord>& records);
RevPackDecodeResult rev_decode_and_verify_pack(const Bytes& raw,
                                               const ObjectId& expected_context_hash,
                                               size_t max_object_bytes = kRevMaxObjectBytes,
                                               size_t max_records = kRevMaxPackRecords,
                                               size_t max_payload_bytes = kRevMaxPackPayloadBytes);

// --- FFIN0001 Merkle inventory ---
struct RevInventoryEntry {
    ObjectId object_id{};
    uint32_t payload_len = 0;
};

struct RevDecodedInventoryNode {
    bool is_branch = false;
    uint8_t prefix_nibbles = 0;
    forkfs::String prefix;
    uint64_t subtree_object_count = 0;
    uint64_t subtree_payload_bytes = 0;
    std::vector<RevInventoryEntry> entries;
    uint16_t child_bitmap = 0;
    std::vector<ObjectId> child_hashes;
};

struct RevInventoryVerifyResult {
    bool ok = false;
    forkfs::String error;
    RevDecodedInventoryNode node;
};

struct RevBuiltInventoryTree {
    ObjectId root_hash{};
    std::map<ObjectId, Bytes> nodes;
};

ObjectId rev_inventory_node_hash(const Bytes& node_bytes);
RevBuiltInventoryTree rev_build_inventory_tree(const std::vector<RevInventoryEntry>& sorted_entries,
                                               size_t leaf_limit = kRevMaxInventoryLeafEntries);
RevInventoryVerifyResult rev_decode_and_verify_inventory_node(const Bytes& raw,
                                                              const ObjectId& expected_hash);

} // namespace forkfs
