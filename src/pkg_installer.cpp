#include "pkg_installer.hpp"

#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sys/stat.h>
#include <thread>
#include <chrono>

#if defined(__PS4__) || defined(__ORBIS__)
#include <orbis/_types/bgft.h>
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

extern "C" int32_t sceSysUtilSendSystemNotificationWithText(int32_t messageType, const char* message);

typedef int32_t OrbisBgftTaskId;
typedef int32_t (*fn_sceBgftServiceIntInit)(OrbisBgftInitParams*);
typedef int32_t (*fn_sceBgftServiceIntTerm)(void);
typedef int32_t (*fn_sceBgftServiceIntDownloadRegisterTaskByStorageEx)(OrbisBgftDownloadParamEx*, OrbisBgftTaskId*);
typedef int32_t (*fn_sceBgftServiceDownloadStartTask)(OrbisBgftTaskId);
typedef int32_t (*fn_sceBgftServiceDownloadGetProgress)(OrbisBgftTaskId, OrbisBgftTaskProgress*);

typedef int32_t (*fn_sceAppInstUtilInitialize)(void);
typedef int32_t (*fn_sceAppInstUtilTerminate)(void);
typedef int32_t (*fn_sceAppInstUtilAppInstallPkg)(const char*, void*);
#else
#include <ifaddrs.h>
#include <netinet/in.h>
#endif

namespace pkg_installer {

namespace {

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           (static_cast<uint32_t>(p[3]));
}

uint64_t read_be64(const uint8_t* p) {
    return (static_cast<uint64_t>(read_be32(p)) << 32) |
           static_cast<uint64_t>(read_be32(p + 4));
}

#if defined(__PS4__) || defined(__ORBIS__)
bool g_net_ready = false;
bool g_installer_tried = false;
bool g_bgft_ready = false;
bool g_appinst_ready = false;
void* g_bgft_heap = nullptr;
constexpr size_t BGFT_HEAP_SIZE = 1 * 1024 * 1024;

fn_sceBgftServiceIntInit p_bgft_init = nullptr;
fn_sceBgftServiceIntTerm p_bgft_term = nullptr;
fn_sceBgftServiceIntDownloadRegisterTaskByStorageEx p_bgft_reg_storage = nullptr;
fn_sceBgftServiceDownloadStartTask p_bgft_start = nullptr;
fn_sceBgftServiceDownloadGetProgress p_bgft_progress = nullptr;

fn_sceAppInstUtilInitialize p_appinst_init = nullptr;
fn_sceAppInstUtilTerminate p_appinst_term = nullptr;
fn_sceAppInstUtilAppInstallPkg p_appinst_install = nullptr;

void ensure_installer_modules_loaded() {
    if (g_installer_tried) return;
    g_installer_tried = true;

    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_APP_INST_UTIL);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_BGFT);

    int appinst_mod = sceKernelLoadStartModule("/system/common/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, nullptr, nullptr);
    if (appinst_mod < 0) {
        appinst_mod = sceKernelLoadStartModule("/system/priv/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, nullptr, nullptr);
    }
    if (appinst_mod >= 0) {
        sceKernelDlsym(appinst_mod, "sceAppInstUtilInitialize", reinterpret_cast<void**>(&p_appinst_init));
        sceKernelDlsym(appinst_mod, "sceAppInstUtilTerminate", reinterpret_cast<void**>(&p_appinst_term));
        sceKernelDlsym(appinst_mod, "sceAppInstUtilAppInstallPkg", reinterpret_cast<void**>(&p_appinst_install));
        if (p_appinst_init && p_appinst_install && p_appinst_init() == 0) {
            g_appinst_ready = true;
        }
    }

    int bgft_mod = sceKernelLoadStartModule("/system/common/lib/libSceBgft.sprx", 0, nullptr, 0, nullptr, nullptr);
    if (bgft_mod < 0) {
        bgft_mod = sceKernelLoadStartModule("/system/priv/lib/libSceBgft.sprx", 0, nullptr, 0, nullptr, nullptr);
    }
    if (bgft_mod >= 0) {
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntInit", reinterpret_cast<void**>(&p_bgft_init));
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntTerm", reinterpret_cast<void**>(&p_bgft_term));
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadRegisterTaskByStorageEx", reinterpret_cast<void**>(&p_bgft_reg_storage));
        sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadStartTask", reinterpret_cast<void**>(&p_bgft_start));
        sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadGetProgress", reinterpret_cast<void**>(&p_bgft_progress));

        if (p_bgft_init && p_bgft_reg_storage && p_bgft_start && p_bgft_progress) {
            g_bgft_heap = std::malloc(BGFT_HEAP_SIZE);
            if (g_bgft_heap) {
                OrbisBgftInitParams params{};
                params.heap = g_bgft_heap;
                params.heapSize = BGFT_HEAP_SIZE;
                int32_t rc = p_bgft_init(&params);
                if (rc == 0 || rc == static_cast<int32_t>(0x80990001)) {
                    g_bgft_ready = true;
                }
            }
        }
    }
}
#endif

} // namespace

