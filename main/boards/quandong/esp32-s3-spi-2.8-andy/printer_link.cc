#include "printer_link.h"

#include <array>
#include <ctime>

#include <errno.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#include "application.h"
#include "board.h"
#include "boards/common/printer_address.h"
#include "http.h"
#include "mcp_server.h"
#include "media_player.h"
#include "planner.h"
#include "printer_view.h"
#include "printer_web.h"
#include "settings.h"

#define TAG "PrinterLink"

namespace {
constexpr int64_t kSecond = 1000000;
constexpr int64_t kPollWatching = 2 * kSecond;
constexpr int64_t kPollPrinting = 10 * kSecond;
constexpr int64_t kPollIdle = 30 * kSecond;
constexpr int64_t kCommandWait = 40 * kSecond;   // PAUSE / CANCEL_PRINT macros may take a while
constexpr int64_t kAccessEvery = 6LL * 3600 * kSecond;        // activated: look again a few times a day
constexpr int64_t kAccessRetry = 10LL * 60 * kSecond;         // not activated, or the relay did not answer
constexpr int64_t kAccessRetryWatching = 15 * kSecond;        // the page is open: the user may have just paid
constexpr char kAccessKey[] = "vip";                          // last answer, so the page works while the relay is down
constexpr int64_t kFilesEvery = 10LL * 60 * kSecond;
constexpr int kOfflineAfter = 2;                 // one lost reply is not "offline"
constexpr int kScanBatch = 4;                    // lwIP has few sockets and the assistant needs some
constexpr int kScanWaitMs = 400;

const char* const kStatusPath =
    "/printer/objects/query?print_stats&virtual_sdcard=progress&display_status=progress"
    "&extruder=temperature,target&heater_bed=temperature,target&fan=speed&gcode_move=speed_factor,extrude_factor"
    "&toolhead=homed_axes,position,axis_minimum,axis_maximum&webhooks";

bool StationIp(esp_netif_ip_info_t* ip) {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    return netif && esp_netif_get_ip_info(netif, ip) == ESP_OK && ip->ip.addr != 0;
}

bool QuietHours() {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return t.tm_year < 124 || t.tm_hour >= 22 || t.tm_hour < 7;
}

// The network is busy or not up in these states.
bool NetworkUsable() {
    auto state = Application::GetInstance().GetDeviceState();
    esp_netif_ip_info_t ip;
    return state != kDeviceStateStarting && state != kDeviceStateWifiConfiguring && state != kDeviceStateUpgrading &&
           state != kDeviceStateActivating && StationIp(&ip);
}
}  // namespace

PrinterLink& PrinterLink::GetInstance() {
    static PrinterLink instance;
    return instance;
}

// Always there, also before a printer is chosen: find one and connect to it by voice.
static void RegisterFindTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.printer.find",
        "Look for 3D printers (Klipper / Moonraker) on this Wi-Fi and show them on the screen. Use when the user says "
        "e.g. 'tim may in', 'do may in', 'do tim may in', 'chon may in', 'ket noi may in moi'. It takes about half a "
        "minute; then call self.printer.connect.",
        PropertyList(), [](const PropertyList&) -> ToolResult {
            PrinterView::OpenFind();
            return std::string("Đang dò máy in trong mạng WiFi, mất khoảng nửa phút. Dò xong, người dùng nói "
                               "'kết nối máy in' hoặc chọn trên màn hình.");
        });
    mcp.AddTool(
        "self.printer.connect",
        "Connect this device to a 3D printer. host: the printer's IP if the user says one (e.g. 192.168.1.50), "
        "otherwise empty to use the printer that self.printer.find found. Use for 'ket noi may in', 'noi voi may in', "
        "'chon may in do', 'dung may in 192.168.1.50'.",
        PropertyList({Property("host", kPropertyTypeString, std::string(""))}), [](const PropertyList& p) -> ToolResult {
            auto& link = PrinterLink::GetInstance();
            std::string host = p["host"].value<std::string>();
            std::string name;
            if (host.empty()) {
                const auto scan = link.GetScan();
                if (scan.running) {
                    return "Đang dò máy in (" + std::to_string(scan.percent) + "%), đợi dò xong rồi gọi lại công cụ này.";
                }
                if (scan.found.empty()) {
                    return std::string("Chưa tìm thấy máy in nào. Nhắc người dùng bật máy in, cùng mạng WiFi với "
                                       "thiết bị, rồi nói 'tìm máy in' để dò lại; hoặc đọc IP của máy in.");
                }
                if (scan.found.size() > 1) {
                    std::string list;
                    for (const auto& f : scan.found) list += (list.empty() ? "" : ", ") + f.host + (f.name.empty() ? "" : " (" + f.name + ")");
                    return "Tìm thấy " + std::to_string(scan.found.size()) + " máy in: " + list +
                           ". Hỏi người dùng chọn máy nào rồi gọi lại với host là IP máy đó.";
                }
                host = scan.found[0].host;
                name = scan.found[0].name;
            }
            if (!link.SaveHost(host)) {
                return std::string("IP không hợp lệ: cần địa chỉ trong mạng nhà, ví dụ 192.168.1.50.");
            }
            PrinterView::OpenStatus();
            return "Đã chọn máy in " + host + (name.empty() ? "" : " (" + name + ")") +
                   ", mạch đang kết nối, trạng thái hiện trên màn hình.";
        });
}

