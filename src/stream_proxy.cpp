#include "stream_proxy.hpp"
#include "archive_stream.hpp"
#include "pkg_installer.hpp"
#include "thread_util.hpp"
#include "../third_party/json.hpp"

#include <algorithm>
#include <vector>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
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

using json = nlohmann::json;

namespace {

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

void send_simple_response(
    int fd,
    int status,
    const char* status_text,
    const char* content_type,
    const std::string& body,
    bool head_only = false
) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status << " " << status_text << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n";
    std::string hdr = oss.str();
    if (!send_all(fd, hdr.data(), hdr.size())) return;
    if (!head_only && !body.empty()) {
        send_all(fd, body.data(), body.size());
    }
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

bool read_http_headers(
    int fd,
    std::string& method,
    std::string& path,
    std::map<std::string, std::string>& headers
) {
    struct timeval tv{};
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string raw;
    char buf[2048];
    size_t header_end = std::string::npos;
    while (raw.size() < 16384) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
        header_end = raw.find("\r\n\r\n");
        if (header_end != std::string::npos) break;
    }
    if (header_end == std::string::npos) return false;

    std::istringstream iss(raw.substr(0, header_end));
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
                // Upstream honored our Range request!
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
                }
            }
        } else {
            oss << "HTTP/1.1 200 OK\r\n";
            if (total > 0) {
                oss << "Content-Length: " << total << "\r\n";
            } else if (cl > 0) {
                oss << "Content-Length: " << static_cast<uint64_t>(cl) << "\r\n";
            }
        }

        oss << "Accept-Ranges: bytes\r\n"
            << "Content-Type: application/octet-stream\r\n"
            << "Content-Disposition: attachment; filename=\"" << ctx->filename << "\"\r\n"
            << "Connection: close\r\n\r\n";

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
            std::lock_guard<std::mutex> lk(*ctx->mtx);
            auto it = ctx->entries->find(ctx->stream_id);
            if (it == ctx->entries->end()) {
                return 0; // Stream was unregistered/canceled
            }
            it->second.bytes_streamed += ctx->bytes_window;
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

StreamProxy::StreamProxy() = default;

StreamProxy::~StreamProxy() {
    stop();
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

    // Abort all rolling archive sessions first so blocked HTTP handlers exit immediately
    std::vector<std::shared_ptr<archive_stream::ArchiveRollingSession>> sessions;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& [id, ent] : entries_) {
            if (ent.rolling_session) {
                sessions.push_back(std::move(ent.rolling_session));
            }
        }
        entries_.clear();
    }
    for (auto& s : sessions) {
        if (s) s->stop();
    }

    // Give active worker threads a brief window to notice running_ == false and exit
    for (int i = 0; i < 60 && active_workers_.load() > 0; ++i) {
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
    bool* out_via_proxy
) {
    bool is_plain_http = (upstream_url.rfind("http://", 0) == 0);
    bool via_proxy = !(prefer_direct_http && is_plain_http && headers.empty());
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

    std::shared_ptr<archive_stream::ArchiveRollingSession> old_session;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_session = std::move(it->second.rolling_session);
        }
        entries_[id] = std::move(entry);
    }
    if (old_session) old_session->stop();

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
    entry.archive_head_cache = std::move(head_cache);

    if (!stored_direct && start_session_now && !cdir.empty()) {
        auto sess = std::make_shared<archive_stream::ArchiveRollingSession>();
        if (sess->start(cdir, id, archive_url, headers, entry_name)) {
            entry.rolling_session = std::move(sess);
        }
    }

    std::shared_ptr<archive_stream::ArchiveRollingSession> old_session;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_session = std::move(it->second.rolling_session);
        }
        entries_[id] = std::move(entry);
    }
    if (old_session) old_session->stop();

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

    std::shared_ptr<archive_stream::ArchiveRollingSession> old_session;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_session = std::move(it->second.rolling_session);
        }
        entries_[id] = std::move(entry);
    }
    if (old_session) old_session->stop();

    return base_url() + "/local-pkg/" + id + ".pkg";
}

void StreamProxy::unregister_stream(const std::string& id) {
    std::shared_ptr<archive_stream::ArchiveRollingSession> old_session;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(id);
        if (it != entries_.end()) {
            old_session = std::move(it->second.rolling_session);
            entries_.erase(it);
        }
    }
    if (old_session) old_session->stop();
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
    std::lock_guard<std::mutex> lk(mtx_);
    StreamStats st;
    auto it = entries_.find(id);
    if (it != entries_.end()) {
        st.bytes_streamed = it->second.bytes_streamed;
        st.speed_bps = it->second.speed_bps;
        st.active_connections = it->second.active_connections;
    }
    return st;
}

void StreamProxy::accept_loop() {
    while (running_.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        if (listen_fd_ < 0) break;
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
#ifdef SO_NOSIGPIPE
        setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        active_workers_.fetch_add(1);
        if (!thread_util::spawn_detached([this, cfd]() {
                handle_client(cfd);
                close(cfd);
                active_workers_.fetch_sub(1);
            })) {
            close(cfd);
            active_workers_.fetch_sub(1);
        }
    }
}

