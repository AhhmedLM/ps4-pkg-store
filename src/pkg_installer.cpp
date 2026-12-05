#include "pkg_installer.hpp"
#include "../third_party/json.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__PS4__) || defined(__ORBIS__)
#include <orbis/Net.h>
#include <orbis/NetCtl.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

extern "C" int32_t sceSysUtilSendSystemNotificationWithText(int32_t messageType, const char* message);

// Exact LP64 (64-bit x86_64 Orbis) ABI definitions for libSceBgft.sprx.
// Using uint64_t for packageSize and progress sizes fixes >4GB games and struct alignment.
typedef int32_t BgftTaskId;

constexpr uint32_t BGFT_TASK_OPT_NONE = 0x0;
constexpr uint32_t BGFT_TASK_OPT_FORCE_UPDATE = 0x8;
constexpr uint32_t BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM = 0x10000;
constexpr int32_t BGFT_ERR_ALREADY_INSTALLED = static_cast<int32_t>(0x80990088);

enum BgftTaskSubType : int32_t {
    BGFT_SUB_TYPE_GAME = 6,
    BGFT_SUB_TYPE_GAME_AC = 7,
    BGFT_SUB_TYPE_GAME_PATCH = 8,
    BGFT_SUB_TYPE_GAME_LICENSE = 9,
};

struct BgftInitParams {
    void* heap;
    size_t heapSize;
};

struct BgftDownloadParam {
    int32_t userId;
    int32_t entitlementType;
    const char* id;
    const char* contentUrl;
    const char* contentExUrl;
    const char* contentName;
    const char* iconPath;
    const char* skuId;
    uint32_t option;
    const char* playgoScenarioId;
    const char* releaseDate;
    const char* packageType;
    const char* packageSubType;
    uint64_t packageSize;
};

struct BgftDownloadParamEx {
    BgftDownloadParam params;
    uint32_t slot;
};

struct BgftTaskProgress {
    uint32_t bits;
    int32_t errorResult;
    uint64_t length;
    uint64_t transferred;
    uint64_t lengthTotal;
    uint64_t transferredTotal;
    uint32_t numIndex;
    uint32_t numTotal;
    uint32_t restSec;
    uint32_t restSecTotal;
    int32_t preparingPercent;
    int32_t localCopyPercent;
};

typedef int32_t (*fn_sceBgftServiceIntInit)(BgftInitParams*);
typedef int32_t (*fn_sceBgftServiceIntTerm)(void);
typedef int32_t (*fn_sceBgftServiceIntDownloadRegisterTask)(BgftDownloadParam*, BgftTaskId*);
typedef int32_t (*fn_sceBgftServiceIntDebugDownloadRegisterPkg)(BgftDownloadParam*, BgftTaskId*);
typedef int32_t (*fn_sceBgftServiceIntDownloadRegisterTaskByStorageEx)(BgftDownloadParamEx*, BgftTaskId*);
typedef int32_t (*fn_sceBgftTaskOp)(BgftTaskId);
typedef int32_t (*fn_sceBgftDownloadGetProgress)(BgftTaskId, BgftTaskProgress*);
typedef int32_t (*fn_sceBgftDownloadFindTaskByContentId)(const char*, int32_t, BgftTaskId*);
typedef int32_t (*fn_sceBgftDownloadReregisterTaskPatch)(BgftTaskId, BgftTaskId*);

typedef int32_t (*fn_sceAppInstUtilInitialize)(void);
typedef int32_t (*fn_sceAppInstUtilTerminate)(void);
typedef int32_t (*fn_sceAppInstUtilAppInstallPkg)(const char*, void*);
typedef int32_t (*fn_sceAppInstUtilAppUnInstall)(const char*);
typedef int32_t (*fn_sceAppInstUtilAppUnInstallPat)(const char*);
typedef int32_t (*fn_sceAppInstUtilAppUnInstallAddcont)(const char*, const char*);
#else
#include <ifaddrs.h>
#include <netinet/in.h>
#endif

