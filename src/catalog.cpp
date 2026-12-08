#include "catalog.hpp"
#include "config.hpp"
#include "../third_party/json.hpp"

#include <algorithm>
#include <curl/curl.h>
#include <fstream>
#include <set>

using json = nlohmann::json;

namespace {

size_t curl_write_str(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    size_t total = size * nmemb;
    // Cap catalog JSON at 16 MB for safety on PS4 RAM
    if (out->size() + total > 16 * 1024 * 1024) {
        return 0;
    }
    out->append(ptr, total);
    return total;
}

std::string pick_str(const json& obj, std::initializer_list<const char*> keys, const std::string& fallback = "") {
    for (const char* k : keys) {
        auto it = obj.find(k);
        if (it != obj.end() && it->is_string()) {
            std::string v = it->get<std::string>();
            if (!v.empty()) return v;
        }
    }
    return fallback;
}

uint64_t pick_u64(const json& obj, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        auto it = obj.find(k);
        if (it == obj.end()) continue;
        if (it->is_number_unsigned()) return it->get<uint64_t>();
        if (it->is_number_integer() && it->get<int64_t>() > 0) return static_cast<uint64_t>(it->get<int64_t>());
        if (it->is_string()) {
            try {
                return std::stoull(it->get<std::string>());
            } catch (...) {}
        }
    }
    return 0;
}

} // namespace

CatalogManager::CatalogManager(const std::string& data_dir)
    : data_dir_(data_dir) {
    items_ = builtin_homebrew_items();
    active_name_ = "PS4 Homebrew Catalog";
}

CatalogManager::~CatalogManager() {
    stop();
}

void CatalogManager::stop() {
    stop_flag_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
}

std::vector<CatalogItem> CatalogManager::builtin_homebrew_items() {
    return {
        {
            "apollo-ps4",
            "Apollo Save Tool",
            "أبولو لإدارة التخزينات",
            "APOL00004",
            "v1.8.0",
            "Tools",
            "bucanero",
            "Manage, backup, decrypt, resign, and download PS4 save-game files directly on your console.",
            "أداة احترافية لنسخ وفك تشفير وتوقيع وإدارة ملفات حفظ الألعاب على PS4 مباشرة بدون كمبيوتر.",
            "https://github.com/bucanero/apollo-ps4/releases/latest/download/apollo-ps4.pkg",
            "",
            45 * 1024 * 1024ULL,
            "45.0 MB"
        },
        {
            "goldhen-cheats",
            "GoldHEN Cheat Manager",
            "مدير شفرات GoldHEN",
            "CUSA00100",
            "v1.2.0",
            "Tools",
            "bucanero",
            "Download, update, and manage GoldHEN cheat databases and patches directly on PS4.",
            "تحميل وتحديث وإدارة قواعد بيانات الشفرات والتعديلات لـ GoldHEN مباشرة من الجهاز.",
            "https://github.com/GoldHEN/GoldHEN_Cheat_Manager/releases/latest/download/GoldHEN_Cheat_Manager.pkg",
            "",
            32 * 1024 * 1024ULL,
            "32.0 MB"
        },
        {
            "itemzflow",
            "Itemzflow Game Manager",
            "مدير الألعاب Itemzflow",
            "ITEM00001",
            "v1.12",
            "Apps",
            "LightningMods",
            "Modern open-source PS4 game launcher, dumper, file manager, and custom cover manager.",
            "واجهة تشغيل وإدارة ألعاب PS4 مفتوحة المصدر مع إدارة الملفات والأغلفة وتصدير الألعاب.",
            "https://github.com/LightningMods/Itemzflow/releases/latest/download/Itemzflow.pkg",
            "",
            96 * 1024 * 1024ULL,
            "96.0 MB"
        },
        {
            "hb-store",
            "Homebrew Store (PKG-Zone)",
            "متجر الهومبرو HB-Store",
            "NPXS39041",
            "v2.05",
            "Apps",
            "LightningMods",
            "Community Homebrew Store for downloading open-source PS4 utilities, games, and emulators.",
            "متجر المجتمع الرسمي لتحميل تطبيقات وأدوات ومحاكيات الـ PS4 مفتوحة المصدر.",
            "https://pkg-zone.com/Store-R2.pkg",
            "",
            78 * 1024 * 1024ULL,
            "78.0 MB"
        },
        {
            "pkgi-ps4",
            "PKGi PS4 Client",
            "عميل PKGi للـ PS4",
            "PKGI00001",
            "v1.0.2",
            "Tools",
            "bucanero",
            "Lightweight open-source package downloader supporting custom user-configured feeds.",
            "عميل خفيف مفتوح المصدر لتحميل الحزم من قوائم ومصادر يضيفها المستخدم.",
            "https://github.com/bucanero/pkgi-ps4/releases/latest/download/pkgi-ps4.pkg",
            "",
            18 * 1024 * 1024ULL,
            "18.0 MB"
        },
        {
            "orbis-toolbox",
            "PS4 Temperature & FPS HUD",
            "مراقب الحرارة والأداء",
            "ORBS00012",
            "v1.1.0",
            "Tools",
            "OpenOrbis",
            "System diagnostics utility for checking PS4 APU temperatures, fan profile, and storage health.",
            "أداة فحص النظام لمراقبة حرارة المعالج وسرعة المروحة وحالة القرص الداخلي.",
            "https://github.com/bucanero/apollo-ps4/releases/latest/download/apollo-ps4.pkg",
            "",
            14 * 1024 * 1024ULL,
            "14.0 MB"
        },
        {
            "retro-emulation",
            "Retro Classic Emulation Core",
            "محاكي الألعاب الكلاسيكية",
            "RTRC00001",
            "v1.18",
            "Emulators",
            "Libretro",
            "Multi-system classic homebrew emulator frontend with DualShock 4 mapping and shaders.",
            "واجهة محاكاة للأجهزة الكلاسيكية بدعم كامل ليد DualShock 4 وفلاتر العرض.",
            "https://pkg-zone.com/Store-R2.pkg",
            "",
            210 * 1024 * 1024ULL,
            "210.0 MB"
        },
        {
            "media-player-hb",
            "PS4 Media & Stream Player",
            "مشغل الوسائط والبث",
            "MPLY00007",
            "v2.4.0",
            "Media",
            "OpenSource",
            "Play local MKV/MP4 media and LAN network streams directly on PS4 with Arabic subtitles.",
            "تشغيل ملفات الفيديو المحلية وبث الشبكة المنزلية على PS4 مع دعم الترجمة العربية.",
            "https://pkg-zone.com/Store-R2.pkg",
            "",
            54 * 1024 * 1024ULL,
            "54.0 MB"
        }
    };
}

