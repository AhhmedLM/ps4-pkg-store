#include "stream_proxy.hpp"
#include "archive_stream.hpp"
#include "pkg_installer.hpp"
#include "thread_util.hpp"
#include "../third_party/json.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sstream>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;

namespace {

int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

// Gracefully negotiates the largest socket buffer the OS kernel accepts (PS4 FreeBSD
// may cap kern.ipc.maxsockbuf below 512 KB, causing a single 512 KB call to fail silently).
void set_socket_buf_cascade(int fd, int optname) {
    static constexpr int kSizes[] = {512 * 1024, 256 * 1024, 128 * 1024};
    for (int sz : kSizes) {
        if (setsockopt(fd, SOL_SOCKET, optname, &sz, sizeof(sz)) == 0) {
            return;
        }
    }
}

int curl_upstream_sockopt_cb(void*, curl_socket_t curlfd, curlsocktype purpose) {
    if (purpose == CURLSOCKTYPE_IPCXN) {
        int fd = static_cast<int>(curlfd);
        set_socket_buf_cascade(fd, SO_RCVBUF);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    return CURL_SOCKOPT_OK;
}

bool send_all(int fd, const void* data, size_t len) {
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t sent = 0;
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    while (sent < len) {
        ssize_t n = send(fd, ptr + sent, len - sent, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool send_simple_response(
    int fd,
    int status,
    const char* status_text,
    const char* content_type,
    const std::string& body,
    bool head_only = false,
    bool keep_alive = false
) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << (keep_alive ? "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=2000\r\n\r\n"
                       : "Connection: close\r\n\r\n");
    std::string hdr = oss.str();
    if (!send_all(fd, hdr.data(), hdr.size())) return false;
    if (!head_only && !body.empty()) {
        if (!send_all(fd, body.data(), body.size())) return false;
    }
    return keep_alive;
}

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim_ws(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

struct ConnReader {
    int fd = -1;
    std::string leftover;

    bool read_http_headers(
        std::string& method,
        std::string& path,
        std::map<std::string, std::string>& headers,
        int timeout_sec = 10
    ) {
        method.clear();
        path.clear();
        headers.clear();

        struct timeval tv{};
        tv.tv_sec = timeout_sec;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        char buf[2048];
        size_t header_end = leftover.find("\r\n\r\n");
        while (header_end == std::string::npos && leftover.size() < 16384) {
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            leftover.append(buf, static_cast<size_t>(n));
            header_end = leftover.find("\r\n\r\n");
        }
        if (header_end == std::string::npos) return false;

        std::string hdr_block = leftover.substr(0, header_end);
        leftover.erase(0, header_end + 4);

        std::istringstream iss(hdr_block);
        std::string first_line;
        if (!std::getline(iss, first_line)) return false;
        {
            std::istringstream fl(first_line);
            fl >> method >> path;
        }
        if (method.empty() || path.empty()) return false;

        auto q = path.find('?');
        if (q != std::string::npos) path = path.substr(0, q);

        std::string line;
        while (std::getline(iss, line)) {
            auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string k = to_lower_ascii(trim_ws(line.substr(0, colon)));
            std::string v = trim_ws(line.substr(colon + 1));
            if (!k.empty()) headers[k] = v;
        }
        return true;
    }
};

bool parse_byte_range(
    const std::string& range_hdr,
    uint64_t total_size,
    uint64_t& out_start,
    uint64_t& out_end,
    bool& out_has_end
) {
    out_start = 0;
    out_end = (total_size > 0) ? (total_size - 1) : 0;
    out_has_end = false;

    std::string lower = to_lower_ascii(trim_ws(range_hdr));
    if (lower.rfind("bytes=", 0) != 0) return false;
    std::string spec = lower.substr(6);
    auto comma = spec.find(',');
    if (comma != std::string::npos) spec = spec.substr(0, comma);
    auto dash = spec.find('-');
    if (dash == std::string::npos) return false;

    std::string start_s = trim_ws(spec.substr(0, dash));
    std::string end_s = trim_ws(spec.substr(dash + 1));
    try {
        if (start_s.empty()) {
            // Suffix range: bytes=-N
            if (end_s.empty() || total_size == 0) return false;
            uint64_t suffix = std::stoull(end_s);
            out_start = (suffix >= total_size) ? 0 : (total_size - suffix);
            out_end = total_size - 1;
            out_has_end = true;
            return true;
        }
        out_start = std::stoull(start_s);
        if (!end_s.empty()) {
            out_end = std::stoull(end_s);
            out_has_end = true;
            if (total_size > 0 && out_end >= total_size) {
                out_end = total_size - 1;
            }
            if (out_end < out_start) return false;
        } else if (total_size > 0) {
            out_end = total_size - 1;
        }
        if (total_size > 0 && out_start >= total_size) return false;
        return true;
    } catch (...) {
        return false;
    }
}

struct ShareLockPair {
    std::mutex* dns_mtx = nullptr;
    std::mutex* ssl_mtx = nullptr;
};

void curl_share_lock_cb(CURL*, curl_lock_data data, curl_lock_access, void* userptr) {
    auto* pair = static_cast<ShareLockPair*>(userptr);
    if (data == CURL_LOCK_DATA_DNS && pair->dns_mtx) pair->dns_mtx->lock();
    else if (data == CURL_LOCK_DATA_SSL_SESSION && pair->ssl_mtx) pair->ssl_mtx->lock();
}

void curl_share_unlock_cb(CURL*, curl_lock_data data, void* userptr) {
    auto* pair = static_cast<ShareLockPair*>(userptr);
    if (data == CURL_LOCK_DATA_DNS && pair->dns_mtx) pair->dns_mtx->unlock();
    else if (data == CURL_LOCK_DATA_SSL_SESSION && pair->ssl_mtx) pair->ssl_mtx->unlock();
}

struct ProxyPipeCtx {
    StreamProxy* self = nullptr;
    std::mutex* mtx = nullptr;
    std::unordered_map<std::string, StreamEntry>* entries = nullptr;
    std::atomic<bool>* running = nullptr;
    std::string stream_id;
    std::string filename;
    int client_fd = -1;
    CURL* curl = nullptr;

    bool client_requested_range = false;
    bool is_subrange_slice = false;
    bool keep_alive = false;
    bool response_has_content_length = false;
    uint64_t req_start = 0;
    uint64_t req_end = 0;
    bool req_has_end = false;
    uint64_t known_total = 0;

    bool headers_sent = false;
    bool client_failed = false;
    bool upstream_error = false;
    bool finished_range = false;
    long upstream_http_code = 0;
    uint64_t upstream_total = 0;
    uint64_t skip_remaining = 0;
    uint64_t send_remaining = 0;
    bool limit_send = false;

    uint64_t bytes_window = 0;
    std::chrono::steady_clock::time_point last_tick = std::chrono::steady_clock::now();
};

size_t proxy_header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    size_t len = size * nitems;
    auto* ctx = static_cast<ProxyPipeCtx*>(userdata);
    std::string line(buffer, len);
    std::string lower = to_lower_ascii(line);
    if (lower.rfind("content-range:", 0) == 0) {
        auto slash = lower.find('/');
        if (slash != std::string::npos) {
            try {
                uint64_t tot = std::stoull(trim_ws(lower.substr(slash + 1)));
                if (tot > 0) ctx->upstream_total = tot;
            } catch (...) {}
        }
    }
    return len;
}

size_t proxy_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<ProxyPipeCtx*>(userdata);
    size_t bytes = size * nmemb;

    if (!ctx->running->load()) return 0;

    if (!ctx->headers_sent) {
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &ctx->upstream_http_code);
        if (ctx->upstream_http_code >= 400) {
            ctx->upstream_error = true;
            return 0;
        }

        curl_off_t cl = -1;
        curl_easy_getinfo(ctx->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);

        uint64_t total = ctx->known_total;
        if (!ctx->is_subrange_slice) {
            if (ctx->upstream_total > 0) {
                total = ctx->upstream_total;
            } else if (ctx->upstream_http_code == 200 && cl > 0) {
                total = static_cast<uint64_t>(cl);
            }
        }

        std::ostringstream oss;
        if (ctx->client_requested_range) {
            uint64_t eff_end = ctx->req_has_end
                ? ctx->req_end
                : (total > 0 ? total - 1 : (cl > 0 ? ctx->req_start + static_cast<uint64_t>(cl) - 1 : 0));
            if (total > 0 && eff_end >= total) eff_end = total - 1;
            uint64_t slice_len = (eff_end >= ctx->req_start) ? (eff_end - ctx->req_start + 1) : 0;

            if (ctx->upstream_http_code == 206) {
                uint64_t resp_len = (cl > 0) ? static_cast<uint64_t>(cl) : slice_len;
                if (ctx->req_has_end && slice_len > 0 && slice_len < resp_len) {
                    resp_len = slice_len;
                    ctx->limit_send = true;
                    ctx->send_remaining = slice_len;
                }
                oss << "HTTP/1.1 206 Partial Content\r\n";
                if (total > 0 && resp_len > 0) {
                    oss << "Content-Range: bytes " << ctx->req_start << "-"
                        << (ctx->req_start + resp_len - 1) << "/" << total << "\r\n";
                }
                if (resp_len > 0) {
                    oss << "Content-Length: " << resp_len << "\r\n";
                    ctx->response_has_content_length = true;
                }
            } else {
                // Upstream ignored Range and returned 200 OK; synthesize 206 in-memory!
                ctx->skip_remaining = ctx->req_start;
                if (slice_len > 0) {
                    ctx->limit_send = true;
                    ctx->send_remaining = slice_len;
                }
                oss << "HTTP/1.1 206 Partial Content\r\n";
                if (total > 0 && slice_len > 0) {
                    oss << "Content-Range: bytes " << ctx->req_start << "-"
                        << (ctx->req_start + slice_len - 1) << "/" << total << "\r\n"
                        << "Content-Length: " << slice_len << "\r\n";
                    ctx->response_has_content_length = true;
                }
            }
        } else {
            oss << "HTTP/1.1 200 OK\r\n";
            if (total > 0) {
                oss << "Content-Length: " << total << "\r\n";
                ctx->response_has_content_length = true;
            } else if (cl > 0) {
                oss << "Content-Length: " << static_cast<uint64_t>(cl) << "\r\n";
                ctx->response_has_content_length = true;
            }
        }

        bool can_ka = ctx->keep_alive && ctx->response_has_content_length;
        ctx->keep_alive = can_ka;

        oss << "Accept-Ranges: bytes\r\n"
            << "Content-Type: application/octet-stream\r\n"
            << "Content-Disposition: attachment; filename=\"" << ctx->filename << "\"\r\n"
            << (can_ka ? "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=2000\r\n\r\n"
                       : "Connection: close\r\n\r\n");

        std::string hdr = oss.str();
        if (!send_all(ctx->client_fd, hdr.data(), hdr.size())) {
            ctx->client_failed = true;
            return 0;
        }
        ctx->headers_sent = true;
    }

    const char* data = ptr;
    size_t len = bytes;

    if (ctx->skip_remaining > 0) {
        if (len <= ctx->skip_remaining) {
            ctx->skip_remaining -= len;
            return bytes;
        }
        data += ctx->skip_remaining;
        len -= static_cast<size_t>(ctx->skip_remaining);
        ctx->skip_remaining = 0;
    }

    if (ctx->limit_send) {
        if (ctx->send_remaining == 0) {
            ctx->finished_range = true;
            return 0;
        }
        if (len > ctx->send_remaining) {
            len = static_cast<size_t>(ctx->send_remaining);
        }
    }

    if (len > 0) {
        if (!send_all(ctx->client_fd, data, len)) {
            ctx->client_failed = true;
            return 0;
        }
        if (ctx->limit_send) {
            ctx->send_remaining -= len;
        }

        ctx->bytes_window += len;
        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->last_tick).count();
        if (ms >= 250) {
            double inst = static_cast<double>(ctx->bytes_window) / (ms / 1000.0);
            int64_t now_ms = steady_now_ms();
            std::lock_guard<std::mutex> lk(*ctx->mtx);
            auto it = ctx->entries->find(ctx->stream_id);
            if (it == ctx->entries->end()) {
                return 0; // Stream was unregistered/canceled
            }
            it->second.bytes_streamed += ctx->bytes_window;
            it->second.last_activity_ms = now_ms;
            it->second.speed_bps = (it->second.speed_bps > 0.0)
                ? (it->second.speed_bps * 0.65 + inst * 0.35)
                : inst;
            ctx->bytes_window = 0;
            ctx->last_tick = now;
        }
    }

    if (ctx->limit_send && ctx->send_remaining == 0) {
        ctx->finished_range = true;
        return 0; // Done with requested byte slice; abort upstream cleanly
    }

    return bytes;
}

int proxy_xfer_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<ProxyPipeCtx*>(clientp);
    if (!ctx->running->load()) return 1;
    std::lock_guard<std::mutex> lk(*ctx->mtx);
    if (ctx->entries->find(ctx->stream_id) == ctx->entries->end()) return 1;
    return 0;
}