namespace pkg_installer {

namespace {

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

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

void parse_param_sfo_bytes(const uint8_t* data, size_t len, std::string& out_title, std::string& out_app_ver) {
    if (!data || len < 0x14) return;
    if (data[0] != 0x00 || data[1] != 'P' || data[2] != 'S' || data[3] != 'F') return;

    uint32_t key_tbl = read_le32(data + 0x08);
    uint32_t data_tbl = read_le32(data + 0x0C);
    uint32_t count = read_le32(data + 0x10);
    if (key_tbl >= len || data_tbl >= len || count > 256) return;

    for (uint32_t i = 0; i < count; ++i) {
        size_t ent = 0x14 + static_cast<size_t>(i) * 16;
        if (ent + 16 > len) break;
        uint16_t k_off = read_le16(data + ent + 0);
        uint16_t fmt = read_le16(data + ent + 2);
        uint32_t v_len = read_le32(data + ent + 4);
        uint32_t v_off = read_le32(data + ent + 12);

        // UTF-8 string formats in PSF: 0x0204 (null-terminated) or 0x0004 (special)
        if (fmt != 0x0204 && fmt != 0x0004) continue;
        size_t k_pos = static_cast<size_t>(key_tbl) + k_off;
        size_t v_pos = static_cast<size_t>(data_tbl) + v_off;
        if (k_pos >= len || v_pos >= len || v_len == 0) continue;

        size_t k_end = k_pos;
        while (k_end < len && data[k_end] != 0) ++k_end;
        std::string key(reinterpret_cast<const char*>(data + k_pos), k_end - k_pos);

        size_t max_v = std::min<size_t>(v_len, len - v_pos);
        size_t actual_v = 0;
        while (actual_v < max_v && data[v_pos + actual_v] != 0) ++actual_v;
        std::string val(reinterpret_cast<const char*>(data + v_pos), actual_v);

        if (key == "TITLE" && out_title.empty()) {
            out_title = val;
        } else if (key == "APP_VER" && out_app_ver.empty()) {
            out_app_ver = val;
        } else if (key == "VERSION" && out_app_ver.empty()) {
            out_app_ver = val;
        }
    }
}

std::string bytes_to_hex(const uint8_t* data, size_t len) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0F]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

std::string to_lower_str(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

struct ProbeCurlCtx {
    std::vector<uint8_t> buf;
    uint64_t total_size = 0;
    bool supports_range = false;
    bool got_enough = false;
    bool http_error = false;
    long http_code = 0;
    std::string content_type;
    CURL* curl = nullptr;
};

size_t probe_header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    size_t len = size * nitems;
    auto* ctx = static_cast<ProbeCurlCtx*>(userdata);
    std::string line(buffer, len);
    std::string lower = to_lower_str(line);

    if (lower.rfind("accept-ranges:", 0) == 0 && lower.find("bytes") != std::string::npos) {
        ctx->supports_range = true;
    } else if (lower.rfind("content-range:", 0) == 0) {
        ctx->supports_range = true;
        auto slash = lower.find('/');
        if (slash != std::string::npos) {
            try {
                uint64_t tot = std::stoull(lower.substr(slash + 1));
                if (tot > 0) ctx->total_size = tot;
            } catch (...) {}
        }
    } else if (lower.rfind("content-type:", 0) == 0) {
        ctx->content_type = lower.substr(13);
    }
    return len;
}

size_t probe_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<ProbeCurlCtx*>(userdata);
    size_t bytes = size * nmemb;

    if (ctx->http_code == 0) {
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &ctx->http_code);
        if (ctx->http_code == 206) ctx->supports_range = true;
        if (ctx->http_code >= 400) {
            ctx->http_error = true;
            return 0;
        }
        if (ctx->total_size == 0 && ctx->http_code == 200) {
            curl_off_t cl = -1;
            curl_easy_getinfo(ctx->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
            if (cl > 0) ctx->total_size = static_cast<uint64_t>(cl);
        }
    }

    constexpr size_t kMaxProbe = 0x1000;
    size_t need = (ctx->buf.size() < kMaxProbe) ? (kMaxProbe - ctx->buf.size()) : 0;
    size_t take = std::min(bytes, need);
    if (take > 0) {
        ctx->buf.insert(ctx->buf.end(), reinterpret_cast<uint8_t*>(ptr), reinterpret_cast<uint8_t*>(ptr) + take);
    }
    if (ctx->buf.size() >= kMaxProbe) {
        ctx->got_enough = true;
        return 0; // Stop transfer immediately after first 4 KB!
    }
    return bytes;
}

#if defined(__PS4__) || defined(__ORBIS__)
bool g_net_ready = false;
bool g_user_service_ready = false;
bool g_installer_tried = false;
bool g_bgft_ready = false;
bool g_appinst_ready = false;
void* g_bgft_heap = nullptr;
std::mutex g_init_mtx;
constexpr size_t BGFT_HEAP_SIZE = 1 * 1024 * 1024;

fn_sceBgftServiceIntInit p_bgft_init = nullptr;
fn_sceBgftServiceIntTerm p_bgft_term = nullptr;
fn_sceBgftServiceIntDownloadRegisterTask p_bgft_reg_url = nullptr;
fn_sceBgftServiceIntDebugDownloadRegisterPkg p_bgft_reg_patch = nullptr;
fn_sceBgftServiceIntDownloadRegisterTaskByStorageEx p_bgft_reg_storage = nullptr;
fn_sceBgftTaskOp p_bgft_start = nullptr;
fn_sceBgftTaskOp p_bgft_pause = nullptr;
fn_sceBgftTaskOp p_bgft_resume = nullptr;
fn_sceBgftTaskOp p_bgft_stop = nullptr;
fn_sceBgftTaskOp p_bgft_unreg = nullptr;
fn_sceBgftDownloadGetProgress p_bgft_progress = nullptr;
fn_sceBgftDownloadFindTaskByContentId p_bgft_find = nullptr;
fn_sceBgftDownloadReregisterTaskPatch p_bgft_rereg_patch = nullptr;

fn_sceAppInstUtilInitialize p_appinst_init = nullptr;
fn_sceAppInstUtilTerminate p_appinst_term = nullptr;
fn_sceAppInstUtilAppInstallPkg p_appinst_install = nullptr;
fn_sceAppInstUtilAppUnInstall p_appinst_uninst = nullptr;
fn_sceAppInstUtilAppUnInstallPat p_appinst_uninst_pat = nullptr;
fn_sceAppInstUtilAppUnInstallAddcont p_appinst_uninst_ac = nullptr;

