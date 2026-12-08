#include "../src/arabic_shaper.hpp"
#include "../src/archive_stream.hpp"
#include "../src/catalog.hpp"
#include "../src/config.hpp"
#include "../src/downloader.hpp"
#include "../src/lan_share.hpp"
#include "../src/pkg_installer.hpp"
#include "../src/stream_proxy.hpp"
#include "../src/web_bridge.hpp"
#include "../third_party/json.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <dirent.h>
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
    assert(total_size >= 0x1000);
    std::vector<uint8_t> data(total_size, 0xAB);
    // PS4 PKG Magic: 0x7F 'C' 'N' 'T'
    data[0] = 0x7F; data[1] = 'C'; data[2] = 'N'; data[3] = 'T';
    // 36-char Content ID at 0x40
    const char* cid = "IV0000-TEST12345_00-STREAMTEST000001";
    std::memcpy(data.data() + 0x40, cid, 36);
    // Content type 0x1A (GD) at 0x74
    data[0x74] = 0; data[0x75] = 0; data[0x76] = 0; data[0x77] = 0x1A;
    // Content flags = 0 (base game/app) at 0x78
    data[0x78] = 0; data[0x79] = 0; data[0x7A] = 0; data[0x7B] = 0;
    // Real PS4 PKG big-endian package_size at 0x430
    uint64_t sz = total_size;
    for (int i = 0; i < 8; ++i) {
        data[0x430 + i] = static_cast<uint8_t>((sz >> (56 - i * 8)) & 0xFF);
    }
    // 32-byte digest at 0xFE0..0xFFF
    for (size_t i = 0; i < 32; ++i) {
        data[0xFE0 + i] = static_cast<uint8_t>(0x10 + i);
    }
    // Fill payload with deterministic pattern
    for (size_t i = 0x1000; i < total_size; ++i) {
        data[i] = static_cast<uint8_t>((i * 31 + 17) & 0xFF);
    }
    return data;
}

int count_files_in_dir(const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    int count = 0;
    while (struct dirent* ent = readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        ++count;
    }
    closedir(d);
    return count;
}

class RangeTestHttpServer {
public:
    explicit RangeTestHttpServer(std::vector<uint8_t> payload, std::string required_header = "")
        : payload_(std::move(payload)), required_header_(std::move(required_header)) {}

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
        listen(fd_, 8);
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
    int total_requests() const { return total_requests_.load(); }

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

            char buf[4096]{};
            ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                total_requests_.fetch_add(1);
                std::string req(buf, static_cast<size_t>(n));
                if (!required_header_.empty() && req.find(required_header_) == std::string::npos) {
                    const char* unauth = "HTTP/1.1 403 Forbidden\r\nContent-Length: 9\r\nConnection: close\r\n\r\nForbidden";
                    send(cfd, unauth, std::strlen(unauth), 0);
                    close(cfd);
                    continue;
                }

                bool is_head = (req.rfind("HEAD ", 0) == 0);
                size_t start = 0;
                size_t end = payload_.size() - 1;
                bool has_range = false;
                auto pos = req.find("Range: bytes=");
                if (pos == std::string::npos) pos = req.find("range: bytes=");
                if (pos != std::string::npos) {
                    has_range = true;
                    size_t line_end = req.find("\r\n", pos);
                    std::string spec = req.substr(pos + 13, line_end - (pos + 13));
                    size_t dash = spec.find('-');
                    if (dash != std::string::npos) {
                        std::string s_part = spec.substr(0, dash);
                        std::string e_part = spec.substr(dash + 1);
                        if (!s_part.empty()) start = std::stoull(s_part);
                        if (!e_part.empty()) end = std::min<size_t>(std::stoull(e_part), payload_.size() - 1);
                    }
                }

