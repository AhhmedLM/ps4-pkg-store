#pragma once

#include "config.hpp"
#include "downloader.hpp"
#include "thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

struct LanPeer {
    std::string ip;
    int port = 8080;
    int stream_port = 8081;
    std::string name;
    int shared_count = 0;
    int active_tasks = 0;
    std::string free_space;
    int64_t last_seen_epoch = 0;
    bool manual = false;
};

struct LanLibraryItem {
    std::string id;
    std::string title;
    std::string title_id;
    std::string content_id;
    std::string pkg_type = "PS4GD"; // PS4GD / PS4DP / PS4AC / URL
    std::string pkg_url;            // http://<host-ip>:<port>/local-pkg/<id>.pkg or original URL
    std::string local_path;         // non-empty if backed by local .pkg on disk
    uint64_t size_bytes = 0;
    bool is_local_file = true;
};

// Manages PS4-to-PS4 LAN discovery (UDP beacon), local PKG library HTTP sharing,
// peer library browsing, and multi-console broadcast push.
class LanShareManager {
public:
    LanShareManager(AppConfig& cfg, DownloadManager& dl);
    ~LanShareManager();

    void start(int discovery_port = 8082);
    void stop();

    // Scans local PS4 PKG folders (/data/ps4_pkg_store/pkgs, /data/pkg, /mnt/usb0, /user/app/*/app.pkg)
    // and registers them on StreamProxy for high-speed HTTP Range transfer.
    void scan_local_pkgs();
    void add_extra_scan_dir(const std::string& dir);

    std::vector<LanLibraryItem> local_library_snapshot() const;
    std::vector<LanPeer> peers_snapshot() const;

    // Sends an immediate UDP broadcast probe to discover other PS4s on the LAN.
    void send_discovery_probe();

    // Manually adds/probes a peer PS4 by IP:port (useful if router blocks UDP broadcast).
    bool add_manual_peer(const std::string& ip, int port = 8080, std::string* out_error = nullptr);
    void remove_peer(const std::string& ip);

    // Fetches the shared PKG library from another PS4 on the LAN (/api/lan-library).
    std::vector<LanLibraryItem> fetch_peer_library(const std::string& peer_ip, int peer_port, std::string* out_error = nullptr) const;

    // Sends a PKG URL (or local PKG) to a specific peer PS4 (/api/enqueue).
    bool push_to_peer(
        const std::string& peer_ip,
        int peer_port,
        const std::string& title,
        const std::string& pkg_url,
        const std::string& title_id = "",
        uint64_t expected_size = 0,
        const std::map<std::string, std::string>& headers = {},
        std::string* out_error = nullptr
    ) const;

    // Broadcasts a PKG URL to ALL discovered/pinned peer PS4s on the LAN.
    // Returns number of peers that accepted the task.
    int push_to_all_peers(
        const std::string& title,
        const std::string& pkg_url,
        const std::string& title_id = "",
        uint64_t expected_size = 0,
        const std::map<std::string, std::string>& headers = {},
        int* out_total_peers = nullptr
    ) const;

private:
    void discovery_loop();
    void broadcast_beacon_locked(int udp_fd, bool is_probe);
    void upsert_peer_from_json(const std::string& json_str, const std::string& sender_ip);

    AppConfig& cfg_;
    DownloadManager& dl_;

    int discovery_port_ = 8082;
    int udp_fd_ = -1;
    std::atomic<bool> running_{false};
    thread_util::JoinableThread disc_thread_;

    mutable std::mutex mtx_;
    std::mutex scan_mtx_;
    std::vector<std::string> extra_scan_dirs_;
    std::vector<LanLibraryItem> local_items_;
    std::vector<LanPeer> peers_;
};
