#include "archive_stream.hpp"
#include "config.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace archive_stream {

namespace {

std::string to_lower_str(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

uint16_t rd_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool is_pkg_entry_name(const std::string& raw_name) {
    if (raw_name.empty()) return false;
    // Skip macOS resource fork metadata
    if (raw_name.find("__MACOSX/") != std::string::npos) return false;
    auto slash = raw_name.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? raw_name : raw_name.substr(slash + 1);
    if (base.size() < 5) return false;
    if (base.rfind("._", 0) == 0) return false;
    std::string low = to_lower_str(base);
    return low.size() >= 4 && low.compare(low.size() - 4, 4, ".pkg") == 0;
}

// ---------------------------------------------------------------------------
// Seekable HTTP/1.1 Range Reader backed by a persistent libcurl handle
// (Zero disk writes; 256 KB heap read-ahead buffer)
// ---------------------------------------------------------------------------
class HttpRangeReader {
public:
    static constexpr size_t kProbeChunkSize  = 256 * 1024;       // 256 KB for metadata probe
    static constexpr size_t kStreamChunkSize = 4 * 1024 * 1024;  // 4 MB for high-speed streaming extraction

    HttpRangeReader(
        std::string url,
        const std::map<std::string, std::string>& headers,
        const std::atomic<bool>* running_flag = nullptr,
        size_t chunk_size = kProbeChunkSize
    ) : headers_(headers), running_(running_flag), chunk_size_(chunk_size > 0 ? chunk_size : kProbeChunkSize) {
        url_.reserve(url.size() + 16);
        for (char c : url) {
            if (c == ' ') url_ += "%20";
            else url_.push_back(c);
        }
        curl_ = curl_easy_init();
        bool has_ua = false;
        for (const auto& [k, v] : headers_) {
            if (to_lower_str(k) == "user-agent") has_ua = true;
            std::string line = k + ": " + v;
            hdr_list_ = curl_slist_append(hdr_list_, line.c_str());
        }
        if (!has_ua) {
            hdr_list_ = curl_slist_append(hdr_list_, "User-Agent: PS4-PKG-Store/2.0 (OpenOrbis)");
        }
        buf_.reserve(chunk_size_);
    }

    ~HttpRangeReader() {
        if (hdr_list_) curl_slist_free_all(hdr_list_);
        if (curl_) curl_easy_cleanup(curl_);
    }

    HttpRangeReader(const HttpRangeReader&) = delete;
    HttpRangeReader& operator=(const HttpRangeReader&) = delete;

    // Fetches initial chunk [0..65535] to learn total_size, supports_range, final_url, and magic bytes.
    bool init(std::string& out_error) {
        if (!curl_) {
            out_error = "libcurl init failed";
            return false;
        }
        if (!fetch_range(0, 65535, out_error)) {
            return false;
        }
        if (buf_.empty()) {
            out_error = "Empty response from server";
            return false;
        }
        pos_ = 0;
        return true;
    }

    void reset_position() { pos_ = 0; }
    const std::string& final_url() const { return final_url_.empty() ? url_ : final_url_; }
    uint64_t total_size() const { return total_size_; }
    bool supports_range() const { return supports_range_; }
    const std::vector<uint8_t>& initial_buf() const { return buf_; }

    bool fetch_exact(uint64_t start, size_t len, std::vector<uint8_t>& out, std::string& out_error) {
        out.clear();
        if (total_size_ > 0 && start >= total_size_) return true;
        uint64_t end = start + len - 1;
        if (total_size_ > 0 && end >= total_size_) end = total_size_ - 1;
        if (start >= buf_start_ && end < buf_start_ + buf_.size()) {
            size_t off = static_cast<size_t>(start - buf_start_);
            size_t cnt = static_cast<size_t>(end - start + 1);
            out.assign(buf_.begin() + off, buf_.begin() + off + cnt);
            return true;
        }
        if (!fetch_range(start, end, out_error)) return false;
        if (start >= buf_start_ && start < buf_start_ + buf_.size()) {
            size_t off = static_cast<size_t>(start - buf_start_);
            size_t avail = buf_.size() - off;
            size_t cnt = std::min<size_t>(avail, static_cast<size_t>(end - start + 1));
            out.assign(buf_.begin() + off, buf_.begin() + off + cnt);
        }
        return true;
    }

    // libarchive callbacks
    static la_ssize_t cb_read(struct archive*, void* client_data, const void** buffer) {
        auto* self = static_cast<HttpRangeReader*>(client_data);
        return self->do_read(buffer);
    }

    static la_int64_t cb_skip(struct archive*, void* client_data, la_int64_t request) {
        auto* self = static_cast<HttpRangeReader*>(client_data);
        return self->do_skip(request);
    }

    static la_int64_t cb_seek(struct archive*, void* client_data, la_int64_t offset, int whence) {
        auto* self = static_cast<HttpRangeReader*>(client_data);
        return self->do_seek(offset, whence);
    }

    const std::string& last_error() const { return last_err_; }

private:
    struct FetchCtx {
        HttpRangeReader* self = nullptr;
        std::vector<uint8_t>* dst = nullptr;
        uint64_t parsed_total = 0;
        bool parsed_range = false;
        long http_code = 0;
        size_t max_bytes = 0;
    };

    static size_t header_cb(char* ptr, size_t size, size_t nitems, void* userdata) {
        size_t len = size * nitems;
        auto* ctx = static_cast<FetchCtx*>(userdata);
        std::string line(ptr, len);
        std::string low = to_lower_str(line);
        if (low.rfind("accept-ranges:", 0) == 0 && low.find("bytes") != std::string::npos) {
            ctx->parsed_range = true;
        } else if (low.rfind("content-range:", 0) == 0) {
            ctx->parsed_range = true;
            auto slash = low.find('/');
            if (slash != std::string::npos) {
                try {
                    uint64_t tot = std::stoull(low.substr(slash + 1));
                    if (tot > 0) ctx->parsed_total = tot;
                } catch (...) {}
            }
        }
        return len;
    }

    static size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
        auto* ctx = static_cast<FetchCtx*>(userdata);
        if (ctx->self->running_ && !ctx->self->running_->load()) return 0;
        size_t bytes = size * nmemb;
        if (ctx->max_bytes > 0 && ctx->dst->size() >= ctx->max_bytes) {
            return 0; // Stop early if non-Range server sent whole 200 OK body
        }
        size_t take = bytes;
        if (ctx->max_bytes > 0 && ctx->dst->size() + take > ctx->max_bytes) {
            take = ctx->max_bytes - ctx->dst->size();
        }
        ctx->dst->insert(ctx->dst->end(), reinterpret_cast<uint8_t*>(ptr), reinterpret_cast<uint8_t*>(ptr) + take);
        return (take == bytes) ? bytes : 0;
    }

    static int xfer_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        auto* self = static_cast<HttpRangeReader*>(clientp);
        if (self->running_ && !self->running_->load()) return 1;
        return 0;
    }

