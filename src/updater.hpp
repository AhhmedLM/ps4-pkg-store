#pragma once

#include "thread_util.hpp"

#include <atomic>
#include <mutex>
#include <string>

struct UpdateInfo {
    bool checked = false;
    bool checking = false;
    bool update_available = false;
    std::string current_version;
    std::string latest_version;
    std::string release_title;
    std::string download_url;
    std::string error;
};

class AppUpdater {
public:
    explicit AppUpdater(std::string current_version, std::string repo = "AhhmedLM/ps4-pkg-store");
    ~AppUpdater();

    void check_async();
    void stop();
    UpdateInfo snapshot() const;

    // Compares two semver strings like "1.3.0" and "v1.4.0". Returns >0 if b > a.
    static int compare_versions(const std::string& a, const std::string& b);

private:
    void worker_check();

    std::string current_version_;
    std::string repo_;
    mutable std::mutex mtx_;
    UpdateInfo info_;
    std::atomic<bool> checking_{false};
    std::atomic<bool> stop_flag_{false};
    thread_util::JoinableThread worker_;
};
