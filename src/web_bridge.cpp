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
    size_t sent = 0;
    while (sent < resp.size()) {
        ssize_t n = send(fd, resp.data() + sent, resp.size() - sent, 0);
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

WebBridgeServer::WebBridgeServer(AppConfig& cfg, DownloadManager& dl, CatalogManager& catalog)
    : cfg_(cfg), dl_(dl), catalog_(catalog) {}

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
    server_thread_ = std::thread(&WebBridgeServer::accept_loop, this);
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
        fd_set rfds;
        FD_ZERO(&rfds);
        if (listen_fd_ < 0) break;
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

    if (method == "POST" && path == "/api/enqueue") {
        try {
            json req = json::parse(body);
            std::string url = req.value("url", "");
            std::string title = req.value("title", "");
            std::string title_id = req.value("title_id", "");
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
            std::string id = dl_.enqueue(title, url, title_id, 0, headers);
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
            src.id = "custom_" + std::to_string(cfg_.sources.size() + 1);
            src.name = name;
            src.url = url;
            cfg_.sources.push_back(src);
            cfg_.active_source_index = static_cast<int>(cfg_.sources.size()) - 1;
            config::save(cfg_);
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
    uint64_t free_b = 0, total_b = 0;
    config::get_disk_space(cfg_.download_dir, free_b, total_b);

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

    json sources_arr = json::array();
    for (const auto& s : cfg_.sources) {
        sources_arr.push_back({{"id", s.id}, {"name", s.name}, {"url", s.url}});
    }

    json out = {
        {"ok", true},
        {"ip", pkg_installer::get_local_ip()},
        {"port", port_},
        {"stream_install", cfg_.stream_install},
        {"stream_proxy_port", dl_.stream_proxy_port()},
        {"free_space", config::format_bytes(free_b)},
        {"total_space", config::format_bytes(total_b)},
        {"active_source", cfg_.active_source_name()},
        {"sources", sources_arr},
        {"tasks", tasks_arr}
    };
    return out.dump();
}

std::string WebBridgeServer::build_dashboard_html() const {
    return R"HTML(<!DOCTYPE html>
<html lang="ar" dir="rtl">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PS4 PKG Store — جسر الجوال</title>
<style>
  :root{--bg:#080A0C;--card:#10171A;--elev:#161D20;--accent:#2ECC71;--danger:#FF5A5F;--text:#ECF7F0;--muted:#8FA3AD;--border:#223036;}
  *{box-sizing:border-box;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Tahoma,sans-serif;}
  body{margin:0;background:radial-gradient(circle at 20% 0%,rgba(46,204,113,.12),transparent 42%),var(--bg);color:var(--text);padding:18px;min-height:100vh;}
  .wrap{max-width:720px;margin:0 auto;display:flex;flex-direction:column;gap:16px;}
  .card{background:var(--card);border:1px solid var(--border);border-radius:16px;padding:18px;box-shadow:0 12px 30px rgba(0,0,0,.35);}
  h1{margin:0 0 6px;font-size:22px;display:flex;align-items:center;justify-content:space-between;}
  .badge{background:rgba(46,204,113,.15);color:var(--accent);border:1px solid rgba(46,204,113,.35);padding:4px 10px;border-radius:999px;font-size:12px;}
  .muted{color:var(--muted);font-size:13px;margin:0 0 12px;line-height:1.6;}
  label{display:block;font-size:13px;color:var(--muted);margin:10px 0 5px;}
  input{width:100%;padding:12px 14px;border-radius:12px;border:1px solid var(--border);background:var(--elev);color:var(--text);font-size:14px;outline:none;}
  input:focus{border-color:var(--accent);}
  .row{display:flex;gap:10px;margin-top:14px;}
  button{cursor:pointer;border:0;border-radius:12px;padding:12px 16px;font-weight:700;font-size:14px;}
  .btn-primary{background:var(--accent);color:#08100C;flex:1;}
  .btn-sec{background:var(--elev);color:var(--text);border:1px solid var(--border);}
  .btn-danger{background:rgba(255,90,95,.16);color:var(--danger);border:1px solid rgba(255,90,95,.35);}
  .task{background:var(--elev);border:1px solid var(--border);border-radius:12px;padding:12px;margin-top:10px;}
  .bar{height:8px;background:#091012;border-radius:999px;overflow:hidden;margin:8px 0;}
  .bar>div{height:100%;background:linear-gradient(90deg,#24a85c,#2ECC71);transition:width .3s;}
  .meta{display:flex;justify-content:space-between;font-size:12px;color:var(--muted);}
  .notice{font-size:12px;color:var(--muted);text-align:center;opacity:.85;padding:6px;}
  #msg{display:none;padding:10px 14px;border-radius:10px;background:rgba(46,204,113,.15);border:1px solid var(--accent);color:var(--accent);font-size:13px;}
</style>
</head>
<body>
<div class="wrap">
  <div class="card">
    <h1>PS4 PKG Store <span class="badge" id="disk">PS4 متصل</span></h1>
    <p class="muted">أرسل رابط ملف <b>.pkg</b> مباشر إلى جهاز PS4 ليبدأ <b>التحميل والتثبيت المباشر في نفس الوقت</b> عبر نظام BGFT (أسرع وبدون الحاجة لضعف المساحة التخزينية).</p>
    <div id="msg"></div>
    <label>اسم اللعبة / التطبيق (اختياري)</label>
    <input id="title" placeholder="مثال: Apollo Save Tool">
    <label>رابط الـ PKG المباشر (HTTP / HTTPS)</label>
    <input id="url" dir="ltr" placeholder="https://example.com/game.pkg">
    <details style="margin-top:10px;">
      <summary style="cursor:pointer;color:var(--muted);font-size:13px;">ترويسات إضافية اختيارية (Cookie / Referer)</summary>
      <label>Cookie</label><input id="cookie" dir="ltr" placeholder="session=...">
      <label>Referer</label><input id="referer" dir="ltr" placeholder="https://...">
    </details>
    <div class="row"><button class="btn-primary" onclick="sendPkg()">إرسال للـ PS4 وبدء التثبيت المباشر</button></div>
  </div>

  <div class="card">
    <h1 style="font-size:18px;">إضافة مصدر متجر مخصص (JSON Catalog)</h1>
    <p class="muted">أضف رابط ملف JSON يحتوي على قائمة حزم PKG (على GitHub أو سيرفرك المحلي) ليظهر مباشرة في معرض الـ PS4.</p>
    <label>اسم المصدر</label><input id="srcName" placeholder="متجري الخاص">
    <label>رابط ملف JSON</label><input id="srcUrl" dir="ltr" placeholder="https://.../catalog.json">
    <div class="row"><button class="btn-sec" style="flex:1" onclick="addSource()">حفظ وتحديث المعرض</button></div>
  </div>

  <div class="card">
    <h1 style="font-size:18px;">قائمة التثبيت المباشر على PS4</h1>
    <div id="tasks"><p class="muted">لا توجد مهام حالياً.</p></div>
  </div>

  <div class="notice">إخلاء مسؤولية: هذا التطبيق أداة إدارة وتثبيت ملفات PKG فقط، وغير مسؤول عن الروابط أو المصادر الخارجية.</div>
</div>
<script>
function toast(t){const m=document.getElementById('msg');m.textContent=t;m.style.display='block';setTimeout(()=>m.style.display='none',4000);}
async function sendPkg(){
  const url=document.getElementById('url').value.trim();
  const title=document.getElementById('title').value.trim();
  const headers={};
  const ck=document.getElementById('cookie').value.trim();
  const rf=document.getElementById('referer').value.trim();
  if(ck) headers['Cookie']=ck;
  if(rf) headers['Referer']=rf;
  if(!url){toast('أدخل رابط PKG صحيح أولاً');return;}
  const r=await fetch('/api/enqueue',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({url,title,headers})});
  const j=await r.json();
  if(j.ok){toast('تم الإرسال للـ PS4 وبدأ التثبيت المباشر!');document.getElementById('url').value='';document.getElementById('title').value='';refresh();}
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
refresh();setInterval(refresh,2000);
</script>
</body>
</html>)HTML";
}
