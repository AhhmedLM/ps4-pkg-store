#include "downloader.hpp"
#include "archive_stream.hpp"
#include "pkg_installer.hpp"
#include "../third_party/json.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

using json = nlohmann::json;

std::string task_state_to_string(TaskState s) {
    switch (s) {
        case TaskState::Queued:      return "queued";
        case TaskState::Downloading: return "downloading";
        case TaskState::Paused:      return "paused";
        case TaskState::Downloaded:  return "downloaded";
        case TaskState::Installing:  return "installing";
        case TaskState::Installed:   return "installed";
        case TaskState::Error:       return "error";
    }
    return "queued";
}

TaskState task_state_from_string(const std::string& s) {
    if (s == "downloading") return TaskState::Downloading;
    if (s == "paused")      return TaskState::Paused;
    if (s == "downloaded")  return TaskState::Downloaded;
    if (s == "installing")  return TaskState::Installing;
    if (s == "installed")   return TaskState::Installed;
    if (s == "error")       return TaskState::Error;
    return TaskState::Queued;
}

namespace {

uint64_t get_file_size(const std::string& path) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return 0;
    if (fseeko(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return 0;
    }
    off_t sz = ftello(fp);
    std::fclose(fp);
    return (sz > 0) ? static_cast<uint64_t>(sz) : 0;
}

bool file_exists(const std::string& path) {
    return ::access(path.c_str(), F_OK) == 0;
}

int64_t now_epoch() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

int64_t now_steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

struct CurlWriteContext {
    DownloadManager* mgr = nullptr;
    std::mutex* mtx = nullptr;
    std::atomic<bool>* stop_flag = nullptr;
    std::string* cancel_id = nullptr;
    std::string* pause_id = nullptr;
    std::string task_id;
    std::string part_path;
    CURL* curl = nullptr;
    FILE* fp = nullptr;
    bool file_opened = false;
    bool aborted_by_pause = false;
    bool aborted_by_cancel = false;
    bool http_error = false;
    long http_code = 0;
    uint64_t resume_offset = 0;
    uint64_t written_total = 0;
    uint64_t content_total = 0;
    uint64_t bytes_since_flush = 0;
    uint64_t bytes_window = 0;
    std::chrono::steady_clock::time_point last_tick = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_persist = std::chrono::steady_clock::now();
    bool supports_range = true;

    std::vector<DownloadTask>* tasks = nullptr;

    DownloadTask* find_task_locked() {
        for (auto& t : *tasks) {
            if (t.id == task_id) return &t;
        }
        return nullptr;
    }
};

size_t header_callback(char* buffer, size_t size, size_t nitems, void* userdata) {
    size_t len = size * nitems;
    auto* ctx = static_cast<CurlWriteContext*>(userdata);
    std::string line(buffer, len);
    std::string lower = line;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (lower.rfind("accept-ranges:", 0) == 0) {
        if (lower.find("none") != std::string::npos) {
            ctx->supports_range = false;
        } else if (lower.find("bytes") != std::string::npos) {
            ctx->supports_range = true;
        }
    } else if (lower.rfind("content-range:", 0) == 0) {
        auto slash = lower.find('/');
        if (slash != std::string::npos) {
            std::string tot_str = lower.substr(slash + 1);
            try {
                uint64_t tot = std::stoull(tot_str);
                if (tot > 0) ctx->content_total = tot;
            } catch (...) {}
        }
    }
    return len;
}

size_t write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<CurlWriteContext*>(userdata);
    size_t bytes = size * nmemb;

    if (ctx->stop_flag->load()) {
        ctx->aborted_by_pause = true;
        return 0;
    }

    {
        std::lock_guard<std::mutex> lk(*ctx->mtx);
        if (*ctx->cancel_id == ctx->task_id) {
            ctx->aborted_by_cancel = true;
            return 0;
        }
        if (*ctx->pause_id == ctx->task_id) {
            ctx->aborted_by_pause = true;
            return 0;
        }
    }

    if (!ctx->file_opened) {
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &ctx->http_code);
        if (ctx->http_code >= 400) {
            ctx->http_error = true;
            return 0;
        }

        curl_off_t dl_cl = -1;
        curl_easy_getinfo(ctx->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &dl_cl);

        if (ctx->resume_offset > 0 && ctx->http_code == 206) {
            ctx->fp = std::fopen(ctx->part_path.c_str(), "ab");
            ctx->written_total = ctx->resume_offset;
            if (ctx->content_total == 0 && dl_cl > 0) {
                ctx->content_total = ctx->resume_offset + static_cast<uint64_t>(dl_cl);
            }
        } else {
            ctx->fp = std::fopen(ctx->part_path.c_str(), "wb");
            ctx->written_total = 0;
            if (ctx->resume_offset > 0 && ctx->http_code == 200) {
                ctx->supports_range = false;
            }
            if (dl_cl > 0) {
                ctx->content_total = static_cast<uint64_t>(dl_cl);
            }
        }

        if (!ctx->fp) {
            return 0;
        }
        ctx->file_opened = true;
    }

    size_t w = std::fwrite(ptr, 1, bytes, ctx->fp);
    ctx->written_total += w;
    ctx->bytes_since_flush += w;
    ctx->bytes_window += w;

    auto now = std::chrono::steady_clock::now();
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->last_tick).count();
    if (elapsed_ms >= 250) {
        double sec = elapsed_ms / 1000.0;
        double inst_speed = static_cast<double>(ctx->bytes_window) / sec;
        {
            std::lock_guard<std::mutex> lk(*ctx->mtx);
            if (auto* t = ctx->find_task_locked()) {
                t->downloaded_bytes = ctx->written_total;
                if (ctx->content_total > 0) t->total_bytes = ctx->content_total;
                t->speed_bps = (t->speed_bps > 0.0) ? (t->speed_bps * 0.65 + inst_speed * 0.35) : inst_speed;
                t->supports_range = ctx->supports_range;
            }
        }
        ctx->bytes_window = 0;
        ctx->last_tick = now;
    }

    auto persist_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->last_persist).count();
    if (ctx->bytes_since_flush >= (4 * 1024 * 1024) || persist_ms >= 3500) {
        std::fflush(ctx->fp);
        int fd = fileno(ctx->fp);
        if (fd >= 0) fsync(fd);
        ctx->bytes_since_flush = 0;
        ctx->last_persist = now;
        std::lock_guard<std::mutex> lk(*ctx->mtx);
        if (auto* t = ctx->find_task_locked()) {
            t->downloaded_bytes = ctx->written_total;
            if (ctx->content_total > 0) t->total_bytes = ctx->content_total;
        }
        ctx->mgr->save_queue_locked();
    }

    return w;
}