bool init() {
#if defined(__PS4__) || defined(__ORBIS__)
    if (g_net_ready) return true;
    g_net_ready = true;
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NETCTL);
    sceNetInit();
    sceNetCtlInit();
    return true;
#else
    return true;
#endif
}

void shutdown() {
#if defined(__PS4__) || defined(__ORBIS__)
    if (g_bgft_ready && p_bgft_term) {
        p_bgft_term();
        g_bgft_ready = false;
    }
    if (g_bgft_heap) {
        std::free(g_bgft_heap);
        g_bgft_heap = nullptr;
    }
    if (g_appinst_ready && p_appinst_term) {
        p_appinst_term();
        g_appinst_ready = false;
    }
    if (g_net_ready) {
        sceNetCtlTerm();
        g_net_ready = false;
    }
#endif
}

PkgMetadata inspect_pkg(const std::string& pkg_path) {
    PkgMetadata meta;
    struct stat st{};
    if (stat(pkg_path.c_str(), &st) != 0) {
        meta.error = "File not found";
        return meta;
    }
    meta.actual_file_size = static_cast<uint64_t>(st.st_size);
    if (meta.actual_file_size < 0x100) {
        meta.error = "File too small to be a valid PS4 PKG";
        return meta;
    }

    std::ifstream ifs(pkg_path, std::ios::binary);
    if (!ifs.is_open()) {
        meta.error = "Failed to open PKG file";
        return meta;
    }

    uint8_t hdr[0x100]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (ifs.gcount() < 0x100) {
        meta.error = "Failed to read PKG header";
        return meta;
    }

    // Standard PS4 PKG magic: 0x7F 'C' 'N' 'T'
    if (hdr[0] != 0x7F || hdr[1] != 'C' || hdr[2] != 'N' || hdr[3] != 'T') {
        meta.error = "Invalid PKG magic (expected 0x7F CNT)";
        return meta;
    }

    // Offset 0x18: pkg_size (or body offset + body size); Offset 0x40: content_id (36 bytes)
    uint64_t pkg_size = read_be64(hdr + 0x18);
    if (pkg_size == 0) {
        pkg_size = read_be64(hdr + 0x20) + read_be64(hdr + 0x28);
    }
    meta.header_pkg_size = pkg_size;

    char cid[37]{};
    std::memcpy(cid, hdr + 0x40, 36);
    cid[36] = '\0';
    meta.content_id = std::string(cid);
    if (meta.content_id.size() >= 16 && meta.content_id[6] == '-') {
        meta.title_id = meta.content_id.substr(7, 9);
    } else if (meta.content_id.size() >= 9) {
        meta.title_id = meta.content_id.substr(0, 9);
    }

    // Content type at offset 0x74 (big-endian uint32)
    meta.content_type = read_be32(hdr + 0x74);
    switch (meta.content_type) {
        case 0x1B: meta.package_type_str = "PS4AC"; break; // Add-on / DLC
        case 0x1C: meta.package_type_str = "PS4AL"; break; // License
        case 0x1E: meta.package_type_str = "PS4DP"; break; // Delta Patch / Update
        default:   meta.package_type_str = "PS4GD"; break; // Game / Homebrew App
    }

    meta.valid = !meta.content_id.empty();
    if (!meta.valid) {
        meta.error = "Missing Content ID in PKG header";
    }
    return meta;
}

