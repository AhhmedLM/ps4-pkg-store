#include "lan_share.hpp"
#include "pkg_installer.hpp"
#include "../third_party/json.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

using json = nlohmann::json;

namespace {

int64_t now_epoch_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

bool ends_with_pkg_ci(const std::string& name) {
    if (name.size() < 4) return false;
    std::string ext = name.substr(name.size() - 4);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".pkg";
}

std::string make_item_id(const std::string& path) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : path) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "lan_%012llx", static_cast<unsigned long long>(h & 0xFFFFFFFFFFFFULL));
    return std::string(buf);
}

size_t curl_str_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    size_t total = size * nmemb;
    if (out->size() + total > 4 * 1024 * 1024) return 0;
    out->append(ptr, total);
    return total;
}

bool http_get_json(const std::string& url, std::string& out_body, long& out_code, std::string& out_err) {
    out_body.clear();
    out_code = 0;
    CURL* c = curl_easy_init();
    if (!c) {
        out_err = "curl init failed";
        return false;
    }
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_str_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out_body);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out_code);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        out_err = curl_easy_strerror(rc);
        return false;
    }
    return out_code >= 200 && out_code < 300;
}

bool http_post_json(const std::string& url, const std::string& payload, std::string& out_body, long& out_code, std::string& out_err) {
    out_body.clear();
    out_code = 0;
    CURL* c = curl_easy_init();
    if (!c) {
        out_err = "curl init failed";
        return false;
    }
    struct curl_slist* hdrs = curl_slist_append(nullptr, "Content-Type: application/json");
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_str_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out_body);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out_code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        out_err = curl_easy_strerror(rc);
        return false;
    }
    return out_code >= 200 && out_code < 300;
}

} // namespace

LanShareManager::LanShareManager(AppConfig& cfg, DownloadManager& dl)
    : cfg_(cfg), dl_(dl) {}

LanShareManager::~LanShareManager() {
    stop();
}

void LanShareManager::start(int discovery_port) {
    if (running_.load()) return;
    discovery_port_ = discovery_port;

    if (discovery_port_ > 0) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd >= 0) {
            int yes = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_REUSEPORT
            setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif
            setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(static_cast<uint16_t>(discovery_port_));
            if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                udp_fd_ = fd;
            } else {
                close(fd);
            }
        }
    }

    running_.store(true);
    disc_thread_.start([this]() { discovery_loop(); }, "pkgstore-lan");
}

void LanShareManager::stop() {
    if (!running_.exchange(false)) return;
    if (udp_fd_ >= 0) {
        shutdown(udp_fd_, SHUT_RDWR);
        close(udp_fd_);
        udp_fd_ = -1;
    }
    if (disc_thread_.joinable()) {
        disc_thread_.join();
    }
}

void LanShareManager::add_extra_scan_dir(const std::string& dir) {
    if (dir.empty()) return;
    std::lock_guard<std::mutex> lk(mtx_);
    extra_scan_dirs_.push_back(dir);
}

