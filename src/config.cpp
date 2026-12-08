#include "config.hpp"
#include "../third_party/json.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#if defined(__PS4__) || defined(__ORBIS__)
extern "C" int ps4_kernel_fstatfs(int fd, void* result) __asm__("_fstatfs");
#endif

using json = nlohmann::json;

namespace config {

std::mutex& mutex() {
    static std::mutex m;
    return m;
}

} // namespace config

std::string AppConfig::active_source_url() const {
    std::lock_guard<std::mutex> lk(config::mutex());
    if (sources.empty()) return "builtin://homebrew";
    int idx = active_source_index;
    if (idx < 0 || idx >= static_cast<int>(sources.size())) idx = 0;
    return sources[idx].url;
}

std::string AppConfig::active_source_name() const {
    std::lock_guard<std::mutex> lk(config::mutex());
    if (sources.empty()) return "Open Homebrew";
    int idx = active_source_index;
    if (idx < 0 || idx >= static_cast<int>(sources.size())) idx = 0;
    return sources[idx].name;
}

namespace config {

std::string resolve_data_dir() {
#if defined(__PS4__) || defined(__ORBIS__)
    if (ensure_dir("/data/ps4_pkg_store")) {
        return "/data/ps4_pkg_store";
    }
    if (ensure_dir("/user/data/ps4_pkg_store")) {
        return "/user/data/ps4_pkg_store";
    }
    ensure_dir("/tmp/ps4_pkg_store");
    return "/tmp/ps4_pkg_store";
#else
    const char* env_dir = std::getenv("PS4_PKG_STORE_DATA_DIR");
    if (env_dir && env_dir[0] != '\0') {
        ensure_dir(env_dir);
        return std::string(env_dir);
    }
    ensure_dir("./data");
    return "./data";
#endif
}

std::string resolve_assets_dir() {
#if defined(__PS4__) || defined(__ORBIS__)
    return "/app0/assets";
#else
    return "./assets";
#endif
}

bool ensure_dir(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') {
        cur = "/";
        i = 1;
    }
    while (i <= path.size()) {
        if (i == path.size() || path[i] == '/') {
            if (!cur.empty() && cur != "/") {
                struct stat st;
                if (stat(cur.c_str(), &st) != 0) {
                    if (mkdir(cur.c_str(), 0777) != 0) {
                        // Re-check in case of race
                        if (stat(cur.c_str(), &st) != 0) {
                            return false;
                        }
                    }
                }
            }
            if (i < path.size()) cur.push_back('/');
        } else {
            cur.push_back(path[i]);
        }
        ++i;
    }
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool atomic_write_file(const std::string& path, const std::string& content) {
    std::string tmp = path + ".tmp";
    FILE* fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    size_t written = std::fwrite(content.data(), 1, content.size(), fp);
    std::fflush(fp);
    int fd = fileno(fp);
    if (fd >= 0) {
        fsync(fd);
    }
    std::fclose(fp);
    if (written != content.size()) {
        std::remove(tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

static std::vector<StoreSource> default_sources() {
    return {
        {
            "hb-builtin",
            "PS4 Homebrew Catalog (Built-in)",
            "builtin://homebrew"
        },
        {
            "custom-github",
            "Custom JSON Catalog (GitHub / LAN)",
            "https://raw.githubusercontent.com/AhhmedLM/ps4-pkg-store/main/sample_catalog.json"
        }
    };
}

AppConfig load(const std::string& override_data_dir) {
    AppConfig cfg;
    cfg.data_dir = override_data_dir.empty() ? resolve_data_dir() : override_data_dir;
    ensure_dir(cfg.data_dir);
    cfg.download_dir = cfg.data_dir + "/pkgs";
    ensure_dir(cfg.download_dir);
    cfg.sources = default_sources();

    std::string cfg_path = cfg.data_dir + "/config.json";
    std::ifstream ifs(cfg_path);
    if (!ifs.is_open()) {
        save(cfg);
        return cfg;
    }

    try {
        json j;
        ifs >> j;
        if (j.contains("language") && j["language"].is_string()) {
            std::string lang = j["language"].get<std::string>();
            if (lang == "ar" || lang == "en") cfg.language = lang;
        }
        if (j.contains("download_dir") && j["download_dir"].is_string()) {
            std::string d = j["download_dir"].get<std::string>();
            if (!d.empty()) cfg.download_dir = d;
        }
        if (j.contains("stream_install") && j["stream_install"].is_boolean()) {
            cfg.stream_install = j["stream_install"].get<bool>();
        }
        if (j.contains("direct_https_bgft") && j["direct_https_bgft"].is_boolean()) {
            cfg.direct_https_bgft = j["direct_https_bgft"].get<bool>();
        }
        if (j.contains("auto_install") && j["auto_install"].is_boolean()) {
            cfg.auto_install = j["auto_install"].get<bool>();
        }
        if (j.contains("auto_delete_after_install") && j["auto_delete_after_install"].is_boolean()) {
            cfg.auto_delete_after_install = j["auto_delete_after_install"].get<bool>();
        }
        if (j.contains("auto_resume_on_boot") && j["auto_resume_on_boot"].is_boolean()) {
            cfg.auto_resume_on_boot = j["auto_resume_on_boot"].get<bool>();
        }
        if (j.contains("web_bridge_port") && j["web_bridge_port"].is_number_integer()) {
            int p = j["web_bridge_port"].get<int>();
            if (p >= 1024 && p <= 65535) cfg.web_bridge_port = p;
        }
        if (j.contains("stream_proxy_port") && j["stream_proxy_port"].is_number_integer()) {
            int p = j["stream_proxy_port"].get<int>();
            if (p >= 1024 && p <= 65535) cfg.stream_proxy_port = p;
        }
        if (j.contains("active_source_index") && j["active_source_index"].is_number_integer()) {
            cfg.active_source_index = j["active_source_index"].get<int>();
        }
        if (j.contains("sources") && j["sources"].is_array() && !j["sources"].empty()) {
            std::vector<StoreSource> loaded;
            for (const auto& s : j["sources"]) {
                if (s.is_object() && s.contains("url") && s["url"].is_string()) {
                    StoreSource src;
                    src.id = s.value("id", "src");
                    src.name = s.value("name", src.url);
                    src.url = s["url"].get<std::string>();
                    loaded.push_back(src);
                }
            }
            if (!loaded.empty()) cfg.sources = std::move(loaded);
        }
    } catch (...) {
        // Keep safe defaults if config is corrupted
    }

    if (cfg.active_source_index < 0 ||
        cfg.active_source_index >= static_cast<int>(cfg.sources.size())) {
        cfg.active_source_index = 0;
    }
    ensure_dir(cfg.download_dir);
    return cfg;
}

bool save(const AppConfig& cfg) {
    ensure_dir(cfg.data_dir);
    json j;
    j["language"] = cfg.language;
    j["download_dir"] = cfg.download_dir;
    j["stream_install"] = cfg.stream_install;
    j["direct_https_bgft"] = cfg.direct_https_bgft;
    j["auto_install"] = cfg.auto_install;
    j["auto_delete_after_install"] = cfg.auto_delete_after_install;
    j["auto_resume_on_boot"] = cfg.auto_resume_on_boot;
    j["web_bridge_port"] = cfg.web_bridge_port;
    j["stream_proxy_port"] = cfg.stream_proxy_port;
    j["active_source_index"] = cfg.active_source_index;
    j["sources"] = json::array();
    for (const auto& s : cfg.sources) {
        j["sources"].push_back({
            {"id", s.id},
            {"name", s.name},
            {"url", s.url}
        });
    }
    return atomic_write_file(cfg.data_dir + "/config.json", j.dump(2));
}

bool get_disk_space(const std::string& path, uint64_t& free_bytes, uint64_t& total_bytes) {
#if defined(__PS4__) || defined(__ORBIS__)
    // OpenOrbis libc statvfs is an unpopulated stub; read the FreeBSD/Orbis kernel
    // statfs prefix directly via _fstatfs (proven in PS4-Games-Installer).
    auto query_ps4_path = [&](const char* p) -> bool {
        int fd = ::open(p, O_RDONLY);
        if (fd < 0) return false;
        std::array<uint64_t, 512> raw{};
        int rc = ps4_kernel_fstatfs(fd, raw.data());
        ::close(fd);
        if (rc != 0) return false;

        struct OrbisStatfsPrefix {
            uint32_t version;
            uint32_t type;
            uint64_t flags;
            uint64_t blockSize;
            uint64_t ioSize;
            uint64_t blocks;
            uint64_t freeBlocks;
            int64_t availableBlocks;
        } info{};
        static_assert(offsetof(OrbisStatfsPrefix, blockSize) == 16 &&
                      offsetof(OrbisStatfsPrefix, availableBlocks) == 48,
                      "Orbis kernel statfs prefix ABI");
        std::memcpy(&info, raw.data(), sizeof(info));
        if (info.blockSize == 0 || info.availableBlocks < 0 || info.blocks == 0) return false;
        constexpr uint64_t kMaxSaneBytes = 32ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
        if (static_cast<uint64_t>(info.availableBlocks) > kMaxSaneBytes / info.blockSize ||
            info.blocks > kMaxSaneBytes / info.blockSize) {
            return false;
        }
        free_bytes = static_cast<uint64_t>(info.availableBlocks) * info.blockSize;
        total_bytes = info.blocks * info.blockSize;
        return true;
    };

    if (!path.empty() && query_ps4_path(path.c_str())) return true;
    if (query_ps4_path("/user")) return true;
    if (query_ps4_path("/data")) return true;
    free_bytes = 0;
    total_bytes = 0;
    return false;
#else
    struct statvfs st{};
    int rc = statvfs(path.c_str(), &st);
    if (rc != 0) {
        free_bytes = 0;
        total_bytes = 0;
        return false;
    }
    uint64_t bsize = static_cast<uint64_t>(st.f_frsize);
    if (bsize == 0 || bsize > (1024ULL * 1024ULL)) {
        bsize = static_cast<uint64_t>(st.f_bsize);
    }
    if (bsize == 0 || bsize > (1024ULL * 1024ULL)) {
        bsize = 4096ULL;
    }
    uint64_t fb = static_cast<uint64_t>(st.f_bavail) * bsize;
    uint64_t tb = static_cast<uint64_t>(st.f_blocks) * bsize;
    constexpr uint64_t kMaxSaneBytes = 32ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    if (fb > kMaxSaneBytes || tb > kMaxSaneBytes) {
        free_bytes = 0;
        total_bytes = 0;
        return false;
    }
    free_bytes = fb;
    total_bytes = tb;
    return true;
#endif
}

std::string format_bytes(uint64_t bytes) {
    char buf[64];
    constexpr double KB = 1024.0;
    constexpr double MB = KB * 1024.0;
    constexpr double GB = MB * 1024.0;
    if (bytes >= static_cast<uint64_t>(GB)) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", bytes / GB);
    } else if (bytes >= static_cast<uint64_t>(MB)) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", bytes / MB);
    } else if (bytes >= static_cast<uint64_t>(KB)) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / KB);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return std::string(buf);
}

} // namespace config