bool CatalogManager::parse_json(const std::string& json_text, std::vector<CatalogItem>& out_items, std::string& out_error) {
    out_items.clear();
    out_error.clear();
    try {
        json root = json::parse(json_text);
        const json* arr = nullptr;
        if (root.is_array()) {
            arr = &root;
        } else if (root.is_object()) {
            if (root.contains("packages") && root["packages"].is_array()) arr = &root["packages"];
            else if (root.contains("items") && root["items"].is_array()) arr = &root["items"];
            else if (root.contains("games") && root["games"].is_array()) arr = &root["games"];
            else if (root.contains("data") && root["data"].is_array()) arr = &root["data"];
        }

        if (!arr) {
            out_error = "JSON catalog must contain a 'packages' or 'items' array";
            return false;
        }

        int idx = 0;
        for (const auto& entry : *arr) {
            if (!entry.is_object()) continue;
            std::string url = pick_str(entry, {"pkg_url", "package", "download_url", "url", "pkg"});
            if (url.empty()) continue;

            CatalogItem item;
            item.id = pick_str(entry, {"id", "pid", "slug"}, "pkg_" + std::to_string(++idx));
            item.title = pick_str(entry, {"title", "name", "app_name"}, "Untitled PKG");
            item.title_ar = pick_str(entry, {"title_ar", "name_ar", "arabic_title"});
            item.title_id = pick_str(entry, {"title_id", "tid", "cusa", "content_id"}, "BREW00000");
            if (item.title_id.size() > 16) {
                // Extract 9-char Title ID if full 36-char Content ID was supplied
                if (item.title_id.size() >= 16 && item.title_id[6] == '-') {
                    item.title_id = item.title_id.substr(7, 9);
                }
            }
            item.version = pick_str(entry, {"version", "ver", "app_ver"}, "v1.00");
            item.category = pick_str(entry, {"category", "type", "apptype", "AppType"}, "Apps");
            item.author = pick_str(entry, {"author", "publisher", "developer"}, "Community");
            item.description = pick_str(entry, {"description", "desc", "summary"}, "Direct PS4 PKG package.");
            item.description_ar = pick_str(entry, {"description_ar", "desc_ar"});
            item.pkg_url = url;
            item.icon_url = pick_str(entry, {"icon_url", "image", "cover", "icon", "poster"});
            item.size_bytes = pick_u64(entry, {"size_bytes", "size", "pkg_size"});
            item.size_label = pick_str(entry, {"size_label", "Size", "size_str"});
            if (item.size_label.empty()) {
                item.size_label = item.size_bytes > 0 ? config::format_bytes(item.size_bytes) : "PKG";
            }
            out_items.push_back(std::move(item));
        }
        return !out_items.empty();
    } catch (const std::exception& ex) {
        out_error = ex.what();
        return false;
    }
}