void StreamProxy::handle_client(int client_fd) {
    std::string method, path;
    std::map<std::string, std::string> headers;
    if (!read_http_headers(client_fd, method, path, headers)) return;

    if (method == "GET" && path == "/health") {
        send_simple_response(client_fd, 200, "OK", "text/plain", "OK");
        return;
    }

    bool is_head = (method == "HEAD");
    if (method != "GET" && !is_head) {
        send_simple_response(client_fd, 405, "Method Not Allowed", "text/plain", "Method Not Allowed");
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
            send_simple_response(client_fd, 404, "Not Found", "text/plain", "Manifest not found", is_head);
            return;
        }
        send_simple_response(client_fd, 200, "OK", "application/json", manifest, is_head);
        return;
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
            send_simple_response(client_fd, 404, "Not Found", "text/plain", "Local PKG not found", is_head);
            return;
        }

        std::string range_hdr;
        auto rit = headers.find("range");
        if (rit != headers.end()) range_hdr = rit->second;

        serve_local_file(client_fd, method, entry_copy, range_hdr);

        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = entries_.find(id);
            if (it != entries_.end() && it->second.active_connections > 0) {
                it->second.active_connections--;
            }
        }
        return;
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
            send_simple_response(client_fd, 404, "Not Found", "text/plain", "Stream not registered", is_head);
            return;
        }

        std::string range_hdr;
        auto rit = headers.find("range");
        if (rit != headers.end()) range_hdr = rit->second;

        serve_stream(client_fd, method, entry_copy, range_hdr);

        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = entries_.find(id);
            if (it != entries_.end() && it->second.active_connections > 0) {
                it->second.active_connections--;
            }
        }
        return;
    }

    send_simple_response(client_fd, 404, "Not Found", "text/plain", "Not Found", is_head);
}

void StreamProxy::serve_stream(
    int client_fd,
    const std::string& method,
    const StreamEntry& entry,
    const std::string& range_header
) {
    // Fast-path HEAD using already-probed PKG size (avoids hosts that block HEAD with 403/405!)
    if (method == "HEAD" && entry.package_size > 0) {
        std::ostringstream oss;
        oss << "HTTP/1.1 200 OK\r\n"
            << "Content-Type: application/octet-stream\r\n"
            << "Content-Length: " << entry.package_size << "\r\n"
            << "Accept-Ranges: bytes\r\n"
            << "Content-Disposition: attachment; filename=\"" << entry.filename << "\"\r\n"
            << "Connection: close\r\n\r\n";
        std::string hdr = oss.str();
        send_all(client_fd, hdr.data(), hdr.size());
        return;
    }

    // Compressed archive (.zip Deflate/BZip2, .rar, .7z): stream-extract on the fly in RAM!
    if (entry.is_archive && !entry.archive_stored_direct) {
        serve_archive_stream(client_fd, method, entry, range_header);
        return;
    }

    ProxyPipeCtx ctx;
    ctx.self = this;
    ctx.mtx = &mtx_;
    ctx.entries = &entries_;
    ctx.running = &running_;
    ctx.stream_id = entry.id;
    ctx.filename = entry.filename;
    ctx.client_fd = client_fd;
    ctx.known_total = entry.package_size;

    std::string curl_range;
    if (!range_header.empty()) {
        if (!parse_byte_range(range_header, entry.package_size, ctx.req_start, ctx.req_end, ctx.req_has_end)) {
            send_simple_response(client_fd, 416, "Range Not Satisfiable", "text/plain", "Invalid Range");
            return;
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
        send_simple_response(client_fd, 502, "Bad Gateway", "text/plain", "curl init failed");
        return;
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

    curl_easy_setopt(curl, CURLOPT_URL, entry.upstream_url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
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

    // Flush any remaining window bytes into stats
    if (ctx.bytes_window > 0) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(entry.id);
        if (it != entries_.end()) {
            it->second.bytes_streamed += ctx.bytes_window;
        }
    }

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
                << "Connection: close\r\n\r\n";
            std::string h = oss.str();
            send_all(client_fd, h.data(), h.size());
        } else if (code >= 400) {
            send_simple_response(client_fd, static_cast<int>(code), "Upstream Error", "text/plain",
                                 "Upstream HTTP " + std::to_string(code), method == "HEAD");
        } else {
            send_simple_response(client_fd, 502, "Bad Gateway", "text/plain",
                                 curl_easy_strerror(res), method == "HEAD");
        }
    }

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);
}