void ensure_installer_modules_loaded() {
    std::lock_guard<std::mutex> lk(g_init_mtx);
    if (g_installer_tried) return;
    g_installer_tried = true;

    // Load all internal PS4 sysmodule dependencies required by BGFT & AppInstUtil
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSCORE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_HTTP);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SSL);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NP_COMMON);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_APP_INST_UTIL);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_BGFT);

    if (!g_user_service_ready) {
        int32_t urc = sceUserServiceInitialize(nullptr);
        if (urc == 0 || urc == static_cast<int32_t>(0x80960003)) { // 0x80960003 = already initialized
            g_user_service_ready = true;
        }
    }

    int appinst_mod = sceKernelLoadStartModule("/system/common/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, nullptr, nullptr);
    if (appinst_mod < 0) {
        appinst_mod = sceKernelLoadStartModule("/system/priv/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, nullptr, nullptr);
    }
    if (appinst_mod >= 0) {
        sceKernelDlsym(appinst_mod, "sceAppInstUtilInitialize", reinterpret_cast<void**>(&p_appinst_init));
        sceKernelDlsym(appinst_mod, "sceAppInstUtilTerminate", reinterpret_cast<void**>(&p_appinst_term));
        sceKernelDlsym(appinst_mod, "sceAppInstUtilAppInstallPkg", reinterpret_cast<void**>(&p_appinst_install));
        sceKernelDlsym(appinst_mod, "sceAppInstUtilAppUnInstall", reinterpret_cast<void**>(&p_appinst_uninst));
        sceKernelDlsym(appinst_mod, "sceAppInstUtilAppUnInstallPat", reinterpret_cast<void**>(&p_appinst_uninst_pat));
        sceKernelDlsym(appinst_mod, "sceAppInstUtilAppUnInstallAddcont", reinterpret_cast<void**>(&p_appinst_uninst_ac));
        if (p_appinst_init && p_appinst_install) {
            int32_t arc = p_appinst_init();
            if (arc == 0 || arc == static_cast<int32_t>(0x80A30001)) {
                g_appinst_ready = true;
            }
        }
    }

    int bgft_mod = sceKernelLoadStartModule("/system/common/lib/libSceBgft.sprx", 0, nullptr, 0, nullptr, nullptr);
    if (bgft_mod < 0) {
        bgft_mod = sceKernelLoadStartModule("/system/priv/lib/libSceBgft.sprx", 0, nullptr, 0, nullptr, nullptr);
    }
    if (bgft_mod >= 0) {
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntInit", reinterpret_cast<void**>(&p_bgft_init));
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntTerm", reinterpret_cast<void**>(&p_bgft_term));
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadRegisterTask", reinterpret_cast<void**>(&p_bgft_reg_url));
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDebugDownloadRegisterPkg", reinterpret_cast<void**>(&p_bgft_reg_patch));
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadRegisterTaskByStorageEx", reinterpret_cast<void**>(&p_bgft_reg_storage));
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadReregisterTaskPatch", reinterpret_cast<void**>(&p_bgft_rereg_patch));

        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadStartTask", reinterpret_cast<void**>(&p_bgft_start));
        if (!p_bgft_start) {
            sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadStartTask", reinterpret_cast<void**>(&p_bgft_start));
        }
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadPauseTask", reinterpret_cast<void**>(&p_bgft_pause));
        if (!p_bgft_pause) {
            sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadPauseTask", reinterpret_cast<void**>(&p_bgft_pause));
        }
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadResumeTask", reinterpret_cast<void**>(&p_bgft_resume));
        if (!p_bgft_resume) {
            sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadResumeTask", reinterpret_cast<void**>(&p_bgft_resume));
        }
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadStopTask", reinterpret_cast<void**>(&p_bgft_stop));
        if (!p_bgft_stop) {
            sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadStopTask", reinterpret_cast<void**>(&p_bgft_stop));
        }
        sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadUnregisterTask", reinterpret_cast<void**>(&p_bgft_unreg));

        sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadGetProgress", reinterpret_cast<void**>(&p_bgft_progress));
        if (!p_bgft_progress) {
            sceKernelDlsym(bgft_mod, "sceBgftServiceIntDownloadGetProgress", reinterpret_cast<void**>(&p_bgft_progress));
        }
        sceKernelDlsym(bgft_mod, "sceBgftServiceDownloadFindTaskByContentId", reinterpret_cast<void**>(&p_bgft_find));

        if (p_bgft_init && p_bgft_start && p_bgft_progress) {
            g_bgft_heap = std::malloc(BGFT_HEAP_SIZE);
            if (g_bgft_heap) {
                std::memset(g_bgft_heap, 0, BGFT_HEAP_SIZE);
                BgftInitParams params{};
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

int32_t content_type_to_subtype(uint32_t content_type) {
    switch (content_type) {
        case 0x1B: return BGFT_SUB_TYPE_GAME_AC;
        case 0x1C: return BGFT_SUB_TYPE_GAME_LICENSE;
        case 0x1E: return BGFT_SUB_TYPE_GAME_PATCH;
        default:   return BGFT_SUB_TYPE_GAME;
    }
}

#else
// ---------------------------------------------------------------------------
// Host Linux BGFT Streaming Simulator
// Actually fetches manifest JSON and streams the PKG piece URL over HTTP
// (supporting HTTP 206 Range pause/resume) in memory with ZERO disk writes!
// ---------------------------------------------------------------------------
struct SimBgftTask {
    int32_t id = -1;
    std::string content_id;
    std::string manifest_url;
    std::string piece_url;
    std::atomic<bool> paused{false};
    std::atomic<bool> canceled{false};
    std::atomic<bool> completed{false};
    std::atomic<int32_t> error_code{0};
    std::atomic<uint64_t> transferred{0};
    std::atomic<uint64_t> total{0};
    std::thread worker;
};

std::mutex g_sim_mtx;
int32_t g_sim_next_id = 100;
std::unordered_map<int32_t, std::shared_ptr<SimBgftTask>> g_sim_tasks;

size_t sim_str_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

struct SimStreamCtx {
    SimBgftTask* task = nullptr;
    CURL* curl = nullptr;
    uint64_t start_offset = 0;
    bool checked_magic = false;
    bool checked_code = false;
    bool bad_magic = false;
    bool http_err = false;
    uint8_t first_bytes[4]{};
    size_t first_len = 0;
};

size_t sim_pkg_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<SimStreamCtx*>(userdata);
    size_t bytes = size * nmemb;
    if (ctx->task->canceled.load() || ctx->task->paused.load()) {
        return 0;
    }

    if (!ctx->checked_code) {
        ctx->checked_code = true;
        long code = 0;
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &code);
        if (code >= 400) {
            ctx->http_err = true;
            return 0;
        }
        if (ctx->start_offset > 0 && code == 200) {
            // Server ignored Range: reset counter
            ctx->task->transferred.store(0);
            ctx->start_offset = 0;
        }
    }

    if (ctx->start_offset == 0 && !ctx->checked_magic) {
        size_t need = 4 - ctx->first_len;
        size_t take = std::min(bytes, need);
        std::memcpy(ctx->first_bytes + ctx->first_len, ptr, take);
        ctx->first_len += take;
        if (ctx->first_len == 4) {
            ctx->checked_magic = true;
            if (ctx->first_bytes[0] != 0x7F || ctx->first_bytes[1] != 'C' ||
                ctx->first_bytes[2] != 'N'  || ctx->first_bytes[3] != 'T') {
                ctx->bad_magic = true;
                return 0;
            }
        }
    }

    ctx->task->transferred.fetch_add(bytes);
    return bytes;
}

int sim_xfer_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<SimStreamCtx*>(clientp);
    if (ctx->task->canceled.load() || ctx->task->paused.load()) return 1;
    return 0;
}

void run_sim_bgft_worker(std::shared_ptr<SimBgftTask> task) {
    // 1. Fetch BGFT JSON manifest over HTTP (exact same flow as real PS4 SceBgft!)
    std::string manifest_body;
    {
        CURL* c = curl_easy_init();
        if (!c) {
            task->error_code.store(-1);
            return;
        }
        curl_easy_setopt(c, CURLOPT_URL, task->manifest_url.c_str());
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sim_str_write_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &manifest_body);
        CURLcode rc = curl_easy_perform(c);
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_easy_cleanup(c);
        if (rc != CURLE_OK || code < 200 || code >= 300) {
            task->error_code.store(static_cast<int32_t>(0x80990033));
            return;
        }
    }

    try {
        auto j = nlohmann::json::parse(manifest_body);
        if (!j.contains("pieces") || !j["pieces"].is_array() || j["pieces"].empty()) {
            task->error_code.store(static_cast<int32_t>(0x80990034));
            return;
        }
        task->piece_url = j["pieces"][0].value("url", "");
        uint64_t orig_sz = j.value("originalFileSize", 0ULL);
        if (orig_sz > 0) task->total.store(orig_sz);
        if (task->piece_url.empty()) {
            task->error_code.store(static_cast<int32_t>(0x80990034));
            return;
        }
    } catch (...) {
        task->error_code.store(static_cast<int32_t>(0x80990034));
        return;
    }

    // 2. Stream PKG piece directly into RAM (with full pause/resume HTTP Range loop!)
    while (!task->canceled.load()) {
        if (task->paused.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            continue;
        }

        uint64_t offset = task->transferred.load();
        uint64_t total = task->total.load();
        if (total > 0 && offset >= total) {
            task->completed.store(true);
            return;
        }

        SimStreamCtx ctx;
        ctx.task = task.get();
        ctx.start_offset = offset;

        CURL* c = curl_easy_init();
        if (!c) {
            task->error_code.store(-1);
            return;
        }
        ctx.curl = c;

        curl_easy_setopt(c, CURLOPT_URL, task->piece_url.c_str());
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sim_pkg_write_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &ctx);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, sim_xfer_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);
        if (offset > 0) {
            curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(offset));
        }

        CURLcode rc = curl_easy_perform(c);
        long http_code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http_code);
        curl_easy_cleanup(c);

        if (task->canceled.load()) return;
        if (task->paused.load()) continue; // Paused mid-stream; loop waits for resume!

        if (ctx.bad_magic) {
            task->error_code.store(static_cast<int32_t>(0x80990055));
            return;
        }
        if (rc == CURLE_OK && http_code >= 200 && http_code < 300) {
            if (task->total.load() == 0) {
                task->total.store(task->transferred.load());
            }
            task->completed.store(true);
            return;
        }
        task->error_code.store(http_code >= 400 ? static_cast<int32_t>(http_code) : static_cast<int32_t>(0x80990033));
        return;
    }
}