    bool fetch_range(uint64_t start, uint64_t end, std::string& out_error) {
        if (running_ && !running_->load()) {
            out_error = "Aborted";
            return false;
        }
        if (total_size_ > 0) {
            if (start >= total_size_) {
                buf_.clear();
                buf_start_ = start;
                return true;
            }
            if (end >= total_size_) end = total_size_ - 1;
        }

        buf_.clear();
        buf_start_ = start;

        FetchCtx ctx;
        ctx.self = this;
        ctx.dst = &buf_;
        ctx.max_bytes = static_cast<size_t>(end - start + 1);

        char range_hdr[96];
        std::snprintf(range_hdr, sizeof(range_hdr), "%llu-%llu",
                      static_cast<unsigned long long>(start),
                      static_cast<unsigned long long>(end));

        curl_easy_reset(curl_);
        curl_easy_setopt(curl_, CURLOPT_URL, final_url_.empty() ? url_.c_str() : final_url_.c_str());
        curl_easy_setopt(curl_, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl_, CURLOPT_MAXREDIRS, 10L);
        curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(curl_, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl_, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(curl_, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl_, CURLOPT_BUFFERSIZE, 512L * 1024L);
        curl_easy_setopt(curl_, CURLOPT_TCP_NODELAY, 1L);
        curl_easy_setopt(curl_, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl_, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl_, CURLOPT_SSL_VERIFYHOST, 0L);
        curl_easy_setopt(curl_, CURLOPT_RANGE, range_hdr);
        if (hdr_list_) curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, hdr_list_);
        curl_easy_setopt(curl_, CURLOPT_HEADERFUNCTION, header_cb);
        curl_easy_setopt(curl_, CURLOPT_HEADERDATA, &ctx);
        curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(curl_, CURLOPT_WRITEDATA, &ctx);
        curl_easy_setopt(curl_, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl_, CURLOPT_XFERINFOFUNCTION, xfer_cb);
        curl_easy_setopt(curl_, CURLOPT_XFERINFODATA, this);

        CURLcode rc = curl_easy_perform(curl_);
        long code = 0;
        curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &code);
        const char* eff = nullptr;
        curl_easy_getinfo(curl_, CURLINFO_EFFECTIVE_URL, &eff);
        if (eff && eff[0] != '\0') final_url_ = eff;

