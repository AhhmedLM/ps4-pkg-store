#include "web_bridge.hpp"
#include "pkg_installer.hpp"
#include "../third_party/json.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <netinet/in.h>
#include <sstream>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

using json = nlohmann::json;

namespace {

void send_http_response(int fd, int status_code, const char* status_text, const char* content_type, const std::string& body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << status_code << " " << status_text << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Connection: close\r\n"
        << "Cache-Control: no-store\r\n\r\n"
        << body;
    std::string resp = oss.str();
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    size_t sent = 0;
    while (sent < resp.size()) {
        ssize_t n = send(fd, resp.data() + sent, resp.size() - sent, flags);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

bool read_http_request(int fd, std::string& method, std::string& path, std::string& body) {
    std::string raw;
    char buf[4096];
    size_t header_end = std::string::npos;
    size_t content_length = 0;

    struct timeval tv{};
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (raw.size() < 65536) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<size_t>(n));
        if (header_end == std::string::npos) {
            header_end = raw.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                std::string hdrs = raw.substr(0, header_end);
                std::istringstream iss(hdrs);
                std::string line;
                while (std::getline(iss, line)) {
                    if (line.rfind("Content-Length:", 0) == 0 || line.rfind("content-length:", 0) == 0) {
                        try {
                            content_length = std::stoul(line.substr(15));
                        } catch (...) {}
                    }
                }
                if (raw.size() >= header_end + 4 + content_length) break;
            }
        } else {
            if (raw.size() >= header_end + 4 + content_length) break;
        }
    }

    if (header_end == std::string::npos) return false;

    std::istringstream first_line(raw.substr(0, raw.find("\r\n")));
    first_line >> method >> path;
    if (method.empty() || path.empty()) return false;

    if (raw.size() > header_end + 4) {
        body = raw.substr(header_end + 4, content_length);
    }
    return true;
}

} // namespace

WebBridgeServer::WebBridgeServer(AppConfig& cfg, DownloadManager& dl, CatalogManager& catalog, LanShareManager& lan)
    : cfg_(cfg), dl_(dl), catalog_(catalog), lan_(lan) {}

WebBridgeServer::~WebBridgeServer() {
    stop();
}

bool WebBridgeServer::start(int port) {
    if (running_.load()) return true;
    port_ = port;

    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;

    int opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port_));

    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    if (listen(listen_fd_, 8) < 0) {
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    running_.store(true);
    server_thread_.start([this]() { accept_loop(); }, "pkgstore-web");
    return true;
}

void WebBridgeServer::stop() {
    if (!running_.exchange(false)) return;
    if (listen_fd_ >= 0) {
        shutdown(listen_fd_, SHUT_RDWR);
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (server_thread_.joinable()) {
        server_thread_.join();
    }
}

std::string WebBridgeServer::url() const {
    return "http://" + pkg_installer::get_local_ip() + ":" + std::to_string(port_);
}

void WebBridgeServer::accept_loop() {
    while (running_.load()) {
        if (listen_fd_ < 0 || listen_fd_ >= FD_SETSIZE) break;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd_, &rfds);

        struct timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 300000;
        int ready = select(listen_fd_ + 1, &rfds, nullptr, nullptr, &tv);
        if (ready <= 0) continue;

        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd_, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
        if (client_fd >= 0) {
#ifdef SO_NOSIGPIPE
            int one = 1;
            setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            handle_client(client_fd);
            close(client_fd);
        }
    }
}