int xfer_progress_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<CurlWriteContext*>(clientp);
    if (ctx->stop_flag->load()) {
        ctx->aborted_by_pause = true;
        return 1;
    }
    std::lock_guard<std::mutex> lk(*ctx->mtx);
    if (*ctx->cancel_id == ctx->task_id) {
        ctx->aborted_by_cancel = true;
        return 1;
    }
    if (*ctx->pause_id == ctx->task_id) {
        ctx->aborted_by_pause = true;
        return 1;
    }
    return 0;
}

} // namespace

DownloadManager::DownloadManager(AppConfig& cfg)
    : cfg_(cfg) {}

DownloadManager::~DownloadManager() {
    stop();
}

void DownloadManager::start() {
    stop_flag_.store(false);
    std::string cache_dir = cfg_.data_dir + "/stream_cache";
    archive_stream::cleanup_stream_cache(cache_dir);
    stream_proxy_.set_cache_dir(cache_dir);
    stream_proxy_.start(cfg_.stream_proxy_port);
    load_queue();
    if (!worker_.joinable()) {
        worker_.start([this]() { worker_loop(); }, "pkgstore-dl");
    }
}

void DownloadManager::stop() {
    stop_flag_.store(true);
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    stream_proxy_.stop();
    std::lock_guard<std::mutex> lk(mtx_);
    save_queue_locked();
}

std::string DownloadManager::make_safe_id(const std::string& seed) {
    std::string out;
    for (char c : seed) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out.push_back(c);
        } else if (c == ' ') {
            out.push_back('_');
        }
        if (out.size() >= 24) break;
    }
    if (out.empty()) out = "pkg";
    char suffix[32];
    std::snprintf(suffix, sizeof(suffix), "_%lld", static_cast<long long>(now_epoch() % 1000000));
    out += suffix;
    return out;
}

std::string DownloadManager::enqueue(
    const std::string& title,
    const std::string& url,
    const std::string& title_id,
    uint64_t expected_size,
    const std::map<std::string, std::string>& headers
) {
    int32_t bgft_to_resume = -1;
    std::string existing_id;
    {
        std::lock_guard<std::mutex> lk(mtx_);

        // If identical URL already exists and is paused/errored, resume it instead of duplicating
        for (auto& existing : tasks_) {
            if (existing.url == url && existing.state != TaskState::Installed) {
                if (existing.state == TaskState::Paused || existing.state == TaskState::Error) {
                    if (existing.stream_mode && existing.bgft_task_id >= 0 && existing.state == TaskState::Paused) {
                        bgft_to_resume = existing.bgft_task_id;
                        existing.state = TaskState::Downloading;
                        existing.reset_speed_samples(now_steady_ms(), existing.downloaded_bytes);
                    } else {
                        existing.state = TaskState::Queued;
                    }
                    existing.error_message.clear();
                    existing.retry_count = 0;
                    save_queue_locked();
                    cv_.notify_all();
                    push_toast(cfg_.is_arabic() ? ("استئناف: " + existing.title) : ("Resuming: " + existing.title));
                }
                existing_id = existing.id;
                break;
            }
        }
    }

    if (!existing_id.empty()) {
        if (bgft_to_resume >= 0 && !pkg_installer::resume_stream(bgft_to_resume)) {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& t : tasks_) {
                if (t.id == existing_id) {
                    t.bgft_task_id = -1;
                    t.state = TaskState::Queued;
                    save_queue_locked();
                    cv_.notify_all();
                    break;
                }
            }
        }
        return existing_id;
    }

    std::lock_guard<std::mutex> lk(mtx_);
    DownloadTask task;
    task.id = make_safe_id(title_id.empty() ? title : title_id);
    task.title = title.empty() ? "PS4 Package" : title;
    task.title_id = title_id;
    task.url = url;
    // Self-updating the currently running foreground app (PKGS00001) is ~10 MB and much safer
    // as a clean local download -> local BGFT install than streaming over the live app!
    bool is_self_update = (title_id == "PKGS00001");
    task.stream_mode = cfg_.stream_install && !is_self_update;
    if (!task.stream_mode) {
        std::string dl_dir;
        {
            std::lock_guard<std::mutex> clk(config::mutex());
            dl_dir = cfg_.download_dir;
        }
        config::ensure_dir(dl_dir);
        task.part_path = dl_dir + "/" + task.id + ".pkg.part";
        task.final_path = dl_dir + "/" + task.id + ".pkg";
    }
    task.custom_headers = headers;
    task.state = TaskState::Queued;
    task.total_bytes = expected_size;
    task.downloaded_bytes = 0;
    task.created_at = now_epoch();

    tasks_.insert(tasks_.begin(), task);
    save_queue_locked();
    if (task.stream_mode) {
        push_toast(cfg_.is_arabic()
            ? ("بدء التحميل والتثبيت المباشر: " + task.title)
            : ("Starting Stream-Install: " + task.title));
    } else {
        push_toast(cfg_.is_arabic() ? ("تمت الإضافة للتحميل: " + task.title) : ("Queued: " + task.title));
    }
    cv_.notify_all();
    return task.id;
}

void DownloadManager::toggle_pause_resume(const std::string& task_id) {
    TaskState cur_state = TaskState::Queued;
    bool is_stream = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& t : tasks_) {
            if (t.id == task_id) {
                cur_state = t.state;
                is_stream = t.stream_mode;
                break;
            }
        }
    }

    if (cur_state == TaskState::Downloading || cur_state == TaskState::Queued) {
        pause_task(task_id);
    } else if (cur_state == TaskState::Paused || cur_state == TaskState::Error) {
        resume_task(task_id);
    } else if (!is_stream && cur_state == TaskState::Downloaded) {
        install_task(task_id);
    }
}

void DownloadManager::pause_task(const std::string& task_id) {
    int32_t bgft_to_pause = -1;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& t : tasks_) {
            if (t.id != task_id) continue;
            if (t.state == TaskState::Downloading) {
                if (t.stream_mode) {
                    bgft_to_pause = t.bgft_task_id;
                } else {
                    pause_current_id_ = task_id;
                }
                t.state = TaskState::Paused;
                t.speed_bps = 0.0;
                save_queue_locked();
            } else if (t.state == TaskState::Queued) {
                t.state = TaskState::Paused;
                save_queue_locked();
            }
            break;
        }
    }
    if (bgft_to_pause >= 0) {
        pkg_installer::pause_stream(bgft_to_pause);
    }
}