void CatalogManager::fetch_async(const std::string& source_url, const std::string& source_name) {
    if (stop_flag_.load() || loading_.exchange(true)) {
        return; // already loading or stopping
    }
    worker_.start([this, source_url, source_name]() {
        worker_fetch(source_url, source_name);
    });
}

void CatalogManager::worker_fetch(std::string source_url, std::string source_name) {
    if (source_url.empty() || source_url == "builtin://homebrew") {
        std::lock_guard<std::mutex> lk(mtx_);
        items_ = builtin_homebrew_items();
        active_name_ = source_name.empty() ? "PS4 Homebrew Catalog" : source_name;
        status_msg_ = "Loaded built-in open-source catalog";
        loading_.store(false);
        return;
    }

    auto xfer_abort_cb = [](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
        auto* flag = static_cast<std::atomic<bool>*>(p);
        return (flag && flag->load()) ? 1 : 0;
    };

    std::string body;
    CURL* curl = curl_easy_init();
    long http_code = 0;
    CURLcode res = CURLE_FAILED_INIT;
    if (curl) {
        curl_easy_setopt(curl, CURLOPT_URL, source_url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "PS4-PKG-Store/1.6.3 (OpenOrbis)");
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, static_cast<int(*)(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)>(xfer_abort_cb));
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stop_flag_);
        res = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        curl_easy_cleanup(curl);
    }
    if (stop_flag_.load()) {
        loading_.store(false);
        return;
    }

    std::vector<CatalogItem> parsed;
    std::string parse_err;
    if (res == CURLE_OK && http_code >= 200 && http_code < 300 && parse_json(body, parsed, parse_err)) {
        config::atomic_write_file(data_dir_ + "/catalog_cache.json", body);
        std::lock_guard<std::mutex> lk(mtx_);
        items_ = std::move(parsed);
        active_name_ = source_name;
        status_msg_ = "Synced " + std::to_string(items_.size()) + " packages";
        loading_.store(false);
        return;
    }

    // Fallback to cached catalog if offline
    std::ifstream ifs(data_dir_ + "/catalog_cache.json");
    if (ifs.is_open()) {
        std::string cached((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (parse_json(cached, parsed, parse_err)) {
            std::lock_guard<std::mutex> lk(mtx_);
            items_ = std::move(parsed);
            active_name_ = source_name + " (Cached)";
            status_msg_ = "Offline: showing cached catalog";
            loading_.store(false);
            return;
        }
    }

    // Final fallback to built-in catalog so store is never blank
    std::lock_guard<std::mutex> lk(mtx_);
    items_ = builtin_homebrew_items();
    active_name_ = source_name + " (Fallback)";
    status_msg_ = (res != CURLE_OK)
        ? std::string("Network error: ") + curl_easy_strerror(res)
        : (parse_err.empty() ? ("HTTP " + std::to_string(http_code)) : parse_err);
    loading_.store(false);
}

std::string CatalogManager::status_message() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return status_msg_;
}

std::string CatalogManager::active_source_name() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return active_name_;
}

std::vector<CatalogItem> CatalogManager::items_snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return items_;
}

std::vector<std::string> CatalogManager::categories_snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<std::string> cats;
    cats.push_back("All");
    std::set<std::string> seen;
    for (const auto& item : items_) {
        if (!item.category.empty() && seen.insert(item.category).second) {
            cats.push_back(item.category);
        }
    }
    return cats;
}