std::string sanitize_filename(const std::string& name, const std::string& fallback_id) {
    std::string out;
    for (char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            out.push_back(c);
        } else if (c == ' ') {
            out.push_back('_');
        }
        if (out.size() >= 64) break;
    }
    if (out.empty()) out = fallback_id.empty() ? "package" : fallback_id;
    if (out.size() < 4 || to_lower_ascii(out.substr(out.size() - 4)) != ".pkg") {
        out += ".pkg";
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// PkgReadAheadSession: Zero-Disk 24 MB RAM Ring Buffer + 4 MB Pinned Header
// Converts PS4 BGFT's hundreds/thousands of HTTP Range requests into ONE
// continuous upstream libcurl connection (zero repeated TLS handshakes!).
// ---------------------------------------------------------------------------
class PkgReadAheadSession {
public:
    static constexpr uint64_t kMaxRingSize        = 24ULL * 1024ULL * 1024ULL; // 24 MB RAM ring
    static constexpr uint64_t kMinRingSize        = 256ULL * 1024ULL;
    static constexpr uint64_t kPinnedHeadMax      = 4ULL * 1024ULL * 1024ULL;  // Pin [0..4 MB) in RAM
    static constexpr uint64_t kDefaultKeepBehind  = 4ULL * 1024ULL * 1024ULL;  // Keep 4 MB behind cursor
    static constexpr uint64_t kSmallWaitAhead     = 2ULL * 1024ULL * 1024ULL;  // Wait if <=2 MB ahead
    static constexpr uint64_t kSideFetchThreshold = 2ULL * 1024ULL * 1024ULL;  // Out-of-window probe threshold

    enum class ReadStatus {
        Ok,
        Eof,
        SideFetch,
        Error
    };

    PkgReadAheadSession(
        std::string url,
        std::map<std::string, std::string> headers,
        uint64_t total_size,
        uint64_t base_offset,
        std::vector<uint8_t> initial_head,
        CURLSH* curl_share
    ) : url_(std::move(url)),
        headers_(std::move(headers)),
        total_size_(total_size),
        base_offset_(base_offset),
        head_cache_(std::move(initial_head)),
        curl_share_(curl_share) {}

    ~PkgReadAheadSession() {
        stop();
    }

    PkgReadAheadSession(const PkgReadAheadSession&) = delete;
    PkgReadAheadSession& operator=(const PkgReadAheadSession&) = delete;

    bool ensure_started(uint64_t initial_offset) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (stopped_) return false;
        if (started_) return true;

        uint64_t cap = kMaxRingSize;
        if (total_size_ > 0 && total_size_ < cap) {
            cap = std::max<uint64_t>(total_size_, kMinRingSize);
        }
        ring_cap_ = static_cast<size_t>(cap);
        keep_behind_ = std::min<uint64_t>(kDefaultKeepBehind, ring_cap_ / 4);
        ring_.assign(ring_cap_, 0);

        // If first request starts near byte 0, start continuous stream at 0 so the
        // 4 MB pinned header cache populates cleanly for any subsequent BGFT header seeks!
        uint64_t start_off = (initial_offset <= 65536) ? 0 : initial_offset;
        win_start_ = start_off;
        win_end_ = start_off;
        seq_cursor_ = start_off;
        initial_start_ = start_off;
        started_ = true;

        if (!worker_.start([this]() { run_upstream(); }, "pkgstore-ram")) {
            started_ = false;
            failed_ = true;
            error_ = "Failed to start RAM read-ahead thread";
            return false;
        }
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stopped_) return;
            stopped_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        std::lock_guard<std::mutex> lk(mtx_);
        ring_.clear();
        ring_.shrink_to_fit();
    }

    ReadStatus read_at(
        uint64_t offset,
        uint8_t* dst,
        size_t len,
        uint64_t req_total_len,
        size_t& out_read
    ) {
        out_read = 0;
        if (len == 0) return ReadStatus::Ok;

        std::unique_lock<std::mutex> lk(mtx_);
        if (stopped_) return ReadStatus::Error;
        if (total_size_ > 0 && offset >= total_size_) return ReadStatus::Eof;

        // Fast path 1: Pinned [0..4 MB) header cache hit (0 network, 0 wait!)
        if (offset < head_cache_.size()) {
            size_t avail = static_cast<size_t>(head_cache_.size() - offset);
            size_t take = std::min(len, avail);
            std::memcpy(dst, head_cache_.data() + offset, take);
            out_read = take;
            uint64_t read_end = offset + out_read;
            if (offset <= seq_cursor_ + kSmallWaitAhead && read_end > seq_cursor_) {
                seq_cursor_ = read_end;
                advance_floor_locked();
                cv_.notify_all();
            }
            return ReadStatus::Ok;
        }

        // Fast path 2: Active 24 MB RAM ring buffer hit
        if (offset >= win_start_ && offset < win_end_) {
            out_read = copy_from_ring_locked(offset, dst, len);
            uint64_t read_end = offset + out_read;
            if (offset <= seq_cursor_ + kSmallWaitAhead && read_end > seq_cursor_) {
                seq_cursor_ = read_end;
                advance_floor_locked();
                cv_.notify_all();
            }
            return ReadStatus::Ok;
        }

        // Out-of-window check: small metadata/PFS probe -> serve via side curl without disrupting main stream!
        bool far_ahead = (offset > win_end_ + kSmallWaitAhead);
        bool behind_window = (offset < win_start_);
        if ((behind_window || far_ahead) && req_total_len <= kSideFetchThreshold) {
            return ReadStatus::SideFetch;
        }

        // Large seek or backward resume -> reposition continuous upstream stream cleanly
        if (behind_window || far_ahead) {
            seek_requested_ = true;
            seek_target_ = offset;
            uint64_t my_gen = ++seek_gen_;
            cv_.notify_all();

            cv_.wait(lk, [&]() {
                if (stopped_) return true;
                if (seek_applied_gen_ < my_gen) return false;
                return failed_ || eof_ || (offset >= win_start_ && win_end_ > offset) || offset < win_start_;
            });
        } else {
            // Sequential frontier wait (offset is in [win_end_, win_end_ + kSmallWaitAhead]):
            // Advance seq_cursor_ first so advance_floor_locked() guarantees ring space for writer!
            if (offset > seq_cursor_) {
                seq_cursor_ = offset;
            }
            advance_floor_locked();
            cv_.notify_all();

            cv_.wait(lk, [&]() {
                if (stopped_ || failed_ || eof_) return true;
                if (offset < head_cache_.size()) return true;
                if (offset >= win_start_ && win_end_ > offset) return true;
                if (offset < win_start_) return true; // Concurrent seek moved window
                return false;
            });
        }

        if (stopped_) return ReadStatus::Error;
        if (offset < head_cache_.size()) {
            size_t avail = static_cast<size_t>(head_cache_.size() - offset);
            size_t take = std::min(len, avail);
            std::memcpy(dst, head_cache_.data() + offset, take);
            out_read = take;
            uint64_t read_end = offset + out_read;
            if (offset <= seq_cursor_ + kSmallWaitAhead && read_end > seq_cursor_) {
                seq_cursor_ = read_end;
                advance_floor_locked();
                cv_.notify_all();
            }
            return ReadStatus::Ok;
        }
        if (offset >= win_start_ && offset < win_end_) {
            out_read = copy_from_ring_locked(offset, dst, len);
            uint64_t read_end = offset + out_read;
            if (offset <= seq_cursor_ + kSmallWaitAhead && read_end > seq_cursor_) {
                seq_cursor_ = read_end;
                advance_floor_locked();
                cv_.notify_all();
            }
            return ReadStatus::Ok;
        }
        if (offset < win_start_) {
            return ReadStatus::SideFetch; // Window moved concurrently; side-fetch safely
        }
        if (eof_ && offset >= win_end_) {
            return ReadStatus::Eof;
        }
        return ReadStatus::Error;
    }

    struct Telemetry {
        double upstream_speed_bps = 0.0;
        uint64_t buffered_ahead = 0;
        uint64_t ahead_capacity = 0;
        bool ring_full = false;
    };

    Telemetry telemetry() const {
        std::lock_guard<std::mutex> lk(mtx_);
        Telemetry t;
        uint64_t cap = (ring_cap_ > keep_behind_) ? (ring_cap_ - keep_behind_) : ring_cap_;
        uint64_t ahead = (win_end_ > seq_cursor_) ? (win_end_ - seq_cursor_) : 0;
        if (ahead > cap && cap > 0) ahead = cap;
        t.buffered_ahead = ahead;
        t.ahead_capacity = cap;
        t.ring_full = writer_throttled_by_ring_ || (cap > 0 && ahead * 100ULL >= cap * 90ULL);
        int64_t age_ms = steady_now_ms() - upstream_last_ms_;
        t.upstream_speed_bps = (upstream_last_ms_ > 0 && age_ms <= 2500) ? upstream_speed_bps_ : 0.0;
        return t;
    }

    std::string last_error() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return error_;
    }

