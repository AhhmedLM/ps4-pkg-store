#include "../src/arabic_shaper.hpp"
#include "../src/catalog.hpp"
#include "../src/config.hpp"
#include "../src/downloader.hpp"
#include "../src/pkg_installer.hpp"
#include "../src/web_bridge.hpp"
#include "../third_party/json.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;

namespace {

std::vector<uint8_t> make_synthetic_pkg(size_t total_size) {
    std::vector<uint8_t> data(total_size, 0xAB);
    // PS4 PKG Magic: 0x7F 'C' 'N' 'T'
    data[0] = 0x7F; data[1] = 'C'; data[2] = 'N'; data[3] = 'T';
    // Big-endian pkg_size at 0x18
    uint64_t sz = total_size;
    for (int i = 0; i < 8; ++i) {
        data[0x18 + i] = static_cast<uint8_t>((sz >> (56 - i * 8)) & 0xFF);
    }
    // 36-char Content ID at 0x40
    const char* cid = "IV0000-TEST12345_00-RESUMETEST000001";
    std::memcpy(data.data() + 0x40, cid, 36);
    // Content type 0x1A (GD) at 0x74
    data[0x74] = 0; data[0x75] = 0; data[0x76] = 0; data[0x77] = 0x1A;
    // Fill payload with deterministic pattern so we verify exact byte integrity across resume
    for (size_t i = 0x100; i < total_size; ++i) {
        data[i] = static_cast<uint8_t>((i * 31 + 17) & 0xFF);
    }
    return data;
}

class RangeTestHttpServer {
public:
    explicit RangeTestHttpServer(std::vector<uint8_t> payload)
        : payload_(std::move(payload)) {}

    ~RangeTestHttpServer() { stop(); }

    int start() {
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        int opt = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        listen(fd_, 4);
        running_ = true;
        th_ = std::thread([this] { serve(); });
        return port_;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (fd_ >= 0) { shutdown(fd_, SHUT_RDWR); close(fd_); fd_ = -1; }
        if (th_.joinable()) th_.join();
    }

    int range_hits() const { return range_hits_.load(); }

private:
    void serve() {
        while (running_) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(fd_, &rfds);
            timeval tv{0, 100000};
            if (select(fd_ + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
            int cfd = accept(fd_, nullptr, nullptr);
            if (cfd < 0) continue;

            char buf[2048]{};
            ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                std::string req(buf, static_cast<size_t>(n));
                size_t start = 0;
                bool has_range = false;
                auto pos = req.find("Range: bytes=");
                if (pos == std::string::npos) pos = req.find("range: bytes=");
                if (pos != std::string::npos) {
                    has_range = true;
                    size_t dash = req.find('-', pos + 13);
                    if (dash != std::string::npos) {
                        start = std::stoull(req.substr(pos + 13, dash - (pos + 13)));
                    }
                }
                if (has_range && start > 0 && start < payload_.size()) {
                    range_hits_.fetch_add(1);
                    size_t rem = payload_.size() - start;
                    std::ostringstream hdr;
                    hdr << "HTTP/1.1 206 Partial Content\r\n"
                        << "Accept-Ranges: bytes\r\n"
                        << "Content-Range: bytes " << start << "-" << (payload_.size() - 1) << "/" << payload_.size() << "\r\n"
                        << "Content-Length: " << rem << "\r\n"
                        << "Connection: close\r\n\r\n";
                    std::string h = hdr.str();
                    send(cfd, h.data(), h.size(), 0);
                    send(cfd, payload_.data() + start, rem, 0);
                } else {
                    std::ostringstream hdr;
                    hdr << "HTTP/1.1 200 OK\r\n"
                        << "Accept-Ranges: bytes\r\n"
                        << "Content-Length: " << payload_.size() << "\r\n"
                        << "Connection: close\r\n\r\n";
                    std::string h = hdr.str();
                    send(cfd, h.data(), h.size(), 0);
                    send(cfd, payload_.data(), payload_.size(), 0);
                }
            }
            close(cfd);
        }
    }

    std::vector<uint8_t> payload_;
    int fd_ = -1;
    int port_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<int> range_hits_{0};
    std::thread th_;
};

size_t write_str_cb(char* p, size_t s, size_t n, void* u) {
    static_cast<std::string*>(u)->append(p, s * n);
    return s * n;
}

} // namespace

