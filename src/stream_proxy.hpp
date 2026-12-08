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

class PkgReadAheadSession;

struct StreamStats {
    uint64_t bytes_streamed = 0;
    double speed_bps = 0.0;
    double upstream_speed_bps = 0.0;
    uint64_t ring_buffered_bytes = 0;
    uint64_t ring_capacity_bytes = 0;
    bool ring_full = false;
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
    std::vector<uint8_t> head_cache; // First <=4 KB (PKG) or <=64 KB (archive) cached in RAM
    std::shared_ptr<PkgReadAheadSession> pkg_session;
    std::shared_ptr<archive_stream::ArchiveRollingSession> rolling_session;
    uint64_t bytes_streamed = 0;
    double speed_bps = 0.0;
    int64_t last_activity_ms = 0;
    int active_connections = 0;
};

// Lightweight, high-speed multi-threaded HTTP/1.1 Keep-Alive streaming proxy for PS4 native BGFT.
// Uses a 24 MB zero-disk RAM read-ahead ring buffer + 4 MB pinned header cache for proxied .pkg
// streams so PS4 BGFT's hundreds/thousands of HTTP Range requests are served at RAM speed over a
// single continuous upstream TCP/TLS connection (zero repeated TLS handshakes, zero temp HDD writes!).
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
    // - If prefer_direct_http is true and upstream_url is http:// (or direct_https is true and
    //   upstream_url is https://) with no custom headers, returns upstream_url directly (allowing
    //   closing the app / PS4 Rest Mode for unthrottled official-Store BGFT speed!).
    // - Otherwise returns http://127.0.0.1:<port>/stream/<id>.pkg backed by RAM Read-Ahead.
    std::string register_stream(
        const std::string& id,
        const std::string& upstream_url,
        const std::string& filename,
        uint64_t package_size,
        const std::string& digest_hex,
        const std::map<std::string, std::string>& headers = {},
        bool prefer_direct_http = true,
        bool* out_via_proxy = nullptr,
        std::vector<uint8_t> head_cache = {},
        bool allow_direct_https = false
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
    bool serve_stream(
        int client_fd,
        const std::string& method,
        const StreamEntry& entry,
        const std::string& range_header,
        bool keep_alive
    );
    bool serve_stream_direct_curl(
        int client_fd,
        const std::string& method,
        const StreamEntry& entry,
        const std::string& range_header,
        bool keep_alive
    );
    bool serve_archive_stream(
        int client_fd,
        const std::string& method,
        const StreamEntry& entry,
        const std::string& range_header,
        bool keep_alive
    );
    bool serve_local_file(
        int client_fd,
        const std::string& method,
        const StreamEntry& entry,
        const std::string& range_header,
        bool keep_alive
    );

    int listen_fd_ = -1;
    std::atomic<int> port_{0};
    std::atomic<bool> running_{false};
    std::atomic<int> active_workers_{0};
    thread_util::JoinableThread accept_thread_;

    void* curl_share_ = nullptr; // Shared CURLSH* (DNS cache)
    void* curl_share_locks_ = nullptr;
    mutable std::mutex share_dns_mtx_;
    mutable std::mutex share_ssl_mtx_;

    mutable std::mutex client_fds_mtx_;
    std::vector<int> active_client_fds_;

    mutable std::mutex mtx_;
    std::mutex archive_decode_mtx_; // Serializes fallback decoders if cache_dir_ is unset
    std::string cache_dir_;
    std::unordered_map<std::string, StreamEntry> entries_;
};