InstallResult install_local_pkg(
    const std::string& pkg_path,
    const std::string& display_title,
    const std::string& icon_path,
    std::function<void(int percent)> progress_cb
) {
    InstallResult res;
    PkgMetadata meta = inspect_pkg(pkg_path);
    if (!meta.valid) {
        res.ok = false;
        res.error_code = -1;
        res.message = "Invalid PKG: " + meta.error;
        return res;
    }

    if (progress_cb) progress_cb(5);

#if defined(__PS4__) || defined(__ORBIS__)
    init();
    ensure_installer_modules_loaded();

    int32_t user_id = 0;
    if (sceUserServiceGetForegroundUser(&user_id) != 0) {
        user_id = 0x10000000;
    }

    std::string title = display_title.empty() ? meta.title_id : display_title;
    std::string icon = icon_path;
    if (icon.empty()) {
        icon = "/app0/sce_sys/icon0.png";
    }

    // Prefer native BGFT local storage registration (supports progress & XMB integration)
    if (g_bgft_ready && p_bgft_reg_storage && p_bgft_start && p_bgft_progress) {
        OrbisBgftDownloadParamEx param_ex{};
        param_ex.params.userId = user_id;
        param_ex.params.entitlementType = 5;
        param_ex.params.id = meta.content_id.c_str();
        param_ex.params.contentUrl = pkg_path.c_str();
        param_ex.params.contentName = title.c_str();
        param_ex.params.iconPath = icon.c_str();
        param_ex.params.skuId = "";
        param_ex.params.option = static_cast<OrbisBgftTaskOpt>(
            ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM | ORBIS_BGFT_TASK_OPT_FORCE_UPDATE
        );
        param_ex.params.playgoScenarioId = "0";
        param_ex.params.releaseDate = "";
        param_ex.params.packageType = meta.package_type_str.c_str();
        param_ex.params.packageSubType = "";
        param_ex.params.packageSize = static_cast<uint32_t>(
            meta.actual_file_size > 0xFFFFFFFFULL ? 0xFFFFFFFFU : meta.actual_file_size
        );
        param_ex.slot = 0;

        OrbisBgftTaskId task_id = -1;
        int32_t rc = p_bgft_reg_storage(&param_ex, &task_id);
        if (rc == 0 && task_id >= 0) {
            rc = p_bgft_start(task_id);
            if (rc == 0) {
                notify_system("Installing: " + title);
                // Poll BGFT progress until complete or error (max ~30 min for huge PKGs)
                for (int ticks = 0; ticks < 3600; ++ticks) {
                    OrbisBgftTaskProgress prog{};
                    int32_t prc = p_bgft_progress(task_id, &prog);
                    if (prc != 0) {
                        // Task completed and left active queue
                        if (progress_cb) progress_cb(100);
                        break;
                    }
                    if (prog.errorResult != 0) {
                        res.ok = false;
                        res.error_code = prog.errorResult;
                        char buf[64];
                        std::snprintf(buf, sizeof(buf), "BGFT install error: 0x%08X", prog.errorResult);
                        res.message = buf;
                        return res;
                    }
                    int pct = 10;
                    if (prog.localCopyPercent > 0) {
                        pct = prog.localCopyPercent;
                    } else if (prog.lengthTotal > 0) {
                        pct = static_cast<int>((static_cast<uint64_t>(prog.transferredTotal) * 100ULL) / prog.lengthTotal);
                    }
                    if (pct > 99) pct = 99;
                    if (progress_cb) progress_cb(pct);
                    if (prog.lengthTotal > 0 && prog.transferredTotal >= prog.lengthTotal && prog.localCopyPercent >= 100) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                }

                if (progress_cb) progress_cb(100);
                res.ok = true;
                res.error_code = 0;
                res.message = "Installed successfully: " + meta.title_id;
                notify_system("Installed: " + title);
                return res;
            }
        }
    }

    // Fallback: Direct AppInstUtil local PKG install
    if (g_appinst_ready && p_appinst_install) {
        if (progress_cb) progress_cb(35);
        int32_t rc = p_appinst_install(pkg_path.c_str(), nullptr);
        if (rc == 0) {
            if (progress_cb) progress_cb(100);
            res.ok = true;
            res.error_code = 0;
            res.message = "Installed via AppInstUtil: " + meta.title_id;
            notify_system("Installed: " + title);
            return res;
        }
        res.ok = false;
        res.error_code = rc;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "AppInstUtil error: 0x%08X", rc);
        res.message = buf;
        return res;
    }

    res.ok = false;
    res.error_code = -2;
    res.message = "PS4 installer services unavailable (enable HEN/GoldHEN)";
    return res;
#else
    // Host Linux simulator: verify valid PKG header and simulate smooth install progress
    for (int p = 20; p <= 100; p += 20) {
        if (progress_cb) progress_cb(p);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    res.ok = true;
    res.error_code = 0;
    res.message = "Simulated install OK (" + meta.title_id + ")";
    return res;
#endif
}

void notify_system(const std::string& message) {
#if defined(__PS4__) || defined(__ORBIS__)
    sceSysUtilSendSystemNotificationWithText(222, message.c_str());
#else
    std::fprintf(stderr, "[PS4-NOTIFY] %s\n", message.c_str());
#endif
}

std::string get_local_ip() {
#if defined(__PS4__) || defined(__ORBIS__)
    OrbisNetCtlInfo info{};
    if (sceNetCtlGetInfo(ORBIS_NET_CTL_INFO_IP_ADDRESS, &info) == 0 && info.ip_address[0] != '\0') {
        return std::string(info.ip_address);
    }
    return "127.0.0.1";
#else
    struct ifaddrs* ifaddr = nullptr;
    std::string best = "127.0.0.1";
    if (getifaddrs(&ifaddr) == 0) {
        for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr);
            char ip[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) {
                std::string s(ip);
                if (s != "127.0.0.1" && s.rfind("169.254.", 0) != 0) {
                    best = s;
                    break;
                }
            }
        }
        freeifaddrs(ifaddr);
    }
    return best;
#endif
}

} // namespace pkg_installer