void LanShareManager::scan_local_pkgs() {
    std::lock_guard<std::mutex> scan_lk(scan_mtx_);
    std::string dl_dir;
    {
        std::lock_guard<std::mutex> clk(config::mutex());
        dl_dir = cfg_.download_dir;
    }

    std::vector<std::string> dirs;
    if (!dl_dir.empty()) dirs.push_back(dl_dir);
    dirs.push_back("/data/pkg");
    dirs.push_back("/mnt/usb0");
    dirs.push_back("/mnt/usb0/ps4_pkg_store");
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& d : extra_scan_dirs_) dirs.push_back(d);
    }

    // Collect actively downloading/installing Title IDs so we never read half-written /user/app PKGs!
    auto tasks_snap = dl_.tasks_snapshot();
    std::vector<std::string> active_tids;
    for (const auto& t : tasks_snap) {
        if ((t.state == TaskState::Downloading || t.state == TaskState::Installing) && !t.title_id.empty()) {
            active_tids.push_back(t.title_id);
        }
    }
    auto is_tid_active = [&](const char* name) -> bool {
        if (!name) return false;
        for (const auto& tid : active_tids) {
            if (tid == name) return true;
        }
        return false;
    };

    std::vector<std::string> candidate_files;
    auto collect_dir = [&](const std::string& dir) {
        DIR* d = opendir(dir.c_str());
        if (!d) return;
        while (struct dirent* ent = readdir(d)) {
            if (ent->d_name[0] == '.') continue;
            std::string name(ent->d_name);
            if (!ends_with_pkg_ci(name)) continue;
            candidate_files.push_back(dir + "/" + name);
        }
        closedir(d);
    };

    for (const auto& d : dirs) {
        collect_dir(d);
    }

    // Scan installed PS4 games, updates, and DLCs (both internal HDD and external extended storage!)
    auto collect_ps4_installed = [&](const std::string& root_dir, const char* pkg_name) {
        DIR* d = opendir(root_dir.c_str());
        if (!d) return;
        while (struct dirent* ent = readdir(d)) {
            if (ent->d_name[0] == '.' || is_tid_active(ent->d_name)) continue;
            std::string p = root_dir + "/" + ent->d_name + "/" + pkg_name;
            struct stat st{};
            if (stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0x100) {
                candidate_files.push_back(p);
            }
        }
        closedir(d);
    };
    auto collect_ps4_dlc = [&](const std::string& root_dir) {
        DIR* d = opendir(root_dir.c_str());
        if (!d) return;
        while (struct dirent* ent = readdir(d)) {
            if (ent->d_name[0] == '.' || is_tid_active(ent->d_name)) continue;
            std::string tid_dir = root_dir + "/" + ent->d_name;
            DIR* sub = opendir(tid_dir.c_str());
            if (!sub) continue;
            while (struct dirent* sent = readdir(sub)) {
                if (sent->d_name[0] == '.') continue;
                std::string p = tid_dir + "/" + sent->d_name + "/ac.pkg";
                struct stat st{};
                if (stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0x100) {
                    candidate_files.push_back(p);
                }
            }
            closedir(sub);
        }
        closedir(d);
    };

    collect_ps4_installed("/user/app", "app.pkg");
    collect_ps4_installed("/user/patch", "patch.pkg");
    collect_ps4_dlc("/user/addcont");
    collect_ps4_installed("/mnt/ext0/user/app", "app.pkg");
    collect_ps4_installed("/mnt/ext0/user/patch", "patch.pkg");
    collect_ps4_dlc("/mnt/ext0/user/addcont");

    std::sort(candidate_files.begin(), candidate_files.end());
    candidate_files.erase(std::unique(candidate_files.begin(), candidate_files.end()), candidate_files.end());

    std::vector<LanLibraryItem> scanned;
    for (const auto& path : candidate_files) {
        PkgMetadata meta = pkg_installer::inspect_pkg(path);
        if (!meta.valid) continue;

        LanLibraryItem item;
        item.id = make_item_id(path);
        auto slash = path.find_last_of('/');
        std::string fname = (slash != std::string::npos) ? path.substr(slash + 1) : "package.pkg";
        bool is_installed_pkg = (fname == "app.pkg" || fname == "patch.pkg" || fname == "ac.pkg");

        if (!meta.title.empty()) {
            item.title = meta.title;
            if (!meta.app_ver.empty()) {
                item.title += " (v" + meta.app_ver + ")";
            }
            if (fname == "patch.pkg" || meta.is_patch) {
                item.title += " [Update]";
            } else if (fname == "ac.pkg" || meta.content_type == 0x1B) {
                item.title += " [DLC]";
            } else if (fname == "app.pkg") {
                item.title += " [Installed]";
            }
        } else if (is_installed_pkg) {
            std::string tag = (fname == "patch.pkg" || meta.is_patch) ? " [Update]"
                              : ((fname == "ac.pkg" || meta.content_type == 0x1B) ? " [DLC]" : " [Installed]");
            item.title = meta.title_id + tag;
        } else {
            item.title = fname;
            if (item.title.size() > 4) item.title = item.title.substr(0, item.title.size() - 4);
        }

        item.title_id = meta.title_id;
        item.content_id = meta.content_id;
        item.pkg_type = meta.package_type_str;
        item.local_path = path;
        item.size_bytes = meta.effective_size();
        item.is_local_file = true;
        item.pkg_url = dl_.stream_proxy().register_local_file(
            item.id, path, meta.title_id + ".pkg", item.size_bytes
        );
        scanned.push_back(std::move(item));
    }

    // Also include recent/active URL tasks from DownloadManager so another PS4 can pull them easily
    for (const auto& t : tasks_snap) {
        if (t.url.rfind("http://", 0) != 0 && t.url.rfind("https://", 0) != 0) continue;
        // Avoid duplicating local-pkg URLs
        if (t.url.find("/local-pkg/") != std::string::npos) continue;
        LanLibraryItem item;
        item.id = "url_" + t.id;
        item.title = t.title;
        item.title_id = t.title_id;
        item.content_id = t.content_id;
        item.pkg_type = "URL";
        item.pkg_url = t.url;
        item.size_bytes = t.total_bytes;
        item.is_local_file = false;
        scanned.push_back(std::move(item));
    }

    std::lock_guard<std::mutex> lk(mtx_);
    local_items_ = std::move(scanned);
}