void PrinterLink::Start() {
    if (started_) return;
    started_ = true;
    {
        Settings settings(PrinterAddress::kNamespace, false);
        std::string host;
        if (PrinterAddress::Normalize(settings.GetString(PrinterAddress::kKey), &host)) host_ = host;
        if (settings.GetBool(kAccessKey, false)) data_.access = PrinterAccess::kAllowed;
    }
    data_.host = host_;
    data_.conn = host_.empty() ? PrinterConn::kNone : PrinterConn::kConnecting;
    RegisterFindTools();
    if (!host_.empty()) RegisterMcpTools();
    xTaskCreate(TaskEntry, "printer", 10240, this, 2, nullptr);
}

PrinterData PrinterLink::Get() {
    std::lock_guard<std::mutex> lock(mutex_);
    return data_;
}

bool PrinterLink::Configured() {
    std::lock_guard<std::mutex> lock(mutex_);
    return !host_.empty();
}

bool PrinterLink::SaveHost(const std::string& text) {
    std::string host;
    if (!PrinterAddress::Normalize(text, &host)) return false;
    {
        Settings settings(PrinterAddress::kNamespace, true);
        if (host.empty()) {
            settings.EraseKey(PrinterAddress::kKey);
        } else {
            settings.SetString(PrinterAddress::kKey, host);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        host_ = host;
        const auto access = data_.access;
        data_ = PrinterData();
        data_.access = access;
        data_.host = host;
        data_.conn = host.empty() ? PrinterConn::kNone : PrinterConn::kConnecting;
        queued_ = pending_ = Order();
        files_.clear();
        notice_.clear();
        finished_title_.clear();
        ring_wanted_ = false;
        poll_now_ = true;
    }
    history_reset_ = true;
    ++saves_;
    if (!host.empty()) {
        Application::GetInstance().Schedule([]() {
            RegisterMcpTools();
            // The server reads the tool list once per session: ask it to read it again, so the printer tools
            // work right after "ket noi may in" in the same conversation.
            Application::GetInstance().SendMcpMessage(R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})");
        });
    }
    return true;
}

std::string PrinterLink::DeviceId() {
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char buf[18];
    snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return buf;
}

std::string PrinterLink::NetworkPrefix() {
    esp_netif_ip_info_t ip;
    if (!StationIp(&ip)) return "";
    char buf[20];
    snprintf(buf, sizeof(buf), "%d.%d.%d.", esp_ip4_addr1_16(&ip.ip), esp_ip4_addr2_16(&ip.ip),
             esp_ip4_addr3_16(&ip.ip));
    return buf;
}

std::string PrinterLink::Check(Command command) {
    const bool halted = command == Command::kRestart && data_.conn == PrinterConn::kNotReady;
    if (data_.access != PrinterAccess::kAllowed || (data_.conn != PrinterConn::kOnline && !halted)) {
        return PrinterModel::Sentence(data_, time(nullptr));
    }
    if (queued_.command != Command::kNone || pending_.command != Command::kNone) return "Máy in đang thực hiện lệnh trước.";
    if (command == Command::kPause && data_.state != PrintState::kPrinting) return "Không có bản in nào đang chạy.";
    if (command == Command::kResume && data_.state != PrintState::kPaused) return "Không có bản in nào đang tạm dừng.";
    if (command == Command::kCancel && !data_.Active()) return "Không có bản in nào để hủy.";
    if (data_.Active() && (command == Command::kHome || command == Command::kMotorsOff || command == Command::kCooldown ||
                           command == Command::kRestart || command == Command::kStart)) {
        return "Máy in đang có bản in, không làm việc này được. Muốn làm thì hủy bản in trước.";
    }
    return "";
}

void PrinterLink::Queue(Order order) {
    queued_ = std::move(order);
    notice_.clear();
}

std::string PrinterLink::Request(Command command) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const std::string why = Check(command); !why.empty()) return why;
    const std::string script = "/printer/gcode/script?script=";
    switch (command) {
        case Command::kPause: Queue({command, "/printer/print/pause", "Đang tạm dừng..."}); break;
        case Command::kResume: Queue({command, "/printer/print/resume", "Đang in tiếp..."}); break;
        case Command::kCancel: Queue({command, "/printer/print/cancel", "Đang hủy bản in..."}); break;
        case Command::kHome: Queue({command, script + "G28", "Đang đưa máy in về gốc"}); break;
        case Command::kMotorsOff: Queue({command, script + "M84", "Đang tắt động cơ"}); break;
        case Command::kCooldown: Queue({command, script + "TURN_OFF_HEATERS", "Đang tắt nhiệt đầu in và bàn in"}); break;
        case Command::kRestart: Queue({command, "/printer/firmware_restart", "Đang khởi động lại máy in"}); break;
        default: return "Không có lệnh này.";
    }
    return "";
}

std::string PrinterLink::Set(const std::string& what, int value) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const std::string why = Check(Command::kSet); !why.empty()) return why;
    std::string script, doing;
    if (const std::string why = PrinterModel::BuildSet(data_, what, value, &script, &doing); !why.empty()) return why;
    Queue({Command::kSet, "/printer/gcode/script?script=" + PrinterModel::UrlEncode(script), doing,
           script.find("SAVE_GCODE_STATE") != std::string::npos});
    return "";
}

std::string PrinterLink::Print(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const std::string why = Check(Command::kStart); !why.empty()) return why;
    Queue({Command::kStart, "/printer/print/start?filename=" + PrinterModel::UrlEncode(path),
           "Đang bắt đầu in " + PrinterModel::FileName(path)});
    return "";
}

std::vector<std::string> PrinterLink::Find(const std::string& spoken, size_t max) {
    std::string files;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        files_wanted_ = true;   // the next question sees files that were added meanwhile
        files = files_;
    }
    return PrinterModel::FindFiles(files, spoken, max);
}