void DownloadManager::resume_task(const std::string& task_id) {
    int32_t bgft_to_resume = -1;
    bool need_requeue_if_resume_fails = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& t : tasks_) {
            if (t.id != task_id) continue;
            if (t.state == TaskState::Paused || t.state == TaskState::Error) {
                if (pause_current_id_ == task_id) pause_current_id_.clear();
                t.error_message.clear();
                t.retry_count = 0;

                if (t.stream_mode && t.bgft_task_id >= 0 && t.state == TaskState::Paused) {
                    // Ensure stream entry is present in StreamProxy before resuming BGFT!
                    if (!stream_proxy_.has_stream(t.id) && t.total_bytes > 0) {
                        if (t.is_archive) {
                            std::string clean_url, unused_entry;
                            archive_stream::split_url_and_entry(t.url, clean_url, unused_entry);
                            stream_proxy_.register_archive_stream(
                                t.id, clean_url, t.archive_entry_name, t.title, t.total_bytes,
                                t.digest_hex, t.custom_headers, t.archive_stored_direct, t.archive_data_offset
                            );
                            t.via_proxy = true;
                        } else {
                            bool prefer_direct = (!t.via_proxy && !t.force_proxy && t.custom_headers.empty());
                            bool allow_https = prefer_direct && cfg_.direct_https_bgft;
                            stream_proxy_.register_stream(t.id, t.url, t.title, t.total_bytes, t.digest_hex,
                                                          t.custom_headers, prefer_direct, &t.via_proxy, {}, allow_https);
                        }
                    }
                    bgft_to_resume = t.bgft_task_id;
                    need_requeue_if_resume_fails = true;
                    t.state = TaskState::Downloading;
                    t.reset_speed_samples(now_steady_ms(), t.downloaded_bytes);
                } else {
                    t.bgft_task_id = -1;
                    t.bgft_seen_active = false;
                    t.state = TaskState::Queued;
                }
                save_queue_locked();
                cv_.notify_all();
            }
            break;
        }
    }

    if (bgft_to_resume >= 0) {
        if (!pkg_installer::resume_stream(bgft_to_resume) && need_requeue_if_resume_fails) {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& t : tasks_) {
                if (t.id == task_id) {
                    t.bgft_task_id = -1;
                    t.bgft_seen_active = false;
                    t.state = TaskState::Queued;
                    save_queue_locked();
                    cv_.notify_all();
                    break;
                }
            }
        }
    }
}

void DownloadManager::pause_all() {
    std::vector<int32_t> bgft_ids;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& t : tasks_) {
            if (t.state == TaskState::Downloading) {
                if (t.stream_mode && t.bgft_task_id >= 0) {
                    bgft_ids.push_back(t.bgft_task_id);
                } else {
                    pause_current_id_ = t.id;
                }
                t.state = TaskState::Paused;
                t.speed_bps = 0.0;
            } else if (t.state == TaskState::Queued) {
                t.state = TaskState::Paused;
            }
        }
        save_queue_locked();
    }
    for (int32_t id : bgft_ids) {
        pkg_installer::pause_stream(id);
    }
}

void DownloadManager::resume_all() {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        pause_current_id_.clear();
        for (const auto& t : tasks_) {
            if (t.state == TaskState::Paused || t.state == TaskState::Error) {
                ids.push_back(t.id);
            }
        }
    }
    for (const auto& id : ids) {
        resume_task(id);
    }
}

void DownloadManager::retry_task(const std::string& task_id) {
    int32_t bgft_to_cancel = -1;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& t : tasks_) {
            if (t.id != task_id) continue;
            if (t.stream_mode && t.bgft_task_id >= 0) {
                bgft_to_cancel = t.bgft_task_id;
                t.bgft_task_id = -1;
                t.bgft_seen_active = false;
            }
            t.error_message.clear();
            t.retry_count = 0;
            t.force_proxy = false;
            t.state = TaskState::Queued;
            save_queue_locked();
            cv_.notify_all();
            break;
        }
    }
    if (bgft_to_cancel >= 0) {
        pkg_installer::cancel_stream(bgft_to_cancel);
    }
}

void DownloadManager::install_task(const std::string& task_id) {
    std::lock_guard<std::mutex> lk(mtx_);
    for (auto& t : tasks_) {
        if (t.id != task_id) continue;
        if (!t.stream_mode && file_exists(t.final_path)) {
            t.state = TaskState::Installing;
            t.install_percent = 0;
            t.error_message.clear();
            save_queue_locked();
            cv_.notify_all();
        }
        break;
    }
}

void DownloadManager::remove_task(const std::string& task_id, bool delete_files) {
    std::string part_to_del;
    std::string final_to_del;
    int32_t bgft_to_cancel = -1;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
            if (it->id == task_id) {
                if (it->stream_mode) {
                    bgft_to_cancel = it->bgft_task_id;
                } else if (it->state == TaskState::Downloading) {
                    cancel_current_id_ = task_id;
                }
                part_to_del = it->part_path;
                final_to_del = it->final_path;
                tasks_.erase(it);
                save_queue_locked();
                break;
            }
        }
    }

    stream_proxy_.unregister_stream(task_id);
    if (bgft_to_cancel >= 0) {
        pkg_installer::cancel_stream(bgft_to_cancel);
    }
    if (delete_files) {
        if (!part_to_del.empty()) std::remove(part_to_del.c_str());
        if (!final_to_del.empty()) std::remove(final_to_del.c_str());
    }
}

std::vector<DownloadTask> DownloadManager::tasks_snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return tasks_;
}

int DownloadManager::active_count() const {
    std::lock_guard<std::mutex> lk(mtx_);
    int cnt = 0;
    for (const auto& t : tasks_) {
        if (t.state == TaskState::Queued || t.state == TaskState::Downloading || t.state == TaskState::Installing) {
            ++cnt;
        }
    }
    return cnt;
}

bool DownloadManager::has_active_download() const {
    std::lock_guard<std::mutex> lk(mtx_);
    for (const auto& t : tasks_) {
        if (t.state == TaskState::Downloading || t.state == TaskState::Installing) {
            return true;
        }
    }
    return false;
}

std::string DownloadManager::last_toast() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::string out = pending_toast_;
    pending_toast_.clear();
    return out;
}

void DownloadManager::push_toast(const std::string& msg) {
    pending_toast_ = msg;
}