                if (has_range && start < payload_.size() && end >= start) {
                    range_hits_.fetch_add(1);
                    size_t rem = end - start + 1;
                    std::ostringstream hdr;
                    hdr << "HTTP/1.1 206 Partial Content\r\n"
                        << "Accept-Ranges: bytes\r\n"
                        << "Content-Range: bytes " << start << "-" << end << "/" << payload_.size() << "\r\n"
                        << "Content-Length: " << rem << "\r\n"
                        << "Connection: close\r\n\r\n";
                    std::string h = hdr.str();
                    send(cfd, h.data(), h.size(), 0);
                    if (!is_head) {
                        send(cfd, payload_.data() + start, rem, 0);
                    }
                } else {
                    std::ostringstream hdr;
                    hdr << "HTTP/1.1 200 OK\r\n"
                        << "Accept-Ranges: bytes\r\n"
                        << "Content-Length: " << payload_.size() << "\r\n"
                        << "Connection: close\r\n\r\n";
                    std::string h = hdr.str();
                    send(cfd, h.data(), h.size(), 0);
                    if (!is_head) {
                        send(cfd, payload_.data(), payload_.size(), 0);
                    }
                }
            }
            close(cfd);
        }
    }

    std::vector<uint8_t> payload_;
    std::string required_header_;
    int fd_ = -1;
    int port_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<int> range_hits_{0};
    std::atomic<int> total_requests_{0};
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
        assert(!arabic::contains_arabic("PS4 PKG Store 2.0"));
        assert(arabic::contains_arabic("المعرض"));
        std::string shaped = arabic::shape_for_render("لا توجد تحميلات PS4 100%");
        assert(!shaped.empty());
        assert(shaped.find("PS4 100%") != std::string::npos);
        std::cout << "[PASS] Arabic contextual shaper & BiDi\n";
    }

    // 2. Test Real PS4 PKG Header Layout (0x430 size, 0xFE0 digest) + Local & Remote 4KB Probe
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
        assert(!m.is_patch);
        assert(m.header_pkg_size == pkg_bytes.size());
        assert(m.digest_hex.size() == 64);

        std::string bad_pkg = test_dir + "/bad.pkg";
        config::atomic_write_file(bad_pkg, "<html>Not a PKG</html>");
        PkgMetadata bad_m = pkg_installer::inspect_pkg(bad_pkg);
        assert(!bad_m.valid);

        // Remote zero-disk 4KB probe over HTTP Range
        RangeTestHttpServer srv(pkg_bytes);
        int port = srv.start();
        PkgMetadata rm = pkg_installer::probe_remote_pkg("http://127.0.0.1:" + std::to_string(port) + "/remote.pkg");
        srv.stop();
        assert(rm.valid);
        assert(rm.title_id == "TEST12345");
        assert(rm.effective_size() == pkg_bytes.size());
        assert(rm.supports_range);
        assert(srv.range_hits() >= 1);
        std::cout << "[PASS] Real PS4 PKG header inspection & 4KB remote HTTP Range probe\n";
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

    // 4. Test Direct Zero-Disk Stream-Install (Plain HTTP -> BGFT installs while downloading, ZERO temp files!)
    {
        RangeTestHttpServer srv(pkg_bytes);
        int port = srv.start();
        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/direct_stream.pkg";

        AppConfig cfg = config::load(test_dir + "/run_stream_direct");
        cfg.stream_install = true;
        cfg.stream_proxy_port = 18110;
        config::save(cfg);

        DownloadManager dl(cfg);
        dl.start();
        dl.enqueue("Direct Stream Game", url, "TEST12345", pkg_bytes.size());

        bool finished = false;
        bool was_stream = false;
        bool used_proxy = true;
        for (int i = 0; i < 100; ++i) {
            auto snap = dl.tasks_snapshot();
            if (!snap.empty() && snap[0].state == TaskState::Installed) {
                finished = true;
                was_stream = snap[0].stream_mode;
                used_proxy = snap[0].via_proxy;
                assert(snap[0].downloaded_bytes == pkg_bytes.size());
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        dl.stop();
        srv.stop();

        assert(finished);
        assert(was_stream);
        assert(!used_proxy); // Plain HTTP with no custom headers goes straight to BGFT!
        assert(count_files_in_dir(cfg.download_dir) == 0); // ZERO temp .pkg files written to disk!
        std::cout << "[PASS] Direct BGFT Stream-Install (1x storage: 0 temp files written on disk!)\n";
    }

    // 5. Test Zero-Disk Streaming Proxy Mode (Custom Cookie header -> StreamProxy -> BGFT, ZERO temp files!)
    {
        RangeTestHttpServer srv(pkg_bytes, "Cookie: token=secret123");
        int port = srv.start();
        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/auth_stream.pkg";

        AppConfig cfg = config::load(test_dir + "/run_stream_proxy");
        cfg.stream_install = true;
        cfg.stream_proxy_port = 18120;
        config::save(cfg);

        DownloadManager dl(cfg);
        dl.start();
        std::map<std::string, std::string> hdrs = {{"Cookie", "token=secret123"}};
        dl.enqueue("Proxied Stream Game", url, "TEST12345", pkg_bytes.size(), hdrs);

        bool finished = false;
        bool used_proxy = false;
        for (int i = 0; i < 100; ++i) {
            auto snap = dl.tasks_snapshot();
            if (!snap.empty() && snap[0].state == TaskState::Installed) {
                finished = true;
                used_proxy = snap[0].via_proxy;
                assert(snap[0].downloaded_bytes == pkg_bytes.size());
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        dl.stop();
        srv.stop();

        assert(finished);
        assert(used_proxy); // Custom header routed cleanly through zero-disk StreamProxy!
        assert(count_files_in_dir(cfg.download_dir) == 0); // ZERO temp .pkg files written to disk!
        std::cout << "[PASS] Zero-Disk StreamProxy + Custom Header BGFT Stream-Install (0 temp files!)\n";
    }

    // 6. Test Legacy Disk-Staged Resumable HTTP 206 Range Download (when stream_install = false)
    {
        RangeTestHttpServer srv(pkg_bytes);
        int port = srv.start();
        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/legacy.pkg";

        AppConfig cfg = config::load(test_dir + "/run_legacy");
        cfg.stream_install = false;
        cfg.auto_install = true;
        cfg.auto_delete_after_install = false;
        cfg.auto_resume_on_boot = true;
        config::save(cfg);

        const size_t partial_len = 200 * 1024;
        std::string part_path = cfg.download_dir + "/reboot_task.pkg.part";
        std::string final_path = cfg.download_dir + "/reboot_task.pkg";
        {
            std::ofstream ofs(part_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(pkg_bytes.data()), partial_len);
        }
        json q = {
            {"version", 2},
            {"tasks", json::array({{
                {"id", "reboot_task"},
                {"title", "Legacy Resume Test PKG"},
                {"title_id", "TEST12345"},
                {"url", url},
                {"part_path", part_path},
                {"final_path", final_path},
                {"stream_mode", false},
                {"state", "downloading"},
                {"downloaded_bytes", partial_len},
                {"total_bytes", pkg_bytes.size()}
            }})}
        };
        config::atomic_write_file(cfg.data_dir + "/queue.json", q.dump(2));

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
        assert(srv.range_hits() >= 1);

        std::ifstream ifs(final_path, std::ios::binary);
        std::vector<uint8_t> got((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        assert(got.size() == pkg_bytes.size());
        assert(got == pkg_bytes);
        std::cout << "[PASS] Legacy HTTP 206 Range disk-resume fallback (exact byte match!)\n";
    }

    // 7. Test Embedded LAN Web Bridge Server
    {
        AppConfig cfg = config::load(test_dir + "/run_bridge");
        cfg.stream_proxy_port = 18130;
        CatalogManager cat(cfg.data_dir);
        DownloadManager dl(cfg);
        dl.start();
        LanShareManager lan(cfg, dl);
        lan.start(0);
        WebBridgeServer bridge(cfg, dl, cat, lan);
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
        assert(st["stream_install"] == true);
        assert(st["stream_proxy_port"].get<int>() >= 18130);

        bridge.stop();
        lan.stop();
        dl.stop();
        std::cout << "[PASS] Embedded LAN Web Bridge HTTP server\n";
    }

    // 8. Test PS4-to-PS4 LAN Transfer & Multi-Console Push!
    {
        // PS4 #1 (Source console with local PKG)
        AppConfig cfg1 = config::load(test_dir + "/ps4_1");
        cfg1.web_bridge_port = 18091;
        cfg1.stream_proxy_port = 18140;
        CatalogManager cat1(cfg1.data_dir);
        DownloadManager dl1(cfg1);
        dl1.start();

        std::string shared_pkg = cfg1.download_dir + "/shared_game.pkg";
        {
            std::ofstream ofs(shared_pkg, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(pkg_bytes.data()), pkg_bytes.size());
        }
        LanShareManager lan1(cfg1, dl1);
        lan1.start(0);
        WebBridgeServer bridge1(cfg1, dl1, cat1, lan1);
        assert(bridge1.start(cfg1.web_bridge_port));

        // PS4 #2 (Target console pulling over LAN from PS4 #1)
        AppConfig cfg2 = config::load(test_dir + "/ps4_2");
        cfg2.web_bridge_port = 18092;
        cfg2.stream_proxy_port = 18150;
        cfg2.stream_install = true;
        CatalogManager cat2(cfg2.data_dir);
        DownloadManager dl2(cfg2);
        dl2.start();
        LanShareManager lan2(cfg2, dl2);
        lan2.start(0);
        WebBridgeServer bridge2(cfg2, dl2, cat2, lan2);
        assert(bridge2.start(cfg2.web_bridge_port));

        // PS4 #2 adds PS4 #1 as peer, fetches its library, and stream-installs the local PKG over LAN!
        assert(lan2.add_manual_peer("127.0.0.1", cfg1.web_bridge_port));
        auto lib = lan2.fetch_peer_library("127.0.0.1", cfg1.web_bridge_port);
        assert(!lib.empty());
        assert(lib[0].size_bytes == pkg_bytes.size());
        assert(lib[0].is_local_file);

        dl2.enqueue(lib[0].title, lib[0].pkg_url, lib[0].title_id, lib[0].size_bytes);
        bool ps4_2_installed = false;
        for (int i = 0; i < 100; ++i) {
            auto snap = dl2.tasks_snapshot();
            if (!snap.empty() && snap[0].state == TaskState::Installed) {
                ps4_2_installed = true;
                assert(snap[0].downloaded_bytes == pkg_bytes.size());
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        assert(ps4_2_installed);
        assert(count_files_in_dir(cfg2.download_dir) == 0); // PS4 #2 used 1x space, 0 temp files!

        // Also test Multi-PS4 Push: PS4 #1 pushes to PS4 #2
        assert(lan1.add_manual_peer("127.0.0.1", cfg2.web_bridge_port));
        int total_peers = 0;
        int pushed = lan1.push_to_all_peers("Pushed LAN Game", lib[0].pkg_url, lib[0].title_id, lib[0].size_bytes, {}, &total_peers);
        assert(total_peers == 1 && pushed == 1);

        bridge2.stop();
        lan2.stop();
        dl2.stop();
        bridge1.stop();
        lan1.stop();
        dl1.stop();
        std::cout << "[PASS] PS4-to-PS4 LAN transfer & Multi-Console push (1x storage, 0 temp files on receiver!)\n";
    }

    // 9. Test Zero-Disk Live Archive Extraction + BGFT Stream-Install (.zip Store, .zip Deflate, .7z)
    {
        std::string arch_dir = test_dir + "/archives";
        config::ensure_dir(arch_dir);
        std::string raw_pkg = arch_dir + "/game.pkg";
        {
            std::ofstream ofs(raw_pkg, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(pkg_bytes.data()), pkg_bytes.size());
        }

        std::string zip_store_path = arch_dir + "/game_store.zip";
        std::string zip_deflate_path = arch_dir + "/game_deflate.zip";
        std::string sevenz_path = arch_dir + "/game.7z";

        int rc1 = std::system(("zip -0 -q -j " + zip_store_path + " " + raw_pkg).c_str());
        int rc2 = std::system(("zip -6 -q -j " + zip_deflate_path + " " + raw_pkg).c_str());
        int rc3 = std::system(("7z a -bd -bso0 -bsp0 " + sevenz_path + " " + raw_pkg).c_str());
        assert(rc1 == 0 && rc2 == 0 && rc3 == 0);

        auto run_archive_stream_test = [&](const std::string& path, const std::string& label, const std::string& run_name, int proxy_port) {
            std::ifstream ifs(path, std::ios::binary);
            std::vector<uint8_t> arch_bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            assert(!arch_bytes.empty());

            RangeTestHttpServer srv(arch_bytes);
            int port = srv.start();
            assert(port > 0);

            AppConfig cfg = config::load(test_dir + "/" + run_name);
            cfg.stream_install = true;
            cfg.stream_proxy_port = proxy_port;

            DownloadManager dl(cfg);
            dl.start();

            std::string url = "http://127.0.0.1:" + std::to_string(port) + "/" + label;
            dl.enqueue(label, url, "", 0);

            bool installed = false;
            for (int i = 0; i < 120; ++i) {
                auto snap = dl.tasks_snapshot();
                if (!snap.empty() && snap[0].state == TaskState::Installed) {
                    installed = true;
                    assert(snap[0].is_archive);
                    assert(snap[0].downloaded_bytes == pkg_bytes.size());
                    break;
                }
                if (!snap.empty() && snap[0].state == TaskState::Error) {
                    std::cerr << "Archive test failed (" << label << "): " << snap[0].error_message << "\n";
                    assert(false);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            dl.stop();
            srv.stop();

            assert(installed);
            assert(count_files_in_dir(cfg.download_dir) == 0); // Zero temp PKG files on disk!
            assert(count_files_in_dir(cfg.data_dir + "/stream_cache") == 0); // Zero leftover rolling blocks!
        };

        run_archive_stream_test(zip_store_path, "game_store.zip", "run_zip_store", 18160);
        run_archive_stream_test(zip_deflate_path, "game_deflate.zip", "run_zip_deflate", 18170);
        run_archive_stream_test(sevenz_path, "game.7z", "run_7z", 18180);

        // Also test multi-PKG solid 7z (e.g. DLC pack with 2 .pkg files!)
        std::string raw_pkg2 = arch_dir + "/dlc_pack_2.pkg";
        {
            std::ofstream ofs(raw_pkg2, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(pkg_bytes.data()), pkg_bytes.size());
        }
        std::string multi_7z = arch_dir + "/dlc_pack.7z";
        int rc4 = std::system(("7z a -bd -bso0 -bsp0 " + multi_7z + " " + raw_pkg + " " + raw_pkg2).c_str());
        assert(rc4 == 0);
        {
            std::ifstream ifs(multi_7z, std::ios::binary);
            std::vector<uint8_t> mbytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            RangeTestHttpServer srv(mbytes);
            int port = srv.start();
            assert(port > 0);

            AppConfig cfg = config::load(test_dir + "/run_multi_7z");
            cfg.stream_install = true;
            cfg.stream_proxy_port = 18190;
            DownloadManager dl(cfg);
            dl.start();
            dl.enqueue("DLC Pack 7z", "http://127.0.0.1:" + std::to_string(port) + "/dlc_pack.7z", "", 0);

            int installed_cnt = 0;
            for (int i = 0; i < 160; ++i) {
                auto snap = dl.tasks_snapshot();
                installed_cnt = 0;
                for (const auto& t : snap) {
                    if (t.state == TaskState::Installed) ++installed_cnt;
                    if (t.state == TaskState::Error) {
                        std::cerr << "Multi-7z task error (" << t.title << "): " << t.error_message << "\n";
                        assert(false);
                    }
                }
                if (installed_cnt == 2) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            dl.stop();
            srv.stop();
            assert(installed_cnt == 2);
            assert(count_files_in_dir(cfg.download_dir) == 0);
            assert(count_files_in_dir(cfg.data_dir + "/stream_cache") == 0);
        }

        std::cout << "[PASS] Rolling-Window Live Archive Stream-Install (.zip Store, .zip Deflate, .7z & Multi-PKG 7z — 0 leftover cache files!)\n";
    }

    // 10. Test RollingStreamBuffer (ezRemote SplitFile pattern): 28 MB multi-block pruning, block-0 pinning, & percent-encoded URL detection
    {
        assert(archive_stream::detect_by_url("https://host/My%20Game%5BUSA%5D.7z?token=abc") == archive_stream::ArchiveType::SevenZip);
        assert(archive_stream::detect_by_url("https://host/Pack%2Erar#entry=foo.pkg") == archive_stream::ArchiveType::Rar);
        assert(archive_stream::detect_by_url("https://host/Game%20Update.ZIP/") == archive_stream::ArchiveType::Zip);

        std::string rdir = test_dir + "/rolling_unit";
        config::ensure_dir(rdir);
        constexpr uint64_t kTotal = 28ULL * 1024 * 1024; // 7 x 4 MB blocks -> triggers pruning of blocks 1..2!
        {
            archive_stream::RollingStreamBuffer rbuf(rdir, "unit_sess");
            std::thread writer([&]() {
                std::vector<uint8_t> chunk(256 * 1024);
                uint64_t written = 0;
                while (written < kTotal) {
                    for (size_t i = 0; i < chunk.size(); ++i) {
                        chunk[i] = static_cast<uint8_t>(((written + i) * 13 + 7) & 0xFF);
                    }
                    assert(rbuf.write(chunk.data(), chunk.size()));
                    written += chunk.size();
                }
                rbuf.finish_eof();
            });

            // 1. Simulate BGFT ahead-seek (e.g. param.sfo at 6 MB) before linear read
            std::vector<uint8_t> probe(4096);
            ssize_t pr = rbuf.read_at(6ULL * 1024 * 1024, probe.data(), probe.size());
            assert(pr == 4096);
            assert(probe[0] == static_cast<uint8_t>(((6ULL * 1024 * 1024) * 13 + 7) & 0xFF));

            // 2. Linear read from 0..28 MB
            std::vector<uint8_t> rchunk(65536);
            uint64_t off = 0;
            while (off < kTotal) {
                ssize_t n = rbuf.read_at(off, rchunk.data(), rchunk.size());
                assert(n > 0);
                assert(rchunk[0] == static_cast<uint8_t>((off * 13 + 7) & 0xFF));
                off += static_cast<uint64_t>(n);
            }
            assert(off == kTotal);
            assert(rbuf.read_at(kTotal, rchunk.data(), 64) == 0); // Clean EOF

            // 3. Verify block 0 is STILL pinned and readable after 28 MB!
            ssize_t h0 = rbuf.read_at(0, probe.data(), 256);
            assert(h0 == 256);
            assert(probe[0] == 7);

            // 4. Verify old blocks were pruned (total blocks on disk < 7!)
            int on_disk = count_files_in_dir(rdir);
            assert(on_disk > 0 && on_disk < 7);

            writer.join();
        }
        // 5. After destruction, 0 block files left on disk!
        assert(count_files_in_dir(rdir) == 0);
        std::cout << "[PASS] RollingStreamBuffer multi-block pruning, block-0 pinning & URL percent-decode\n";
    }

    // 11. Test RAM Read-Ahead Single-Upstream-Connection + HTTP/1.1 Keep-Alive + 0-ms Header Cache
    {
        auto big_pkg = make_synthetic_pkg(2 * 1024 * 1024); // 2 MB synthetic PKG
        RangeTestHttpServer srv(big_pkg);
        int up_port = srv.start();
        std::string up_url = "http://127.0.0.1:" + std::to_string(up_port) + "/big_fc.pkg";

        StreamProxy proxy;
        assert(proxy.start(18210));
        std::vector<uint8_t> head4k(big_pkg.begin(), big_pkg.begin() + 4096);
        bool via_proxy = false;
        std::string stream_url = proxy.register_stream(
            "ram_test", up_url, "big_fc.pkg", big_pkg.size(), std::string(64, '0'),
            {}, false, &via_proxy, head4k, false
        );
        assert(via_proxy);

        // Reuse ONE CURL* handle to verify HTTP/1.1 Keep-Alive across 16 chunked Range requests + 2 header probes!
        CURL* c = curl_easy_init();
        assert(c != nullptr);
        long total_connects = 0;

        auto fetch_slice = [&](size_t start, size_t end) -> std::string {
            std::string out;
            char rng[64];
            std::snprintf(rng, sizeof(rng), "%zu-%zu", start, end);
            curl_easy_setopt(c, CURLOPT_URL, stream_url.c_str());
            curl_easy_setopt(c, CURLOPT_RANGE, rng);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_str_cb);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
            CURLcode rc = curl_easy_perform(c);
            long code = 0;
            long nc = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
            curl_easy_getinfo(c, CURLINFO_NUM_CONNECTS, &nc);
            total_connects += nc;
            assert(rc == CURLE_OK && code == 206);
            return out;
        };

        // Probe 1: 0-4095 served in 0 ms from head_cache with ZERO upstream requests!
        std::string p0 = fetch_slice(0, 4095);
        assert(p0.size() == 4096 && std::memcmp(p0.data(), big_pkg.data(), 4096) == 0);
        assert(srv.total_requests() == 0);

        // Fetch entire 2 MB in 16 separate 128 KB Range requests (mimicking PS4 BGFT chunking!)
        constexpr size_t kStep = 128 * 1024;
        for (size_t off = 0; off < big_pkg.size(); off += kStep) {
            size_t end = std::min(big_pkg.size() - 1, off + kStep - 1);
            std::string chunk = fetch_slice(off, end);
            assert(chunk.size() == (end - off + 1));
            assert(std::memcmp(chunk.data(), big_pkg.data() + off, chunk.size()) == 0);
        }

        // Probe 2: Re-read PKG header [0..65535] after full 2 MB transfer -> still pinned in RAM!
        std::string p1 = fetch_slice(0, 65535);
        assert(p1.size() == 65536 && std::memcmp(p1.data(), big_pkg.data(), 65536) == 0);

        // Verify Keep-Alive reused the SAME 1 loopback TCP socket across all 18 requests,
        // AND upstream saw ONLY 1 single continuous HTTP request!
        assert(total_connects == 1);
        assert(srv.total_requests() == 1);

        // Verify live RAM ring telemetry is reported cleanly
        StreamStats st = proxy.stats_for("ram_test");
        assert(st.ring_capacity_bytes > 0);

        // Verify extensionless short HTTPS URLs can use Direct HTTPS BGFT when enabled
        bool https_via_proxy = true;
        std::string direct_https_url = proxy.register_stream(
            "https_extless", "https://example.com/api/file/yKxQIVCDrr", "game.pkg",
            1024ULL * 1024 * 1024, std::string(64, '0'), {}, true, &https_via_proxy, {}, true
        );
        assert(!https_via_proxy);
        assert(direct_https_url == "https://example.com/api/file/yKxQIVCDrr");

        curl_easy_cleanup(c);
        proxy.stop();
        srv.stop();
        std::cout << "[PASS] RAM Read-Ahead + HTTP/1.1 Keep-Alive + Telemetry + Extensionless Direct HTTPS\n";
    }

    // 12. Test Honest Rolling BGFT Speed Meter (No Stale 14 MB/s Freeze on Stall!)
    {
        DownloadTask t;
        t.reset_speed_samples(1000, 0);
        // 14 MB burst in 1 second -> ~14 MB/s
        t.record_speed_sample(2000, 14ULL * 1024 * 1024);
        assert(t.speed_bps > 13.0 * 1024 * 1024 && t.speed_bps < 15.0 * 1024 * 1024);

        // Stalls for 3 more seconds (0 new bytes) -> true 4s average drops to ~3.5 MB/s!
        t.record_speed_sample(3000, 14ULL * 1024 * 1024);
        t.record_speed_sample(4000, 14ULL * 1024 * 1024);
        t.record_speed_sample(5000, 14ULL * 1024 * 1024);
        assert(t.speed_bps > 3.0 * 1024 * 1024 && t.speed_bps < 4.0 * 1024 * 1024);

        // Stalls past 4.5s window -> drops honestly to 0 B/s!
        t.record_speed_sample(7000, 14ULL * 1024 * 1024);
        t.record_speed_sample(9000, 14ULL * 1024 * 1024);
        assert(t.speed_bps == 0.0);
        std::cout << "[PASS] Honest 4.5s rolling BGFT speed meter (no stale burst speed freeze!)\n";
    }

    pkg_installer::shutdown();
    curl_global_cleanup();
    std::cout << "\nALL CORE TESTS PASSED!\n";
    return 0;
}
