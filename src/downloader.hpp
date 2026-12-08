#pragma once

#include "config.hpp"
#include "stream_proxy.hpp"
#include "thread_util.hpp"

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
    std::string content_id;
    std::string url;
    std::string part_path;
    std::string final_path;
    std::string digest_hex;
    std::map<std::string, std::string> custom_headers;

    TaskState state = TaskState::Queued;
    bool stream_mode = true;      // True = simultaneous download + install via BGFT (1x space, zero temp file)
    bool via_proxy = false;       // True = BGFT pulls through embedded zero-disk StreamProxy
    bool force_proxy = false;     // True = auto-fallback from direct BGFT to RAM Read-Ahead StreamProxy
    bool is_archive = false;      // True = live-extracting .pkg from remote .zip / .rar / .7z
    std::string archive_entry_name;
    bool archive_stored_direct = false;
    uint64_t archive_data_offset = 0;
    uint32_t content_type = 0x1A; // 0x1A=GD, 0x1B=AC, 0x1C=AL, 0x1E=DP
    int32_t bgft_task_id = -1;
    bool bgft_seen_active = false;

    uint64_t downloaded_bytes = 0;
    uint64_t total_bytes = 0;
    double speed_bps = 0.0;
    double upstream_speed_bps = 0.0;
    int ram_buffer_percent = -1;  // 0..100 when RAM Read-Ahead Proxy is active, -1 otherwise
    bool ram_buffer_full = false; // True when RAM ring is full and waiting on PS4 BGFT to drain
    int64_t stream_started_ms = 0;
    int install_percent = 0;
    int retry_count = 0;
    bool supports_range = true;
    std::string error_message;
    int64_t created_at = 0;

    // Internal polling telemetry for accurate multi-second rolling BGFT throughput
    uint64_t last_polled_bytes = 0;
    int64_t last_polled_ms = 0;
    struct SpeedSample {
        int64_t ms = 0;
        uint64_t bytes = 0;
    };
    static constexpr size_t kSpeedWindowCap = 20;
    SpeedSample speed_samples[kSpeedWindowCap]{};
    size_t speed_sample_count = 0;
    size_t speed_sample_head = 0;

    void reset_speed_samples(int64_t now_ms, uint64_t bytes) {
        speed_sample_count = 1;
        speed_sample_head = 1 % kSpeedWindowCap;
        speed_samples[0] = {now_ms, bytes};
        last_polled_ms = now_ms;
        last_polled_bytes = bytes;
        speed_bps = 0.0;
    }

    void record_speed_sample(int64_t now_ms, uint64_t bytes) {
        speed_samples[speed_sample_head] = {now_ms, bytes};
        speed_sample_head = (speed_sample_head + 1) % kSpeedWindowCap;
        if (speed_sample_count < kSpeedWindowCap) {
            ++speed_sample_count;
        }

        // Pick oldest sample within ~4.5 seconds for honest, jitter-free real throughput
        size_t start_idx = (speed_sample_head + kSpeedWindowCap - speed_sample_count) % kSpeedWindowCap;
        SpeedSample ref = speed_samples[start_idx];
        for (size_t i = 0; i < speed_sample_count; ++i) {
            size_t idx = (start_idx + i) % kSpeedWindowCap;
            int64_t age = now_ms - speed_samples[idx].ms;
            if (age <= 4500 && age >= 250) {
                ref = speed_samples[idx];
                break;
            }
        }

        int64_t dt_ms = now_ms - ref.ms;
        if (dt_ms >= 250) {
            uint64_t dbytes = (bytes > ref.bytes) ? (bytes - ref.bytes) : 0;
            if (dbytes == 0 && dt_ms >= 2000) {
                speed_bps = 0.0;
            } else {
                speed_bps = static_cast<double>(dbytes) / (dt_ms / 1000.0);
            }
        }
        last_polled_ms = now_ms;
        last_polled_bytes = bytes;
    }

    float progress_ratio() const {
        if (state == TaskState::Installed) return 1.0f;
        if (!stream_mode && state == TaskState::Installing) return install_percent / 100.0f;
        if (state == TaskState::Downloaded) return 1.0f;
        if (total_bytes == 0) return install_percent / 100.0f;
        float r = static_cast<float>(downloaded_bytes) / static_cast<float>(total_bytes);
        return r > 1.0f ? 1.0f : (r < 0.0f ? 0.0f : r);
    }
};

class DownloadManager {
public:
    explicit DownloadManager(AppConfig& cfg);
    ~DownloadManager();

    // Starts embedded zero-disk StreamProxy, loads persisted queue.json, and starts worker thread.
    void start();
    void stop();

    int stream_proxy_port() const { return stream_proxy_.port(); }
    bool is_stream_proxy_running() const { return stream_proxy_.is_running(); }
    StreamProxy& stream_proxy() { return stream_proxy_; }

    // Enqueues a new PKG URL for direct stream-install (or legacy disk download if stream_install is disabled).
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
    void process_stream_start(const std::string& task_id);
    void poll_active_streams();
    void process_download(const std::string& task_id);
    void process_install(const std::string& task_id);
    void push_toast(const std::string& msg);
    std::string make_safe_id(const std::string& seed);

    AppConfig& cfg_;
    StreamProxy stream_proxy_;
    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<DownloadTask> tasks_;
    std::string pending_toast_;
    std::atomic<bool> stop_flag_{false};
    std::string cancel_current_id_;
    std::string pause_current_id_;
    thread_util::JoinableThread worker_;
};