private:
    struct UpstreamCtx {
        PkgReadAheadSession* self = nullptr;
        CURL* curl = nullptr;
        uint64_t req_logical_start = 0;
        uint64_t skip_remaining = 0;
        bool checked_http = false;
        bool http_error = false;
        long http_code = 0;
        uint64_t window_bytes = 0;
        int64_t window_start_ms = 0;
    };

    void advance_floor_locked() {
        if (seq_cursor_ > keep_behind_) {
            uint64_t new_floor = seq_cursor_ - keep_behind_;
            if (new_floor > win_start_) {
                win_start_ = std::min(new_floor, win_end_);
            }
        }
    }

    size_t copy_from_ring_locked(uint64_t offset, uint8_t* dst, size_t len) const {
        uint64_t avail = win_end_ - offset;
        size_t take = static_cast<size_t>(std::min<uint64_t>(len, avail));
        size_t ring_pos = static_cast<size_t>(offset % ring_cap_);
        size_t first = std::min(take, ring_cap_ - ring_pos);
        std::memcpy(dst, ring_.data() + ring_pos, first);
        if (take > first) {
            std::memcpy(dst + first, ring_.data(), take - first);
        }
        return take;
    }

    static size_t upstream_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
        auto* uctx = static_cast<UpstreamCtx*>(userdata);
        auto* self = uctx->self;
        size_t bytes = size * nmemb;

        if (!uctx->checked_http) {
            uctx->checked_http = true;
            uctx->window_start_ms = steady_now_ms();
            curl_easy_getinfo(uctx->curl, CURLINFO_RESPONSE_CODE, &uctx->http_code);
            if (uctx->http_code >= 400) {
                uctx->http_error = true;
                return 0;
            }
            if (uctx->http_code == 200) {
                // Server ignored Range and returned 200 OK from byte 0
                uctx->skip_remaining = self->base_offset_ + uctx->req_logical_start;
            }
        }

        const uint8_t* data = reinterpret_cast<const uint8_t*>(ptr);
        size_t len = bytes;

        if (uctx->skip_remaining > 0) {
            if (len <= uctx->skip_remaining) {
                uctx->skip_remaining -= len;
                return bytes;
            }
            data += uctx->skip_remaining;
            len -= static_cast<size_t>(uctx->skip_remaining);
            uctx->skip_remaining = 0;
        }

        size_t pos = 0;
        while (pos < len) {
            std::unique_lock<std::mutex> lk(self->mtx_);
            self->advance_floor_locked();
            if ((self->win_end_ - self->win_start_) >= self->ring_cap_) {
                self->writer_throttled_by_ring_ = true;
                self->cv_.wait(lk, [&]() {
                    if (self->stopped_ || self->seek_requested_) return true;
                    self->advance_floor_locked();
                    return (self->win_end_ - self->win_start_) < self->ring_cap_;
                });
                self->writer_throttled_by_ring_ = false;
                // Reset upstream speed window after blocking on a full ring so speed reflects true network rate
                uctx->window_bytes = 0;
                uctx->window_start_ms = steady_now_ms();
            }

            if (self->stopped_ || self->seek_requested_) {
                return 0; // Cleanly abort curl transfer to stop or seek
            }

            if (self->total_size_ > 0 && self->win_end_ >= self->total_size_) {
                return 0; // Reached exact logical PKG end (e.g. ZIP Store slice)
            }

            uint64_t free_space = self->ring_cap_ - (self->win_end_ - self->win_start_);
            size_t take = static_cast<size_t>(std::min<uint64_t>(len - pos, free_space));
            if (self->total_size_ > 0) {
                take = static_cast<size_t>(std::min<uint64_t>(take, self->total_size_ - self->win_end_));
            }
            if (take == 0) break;

            size_t ring_pos = static_cast<size_t>(self->win_end_ % self->ring_cap_);
            size_t first = std::min(take, self->ring_cap_ - ring_pos);
            std::memcpy(self->ring_.data() + ring_pos, data + pos, first);
            if (take > first) {
                std::memcpy(self->ring_.data(), data + pos + first, take - first);
            }

            // Populate pinned [0..4 MB) header cache contiguously as stream passes start of PKG
            if (self->win_end_ < kPinnedHeadMax) {
                uint64_t chunk_start = self->win_end_;
                uint64_t chunk_end = std::min<uint64_t>(chunk_start + take, kPinnedHeadMax);
                if (chunk_start <= self->head_cache_.size() && chunk_end > self->head_cache_.size()) {
                    size_t copy_from = static_cast<size_t>(self->head_cache_.size() - chunk_start);
                    size_t add_len = static_cast<size_t>(chunk_end - self->head_cache_.size());
                    if (self->head_cache_.capacity() < kPinnedHeadMax && self->total_size_ >= kPinnedHeadMax) {
                        self->head_cache_.reserve(kPinnedHeadMax);
                    }
                    self->head_cache_.insert(
                        self->head_cache_.end(),
                        data + pos + copy_from,
                        data + pos + copy_from + add_len
                    );
                }
            }

            self->win_end_ += take;
            pos += take;

            uctx->window_bytes += take;
            int64_t now_ms = steady_now_ms();
            int64_t dt_ms = now_ms - uctx->window_start_ms;
            if (dt_ms >= 250) {
                double inst = static_cast<double>(uctx->window_bytes) / (dt_ms / 1000.0);
                self->upstream_speed_bps_ = (self->upstream_speed_bps_ > 0.0)
                    ? (self->upstream_speed_bps_ * 0.65 + inst * 0.35)
                    : inst;
                self->upstream_last_ms_ = now_ms;
                uctx->window_bytes = 0;
                uctx->window_start_ms = now_ms;
            }
            self->cv_.notify_all();
        }
        return bytes;
    }

    static int upstream_xfer_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        auto* self = static_cast<PkgReadAheadSession*>(clientp);
        std::lock_guard<std::mutex> lk(self->mtx_);
        return (self->stopped_ || self->seek_requested_) ? 1 : 0;
    }

    void run_upstream() {
        CURL* curl = curl_easy_init();
        if (!curl) {
            std::lock_guard<std::mutex> lk(mtx_);
            failed_ = true;
            error_ = "curl_easy_init failed";
            cv_.notify_all();
            return;
        }

        struct curl_slist* hdr_list = nullptr;
        bool has_ua = false;
        for (const auto& [k, v] : headers_) {
            if (k.empty() || v.empty()) continue;
            std::string lk = to_lower_ascii(k);
            if (lk == "range") continue;
            if (lk == "user-agent") has_ua = true;
            std::string h = k + ": " + v;
            hdr_list = curl_slist_append(hdr_list, h.c_str());
        }

        uint64_t cur_off = initial_start_;
        int retries = 0;

        for (;;) {
            {
                std::unique_lock<std::mutex> lk(mtx_);
                if (stopped_) break;

                if (seek_requested_) {
                    cur_off = seek_target_;
                    seek_requested_ = false;
                    seek_applied_gen_ = seek_gen_;
                    win_start_ = cur_off;
                    win_end_ = cur_off;
                    seq_cursor_ = cur_off;
                    eof_ = false;
                    failed_ = false;
                    retries = 0;
                    cv_.notify_all();
                }

                if (total_size_ > 0 && win_end_ >= total_size_) {
                    eof_ = true;
                    cv_.notify_all();
                    cv_.wait(lk, [&]() { return stopped_ || seek_requested_; });
                    continue;
                }
                cur_off = win_end_;
            }

            uint64_t up_start = base_offset_ + cur_off;
            std::string range_str;
            if (base_offset_ > 0 && total_size_ > 0) {
                uint64_t up_end = base_offset_ + total_size_ - 1;
                range_str = std::to_string(up_start) + "-" + std::to_string(up_end);
            } else if (up_start > 0) {
                range_str = std::to_string(up_start) + "-";
            }

            UpstreamCtx uctx;
            uctx.self = this;
            uctx.curl = curl;
            uctx.req_logical_start = cur_off;

            // Reuse the SAME CURL* handle across seeks/reconnects so TCP/TLS stays warm!
            curl_easy_reset(curl);
            if (curl_share_) {
                curl_easy_setopt(curl, CURLOPT_SHARE, curl_share_);
            }
            curl_easy_setopt(curl, CURLOPT_URL, url_.c_str());
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 512L * 1024L);
            curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, curl_upstream_sockopt_cb);
            curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
            if (!has_ua) {
                curl_easy_setopt(curl, CURLOPT_USERAGENT, "PS4-PKG-Store/2.0 (OpenOrbis)");
            }
            if (hdr_list) {
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
            }
            if (!range_str.empty()) {
                curl_easy_setopt(curl, CURLOPT_RANGE, range_str.c_str());
            }
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, upstream_write_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &uctx);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, upstream_xfer_cb);
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);

            uint64_t before_end = cur_off;
            CURLcode rc = curl_easy_perform(curl);

            std::unique_lock<std::mutex> lk(mtx_);
            if (stopped_) break;
            if (seek_requested_) continue; // Immediately service pending seek

            if (total_size_ > 0 && win_end_ >= total_size_) {
                eof_ = true;
                cv_.notify_all();
                cv_.wait(lk, [&]() { return stopped_ || seek_requested_; });
                continue;
            }

            if (rc == CURLE_OK && !uctx.http_error) {
                eof_ = true;
                cv_.notify_all();
                cv_.wait(lk, [&]() { return stopped_ || seek_requested_; });
                continue;
            }

            if (uctx.http_error) {
                failed_ = true;
                error_ = "Upstream HTTP " + std::to_string(uctx.http_code);
                cv_.notify_all();
                cv_.wait(lk, [&]() { return stopped_ || seek_requested_; });
                continue;
            }

            // Transient upstream drop: reset retry budget if we made forward progress!
            if (win_end_ > before_end) {
                retries = 0;
            }
            if (retries < 8) {
                ++retries;
                int wait_ms = std::min(1500, retries * 200);
                cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() {
                    return stopped_ || seek_requested_;
                });
                continue;
            }

            failed_ = true;
            error_ = std::string("Upstream stream error: ") + curl_easy_strerror(rc);
            cv_.notify_all();
            cv_.wait(lk, [&]() { return stopped_ || seek_requested_; });
        }

        if (hdr_list) curl_slist_free_all(hdr_list);
        curl_easy_cleanup(curl);
    }

    std::string url_;
    std::map<std::string, std::string> headers_;
    uint64_t total_size_ = 0;
    uint64_t base_offset_ = 0;
    std::vector<uint8_t> head_cache_;
    CURLSH* curl_share_ = nullptr;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<uint8_t> ring_;
    size_t ring_cap_ = 0;
    uint64_t keep_behind_ = 0;
    uint64_t initial_start_ = 0;
    uint64_t win_start_ = 0;
    uint64_t win_end_ = 0;
    uint64_t seq_cursor_ = 0;
    bool started_ = false;
    bool seek_requested_ = false;
    uint64_t seek_target_ = 0;
    uint64_t seek_gen_ = 0;
    uint64_t seek_applied_gen_ = 0;
    bool eof_ = false;
    bool failed_ = false;
    bool stopped_ = false;
    bool writer_throttled_by_ring_ = false;
    double upstream_speed_bps_ = 0.0;
    int64_t upstream_last_ms_ = 0;
    std::string error_;

    thread_util::JoinableThread worker_;
};

