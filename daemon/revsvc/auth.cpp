#include "revsvc/auth.h"
#include "revision_wire.h"

#include <cstdio>
#include <ctime>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace forkfs::revsvc {
namespace {

bool constant_time_eq(std::string_view a, std::string_view b) {
    size_t max_len = std::max(a.size(), b.size());
    unsigned char diff = static_cast<unsigned char>(a.size() != b.size());
    for (size_t i = 0; i < max_len; ++i) {
        unsigned char ca = (i < a.size()) ? static_cast<unsigned char>(a[i]) : 0;
        unsigned char cb = (i < b.size()) ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<unsigned char>(ca ^ cb);
    }
    return diff == 0;
}

Role parse_role(std::string_view r) {
    if (r == "reader") return Role::Reader;
    if (r == "publisher") return Role::Publisher;
    if (r == "maintainer") return Role::Maintainer;
    if (r == "admin") return Role::Admin;
    throw std::invalid_argument(("unknown role: " + forkfs::String(r)).c_str());
}

forkfs::String utc_now_rfc3339() {
    std::time_t now = std::time(nullptr);
    struct tm tm_utc{};
    gmtime_r(&now, &tm_utc);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return forkfs::String(buf);
}

} // namespace

std::vector<forkfs::String> Principal::role_names() const {
    std::vector<forkfs::String> out;
    if (has_role(Role::Reader)) out.emplace_back("reader");
    if (has_role(Role::Publisher)) out.emplace_back("publisher");
    if (has_role(Role::Maintainer)) out.emplace_back("maintainer");
    if (has_role(Role::Admin)) out.emplace_back("admin");
    return out;
}

void AuthManager::add_token(forkfs::String principal_id, std::set<Role> roles, forkfs::String secret) {
    if (principal_id.empty() || roles.empty() || secret.empty()) {
        throw std::invalid_argument("token entry requires non-empty principal, roles, and secret");
    }
    entries_.push_back(TokenEntry{Principal{std::move(principal_id), std::move(roles)}, std::move(secret)});
}

void AuthManager::add_token_spec(std::string_view spec) {
    size_t c1 = spec.find(':');
    if (c1 == std::string_view::npos) {
        throw std::invalid_argument("invalid token spec (expected principal:role1,role2:secret)");
    }
    size_t c2 = spec.find(':', c1 + 1);
    if (c2 == std::string_view::npos) {
        throw std::invalid_argument("invalid token spec (expected principal:role1,role2:secret)");
    }
    forkfs::String principal(spec.substr(0, c1));
    std::string_view roles_sv = spec.substr(c1 + 1, c2 - c1 - 1);
    forkfs::String secret(spec.substr(c2 + 1));

    std::set<Role> roles;
    size_t start = 0;
    while (start <= roles_sv.size()) {
        size_t comma = roles_sv.find(',', start);
        if (comma == std::string_view::npos) comma = roles_sv.size();
        std::string_view part = roles_sv.substr(start, comma - start);
        if (!part.empty()) roles.insert(parse_role(part));
        if (comma == roles_sv.size()) break;
        start = comma + 1;
    }
    add_token(std::move(principal), std::move(roles), std::move(secret));
}

void AuthManager::load_tokens_file(const forkfs::String& path) {
    std::ifstream in(path.c_str());
    if (!in) throw std::runtime_error(("cannot open tokens file: " + path).c_str());
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        size_t pos = 0;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        if (pos == line.size() || line[pos] == '#') continue;
        add_token_spec(std::string_view(line).substr(pos));
    }
}

std::optional<Principal> AuthManager::authenticate_bearer(std::string_view auth_header) const {
    if (allow_anonymous_admin_ && auth_header.empty() && entries_.empty()) {
        return Principal{"anonymous-admin", {Role::Reader, Role::Publisher, Role::Maintainer, Role::Admin}};
    }
    constexpr std::string_view kPrefix = "Bearer ";
    if (auth_header.size() <= kPrefix.size() || auth_header.substr(0, kPrefix.size()) != kPrefix) {
        return std::nullopt;
    }
    std::string_view tok = auth_header.substr(kPrefix.size());
    std::optional<Principal> matched;
    for (const auto& e : entries_) {
        if (constant_time_eq(tok, e.secret)) {
            matched = e.principal;
        }
    }
    return matched;
}

AuditLogger::AuditLogger(const forkfs::String& path) {
    if (!path.empty()) {
        file_.open(path.c_str(), std::ios::out | std::ios::app);
        if (!file_) throw std::runtime_error(("cannot open audit log file: " + path).c_str());
        enabled_ = true;
    }
}

void AuditLogger::log(std::string_view request_id,
                      std::string_view principal_id,
                      std::string_view repo_id,
                      std::string_view action,
                      std::string_view target,
                      int http_status,
                      std::string_view result_code) {
    if (!enabled_) return;
    RevJson::Object rec;
    rec["timestamp"] = utc_now_rfc3339();
    rec["request_id"] = forkfs::String(request_id);
    rec["principal_id"] = forkfs::String(principal_id);
    rec["repository_id"] = forkfs::String(repo_id);
    rec["action"] = forkfs::String(action);
    rec["target_ref_or_revision"] = forkfs::String(target);
    rec["http_status"] = static_cast<int64_t>(http_status);
    rec["result_code"] = forkfs::String(result_code);
    forkfs::String line = rev_serialize_json(RevJson(std::move(rec))) + "\n";

    std::lock_guard lock(mu_);
    file_.write(line.data(), static_cast<std::streamsize>(line.size()));
    file_.flush();
}

} // namespace forkfs::revsvc
