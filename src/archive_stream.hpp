#pragma once

#include "pkg_installer.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace archive_stream {

enum class ArchiveType {
    None,
    Zip,
    Rar,
    SevenZip
};

struct ArchivePkgEntry {
    std::string entry_name;
    uint64_t uncompressed_size = 0;
    bool is_stored_zip = false;
    uint64_t zip_data_offset = 0;
    std::vector<uint8_t> head_cache; // First <=64 KB of extracted PKG for instant BGFT header Range probes
    PkgMetadata pkg_meta;
};

struct ArchiveProbeResult {
    bool ok = false;
    ArchiveType type = ArchiveType::None;
    std::string final_url;
    uint64_t archive_size = 0;
    std::vector<ArchivePkgEntry> pkg_entries;
    std::string error;
};

// Detects archive type from magic bytes (PK\x03\x04, Rar!\x1A\x07, 7z\xBC\xAF\x27\x1C).
ArchiveType detect_by_magic(const uint8_t* data, size_t len);

// Detects archive type from URL path extension (.zip, .rar, .7z).
ArchiveType detect_by_url(const std::string& url);

// Human-readable name ("ZIP", "RAR", "7Z", "").
const char* archive_type_name(ArchiveType type);

// Splits "https://.../pack.zip#entry=game.pkg" into clean URL + optional entry name.
void split_url_and_entry(const std::string& raw_url, std::string& out_url, std::string& out_entry);

// Zero-disk remote archive probe: locates .pkg entries inside a remote .zip / .rar / .7z
// over HTTP Range requests (or sequential stream), parses the 4 KB PKG header of the target
// entry in RAM, and detects uncompressed ZIP Store entries for O(1) direct byte-range passthrough.
ArchiveProbeResult probe_remote_archive(
    const std::string& url,
    const std::map<std::string, std::string>& headers = {},
    const std::string& wanted_entry = ""
);

// Zero-disk live streaming extractor: downloads and decompresses `entry_name` from a remote
// .zip / .rar / .7z on the fly in RAM, delivering bytes [range_start, range_start + range_len)
// via `on_chunk` without writing any temporary files to disk.
bool stream_archive_entry(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& entry_name,
    uint64_t range_start,
    uint64_t range_len,
    const std::atomic<bool>& running,
    std::function<bool(const uint8_t* data, size_t len)> on_chunk,
    std::string* out_error = nullptr
);

} // namespace archive_stream