// ---------------------------------------------------------------------------
// StreamProxy Implementation
// ---------------------------------------------------------------------------
StreamProxy::StreamProxy() {
    CURLSH* sh = curl_share_init();
    if (sh) {
        auto* pair = new ShareLockPair{&share_dns_mtx_, &share_ssl_mtx_};
        // Share DNS cache only across threads; PkgReadAheadSession already reuses its own single
        // CURL* handle for SSL resumption, avoiding OpenOrbis mbedTLS cross-thread SSL cache UAFs!
        curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(sh, CURLSHOPT_LOCKFUNC, curl_share_lock_cb);
        curl_share_setopt(sh, CURLSHOPT_UNLOCKFUNC, curl_share_unlock_cb);
        curl_share_setopt(sh, CURLSHOPT_USERDATA, pair);
        curl_share_ = sh;
        curl_share_locks_ = pair;
    }
}

StreamProxy::~StreamProxy() {
    stop();
    if (curl_share_) {
        CURLSH* sh = static_cast<CURLSH*>(curl_share_);
        curl_share_cleanup(sh);
        curl_share_ = nullptr;
    }
    if (curl_share_locks_) {
        delete static_cast<ShareLockPair*>(curl_share_locks_);
        curl_share_locks_ = nullptr;
    }
}

bool StreamProxy::start(int preferred_port) {
    if (running_.load()) return true;

#if defined(SIGPIPE)
    std::signal(SIGPIPE, SIG_IGN);
#endif

    int tries = (preferred_port == 0) ? 1 : 20;
    for (int i = 0; i < tries; ++i) {
        int candidate = (preferred_port == 0) ? 0 : (preferred_port + i);
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;

        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(candidate));

        if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(fd, 16) == 0) {
            socklen_t len = sizeof(addr);
            if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
                port_.store(ntohs(addr.sin_port));
            } else {
                port_.store(candidate);
            }
            listen_fd_ = fd;
            running_.store(true);
            accept_thread_.start([this]() { accept_loop(); }, "pkgstore-pxy");
            return true;
        }
        close(fd);
    }
    return false;
}