std::string PrinterLink::Doing() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return "Đang dừng khẩn cấp...";
    return queued_.command != Command::kNone ? queued_.doing : pending_.doing;
}

// In a task of its own: the printer task may be waiting up to 8 s for another answer.
void PrinterLink::EmergencyStop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || host_.empty() || data_.access != PrinterAccess::kAllowed) return;
        stopping_ = true;
        queued_ = pending_ = Order();
        notice_.clear();
    }
    const auto entry = [](void* arg) {
        static_cast<PrinterLink*>(arg)->RunEmergencyStop();
        vTaskDelete(nullptr);
    };
    if (xTaskCreate(entry, "printer_stop", 8192, this, 6, nullptr) != pdPASS) {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = false;
        alert_title_ = "CHƯA DỪNG ĐƯỢC";
        alert_text_ = "Tắt nguồn máy in ngay";
    }
}

void PrinterLink::RunEmergencyStop() {
    std::string host;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        host = host_;
    }
    int status = 0;
    for (int i = 0; i < 3 && status != 200; i++) {
        status = Fetch("POST", PrinterAddress::BaseUrl(host) + "/printer/emergency_stop", 3000, 0, nullptr);
        ESP_LOGW(TAG, "Emergency stop -> %d", status);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = false;
    alert_title_ = status == 200 ? "Đã dừng khẩn cấp" : "CHƯA DỪNG ĐƯỢC";
    alert_text_ = status == 200 ? "Máy in đã ngắt nhiệt và động cơ" : "Tắt nguồn máy in ngay";
    notice_ = alert_title_ + ". " + alert_text_;   // on the screen at once, the sound follows
    notice_until_ = esp_timer_get_time() + 10 * kSecond;
    poll_now_ = true;
}

std::string PrinterLink::Notice() {
    std::lock_guard<std::mutex> lock(mutex_);
    return esp_timer_get_time() < notice_until_ ? notice_ : "";
}

void PrinterLink::SetNotice(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    notice_ = text;
    notice_until_ = esp_timer_get_time() + 6 * kSecond;
}

void PrinterLink::StartScan() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (scan_.running) return;
    scan_ = Scan();
    scan_.running = true;
    scan_request_ = true;
    scan_stop_ = false;
}

void PrinterLink::StopScan() {
    std::lock_guard<std::mutex> lock(mutex_);
    scan_stop_ = true;
}

PrinterLink::Scan PrinterLink::GetScan() {
    std::lock_guard<std::mutex> lock(mutex_);
    return scan_;
}

void PrinterLink::OpenPhonePage() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        phone_wanted_ = true;
    }
    StartScan();
}

void PrinterLink::ClosePhonePage() {
    std::lock_guard<std::mutex> lock(mutex_);
    phone_wanted_ = false;
    phone_url_.clear();
    scan_stop_ = true;
}

std::string PrinterLink::PhoneUrl() {
    std::lock_guard<std::mutex> lock(mutex_);
    return phone_url_;
}

void PrinterLink::SetWatching(bool watching) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (watching && !watching_) poll_now_ = true;
    watching_ = watching;
}

std::string PrinterLink::HomeLine(int* percent) {
    std::lock_guard<std::mutex> lock(mutex_);
    *percent = 0;
    if (data_.Active()) {
        *percent = data_.percent;
        std::string s = (data_.state == PrintState::kPaused ? "Tạm dừng " : "In 3D ") + std::to_string(data_.percent) + "%";
        if (data_.state == PrintState::kPrinting && data_.left_s >= 0) {
            char buf[24];
            snprintf(buf, sizeof(buf), " · còn %d:%02d", data_.left_s / 3600, data_.left_s / 60 % 60);
            s += buf;
        }
        return s;
    }
    if (!finished_title_.empty()) {
        *percent = 100;
        return finished_title_ + ": " + finished_file_;
    }
    return "";
}

void PrinterLink::DismissFinished() {
    std::lock_guard<std::mutex> lock(mutex_);
    finished_title_.clear();
    ring_wanted_ = false;
}

// ---- network task --------------------------------------------------------------------------------

void PrinterLink::TaskEntry(void* arg) {
    static_cast<PrinterLink*>(arg)->Run();
    vTaskDelete(nullptr);
}

void PrinterLink::Run() {
    int64_t next_poll = 0;
    int64_t last_poll = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(200));
        Announce();
        UpdatePhonePage();

        std::string host;
        Order order;
        bool scan, poll_now;
        int64_t interval;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            host = host_;
            order = queued_;
            scan = scan_request_;
            scan_request_ = false;
            poll_now = poll_now_;
            poll_now_ = false;
            interval = watching_ || pending_.command != Command::kNone ? kPollWatching
                       : data_.Active()                        ? kPollPrinting
                                                               : kPollIdle;
        }
        if (scan) {
            RunScan();
            continue;
        }
        if (!NetworkUsable()) continue;
        CheckAccess();
        if (host.empty() || Get().access != PrinterAccess::kAllowed) continue;
        if (order.command != Command::kNone) {
            Send(host, order);
            poll_now = true;
        }
        const int64_t now = esp_timer_get_time();
        if (poll_now || now >= next_poll || now - last_poll >= interval) {
            Poll(host);
            last_poll = esp_timer_get_time();
            next_poll = last_poll + interval;
            ReadLists(host);
        }
    }
}

