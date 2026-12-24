#pragma once
#include "revsvc/auth.h"
#include "revsvc/store.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include "forkfs_string.h"
#include <thread>
#include <vector>

namespace forkfs::revsvc {

struct ServerConfig {
    forkfs::String bind_host = "127.0.0.1";
    uint16_t bind_port = 0;
    size_t worker_threads = 8;
    int io_timeout_ms = 30000;
};

class RevSvcServer {
public:
    RevSvcServer(ServerConfig cfg, RevSvcStore& store, const AuthManager& auth, AuditLogger& audit);
    ~RevSvcServer();

    RevSvcServer(const RevSvcServer&) = delete;
    RevSvcServer& operator=(const RevSvcServer&) = delete;

    // Binds socket and starts accept + worker threads.
    void start();
    // Stops accepting new connections and joins all threads cleanly.
    void stop();

    uint16_t bound_port() const { return bound_port_; }
    forkfs::String listen_url() const;

private:
    ServerConfig cfg_;
    RevSvcStore& store_;
    const AuthManager& auth_;
    AuditLogger& audit_;

    int listen_fd_ = -1;
    uint16_t bound_port_ = 0;
    std::atomic<bool> running_{false};

    std::mutex queue_mu_;
    std::condition_variable queue_cv_;
    std::deque<int> conn_queue_;
    std::thread accept_thread_;
    std::vector<std::thread> workers_;

    void accept_loop();
    void worker_loop();
    void handle_connection(int fd);
};

} // namespace forkfs::revsvc