void DownloadManager::save_queue_locked() {
    json arr = json::array();
    for (const auto& t : tasks_) {
        json item;
        item["id"] = t.id;
        item["title"] = t.title;
        item["title_id"] = t.title_id;
        item["content_id"] = t.content_id;
        item["url"] = t.url;
        item["part_path"] = t.part_path;
        item["final_path"] = t.final_path;
        item["digest_hex"] = t.digest_hex;
        item["custom_headers"] = t.custom_headers;
        item["state"] = task_state_to_string(t.state);
        item["stream_mode"] = t.stream_mode;
        item["via_proxy"] = t.via_proxy;
        item["force_proxy"] = t.force_proxy;
        item["is_archive"] = t.is_archive;
        item["archive_entry_name"] = t.archive_entry_name;
        item["archive_stored_direct"] = t.archive_stored_direct;
        item["archive_data_offset"] = t.archive_data_offset;
        item["content_type"] = t.content_type;
        item["downloaded_bytes"] = t.downloaded_bytes;
        item["total_bytes"] = t.total_bytes;
        item["install_percent"] = t.install_percent;
        item["supports_range"] = t.supports_range;
        item["error_message"] = t.error_message;
        item["created_at"] = t.created_at;
        arr.push_back(std::move(item));
    }
    json root;
    root["version"] = 2;
    root["tasks"] = std::move(arr);
    config::atomic_write_file(cfg_.data_dir + "/queue.json", root.dump(2));
}

void DownloadManager::load_queue() {
    std::lock_guard<std::mutex> lk(mtx_);
    tasks_.clear();
    std::ifstream ifs(cfg_.data_dir + "/queue.json");
    if (!ifs.is_open()) return;

    try {
        json root;
        ifs >> root;
        if (!root.contains("tasks") || !root["tasks"].is_array()) return;

        int resumed_count = 0;
        for (const auto& item : root["tasks"]) {
            if (!item.is_object()) continue;
            DownloadTask t;
            t.id = item.value("id", "");
            t.title = item.value("title", "PS4 Package");
            t.title_id = item.value("title_id", "");
            t.content_id = item.value("content_id", "");
            t.url = item.value("url", "");
            t.part_path = item.value("part_path", "");
            t.final_path = item.value("final_path", "");
            t.digest_hex = item.value("digest_hex", "");
            t.state = task_state_from_string(item.value("state", "paused"));
            t.stream_mode = item.value("stream_mode", t.part_path.empty());
            t.via_proxy = item.value("via_proxy", false);
            t.force_proxy = item.value("force_proxy", false);
            t.is_archive = item.value("is_archive", false);
            t.archive_entry_name = item.value("archive_entry_name", "");
            t.archive_stored_direct = item.value("archive_stored_direct", false);
            t.archive_data_offset = item.value("archive_data_offset", 0ULL);
            t.content_type = item.value("content_type", 0x1AU);
            t.downloaded_bytes = item.value("downloaded_bytes", 0ULL);
            t.total_bytes = item.value("total_bytes", 0ULL);
            t.install_percent = item.value("install_percent", 0);
            t.supports_range = item.value("supports_range", true);
            t.error_message = item.value("error_message", "");
            t.created_at = item.value("created_at", 0LL);

            if (item.contains("custom_headers") && item["custom_headers"].is_object()) {
                for (auto& [k, v] : item["custom_headers"].items()) {
                    if (v.is_string()) t.custom_headers[k] = v.get<std::string>();
                }
            }
            if (t.id.empty() || t.url.empty()) continue;

            if (t.state == TaskState::Installed) {
                t.install_percent = 100;
            } else if (t.stream_mode) {
                // Re-register deterministic stream route on StreamProxy so PS4 BGFT can resume seamlessly!
                if (t.total_bytes > 0) {
                    if (t.is_archive) {
                        std::string clean_url, unused_entry;
                        archive_stream::split_url_and_entry(t.url, clean_url, unused_entry);
                        stream_proxy_.register_archive_stream(
                            t.id, clean_url, t.archive_entry_name, t.title, t.total_bytes,
                            t.digest_hex, t.custom_headers, t.archive_stored_direct, t.archive_data_offset,
                            {}, false
                        );
                        t.via_proxy = true;
                    } else {
                        bool prefer_direct = (!t.via_proxy && !t.force_proxy && t.custom_headers.empty());
                        bool allow_https = prefer_direct && cfg_.direct_https_bgft;
                        stream_proxy_.register_stream(t.id, t.url, t.title, t.total_bytes, t.digest_hex,
                                                      t.custom_headers, prefer_direct, &t.via_proxy, {}, allow_https);
                    }
                }

                // Try re-attaching to an existing native BGFT task across app restarts/reboots
                int32_t existing_bgft = pkg_installer::find_active_stream_task(t.content_id, t.content_type);
                if (existing_bgft >= 0) {
                    t.bgft_task_id = existing_bgft;
                    t.bgft_seen_active = true;
                    t.reset_speed_samples(now_steady_ms(), t.downloaded_bytes);
                    if (t.state == TaskState::Downloading || t.state == TaskState::Queued) {
                        if (cfg_.auto_resume_on_boot) {
                            pkg_installer::resume_stream(existing_bgft);
                            t.state = TaskState::Downloading;
                            ++resumed_count;
                        } else {
                            t.state = TaskState::Paused;
                        }
                    }
                } else if (t.state == TaskState::Downloading || t.state == TaskState::Queued || t.state == TaskState::Installing) {
                    if (t.state == TaskState::Downloading && !t.via_proxy && t.content_type == 0x1A &&
                        !t.title_id.empty() && pkg_installer::is_title_installed(t.title_id)) {
                        t.state = TaskState::Installed;
                        if (t.total_bytes > 0) t.downloaded_bytes = t.total_bytes;
                        t.install_percent = 100;
                    } else if (cfg_.auto_resume_on_boot) {
                        t.state = TaskState::Queued;
                        ++resumed_count;
                    } else {
                        t.state = TaskState::Paused;
                    }
                }
            } else if (file_exists(t.final_path)) {
                t.downloaded_bytes = get_file_size(t.final_path);
                if (t.total_bytes == 0) t.total_bytes = t.downloaded_bytes;
                t.state = (t.state == TaskState::Installing && cfg_.auto_install)
                              ? TaskState::Installing
                              : TaskState::Downloaded;
            } else {
                uint64_t disk_bytes = get_file_size(t.part_path);
                t.downloaded_bytes = disk_bytes;
                if (t.state == TaskState::Downloading || t.state == TaskState::Queued || t.state == TaskState::Installing) {
                    if (cfg_.auto_resume_on_boot) {
                        t.state = TaskState::Queued;
                        ++resumed_count;
                    } else {
                        t.state = TaskState::Paused;
                    }
                }
            }
            tasks_.push_back(std::move(t));
        }

        save_queue_locked();
        if (resumed_count > 0) {
            push_toast(cfg_.is_arabic()
                ? ("تم استئناف " + std::to_string(resumed_count) + " تثبيت مباشر تلقائياً")
                : ("Auto-resumed " + std::to_string(resumed_count) + " stream-install(s)"));
        }
    } catch (...) {
        // Ignore corrupted queue file
    }
}