void shutdown_sim_tasks() {
    std::vector<std::shared_ptr<SimBgftTask>> all;
    {
        std::lock_guard<std::mutex> lk(g_sim_mtx);
        for (auto& [id, ptr] : g_sim_tasks) {
            ptr->canceled.store(true);
            all.push_back(ptr);
        }
        g_sim_tasks.clear();
    }
    for (auto& t : all) {
        if (t->worker.joinable()) t->worker.join();
    }
}
#endif

} // namespace

bool init() {
#if defined(__PS4__) || defined(__ORBIS__)
    if (!g_net_ready) {
        g_net_ready = true;
        sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
        sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NETCTL);
        sceNetInit();
        sceNetCtlInit();
    }
    // Load UserService + AppInstUtil + BGFT on the main thread at startup (never on a tiny worker stack)
    ensure_installer_modules_loaded();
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
#else
    shutdown_sim_tasks();
#endif
}

PkgMetadata parse_pkg_header(const uint8_t* hdr, size_t len, uint64_t fallback_total_size) {
    PkgMetadata meta;
    meta.actual_file_size = fallback_total_size;
    if (!hdr || len < 0x100) {
        meta.error = "File too small to be a valid PS4 PKG";
        return meta;
    }

    // Standard PS4 PKG magic: 0x7F 'C' 'N' 'T'
    if (hdr[0] != 0x7F || hdr[1] != 'C' || hdr[2] != 'N' || hdr[3] != 'T') {
        meta.error = "Invalid PKG magic (expected 0x7F CNT)";
        return meta;
    }

    // Real PS4 PKG package_size is at offset 0x430 (uint64 BE)
    uint64_t pkg_size = 0;
    if (len >= 0x438) {
        pkg_size = read_be64(hdr + 0x430);
    }
    if (pkg_size == 0 && fallback_total_size > 0) {
        pkg_size = fallback_total_size;
    }
    meta.header_pkg_size = pkg_size;

    // 36-char ASCII Content ID at offset 0x40
    char cid[37]{};
    std::memcpy(cid, hdr + 0x40, 36);
    cid[36] = '\0';
    meta.content_id = std::string(cid);
    while (!meta.content_id.empty() &&
           (meta.content_id.back() == ' ' || meta.content_id.back() == '\0')) {
        meta.content_id.pop_back();
    }

    if (meta.content_id.size() >= 16 && meta.content_id[6] == '-') {
        meta.title_id = meta.content_id.substr(7, 9);
    } else if (meta.content_id.size() >= 9) {
        meta.title_id = meta.content_id.substr(0, 9);
    }

    // Content type at offset 0x74 (uint32 BE) & flags at 0x78 (uint32 BE)
    meta.content_type = read_be32(hdr + 0x74);
    meta.content_flags = read_be32(hdr + 0x78);

    // Patch flag bits (from flatz PS4 RPI)
    constexpr uint32_t kPatchFlagsMask = 0x00100000U | 0x40000000U | 0x41000000U | 0x60000000U;
    meta.is_patch = (meta.content_type == 0x1E) || ((meta.content_flags & kPatchFlagsMask) != 0);

    switch (meta.content_type) {
        case 0x1B: meta.package_type_str = "PS4AC"; break; // Add-on / DLC / Theme
        case 0x1C: meta.package_type_str = "PS4AL"; break; // License
        case 0x1E: meta.package_type_str = "PS4DP"; break; // Delta Patch
        default:   meta.package_type_str = "PS4GD"; break; // Game / Homebrew App / Patch
    }

    // 32-byte package digest at offset 0xFE0..0xFFF
    if (len >= 0x1000) {
        meta.digest_hex = bytes_to_hex(hdr + 0xFE0, 32);
    } else {
        meta.digest_hex = std::string(64, '0');
    }

    meta.valid = !meta.content_id.empty();
    if (!meta.valid) {
        meta.error = "Missing Content ID in PKG header";
    }
    return meta;
}

