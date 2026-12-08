#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

constexpr const char* APP_VERSION_STR = "1.6.3";

struct StoreSource {
    std::string id;
    std::string name;
    std::string url; // JSON catalog URL (or "builtin://homebrew")
};

struct AppConfig {
    std::string language = "ar"; // "ar" or "en"
    std::string data_dir;        // /data/ps4_pkg_store on PS4
    std::string download_dir;    // /data/ps4_pkg_store/pkgs or /mnt/usb0/pkgs
    bool stream_install = true;  // True = install directly during download via BGFT (1x space, zero temp file)
    bool direct_https_bgft = true; // True = try direct BGFT for HTTPS links (close app / Rest Mode = MAX speed; auto-falls back to RAM Proxy)
    bool auto_install = true;
    bool auto_delete_after_install = true;
    bool auto_resume_on_boot = true;
    int web_bridge_port = 8080;
    int stream_proxy_port = 8081;
    int active_source_index = 0;
    std::vector<StoreSource> sources;

    bool is_arabic() const { return language == "ar"; }
    std::string active_source_url() const;
    std::string active_source_name() const;
};

namespace config {

// Shared mutex protecting AppConfig mutations/reads across UI, WebBridge, and LanShare threads.
std::mutex& mutex();

// Resolves base writable data directory (/data/ps4_pkg_store on PS4, ./data on Linux host).
std::string resolve_data_dir();

// Resolves read-only bundled assets directory (/app0/assets on PS4, ./assets on Linux host).
std::string resolve_assets_dir();

// Ensures directory tree exists (mkdir -p).
bool ensure_dir(const std::string& path);

// Atomic file write (writes to .tmp then renames) so power loss never corrupts JSON state.
bool atomic_write_file(const std::string& path, const std::string& content);

// Loads config.json or initializes defaults.
AppConfig load(const std::string& override_data_dir = "");

// Saves config.json atomically.
bool save(const AppConfig& cfg);

// Queries free & total disk bytes at a given path.
bool get_disk_space(const std::string& path, uint64_t& free_bytes, uint64_t& total_bytes);

// Formats bytes as human-readable "1.42 GB", "420.5 MB", etc.
std::string format_bytes(uint64_t bytes);

} // namespace config
