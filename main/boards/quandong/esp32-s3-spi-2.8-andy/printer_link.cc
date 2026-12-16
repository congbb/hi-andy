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
constexpr int kOfflineAfter = 2;                 // one lost reply is not "offline"
constexpr int kScanBatch = 4;                    // lwIP has few sockets and the assistant needs some
constexpr int kScanWaitMs = 400;

const char* const kStatusPath =
    "/printer/objects/query?print_stats&virtual_sdcard=progress&display_status=progress"
    "&extruder=temperature,target&heater_bed=temperature,target&webhooks";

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
        queued_ = pending_ = Command::kNone;
        notice_.clear();
        finished_title_.clear();
        ring_wanted_ = false;
        poll_now_ = true;
    }
    ++saves_;
    if (!host.empty()) Application::GetInstance().Schedule([]() { RegisterMcpTools(); });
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

std::string PrinterLink::Request(Command command) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (data_.access != PrinterAccess::kAllowed || data_.conn != PrinterConn::kOnline) {
        return PrinterModel::Sentence(data_, time(nullptr));
    }
    if (queued_ != Command::kNone || pending_ != Command::kNone) return "Máy in đang thực hiện lệnh trước.";
    if (command == Command::kPause && data_.state != PrintState::kPrinting) return "Không có bản in nào đang chạy.";
    if (command == Command::kResume && data_.state != PrintState::kPaused) return "Không có bản in nào đang tạm dừng.";
    if (command == Command::kCancel && !data_.Active()) return "Không có bản in nào để hủy.";
    queued_ = command;
    notice_.clear();
    return "";
}

PrinterLink::Command PrinterLink::Pending() {
    std::lock_guard<std::mutex> lock(mutex_);
    return queued_ != Command::kNone ? queued_ : pending_;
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
        Command command;
        bool scan, poll_now;
        int64_t interval;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            host = host_;
            command = queued_;
            scan = scan_request_;
            scan_request_ = false;
            poll_now = poll_now_;
            poll_now_ = false;
            interval = watching_ || pending_ != Command::kNone ? kPollWatching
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
        if (command != Command::kNone) {
            Send(host, command);
            poll_now = true;
        }
        const int64_t now = esp_timer_get_time();
        if (poll_now || now >= next_poll || now - last_poll >= interval) {
            Poll(host);
            last_poll = esp_timer_get_time();
            next_poll = last_poll + interval;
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
    if (parsed && next.Active()) {
        // The slicer's estimate, asked once per file.
        if (estimated_for_ != next.path) {
            std::string meta;
            const int code = Fetch("GET", base + "/server/files/metadata?filename=" + PrinterModel::UrlEncode(next.path),
                                   5000, 16384, &meta);
            if (code != 0) {
                estimated_for_ = next.path;
                estimated_s_ = code == 200 ? PrinterModel::ParseEstimated(meta) : 0;
            }
        }
        PrinterModel::ParseStatus(body, estimated_for_ == next.path ? estimated_s_ : 0, &next);
    } else if (!parsed) {
        next.conn = status == 401 || status == 403 ? PrinterConn::kDenied
                    : status != 0                  ? PrinterConn::kNotReady
                                                   : PrinterConn::kOffline;
    }
    // The last job: read when the printer comes back, after each print and until its record is closed.
    bool have_last = false;
    LastJob last;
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
        data_ = next;
    }

    if (pending_ != Command::kNone) {
        const bool done = data_.conn == PrinterConn::kOnline &&
                          ((pending_ == Command::kPause && data_.state != PrintState::kPrinting) ||
                           (pending_ == Command::kResume && data_.state != PrintState::kPaused) ||
                           (pending_ == Command::kCancel && !data_.Active()));
        if (done) {
            pending_ = Command::kNone;
        } else if (esp_timer_get_time() > pending_until_) {
            pending_ = Command::kNone;
            notice_ = "Máy in chưa xác nhận lệnh, hãy kiểm tra máy";
            notice_until_ = esp_timer_get_time() + 6 * kSecond;
        }
    }
}

void PrinterLink::Send(const std::string& host, Command command) {
    const char* path = command == Command::kPause    ? "/printer/print/pause"
                       : command == Command::kResume ? "/printer/print/resume"
                                                     : "/printer/print/cancel";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queued_ = Command::kNone;
        pending_ = command;
        pending_until_ = esp_timer_get_time() + kCommandWait;
    }
    // Moonraker answers only when the macro has finished. No answer in time is not a failure: Poll() looks at
    // what the printer really does.
    const int status = Fetch("POST", PrinterAddress::BaseUrl(host) + path, 8000, 0, nullptr);
    ESP_LOGI(TAG, "POST %s -> %d", path, status);
    if (status >= 400) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_ = Command::kNone;
        }
        SetNotice(status == 401 || status == 403 ? "Máy in không cho phép thiết bị này" : "Máy in từ chối lệnh");
    }
}

// Finished or failed: ring for a few seconds once the assistant is free. Silent at night, the line on the
// home screen stays until somebody touches it.
void PrinterLink::Announce() {
    std::string title, file;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ring_wanted_) return;
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle || Planner::GetInstance().Ringing()) return;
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

void PrinterLink::RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.printer.status",
        "Status of the user's 3D printer: progress, time left, layer, temperatures, and the last print (file, result, "
        "when it ended, how long it took), also after the printer was restarted. Use when the user asks about the 3D "
        "printer, e.g. 'may in toi dau roi', 'con bao lau in xong', 'ban in vua xong la gi', 'lan in truoc the nao'. "
        "Answer in 1-2 short sentences.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult { return PrinterModel::Sentence(GetInstance().Get(), time(nullptr)); });
    mcp.AddTool(
        "self.printer.control",
        "Pause or resume the 3D print. Only when the user clearly asks, e.g. 'tam dung in', 'in tiep di'. action is "
        "pause or resume. Cancelling a print is only possible on the screen.",
        PropertyList({Property("action", kPropertyTypeString)}), [](const PropertyList& p) -> ToolResult {
            const auto action = p["action"].value<std::string>();
            if (action != "pause" && action != "resume") {
                return std::unexpected(std::string("action must be pause or resume"));
            }
            const bool pause = action == "pause";
            const std::string why = GetInstance().Request(pause ? Command::kPause : Command::kResume);
            if (!why.empty()) return "Chưa gửi lệnh: " + why;
            PrinterView::Open();
            return std::string(pause ? "Đã gửi lệnh tạm dừng" : "Đã gửi lệnh in tiếp") +
                   " tới máy in, kết quả hiện trên màn hình.";
        });
    mcp.AddTool("self.printer.show",
                "Open the 3D printer page on the screen. Use when the user says 'mo man hinh may in', 'xem may in'.",
                PropertyList(), [](const PropertyList&) -> ToolResult {
                    PrinterView::Open();
                    return std::string("Đã mở màn hình máy in.");
                });
}