        if (code >= 400) {
            out_error = "HTTP " + std::to_string(code);
            last_err_ = out_error;
            return false;
        }
        if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && !buf_.empty() && buf_.size() >= ctx.max_bytes)) {
            out_error = std::string("Network error: ") + curl_easy_strerror(rc);
            last_err_ = out_error;
            return false;
        }

        if (code == 206 || ctx.parsed_range) {
            supports_range_ = true;
        }
        if (ctx.parsed_total > 0) {
            total_size_ = ctx.parsed_total;
        } else if (total_size_ == 0 && code == 200) {
            curl_off_t cl = -1;
            curl_easy_getinfo(curl_, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
            if (cl > 0) total_size_ = static_cast<uint64_t>(cl);
        }
        return true;
    }

    la_ssize_t do_read(const void** buffer) {
        if (running_ && !running_->load()) return -1;
        if (total_size_ > 0 && pos_ >= total_size_) return 0;

        if (pos_ >= buf_start_ && pos_ < buf_start_ + buf_.size()) {
            size_t off = static_cast<size_t>(pos_ - buf_start_);
            size_t avail = buf_.size() - off;
            *buffer = buf_.data() + off;
            pos_ += avail;
            return static_cast<la_ssize_t>(avail);
        }

        if (!supports_range_ && pos_ > 0) {
            last_err_ = "Server does not support HTTP Range for archive seeking";
            return -1;
        }

        std::string err;
        uint64_t end = pos_ + chunk_size_ - 1;
        if (!fetch_range(pos_, end, err)) {
            return -1;
        }
        if (buf_.empty()) return 0;
        *buffer = buf_.data();
        size_t got = buf_.size();
        pos_ += got;
        return static_cast<la_ssize_t>(got);
    }

    la_int64_t do_skip(la_int64_t request) {
        if (request <= 0) return 0;
        uint64_t req = static_cast<uint64_t>(request);
        if (total_size_ > 0) {
            uint64_t rem = (pos_ < total_size_) ? (total_size_ - pos_) : 0;
            if (req > rem) req = rem;
        }
        pos_ += req;
        return static_cast<la_int64_t>(req);
    }

    la_int64_t do_seek(la_int64_t offset, int whence) {
        if (!supports_range_ || total_size_ == 0) return ARCHIVE_FATAL;
        int64_t target = 0;
        if (whence == SEEK_SET) {
            target = offset;
        } else if (whence == SEEK_CUR) {
            target = static_cast<int64_t>(pos_) + offset;
        } else if (whence == SEEK_END) {
            target = static_cast<int64_t>(total_size_) + offset;
        } else {
            return ARCHIVE_FATAL;
        }
        if (target < 0) return ARCHIVE_FATAL;
        if (static_cast<uint64_t>(target) > total_size_) target = static_cast<int64_t>(total_size_);
        pos_ = static_cast<uint64_t>(target);
        return static_cast<la_int64_t>(pos_);
    }

    std::string url_;
    std::string final_url_;
    std::map<std::string, std::string> headers_;
    const std::atomic<bool>* running_ = nullptr;
    size_t chunk_size_ = kProbeChunkSize;
    CURL* curl_ = nullptr;
    curl_slist* hdr_list_ = nullptr;

    uint64_t total_size_ = 0;
    bool supports_range_ = false;
    uint64_t pos_ = 0;
    uint64_t buf_start_ = 0;
    std::vector<uint8_t> buf_;
    std::string last_err_;
};

// Fast-path ZIP Central Directory parser to detect uncompressed (Store, method=0)
// PKG entries so StreamProxy can serve Range requests directly at O(1) wire speed!
bool detect_zip_store_offset(
    HttpRangeReader& reader,
    const std::string& target_entry,
    uint64_t& out_data_offset,
    uint64_t& out_size
) {
    uint64_t total = reader.total_size();
    if (!reader.supports_range() || total < 22) return false;

    size_t tail_len = static_cast<size_t>(std::min<uint64_t>(total, 65557));
    uint64_t tail_start = total - tail_len;
    std::vector<uint8_t> tail;
    std::string err;
    if (!reader.fetch_exact(tail_start, tail_len, tail, err) || tail.size() < 22) return false;

    // Search backwards for End of Central Directory signature 0x06054b50
    int eocd_pos = -1;
    for (int i = static_cast<int>(tail.size()) - 22; i >= 0; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            uint16_t comment_len = rd_le16(tail.data() + i + 20);
            if (static_cast<size_t>(i + 22 + comment_len) == tail.size()) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0) return false;

    uint32_t cd_size = rd_le32(tail.data() + eocd_pos + 12);
    uint32_t cd_offset = rd_le32(tail.data() + eocd_pos + 16);
    // Skip ZIP64 sentinel values (libarchive handles ZIP64 seamlessly)
    if (cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu || cd_size == 0 || cd_size > 8 * 1024 * 1024) {
        return false;
    }

    std::vector<uint8_t> cd;
    if (!reader.fetch_exact(cd_offset, cd_size, cd, err) || cd.size() < 46) return false;

    size_t p = 0;
    while (p + 46 <= cd.size()) {
        if (rd_le32(cd.data() + p) != 0x02014b50u) break;
        uint16_t method = rd_le16(cd.data() + p + 10);
        uint32_t comp_sz = rd_le32(cd.data() + p + 20);
        uint32_t uncomp_sz = rd_le32(cd.data() + p + 24);
        uint16_t name_len = rd_le16(cd.data() + p + 28);
        uint16_t extra_len = rd_le16(cd.data() + p + 30);
        uint16_t comm_len = rd_le16(cd.data() + p + 32);
        uint32_t lfh_off = rd_le32(cd.data() + p + 42);

        if (p + 46 + name_len > cd.size()) break;
        std::string name(reinterpret_cast<const char*>(cd.data() + p + 46), name_len);
        p += 46 + name_len + extra_len + comm_len;

        if (name != target_entry) continue;
        if (method != 0 || comp_sz != uncomp_sz || comp_sz == 0xFFFFFFFFu || lfh_off == 0xFFFFFFFFu) {
            return false; // Compressed or ZIP64 -> use libarchive streaming extractor
        }

        // Read 30-byte Local File Header + verify PK\x03\x04
        std::vector<uint8_t> lfh;
        if (!reader.fetch_exact(lfh_off, 30, lfh, err) || lfh.size() < 30) return false;
        if (rd_le32(lfh.data()) != 0x04034b50u) return false;
        uint16_t l_name = rd_le16(lfh.data() + 26);
        uint16_t l_extra = rd_le16(lfh.data() + 28);
        uint64_t data_off = static_cast<uint64_t>(lfh_off) + 30 + l_name + l_extra;
        if (data_off + uncomp_sz > total) return false;

        // Verify PKG magic (\x7FCNT) at data_off
        std::vector<uint8_t> magic;
        if (!reader.fetch_exact(data_off, 4, magic, err) || magic.size() < 4) return false;
        if (magic[0] == 0x7F && magic[1] == 'C' && magic[2] == 'N' && magic[3] == 'T') {
            out_data_offset = data_off;
            out_size = uncomp_sz;
            return true;
        }
        return false;
    }
    return false;
}