PkgMetadata inspect_pkg(const std::string& pkg_path) {
    PkgMetadata meta;
    struct stat st{};
    if (stat(pkg_path.c_str(), &st) != 0) {
        meta.error = "File not found";
        return meta;
    }
    uint64_t fsize = static_cast<uint64_t>(st.st_size);
    if (fsize < 0x100) {
        meta.error = "File too small to be a valid PS4 PKG";
        return meta;
    }

    std::ifstream ifs(pkg_path, std::ios::binary);
    if (!ifs.is_open()) {
        meta.error = "Failed to open PKG file";
        return meta;
    }

    std::vector<uint8_t> hdr(std::min<size_t>(static_cast<size_t>(fsize), 0x1000));
    ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    size_t got = static_cast<size_t>(ifs.gcount());
    meta = parse_pkg_header(hdr.data(), got, fsize);
    if (!meta.valid) return meta;

    // Try extracting TITLE and APP_VER from embedded param.sfo (entry ID 0x1000)
    if (got >= 0x20) {
        uint32_t entry_count = read_be32(hdr.data() + 0x10);
        uint32_t table_off = read_be32(hdr.data() + 0x18);
        if (entry_count > 0 && entry_count <= 2048 && table_off >= 0x1000 &&
            static_cast<uint64_t>(table_off) + static_cast<uint64_t>(entry_count) * 0x20ULL <= fsize) {
            std::vector<uint8_t> tbl(static_cast<size_t>(entry_count) * 0x20);
            ifs.seekg(static_cast<std::streamoff>(table_off), std::ios::beg);
            ifs.read(reinterpret_cast<char*>(tbl.data()), static_cast<std::streamsize>(tbl.size()));
            if (static_cast<size_t>(ifs.gcount()) == tbl.size()) {
                for (uint32_t i = 0; i < entry_count; ++i) {
                    const uint8_t* e = tbl.data() + static_cast<size_t>(i) * 0x20;
                    uint32_t eid = read_be32(e + 0x00);
                    uint32_t eoff = read_be32(e + 0x10);
                    uint32_t esz = read_be32(e + 0x14);
                    if (eid == 0x1000 && esz >= 0x14 && esz <= 256 * 1024 &&
                        static_cast<uint64_t>(eoff) + esz <= fsize) {
                        std::vector<uint8_t> sfo(esz);
                        ifs.seekg(static_cast<std::streamoff>(eoff), std::ios::beg);
                        ifs.read(reinterpret_cast<char*>(sfo.data()), static_cast<std::streamsize>(esz));
                        if (static_cast<size_t>(ifs.gcount()) == esz) {
                            parse_param_sfo_bytes(sfo.data(), sfo.size(), meta.title, meta.app_ver);
                        }
                        break;
                    }
                }
            }
        }
    }

    // Fallback on PS4: check /user/appmeta/<TITLE_ID>/param.sfo if embedded SFO wasn't readable
    if (meta.title.empty() && !meta.title_id.empty()) {
        std::string meta_sfo = "/user/appmeta/" + meta.title_id + "/param.sfo";
        std::ifstream sifs(meta_sfo, std::ios::binary);
        if (sifs.is_open()) {
            std::vector<uint8_t> buf((std::istreambuf_iterator<char>(sifs)), std::istreambuf_iterator<char>());
            if (!buf.empty()) {
                parse_param_sfo_bytes(buf.data(), buf.size(), meta.title, meta.app_ver);
            }
        }
    }

    return meta;
}

