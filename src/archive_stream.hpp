#pragma once

#include "pkg_installer.hpp"
#include "thread_util.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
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

// Detects archive type from URL path extension (.zip, .rar, .7z), including percent-encoded paths.
ArchiveType detect_by_url(const std::string& url);

// Human-readable name ("ZIP", "RAR", "7Z", "").
const char* archive_type_name(ArchiveType type);

// Splits "https://.../pack.zip#entry=game.pkg" into clean URL + optional entry name.
void split_url_and_entry(const std::string& raw_url, std::string& out_url, std::string& out_entry);

// Removes any stale rolling block files (*.bin) left in cache_dir after an unclean power-off.
void cleanup_stream_cache(const std::string& cache_dir);

// ezRemote-Client-inspired rolling-block stream buffer (SplitFile pattern):
// Stores extracted PKG bytes in 4 MB rolling block files, throttles extraction at most 32 MB ahead
// of the reader, pins block 0 (0..4 MB) for BGFT header/SFO re-reads, and auto-deletes blocks
// behind the sequential read cursor so peak temp disk footprint stays ~32-48 MB even for 50 GB games.
class RollingStreamBuffer {
public:
    static constexpr size_t kBlockSize = 4 * 1024 * 1024;           // 4 MB per rolling block
    static constexpr uint64_t kMaxAheadBytes = 32 * 1024 * 1024;    // 32 MB max write-ahead
    static constexpr size_t kKeepBehindBlocks = 4;                  // Keep 4 blocks behind seq cursor

    RollingStreamBuffer(std::string cache_dir, std::string session_id);
    ~RollingStreamBuffer();

    RollingStreamBuffer(const RollingStreamBuffer&) = delete;
    RollingStreamBuffer& operator=(const RollingStreamBuffer&) = delete;

    // Writer side (called from single ArchiveRollingSession extractor thread).
    bool write(const uint8_t* data, size_t len);
    void finish_eof();
    void fail(const std::string& err);

    // Reader side (thread-safe; may be called concurrently from StreamProxy HTTP handlers).
    // Returns >0 bytes read, 0 on EOF, or -1 on error/abort.
    ssize_t read_at(uint64_t offset, uint8_t* dst, size_t len);

    // Immediately aborts writer & readers and deletes all block files from disk.
    void abort();

    std::string last_error() const;
    uint64_t written_bytes() const;

private:
    struct Block {
        std::string path;
        int fd = -1;
        size_t size = 0;
        bool deleted = false;
    };

    bool ensure_block_open_locked(size_t block_idx);
    void prune_old_blocks_locked();
    void cleanup_all_blocks_locked();

    std::string cache_dir_;
    std::string session_id_;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<Block> blocks_;
    uint64_t written_bytes_ = 0;
    uint64_t seq_read_end_ = 0;
    uint64_t max_read_req_ = 0;
    bool eof_ = false;
    bool failed_ = false;
    bool aborted_ = false;
    std::string error_;
};

// Runs a single linear libarchive decompression pass on a 1 MB native worker thread into a
// RollingStreamBuffer so PS4 BGFT can issue arbitrary HEAD + Range requests at 100+ MB/s
// without ever restarting LZMA2/RAR5/Deflate decompression!
class ArchiveRollingSession {
public:
    ArchiveRollingSession() = default;
    ~ArchiveRollingSession();

    ArchiveRollingSession(const ArchiveRollingSession&) = delete;
    ArchiveRollingSession& operator=(const ArchiveRollingSession&) = delete;

    bool start(
        const std::string& cache_dir,
        const std::string& session_id,
        const std::string& url,
        const std::map<std::string, std::string>& headers,
        const std::string& entry_name
    );

    void stop();
    ssize_t read_at(uint64_t offset, uint8_t* dst, size_t len);
    std::string last_error() const;

private:
    void run_extractor();

    std::string url_;
    std::map<std::string, std::string> headers_;
    std::string entry_name_;
    mutable std::mutex stop_mtx_;
    std::shared_ptr<RollingStreamBuffer> buffer_;
    std::atomic<bool> running_{false};
    thread_util::JoinableThread worker_;
};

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