void StreamProxy::serve_archive_stream(
    int client_fd,
    const std::string& method,
    const StreamEntry& entry,
    const std::string& range_header
) {
    uint64_t total_size = entry.package_size;
    if (total_size == 0) {
        send_simple_response(client_fd, 502, "Bad Gateway", "text/plain", "Unknown archive PKG size", method == "HEAD");
        return;
    }

    uint64_t req_start = 0;
    uint64_t req_end = total_size - 1;
    bool req_has_end = true;
    bool is_range = false;

    if (!range_header.empty()) {
        if (!parse_byte_range(range_header, total_size, req_start, req_end, req_has_end)) {
            send_simple_response(client_fd, 416, "Range Not Satisfiable", "text/plain", "Invalid Range", method == "HEAD");
            return;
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
            << "Connection: close\r\n\r\n";
        std::string hdr = oss.str();
        return send_all(client_fd, hdr.data(), hdr.size());
    };

    if (method == "HEAD") {
        send_headers_once();
        return;
    }

    // Fast path: serve BGFT header Range probes (e.g. 0-4095 / 0-65535) instantly from RAM
    // without waiting for rolling extraction!
    if (!entry.archive_head_cache.empty() &&
        req_start < entry.archive_head_cache.size() &&
        req_end < entry.archive_head_cache.size()) {
        if (send_headers_once()) {
            send_all(client_fd, entry.archive_head_cache.data() + req_start, static_cast<size_t>(send_len));
        }
        return;
    }

    // Primary path (ezRemote Client SplitFile pattern): read from the single linear
    // ArchiveRollingSession so BGFT can seek/re-read without ever restarting LZMA2/RAR5/Deflate!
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
        std::vector<uint8_t> buf(65536);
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
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    auto it = entries_.find(entry.id);
                    if (it != entries_.end()) {
                        it->second.bytes_streamed += window;
                        it->second.speed_bps = bps;
                    }
                }
                window = 0;
                last_tick = now;
            }
        }

        if (window > 0) {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = entries_.find(entry.id);
            if (it != entries_.end()) {
                it->second.bytes_streamed += window;
            }
        }

        if (!ok && !headers_sent) {
            std::string serr = session->last_error();
            send_simple_response(client_fd, 502, "Bad Gateway", "text/plain",
                                 serr.empty() ? "Archive rolling stream failed" : serr);
        }
        return;
    }

    // Fallback when cache_dir_ is unset: serialized in-RAM extraction
    std::lock_guard<std::mutex> dec_lk(archive_decode_mtx_);

    std::string stream_err;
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

            window += len;
            auto now = std::chrono::steady_clock::now();
            double dt = std::chrono::duration<double>(now - last_tick).count();
            if (dt >= 0.25) {
                double bps = static_cast<double>(window) / dt;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    auto it = entries_.find(entry.id);
                    if (it != entries_.end()) {
                        it->second.bytes_streamed += window;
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
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(entry.id);
        if (it != entries_.end()) {
            it->second.bytes_streamed += window;
        }
    }

    if (!ok && !headers_sent) {
        send_simple_response(client_fd, 502, "Bad Gateway", "text/plain",
                             stream_err.empty() ? "Archive stream failed" : stream_err);
    }
}

void StreamProxy::serve_local_file(
    int client_fd,
    const std::string& method,
    const StreamEntry& entry,
    const std::string& range_header
) {
    FILE* fp = std::fopen(entry.local_file_path.c_str(), "rb");
    if (!fp) {
        send_simple_response(client_fd, 404, "Not Found", "text/plain", "File unavailable", method == "HEAD");
        return;
    }

    if (fseeko(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        send_simple_response(client_fd, 500, "Internal Error", "text/plain", "Seek failed", method == "HEAD");
        return;
    }
    off_t fsz_off = ftello(fp);
    if (fsz_off <= 0) {
        std::fclose(fp);
        send_simple_response(client_fd, 404, "Not Found", "text/plain", "Empty file", method == "HEAD");
        return;
    }
    uint64_t total_size = static_cast<uint64_t>(fsz_off);

    uint64_t start = 0;
    uint64_t end = total_size - 1;
    bool is_range = false;
    bool has_end = false;
    if (!range_header.empty()) {
        if (!parse_byte_range(range_header, total_size, start, end, has_end)) {
            std::fclose(fp);
            send_simple_response(client_fd, 416, "Range Not Satisfiable", "text/plain", "Invalid Range", method == "HEAD");
            return;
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
        << "Connection: close\r\n\r\n";

    std::string hdr = oss.str();
    if (!send_all(client_fd, hdr.data(), hdr.size()) || method == "HEAD") {
        std::fclose(fp);
        return;
    }

    if (fseeko(fp, static_cast<off_t>(start), SEEK_SET) != 0) {
        std::fclose(fp);
        return;
    }

    std::vector<char> buf(65536);
    uint64_t remaining = send_len;
    uint64_t window = 0;
    auto last_tick = std::chrono::steady_clock::now();

    while (running_.load() && remaining > 0) {
        size_t chunk = static_cast<size_t>(std::min<uint64_t>(buf.size(), remaining));
        size_t rd = std::fread(buf.data(), 1, chunk, fp);
        if (rd == 0) break;
        if (!send_all(client_fd, buf.data(), rd)) break;
        remaining -= rd;
        window += rd;

        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_tick).count();
        if (ms >= 250) {
            double inst = static_cast<double>(window) / (ms / 1000.0);
            {
                std::lock_guard<std::mutex> lk(mtx_);
                auto it = entries_.find(entry.id);
                if (it != entries_.end()) {
                    it->second.bytes_streamed += window;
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
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(entry.id);
        if (it != entries_.end()) {
            it->second.bytes_streamed += window;
        }
    }
    std::fclose(fp);
}