// Returns the HTTP status, 0 when there was no answer.
int PrinterLink::Fetch(const char* method, const std::string& url, int timeout_ms, size_t max_body,
                       std::string* body) {
    auto* network = Board::GetInstance().GetNetwork();
    auto http = network ? network->CreateHttp(0) : nullptr;
    if (!http) return 0;
    http->SetTimeout(timeout_ms);
    http->SetHeader("Accept-Encoding", "identity");
    if (std::string(method) == "POST") http->SetContent("");   // otherwise the body is sent as chunks
    if (!http->Open(method, url)) return 0;
    auto status = http->GetStatusCode();
    if (body && status) {
        std::array<char, 512> buf;
        while (body->size() < max_body) {
            auto n = http->Read(buf.data(), buf.size());
            if (!n || *n <= 0) break;
            body->append(buf.data(), *n);
        }
    }
    http->Close();
    return status ? *status : 0;
}

// The picture is a few kilobytes, read once per file. A file without one, or one that fails three times,
// keeps the drawn part.
void PrinterLink::FetchThumbnail(const std::string& base, const std::string& path) {
    std::string png;
    int code = 0;
    if (!thumb_url_.empty()) {
        code = Fetch("GET", base + "/server/files/gcodes/" + thumb_url_, 5000, 65536, &png);
        if (code == 0 && ++thumb_failures_ < 3) return;   // try again at the next poll
    }
    thumb_tried_ = path;
    thumb_failures_ = 0;
    const bool good = code == 200 && png.size() > 8 && png.size() < 65536 && png.compare(0, 4, "\x89PNG") == 0;
    ESP_LOGI(TAG, "Thumbnail of %s: %s (%u bytes)", path.c_str(), good ? "ok" : "none", (unsigned)png.size());
    std::lock_guard<std::mutex> lock(mutex_);
    thumb_path_ = path;
    thumb_ = good ? std::make_shared<const std::string>(std::move(png)) : nullptr;
}

std::shared_ptr<const std::string> PrinterLink::Thumbnail(std::string* path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (path) *path = thumb_path_;
    return thumb_;
}

void PrinterLink::UpdatePhonePage() {
    bool wanted;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wanted = phone_wanted_;
    }
    if (wanted == phone_running_) return;
    if (!wanted) {
        PrinterWeb::Stop();
        phone_running_ = false;
        return;
    }
    esp_netif_ip_info_t ip;
    if (!NetworkUsable() || !StationIp(&ip)) return;
    const std::string code = std::to_string(1000 + esp_random() % 9000);
    if (!PrinterWeb::Start(code)) return;
    phone_running_ = true;
    char url[40];
    snprintf(url, sizeof(url), "http://%d.%d.%d.%d/%s", esp_ip4_addr1_16(&ip.ip), esp_ip4_addr2_16(&ip.ip),
             esp_ip4_addr3_16(&ip.ip), esp_ip4_addr4_16(&ip.ip), code.c_str());
    ESP_LOGI(TAG, "Phone page ready");
    std::lock_guard<std::mutex> lock(mutex_);
    if (phone_wanted_) phone_url_ = url;
}

// Asks the relay whether the owner has activated this board. Only the board's id is sent, never anything
// about the printer.
void PrinterLink::CheckAccess() {
    const int64_t now = esp_timer_get_time();
    bool watching, configured;
    PrinterAccess before;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        watching = watching_;
        configured = !host_.empty();
        before = data_.access;
    }
    if (!watching && !configured) return;   // the owner does not use the printer page
    if (before != PrinterAccess::kAllowed && watching && next_access_ > now + kAccessRetryWatching) {
        next_access_ = now;
    }
    if (now < next_access_) return;

    std::string body;
    const int status = Fetch("GET", MediaPlayer::RelayBase() + "/device/status?mac=" + DeviceId(), 8000, 1024, &body);
    const auto access = status == 200 ? PrinterModel::ParseAccess(body) : PrinterAccess::kUnknown;
    access_tries_ = access == PrinterAccess::kUnknown ? access_tries_ + 1 : 0;
    const bool hurry = watching || (access == PrinterAccess::kUnknown && access_tries_ < 5);
    next_access_ = esp_timer_get_time() + (access == PrinterAccess::kAllowed ? kAccessEvery
                                           : hurry                           ? kAccessRetryWatching
                                                                             : kAccessRetry);
    if (access == PrinterAccess::kUnknown || access == before) return;
    ESP_LOGI(TAG, "Printer page %s", access == PrinterAccess::kAllowed ? "activated" : "not activated");
    {
        Settings settings(PrinterAddress::kNamespace, true);
        settings.SetBool(kAccessKey, access == PrinterAccess::kAllowed);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    data_.access = access;
    poll_now_ = true;
}