void StreamProxy::stop() {
    if (!running_.exchange(false)) return;
    if (listen_fd_ >= 0) {
        shutdown(listen_fd_, SHUT_RDWR);
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }

    // Wake up any detached client threads blocked in 30s Keep-Alive recv() immediately!
    {
        std::lock_guard<std::mutex> lk(client_fds_mtx_);
        for (int fd : active_client_fds_) {
            if (fd >= 0) {
                shutdown(fd, SHUT_RDWR);
            }
        }
    }

    // Abort all active RAM read-ahead & rolling archive sessions so blocked HTTP handlers exit immediately
    std::vector<std::shared_ptr<PkgReadAheadSession>> pkg_sessions;
    std::vector<std::shared_ptr<archive_stream::ArchiveRollingSession>> arc_sessions;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& [id, ent] : entries_) {
            if (ent.pkg_session) {
                pkg_sessions.push_back(std::move(ent.pkg_session));
            }
            if (ent.rolling_session) {
                arc_sessions.push_back(std::move(ent.rolling_session));
            }
        }
        entries_.clear();
    }
    for (auto& s : pkg_sessions) {
        if (s) s->stop();
    }
    for (auto& s : arc_sessions) {
        if (s) s->stop();
    }

    for (int i = 0; i < 120 && active_workers_.load() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void StreamProxy::set_cache_dir(const std::string& dir) {
    std::lock_guard<std::mutex> lk(mtx_);
    cache_dir_ = dir;
}

std::string StreamProxy::base_url() const {
#if defined(__PS4__) || defined(__ORBIS__)
    std::string host = pkg_installer::get_local_ip();
#else
    std::string host = "127.0.0.1";
#endif
    return "http://" + host + ":" + std::to_string(port_.load());
}

std::string StreamProxy::local_loopback_base_url() const {
    return "http://127.0.0.1:" + std::to_string(port_.load());
}

std::string StreamProxy::register_stream(
    const std::string& id,
    const std::string& upstream_url,
    const std::string& filename,
    uint64_t package_size,
    const std::string& digest_hex,
    const std::map<std::string, std::string>& headers,
    bool prefer_direct_http,
    bool* out_via_proxy,
    std::vector<uint8_t> head_cache,
    bool allow_direct_https
) {
    bool is_plain_http = (upstream_url.rfind("http://", 0) == 0);
    bool is_https = (upstream_url.rfind("https://", 0) == 0);
    bool can_direct = prefer_direct_http && headers.empty() && upstream_url.size() <= 900 &&
                      (is_plain_http || (allow_direct_https && is_https));
    bool via_proxy = !can_direct;
    if (out_via_proxy) *out_via_proxy = via_proxy;

    std::string loopback = local_loopback_base_url();
    std::string piece_url = via_proxy ? (loopback + "/stream/" + id + ".pkg") : upstream_url;
    std::string digest = (digest_hex.size() == 64) ? digest_hex : std::string(64, '0');

    json manifest = {
        {"originalFileSize", package_size},
        {"packageDigest", digest},
        {"numberOfSplitFiles", 1},
        {"pieces", json::array({{
            {"url", piece_url},
            {"fileOffset", 0},
            {"fileSize", package_size},
            {"hashValue", "0000000000000000000000000000000000000000"}
        }})}
    };

    StreamEntry entry;
    entry.id = id;
    entry.upstream_url = upstream_url;
    entry.filename = sanitize_filename(filename, id);
    entry.package_size = package_size;
    entry.custom_headers = headers;
    entry.manifest_json = manifest.dump();
    entry.via_proxy = via_proxy;
    entry.head_cache = std::move(head_cache);

    std::shared_ptr<PkgReadAheadSession> old_pkg;
    std::shared_ptr<archive_stream::ArchiveRollingSession> old_arc;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_pkg = std::move(it->second.pkg_session);
            old_arc = std::move(it->second.rolling_session);
        }
        entries_[id] = std::move(entry);
    }
    if (old_pkg) old_pkg->stop();
    if (old_arc) old_arc->stop();

    return piece_url;
}

std::string StreamProxy::register_archive_stream(
    const std::string& id,
    const std::string& archive_url,
    const std::string& entry_name,
    const std::string& filename,
    uint64_t uncompressed_size,
    const std::string& digest_hex,
    const std::map<std::string, std::string>& headers,
    bool stored_direct,
    uint64_t data_offset,
    std::vector<uint8_t> head_cache,
    bool start_session_now
) {
    std::string loopback = local_loopback_base_url();
    std::string piece_url = loopback + "/stream/" + id + ".pkg";
    std::string digest = (digest_hex.size() == 64) ? digest_hex : std::string(64, '0');

    json manifest = {
        {"originalFileSize", uncompressed_size},
        {"packageDigest", digest},
        {"numberOfSplitFiles", 1},
        {"pieces", json::array({{
            {"url", piece_url},
            {"fileOffset", 0},
            {"fileSize", uncompressed_size},
            {"hashValue", "0000000000000000000000000000000000000000"}
        }})}
    };

    std::string cdir;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        cdir = cache_dir_;
    }

    StreamEntry entry;
    entry.id = id;
    entry.upstream_url = archive_url;
    entry.filename = sanitize_filename(filename, id);
    entry.package_size = uncompressed_size;
    entry.custom_headers = headers;
    entry.manifest_json = manifest.dump();
    entry.via_proxy = true;
    entry.is_archive = true;
    entry.archive_entry_name = entry_name;
    entry.archive_stored_direct = stored_direct;
    entry.archive_data_offset = data_offset;
    entry.head_cache = std::move(head_cache);

    if (!stored_direct && start_session_now && !cdir.empty()) {
        auto sess = std::make_shared<archive_stream::ArchiveRollingSession>();
        if (sess->start(cdir, id, archive_url, headers, entry_name)) {
            entry.rolling_session = std::move(sess);
        }
    }

    std::shared_ptr<PkgReadAheadSession> old_pkg;
    std::shared_ptr<archive_stream::ArchiveRollingSession> old_arc;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_pkg = std::move(it->second.pkg_session);
            old_arc = std::move(it->second.rolling_session);
        }
        entries_[id] = std::move(entry);
    }
    if (old_pkg) old_pkg->stop();
    if (old_arc) old_arc->stop();

    return piece_url;
}

std::string StreamProxy::register_local_file(
    const std::string& id,
    const std::string& file_path,
    const std::string& filename,
    uint64_t file_size
) {
    StreamEntry entry;
    entry.id = id;
    entry.local_file_path = file_path;
    entry.filename = sanitize_filename(filename, id);
    entry.package_size = file_size;
    entry.via_proxy = false;

    std::shared_ptr<PkgReadAheadSession> old_pkg;
    std::shared_ptr<archive_stream::ArchiveRollingSession> old_arc;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_pkg = std::move(it->second.pkg_session);
            old_arc = std::move(it->second.rolling_session);
        }
        entries_[id] = std::move(entry);
    }
    if (old_pkg) old_pkg->stop();
    if (old_arc) old_arc->stop();

    return base_url() + "/local-pkg/" + id + ".pkg";
}

void StreamProxy::unregister_stream(const std::string& id) {
    std::shared_ptr<PkgReadAheadSession> old_pkg;
    std::shared_ptr<archive_stream::ArchiveRollingSession> old_arc;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_pkg = std::move(it->second.pkg_session);
            old_arc = std::move(it->second.rolling_session);
            entries_.erase(it);
        }
    }
    if (old_pkg) old_pkg->stop();
    if (old_arc) old_arc->stop();
}

bool StreamProxy::has_stream(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mtx_);
    return entries_.find(id) != entries_.end();
}

bool StreamProxy::is_proxied(const std::string& id) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = entries_.find(id);
    return (it != entries_.end()) ? it->second.via_proxy : false;
}

StreamStats StreamProxy::stats_for(const std::string& id) const {
    StreamStats st;
    std::shared_ptr<PkgReadAheadSession> sess;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            st.bytes_streamed = it->second.bytes_streamed;
            st.active_connections = it->second.active_connections;
            int64_t age_ms = steady_now_ms() - it->second.last_activity_ms;
            // Never report a stale frozen burst speed once transfer pauses or finishes!
            st.speed_bps = (it->second.last_activity_ms > 0 && age_ms <= 2000) ? it->second.speed_bps : 0.0;
            sess = it->second.pkg_session;
        }
    }
    if (sess) {
        auto tel = sess->telemetry();
        st.upstream_speed_bps = tel.upstream_speed_bps;
        st.ring_buffered_bytes = tel.buffered_ahead;
        st.ring_capacity_bytes = tel.ahead_capacity;
        st.ring_full = tel.ring_full;
    }
    return st;
}

void StreamProxy::accept_loop() {
    while (running_.load()) {
        if (listen_fd_ < 0 || listen_fd_ >= FD_SETSIZE) break;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd_, &rfds);

        struct timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 250000;
        int ready = select(listen_fd_ + 1, &rfds, nullptr, nullptr, &tv);
        if (ready <= 0) continue;

        sockaddr_in caddr{};
        socklen_t clen = sizeof(caddr);
        int cfd = accept(listen_fd_, reinterpret_cast<sockaddr*>(&caddr), &clen);
        if (cfd < 0) continue;

        int one = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        set_socket_buf_cascade(cfd, SO_SNDBUF);
        set_socket_buf_cascade(cfd, SO_RCVBUF);
#ifdef SO_NOSIGPIPE
        setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        // Cap concurrent detached proxy worker threads to protect PS4 thread/stack budget
        if (active_workers_.load() >= 16) {
            send_simple_response(cfd, 503, "Service Unavailable", "text/plain", "Proxy busy", false, false);
            close(cfd);
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(client_fds_mtx_);
            active_client_fds_.push_back(cfd);
        }

        active_workers_.fetch_add(1);
        if (!thread_util::spawn_detached([this, cfd]() {
                handle_client(cfd);
                {
                    std::lock_guard<std::mutex> lk(client_fds_mtx_);
                    active_client_fds_.erase(
                        std::remove(active_client_fds_.begin(), active_client_fds_.end(), cfd),
                        active_client_fds_.end()
                    );
                }
                close(cfd);
                active_workers_.fetch_sub(1);
            })) {
            {
                std::lock_guard<std::mutex> lk(client_fds_mtx_);
                active_client_fds_.erase(
                    std::remove(active_client_fds_.begin(), active_client_fds_.end(), cfd),
                    active_client_fds_.end()
                );
            }
            close(cfd);
            active_workers_.fetch_sub(1);
        }
    }
}