PkgMetadata probe_remote_pkg(
    const std::string& url,
    const std::map<std::string, std::string>& custom_headers
) {
    PkgMetadata meta;
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        meta.error = "Invalid HTTP/HTTPS PKG URL";
        return meta;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        meta.error = "curl_easy_init failed";
        return meta;
    }

    ProbeCurlCtx ctx;
    ctx.curl = curl;
    ctx.buf.reserve(0x1000);

    struct curl_slist* hdr_list = nullptr;
    bool has_ua = false;
    for (const auto& [k, v] : custom_headers) {
        if (k.empty() || v.empty()) continue;
        std::string lk = to_lower_str(k);
        if (lk == "range") continue;
        if (lk == "user-agent") has_ua = true;
        std::string h = k + ": " + v;
        hdr_list = curl_slist_append(hdr_list, h.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-4095");
    if (!has_ua) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "PS4-PKG-Store/2.0 (OpenOrbis)");
    }
    if (hdr_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
    }
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, probe_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, probe_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);

    CURLcode res = curl_easy_perform(curl);

    long final_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &final_code);
    const char* eff_url = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff_url);
    std::string resolved_url = (eff_url && eff_url[0] != '\0') ? std::string(eff_url) : url;

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);

    if (final_code >= 400 || ctx.http_error) {
        meta.error = "HTTP " + std::to_string(final_code > 0 ? final_code : ctx.http_code);
        return meta;
    }

    if (res != CURLE_OK && !ctx.got_enough) {
        meta.error = std::string("Network error: ") + curl_easy_strerror(res);
        return meta;
    }

    if (ctx.content_type.find("text/html") != std::string::npos) {
        meta.error = "URL returned HTML page instead of direct .pkg file";
        return meta;
    }

    meta = parse_pkg_header(ctx.buf.data(), ctx.buf.size(), ctx.total_size);
    meta.final_url = resolved_url;
    meta.supports_range = ctx.supports_range;
    if (meta.valid && meta.effective_size() == 0) {
        meta.error = "Could not determine PKG file size";
        meta.valid = false;
    }
    return meta;
}