void PrinterLink::Poll(const std::string& host) {
    static int failures = 0;
    const std::string base = PrinterAddress::BaseUrl(host);
    std::string body;
    const int status = Fetch("GET", base + kStatusPath, 5000, 8192, &body);

    PrinterData next;
    next.host = host;
    next.access = PrinterAccess::kAllowed;
    bool parsed = status == 200 && PrinterModel::ParseStatus(body, 0, &next);
    // Also once the print is over: the page keeps showing the finished part.
    const bool has_job = parsed && !next.path.empty() && (next.Active() || next.state == PrintState::kComplete);
    if (has_job) {
        // The slicer's estimate and picture, asked once per file.
        if (estimated_for_ != next.path) {
            std::string meta;
            const int code = Fetch("GET", base + "/server/files/metadata?filename=" + PrinterModel::UrlEncode(next.path),
                                   5000, 16384, &meta);
            if (code != 0) {
                estimated_for_ = next.path;
                estimated_s_ = code == 200 ? PrinterModel::ParseEstimated(meta) : 0;
                thumb_url_ = code == 200 ? PrinterModel::ParseThumbnail(meta, next.path) : "";
            }
        }
        if (next.Active()) PrinterModel::ParseStatus(body, estimated_for_ == next.path ? estimated_s_ : 0, &next);
        if (estimated_for_ == next.path && thumb_tried_ != next.path) FetchThumbnail(base, next.path);
    } else if (!parsed) {
        next.conn = status == 401 || status == 403 ? PrinterConn::kDenied
                    : status != 0                  ? PrinterConn::kNotReady
                                                   : PrinterConn::kOffline;
    }
    // The last job: read when the printer comes back, after each print and until its record is closed.
    bool have_last = false;
    LastJob last;
    if (history_reset_.exchange(false)) history_for_.clear();   // SaveHost() wiped data_.last
    if (history_for_ != host || !parsed || next.conn != PrinterConn::kOnline || next.Active()) history_due_ = true;
    history_for_ = host;
    if (history_due_ && parsed && next.conn == PrinterConn::kOnline && !next.Active()) {
        std::string history;
        const int code = Fetch("GET", base + "/server/history/list?limit=1&order=desc", 5000, 16384, &history);
        have_last = code == 200 && PrinterModel::ParseLastJob(history, &last);
        // No answer: ask again. An error means this Moonraker keeps no history.
        history_due_ = code == 0 || (have_last && last.result == LastJob::Result::kRunning);
    }

    failures = status == 0 ? failures + 1 : 0;

    std::lock_guard<std::mutex> lock(mutex_);
    if (host != host_) return;   // another printer was chosen meanwhile
    if (status == 0 && failures < kOfflineAfter && data_.conn == PrinterConn::kOnline) {
        poll_now_ = true;
        return;
    }
    if (data_.conn != next.conn) ESP_LOGI(TAG, "%s: http %d, connection state %d", host.c_str(), status, (int)next.conn);

    if (!parsed) {
        // Keep the job: after a Wi-Fi drop we still want to notice that it finished.
        data_.conn = next.conn;
        data_.message.clear();
    } else if (next.conn == PrinterConn::kNotReady) {
        data_.conn = next.conn;
        data_.message = next.message;
    } else {
        const bool was_active = data_.state == PrintState::kPrinting || data_.state == PrintState::kPaused;
        if (was_active && data_.path == next.path &&
            (next.state == PrintState::kComplete || next.state == PrintState::kError)) {
            finished_title_ = next.state == PrintState::kComplete ? "Đã in xong" : "In bị lỗi";
            finished_file_ = next.file;
            ring_wanted_ = true;
        }
        if (next.Active()) finished_title_.clear();
        next.last = have_last ? last : data_.last;
        next.limits = data_.limits;
        data_ = next;
    }

    if (const Command sent = pending_.command; sent != Command::kNone) {
        const bool done = data_.conn == PrinterConn::kOnline &&
                          ((sent == Command::kPause && data_.state != PrintState::kPrinting) ||
                           (sent == Command::kResume && data_.state != PrintState::kPaused) ||
                           (sent == Command::kCancel && !data_.Active()) || (sent == Command::kStart && data_.Active()));
        if (done) {
            pending_ = Order();
        } else if (esp_timer_get_time() > pending_until_) {
            pending_ = Order();
            notice_ = "Máy in chưa xác nhận lệnh, hãy kiểm tra máy";
            notice_until_ = esp_timer_get_time() + 6 * kSecond;
        }
    }
}

// What the printer allows and which files it has. Read when it comes back and now and then.
void PrinterLink::ReadLists(const std::string& host) {
    const std::string base = PrinterAddress::BaseUrl(host);
    bool online, wanted;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (host != host_) return;
        online = data_.conn == PrinterConn::kOnline;
        wanted = files_wanted_;
        files_wanted_ = false;
        if (online && data_.limits.nozzle == 0 && esp_timer_get_time() > next_limits_) limits_due_ = true;
        if (files_.empty() && esp_timer_get_time() + kFilesEvery - next_files_ > 30 * kSecond) files_due_ = true;
    }
    if (!online) {
        limits_due_ = files_due_ = true;   // it may have been set up differently meanwhile
        return;
    }
    if (limits_due_) {
        std::string body;
        const int code = Fetch("GET", base + "/printer/objects/query?configfile=settings", 8000, 400 * 1024, &body);
        if (code != 0) limits_due_ = false;
        next_limits_ = esp_timer_get_time() + 60 * kSecond;
        if (code == 200) {
            const auto limits = PrinterModel::ParseLimits(body);
            ESP_LOGI(TAG, "Limits: nozzle %d, bed %d", limits.nozzle, limits.bed);
            std::lock_guard<std::mutex> lock(mutex_);
            if (host == host_) data_.limits = limits;
        }
    }
    if (files_due_ || wanted || esp_timer_get_time() > next_files_) {
        std::string body;
        const int code = Fetch("GET", base + "/server/files/list?root=gcodes", 8000, 512 * 1024, &body);
        next_files_ = esp_timer_get_time() + kFilesEvery;
        files_due_ = false;
        if (code == 200) {
            std::string files = PrinterModel::ParseFiles(body);
            std::lock_guard<std::mutex> lock(mutex_);
            if (host == host_) files_ = std::move(files);
        }
    }
}

