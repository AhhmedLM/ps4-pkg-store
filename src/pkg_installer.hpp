#pragma once

#include <cstdint>
#include <functional>
#include <string>

struct PkgMetadata {
    bool valid = false;
    std::string content_id;   // 36-char e.g. IV0000-APOL00004_00-APOLLO0000000000
    std::string title_id;     // 9-char  e.g. APOL00004
    uint64_t header_pkg_size = 0;
    uint64_t actual_file_size = 0;
    uint32_t content_type = 0; // 0x1A=GD(Game/App), 0x1B=AC(DLC), 0x1C=AL, 0x1E=DP(Patch)
    std::string package_type_str = "PS4GD";
    std::string error;
};

struct InstallResult {
    bool ok = false;
    int32_t error_code = 0;
    std::string message;
};

namespace pkg_installer {

// Initialize PS4 system modules (BGFT + AppInstUtil + NetCtl). Safe to call once at startup.
bool init();
void shutdown();

// Inspects local .pkg file header (magic 0x7F 'C' 'N' 'T', content_id, title_id, size, type).
PkgMetadata inspect_pkg(const std::string& pkg_path);

// Installs a local .pkg natively on PS4 via libSceBgft / libSceAppInstUtil.
// progress_cb receives 0..100 installation progress updates.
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