void StreamProxy::handle_client(int client_fd) {
    ConnReader reader;
    reader.fd = client_fd;

    // HTTP/1.1 Keep-Alive loop: lets PS4 BGFT issue hundreds of Range requests over
    // the SAME loopback TCP socket without repeated TCP teardown/setup overhead!
    for (int req_count = 0; req_count < 2000 && running_.load(); ++req_count) {
        std::string method, path;
        std::map<std::string, std::string> headers;
        int timeout_s = (req_count == 0) ? 10 : 30;
        if (!reader.read_http_headers(method, path, headers, timeout_s)) {
            return;
        }

        bool client_wants_close = false;
        auto cit = headers.find("connection");
        if (cit != headers.end() && to_lower_ascii(cit->second).find("close") != std::string::npos) {
            client_wants_close = true;
        }
        bool keep_alive = !client_wants_close;

        if (method == "GET" && path == "/health") {
            if (!send_simple_response(client_fd, 200, "OK", "text/plain", "OK", false, keep_alive)) return;
            continue;
        }

        bool is_head = (method == "HEAD");
        if (method != "GET" && !is_head) {
            send_simple_response(client_fd, 405, "Method Not Allowed", "text/plain", "Method Not Allowed", false, false);
            return;
        }

        // 1. BGFT Manifest JSON: /manifest/<id>.json
        constexpr const char* kManifestPrefix = "/manifest/";
        if (path.rfind(kManifestPrefix, 0) == 0 && path.size() > 15 &&
            path.substr(path.size() - 5) == ".json") {
            std::string id = path.substr(10, path.size() - 15);
            std::string manifest;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(id);
                if (it != entries_.end()) manifest = it->second.manifest_json;
            }
            if (manifest.empty()) {
                if (!send_simple_response(client_fd, 404, "Not Found", "text/plain", "Manifest not found", is_head, keep_alive)) return;
                continue;
            }
            if (!send_simple_response(client_fd, 200, "OK", "application/json", manifest, is_head, keep_alive)) return;
            continue;
        }

        // 2. Local PS4 PKG LAN Share: /local-pkg/<id>.pkg
        constexpr const char* kLocalPrefix = "/local-pkg/";
        if (path.rfind(kLocalPrefix, 0) == 0 && path.size() > 11) {
            std::string id = path.substr(11);
            if (id.size() > 4 && to_lower_ascii(id.substr(id.size() - 4)) == ".pkg") {
                id = id.substr(0, id.size() - 4);
            }

            StreamEntry entry_copy;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(id);
                if (it != entries_.end() && !it->second.local_file_path.empty()) {
                    it->second.active_connections++;
                    entry_copy = it->second;
                    found = true;
                }
            }
            if (!found) {
                if (!send_simple_response(client_fd, 404, "Not Found", "text/plain", "Local PKG not found", is_head, keep_alive)) return;
                continue;
            }

            std::string range_hdr;
            auto rit = headers.find("range");
            if (rit != headers.end()) range_hdr = rit->second;

            bool stay_alive = serve_local_file(client_fd, method, entry_copy, range_hdr, keep_alive);

            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(id);
                if (it != entries_.end() && it->second.active_connections > 0) {
                    it->second.active_connections--;
                }
            }
            if (!stay_alive) return;
            continue;
        }

        // 3. Zero-disk PKG Stream: /stream/<id>.pkg (or /stream/<id>)
        constexpr const char* kStreamPrefix = "/stream/";
        if (path.rfind(kStreamPrefix, 0) == 0 && path.size() > 8) {
            std::string id = path.substr(8);
            if (id.size() > 4 && to_lower_ascii(id.substr(id.size() - 4)) == ".pkg") {
                id = id.substr(0, id.size() - 4);
            }

            StreamEntry entry_copy;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(id);
                if (it != entries_.end()) {
                    it->second.active_connections++;
                    entry_copy = it->second;
                    found = true;
                }
            }
            if (!found) {
                if (!send_simple_response(client_fd, 404, "Not Found", "text/plain", "Stream not registered", is_head, keep_alive)) return;
                continue;
            }

            std::string range_hdr;
            auto rit = headers.find("range");
            if (rit != headers.end()) range_hdr = rit->second;

            bool stay_alive = serve_stream(client_fd, method, entry_copy, range_hdr, keep_alive);

            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(id);
                if (it != entries_.end() && it->second.active_connections > 0) {
                    it->second.active_connections--;
                }
            }
            if (!stay_alive) return;
            continue;
        }

        if (!send_simple_response(client_fd, 404, "Not Found", "text/plain", "Not Found", is_head, keep_alive)) return;
    }
}

bool StreamProxy::serve_stream(
    int client_fd,
    const std::string& method,
    const StreamEntry& entry,
    const std::string& range_header,
    bool keep_alive
) {
    // Fast-path HEAD using already-probed PKG size (avoids hosts that block HEAD with 403/405!)
    if (method == "HEAD" && entry.package_size > 0) {
        std::ostringstream oss;
        oss << "HTTP/1.1 200 OK\r\n"
            << "Content-Type: application/octet-stream\r\n"
            << "Content-Length: " << entry.package_size << "\r\n"
            << "Accept-Ranges: bytes\r\n"
            << "Content-Disposition: attachment; filename=\"" << entry.filename << "\"\r\n"
            << (keep_alive ? "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=2000\r\n\r\n"
                           : "Connection: close\r\n\r\n");
        std::string hdr = oss.str();
        return send_all(client_fd, hdr.data(), hdr.size()) && keep_alive;
    }

    // Compressed archive (.zip Deflate/BZip2, .rar, .7z): stream-extract via RollingStreamBuffer
    if (entry.is_archive && !entry.archive_stored_direct) {
        return serve_archive_stream(client_fd, method, entry, range_header, keep_alive);
    }

    // Plain .pkg or ZIP-Store .pkg with known total size:
    // Use Zero-Disk 24 MB RAM Read-Ahead Ring Streamer + 4 MB Pinned Header Cache!
    if (method == "GET" && entry.package_size > 0) {
        uint64_t total_size = entry.package_size;
        uint64_t req_start = 0;
        uint64_t req_end = total_size - 1;
        bool req_has_end = true;
        bool is_range = false;

        if (!range_header.empty()) {
            if (!parse_byte_range(range_header, total_size, req_start, req_end, req_has_end)) {
                return send_simple_response(client_fd, 416, "Range Not Satisfiable", "text/plain", "Invalid Range", false, keep_alive);
            }
            if (!req_has_end || req_end >= total_size) req_end = total_size - 1;
            is_range = true;
        }

        uint64_t send_len = req_end - req_start + 1;

        auto build_headers = [&](bool ka) -> std::string {
            std::ostringstream oss;
            if (is_range) {
                oss << "HTTP/1.1 206 Partial Content\r\n"
                    << "Content-Range: bytes " << req_start << "-" << req_end << "/" << total_size << "\r\n";
            } else {
                oss << "HTTP/1.1 200 OK\r\n";
            }
            oss << "Content-Type: application/octet-stream\r\n"
                << "Content-Length: " << send_len << "\r\n"
                << "Accept-Ranges: bytes\r\n"
                << "Content-Disposition: attachment; filename=\"" << entry.filename << "\"\r\n"
                << (ka ? "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=2000\r\n\r\n"
                       : "Connection: close\r\n\r\n");
            return oss.str();
        };

        // 0-ms RAM fast path: serve BGFT initial header Range probe (e.g. 0-4095) from head_cache
        // BEFORE even starting an upstream connection (avoids wasting bytes 0..resume_offset on resume!)
        if (!entry.head_cache.empty() &&
            req_start < entry.head_cache.size() &&
            req_end < entry.head_cache.size()) {
            std::string hdr = build_headers(keep_alive);
            if (!send_all(client_fd, hdr.data(), hdr.size())) return false;
            if (!send_all(client_fd, entry.head_cache.data() + req_start, static_cast<size_t>(send_len))) return false;
            return keep_alive;
        }

        // Get or lazily create the single continuous PkgReadAheadSession for this stream
        std::shared_ptr<PkgReadAheadSession> session = entry.pkg_session;
        if (!session) {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = entries_.find(entry.id);
            if (it == entries_.end()) {
                return send_simple_response(client_fd, 404, "Not Found", "text/plain", "Stream unregistered", false, false);
            }
            if (!it->second.pkg_session) {
                uint64_t base_off = (it->second.is_archive && it->second.archive_stored_direct)
                                        ? it->second.archive_data_offset
                                        : 0;
                it->second.pkg_session = std::make_shared<PkgReadAheadSession>(
                    it->second.upstream_url,
                    it->second.custom_headers,
                    it->second.package_size,
                    base_off,
                    it->second.head_cache,
                    static_cast<CURLSH*>(curl_share_)
                );
            }
            session = it->second.pkg_session;
        }

        if (session && session->ensure_started(req_start)) {
            std::vector<uint8_t> buf(256 * 1024); // 256 KB loopback send chunks!
            uint64_t cur_off = req_start;
            uint64_t remaining = send_len;
            bool headers_sent = false;
            bool need_side_fetch = false;
            bool ok = true;
            uint64_t window = 0;
            auto last_tick = std::chrono::steady_clock::now();

            while (running_.load() && remaining > 0) {
                size_t to_read = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
                size_t got = 0;
                auto st = session->read_at(cur_off, buf.data(), to_read, send_len, got);
                if (st == PkgReadAheadSession::ReadStatus::SideFetch) {
                    if (!headers_sent) {
                        need_side_fetch = true;
                    } else {
                        ok = false;
                    }
                    break;
                }
                if (st == PkgReadAheadSession::ReadStatus::Error) {
                    ok = false;
                    break;
                }
                if (st == PkgReadAheadSession::ReadStatus::Eof || got == 0) {
                    if (remaining > 0) ok = false;
                    break;
                }

                if (!headers_sent) {
                    std::string hdr = build_headers(keep_alive);
                    if (!send_all(client_fd, hdr.data(), hdr.size())) {
                        ok = false;
                        break;
                    }
                    headers_sent = true;
                }
                if (!send_all(client_fd, buf.data(), got)) {
                    ok = false;
                    break;
                }

                cur_off += got;
                remaining -= got;
                window += got;

                auto now = std::chrono::steady_clock::now();
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_tick).count();
                if (ms >= 250) {
                    double inst = static_cast<double>(window) / (ms / 1000.0);
                    int64_t now_ms = steady_now_ms();
                    std::lock_guard<std::mutex> lk(mtx_);
                    auto it = entries_.find(entry.id);
                    if (it == entries_.end()) {
                        ok = false;
                        break;
                    }
                    it->second.bytes_streamed += window;
                    it->second.last_activity_ms = now_ms;
                    it->second.speed_bps = (it->second.speed_bps > 0.0)
                        ? (it->second.speed_bps * 0.65 + inst * 0.35)
                        : inst;
                    window = 0;
                    last_tick = now;
                }
            }

            if (window > 0) {
                int64_t now_ms = steady_now_ms();
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(entry.id);
                if (it != entries_.end()) {
                    it->second.bytes_streamed += window;
                    it->second.last_activity_ms = now_ms;
                }
            }

            if (need_side_fetch) {
                // Out-of-window small metadata probe: serve cleanly via shared-SSL side curl
                // without interrupting the main 24 MB continuous RAM read-ahead stream!
                return serve_stream_direct_curl(client_fd, method, entry, range_header, keep_alive);
            }

            if (!ok && !headers_sent) {
                std::string serr = session->last_error();
                return send_simple_response(client_fd, 502, "Bad Gateway", "text/plain",
                                            serr.empty() ? "RAM read-ahead stream failed" : serr, false, false);
            }
            return ok && headers_sent && (remaining == 0) && keep_alive;
        }
    }

    return serve_stream_direct_curl(client_fd, method, entry, range_header, keep_alive);
}