void PrinterLink::Send(const std::string& host, const Order& order) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queued_.command == Command::kNone) return;   // an emergency stop came first
        queued_ = Order();
        pending_ = order;
        pending_until_ = esp_timer_get_time() + kCommandWait;
    }
    // Moonraker answers only when the macro has finished. No answer in time is not a failure: Poll() looks at
    // what the printer really does.
    const std::string base = PrinterAddress::BaseUrl(host);
    std::string body;
    const int status = Fetch("POST", base + order.path, 8000, 2048, &body);
    ESP_LOGI(TAG, "POST %s -> %d", order.path.substr(0, order.path.find('?')).c_str(), status);
    const bool watched = order.command == Command::kPause || order.command == Command::kResume ||
                         order.command == Command::kCancel || order.command == Command::kStart;
    if (status >= 400 && order.undo) {
        Fetch("POST", base + "/printer/gcode/script?script=RESTORE_GCODE_STATE%20NAME%3Dbonbox", 5000, 0, nullptr);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (pending_.command != order.command) return;   // an emergency stop took over
    if (status >= 400) {
        pending_ = Order();
        const std::string reason = PrinterModel::ParseError(body);
        notice_ = status == 401 || status == 403 ? "Máy in không cho phép thiết bị này"
                  : reason.empty()               ? "Máy in từ chối lệnh"
                                                 : reason;
        notice_until_ = esp_timer_get_time() + 8 * kSecond;
        alert_title_ = "Máy in từ chối lệnh";
        alert_text_ = notice_;
    } else if (!watched) {
        pending_ = Order();   // nothing to wait for: temperatures and positions show on the next poll
        if (status == 0 && order.command == Command::kSet) {
            notice_ = "Máy in chưa trả lời, hãy kiểm tra máy";
            notice_until_ = esp_timer_get_time() + 6 * kSecond;
        }
    }
}

// Finished or failed: ring for a few seconds once the assistant is free. Silent at night, the line on the
// home screen stays until somebody touches it.
void PrinterLink::Announce() {
    std::string title, file;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ring_wanted_ && alert_title_.empty()) return;
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle || Planner::GetInstance().Ringing()) return;
        if (!alert_title_.empty()) {
            Planner::GetInstance().RingFor(alert_title_, alert_text_, 4);
            alert_title_.clear();
            return;
        }
        ring_wanted_ = false;
        title = finished_title_;
        file = finished_file_;
    }
    if (!title.empty() && !QuietHours()) Planner::GetInstance().RingFor(title, file, 8);
}