void DownloadManager::worker_loop() {
    while (!stop_flag_.load()) {
        std::string next_stream_id;
        std::string next_dl_id;
        std::string next_inst_id;
        bool has_active_stream = false;

        {
            std::unique_lock<std::mutex> lk(mtx_);
            cv_.wait_for(lk, std::chrono::milliseconds(300), [&] {
                if (stop_flag_.load()) return true;
                for (const auto& t : tasks_) {
                    if (t.state == TaskState::Installing) return true;
                    if (t.state == TaskState::Queued) return true;
                }
                return false;
            });

            if (stop_flag_.load()) break;

            for (const auto& t : tasks_) {
                if (t.stream_mode && t.state == TaskState::Downloading && t.bgft_task_id >= 0) {
                    has_active_stream = true;
                    break;
                }
            }

            // 1. Prioritize legacy pending installs so disk space frees immediately
            for (const auto& t : tasks_) {
                if (!t.stream_mode && t.state == TaskState::Installing) {
                    next_inst_id = t.id;
                    break;
                }
            }

            // 2. Pick next queued task (sequential stream-install keeps PS4 HDD & Wi-Fi at peak speed)
            if (next_inst_id.empty()) {
                for (const auto& t : tasks_) {
                    if (t.state != TaskState::Queued) continue;
                    if (t.stream_mode) {
                        if (!has_active_stream) {
                            next_stream_id = t.id;
                            break;
                        }
                    } else {
                        next_dl_id = t.id;
                        break;
                    }
                }
            }
        }

        if (has_active_stream) {
            poll_active_streams();
        }

        if (!next_inst_id.empty()) {
            process_install(next_inst_id);
        } else if (!next_stream_id.empty()) {
            process_stream_start(next_stream_id);
        } else if (!next_dl_id.empty()) {
            process_download(next_dl_id);
        }
    }
}

