#pragma once

#include "catalog.hpp"
#include "config.hpp"
#include "downloader.hpp"
#include "lan_share.hpp"
#include "thread_util.hpp"

#include <atomic>
#include <string>

class WebBridgeServer {
public:
    WebBridgeServer(AppConfig& cfg, DownloadManager& dl, CatalogManager& catalog, LanShareManager& lan);
    ~WebBridgeServer();

    bool start(int port);
    void stop();

    bool is_running() const { return running_.load(); }
    int port() const { return port_; }
    std::string url() const;
    int requests_served() const { return requests_served_.load(); }

private:
    void accept_loop();
    void handle_client(int client_fd);
    std::string build_dashboard_html() const;
    std::string build_status_json() const;
    std::string build_lan_library_json() const;
    std::string build_peers_json() const;

    AppConfig& cfg_;
    DownloadManager& dl_;
    CatalogManager& catalog_;
    LanShareManager& lan_;

    int listen_fd_ = -1;
    int port_ = 8080;
    std::atomic<bool> running_{false};
    std::atomic<int> requests_served_{0};
    thread_util::JoinableThread server_thread_;
};
