#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

struct PkgMetadata {
    bool valid = false;
    std::string content_id;       // 36-char e.g. IV0000-APOL00004_00-APOLLO0000000000
    std::string title_id;         // 9-char  e.g. APOL00004
    std::string title;            // Game/App title from embedded param.sfo (if available)
    std::string app_ver;          // App version from embedded param.sfo e.g. "01.20"
    uint64_t header_pkg_size = 0; // From PKG header offset 0x430 (big-endian uint64)
    uint64_t actual_file_size = 0;// From local stat() or HTTP Content-Range/Content-Length
    uint32_t content_type = 0x1A; // 0x1A=GD(Game/App), 0x1B=AC(DLC), 0x1C=AL, 0x1E=DP(Patch)
    uint32_t content_flags = 0;   // From PKG header offset 0x78 (big-endian uint32)
    bool is_patch = false;
    std::string package_type_str = "PS4GD";
    std::string digest_hex;       // 64-char lowercase hex from PKG header offset 0xFE0..0xFFF
    std::string final_url;        // Resolved effective URL after HTTP redirects
    bool supports_range = true;
    std::vector<uint8_t> head_cache; // First <=4 KB probed header bytes for instant RAM serving
    std::string error;

    uint64_t effective_size() const {
        if (actual_file_size > 0) return actual_file_size;
        return header_pkg_size;
    }
};

struct InstallResult {
    bool ok = false;
    int32_t error_code = 0;
    std::string message;
};

struct StreamInstallResult {
    bool ok = false;
    bool already_installed = false;
    int32_t task_id = -1;
    int32_t error_code = 0;
    std::string message;
};

struct StreamProgress {
    bool found = false;
    bool completed = false;
    bool paused = false;
    int32_t error_code = 0;
    uint64_t transferred = 0;
    uint64_t total = 0;
    int preparing_percent = 0;
    int local_copy_percent = 0;
    uint32_t rest_sec = 0;
};

namespace pkg_installer {

// Elevates PS4 homebrew credentials & escapes /mnt/sandbox via libjbc (no-op on host Linux).
// Call AFTER reading/preloading /app0 assets and BEFORE config::load() / BGFT init.
bool jailbreak_init();
void jailbreak_term();

// Initialize PS4 system modules (Net + NetCtl + AppInstUtil + BGFT). Safe to call once at startup.
bool init();
void shutdown();

// Parses raw PS4 PKG header bytes (at least 0x100 bytes; 0x1000 bytes for full size + digest).
PkgMetadata parse_pkg_header(const uint8_t* hdr, size_t len, uint64_t fallback_total_size = 0);

// Inspects local .pkg file header (magic 0x7F 'C' 'N' 'T', content_id, title_id, size, type).
PkgMetadata inspect_pkg(const std::string& pkg_path);

// Zero-disk remote PKG header probe: fetches only the first 4 KB via HTTP Range (0-4095)
// to extract Content ID, Title ID, Package Type, Patch Flags, Exact Size, and Digest.
PkgMetadata probe_remote_pkg(
    const std::string& url,
    const std::map<std::string, std::string>& custom_headers = {}
);

// Registers and starts a native PS4 BGFT streaming download+install task via JSON manifest URL.
// PS4 downloads and installs directly in one pass (1x storage space, zero temporary .pkg file).
StreamInstallResult register_and_start_stream(
    const PkgMetadata& meta,
    const std::string& manifest_url,
    const std::string& display_title,
    const std::string& icon_path = "",
    bool allow_uninstall = true
);

// Queries live progress of an active BGFT streaming install task.
StreamProgress get_stream_progress(int32_t task_id);

// Native BGFT stream controls (pause / resume / cancel & unregister).
bool pause_stream(int32_t task_id);
bool resume_stream(int32_t task_id);
bool cancel_stream(int32_t task_id);

// Finds an existing BGFT task by Content ID (e.g. to re-attach after app restart / PS4 reboot).
// Returns -1 if not found.
int32_t find_active_stream_task(const std::string& content_id, uint32_t content_type = 0x1A);

// Checks whether a base game/app Title ID is already installed on PS4 (/user/app/<title_id>/app.pkg).
bool is_title_installed(const std::string& title_id);

// Legacy local .pkg install (used only if user explicitly disables stream-install mode).
InstallResult install_local_pkg(
    const std::string& pkg_path,
    const std::string& display_title,
    const std::string& icon_path,
    std::function<void(int percent)> progress_cb = nullptr
);

// Sends a native PS4 XMB notification toast (no-op / stdout log on host Linux).
void notify_system(const std::string& message);

// Returns local LAN IPv4 address of the PS4 (or host Linux machine).
std::string get_local_ip();

} // namespace pkg_installer