void WebBridgeServer::handle_client(int client_fd) {
    std::string method, path, body;
    if (!read_http_request(client_fd, method, path, body)) return;
    requests_served_.fetch_add(1);

    if (method == "OPTIONS") {
        send_http_response(client_fd, 204, "No Content", "text/plain", "");
        return;
    }

    if (method == "GET" && (path == "/" || path == "/index.html")) {
        send_http_response(client_fd, 200, "OK", "text/html; charset=utf-8", build_dashboard_html());
        return;
    }

    if (method == "GET" && path == "/api/status") {
        send_http_response(client_fd, 200, "OK", "application/json; charset=utf-8", build_status_json());
        return;
    }

    if (method == "GET" && path == "/api/lan-library") {
        lan_.scan_local_pkgs();
        send_http_response(client_fd, 200, "OK", "application/json; charset=utf-8", build_lan_library_json());
        return;
    }

    if (method == "GET" && path == "/api/peers") {
        send_http_response(client_fd, 200, "OK", "application/json; charset=utf-8", build_peers_json());
        return;
    }

    if (method == "POST" && path == "/api/peers") {
        try {
            json req = json::parse(body);
            std::string action = req.value("action", "add");
            if (action == "scan") {
                lan_.send_discovery_probe();
                send_http_response(client_fd, 200, "OK", "application/json", R"({"ok":true})");
                return;
            }
            if (action == "remove") {
                lan_.remove_peer(req.value("ip", ""));
                send_http_response(client_fd, 200, "OK", "application/json", R"({"ok":true})");
                return;
            }
            std::string ip = req.value("ip", "");
            int port = req.value("port", 8080);
            std::string err;
            if (lan_.add_manual_peer(ip, port, &err)) {
                send_http_response(client_fd, 200, "OK", "application/json", R"({"ok":true})");
            } else {
                json r = {{"ok", false}, {"error", err.empty() ? "Unreachable PS4" : err}};
                send_http_response(client_fd, 400, "Bad Request", "application/json", r.dump());
            }
        } catch (...) {
            send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false,"error":"Malformed JSON"})");
        }
        return;
    }

    if (method == "POST" && path == "/api/push-to-peers") {
        try {
            json req = json::parse(body);
            std::string url = req.value("url", "");
            std::string title = req.value("title", "");
            std::string title_id = req.value("title_id", "");
            std::string target_ip = req.value("target_ip", "all");
            uint64_t size_bytes = req.value("size_bytes", 0ULL);
            bool include_self = req.value("include_self", false);

            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
                send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false,"error":"Invalid PKG URL"})");
                return;
            }
            std::map<std::string, std::string> headers;
            if (req.contains("headers") && req["headers"].is_object()) {
                for (auto& [k, v] : req["headers"].items()) {
                    if (v.is_string() && !v.get<std::string>().empty()) headers[k] = v.get<std::string>();
                }
            }

            if (include_self) {
                dl_.enqueue(title, url, title_id, size_bytes, headers);
            }

            int pushed = 0;
            int total = 0;
            if (target_ip == "all" || target_ip.empty()) {
                pushed = lan_.push_to_all_peers(title, url, title_id, size_bytes, headers, &total);
            } else {
                int tport = req.value("target_port", 8080);
                total = 1;
                if (lan_.push_to_peer(target_ip, tport, title, url, title_id, size_bytes, headers)) {
                    pushed = 1;
                }
            }
            json resp = {{"ok", true}, {"pushed", pushed}, {"total_peers", total}, {"include_self", include_self}};
            send_http_response(client_fd, 200, "OK", "application/json", resp.dump());
        } catch (...) {
            send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false,"error":"Malformed JSON"})");
        }
        return;
    }

    if (method == "POST" && path == "/api/enqueue") {
        try {
            json req = json::parse(body);
            std::string url = req.value("url", "");
            std::string title = req.value("title", "");
            std::string title_id = req.value("title_id", "");
            uint64_t size_bytes = req.value("size_bytes", 0ULL);
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
                send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false,"error":"Invalid HTTP/HTTPS PKG URL"})");
                return;
            }
            if (title.empty()) {
                auto slash = url.find_last_of('/');
                title = (slash != std::string::npos && slash + 1 < url.size()) ? url.substr(slash + 1) : "Direct PS4 PKG";
                auto q = title.find('?');
                if (q != std::string::npos) title = title.substr(0, q);
            }
            std::map<std::string, std::string> headers;
            if (req.contains("headers") && req["headers"].is_object()) {
                for (auto& [k, v] : req["headers"].items()) {
                    if (v.is_string() && !v.get<std::string>().empty()) {
                        headers[k] = v.get<std::string>();
                    }
                }
            }
            std::string id = dl_.enqueue(title, url, title_id, size_bytes, headers);
            json resp = { {"ok", true}, {"id", id}, {"title", title} };
            send_http_response(client_fd, 200, "OK", "application/json", resp.dump());
        } catch (...) {
            send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false,"error":"Malformed JSON"})");
        }
        return;
    }

    if (method == "POST" && path == "/api/task") {
        try {
            json req = json::parse(body);
            std::string id = req.value("id", "");
            std::string action = req.value("action", "");
            if (action == "pause")        dl_.pause_task(id);
            else if (action == "resume")  dl_.resume_task(id);
            else if (action == "install") dl_.install_task(id);
            else if (action == "delete")  dl_.remove_task(id, true);
            else {
                send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false,"error":"Unknown action"})");
                return;
            }
            send_http_response(client_fd, 200, "OK", "application/json", R"({"ok":true})");
        } catch (...) {
            send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false})");
        }
        return;
    }

    if (method == "POST" && path == "/api/sources") {
        try {
            json req = json::parse(body);
            std::string name = req.value("name", "");
            std::string url = req.value("url", "");
            if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
                send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false,"error":"Invalid catalog URL"})");
                return;
            }
            if (name.empty()) name = "Custom Catalog";
            StoreSource src;
            {
                std::lock_guard<std::mutex> lk(config::mutex());
                src.id = "custom_" + std::to_string(cfg_.sources.size() + 1);
                src.name = name;
                src.url = url;
                cfg_.sources.push_back(src);
                cfg_.active_source_index = static_cast<int>(cfg_.sources.size()) - 1;
                config::save(cfg_);
            }
            catalog_.fetch_async(src.url, src.name);
            send_http_response(client_fd, 200, "OK", "application/json", R"({"ok":true})");
        } catch (...) {
            send_http_response(client_fd, 400, "Bad Request", "application/json", R"({"ok":false})");
        }
        return;
    }

    send_http_response(client_fd, 404, "Not Found", "application/json", R"({"ok":false,"error":"Not found"})");
}