void DownloadManager::process_stream_start(const std::string& task_id) {
    std::string url;
    std::string title;
    std::map<std::string, std::string> headers;
    bool force_proxy = false;

    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const DownloadTask& t) { return t.id == task_id; });
        if (it == tasks_.end() || it->state != TaskState::Queued || !it->stream_mode) return;
        it->state = TaskState::Downloading;
        it->error_message.clear();
        it->reset_speed_samples(now_steady_ms(), it->downloaded_bytes);
        url = it->url;
        title = it->title;
        headers = it->custom_headers;
        force_proxy = it->force_proxy;
        save_queue_locked();
    }

    // Step 1: Zero-disk remote PKG or Archive (.zip / .rar / .7z) probe!
    std::string clean_url;
    std::string wanted_entry;
    archive_stream::split_url_and_entry(url, clean_url, wanted_entry);

    bool is_archive = false;
    std::string archive_entry_name;
    bool archive_stored_direct = false;
    uint64_t archive_data_offset = 0;
    std::vector<uint8_t> archive_head_cache;
    std::string archive_tag;
    std::vector<std::pair<std::string, uint64_t>> extra_archive_pkgs;

    PkgMetadata meta;
    bool try_archive = (!wanted_entry.empty() ||
                        archive_stream::detect_by_url(clean_url) != archive_stream::ArchiveType::None);

    if (!try_archive) {
        meta = pkg_installer::probe_remote_pkg(clean_url, headers);
        if (stop_flag_.load()) return;
        // If URL had no extension (e.g. redirect/cloud link) and magic isn't \x7FCNT, probe as archive!
        if (!meta.valid && meta.error.find("Invalid PKG magic") != std::string::npos) {
            try_archive = true;
        }
    }

    if (try_archive) {
        archive_stream::ArchiveProbeResult ar = archive_stream::probe_remote_archive(clean_url, headers, wanted_entry);
        if (stop_flag_.load()) return;
        if (ar.ok && !ar.pkg_entries.empty()) {
            auto& primary = ar.pkg_entries[0];
            meta = primary.pkg_meta;
            is_archive = true;
            archive_entry_name = primary.entry_name;
            archive_stored_direct = primary.is_stored_zip;
            archive_data_offset = primary.zip_data_offset;
            archive_head_cache = std::move(primary.head_cache);
            archive_tag = archive_stream::archive_type_name(ar.type);

            if (wanted_entry.empty() && ar.pkg_entries.size() > 1) {
                for (size_t i = 1; i < ar.pkg_entries.size(); ++i) {
                    extra_archive_pkgs.push_back({ar.pkg_entries[i].entry_name, ar.pkg_entries[i].uncompressed_size});
                }
            }
        } else if (!meta.valid) {
            meta.error = ar.error.empty() ? "Archive probe failed" : ar.error;
        }
    }

    if (!meta.valid) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const DownloadTask& t) { return t.id == task_id; });
        if (it == tasks_.end() || it->state != TaskState::Downloading) return;

        bool transient = (meta.error.find("Network error") != std::string::npos);
        if (transient && it->retry_count < 3) {
            it->retry_count++;
            it->state = TaskState::Queued;
            it->error_message = "Reconnecting (" + std::to_string(it->retry_count) + "/3)...";
        } else {
            it->state = TaskState::Error;
            it->error_message = meta.error;
            push_toast(cfg_.is_arabic() ? ("فشل فحص الحزمة: " + meta.error) : ("PKG probe failed: " + meta.error));
        }
        save_queue_locked();
        return;
    }

    // Ensure StreamProxy is running
    if (!stream_proxy_.is_running()) {
        stream_proxy_.start(cfg_.stream_proxy_port);
    }

    // Step 2: Register deterministic stream + BGFT URL
    bool via_proxy = false;
    std::string manifest_url;
    if (is_archive) {
        std::string src_url = meta.final_url.empty() ? clean_url : meta.final_url;
        manifest_url = stream_proxy_.register_archive_stream(
            task_id,
            src_url,
            archive_entry_name,
            title,
            meta.effective_size(),
            meta.digest_hex,
            headers,
            archive_stored_direct,
            archive_data_offset,
            std::move(archive_head_cache)
        );
        via_proxy = true;
    } else {
        // Smart Direct BGFT routing:
        // If resolved URL is <=900 chars with no custom headers:
        // - Plain http:// always goes direct (even after redirects!)
        // - Direct https:// (when enabled) is tried for ALL short HTTPS URLs (including extensionless
        //   cloud links like Pixeldrain /api/file/xxx!). Because PS4 Orbis OS throttles SceBgft to
        //   ~1 MB/s while a foreground gde app is open, Direct HTTPS lets the user CLOSE the app or
        //   enter Rest Mode for full unthrottled official-Store speed!
        // - If PS4 BGFT rejects the URL (TLS 1.3 / cert / error) or stalls at 0 bytes for 15s, we
        //   transparently fall back to the 24 MB RAM Read-Ahead StreamProxy with zero user effort.
        std::string resolved = meta.final_url.empty() ? clean_url : meta.final_url;
        bool short_url = !resolved.empty() && resolved.size() <= 900;
        bool final_is_http = short_url && (resolved.rfind("http://", 0) == 0);
        bool final_is_https = short_url && (resolved.rfind("https://", 0) == 0);
        bool allow_direct_https = cfg_.direct_https_bgft && final_is_https;
        bool prefer_direct = !force_proxy && headers.empty() && (final_is_http || allow_direct_https);
        std::string reg_url = prefer_direct ? resolved : clean_url;

        manifest_url = stream_proxy_.register_stream(
            task_id,
            reg_url,
            title,
            meta.effective_size(),
            meta.digest_hex,
            headers,
            prefer_direct,
            &via_proxy,
            meta.head_cache,
            allow_direct_https
        );
    }

    // Step 3: Register & start native BGFT simultaneous download+install task (1x space, zero temp file!)
    // On speculative Direct BGFT attempts, set allow_uninstall=false so we try RAM Proxy before uninstalling anything.
    StreamInstallResult sres = pkg_installer::register_and_start_stream(meta, manifest_url, title, "", via_proxy);

    // Immediate synchronous fallback: if Direct BGFT registration/start failed (not self-update conflict),
    // automatically retry through 24 MB RAM Read-Ahead StreamProxy without surfacing an error!
    bool is_self_update_conflict =
        (meta.title_id == "PKGS00001") &&
        (sres.error_code == static_cast<int32_t>(0x80990015) ||
         sres.error_code == static_cast<int32_t>(0x80990088));

    if (!sres.ok && !sres.already_installed && !via_proxy && !is_archive && !is_self_update_conflict) {
        force_proxy = true;
        manifest_url = stream_proxy_.register_stream(
            task_id,
            clean_url,
            title,
            meta.effective_size(),
            meta.digest_hex,
            headers,
            false,
            &via_proxy,
            meta.head_cache,
            false
        );
        sres = pkg_installer::register_and_start_stream(meta, manifest_url, title, "", true);
    }

    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const DownloadTask& t) { return t.id == task_id; });
        if (it == tasks_.end()) {
            if (sres.ok && sres.task_id >= 0) pkg_installer::cancel_stream(sres.task_id);
            stream_proxy_.unregister_stream(task_id);
            return;
        }

        // If user paused or deleted while probing
        if (it->state != TaskState::Downloading) {
            if (sres.ok && sres.task_id >= 0) {
                if (it->state == TaskState::Paused) {
                    it->bgft_task_id = sres.task_id;
                    pkg_installer::pause_stream(sres.task_id);
                } else {
                    pkg_installer::cancel_stream(sres.task_id);
                    stream_proxy_.unregister_stream(task_id);
                }
            }
            save_queue_locked();
            return;
        }

        it->content_id = meta.content_id;
        if (it->title_id.empty()) it->title_id = meta.title_id;
        it->content_type = meta.content_type;
        it->digest_hex = meta.digest_hex;
        it->total_bytes = meta.effective_size();
        it->supports_range = meta.supports_range;
        it->via_proxy = via_proxy;
        it->force_proxy = force_proxy;
        it->is_archive = is_archive;
        it->archive_entry_name = archive_entry_name;
        it->archive_stored_direct = archive_stored_direct;
        it->archive_data_offset = archive_data_offset;
        it->upstream_speed_bps = 0.0;
        it->ram_buffer_percent = -1;
        it->ram_buffer_full = false;

        if (sres.already_installed) {
            it->state = TaskState::Installed;
            it->downloaded_bytes = it->total_bytes;
            it->install_percent = 100;
            it->bgft_task_id = -1;
            stream_proxy_.unregister_stream(task_id);
            push_toast(cfg_.is_arabic() ? ("مثبّت مسبقاً: " + title) : ("Already installed: " + title));
        } else if (!sres.ok) {
            bool retry_self_update =
                (meta.title_id == "PKGS00001") &&
                (sres.error_code == static_cast<int32_t>(0x80990015) ||
                 sres.error_code == static_cast<int32_t>(0x80990088));
            stream_proxy_.unregister_stream(task_id);
            it->bgft_task_id = -1;

            if (retry_self_update) {
                // PS4 BGFT may refuse to overwrite the currently running foreground app;
                // fall back cleanly to downloading the small ~10 MB update PKG and installing via AppInstUtil!
                std::string dl_dir;
                {
                    std::lock_guard<std::mutex> clk(config::mutex());
                    dl_dir = cfg_.download_dir;
                }
                config::ensure_dir(dl_dir);
                it->stream_mode = false;
                it->part_path = dl_dir + "/" + it->id + ".pkg.part";
                it->final_path = dl_dir + "/" + it->id + ".pkg";
                it->state = TaskState::Queued;
                it->error_message.clear();
                cv_.notify_all();
                push_toast(cfg_.is_arabic()
                    ? ("جاري تنزيل وتثبيت التحديث مباشرة: " + title)
                    : ("Downloading & applying self-update: " + title));
            } else {
                it->state = TaskState::Error;
                it->error_message = sres.message;
                push_toast(cfg_.is_arabic() ? ("فشل التثبيت المباشر: " + sres.message) : ("Stream-Install failed: " + sres.message));
            }
        } else {
            int64_t started_ms = now_steady_ms();
            it->bgft_task_id = sres.task_id;
            it->bgft_seen_active = false;
            it->stream_started_ms = started_ms;
            it->reset_speed_samples(started_ms, 0);
            it->error_message.clear();
            if (is_archive) {
                push_toast(cfg_.is_arabic()
                    ? ("فك ضغط وتثبيت مباشر (" + archive_tag + "): " + title)
                    : ("Live-Extracting & Installing (" + archive_tag + "): " + title));
            } else if (!via_proxy) {
                push_toast(cfg_.is_arabic()
                    ? ("تثبيت مباشر (أغلق التطبيق أو وضع السكون للسرعة القصوى!): " + title)
                    : ("Direct BGFT (Close app / Rest Mode for MAX speed!): " + title));
            } else {
                push_toast(cfg_.is_arabic()
                    ? ("جاري التثبيت عبر بروكسي الرام السريع (1x): " + title)
                    : ("Stream-Installing via RAM Proxy (1x): " + title));
            }
        }
        save_queue_locked();
    }

    // Auto-enqueue any extra .pkg files found inside a multi-PKG archive!
    for (const auto& [entry_name, entry_sz] : extra_archive_pkgs) {
        auto slash = entry_name.find_last_of("/\\");
        std::string base = (slash == std::string::npos) ? entry_name : entry_name.substr(slash + 1);
        enqueue(base, clean_url + "#entry=" + entry_name, "", entry_sz, headers);
    }
}