struct archive* open_libarchive_reader(HttpRangeReader& reader) {
    struct archive* a = archive_read_new();
    if (!a) return nullptr;
    archive_read_support_format_all(a);
    archive_read_support_filter_all(a);
    archive_read_set_callback_data(a, &reader);
    archive_read_set_read_callback(a, HttpRangeReader::cb_read);
    archive_read_set_skip_callback(a, HttpRangeReader::cb_skip);
    if (reader.supports_range() && reader.total_size() > 0) {
        archive_read_set_seek_callback(a, HttpRangeReader::cb_seek);
    }
    if (archive_read_open1(a) != ARCHIVE_OK) {
        archive_read_free(a);
        return nullptr;
    }
    return a;
}

} // namespace

ArchiveType detect_by_magic(const uint8_t* data, size_t len) {
    if (!data || len < 4) return ArchiveType::None;
    if (data[0] == 0x50 && data[1] == 0x4B &&
        ((data[2] == 0x03 && data[3] == 0x04) ||
         (data[2] == 0x05 && data[3] == 0x06) ||
         (data[2] == 0x07 && data[3] == 0x08))) {
        return ArchiveType::Zip;
    }
    if (len >= 6 &&
        data[0] == 'R' && data[1] == 'a' && data[2] == 'r' &&
        data[3] == '!' && data[4] == 0x1A && data[5] == 0x07) {
        return ArchiveType::Rar;
    }
    if (len >= 6 &&
        data[0] == 0x37 && data[1] == 0x7A && data[2] == 0xBC &&
        data[3] == 0xAF && data[4] == 0x27 && data[5] == 0x1C) {
        return ArchiveType::SevenZip;
    }
    return ArchiveType::None;
}