StreamInstallResult register_and_start_stream(
    const PkgMetadata& meta,
    const std::string& manifest_url,
    const std::string& display_title,
    const std::string& icon_path
) {
    StreamInstallResult res;
    if (!meta.valid || manifest_url.empty()) {
        res.ok = false;
        res.error_code = -1;
        res.message = "Invalid PKG metadata or manifest URL";
        return res;
    }

    std::string title = display_title.empty() ? meta.title_id : display_title;

#if defined(__PS4__) || defined(__ORBIS__)
    init();
    ensure_installer_modules_loaded();

    if (!g_bgft_ready || !p_bgft_reg_url || !p_bgft_start) {
        res.ok = false;
        res.error_code = -2;
        res.message = "PS4 BGFT service unavailable (enable GoldHEN/HEN)";
        return res;
    }

    int32_t user_id = 0;
    if (sceUserServiceGetForegroundUser(&user_id) != 0) {
        user_id = 0x10000000;
    }

    auto try_register = [&](uint32_t opt_flags, BgftTaskId& out_id) -> int32_t {
        BgftDownloadParam params{};
        params.userId = user_id;
        params.entitlementType = 5;
        params.id = meta.content_id.c_str();
        params.contentUrl = manifest_url.c_str();
        params.contentExUrl = nullptr;
        params.contentName = title.c_str();
        params.iconPath = icon_path.empty() ? "" : icon_path.c_str();
        params.skuId = nullptr;
        params.option = opt_flags;
        params.playgoScenarioId = "0";
        params.releaseDate = nullptr;
        params.packageType = meta.package_type_str.c_str();
        params.packageSubType = "";
        params.packageSize = meta.effective_size();

        out_id = -1;
        if (meta.is_patch && p_bgft_reg_patch) {
            return p_bgft_reg_patch(&params, &out_id);
        }
        return p_bgft_reg_url(&params, &out_id);
    };

    // Clear any stale/duplicate BGFT task for the same Content ID before registering
    if (p_bgft_find) {
        BgftTaskId old_tid = -1;
        if (p_bgft_find(meta.content_id.c_str(), content_type_to_subtype(meta.content_type), &old_tid) == 0 && old_tid >= 0) {
            if (p_bgft_stop) p_bgft_stop(old_tid);
            if (p_bgft_unreg) p_bgft_unreg(old_tid);
        }
    }

    BgftTaskId task_id = -1;
    uint32_t base_opts = BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM | BGFT_TASK_OPT_FORCE_UPDATE;
    int32_t rc = try_register(base_opts, task_id);

    if (rc == BGFT_ERR_ALREADY_INSTALLED) {
        // Seamlessly remove ONLY the conflicting old patch/DLC/app binary (save data is NEVER touched)
        // so installing a newer version or update never requires manually deleting the old one!
        if (meta.is_patch && g_appinst_ready && p_appinst_uninst_pat && !meta.title_id.empty()) {
            p_appinst_uninst_pat(meta.title_id.c_str());
            rc = try_register(base_opts, task_id);
        } else if (meta.content_type == 0x1B && g_appinst_ready && p_appinst_uninst_ac &&
                   meta.content_id.size() >= 36 && !meta.title_id.empty()) {
            std::string label = meta.content_id.substr(20, 16);
            p_appinst_uninst_ac(meta.title_id.c_str(), label.c_str());
            rc = try_register(base_opts, task_id);
        } else if (!meta.is_patch && g_appinst_ready && p_appinst_uninst &&
                   !meta.title_id.empty() && meta.title_id != "PKGS00001") {
            p_appinst_uninst(meta.title_id.c_str());
            rc = try_register(base_opts, task_id);
        }

        if (rc == BGFT_ERR_ALREADY_INSTALLED) {
            res.ok = true;
            res.already_installed = true;
            res.task_id = -1;
            res.message = "Already installed: " + meta.title_id;
            return res;
        }
    }

    if (rc != 0 || task_id < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "BGFT register error: 0x%08X", static_cast<uint32_t>(rc));
        res.ok = false;
        res.error_code = rc;
        res.message = buf;
        return res;
    }

    rc = p_bgft_start(task_id);
    if (rc != 0) {
        if (p_bgft_unreg) p_bgft_unreg(task_id);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "BGFT start error: 0x%08X", static_cast<uint32_t>(rc));
        res.ok = false;
        res.error_code = rc;
        res.message = buf;
        return res;
    }

    notify_system("Stream-Installing: " + title);
    res.ok = true;
    res.task_id = task_id;
    res.message = "Streaming & installing via BGFT";
    return res;
#else
    auto task = std::make_shared<SimBgftTask>();
    task->content_id = meta.content_id;
    task->manifest_url = manifest_url;
    task->total.store(meta.effective_size());

    int32_t tid = -1;
    {
        std::lock_guard<std::mutex> lk(g_sim_mtx);
        tid = g_sim_next_id++;
        task->id = tid;
        g_sim_tasks[tid] = task;
    }

    task->worker = std::thread(run_sim_bgft_worker, task);

    res.ok = true;
    res.task_id = tid;
    res.message = "Simulated BGFT stream started";
    return res;
#endif
}

StreamProgress get_stream_progress(int32_t task_id) {
    StreamProgress sp;
    if (task_id < 0) return sp;

#if defined(__PS4__) || defined(__ORBIS__)
    if (!g_bgft_ready || !p_bgft_progress) return sp;
    BgftTaskProgress prog{};
    int32_t rc = p_bgft_progress(task_id, &prog);
    if (rc != 0) {
        sp.found = false;
        return sp;
    }
    sp.found = true;
    sp.error_code = prog.errorResult;
    sp.transferred = prog.transferredTotal > 0 ? prog.transferredTotal : prog.transferred;
    sp.total = prog.lengthTotal > 0 ? prog.lengthTotal : prog.length;
    sp.preparing_percent = prog.preparingPercent;
    sp.local_copy_percent = prog.localCopyPercent;
    sp.rest_sec = prog.restSecTotal > 0 ? prog.restSecTotal : prog.restSec;
    if (sp.error_code == 0 && sp.total > 0 && sp.transferred >= sp.total &&
        (sp.local_copy_percent == 0 || sp.local_copy_percent >= 100)) {
        // Note: BGFT may still stay active briefly while finalizing; caller handles completion cleanly.
    }
    return sp;
#else
    std::lock_guard<std::mutex> lk(g_sim_mtx);
    auto it = g_sim_tasks.find(task_id);
    if (it == g_sim_tasks.end()) {
        sp.found = false;
        return sp;
    }
    auto& t = it->second;
    sp.found = true;
    sp.completed = t->completed.load();
    sp.paused = t->paused.load();
    sp.error_code = t->error_code.load();
    sp.transferred = t->transferred.load();
    sp.total = t->total.load();
    return sp;
#endif
}