std::vector<LanLibraryItem> LanShareManager::local_library_snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return local_items_;
}

std::vector<LanPeer> LanShareManager::peers_snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return peers_;
}

void LanShareManager::broadcast_beacon_locked(int udp_fd, bool is_probe) {
    if (udp_fd < 0 || discovery_port_ <= 0) return;

    std::string dl_dir;
    int wb_port = 8080;
    {
        std::lock_guard<std::mutex> clk(config::mutex());
        dl_dir = cfg_.download_dir;
        wb_port = cfg_.web_bridge_port;
    }

    uint64_t free_b = 0, total_b = 0;
    config::get_disk_space(dl_dir, free_b, total_b);
    std::string my_ip = pkg_installer::get_local_ip();

    json j = {
        {"app", "ps4_pkg_store"},
        {"probe", is_probe},
        {"ip", my_ip},
        {"port", wb_port},
        {"stream_port", dl_.stream_proxy_port()},
        {"name", "PS4 (" + my_ip + ")"},
        {"shared_count", static_cast<int>(local_items_.size())},
        {"active_tasks", dl_.active_count()},
        {"free_space", config::format_bytes(free_b)}
    };
    std::string msg = j.dump();

    sockaddr_in bcast{};
    bcast.sin_family = AF_INET;
    bcast.sin_port = htons(static_cast<uint16_t>(discovery_port_));
    bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(udp_fd, msg.data(), msg.size(), 0, reinterpret_cast<sockaddr*>(&bcast), sizeof(bcast));
}

void LanShareManager::send_discovery_probe() {
    scan_local_pkgs();
    std::lock_guard<std::mutex> lk(mtx_);
    if (udp_fd_ >= 0) {
        broadcast_beacon_locked(udp_fd_, true);
    }
}

void LanShareManager::upsert_peer_from_json(const std::string& json_str, const std::string& sender_ip) {
    try {
        json j = json::parse(json_str);
        if (j.value("app", "") != "ps4_pkg_store") return;

        std::string ip = j.value("ip", sender_ip);
        if (ip.empty() || ip == "127.0.0.1") ip = sender_ip;
        std::string my_ip = pkg_installer::get_local_ip();
        if (ip == my_ip && j.value("port", cfg_.web_bridge_port) == cfg_.web_bridge_port) {
            return; // Ignore our own broadcast
        }

        bool is_probe = j.value("probe", false);

        {
            std::lock_guard<std::mutex> lk(mtx_);
            int64_t now = now_epoch_sec();
            bool updated = false;
            for (auto& p : peers_) {
                if (p.ip == ip && p.port == j.value("port", 8080)) {
                    p.stream_port = j.value("stream_port", 8081);
                    p.name = j.value("name", "PS4 (" + ip + ")");
                    p.shared_count = j.value("shared_count", 0);
                    p.active_tasks = j.value("active_tasks", 0);
                    p.free_space = j.value("free_space", "");
                    p.last_seen_epoch = now;
                    updated = true;
                    break;
                }
            }
            if (!updated) {
                LanPeer p;
                p.ip = ip;
                p.port = j.value("port", 8080);
                p.stream_port = j.value("stream_port", 8081);
                p.name = j.value("name", "PS4 (" + ip + ")");
                p.shared_count = j.value("shared_count", 0);
                p.active_tasks = j.value("active_tasks", 0);
                p.free_space = j.value("free_space", "");
                p.last_seen_epoch = now;
                p.manual = false;
                peers_.push_back(std::move(p));
            }

            if (is_probe && udp_fd_ >= 0) {
                broadcast_beacon_locked(udp_fd_, false);
            }
        }
    } catch (...) {}
}