ArchiveType detect_by_url(const std::string& url) {
    std::string clean = url;
    auto hash = clean.find('#');
    if (hash != std::string::npos) clean = clean.substr(0, hash);
    auto q = clean.find('?');
    if (q != std::string::npos) clean = clean.substr(0, q);
    // Decode percent-encoded characters (e.g. %2E, %5D, %20)
    std::string decoded;
    decoded.reserve(clean.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < clean.size(); ++i) {
        if (clean[i] == '%' && i + 2 < clean.size()) {
            int hi = hex_val(clean[i + 1]);
            int lo = hex_val(clean[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(clean[i]);
    }
    while (!decoded.empty() && (decoded.back() == '/' || decoded.back() == ' ')) {
        decoded.pop_back();
    }
    std::string low = to_lower_str(decoded);
    if (low.size() >= 4 && low.compare(low.size() - 4, 4, ".zip") == 0) return ArchiveType::Zip;
    if (low.size() >= 4 && low.compare(low.size() - 4, 4, ".rar") == 0) return ArchiveType::Rar;
    if (low.size() >= 3 && low.compare(low.size() - 3, 3, ".7z") == 0) return ArchiveType::SevenZip;
    return ArchiveType::None;
}

const char* archive_type_name(ArchiveType type) {
    switch (type) {
        case ArchiveType::Zip:      return "ZIP";
        case ArchiveType::Rar:      return "RAR";
        case ArchiveType::SevenZip: return "7Z";
        default:                    return "";
    }
}

void split_url_and_entry(const std::string& raw_url, std::string& out_url, std::string& out_entry) {
    out_url = raw_url;
    out_entry.clear();
    auto pos = raw_url.find("#entry=");
    if (pos != std::string::npos) {
        out_url = raw_url.substr(0, pos);
        out_entry = raw_url.substr(pos + 7);
    }
}

void cleanup_stream_cache(const std::string& cache_dir) {
    if (cache_dir.empty()) return;
    DIR* d = opendir(cache_dir.c_str());
    if (!d) return;
    while (struct dirent* ent = readdir(d)) {
        std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".bin") == 0) {
            std::string full = cache_dir + "/" + name;
            std::remove(full.c_str());
        }
    }
    closedir(d);
}

// ---------------------------------------------------------------------------
// RollingStreamBuffer (ezRemote Client SplitFile pattern)
// ---------------------------------------------------------------------------
RollingStreamBuffer::RollingStreamBuffer(std::string cache_dir, std::string session_id)
    : cache_dir_(std::move(cache_dir)), session_id_(std::move(session_id)) {
    if (!cache_dir_.empty()) {
        config::ensure_dir(cache_dir_);
    }
}

RollingStreamBuffer::~RollingStreamBuffer() {
    abort();
}

bool RollingStreamBuffer::ensure_block_open_locked(size_t block_idx) {
    if (block_idx >= blocks_.size()) {
        blocks_.resize(block_idx + 1);
    }
    Block& blk = blocks_[block_idx];
    if (blk.deleted) return false;
    if (blk.fd >= 0) return true;

    if (blk.path.empty()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "_b%06zu.bin", block_idx);
        blk.path = cache_dir_ + "/" + session_id_ + buf;
    }
    blk.fd = ::open(blk.path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (blk.fd < 0) {
        error_ = "Failed to open rolling cache block: " + blk.path;
        return false;
    }
    return true;
}

void RollingStreamBuffer::prune_old_blocks_locked() {
    size_t seq_blk = static_cast<size_t>(seq_read_end_ / kBlockSize);
    if (seq_blk <= kKeepBehindBlocks) return;
    size_t prune_before = seq_blk - kKeepBehindBlocks;
    // Always start at i = 1 so block 0 (0..4 MB) stays pinned for BGFT header/SFO seeks!
    for (size_t i = 1; i < prune_before && i < blocks_.size(); ++i) {
        Block& blk = blocks_[i];
        if (!blk.deleted) {
            if (blk.fd >= 0) {
                ::close(blk.fd);
                blk.fd = -1;
            }
            if (!blk.path.empty()) {
                std::remove(blk.path.c_str());
            }
            blk.deleted = true;
        }
    }
}

void RollingStreamBuffer::cleanup_all_blocks_locked() {
    for (auto& blk : blocks_) {
        if (blk.fd >= 0) {
            ::close(blk.fd);
            blk.fd = -1;
        }
        if (!blk.path.empty() && !blk.deleted) {
            std::remove(blk.path.c_str());
            blk.deleted = true;
        }
    }
    blocks_.clear();
}

bool RollingStreamBuffer::write(const uint8_t* data, size_t len) {
    if (!data || len == 0) return true;

    size_t pos = 0;
    while (pos < len) {
        std::unique_lock<std::mutex> lk(mtx_);
        cv_.wait(lk, [&]() {
            if (aborted_ || failed_) return true;
            uint64_t horizon = std::max(seq_read_end_, max_read_req_) + kMaxAheadBytes;
            return written_bytes_ < horizon;
        });
        if (aborted_ || failed_) return false;

        size_t block_idx = static_cast<size_t>(written_bytes_ / kBlockSize);
        size_t block_off = static_cast<size_t>(written_bytes_ % kBlockSize);
        size_t space_in_blk = kBlockSize - block_off;
        size_t take = std::min<size_t>(len - pos, std::min<size_t>(space_in_blk, 65536));

        if (!ensure_block_open_locked(block_idx)) {
            failed_ = true;
            cv_.notify_all();
            return false;
        }

        Block& blk = blocks_[block_idx];
        size_t done = 0;
        while (done < take) {
            ssize_t w = ::pwrite(blk.fd, data + pos + done, take - done,
                                 static_cast<off_t>(block_off + done));
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                error_ = "Rolling cache pwrite failed (storage full?)";
                failed_ = true;
                cv_.notify_all();
                return false;
            }
            done += static_cast<size_t>(w);
        }

        if (block_off + done > blk.size) {
            blk.size = block_off + done;
        }
        written_bytes_ += done;
        pos += done;
        cv_.notify_all();
    }
    return true;
}

void RollingStreamBuffer::finish_eof() {
    std::lock_guard<std::mutex> lk(mtx_);
    eof_ = true;
    cv_.notify_all();
}

void RollingStreamBuffer::fail(const std::string& err) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (error_.empty()) error_ = err;
    failed_ = true;
    cv_.notify_all();
}

ssize_t RollingStreamBuffer::read_at(uint64_t offset, uint8_t* dst, size_t len) {
    if (!dst || len == 0) return 0;

    std::unique_lock<std::mutex> lk(mtx_);
    if (offset + len > max_read_req_) {
        max_read_req_ = offset + len;
        cv_.notify_all(); // Un-throttle extractor if BGFT probes ahead (e.g. param.sfo/icon0)
    }

    cv_.wait(lk, [&]() {
        return aborted_ || failed_ || eof_ || written_bytes_ > offset;
    });

    if (aborted_) return -1;
    if (offset >= written_bytes_) {
        if (failed_) return -1;
        return 0; // Clean EOF
    }

    size_t block_idx = static_cast<size_t>(offset / kBlockSize);
    size_t block_off = static_cast<size_t>(offset % kBlockSize);
    if (block_idx >= blocks_.size() || blocks_[block_idx].deleted || blocks_[block_idx].fd < 0) {
        return -1;
    }

    uint64_t avail_total = written_bytes_ - offset;
    size_t avail_in_blk = (blocks_[block_idx].size > block_off) ? (blocks_[block_idx].size - block_off) : 0;
    size_t take = static_cast<size_t>(std::min<uint64_t>(len, std::min<uint64_t>(avail_total, avail_in_blk)));
    if (take > 65536) take = 65536;
    if (take == 0) return 0;

    ssize_t rd = -1;
    do {
        rd = ::pread(blocks_[block_idx].fd, dst, take, static_cast<off_t>(block_off));
    } while (rd < 0 && errno == EINTR);
    if (rd <= 0) return -1;

    uint64_t read_end = offset + static_cast<uint64_t>(rd);
    if (offset <= seq_read_end_ + 256 * 1024 && read_end > seq_read_end_) {
        seq_read_end_ = read_end;
        prune_old_blocks_locked();
        cv_.notify_all(); // Wake throttled extractor
    }
    return rd;
}