std::string WebBridgeServer::build_status_json() const {
    std::string dl_dir;
    bool stream_inst = true;
    json sources_arr = json::array();
    {
        std::lock_guard<std::mutex> lk(config::mutex());
        dl_dir = cfg_.download_dir;
        stream_inst = cfg_.stream_install;
        for (const auto& s : cfg_.sources) {
            sources_arr.push_back({{"id", s.id}, {"name", s.name}, {"url", s.url}});
        }
    }

    uint64_t free_b = 0, total_b = 0;
    config::get_disk_space(dl_dir, free_b, total_b);

    json tasks_arr = json::array();
    for (const auto& t : dl_.tasks_snapshot()) {
        tasks_arr.push_back({
            {"id", t.id},
            {"title", t.title},
            {"title_id", t.title_id},
            {"state", task_state_to_string(t.state)},
            {"stream_mode", t.stream_mode},
            {"via_proxy", t.via_proxy},
            {"downloaded_bytes", t.downloaded_bytes},
            {"total_bytes", t.total_bytes},
            {"speed_bps", t.speed_bps},
            {"progress", t.progress_ratio()},
            {"install_percent", t.install_percent},
            {"error", t.error_message}
        });
    }

    json out = {
        {"ok", true},
        {"ip", pkg_installer::get_local_ip()},
        {"port", port_},
        {"stream_install", stream_inst},
        {"stream_proxy_port", dl_.stream_proxy_port()},
        {"free_space", config::format_bytes(free_b)},
        {"total_space", config::format_bytes(total_b)},
        {"active_source", cfg_.active_source_name()},
        {"sources", sources_arr},
        {"tasks", tasks_arr}
    };
    return out.dump();
}