void DownloadManager::poll_active_streams() {
    struct ActiveRef {
        std::string id;
        int32_t bgft_id;
    };
    std::vector<ActiveRef> active;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& t : tasks_) {
            if (t.stream_mode && t.state == TaskState::Downloading && t.bgft_task_id >= 0) {
                active.push_back({t.id, t.bgft_task_id});
            }
        }
    }

    int64_t now_ms = now_steady_ms();
    bool need_save = false;
    std::vector<int32_t> bgft_to_cancel;

    for (const auto& ref : active) {
        StreamProgress sp = pkg_installer::get_stream_progress(ref.bgft_id);
        StreamStats pstats = stream_proxy_.stats_for(ref.id);

        std::lock_guard<std::mutex> lk(mtx_);
        auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const DownloadTask& t) { return t.id == ref.id; });
        if (it == tasks_.end() || it->state != TaskState::Downloading || it->bgft_task_id != ref.bgft_id) {
            continue;
        }

        if (!sp.found) {
            // Task left PS4 BGFT active queue
            if (it->bgft_seen_active) {
                bool reached_end = (it->total_bytes > 0 &&
                                    (it->downloaded_bytes >= it->total_bytes ||
                                     (it->downloaded_bytes * 100ULL >= it->total_bytes * 98ULL))) ||
                                   (it->install_percent >= 99);
                if (reached_end) {
                    it->state = TaskState::Installed;
                    it->downloaded_bytes = it->total_bytes;
                    it->install_percent = 100;
                    it->speed_bps = 0.0;
                    it->upstream_speed_bps = 0.0;
                    it->ram_buffer_percent = -1;
                    it->ram_buffer_full = false;
                    it->bgft_task_id = -1;
                    stream_proxy_.unregister_stream(it->id);
                    pkg_installer::notify_system("Installed: " + it->title);
                    push_toast(cfg_.is_arabic() ? ("تم التثبيت بنجاح: " + it->title) : ("Installed: " + it->title));
                } else {
                    it->state = TaskState::Paused;
                    it->speed_bps = 0.0;
                    it->upstream_speed_bps = 0.0;
                    it->ram_buffer_percent = -1;
                    it->ram_buffer_full = false;
                    it->bgft_task_id = -1;
                }
                need_save = true;
            }
            continue;
        }

        it->bgft_seen_active = true;

        bool direct_https_stalled_zero =
            (!it->via_proxy && !it->force_proxy && !it->is_archive &&
             it->downloaded_bytes == 0 && sp.transferred == 0 && sp.preparing_percent == 0 &&
             it->url.rfind("https://", 0) == 0 &&
             it->stream_started_ms > 0 && (now_ms - it->stream_started_ms) >= 15000);

        if (sp.error_code != 0 || direct_https_stalled_zero) {
            // Transparent auto-fallback: if Direct BGFT (e.g. HTTPS TLS 1.3 or cert mismatch)
            // failed or stalled before transferring any bytes, immediately retry via RAM Read-Ahead StreamProxy!
            if (!it->via_proxy && !it->force_proxy && !it->is_archive && it->downloaded_bytes == 0) {
                bgft_to_cancel.push_back(ref.bgft_id);
                it->force_proxy = true;
                it->bgft_task_id = -1;
                it->bgft_seen_active = false;
                it->stream_started_ms = 0;
                it->state = TaskState::Queued;
                it->speed_bps = 0.0;
                it->upstream_speed_bps = 0.0;
                it->ram_buffer_percent = -1;
                it->ram_buffer_full = false;
                it->error_message.clear();
                push_toast(cfg_.is_arabic()
                    ? ("تحويل تلقائي لبروكسي الرام السريع: " + it->title)
                    : ("Auto-switching to RAM Proxy: " + it->title));
                cv_.notify_all();
                need_save = true;
                continue;
            }

            char buf[64];
            std::snprintf(buf, sizeof(buf), "BGFT error: 0x%08X", static_cast<uint32_t>(sp.error_code));
            it->state = TaskState::Error;
            it->error_message = buf;
            it->speed_bps = 0.0;
            it->upstream_speed_bps = 0.0;
            it->ram_buffer_percent = -1;
            it->ram_buffer_full = false;
            it->bgft_task_id = -1;
            stream_proxy_.unregister_stream(it->id);
            push_toast(cfg_.is_arabic() ? ("خطأ في التثبيت المباشر: " + it->error_message) : it->error_message);
            need_save = true;
            continue;
        }

        if (sp.total > 0) it->total_bytes = sp.total;
        if (sp.transferred >= it->downloaded_bytes) {
            it->downloaded_bytes = sp.transferred;
        }

        if (it->via_proxy && pstats.ring_capacity_bytes > 0) {
            int rpct = static_cast<int>((pstats.ring_buffered_bytes * 100ULL) / pstats.ring_capacity_bytes);
            if (rpct > 100) rpct = 100;
            it->ram_buffer_percent = rpct;
            it->ram_buffer_full = pstats.ring_full;
            it->upstream_speed_bps = pstats.upstream_speed_bps;
        } else {
            it->ram_buffer_percent = -1;
            it->ram_buffer_full = false;
            it->upstream_speed_bps = 0.0;
        }

        if (it->total_bytes > 0) {
            int pct = static_cast<int>((it->downloaded_bytes * 100ULL) / it->total_bytes);
            if (pct > 100) pct = 100;
            it->install_percent = pct;
        } else if (sp.local_copy_percent > 0) {
            it->install_percent = sp.local_copy_percent;
        }

        // Compute HONEST real average throughput over a 4.5s rolling window of committed BGFT bytes.
        // Never freeze or substitute stale burst speeds when BGFT pauses or stalls!
        if (it->last_polled_ms == 0) {
            it->reset_speed_samples(now_ms, it->downloaded_bytes);
        } else if (now_ms - it->last_polled_ms >= 250) {
            it->record_speed_sample(now_ms, it->downloaded_bytes);
            // Only during initial pre-buffering (0 bytes reported by BGFT yet), reflect active proxy speed
            if (it->downloaded_bytes == 0 && it->via_proxy && pstats.speed_bps > 0.0) {
                it->speed_bps = pstats.speed_bps;
            }
        }

        if (sp.completed) {
            it->state = TaskState::Installed;
            if (it->total_bytes > 0) it->downloaded_bytes = it->total_bytes;
            it->install_percent = 100;
            it->speed_bps = 0.0;
            it->upstream_speed_bps = 0.0;
            it->ram_buffer_percent = -1;
            it->ram_buffer_full = false;
            it->bgft_task_id = -1;
            stream_proxy_.unregister_stream(it->id);
            pkg_installer::notify_system("Installed: " + it->title);
            push_toast(cfg_.is_arabic() ? ("تم التثبيت بنجاح: " + it->title) : ("Installed: " + it->title));
            need_save = true;
        }
    }

    for (int32_t tid : bgft_to_cancel) {
        pkg_installer::cancel_stream(tid);
    }

    if (need_save) {
        std::lock_guard<std::mutex> lk(mtx_);
        save_queue_locked();
    }
}