// Looks for Moonraker (port 7125) on the /24 around this board.
void PrinterLink::RunScan() {
    esp_netif_ip_info_t ip;
    if (!NetworkUsable() || !StationIp(&ip)) {
        std::lock_guard<std::mutex> lock(mutex_);
        scan_.running = false;
        scan_.finished = true;
        scan_.error = "Chưa có WiFi";
        return;
    }
    const uint32_t self = ntohl(ip.ip.addr);
    const uint32_t net = self & 0xFFFFFF00u;
    ESP_LOGI(TAG, "Scanning %s0/24", NetworkPrefix().c_str());

    for (int first = 1; first <= 254;) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (scan_stop_) break;
            scan_.percent = first * 100 / 255;
        }
        struct Probe {
            int fd;
            int last;
        };
        std::vector<Probe> probes;
        std::vector<int> open;
        while (first <= 254 && probes.size() < kScanBatch) {
            if ((net | first) == self) {
                ++first;
                continue;
            }
            int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd < 0) break;   // out of sockets: go on with the ones we have
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            struct sockaddr_in to = {};
            to.sin_family = AF_INET;
            to.sin_port = htons(PrinterAddress::kDefaultPort);
            to.sin_addr.s_addr = htonl(net | first);
            if (connect(fd, reinterpret_cast<struct sockaddr*>(&to), sizeof(to)) == 0) {
                open.push_back(first);
                close(fd);
            } else if (errno == EINPROGRESS) {
                probes.push_back({fd, first});
            } else {
                close(fd);
            }
            ++first;
        }
        if (probes.empty() && open.empty()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        const int64_t until = esp_timer_get_time() + kScanWaitMs * 1000;
        while (!probes.empty()) {
            const int64_t left = until - esp_timer_get_time();
            if (left <= 0) break;
            fd_set ready;
            FD_ZERO(&ready);
            int top = 0;
            for (const auto& p : probes) {
                FD_SET(p.fd, &ready);
                if (p.fd > top) top = p.fd;
            }
            struct timeval tv = {.tv_sec = 0, .tv_usec = static_cast<suseconds_t>(left)};
            if (select(top + 1, nullptr, &ready, nullptr, &tv) <= 0) break;
            for (auto it = probes.begin(); it != probes.end();) {
                if (!FD_ISSET(it->fd, &ready)) {
                    ++it;
                    continue;
                }
                int error = 0;
                socklen_t size = sizeof(error);
                if (getsockopt(it->fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0) open.push_back(it->last);
                close(it->fd);
                it = probes.erase(it);
            }
        }
        for (const auto& p : probes) close(p.fd);

        for (int last : open) {
            Found found;
            found.host = NetworkPrefix() + std::to_string(last);
            const std::string base = PrinterAddress::BaseUrl(found.host);
            std::string info;
            const int status = Fetch("GET", base + "/server/info", 4000, 8192, &info);
            found.denied = status == 401 || status == 403;
            if (!found.denied && !PrinterModel::IsMoonraker(info)) continue;
            if (!found.denied) {
                std::string printer;
                if (Fetch("GET", base + "/printer/info", 4000, 4096, &printer) == 200) {
                    found.name = PrinterModel::ParseHostname(printer);
                }
            }
            ESP_LOGI(TAG, "Found a printer at %s", found.host.c_str());
            std::lock_guard<std::mutex> lock(mutex_);
            scan_.found.push_back(found);
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    scan_.running = false;
    scan_.finished = true;
    scan_.percent = 100;
}

// ---- voice ---------------------------------------------------------------------------------------

// Starting a print and cancelling one need a second "yes". The model may claim it already asked, so the first
// call never does anything, and the second one must come later than the model alone could send it.
static std::string AskFirst(const std::string& key, bool confirmed, const std::string& question) {
    static std::string asked;
    static int64_t asked_at = 0;
    const int64_t now = esp_timer_get_time();
    if (confirmed && asked == key && now - asked_at > 3 * kSecond && now - asked_at < 120 * kSecond) {
        asked.clear();
        return "";
    }
    asked = key;
    asked_at = now;
    return "CHƯA thực hiện. Hãy hỏi người dùng: " + question +
           " Chỉ khi người dùng trả lời đồng ý mới gọi lại công cụ này với confirmed=true.";
}

void PrinterLink::RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.printer.status",
        "Status of the user's 3D printer: progress, time left, layer, temperatures, and the last print (file, result, "
        "when it ended, how long it took), also after the printer was restarted. Use when the user asks about the 3D "
        "printer, e.g. 'may in toi dau roi', 'con bao lau in xong', 'ban in vua xong la gi', 'lan in truoc the nao'. "
        "Answer in 1-2 short sentences. To open a page or screen ('mo trang', 'mo man hinh') use self.printer.show.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult { return PrinterModel::Sentence(GetInstance().Get(), time(nullptr)); });
    mcp.AddTool(
        "self.printer.control",
        "Control the 3D printer. action: pause ('tam dung in'), resume ('in tiep'), cancel ('huy in', also 'dung in', "
        "'ngung in', 'ngung ban in', 'stop'), home ('ve goc'), cooldown ('tat nhiet', turns off nozzle and bed), "
        "motors_off ('tat dong co'), restart ('khoi dong lai may in', also after an emergency stop), emergency_stop ONLY "
        "when the user says 'khan cap' (e.g. 'dung khan cap'): at once, never ask back. Tell the user the result in one "
        "short sentence.",
        PropertyList({Property("action", kPropertyTypeString), Property("confirmed", kPropertyTypeBoolean, false)}),
        [](const PropertyList& p) -> ToolResult {
            if (!GetInstance().Configured()) return PrinterModel::Sentence(GetInstance().Get(), time(nullptr));
            auto& link = GetInstance();
            const auto action = p["action"].value<std::string>();
            if (action == "emergency_stop") {
                if (link.Get().access != PrinterAccess::kAllowed) return PrinterModel::Sentence(link.Get(), time(nullptr));
                link.EmergencyStop();
                PrinterView::Open();
                return std::string("Đang gửi lệnh dừng khẩn cấp, kết quả hiện trên màn hình. Nhắc người dùng nhìn máy in.");
            }
            const Command command = action == "pause"        ? Command::kPause
                                    : action == "resume"     ? Command::kResume
                                    : action == "cancel"     ? Command::kCancel
                                    : action == "home"       ? Command::kHome
                                    : action == "cooldown"   ? Command::kCooldown
                                    : action == "motors_off" ? Command::kMotorsOff
                                    : action == "restart"    ? Command::kRestart
                                                             : Command::kNone;
            if (command == Command::kNone) return std::unexpected("unknown action: " + action);
            if (command == Command::kCancel && link.Get().Active()) {
                const std::string ask = AskFirst("cancel", p["confirmed"].value<bool>(),
                                                 "hủy hẳn bản in " + link.Get().file + " phải không? Hủy rồi không in tiếp được.");
                if (!ask.empty()) return ask;
            }
            if (const std::string why = link.Request(command); !why.empty()) return "Không làm được. " + why;
            PrinterView::Open();
            return link.Doing() + ". Kết quả hiện trên màn hình.";
        });
    mcp.AddTool(
        "self.printer.set",
        "Set one value on the 3D printer. target: nozzle or bed (degrees C, 0 = off), fan, speed or flow (percent), "
        "move_x, move_y or move_z (millimetres from where it is, may be negative), extrude (millimetres, negative = "
        "retract). E.g. 'nung dau in 210 do' is nozzle 210, 'ban in 60 do' is bed 60, 'tang toc do in 120%' is speed 120. "
        "For nozzle and bed together call it twice. Pass exactly the number the user said. When it is refused, "
        "tell the user the reason and the limit.",
        PropertyList({Property("target", kPropertyTypeString), Property("value", kPropertyTypeInteger)}),
        [](const PropertyList& p) -> ToolResult {
            if (!GetInstance().Configured()) return PrinterModel::Sentence(GetInstance().Get(), time(nullptr));
            auto& link = GetInstance();
            if (const std::string why = link.Set(p["target"].value<std::string>(), p["value"].value<int>()); !why.empty()) return why;
            PrinterView::Open();
            return link.Doing() + ".";
        });
    mcp.AddTool(
        "self.printer.print",
        "Start a print from a file that is already on the 3D printer. file: only a file name the user said; leave it "
        "EMPTY (\"\") to print the last print again when the user says 'in lai ban vua roi', 'in lai ban gan nhat', "
        "'in lai lan nua', 'in lai cai cu'. Always call it first without confirmed.",
        PropertyList({Property("file", kPropertyTypeString, std::string("")), Property("confirmed", kPropertyTypeBoolean, false)}),
        [](const PropertyList& p) -> ToolResult {
            if (!GetInstance().Configured()) return PrinterModel::Sentence(GetInstance().Get(), time(nullptr));
            auto& link = GetInstance();
            const auto data = link.Get();
            const auto spoken = p["file"].value<std::string>();
            std::string path;
            // The model sometimes puts the sentence itself ("in lai ban vua roi") in file: that means the last print.
            const std::string folded = PrinterModel::Fold(spoken);
            const bool again = folded.find("inlai") != std::string::npos || folded.find("gannhat") != std::string::npos ||
                               folded.find("vuaroi") != std::string::npos || folded.find("lantruoc") != std::string::npos ||
                               folded.find("lannua") != std::string::npos;
            if (folded.empty() || (again && link.Find(spoken, 1).empty())) {
                if (data.conn == PrinterConn::kOnline && !data.last.path.empty() && !data.last.exists) {
                    return "File " + data.last.file + " không còn trên máy in.";
                }
                path = data.last.path;
                if (data.conn == PrinterConn::kOnline && path.empty()) return std::string("Máy in chưa có bản in nào trước đó.");
            } else if (data.conn == PrinterConn::kOnline) {
                const auto found = link.Find(spoken, 4);
                if (found.empty()) return "Không thấy file nào tên " + spoken + " trên máy in. Nếu vừa chép file lên thì thử lại sau vài giây.";
                if (found.size() > 1) {
                    std::string names;
                    for (const auto& f : found) names += (names.empty() ? "" : ", ") + PrinterModel::FileName(f);
                    return "Có nhiều file gần giống: " + names + ". Hỏi người dùng muốn in file nào.";
                }
                path = found[0];
            }
            if (data.conn == PrinterConn::kOnline && data.access == PrinterAccess::kAllowed && !data.Active()) {
                const std::string ask = AskFirst("print " + path, p["confirmed"].value<bool>(),
                                                 "in file " + PrinterModel::FileName(path) + ", bàn in đã dọn trống chưa?");
                if (!ask.empty()) return ask;
            }
            if (const std::string why = link.Print(path); !why.empty()) return "Không in được. " + why;
            PrinterView::Open();
            return link.Doing() + ". Kết quả hiện trên màn hình.";
        });
    mcp.AddTool(
        "self.printer.files",
        "Names of files on the 3D printer, newest first. Use when the user asks which files can be printed. search: "
        "words from the name, or empty for the newest ones.",
        PropertyList({Property("search", kPropertyTypeString, std::string(""))}), [](const PropertyList& p) -> ToolResult {
            if (!GetInstance().Configured()) return PrinterModel::Sentence(GetInstance().Get(), time(nullptr));
            const auto data = GetInstance().Get();
            if (data.conn != PrinterConn::kOnline || data.access != PrinterAccess::kAllowed) return PrinterModel::Sentence(data, time(nullptr));
            std::string names;
            for (const auto& f : GetInstance().Find(p["search"].value<std::string>(), 6)) names += (names.empty() ? "" : ", ") + PrinterModel::FileName(f);
            return names.empty() ? std::string("Không thấy file nào.") : "Các file: " + names + ".";
        });
    mcp.AddTool("self.printer.show",
                "Open a 3D printer page on the screen. page = 'progress' (default): the picture of the print with percent, "
                "layers and time left: 'mo man hinh may in', 'xem may in', 'mo trang tien trinh', 'mo man hinh tien do', "
                "'mo hinh dau in dang chay'. page = 'control': the page with buttons, only when the user says 'dieu khien': "
                "'mo trang dieu khien may in'.",
                PropertyList({Property("page", kPropertyTypeString, std::string("progress"))}), [](const PropertyList& p) -> ToolResult {
                    if (p["page"].value<std::string>() == "control" && GetInstance().Configured()) {
                        const auto data = GetInstance().Get();
                        PrinterView::OpenControl();
                        if (data.access != PrinterAccess::kAllowed || data.conn != PrinterConn::kOnline) {
                            return PrinterModel::Sentence(data, time(nullptr));
                        }
                        return std::string("Đã mở trang điều khiển máy in.");
                    }
                    PrinterView::OpenStatus();
                    if (!GetInstance().Configured()) {
                        return "Đã mở trang máy in. " + PrinterModel::Sentence(GetInstance().Get(), time(nullptr));
                    }
                    return std::string("Đã mở trang tiến trình máy in.");
                });
    mcp.AddTool(
        "self.printer.forget",
        "Disconnect the 3D printer from this device and forget it (removes the saved printer IP). Use when the user "
        "says e.g. 'go may in', 'ngat ket noi may in', 'xoa may in', 'quen may in', 'bo ket noi may in'. The printer "
        "itself keeps running. Needs a second yes: first call without confirmed, ask the user, then call again with "
        "confirmed=true only if the user agrees.",
        PropertyList({Property("confirmed", kPropertyTypeBoolean, false)}),
        [](const PropertyList& p) -> ToolResult {
            auto& link = GetInstance();
            if (!link.Configured()) return std::string("Mạch chưa kết nối máy in nào.");
            const auto data = link.Get();
            const std::string ask = AskFirst("forget " + data.host, p["confirmed"].value<bool>(),
                                             "gỡ máy in " + data.host + " khỏi mạch phải không?" +
                                                 (data.Active() ? " Máy in vẫn in tiếp, nhưng mạch sẽ không theo dõi nữa." : "") +
                                                 " Muốn dùng lại phải tìm hoặc nhập IP máy in lại.");
            if (!ask.empty()) return ask;
            link.SaveHost("");
            return std::string("Đã gỡ máy in khỏi mạch. Muốn kết nối lại, mở trang máy in và chọn Tìm máy in.");
        });
}