bool StreamProxy::serve_stream_direct_curl(
    int client_fd,
    const std::string& method,
    const StreamEntry& entry,
    const std::string& range_header,
    bool keep_alive
) {
    ProxyPipeCtx ctx;
    ctx.self = this;
    ctx.mtx = &mtx_;
    ctx.entries = &entries_;
    ctx.running = &running_;
    ctx.stream_id = entry.id;
    ctx.filename = entry.filename;
    ctx.client_fd = client_fd;
    ctx.known_total = entry.package_size;
    ctx.keep_alive = keep_alive;

    std::string curl_range;
    if (!range_header.empty()) {
        if (!parse_byte_range(range_header, entry.package_size, ctx.req_start, ctx.req_end, ctx.req_has_end)) {
            return send_simple_response(client_fd, 416, "Range Not Satisfiable", "text/plain", "Invalid Range", false, keep_alive);
        }
        ctx.client_requested_range = true;
        if (entry.is_archive && entry.archive_stored_direct) {
            ctx.is_subrange_slice = true;
            uint64_t up_start = entry.archive_data_offset + ctx.req_start;
            uint64_t up_end = entry.archive_data_offset +
                (ctx.req_has_end ? ctx.req_end : (entry.package_size > 0 ? entry.package_size - 1 : 0));
            curl_range = std::to_string(up_start) + "-" + std::to_string(up_end);
        } else if (ctx.req_has_end) {
            curl_range = std::to_string(ctx.req_start) + "-" + std::to_string(ctx.req_end);
        } else {
            curl_range = std::to_string(ctx.req_start) + "-";
        }
    } else if (entry.is_archive && entry.archive_stored_direct && entry.package_size > 0) {
        ctx.is_subrange_slice = true;
        uint64_t up_start = entry.archive_data_offset;
        uint64_t up_end = entry.archive_data_offset + entry.package_size - 1;
        curl_range = std::to_string(up_start) + "-" + std::to_string(up_end);
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        return send_simple_response(client_fd, 502, "Bad Gateway", "text/plain", "curl init failed", false, false);
    }
    ctx.curl = curl;

    struct curl_slist* hdr_list = nullptr;
    bool has_ua = false;
    for (const auto& [k, v] : entry.custom_headers) {
        if (k.empty() || v.empty()) continue;
        std::string lk = to_lower_ascii(k);
        if (lk == "range") continue;
        if (lk == "user-agent") has_ua = true;
        std::string h = k + ": " + v;
        hdr_list = curl_slist_append(hdr_list, h.c_str());
    }

    if (curl_share_) {
        curl_easy_setopt(curl, CURLOPT_SHARE, static_cast<CURLSH*>(curl_share_));
    }
    curl_easy_setopt(curl, CURLOPT_URL, entry.upstream_url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 512L * 1024L);
    curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, curl_upstream_sockopt_cb);
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    if (!has_ua) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "PS4-PKG-Store/2.0 (OpenOrbis)");
    }
    if (hdr_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
    }
    if (!curl_range.empty()) {
        curl_easy_setopt(curl, CURLOPT_RANGE, curl_range.c_str());
    }
    if (method == "HEAD") {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    }

    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, proxy_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, proxy_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, proxy_xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    CURLcode res = curl_easy_perform(curl);

    if (ctx.bytes_window > 0) {
        int64_t now_ms = steady_now_ms();
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(entry.id);
        if (it != entries_.end()) {
            it->second.bytes_streamed += ctx.bytes_window;
            it->second.last_activity_ms = now_ms;
        }
    }

    bool can_stay_alive = false;
    if (!ctx.headers_sent && !ctx.client_failed && !ctx.finished_range) {
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        if (method == "HEAD" && res == CURLE_OK && code >= 200 && code < 300) {
            curl_off_t cl = -1;
            curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
            std::ostringstream oss;
            oss << "HTTP/1.1 200 OK\r\n"
                << "Content-Type: application/octet-stream\r\n";
            if (cl > 0) oss << "Content-Length: " << static_cast<uint64_t>(cl) << "\r\n";
            oss << "Accept-Ranges: bytes\r\n"
                << (keep_alive ? "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=2000\r\n\r\n"
                               : "Connection: close\r\n\r\n");
            std::string h = oss.str();
            can_stay_alive = send_all(client_fd, h.data(), h.size()) && keep_alive;
        } else if (code >= 400) {
            can_stay_alive = send_simple_response(client_fd, static_cast<int>(code), "Upstream Error", "text/plain",
                                                  "Upstream HTTP " + std::to_string(code), method == "HEAD", false);
        } else {
            can_stay_alive = send_simple_response(client_fd, 502, "Bad Gateway", "text/plain",
                                                  curl_easy_strerror(res), method == "HEAD", false);
        }
    } else if (ctx.headers_sent && !ctx.client_failed && !ctx.upstream_error) {
        bool clean_done = (res == CURLE_OK) || (ctx.finished_range && ctx.send_remaining == 0);
        can_stay_alive = clean_done && ctx.keep_alive;
    }

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);
    return can_stay_alive;
}