void RollingStreamBuffer::abort() {
    std::lock_guard<std::mutex> lk(mtx_);
    aborted_ = true;
    cv_.notify_all();
    cleanup_all_blocks_locked();
}

std::string RollingStreamBuffer::last_error() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return error_;
}

uint64_t RollingStreamBuffer::written_bytes() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return written_bytes_;
}

// ---------------------------------------------------------------------------
// ArchiveRollingSession
// ---------------------------------------------------------------------------
ArchiveRollingSession::~ArchiveRollingSession() {
    stop();
}

bool ArchiveRollingSession::start(
    const std::string& cache_dir,
    const std::string& session_id,
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& entry_name
) {
    stop();
    std::lock_guard<std::mutex> lk(stop_mtx_);
    url_ = url;
    headers_ = headers;
    entry_name_ = entry_name;
    auto buf = std::make_shared<RollingStreamBuffer>(cache_dir, session_id);
    buffer_ = buf;
    running_.store(true);
    if (!worker_.start([this]() { run_extractor(); }, "pkgstore-arc")) {
        running_.store(false);
        buf->abort();
        buffer_.reset();
        return false;
    }
    return true;
}

void ArchiveRollingSession::stop() {
    running_.store(false);
    std::shared_ptr<RollingStreamBuffer> buf;
    {
        std::lock_guard<std::mutex> lk(stop_mtx_);
        buf = buffer_;
    }
    if (buf) {
        buf->abort();
    }
    std::lock_guard<std::mutex> lk(stop_mtx_);
    if (worker_.joinable()) {
        worker_.join();
    }
}

ssize_t ArchiveRollingSession::read_at(uint64_t offset, uint8_t* dst, size_t len) {
    std::shared_ptr<RollingStreamBuffer> buf;
    {
        std::lock_guard<std::mutex> lk(stop_mtx_);
        buf = buffer_;
    }
    if (!buf) return -1;
    return buf->read_at(offset, dst, len);
}

std::string ArchiveRollingSession::last_error() const {
    std::shared_ptr<RollingStreamBuffer> buf;
    {
        std::lock_guard<std::mutex> lk(stop_mtx_);
        buf = buffer_;
    }
    if (!buf) return "";
    return buf->last_error();
}

void ArchiveRollingSession::run_extractor() {
    HttpRangeReader reader(url_, headers_, &running_, HttpRangeReader::kStreamChunkSize);
    std::string err;
    if (!reader.init(err)) {
        buffer_->fail(err.empty() ? "Archive HTTP init failed" : err);
        return;
    }

    ArchiveType atype = detect_by_magic(reader.initial_buf().data(), reader.initial_buf().size());
    if (atype == ArchiveType::None) atype = detect_by_url(reader.final_url());

    struct archive* a = open_libarchive_reader(reader);
    if (!a) {
        buffer_->fail("Failed to open archive for rolling stream");
        return;
    }

    std::vector<uint8_t> buf(65536); // Heap-allocated 64 KB buffer (PS4 stack safe)
    struct archive_entry* entry = nullptr;
    bool found = false;
    while (running_.load() && archive_read_next_header(a, &entry) == ARCHIVE_OK) {
        const char* path_c = archive_entry_pathname(entry);
        std::string name = path_c ? path_c : "";
        bool match = (!entry_name_.empty()) ? (name == entry_name_) : is_pkg_entry_name(name);
        if (match) {
            found = true;
            break;
        }
        if (atype == ArchiveType::SevenZip) {
            // Solid 7z requires draining preceding entries via archive_read_data
            while (running_.load() && archive_read_data(a, buf.data(), buf.size()) > 0) {}
        } else {
            archive_read_data_skip(a);
        }
    }

    if (!running_.load()) {
        archive_read_free(a);
        return;
    }
    if (!found) {
        archive_read_free(a);
        buffer_->fail("Target PKG entry not found in archive");
        return;
    }

    while (running_.load()) {
        la_ssize_t n = archive_read_data(a, buf.data(), buf.size());
        if (n < 0) {
            const char* aerr = archive_error_string(a);
            std::string msg = aerr ? std::string("Archive decompress error: ") + aerr : "Archive read error";
            archive_read_free(a);
            buffer_->fail(msg);
            return;
        }
        if (n == 0) {
            break; // Clean EOF
        }
        if (!buffer_->write(buf.data(), static_cast<size_t>(n))) {
            break; // Aborted or write error
        }
    }

    archive_read_free(a);
    if (running_.load()) {
        buffer_->finish_eof();
    }
}

