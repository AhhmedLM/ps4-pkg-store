#pragma once

#include "thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace archive_stream {
class ArchiveRollingSession;
}

struct StreamStats {
    uint64_t bytes_streamed = 0;
    double speed_bps = 0.0;
    int active_connections = 0;
};

struct StreamEntry {
    std::string id;
    std::string upstream_url;
    std::string local_file_path;
    std::string filename;
    uint64_t package_size = 0;
    std::map<std::string, std::string> custom_headers;
    std::string manifest_json;
    bool via_proxy = true;
    bool is_archive = false;
    std::string archive_entry_name;
    bool archive_stored_direct = false;
    uint64_t archive_data_offset = 0;
    std::vector<uint8_t> archive_head_cache;
    std::shared_ptr<archive_stream::ArchiveRollingSession> rolling_session;
    uint64_t bytes_streamed = 0;
    double speed_bps = 0.0;
    int active_connections = 0;
};

// Lightweight, high-speed multi-threaded HTTP/1.1 streaming proxy for PS4 native BGFT.
// Allows PS4's libSceBgft to download and install PKGs simultaneously (1x storage, zero full temp files)
// over loopback (http://127.0.0.1:<port>/stream/<id>.pkg) even from HTTPS (TLS 1.3), redirected
// (GitHub Releases), header-authenticated (Cookie/Referer) URLs, or compressed .zip / .rar / .7z
// archives using an ezRemote-Client-style rolling-block stream buffer (~32-48 MB max temp footprint).
class StreamProxy {
public:
    StreamProxy();
    ~StreamProxy();

    // Starts HTTP listener on preferred_port (or scans preferred_port..preferred_port+18 if busy;
    // pass 0 for an ephemeral port).
    bool start(int preferred_port = 8081);
    void stop();

    void set_cache_dir(const std::string& dir);

    bool is_running() const { return running_.load(); }
    int port() const { return port_.load(); }
    std::string base_url() const;
    std::string local_loopback_base_url() const;

    // Registers a PKG stream and returns the direct .pkg URL for BGFT:
    // - If prefer_direct_http is true and upstream_url is plain http:// with no custom headers,
    //   returns upstream_url directly (allowing PS4 Rest Mode / background completion).
    // - Otherwise returns http://127.0.0.1:<port>/stream/<id>.pkg.
    // Also keeps /manifest/<id>.json available for backwards compatibility.
    std::string register_stream(
        const std::string& id,
        const std::string& upstream_url,
        const std::string& filename,
        uint64_t package_size,
        const std::string& digest_hex,
        const std::map<std::string, std::string>& headers = {},
        bool prefer_direct_http = true,
        bool* out_via_proxy = nullptr
    );

    // Registers a remote compressed archive (.zip / .rar / .7z) PKG entry for live
    // extraction & BGFT stream-install, returning http://127.0.0.1:<port>/stream/<id>.pkg.
    std::string register_archive_stream(
        const std::string& id,
        const std::string& archive_url,
        const std::string& entry_name,
        const std::string& filename,
        uint64_t uncompressed_size,
        const std::string& digest_hex,
        const std::map<std::string, std::string>& headers = {},
        bool stored_direct = false,
        uint64_t data_offset = 0,
        std::vector<uint8_t> head_cache = {},
        bool start_session_now = true
    );

    // Registers a local .pkg file on this PS4 for PS4-to-PS4 LAN transfer (/local-pkg/<id>.pkg).
    std::string register_local_file(
        const std::string& id,
        const std::string& file_path,
        const std::string& filename,
        uint64_t file_size
    );

    void unregister_stream(const std::string& id);
    bool has_stream(const std::string& id) const;
    bool is_proxied(const std::string& id) const;
    StreamStats stats_for(const std::string& id) const;

private:
    void accept_loop();
    void handle_client(int client_fd);
    void serve_stream(
        int client_fd,
        const std::string& method,
        const StreamEntry& entry,
        const std::string& range_header
    );
    void serve_archive_stream(
        int client_fd,
        const std::string& method,
        const StreamEntry& entry,
        const std::string& range_header
    );
    void serve_local_file(
        int client_fd,
        const std::string& method,
        const StreamEntry& entry,
        const std::string& range_header
    );

    int listen_fd_ = -1;
    std::atomic<int> port_{0};
    std::atomic<bool> running_{false};
    std::atomic<int> active_workers_{0};
    thread_util::JoinableThread accept_thread_;

    mutable std::mutex mtx_;
    std::mutex archive_decode_mtx_; // Serializes fallback decoders if cache_dir_ is unset
    std::string cache_dir_;
    std::unordered_map<std::string, StreamEntry> entries_;
};
