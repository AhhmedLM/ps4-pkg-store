#pragma once

#include "thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct CatalogItem {
    std::string id;
    std::string title;
    std::string title_ar;
    std::string title_id;
    std::string version;
    std::string category; // "Apps", "Emulators", "Tools", "Games", "Media"
    std::string author;
    std::string description;
    std::string description_ar;
    std::string pkg_url;
    std::string icon_url;
    uint64_t size_bytes = 0;
    std::string size_label;

    const std::string& display_title(bool arabic) const {
        return (arabic && !title_ar.empty()) ? title_ar : title;
    }
    const std::string& display_desc(bool arabic) const {
        return (arabic && !description_ar.empty()) ? description_ar : description;
    }
};

class CatalogManager {
public:
    explicit CatalogManager(const std::string& data_dir);
    ~CatalogManager();

    // Starts an asynchronous fetch of the given catalog URL (or "builtin://homebrew").
    void fetch_async(const std::string& source_url, const std::string& source_name);
    void stop();

    // Synchronous parser helper (used in unit tests and offline parsing).
    static bool parse_json(const std::string& json_text, std::vector<CatalogItem>& out_items, std::string& out_error);

    // Built-in curated open-source PS4 Homebrew catalog (official GitHub releases).
    static std::vector<CatalogItem> builtin_homebrew_items();

    bool is_loading() const { return loading_.load(); }
    std::string status_message() const;
    std::string active_source_name() const;
    std::vector<CatalogItem> items_snapshot() const;
    std::vector<std::string> categories_snapshot() const;

private:
    void worker_fetch(std::string source_url, std::string source_name);

    std::string data_dir_;
    mutable std::mutex mtx_;
    std::vector<CatalogItem> items_;
    std::string active_name_;
    std::string status_msg_;
    std::atomic<bool> loading_{false};
    std::atomic<bool> stop_flag_{false};
    thread_util::JoinableThread worker_;
};
