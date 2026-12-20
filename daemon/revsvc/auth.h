#pragma once
#include <cstdint>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace forkfs::revsvc {

enum class Role {
    Reader,
    Publisher,
    Maintainer,
    Admin,
};

struct Principal {
    std::string id;
    std::set<Role> roles;

    bool has_role(Role r) const { return roles.contains(r); }
    bool can_read() const {
        return has_role(Role::Reader) || has_role(Role::Publisher) ||
               has_role(Role::Maintainer) || has_role(Role::Admin);
    }
    bool can_publish() const {
        return has_role(Role::Publisher) || has_role(Role::Maintainer) || has_role(Role::Admin);
    }
    bool can_maintain() const {
        return has_role(Role::Maintainer) || has_role(Role::Admin);
    }
    bool is_admin() const { return has_role(Role::Admin); }

    std::vector<std::string> role_names() const;
};

class AuthManager {
public:
    void add_token(std::string principal_id, std::set<Role> roles, std::string secret);
    // Parses "principal:role1,role2:secret"
    void add_token_spec(std::string_view spec);
    // Reads lines of "principal:role1,role2:secret" (# comments and blank lines ignored)
    void load_tokens_file(const std::string& path);

    void set_allow_anonymous_admin(bool allow) { allow_anonymous_admin_ = allow; }
    bool has_tokens() const { return !entries_.empty(); }

    // Constant-time bearer token lookup. Returns nullopt on missing/invalid token.
    std::optional<Principal> authenticate_bearer(std::string_view auth_header) const;

private:
    struct TokenEntry {
        Principal principal;
        std::string secret;
    };
    std::vector<TokenEntry> entries_;
    bool allow_anonymous_admin_ = false;
};

class AuditLogger {
public:
    explicit AuditLogger(const std::string& path = {});

    // Logs structured JSON audit record (never logs bearer tokens or payload bytes).
    void log(std::string_view request_id,
             std::string_view principal_id,
             std::string_view repo_id,
             std::string_view action,
             std::string_view target,
             int http_status,
             std::string_view result_code);

private:
    std::mutex mu_;
    std::ofstream file_;
    bool enabled_ = false;
};

} // namespace forkfs::revsvc