void DownloadManager::process_download(const std::string& task_id) {
    std::string url;
    std::string part_path;
    std::string final_path;
    std::string title;
    std::map<std::string, std::string> headers;
    uint64_t expected_total = 0;

    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const DownloadTask& t) { return t.id == task_id; });
        if (it == tasks_.end() || it->state != TaskState::Queued) return;
        it->state = TaskState::Downloading;
        it->error_message.clear();
        it->speed_bps = 0.0;
        url = it->url;
        part_path = it->part_path;
        final_path = it->final_path;
        title = it->title;
        headers = it->custom_headers;
        expected_total = it->total_bytes;
        save_queue_locked();
    }

    std::string dl_dir;
    {
        std::lock_guard<std::mutex> clk(config::mutex());
        dl_dir = cfg_.download_dir;
    }
    config::ensure_dir(dl_dir);
    uint64_t resume_offset = get_file_size(part_path);

    CurlWriteContext ctx;
    ctx.mgr = this;
    ctx.mtx = &mtx_;
    ctx.stop_flag = &stop_flag_;
    ctx.cancel_id = &cancel_current_id_;
    ctx.pause_id = &pause_current_id_;
    ctx.task_id = task_id;
    ctx.part_path = part_path;
    ctx.resume_offset = resume_offset;
    ctx.written_total = resume_offset;
    ctx.content_total = expected_total;
    ctx.tasks = &tasks_;

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (auto* t = ctx.find_task_locked()) {
            t->state = TaskState::Error;
            t->error_message = "curl_easy_init failed";
            save_queue_locked();
        }
        return;
    }
    ctx.curl = curl;

    struct curl_slist* hdr_list = nullptr;
    for (const auto& [k, v] : headers) {
        std::string h = k + ": " + v;
        hdr_list = curl_slist_append(hdr_list, h.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "PS4-PKG-Store/2.0 (OpenOrbis)");
    if (hdr_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
    }
    if (resume_offset > 0) {
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(resume_offset));
    }

    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    CURLcode res = curl_easy_perform(curl);
    long final_http = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &final_http);

    if (ctx.fp) {
        std::fflush(ctx.fp);
        int fd = fileno(ctx.fp);
        if (fd >= 0) fsync(fd);
        std::fclose(ctx.fp);
        ctx.fp = nullptr;
    }

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);

    bool already_complete = (final_http == 416 && resume_offset > 0 &&
                             (expected_total == 0 || resume_offset >= expected_total));

    std::lock_guard<std::mutex> lk(mtx_);
    if (cancel_current_id_ == task_id) {
        cancel_current_id_.clear();
        std::remove(part_path.c_str());
        return;
    }

    DownloadTask* t = ctx.find_task_locked();
    if (!t) return;

    t->speed_bps = 0.0;
    t->downloaded_bytes = get_file_size(part_path);
    if (ctx.content_total > 0) t->total_bytes = ctx.content_total;
    t->supports_range = ctx.supports_range;

    if (ctx.aborted_by_pause || stop_flag_.load()) {
        if (pause_current_id_ == task_id) pause_current_id_.clear();
        t->state = TaskState::Paused;
        save_queue_locked();
        return;
    }

    if ((res == CURLE_OK && final_http >= 200 && final_http < 300) || already_complete) {
        if (t->total_bytes == 0) t->total_bytes = t->downloaded_bytes;
        if (std::rename(part_path.c_str(), final_path.c_str()) == 0) {
            if (cfg_.auto_install) {
                t->state = TaskState::Installing;
                t->install_percent = 0;
            } else {
                t->state = TaskState::Downloaded;
            }
            pkg_installer::notify_system("Download complete: " + title);
            push_toast(cfg_.is_arabic() ? ("اكتمل التحميل: " + title) : ("Downloaded: " + title));
        } else {
            t->state = TaskState::Error;
            t->error_message = "Failed to finalize .pkg file";
        }
        save_queue_locked();
        return;
    }

    if (!ctx.http_error && final_http == 0 && t->retry_count < 3 && !stop_flag_.load()) {
        t->retry_count++;
        t->state = TaskState::Queued;
        t->error_message = "Reconnecting (" + std::to_string(t->retry_count) + "/3)...";
        save_queue_locked();
        return;
    }

    t->state = TaskState::Error;
    if (final_http >= 400) {
        t->error_message = "HTTP " + std::to_string(final_http);
    } else {
        t->error_message = curl_easy_strerror(res);
    }
    save_queue_locked();
}

void DownloadManager::process_install(const std::string& task_id) {
    std::string final_path;
    std::string title;

    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const DownloadTask& t) { return t.id == task_id; });
        if (it == tasks_.end() || it->state != TaskState::Installing) return;
        final_path = it->final_path;
        title = it->title;
    }

    InstallResult res = pkg_installer::install_local_pkg(
        final_path,
        title,
        "",
        [this, task_id](int pct) {
            std::lock_guard<std::mutex> lk(mtx_);
            for (auto& t : tasks_) {
                if (t.id == task_id) {
                    t.install_percent = pct;
                    break;
                }
            }
        }
    );

    std::lock_guard<std::mutex> lk(mtx_);
    for (auto& t : tasks_) {
        if (t.id != task_id) continue;
        if (res.ok) {
            t.state = TaskState::Installed;
            t.install_percent = 100;
            t.error_message.clear();
            if (cfg_.auto_delete_after_install) {
                std::remove(final_path.c_str());
            }
            push_toast(cfg_.is_arabic() ? ("تم التثبيت بنجاح: " + title) : ("Installed: " + title));
        } else {
            t.state = TaskState::Error;
            t.error_message = res.message;
            push_toast(cfg_.is_arabic() ? ("فشل التثبيت: " + res.message) : ("Install failed: " + res.message));
        }
        save_queue_locked();
        break;
    }
}