void LanShareManager::discovery_loop() {
    auto last_bcast = std::chrono::steady_clock::now() - std::chrono::seconds(10);

    while (running_.load()) {
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_bcast).count() >= 4) {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                broadcast_beacon_locked(udp_fd_, false);

                // Expire non-manual peers not seen for 30s
                int64_t now_s = now_epoch_sec();
                peers_.erase(
                    std::remove_if(peers_.begin(), peers_.end(), [&](const LanPeer& p) {
                        return !p.manual && (now_s - p.last_seen_epoch > 30);
                    }),
                    peers_.end()
                );
            }
            last_bcast = now;
        }

        if (udp_fd_ >= 0 && udp_fd_ < FD_SETSIZE) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(udp_fd_, &rfds);
            timeval tv{0, 300000};
            if (select(udp_fd_ + 1, &rfds, nullptr, nullptr, &tv) > 0) {
                char buf[2048]{};
                sockaddr_in src{};
                socklen_t slen = sizeof(src);
                ssize_t n = recvfrom(udp_fd_, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&src), &slen);
                if (n > 0) {
                    char ipbuf[INET_ADDRSTRLEN]{};
                    inet_ntop(AF_INET, &src.sin_addr, ipbuf, sizeof(ipbuf));
                    upsert_peer_from_json(std::string(buf, static_cast<size_t>(n)), ipbuf);
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
}

bool LanShareManager::add_manual_peer(const std::string& ip, int port, std::string* out_error) {
    if (ip.empty()) {
        if (out_error) *out_error = "Empty IP";
        return false;
    }
    std::string body, err;
    long code = 0;
    std::string url = "http://" + ip + ":" + std::to_string(port) + "/api/status";
    if (!http_get_json(url, body, code, err)) {
        if (out_error) *out_error = err.empty() ? ("HTTP " + std::to_string(code)) : err;
        return false;
    }

    try {
        json st = json::parse(body);
        if (!st.value("ok", false)) {
            if (out_error) *out_error = "Invalid peer response";
            return false;
        }

        // Also query lan-library count
        int lib_cnt = 0;
        std::string lib_body, lib_err;
        long lib_code = 0;
        if (http_get_json("http://" + ip + ":" + std::to_string(port) + "/api/lan-library", lib_body, lib_code, lib_err)) {
            try {
                json lj = json::parse(lib_body);
                if (lj.contains("items") && lj["items"].is_array()) {
                    lib_cnt = static_cast<int>(lj["items"].size());
                }
            } catch (...) {}
        }

        std::lock_guard<std::mutex> lk(mtx_);
        int64_t now = now_epoch_sec();
        bool found = false;
        for (auto& p : peers_) {
            if (p.ip == ip && p.port == port) {
                p.stream_port = st.value("stream_proxy_port", 8081);
                p.free_space = st.value("free_space", "");
                p.shared_count = lib_cnt;
                p.active_tasks = st.contains("tasks") && st["tasks"].is_array() ? static_cast<int>(st["tasks"].size()) : 0;
                p.last_seen_epoch = now;
                p.manual = true;
                found = true;
                break;
            }
        }
        if (!found) {
            LanPeer p;
            p.ip = ip;
            p.port = port;
            p.stream_port = st.value("stream_proxy_port", 8081);
            p.name = "PS4 (" + ip + ")";
            p.free_space = st.value("free_space", "");
            p.shared_count = lib_cnt;
            p.active_tasks = st.contains("tasks") && st["tasks"].is_array() ? static_cast<int>(st["tasks"].size()) : 0;
            p.last_seen_epoch = now;
            p.manual = true;
            peers_.push_back(std::move(p));
        }
        return true;
    } catch (...) {
        if (out_error) *out_error = "Malformed peer JSON";
        return false;
    }
}