bool StreamProxy::serve_archive_stream(
    int client_fd,
    const std::string& method,
    const StreamEntry& entry,
    const std::string& range_header,
    bool keep_alive
) {
    uint64_t total_size = entry.package_size;
    if (total_size == 0) {
        return send_simple_response(client_fd, 502, "Bad Gateway", "text/plain", "Unknown archive PKG size", method == "HEAD", false);
    }

    uint64_t req_start = 0;
    uint64_t req_end = total_size - 1;
    bool req_has_end = true;
    bool is_range = false;

    if (!range_header.empty()) {
        if (!parse_byte_range(range_header, total_size, req_start, req_end, req_has_end)) {
            return send_simple_response(client_fd, 416, "Range Not Satisfiable", "text/plain", "Invalid Range", method == "HEAD", keep_alive);
        }
        if (!req_has_end || req_end >= total_size) req_end = total_size - 1;
        is_range = true;
    }

    uint64_t send_len = req_end - req_start + 1;
    bool headers_sent = false;
    uint64_t window = 0;
    auto last_tick = std::chrono::steady_clock::now();

    auto send_headers_once = [&]() -> bool {
        if (headers_sent) return true;
        headers_sent = true;
        std::ostringstream oss;
        if (is_range) {
            oss << "HTTP/1.1 206 Partial Content\r\n"
                << "Content-Range: bytes " << req_start << "-" << req_end << "/" << total_size << "\r\n";
        } else {
            oss << "HTTP/1.1 200 OK\r\n";
        }
        oss << "Content-Type: application/octet-stream\r\n"
            << "Content-Length: " << send_len << "\r\n"
            << "Accept-Ranges: bytes\r\n"
            << "Content-Disposition: attachment; filename=\"" << entry.filename << "\"\r\n"
            << (keep_alive ? "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=2000\r\n\r\n"
                           : "Connection: close\r\n\r\n");
        std::string hdr = oss.str();
        return send_all(client_fd, hdr.data(), hdr.size());
    };

    if (method == "HEAD") {
        return send_headers_once() && keep_alive;
    }

    // Fast path: serve BGFT header Range probes (e.g. 0-4095 / 0-65535) instantly from RAM
    if (!entry.head_cache.empty() &&
        req_start < entry.head_cache.size() &&
        req_end < entry.head_cache.size()) {
        if (!send_headers_once()) return false;
        if (!send_all(client_fd, entry.head_cache.data() + req_start, static_cast<size_t>(send_len))) return false;
        return keep_alive;
    }

    // Primary path (ezRemote Client SplitFile pattern): read from single linear ArchiveRollingSession
    std::shared_ptr<archive_stream::ArchiveRollingSession> session = entry.rolling_session;
    if (!session) {
        std::string cdir;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            cdir = cache_dir_;
            auto it = entries_.find(entry.id);
            if (it != entries_.end()) {
                if (!it->second.rolling_session && !cdir.empty()) {
                    auto sess = std::make_shared<archive_stream::ArchiveRollingSession>();
                    if (sess->start(cdir, entry.id, entry.upstream_url, entry.custom_headers, entry.archive_entry_name)) {
                        it->second.rolling_session = sess;
                    }
                }
                session = it->second.rolling_session;
            }
        }
    }

    if (session) {
        std::vector<uint8_t> buf(256 * 1024);
        uint64_t cur_off = req_start;
        uint64_t remaining = send_len;
        bool ok = true;

        while (running_.load() && remaining > 0) {
            size_t to_read = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
            ssize_t rd = session->read_at(cur_off, buf.data(), to_read);
            if (rd < 0) {
                ok = false;
                break;
            }
            if (rd == 0) {
                break; // EOF
            }
            if (!send_headers_once()) {
                ok = false;
                break;
            }
            if (!send_all(client_fd, buf.data(), static_cast<size_t>(rd))) {
                ok = false;
                break;
            }
            cur_off += static_cast<uint64_t>(rd);
            remaining -= static_cast<uint64_t>(rd);

            window += static_cast<uint64_t>(rd);
            auto now = std::chrono::steady_clock::now();
            double dt = std::chrono::duration<double>(now - last_tick).count();
            if (dt >= 0.25) {
                double bps = static_cast<double>(window) / dt;
                int64_t now_ms = steady_now_ms();
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    auto it = entries_.find(entry.id);
                    if (it != entries_.end()) {
                        it->second.bytes_streamed += window;
                        it->second.last_activity_ms = now_ms;
                        it->second.speed_bps = bps;
                    }
                }
                window = 0;
                last_tick = now;
            }
        }

        if (window > 0) {
            int64_t now_ms = steady_now_ms();
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = entries_.find(entry.id);
            if (it != entries_.end()) {
                it->second.bytes_streamed += window;
                it->second.last_activity_ms = now_ms;
            }
        }

        if (!ok && !headers_sent) {
            std::string serr = session->last_error();
            return send_simple_response(client_fd, 502, "Bad Gateway", "text/plain",
                                        serr.empty() ? "Archive rolling stream failed" : serr, false, false);
        }
        return ok && headers_sent && (remaining == 0) && keep_alive;
    }

    // Fallback when cache_dir_ is unset: serialized in-RAM extraction
    std::lock_guard<std::mutex> dec_lk(archive_decode_mtx_);

    std::string stream_err;
    uint64_t total_sent = 0;
    bool ok = archive_stream::stream_archive_entry(
        entry.upstream_url,
        entry.custom_headers,
        entry.archive_entry_name,
        req_start,
        send_len,
        running_,
        [&](const uint8_t* data, size_t len) -> bool {
            if (!send_headers_once()) return false;
            if (!send_all(client_fd, data, len)) return false;

            total_sent += len;
            window += len;
            auto now = std::chrono::steady_clock::now();
            double dt = std::chrono::duration<double>(now - last_tick).count();
            if (dt >= 0.25) {
                double bps = static_cast<double>(window) / dt;
                int64_t now_ms = steady_now_ms();
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    auto it = entries_.find(entry.id);
                    if (it != entries_.end()) {
                        it->second.bytes_streamed += window;
                        it->second.last_activity_ms = now_ms;
                        it->second.speed_bps = bps;
                    }
                }
                window = 0;
                last_tick = now;
            }
            return true;
        },
        &stream_err
    );

    if (window > 0) {
        int64_t now_ms = steady_now_ms();
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(entry.id);
        if (it != entries_.end()) {
            it->second.bytes_streamed += window;
            it->second.last_activity_ms = now_ms;
        }
    }

    if (!ok && !headers_sent) {
        return send_simple_response(client_fd, 502, "Bad Gateway", "text/plain",
                                    stream_err.empty() ? "Archive stream failed" : stream_err, false, false);
    }
    return ok && headers_sent && (total_sent == send_len) && keep_alive;
}

bool StreamProxy::serve_local_file(
    int client_fd,
    const std::string& method,
    const StreamEntry& entry,
    const std::string& range_header,
    bool keep_alive
) {
    FILE* fp = std::fopen(entry.local_file_path.c_str(), "rb");
    if (!fp) {
        return send_simple_response(client_fd, 404, "Not Found", "text/plain", "File unavailable", method == "HEAD", keep_alive);
    }

    if (fseeko(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return send_simple_response(client_fd, 500, "Internal Error", "text/plain", "Seek failed", method == "HEAD", false);
    }
    off_t fsz_off = ftello(fp);
    if (fsz_off <= 0) {
        std::fclose(fp);
        return send_simple_response(client_fd, 404, "Not Found", "text/plain", "Empty file", method == "HEAD", keep_alive);
    }
    uint64_t total_size = static_cast<uint64_t>(fsz_off);

    uint64_t start = 0;
    uint64_t end = total_size - 1;
    bool is_range = false;
    bool has_end = false;
    if (!range_header.empty()) {
        if (!parse_byte_range(range_header, total_size, start, end, has_end)) {
            std::fclose(fp);
            return send_simple_response(client_fd, 416, "Range Not Satisfiable", "text/plain", "Invalid Range", method == "HEAD", keep_alive);
        }
        is_range = true;
    }

    uint64_t send_len = (end >= start) ? (end - start + 1) : 0;

    std::ostringstream oss;
    if (is_range) {
        oss << "HTTP/1.1 206 Partial Content\r\n"
            << "Content-Range: bytes " << start << "-" << end << "/" << total_size << "\r\n";
    } else {
        oss << "HTTP/1.1 200 OK\r\n";
    }
    oss << "Content-Length: " << send_len << "\r\n"
        << "Accept-Ranges: bytes\r\n"
        << "Content-Type: application/octet-stream\r\n"
        << "Content-Disposition: attachment; filename=\"" << entry.filename << "\"\r\n"
        << (keep_alive ? "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=2000\r\n\r\n"
                       : "Connection: close\r\n\r\n");

    std::string hdr = oss.str();
    if (!send_all(client_fd, hdr.data(), hdr.size())) {
        std::fclose(fp);
        return false;
    }
    if (method == "HEAD") {
        std::fclose(fp);
        return keep_alive;
    }

    if (fseeko(fp, static_cast<off_t>(start), SEEK_SET) != 0) {
        std::fclose(fp);
        return false;
    }

    std::vector<char> buf(256 * 1024);
    uint64_t remaining = send_len;
    uint64_t window = 0;
    auto last_tick = std::chrono::steady_clock::now();
    bool ok = true;

    while (running_.load() && remaining > 0) {
        size_t chunk = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
        size_t rd = std::fread(buf.data(), 1, chunk, fp);
        if (rd == 0) { ok = false; break; }
        if (!send_all(client_fd, buf.data(), rd)) { ok = false; break; }
        remaining -= rd;
        window += rd;

        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_tick).count();
        if (ms >= 250) {
            double inst = static_cast<double>(window) / (ms / 1000.0);
            int64_t now_ms = steady_now_ms();
            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(entry.id);
                if (it != entries_.end()) {
                    it->second.bytes_streamed += window;
                    it->second.last_activity_ms = now_ms;
                    it->second.speed_bps = (it->second.speed_bps > 0.0)
                        ? (it->second.speed_bps * 0.65 + inst * 0.35)
                        : inst;
                }
            }
            window = 0;
            last_tick = now;
        }
    }

    if (window > 0) {
        int64_t now_ms = steady_now_ms();
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(entry.id);
        if (it != entries_.end()) {
            it->second.bytes_streamed += window;
            it->second.last_activity_ms = now_ms;
        }
    }
    std::fclose(fp);
    return ok && (remaining == 0) && keep_alive;
}
