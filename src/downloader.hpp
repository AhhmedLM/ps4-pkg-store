#pragma once

#include "config.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

enum class TaskState {
    Queued,
    Downloading,
    Paused,
    Downloaded,
    Installing,
    Installed,
    Error
};

std::string task_state_to_string(TaskState s);
TaskState task_state_from_string(const std::string& s);

struct DownloadTask {
    std::string id;
    std::string title;
    std::string title_id;
    std::string url;
    std::string part_path;
    std::string final_path;
    std::map<std::string, std::string> custom_headers;

    TaskState state = TaskState::Queued;
    uint64_t downloaded_bytes = 0;
    uint64_t total_bytes = 0;
    double speed_bps = 0.0;
    int install_percent = 0;
    int retry_count = 0;
    bool supports_range = true;
    std::string error_message;
    int64_t created_at = 0;

    float progress_ratio() const {
        if (state == TaskState::Installed) return 1.0f;
        if (state == TaskState::Installing) return install_percent / 100.0f;
        if (state == TaskState::Downloaded) return 1.0f;
        if (total_bytes == 0) return 0.0f;
        float r = static_cast<float>(downloaded_bytes) / static_cast<float>(total_bytes);
        return r > 1.0f ? 1.0f : (r < 0.0f ? 0.0f : r);
    }
};

class DownloadManager {
public:
    explicit DownloadManager(AppConfig& cfg);
    ~DownloadManager();

    // Starts background download/install worker thread and loads persisted queue.json.
    void start();
    void stop();

    // Enqueues a new PKG URL for resumable download & install. Returns task ID.
    std::string enqueue(
        const std::string& title,
        const std::string& url,
        const std::string& title_id = "",
        uint64_t expected_size = 0,
        const std::map<std::string, std::string>& headers = {}
    );

    // Controls
    void toggle_pause_resume(const std::string& task_id);
    void pause_task(const std::string& task_id);
    void resume_task(const std::string& task_id);
    void pause_all();
    void resume_all();
    void retry_task(const std::string& task_id);
    void install_task(const std::string& task_id);
    void remove_task(const std::string& task_id, bool delete_files = true);

    // Thread-safe snapshots
    std::vector<DownloadTask> tasks_snapshot() const;
    int active_count() const;
    bool has_active_download() const;
    std::string last_toast(); // consumes latest toast message for UI overlay

    // Persists queue.json atomically (safe for sudden power-off).
    void save_queue_locked();

private:
    void load_queue();
    void worker_loop();
    void process_download(const std::string& task_id);
    void process_install(const std::string& task_id);
    void push_toast(const std::string& msg);
    std::string make_safe_id(const std::string& seed);

    AppConfig& cfg_;
    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<DownloadTask> tasks_;
    std::string pending_toast_;
    std::atomic<bool> stop_flag_{false};
    std::string cancel_current_id_;
    std::string pause_current_id_;
    std::thread worker_;
};