void LanShareManager::remove_peer(const std::string& ip) {
    std::lock_guard<std::mutex> lk(mtx_);
    peers_.erase(
        std::remove_if(peers_.begin(), peers_.end(), [&](const LanPeer& p) { return p.ip == ip; }),
        peers_.end()
    );
}

std::vector<LanLibraryItem> LanShareManager::fetch_peer_library(const std::string& peer_ip, int peer_port, std::string* out_error) const {
    std::vector<LanLibraryItem> out;
    std::string body, err;
    long code = 0;
    std::string url = "http://" + peer_ip + ":" + std::to_string(peer_port) + "/api/lan-library";
    if (!http_get_json(url, body, code, err)) {
        if (out_error) *out_error = err.empty() ? ("HTTP " + std::to_string(code)) : err;
        return out;
    }
    try {
        json j = json::parse(body);
        if (!j.contains("items") || !j["items"].is_array()) return out;
        for (const auto& it : j["items"]) {
            if (!it.is_object()) continue;
            LanLibraryItem item;
            item.id = it.value("id", "");
            item.title = it.value("title", "PS4 PKG");
            item.title_id = it.value("title_id", "");
            item.content_id = it.value("content_id", "");
            item.pkg_type = it.value("pkg_type", "PS4GD");
            item.pkg_url = it.value("pkg_url", "");
            item.size_bytes = it.value("size_bytes", 0ULL);
            item.is_local_file = it.value("is_local_file", true);
            if (!item.pkg_url.empty()) {
                out.push_back(std::move(item));
            }
        }
    } catch (...) {
        if (out_error) *out_error = "Invalid library JSON";
    }
    return out;
}

bool LanShareManager::push_to_peer(
    const std::string& peer_ip,
    int peer_port,
    const std::string& title,
    const std::string& pkg_url,
    const std::string& title_id,
    uint64_t expected_size,
    const std::map<std::string, std::string>& headers,
    std::string* out_error
) const {
    json req = {
        {"url", pkg_url},
        {"title", title},
        {"title_id", title_id},
        {"size_bytes", expected_size}
    };
    if (!headers.empty()) req["headers"] = headers;

    std::string body, err;
    long code = 0;
    std::string endpoint = "http://" + peer_ip + ":" + std::to_string(peer_port) + "/api/enqueue";
    if (!http_post_json(endpoint, req.dump(), body, code, err)) {
        if (out_error) *out_error = err.empty() ? ("HTTP " + std::to_string(code)) : err;
        return false;
    }
    try {
        json resp = json::parse(body);
        if (resp.value("ok", false)) return true;
        if (out_error) *out_error = resp.value("error", "Rejected by peer");
        return false;
    } catch (...) {
        if (out_error) *out_error = "Invalid peer response";
        return false;
    }
}

int LanShareManager::push_to_all_peers(
    const std::string& title,
    const std::string& pkg_url,
    const std::string& title_id,
    uint64_t expected_size,
    const std::map<std::string, std::string>& headers,
    int* out_total_peers
) const {
    auto peers = peers_snapshot();
    if (out_total_peers) *out_total_peers = static_cast<int>(peers.size());
    int ok_count = 0;
    for (const auto& p : peers) {
        if (push_to_peer(p.ip, p.port, title, pkg_url, title_id, expected_size, headers)) {
            ++ok_count;
        }
    }
    return ok_count;
}