ArchiveProbeResult probe_remote_archive(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& wanted_entry
) {
    ArchiveProbeResult res;
    HttpRangeReader reader(url, headers);
    std::string err;
    if (!reader.init(err)) {
        res.error = err;
        return res;
    }

    res.final_url = reader.final_url();
    res.archive_size = reader.total_size();
    res.type = detect_by_magic(reader.initial_buf().data(), reader.initial_buf().size());
    if (res.type == ArchiveType::None) {
        res.type = detect_by_url(res.final_url);
    }
    if (res.type == ArchiveType::None) {
        res.error = "Not a supported archive (ZIP/RAR/7Z)";
        return res;
    }

    // Phase 1 (for seekable ZIP / 7Z): instant metadata-only directory scan (ZERO decompression!).
    // Avoids decompressing gigabytes of a solid 7z block when scanning multi-PKG DLC packs!
    bool can_two_phase = reader.supports_range() &&
                         (res.type == ArchiveType::Zip || res.type == ArchiveType::SevenZip);

    auto read_head_cache = [&](struct archive* a, ArchivePkgEntry& item, std::string& out_err) -> bool {
        // Read up to 64 KB (0x10000) so we parse the 4 KB PKG header AND cache it for instant BGFT header probes!
        constexpr size_t kHeadCacheBytes = 64 * 1024;
        std::vector<uint8_t> head_buf(kHeadCacheBytes);
        size_t got = 0;
        while (got < head_buf.size()) {
            la_ssize_t n = archive_read_data(a, head_buf.data() + got, head_buf.size() - got);
            if (n < 0) {
                const char* aerr = archive_error_string(a);
                out_err = aerr ? std::string("Archive decompress error: ") + aerr
                               : "Archive decompression failed (unsupported compression?)";
                return false;
            }
            if (n == 0) break;
            got += static_cast<size_t>(n);
        }
        head_buf.resize(got);

        item.pkg_meta = pkg_installer::parse_pkg_header(head_buf.data(), head_buf.size(), item.uncompressed_size);
        item.pkg_meta.final_url = res.final_url;
        item.pkg_meta.supports_range = true;
        if (item.uncompressed_size == 0 && item.pkg_meta.valid) {
            item.uncompressed_size = item.pkg_meta.effective_size();
        }
        item.head_cache = std::move(head_buf);
        return true;
    };

    if (can_two_phase) {
        struct archive* a = open_libarchive_reader(reader);
        if (!a) {
            res.error = std::string("Failed to open ") + archive_type_name(res.type) + " archive";
            return res;
        }
        struct archive_entry* entry = nullptr;
        int r = ARCHIVE_OK;
        while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
            const char* path_c = archive_entry_pathname(entry);
            std::string name = path_c ? path_c : "";
            if (is_pkg_entry_name(name)) {
                ArchivePkgEntry item;
                item.entry_name = name;
                la_int64_t sz = archive_entry_size(entry);
                if (sz > 0) item.uncompressed_size = static_cast<uint64_t>(sz);
                res.pkg_entries.push_back(std::move(item));
            }
            archive_read_data_skip(a);
        }
        if (r == ARCHIVE_FATAL && res.pkg_entries.empty()) {
            const char* aerr = archive_error_string(a);
            res.error = aerr ? std::string("Archive read error: ") + aerr
                             : "Failed to read archive headers";
            archive_read_free(a);
            return res;
        }
        archive_read_free(a);

        if (res.pkg_entries.empty()) {
            res.error = std::string("No .pkg file found inside ") + archive_type_name(res.type) + " archive";
            return res;
        }

        // Move target entry to index 0
        if (!wanted_entry.empty()) {
            for (size_t i = 0; i < res.pkg_entries.size(); ++i) {
                if (res.pkg_entries[i].entry_name == wanted_entry) {
                    if (i != 0) std::swap(res.pkg_entries[0], res.pkg_entries[i]);
                    break;
                }
            }
        }

        // Phase 2: Read ONLY the first 64 KB of res.pkg_entries[0], then close immediately!
        reader.reset_position();
        struct archive* a2 = open_libarchive_reader(reader);
        if (!a2) {
            res.error = "Failed to reopen archive for PKG header probe";
            return res;
        }
        std::vector<uint8_t> discard_buf(65536);
        bool found_target = false;
        while (archive_read_next_header(a2, &entry) == ARCHIVE_OK) {
            const char* path_c = archive_entry_pathname(entry);
            std::string name = path_c ? path_c : "";
            if (name == res.pkg_entries[0].entry_name) {
                std::string derr;
                if (!read_head_cache(a2, res.pkg_entries[0], derr)) {
                    res.error = derr;
                    archive_read_free(a2);
                    return res;
                }
                found_target = true;
                break; // STOP immediately without skipping the rest of a solid block!
            }
            if (res.type == ArchiveType::SevenZip) {
                // Solid 7z requires draining preceding entries via archive_read_data (not skip)
                while (archive_read_data(a2, discard_buf.data(), discard_buf.size()) > 0) {}
            } else {
                archive_read_data_skip(a2);
            }
        }
        archive_read_free(a2);
        if (!found_target) {
            res.error = "Target PKG entry disappeared during probe";
            return res;
        }
    } else {
        // Streaming single-pass probe (for RAR or non-Range HTTP servers)
        struct archive* a = open_libarchive_reader(reader);
        if (!a) {
            res.error = std::string("Failed to open ") + archive_type_name(res.type) + " archive";
            return res;
        }
        struct archive_entry* entry = nullptr;
        int r = ARCHIVE_OK;
        while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
            const char* path_c = archive_entry_pathname(entry);
            std::string name = path_c ? path_c : "";
            if (!is_pkg_entry_name(name)) {
                archive_read_data_skip(a);
                continue;
            }
            ArchivePkgEntry item;
            item.entry_name = name;
            la_int64_t sz = archive_entry_size(entry);
            if (sz > 0) item.uncompressed_size = static_cast<uint64_t>(sz);

            bool is_target = wanted_entry.empty() || (name == wanted_entry);
            if (is_target) {
                std::string derr;
                if (!read_head_cache(a, item, derr)) {
                    res.error = derr;
                    archive_read_free(a);
                    return res;
                }
                res.pkg_entries.push_back(std::move(item));
                break; // Stop immediately after reading target header!
            }
            archive_read_data_skip(a);
        }
        if (r == ARCHIVE_FATAL && res.pkg_entries.empty()) {
            const char* aerr = archive_error_string(a);
            res.error = aerr ? std::string("Archive read error: ") + aerr
                             : "Failed to read archive headers";
            archive_read_free(a);
            return res;
        }
        archive_read_free(a);

        if (res.pkg_entries.empty()) {
            res.error = std::string("No .pkg file found inside ") + archive_type_name(res.type) + " archive";
            return res;
        }
    }

    auto& primary = res.pkg_entries[0];
    if (!primary.pkg_meta.valid) {
        res.error = primary.pkg_meta.error.empty()
            ? "Invalid PS4 PKG inside archive"
            : ("Archive PKG invalid: " + primary.pkg_meta.error);
        return res;
    }

    // Check for ZIP Store (method=0) fast path for O(1) zero-CPU Range passthrough!
    if (res.type == ArchiveType::Zip && reader.supports_range()) {
        uint64_t data_off = 0;
        uint64_t sz = 0;
        if (detect_zip_store_offset(reader, primary.entry_name, data_off, sz)) {
            primary.is_stored_zip = true;
            primary.zip_data_offset = data_off;
            if (sz > 0) primary.uncompressed_size = sz;
        }
    }

    res.ok = true;
    return res;
}

