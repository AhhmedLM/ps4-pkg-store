#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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
    uint64_t bytes_streamed = 0;
    double speed_bps = 0.0;
    int active_connections = 0;
};

// Lightweight, zero-disk-usage multi-threaded HTTP/1.1 streaming proxy & BGFT JSON manifest server.
// Allows PS4's native libSceBgft to download and install PKGs simultaneously (1x storage, zero temp files)
// even from HTTPS (TLS 1.3), redirected (GitHub Releases), header-authenticated (Cookie/Referer) URLs,
// or compressed .zip / .rar / .7z archives extracted on the fly in RAM!
class StreamProxy {
public:
    StreamProxy();
    ~StreamProxy();

    // Starts HTTP listener on preferred_port (or scans preferred_port..preferred_port+18 if busy;
    // pass 0 for an ephemeral port).
    bool start(int preferred_port = 8081);
    void stop();

    bool is_running() const { return running_.load(); }
    int port() const { return port_.load(); }
    std::string base_url() const;

    // Registers a PKG stream and builds its BGFT piece manifest JSON.
    // If prefer_direct_http is true and upstream_url is plain http:// with no custom headers,
    // the manifest points BGFT directly to upstream_url (allowing PS4 Rest Mode / background completion).
    // Otherwise, the manifest routes BGFT through this zero-disk local HTTP proxy (/stream/<id>.pkg).
    // Returns the manifest URL (http://<host>:<port>/manifest/<id>.json).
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

    // Registers a remote compressed archive (.zip / .rar / .7z) PKG entry for zero-disk live
    // extraction & BGFT stream-install (/stream/<id>.pkg).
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
        std::vector<uint8_t> head_cache = {}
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
    std::thread accept_thread_;

    mutable std::mutex mtx_;
    std::mutex archive_decode_mtx_; // Serializes heavy LZMA2/RAR5 archive decoders to prevent PS4 OOM
    std::unordered_map<std::string, StreamEntry> entries_;
};