bool pause_stream(int32_t task_id) {
    if (task_id < 0) return false;
#if defined(__PS4__) || defined(__ORBIS__)
    if (!g_bgft_ready || !p_bgft_pause) return false;
    return p_bgft_pause(task_id) == 0;
#else
    std::lock_guard<std::mutex> lk(g_sim_mtx);
    auto it = g_sim_tasks.find(task_id);
    if (it == g_sim_tasks.end()) return false;
    it->second->paused.store(true);
    return true;
#endif
}

bool resume_stream(int32_t task_id) {
    if (task_id < 0) return false;
#if defined(__PS4__) || defined(__ORBIS__)
    if (!g_bgft_ready || !p_bgft_resume) return false;
    return p_bgft_resume(task_id) == 0;
#else
    std::lock_guard<std::mutex> lk(g_sim_mtx);
    auto it = g_sim_tasks.find(task_id);
    if (it == g_sim_tasks.end()) return false;
    it->second->paused.store(false);
    return true;
#endif
}

bool cancel_stream(int32_t task_id) {
    if (task_id < 0) return false;
#if defined(__PS4__) || defined(__ORBIS__)
    if (!g_bgft_ready) return false;
    bool ok = false;
    if (p_bgft_stop) ok = (p_bgft_stop(task_id) == 0) || ok;
    if (p_bgft_unreg) ok = (p_bgft_unreg(task_id) == 0) || ok;
    return ok;
#else
    std::shared_ptr<SimBgftTask> task;
    {
        std::lock_guard<std::mutex> lk(g_sim_mtx);
        auto it = g_sim_tasks.find(task_id);
        if (it == g_sim_tasks.end()) return false;
        task = it->second;
        task->canceled.store(true);
        g_sim_tasks.erase(it);
    }
    if (task && task->worker.joinable()) {
        task->worker.join();
    }
    return true;
#endif
}

int32_t find_active_stream_task(const std::string& content_id, uint32_t content_type) {
    if (content_id.empty()) return -1;
#if defined(__PS4__) || defined(__ORBIS__)
    init();
    ensure_installer_modules_loaded();
    if (!g_bgft_ready || !p_bgft_find) return -1;
    BgftTaskId tid = -1;
    int32_t rc = p_bgft_find(content_id.c_str(), content_type_to_subtype(content_type), &tid);
    return (rc == 0 && tid >= 0) ? tid : -1;
#else
    std::lock_guard<std::mutex> lk(g_sim_mtx);
    for (const auto& [id, ptr] : g_sim_tasks) {
        if (ptr->content_id == content_id && !ptr->canceled.load() && !ptr->completed.load()) {
            return id;
        }
    }
    return -1;
#endif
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

    // Prefer native BGFT local storage registration (supports progress & XMB integration)
    if (g_bgft_ready && p_bgft_reg_storage && p_bgft_start && p_bgft_progress) {
        BgftDownloadParamEx param_ex{};
        param_ex.params.userId = user_id;
        param_ex.params.entitlementType = 5;
        param_ex.params.id = meta.content_id.c_str();
        param_ex.params.contentUrl = pkg_path.c_str();
        param_ex.params.contentName = title.c_str();
        param_ex.params.iconPath = icon_path.empty() ? "" : icon_path.c_str();
        param_ex.params.skuId = "";
        param_ex.params.option = BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM | BGFT_TASK_OPT_FORCE_UPDATE;
        param_ex.params.playgoScenarioId = "0";
        param_ex.params.releaseDate = "";
        param_ex.params.packageType = meta.package_type_str.c_str();
        param_ex.params.packageSubType = "";
        param_ex.params.packageSize = meta.effective_size();
        param_ex.slot = 0;

        BgftTaskId task_id = -1;
        int32_t rc = p_bgft_reg_storage(&param_ex, &task_id);
        if (rc == 0 && task_id >= 0) {
            rc = p_bgft_start(task_id);
            if (rc == 0) {
                notify_system("Installing: " + title);
                for (int ticks = 0; ticks < 3600; ++ticks) {
                    BgftTaskProgress prog{};
                    int32_t prc = p_bgft_progress(task_id, &prog);
                    if (prc != 0) {
                        if (progress_cb) progress_cb(100);
                        break;
                    }
                    if (prog.errorResult != 0) {
                        res.ok = false;
                        res.error_code = prog.errorResult;
                        char buf[64];
                        std::snprintf(buf, sizeof(buf), "BGFT install error: 0x%08X", static_cast<uint32_t>(prog.errorResult));
                        res.message = buf;
                        return res;
                    }
                    int pct = 10;
                    if (prog.localCopyPercent > 0) {
                        pct = prog.localCopyPercent;
                    } else if (prog.lengthTotal > 0) {
                        pct = static_cast<int>((prog.transferredTotal * 100ULL) / prog.lengthTotal);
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
        std::snprintf(buf, sizeof(buf), "AppInstUtil error: 0x%08X", static_cast<uint32_t>(rc));
        res.message = buf;
        return res;
    }

    res.ok = false;
    res.error_code = -2;
    res.message = "PS4 installer services unavailable (enable HEN/GoldHEN)";
    return res;
#else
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