bool stream_archive_entry(
    const std::string& url,
    const std::map<std::string, std::string>& headers,
    const std::string& entry_name,
    uint64_t range_start,
    uint64_t range_len,
    const std::atomic<bool>& running,
    std::function<bool(const uint8_t* data, size_t len)> on_chunk,
    std::string* out_error
) {
    if (range_len == 0) return true;

    HttpRangeReader reader(url, headers, &running, HttpRangeReader::kStreamChunkSize);
    std::string err;
    if (!reader.init(err)) {
        if (out_error) *out_error = err;
        return false;
    }

    ArchiveType atype = detect_by_magic(reader.initial_buf().data(), reader.initial_buf().size());
    if (atype == ArchiveType::None) atype = detect_by_url(reader.final_url());

    struct archive* a = open_libarchive_reader(reader);
    if (!a) {
        if (out_error) *out_error = "Failed to open archive stream";
        return false;
    }

    std::vector<uint8_t> buf(65536); // Heap-allocated 64 KB buffer (PS4 stack safe)
    struct archive_entry* entry = nullptr;
    bool found = false;
    while (running.load() && archive_read_next_header(a, &entry) == ARCHIVE_OK) {
        const char* path_c = archive_entry_pathname(entry);
        std::string name = path_c ? path_c : "";
        bool match = (!entry_name.empty()) ? (name == entry_name) : is_pkg_entry_name(name);
        if (match) {
            found = true;
            break;
        }
        if (atype == ArchiveType::SevenZip) {
            while (running.load() && archive_read_data(a, buf.data(), buf.size()) > 0) {}
        } else {
            archive_read_data_skip(a);
        }
    }

    if (!found) {
        if (out_error) *out_error = "Target PKG entry not found in archive";
        archive_read_free(a);
        return false;
    }
    uint64_t cur_off = 0;
    uint64_t sent = 0;
    bool ok = true;

    while (running.load() && sent < range_len) {
        la_ssize_t n = archive_read_data(a, buf.data(), buf.size());
        if (n < 0) {
            const char* aerr = archive_error_string(a);
            if (out_error) {
                *out_error = aerr ? std::string("Archive stream error: ") + aerr : "Archive stream read error";
            }
            ok = false;
            break;
        }
        if (n == 0) break; // EOF

        uint64_t chunk_len = static_cast<uint64_t>(n);
        uint64_t chunk_end = cur_off + chunk_len;

        if (chunk_end > range_start) {
            size_t slice_off = (cur_off < range_start) ? static_cast<size_t>(range_start - cur_off) : 0;
            uint64_t avail = chunk_len - slice_off;
            uint64_t need = range_len - sent;
            size_t take = static_cast<size_t>(std::min<uint64_t>(avail, need));
            if (take > 0) {
                if (!on_chunk(buf.data() + slice_off, take)) {
                    ok = false;
                    break;
                }
                sent += take;
            }
        }
        cur_off = chunk_end;
    }

    archive_read_free(a);
    return ok && (sent > 0 || !running.load());
}

} // namespace archive_stream
