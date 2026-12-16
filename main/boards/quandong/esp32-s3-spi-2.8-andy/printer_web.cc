#include "printer_web.h"

#include <cstring>

#include <cJSON.h>
#include <esp_http_server.h>
#include <esp_log.h>

#include "printer_link.h"

#define TAG "PrinterWeb"

namespace {

httpd_handle_t g_server = nullptr;
std::string g_code;   // written only while the server is stopped

constexpr char kPage[] = R"html(<!doctype html><html lang="vi"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Chọn máy in 3D</title>
<style>
body{font:17px/1.5 system-ui,sans-serif;margin:0;background:#f2f5f3;color:#12261e}
main{max-width:26rem;margin:auto;padding:24px 20px}
h1{font-size:24px;margin:0 0 4px}p{margin:0 0 16px;color:#51675d}h2{font-size:17px;margin:24px 0 8px}
button,input{font:inherit;width:100%;box-sizing:border-box;padding:13px 14px;border-radius:10px;margin:0 0 10px}
button{border:0;background:#ffc83d;color:#3a2600;font-weight:600}
button:focus-visible,input:focus-visible{outline:3px solid #0e8073;outline-offset:2px}
input{border:1px solid #93a59c;background:#fff;color:#12261e}
#m{min-height:1.5em;font-weight:600;color:#12261e}
</style><main><h1>Chọn máy in 3D</h1><p>Máy in Klipper (Moonraker) cùng mạng WiFi.</p>
<p id="m" role="status"></p>
<h2 id="t">Đang tìm máy in...</h2><div id="l"></div>
<h2>Nhập IP bằng tay</h2>
<form id="f"><input id="i" aria-label="IP máy in" inputmode="decimal" autocomplete="off" placeholder="192.168.1.15">
<button>Lưu</button></form></main><script>
const $=i=>document.getElementById(i),base=location.pathname.replace(/\/+$/,'');let saved=0,n=-1;
async function save(h){$('m').textContent='Đang lưu...';try{
const r=await fetch(base+'/save',{method:'POST',body:h});saved=r.ok?1:saved;
$('m').textContent=r.ok?'Đã lưu. Đang kết nối máy in...':'IP chưa đúng. Ví dụ: 192.168.1.15'}
catch(e){$('m').textContent='Mất kết nối với thiết bị.'}}
$('f').onsubmit=e=>{e.preventDefault();save($('i').value)};
async function tick(){try{const s=await(await fetch(base+'/state')).json();
$('t').textContent=s.running?'Đang tìm máy in... '+s.percent+'%':s.found.length?'Máy in tìm thấy':'Không tìm thấy máy in nào';
if(s.found.length!==n){n=s.found.length;$('l').replaceChildren(...s.found.map(f=>{const b=document.createElement('button');
b.textContent=f.host+(f.name?' · '+f.name:'')+(f.denied?' · cần cấp quyền':'');b.onclick=()=>save(f.host);return b}))}
if(saved&&s.status)$('m').textContent=s.status}
catch(e){if(saved){$('m').textContent='Xong. Xem trên màn hình thiết bị.';return}$('m').textContent='Trang đã đóng trên thiết bị.'}
setTimeout(tick,1500)}tick()</script></html>)html";

esp_err_t NotFound(httpd_req_t* req) { return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found"); }

// "/1234/state" -> "/state" when the code is right, otherwise nullptr.
const char* PathAfterCode(const httpd_req_t* req) {
    const std::string prefix = "/" + g_code;
    const char* uri = req->uri;
    if (g_code.empty() || strncmp(uri, prefix.c_str(), prefix.size()) != 0) return nullptr;
    const char* rest = uri + prefix.size();
    return *rest == '\0' || *rest == '/' || *rest == '?' ? rest : nullptr;
}

esp_err_t SendState(httpd_req_t* req) {
    auto& link = PrinterLink::GetInstance();
    const auto scan = link.GetScan();
    const auto data = link.Get();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "running", scan.running);
    cJSON_AddNumberToObject(root, "percent", scan.percent);
    const char* status = "";
    if (data.conn == PrinterConn::kOnline) status = "Đã kết nối máy in. Xong!";
    if (data.conn == PrinterConn::kOffline) status = "Đã lưu nhưng chưa thấy máy in. Kiểm tra IP và nguồn máy in.";
    if (data.conn == PrinterConn::kDenied) status = "Máy in từ chối: thêm IP thiết bị vào trusted_clients của Moonraker.";
    if (data.conn == PrinterConn::kNotReady) status = "Đã kết nối, nhưng Klipper chưa sẵn sàng.";
    cJSON_AddStringToObject(root, "status", status);
    cJSON* found = cJSON_AddArrayToObject(root, "found");
    for (const auto& f : scan.found) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "host", f.host.c_str());
        cJSON_AddStringToObject(item, "name", f.name.c_str());
        cJSON_AddBoolToObject(item, "denied", f.denied);
        cJSON_AddItemToArray(found, item);
    }
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t result = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return result;
}

esp_err_t OnGet(httpd_req_t* req) {
    const char* path = PathAfterCode(req);
    if (!path) return NotFound(req);
    if (strcmp(path, "/state") == 0) return SendState(req);
    if (strcmp(path, "") != 0 && strcmp(path, "/") != 0) return NotFound(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kPage, sizeof(kPage) - 1);
}

esp_err_t OnPost(httpd_req_t* req) {
    const char* path = PathAfterCode(req);
    if (!path || strcmp(path, "/save") != 0) return NotFound(req);
    char body[64];
    if (req->content_len == 0 || req->content_len >= sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad address");
    }
    size_t got = 0;
    while (got < req->content_len) {
        const int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0) return ESP_FAIL;
        got += n;
    }
    const std::string host(body, got);
    if (host.find_first_not_of(" \t\r\n") == std::string::npos || !PrinterLink::GetInstance().SaveHost(host)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad address");
    }
    return httpd_resp_sendstr(req, "ok");
}

}  // namespace

namespace PrinterWeb {

bool Start(const std::string& code) {
    Stop();
    g_code = code;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_open_sockets = 3;
    config.max_uri_handlers = 2;
    config.lru_purge_enable = true;
    config.stack_size = 6144;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;
    config.uri_match_fn = httpd_uri_match_wildcard;
    if (httpd_start(&g_server, &config) != ESP_OK) {
        g_server = nullptr;
        ESP_LOGE(TAG, "Cannot start the web page");
        return false;
    }
    httpd_uri_t get = {};
    get.uri = "/*";
    get.method = HTTP_GET;
    get.handler = OnGet;
    httpd_uri_t post = {};
    post.uri = "/*";
    post.method = HTTP_POST;
    post.handler = OnPost;
    if (httpd_register_uri_handler(g_server, &get) != ESP_OK || httpd_register_uri_handler(g_server, &post) != ESP_OK) {
        Stop();
        return false;
    }
    return true;
}

void Stop() {
    if (!g_server) return;
    httpd_stop(g_server);
    g_server = nullptr;
}

}  // namespace PrinterWeb
