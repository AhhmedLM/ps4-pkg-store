#include "updater.hpp"
#include "../third_party/json.hpp"

#include <curl/curl.h>
#include <sstream>
#include <vector>

using json = nlohmann::json;

namespace {

size_t updater_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    size_t total = size * nmemb;
    if (out->size() + total > 2 * 1024 * 1024) return 0;
    out->append(ptr, total);
    return total;
}

std::vector<int> parse_ver_parts(const std::string& v) {
    std::string s = v;
    while (!s.empty() && (s[0] == 'v' || s[0] == 'V' || s[0] == ' ')) {
        s.erase(s.begin());
    }
    std::vector<int> parts;
    std::istringstream iss(s);
    std::string tok;
    while (std::getline(iss, tok, '.')) {
        try {
            parts.push_back(std::stoi(tok));
        } catch (...) {
            parts.push_back(0);
        }
    }
    while (parts.size() < 3) parts.push_back(0);
    return parts;
}

} // namespace

AppUpdater::AppUpdater(std::string current_version, std::string repo)
    : current_version_(std::move(current_version)), repo_(std::move(repo)) {
    info_.current_version = current_version_;
}

AppUpdater::~AppUpdater() {
    stop();
}

void AppUpdater::stop() {
    stop_flag_.store(true);
    worker_.join();
}

int AppUpdater::compare_versions(const std::string& a, const std::string& b) {
    auto pa = parse_ver_parts(a);
    auto pb = parse_ver_parts(b);
    for (size_t i = 0; i < 3; ++i) {
        if (pb[i] > pa[i]) return 1;
        if (pb[i] < pa[i]) return -1;
    }
    return 0;
}

void AppUpdater::check_async() {
    if (stop_flag_.load() || checking_.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        info_.checking = true;
        info_.error.clear();
    }
    worker_.start([this]() { worker_check(); });
}

UpdateInfo AppUpdater::snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return info_;
}

void AppUpdater::worker_check() {
    std::string api_url = "https://api.github.com/repos/" + repo_ + "/releases/latest";
    std::string body;
    long http_code = 0;
    CURLcode res = CURLE_FAILED_INIT;

    auto xfer_abort_cb = [](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
        auto* flag = static_cast<std::atomic<bool>*>(p);
        return (flag && flag->load()) ? 1 : 0;
    };

    CURL* c = curl_easy_init();
    if (c) {
        struct curl_slist* hdrs = nullptr;
        hdrs = curl_slist_append(hdrs, "Accept: application/vnd.github+json");
        curl_easy_setopt(c, CURLOPT_URL, api_url.c_str());
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 12L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "PS4-PKG-Store/1.6.3");
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, updater_write_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, static_cast<int(*)(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)>(xfer_abort_cb));
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &stop_flag_);
        res = curl_easy_perform(c);
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http_code);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(c);
    }
    if (stop_flag_.load()) {
        checking_.store(false);
        return;
    }

    UpdateInfo out;
    out.checked = true;
    out.checking = false;
    out.current_version = current_version_;

    if (res != CURLE_OK) {
        out.error = std::string("Network: ") + curl_easy_strerror(res);
    } else if (http_code == 404) {
        out.latest_version = current_version_;
        out.update_available = false;
    } else if (http_code < 200 || http_code >= 300) {
        out.error = "GitHub HTTP " + std::to_string(http_code);
    } else {
        try {
            json j = json::parse(body);
            std::string tag = j.value("tag_name", "");
            out.latest_version = tag;
            out.release_title = j.value("name", tag);

            // Prefer attached .pkg release asset, fallback to raw dist/PS4_PKG_Store.pkg at that tag
            std::string pkg_url;
            if (j.contains("assets") && j["assets"].is_array()) {
                for (const auto& a : j["assets"]) {
                    std::string name = a.value("name", "");
                    std::string dl = a.value("browser_download_url", "");
                    if (name.size() >= 4 && name.substr(name.size() - 4) == ".pkg" && !dl.empty()) {
                        pkg_url = dl;
                        break;
                    }
                }
            }
            if (pkg_url.empty() && !tag.empty()) {
                pkg_url = "https://github.com/" + repo_ + "/raw/" + tag + "/dist/PS4_PKG_Store.pkg";
            }
            out.download_url = pkg_url;
            out.update_available = !tag.empty() && !pkg_url.empty() && (compare_versions(current_version_, tag) > 0);
        } catch (...) {
            out.error = "Invalid GitHub release JSON";
        }
    }

    {
        std::lock_guard<std::mutex> lk(mtx_);
        info_ = std::move(out);
    }
    checking_.store(false);
}