int main() {
    curl_global_init(CURL_GLOBAL_DEFAULT);

    // 1. Test Arabic Shaper & BiDi
    {
        assert(!arabic::contains_arabic("PS4 PKG Store 1.0"));
        assert(arabic::contains_arabic("المعرض"));
        std::string shaped = arabic::shape_for_render("لا توجد تحميلات PS4 100%");
        assert(!shaped.empty());
        // Embedded LTR tokens must stay intact left-to-right!
        assert(shaped.find("PS4 100%") != std::string::npos);
        std::cout << "[PASS] Arabic contextual shaper & BiDi\n";
    }

    // 2. Test PS4 PKG Header Inspection
    const std::string test_dir = "/tmp/ps4_pkg_store_test";
    system(("rm -rf " + test_dir).c_str());
    config::ensure_dir(test_dir);

    auto pkg_bytes = make_synthetic_pkg(512 * 1024);
    {
        std::string valid_pkg = test_dir + "/valid.pkg";
        std::ofstream ofs(valid_pkg, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(pkg_bytes.data()), pkg_bytes.size());
        ofs.close();

        PkgMetadata m = pkg_installer::inspect_pkg(valid_pkg);
        assert(m.valid);
        assert(m.title_id == "TEST12345");
        assert(m.package_type_str == "PS4GD");
        assert(m.header_pkg_size == pkg_bytes.size());

        std::string bad_pkg = test_dir + "/bad.pkg";
        config::atomic_write_file(bad_pkg, "<html>Not a PKG</html>");
        PkgMetadata bad_m = pkg_installer::inspect_pkg(bad_pkg);
        assert(!bad_m.valid);
        std::cout << "[PASS] PS4 PKG header validation\n";
    }

    // 3. Test Catalog JSON Parsing
    {
        std::ifstream ifs("sample_catalog.json");
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        std::vector<CatalogItem> items;
        std::string err;
        bool ok = CatalogManager::parse_json(content, items, err);
        assert(ok && items.size() >= 4);
        assert(items[0].title_id == "APOL00004");
        std::cout << "[PASS] JSON Catalog parser (" << items.size() << " items)\n";
    }

    // 4. Test True Resumable HTTP Range Download Across Simulated PS4 Reboot!
    {
        RangeTestHttpServer srv(pkg_bytes);
        int port = srv.start();
        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/test.pkg";

        AppConfig cfg = config::load(test_dir + "/run1");
        cfg.auto_install = true;
        cfg.auto_delete_after_install = false; // keep file so we verify exact bytes!
        cfg.auto_resume_on_boot = true;
        config::save(cfg);

        // Simulate a partial 200 KB download interrupted by PS4 power-off!
        const size_t partial_len = 200 * 1024;
        std::string part_path = cfg.download_dir + "/reboot_task.pkg.part";
        std::string final_path = cfg.download_dir + "/reboot_task.pkg";
        {
            std::ofstream ofs(part_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(pkg_bytes.data()), partial_len);
        }
        json q = {
            {"version", 1},
            {"tasks", json::array({{
                {"id", "reboot_task"},
                {"title", "Reboot Resume Test PKG"},
                {"title_id", "TEST12345"},
                {"url", url},
                {"part_path", part_path},
                {"final_path", final_path},
                {"state", "downloading"},
                {"downloaded_bytes", partial_len},
                {"total_bytes", pkg_bytes.size()}
            }})}
        };
        config::atomic_write_file(cfg.data_dir + "/queue.json", q.dump(2));

        // Boot fresh DownloadManager (simulating PS4 power-on!)
        DownloadManager dl(cfg);
        dl.start();

        bool finished = false;
        for (int i = 0; i < 80; ++i) {
            auto snap = dl.tasks_snapshot();
            if (!snap.empty() && snap[0].state == TaskState::Installed) {
                finished = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        dl.stop();
        srv.stop();

        assert(finished);
        assert(srv.range_hits() >= 1); // Confirmed HTTP 206 Range resume from 200 KB!

        // Verify byte-for-byte integrity of resumed final .pkg
        std::ifstream ifs(final_path, std::ios::binary);
        std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(got.size() == pkg_bytes.size());
        assert(got == pkg_bytes);
        std::cout << "[PASS] Resumable HTTP 206 Range download & PS4 power-off recovery (exact byte match!)\n";
    }

    // 5. Test Embedded LAN Web Bridge Server
    {
        AppConfig cfg = config::load(test_dir + "/run2");
        CatalogManager cat(cfg.data_dir);
        DownloadManager dl(cfg);
        WebBridgeServer bridge(cfg, dl, cat);
        assert(bridge.start(18089));

        std::string resp;
        CURL* c = curl_easy_init();
        curl_easy_setopt(c, CURLOPT_URL, "http://127.0.0.1:18089/api/status");
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_str_cb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &resp);
        assert(curl_easy_perform(c) == CURLE_OK);
        curl_easy_cleanup(c);

        json st = json::parse(resp);
        assert(st["ok"] == true);
        assert(st["port"] == 18089);

        bridge.stop();
        std::cout << "[PASS] Embedded LAN Web Bridge HTTP server\n";
    }

    curl_global_cleanup();
    std::cout << "\nALL CORE TESTS PASSED!\n";
    return 0;
}