std::string WebBridgeServer::build_lan_library_json() const {
    json arr = json::array();
    for (const auto& item : lan_.local_library_snapshot()) {
        arr.push_back({
            {"id", item.id},
            {"title", item.title},
            {"title_id", item.title_id},
            {"content_id", item.content_id},
            {"pkg_type", item.pkg_type},
            {"pkg_url", item.pkg_url},
            {"size_bytes", item.size_bytes},
            {"is_local_file", item.is_local_file}
        });
    }
    json out = {
        {"ok", true},
        {"ip", pkg_installer::get_local_ip()},
        {"port", port_},
        {"stream_port", dl_.stream_proxy_port()},
        {"items", arr}
    };
    return out.dump();
}

std::string WebBridgeServer::build_peers_json() const {
    json arr = json::array();
    for (const auto& p : lan_.peers_snapshot()) {
        arr.push_back({
            {"ip", p.ip},
            {"port", p.port},
            {"stream_port", p.stream_port},
            {"name", p.name},
            {"shared_count", p.shared_count},
            {"active_tasks", p.active_tasks},
            {"free_space", p.free_space},
            {"manual", p.manual}
        });
    }
    json out = {{"ok", true}, {"peers", arr}};
    return out.dump();
}

std::string WebBridgeServer::build_dashboard_html() const {
    return R"HTML(<!DOCTYPE html>
<html lang="ar" dir="rtl">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PS4 PKG Store — جسر الجوال والشبكة</title>
<style>
  :root{--bg:#080A0C;--card:#10171A;--elev:#161D20;--accent:#2ECC71;--danger:#FF5A5F;--text:#ECF7F0;--muted:#8FA3AD;--border:#223036;}
  *{box-sizing:border-box;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Tahoma,sans-serif;}
  body{margin:0;background:radial-gradient(circle at 20% 0%,rgba(46,204,113,.12),transparent 42%),var(--bg);color:var(--text);padding:18px;min-height:100vh;}
  .wrap{max-width:720px;margin:0 auto;display:flex;flex-direction:column;gap:16px;}
  .card{background:var(--card);border:1px solid var(--border);border-radius:16px;padding:18px;box-shadow:0 12px 30px rgba(0,0,0,.35);}
  h1{margin:0 0 6px;font-size:21px;display:flex;align-items:center;justify-content:space-between;gap:8px;}
  .badge{background:rgba(46,204,113,.15);color:var(--accent);border:1px solid rgba(46,204,113,.35);padding:4px 10px;border-radius:999px;font-size:12px;white-space:nowrap;}
  .muted{color:var(--muted);font-size:13px;margin:0 0 12px;line-height:1.6;}
  label{display:block;font-size:13px;color:var(--muted);margin:10px 0 5px;}
  input{width:100%;padding:12px 14px;border-radius:12px;border:1px solid var(--border);background:var(--elev);color:var(--text);font-size:14px;outline:none;}
  input:focus{border-color:var(--accent);}
  .chk{display:flex;align-items:center;gap:8px;margin-top:12px;font-size:13px;color:var(--text);cursor:pointer;}
  .chk input{width:18px;height:18px;accent-color:var(--accent);}
  .row{display:flex;gap:10px;margin-top:14px;flex-wrap:wrap;}
  button{cursor:pointer;border:0;border-radius:12px;padding:11px 15px;font-weight:700;font-size:14px;}
  .btn-primary{background:var(--accent);color:#08100C;flex:1;}
  .btn-sec{background:var(--elev);color:var(--text);border:1px solid var(--border);}
  .btn-danger{background:rgba(255,90,95,.16);color:var(--danger);border:1px solid rgba(255,90,95,.35);}
  .task{background:var(--elev);border:1px solid var(--border);border-radius:12px;padding:12px;margin-top:10px;}
  .bar{height:8px;background:#091012;border-radius:999px;overflow:hidden;margin:8px 0;}
  .bar>div{height:100%;background:linear-gradient(90deg,#24a85c,#2ECC71);transition:width .3s;}
  .meta{display:flex;justify-content:space-between;font-size:12px;color:var(--muted);}
  .notice{font-size:12px;color:var(--muted);text-align:center;opacity:.85;padding:6px;}
  #msg{display:none;padding:10px 14px;border-radius:10px;background:rgba(46,204,113,.15);border:1px solid var(--accent);color:var(--accent);font-size:13px;margin-bottom:10px;}
</style>
</head>
<body>
<div class="wrap">
  <div class="card">
    <h1>PS4 PKG Store <span class="badge" id="disk">PS4 متصل</span></h1>
    <p class="muted">أرسل رابط ملف <b>.pkg</b> أو ملف مضغوط (<b>.zip / .rar / .7z</b>) ليبدأ <b>فك الضغط والتحميل والتثبيت المباشر في نفس الوقت</b> عبر BGFT (1x)، أو أرسله لجميع أجهزة PS4 على الشبكة دفعة واحدة!</p>
    <div id="msg"></div>
    <label>اسم اللعبة / التطبيق (اختياري)</label>
    <input id="title" placeholder="مثال: Apollo Save Tool">
    <label>الرابط المباشر (.pkg / .zip / .rar / .7z)</label>
    <input id="url" dir="ltr" placeholder="https://example.com/game.pkg or game.zip / .rar / .7z">
    <label class="chk"><input type="checkbox" id="allPeers"> إرسال لجميع أجهزة PS4 المكتشفة على الشبكة أيضاً (Multi-PS4)</label>
    <details style="margin-top:10px;">
      <summary style="cursor:pointer;color:var(--muted);font-size:13px;">ترويسات إضافية اختيارية (Cookie / Referer)</summary>
      <label>Cookie</label><input id="cookie" dir="ltr" placeholder="session=...">
      <label>Referer</label><input id="referer" dir="ltr" placeholder="https://...">
    </details>
    <div class="row"><button class="btn-primary" onclick="sendPkg()">إرسال وبدء التثبيت المباشر</button></div>
  </div>

  <div class="card">
    <h1 style="font-size:18px;">أجهزة PS4 على الشبكة (نقل ومشاركة) <span class="badge" id="peerCount">0 جهاز</span></h1>
    <p class="muted">الأجهزة التي تشغّل PS4 PKG Store على نفس الراوتر تظهر تلقائياً هنا. يمكنك أيضاً إضافة IP جهاز آخر يدوياً.</p>
    <div class="row" style="margin-top:0;">
      <input id="peerIp" dir="ltr" placeholder="192.168.1.50" style="flex:1;">
      <button class="btn-sec" onclick="addPeer()">إضافة IP</button>
      <button class="btn-sec" onclick="scanPeers()">بحث</button>
    </div>
    <div id="peers" style="margin-top:10px;"><p class="muted">لا توجد أجهزة أخرى مكتشفة بعد.</p></div>
  </div>

  <div class="card">
    <h1 style="font-size:18px;">الألعاب والحزم المتوفرة على هذا الـ PS4 <span class="badge" id="libCount">0</span></h1>
    <p class="muted">انقل أي لعبة أو ملف PKG من هذا الـ PS4 إلى أجهزة الـ PS4 الأخرى عبر الشبكة المحلية بدون فلاشة USB!</p>
    <div id="lanLib"><p class="muted">جاري الفحص...</p></div>
  </div>

  <div class="card">
    <h1 style="font-size:18px;">إضافة مصدر متجر مخصص (JSON Catalog)</h1>
    <label>اسم المصدر</label><input id="srcName" placeholder="متجري الخاص">
    <label>رابط ملف JSON</label><input id="srcUrl" dir="ltr" placeholder="https://.../catalog.json">
    <div class="row"><button class="btn-sec" style="flex:1" onclick="addSource()">حفظ وتحديث المعرض</button></div>
  </div>

  <div class="card">
    <h1 style="font-size:18px;">قائمة التثبيت المباشر على هذا الـ PS4</h1>
    <div id="tasks"><p class="muted">لا توجد مهام حالياً.</p></div>
  </div>

  <div class="notice">إخلاء مسؤولية: هذا التطبيق أداة إدارة وتثبيت ملفات PKG فقط، وغير مسؤول عن الروابط أو المصادر الخارجية.</div>
</div>
<script>
function toast(t){const m=document.getElementById('msg');m.textContent=t;m.style.display='block';setTimeout(()=>m.style.display='none',4500);}
async function sendPkg(){
  const url=document.getElementById('url').value.trim();
  const title=document.getElementById('title').value.trim();
  const allPeers=document.getElementById('allPeers').checked;
  const headers={};
  const ck=document.getElementById('cookie').value.trim();
  const rf=document.getElementById('referer').value.trim();
  if(ck) headers['Cookie']=ck;
  if(rf) headers['Referer']=rf;
  if(!url){toast('أدخل رابط PKG صحيح أولاً');return;}
  if(allPeers){
    const r=await fetch('/api/push-to-peers',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({url,title,headers,target_ip:'all',include_self:true})});
    const j=await r.json();
    if(j.ok){toast(`تم الإرسال لهذا الجهاز + ${j.pushed} من أصل ${j.total_peers} أجهزة على الشبكة!`);document.getElementById('url').value='';document.getElementById('title').value='';refresh();}
    else toast(j.error||'فشل الإرسال');
  }else{
    const r=await fetch('/api/enqueue',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({url,title,headers})});
    const j=await r.json();
    if(j.ok){toast('تم الإرسال للـ PS4 وبدأ التثبيت المباشر!');document.getElementById('url').value='';document.getElementById('title').value='';refresh();}
    else toast(j.error||'فشل الإرسال');
  }
}
async function addPeer(){
  const ip=document.getElementById('peerIp').value.trim();
  if(!ip){toast('أدخل عنوان IP الخاص بالـ PS4 الآخر');return;}
  const r=await fetch('/api/peers',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'add',ip,port:8080})});
  const j=await r.json();
  if(j.ok){toast('تمت إضافة الجهاز بنجاح!');document.getElementById('peerIp').value='';refreshLan();}
  else toast(j.error||'تعذر الاتصال بالجهاز');
}
async function scanPeers(){
  await fetch('/api/peers',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'scan'})});
  toast('تم إرسال بحث على الشبكة...');
  setTimeout(refreshLan,800);
}
async function pushItemToAll(url,title,title_id,size_bytes){
  const r=await fetch('/api/push-to-peers',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({url,title,title_id,size_bytes,target_ip:'all',include_self:false})});
  const j=await r.json();
  if(j.ok) toast(`تم إرسال "${title}" إلى ${j.pushed} / ${j.total_peers} أجهزة PS4!`);
  else toast(j.error||'فشل الإرسال');
}
async function addSource(){
  const name=document.getElementById('srcName').value.trim();
  const url=document.getElementById('srcUrl').value.trim();
  if(!url){toast('أدخل رابط JSON صحيح');return;}
  const r=await fetch('/api/sources',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name,url})});
  const j=await r.json();
  if(j.ok){toast('تمت إضافة المصدر وتحديث المعرض!');document.getElementById('srcUrl').value='';refresh();}
  else toast(j.error||'فشل إضافة المصدر');
}
async function taskAct(id,action){
  await fetch('/api/task',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({id,action})});
  refresh();
}
function fmt(b){if(!b)return '0 B';const u=['B','KB','MB','GB'];let i=0;while(b>=1024&&i<3){b/=1024;i++;}return b.toFixed(i?1:0)+' '+u[i];}
function stLabel(t){
  if(t.state==='downloading') return t.stream_mode ? 'تثبيت مباشر (1x)' : 'تحميل';
  if(t.state==='queued') return 'في الانتظار';
  if(t.state==='paused') return 'متوقف';
  if(t.state==='installed') return 'تم التثبيت';
  if(t.state==='installing') return 'تثبيت';
  if(t.state==='error') return 'خطأ';
  return t.state;
}
async function refresh(){
  try{
    const r=await fetch('/api/status');const j=await r.json();
    document.getElementById('disk').textContent='المتاح: '+j.free_space;
    const box=document.getElementById('tasks');
    if(!j.tasks||!j.tasks.length){box.innerHTML='<p class="muted">لا توجد مهام حالياً.</p>';return;}
    box.innerHTML=j.tasks.map(t=>{
      const pct=Math.round((t.progress||0)*100);
      const spd=t.speed_bps>0?(fmt(t.speed_bps)+'/s'):'';
      return `<div class="task">
        <div style="display:flex;justify-content:space-between;align-items:center;">
          <b>${t.title}</b><span class="badge">${stLabel(t)} ${pct}%</span>
        </div>
        <div class="bar"><div style="width:${pct}%"></div></div>
        <div class="meta"><span>${fmt(t.downloaded_bytes)} / ${t.total_bytes?fmt(t.total_bytes):'...'}</span><span>${spd} ${t.error||''}</span></div>
        <div class="row" style="margin-top:8px;">
          ${t.state==='downloading'||t.state==='queued'?`<button class="btn-sec" onclick="taskAct('${t.id}','pause')">إيقاف</button>`:''}
          ${t.state==='paused'||t.state==='error'?`<button class="btn-primary" onclick="taskAct('${t.id}','resume')">استئناف</button>`:''}
          ${t.state==='downloaded'?`<button class="btn-primary" onclick="taskAct('${t.id}','install')">تثبيت على PS4</button>`:''}
          <button class="btn-danger" onclick="taskAct('${t.id}','delete')">حذف</button>
        </div>
      </div>`;
    }).join('');
  }catch(e){}
}
async function refreshLan(){
  try{
    const [pr,lr]=await Promise.all([fetch('/api/peers'),fetch('/api/lan-library')]);
    const pj=await pr.json(), lj=await lr.json();
    const peers=pj.peers||[];
    document.getElementById('peerCount').textContent=peers.length+' جهاز';
    document.getElementById('peers').innerHTML=peers.length
      ? peers.map(p=>`<div class="task"><div style="display:flex;justify-content:space-between;"><b>${p.name}</b><span class="badge">${p.shared_count} حزمة • ${p.free_space||''}</span></div><div class="meta" style="margin-top:6px;"><span>http://${p.ip}:${p.port}</span><span>${p.manual?'يدوي':'تلقائي'}</span></div></div>`).join('')
      : '<p class="muted">لا توجد أجهزة أخرى مكتشفة بعد. افتح التطبيق على الجهاز الثاني أو أضف الـ IP يدوياً.</p>';

    const items=lj.items||[];
    document.getElementById('libCount').textContent=items.length;
    document.getElementById('lanLib').innerHTML=items.length
      ? items.map(it=>`<div class="task"><div style="display:flex;justify-content:space-between;align-items:center;gap:8px;"><div><b>${it.title}</b><div class="meta"><span>${it.title_id||''} • ${it.pkg_type} • ${fmt(it.size_bytes)}</span></div></div><button class="btn-primary" style="flex:0 0 auto;" onclick='pushItemToAll(${JSON.stringify(it.pkg_url)},${JSON.stringify(it.title)},${JSON.stringify(it.title_id)},${it.size_bytes||0})'>نقل لكل الأجهزة</button></div></div>`).join('')
      : '<p class="muted">لا توجد ملفات PKG محلية أو مهام مشاركة حالياً على هذا الجهاز.</p>';
  }catch(e){}
}
refresh();refreshLan();setInterval(refresh,2000);setInterval(refreshLan,5000);
</script>
</body>
</html>)HTML";
}
