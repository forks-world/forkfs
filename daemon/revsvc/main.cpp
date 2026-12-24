#include "revsvc/auth.h"
#include "revsvc/server.h"
#include "revsvc/store.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_stop{false};

void handle_signal(int) {
    g_stop.store(true);
}

void print_usage() {
    std::cout << "Usage: forkfs-revsvc --data-dir DIR [OPTIONS]\n"
              << "Options:\n"
              << "  --data-dir DIR                 Durable local-disk repository storage directory (required)\n"
              << "  --listen HOST:PORT             Bind address (default 127.0.0.1:8080; port 0 for ephemeral)\n"
              << "  --token PRINCIPAL:ROLES:SECRET Add bearer token (roles: reader,publisher,maintainer,admin; repeatable)\n"
              << "  --tokens-file PATH             Load tokens from file (one PRINCIPAL:ROLES:SECRET per line)\n"
              << "  --allow-anonymous-admin        Allow unauthenticated admin access ONLY when no tokens are configured\n"
              << "  --read-only                    Serve in read-only mode (reject uploads, refs:cas, pins)\n"
              << "  --audit-log PATH               Write structured JSON audit log entries to file\n"
              << "  --workers N                    HTTP worker threads (default 8)\n"
              << "  --ready-file PATH              Atomically write bound http://HOST:PORT when listening\n"
              << "  --help                         Show this help\n";
}

bool parse_host_port(const forkfs::String& spec, forkfs::String& host, uint16_t& port) {
    if (spec.empty()) return false;
    size_t colon = forkfs::String::npos;
    if (spec.front() == '[') {
        size_t close = spec.find(']');
        if (close == forkfs::String::npos || close + 1 >= spec.size() || spec[close + 1] != ':') return false;
        host = spec.substr(1, close - 1);
        colon = close + 1;
    } else {
        colon = spec.rfind(':');
        if (colon == forkfs::String::npos) return false;
        host = spec.substr(0, colon);
    }
    forkfs::String pstr = spec.substr(colon + 1);
    auto p = forkfs::rev_parse_u64_string(pstr);
    if (!p || *p > 65535) return false;
    port = static_cast<uint16_t>(*p);
    return !host.empty();
}

} // namespace

int main(int argc, char** argv) {
    try {
        forkfs::revsvc::StoreConfig store_cfg;
        forkfs::revsvc::ServerConfig srv_cfg;
        srv_cfg.bind_host = "127.0.0.1";
        srv_cfg.bind_port = 8080;
        forkfs::revsvc::AuthManager auth;
        forkfs::String audit_log_path;
        forkfs::String ready_file;
        bool allow_anon = false;

        for (int i = 1; i < argc; ++i) {
            forkfs::String arg = argv[i];
            auto need_val = [&](const char* flag) -> forkfs::String {
                if (i + 1 >= argc) throw std::invalid_argument((forkfs::String(flag) + " requires a value").c_str());
                return argv[++i];
            };
            if (arg == "--help" || arg == "-h") {
                print_usage();
                return 0;
            } else if (arg == "--data-dir") {
                store_cfg.data_dir = std::string_view(need_val("--data-dir"));
            } else if (arg == "--listen") {
                forkfs::String spec = need_val("--listen");
                if (!parse_host_port(spec, srv_cfg.bind_host, srv_cfg.bind_port)) {
                    throw std::invalid_argument(("invalid --listen address: " + spec).c_str());
                }
            } else if (arg == "--token") {
                auth.add_token_spec(need_val("--token"));
            } else if (arg == "--tokens-file") {
                auth.load_tokens_file(need_val("--tokens-file"));
            } else if (arg == "--allow-anonymous-admin") {
                allow_anon = true;
            } else if (arg == "--read-only") {
                store_cfg.read_only = true;
            } else if (arg == "--audit-log") {
                audit_log_path = need_val("--audit-log");
            } else if (arg == "--workers") {
                auto n = forkfs::rev_parse_u64_string(need_val("--workers"));
                if (!n || *n == 0 || *n > 256) throw std::invalid_argument("--workers must be 1..256");
                srv_cfg.worker_threads = static_cast<size_t>(*n);
            } else if (arg == "--ready-file") {
                ready_file = need_val("--ready-file");
            } else {
                throw std::invalid_argument(("unknown argument: " + arg).c_str());
            }
        }

        if (store_cfg.data_dir.empty()) {
            throw std::invalid_argument("--data-dir is required");
        }
        if (!auth.has_tokens() && !allow_anon) {
            throw std::invalid_argument(
                "at least one --token/--tokens-file is required (or pass --allow-anonymous-admin for local dev)");
        }
        auth.set_allow_anonymous_admin(allow_anon);

        std::signal(SIGPIPE, SIG_IGN);
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);

        forkfs::revsvc::RevSvcStore store(std::move(store_cfg));
        forkfs::revsvc::AuditLogger audit(audit_log_path);
        forkfs::revsvc::RevSvcServer server(std::move(srv_cfg), store, auth, audit);
        server.start();

        forkfs::String url = server.listen_url();
        if (!ready_file.empty()) {
            std::filesystem::path rp{std::string_view(ready_file)};
            std::filesystem::path tmp = rp;
            tmp += ".tmp";
            {
                std::ofstream out(tmp, std::ios::out | std::ios::trunc);
                out << url << "\n";
                out.flush();
            }
            std::filesystem::rename(tmp, rp);
        }
        std::cout << "forkfs-revsvc listening on " << url << std::endl;

        while (!g_stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        server.stop();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "forkfs-revsvc error: " << e.what() << "\n";
        return 1;
    }
}
