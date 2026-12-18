#include "bt_speaker.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "board.h"
#include "bt_link_proto.h"
#include "bt_speaker_view.h"
#include "mcp_server.h"
#include "settings.h"

#define TAG "BtSpeaker"

namespace BtSpeaker {
namespace {

// The 4-pin "UART" header of the ES3C28P: pin 3 TXD0 (IO43), pin 4 RXD0 (IO44). The firmware console is on the
// USB Serial/JTAG port, so these pins are free. UART1 is routed to them through the GPIO matrix.
constexpr uart_port_t kUart = UART_NUM_1;
constexpr gpio_num_t kTxPin = GPIO_NUM_43;
constexpr gpio_num_t kRxPin = GPIO_NUM_44;
constexpr int64_t kAbsentUs = 6000000;  // the bridge sends a status every 2 s
constexpr const char* kNs = "btspk";
constexpr size_t kMaxFound = 12;

std::mutex g_mu;
Snapshot g_s;  // guarded by g_mu
std::function<void(bool)> g_on_output;
std::atomic<bool> g_stream{false};  // a speaker is linked: send it PCM
std::atomic<int64_t> g_last_heard{0};
bool g_output = false;    // link task only
bool g_tools = false;     // main task only
std::mutex g_tx_mu;

void Send(uint8_t type, const uint8_t* payload, size_t len) {
    if (len > BTL_MAX_PAYLOAD) return;
    uint8_t head[5] = {BTL_SYNC0, BTL_SYNC1, type, static_cast<uint8_t>(len & 0xFF), static_cast<uint8_t>(len >> 8)};
    uint8_t check = head[2] ^ head[3] ^ head[4];
    for (size_t i = 0; i < len; i++) check ^= payload[i];
    std::lock_guard<std::mutex> lock(g_tx_mu);
    uart_write_bytes(kUart, head, sizeof(head));
    if (len) uart_write_bytes(kUart, payload, len);
    uart_write_bytes(kUart, &check, 1);
}

// Lower case ASCII, letters and digits only: "JBL Flip 5" and "jbl flip5" match.
std::string Fold(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    }
    return out;
}

void RegisterTools();

// Main task: the first time a bridge answers on this board, add the voice tools and tell the server to read the
// tool list again (same as the 3D printer tools).
void OnSeen() {
    {
        Settings settings(kNs, true);
        if (!settings.GetBool("seen", false)) settings.SetBool("seen", true);
    }
    if (g_tools) return;
    RegisterTools();
    Application::GetInstance().SendMcpMessage(R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})");
}

void SetOutput(bool on) {
    g_stream = on;
    if (on == g_output) return;
    g_output = on;
    ESP_LOGI(TAG, "sound %s", on ? "to the Bluetooth speaker" : "back on the board");
    if (g_on_output) g_on_output(on);
}

void OnStatus(const uint8_t* p, size_t len) {
    if (len < 10) return;
    const bool first = g_last_heard.load() == 0;
    g_last_heard = esp_timer_get_time();
    Conn conn = Conn::kIdle;
    switch (p[1]) {
        case BTL_CONN_CONNECTING: conn = Conn::kConnecting; break;
        case BTL_CONN_CONNECTED: conn = Conn::kConnected; break;
        case BTL_CONN_PLAYING: conn = Conn::kPlaying; break;
        default: break;
    }
    {
        std::lock_guard<std::mutex> lock(g_mu);
        Snapshot next = g_s;
        next.conn = conn;
        next.scanning = p[2] != 0;
        next.has_peer = p[3] != 0;
        std::copy(p + 4, p + 10, next.peer.begin());
        next.peer_name.assign(reinterpret_cast<const char*>(p + 10), len - 10);
        const bool changed = next.conn != g_s.conn || next.scanning != g_s.scanning || next.has_peer != g_s.has_peer ||
                             next.peer != g_s.peer || next.peer_name != g_s.peer_name;
        if (changed) {
            next.version = g_s.version + 1;
            g_s = std::move(next);
        }
    }
    SetOutput(conn == Conn::kConnected || conn == Conn::kPlaying);
    if (first) {
        ESP_LOGI(TAG, "bridge found (protocol %d)", p[0]);
        Application::GetInstance().Schedule([]() { OnSeen(); });
    }
}

void OnFound(const uint8_t* p, size_t len) {
    if (len < 7) return;
    Found f;
    std::copy(p, p + 6, f.bda.begin());
    f.rssi = static_cast<int8_t>(p[6]);
    f.name.assign(reinterpret_cast<const char*>(p + 7), len - 7);
    std::lock_guard<std::mutex> lock(g_mu);
    auto it = std::find_if(g_s.found.begin(), g_s.found.end(), [&](const Found& x) { return x.bda == f.bda; });
    if (it != g_s.found.end()) {
        if (!f.name.empty()) it->name = f.name;
        it->rssi = f.rssi;
    } else if (g_s.found.size() < kMaxFound) {
        g_s.found.push_back(f);
    }
    std::stable_sort(g_s.found.begin(), g_s.found.end(), [](const Found& a, const Found& b) { return a.rssi > b.rssi; });
    g_s.version++;
}

void OnFrame(uint8_t type, const uint8_t* p, size_t len) {
    switch (type) {
        case BTL_STATUS:
            OnStatus(p, len);
            break;
        case BTL_FOUND:
            OnFound(p, len);
            break;
        case BTL_SCAN_DONE: {
            std::lock_guard<std::mutex> lock(g_mu);
            if (g_s.scanning) {
                g_s.scanning = false;
                g_s.version++;
            }
            break;
        }
        default:
            break;
    }
}

void LinkTask(void*) {
    uint8_t payload[256];
    uint8_t buf[256];
    int stage = 0;
    uint8_t type = 0, check = 0;
    size_t len = 0, pos = 0;
    Send(BTL_HELLO, nullptr, 0);
    for (;;) {
        const int n = uart_read_bytes(kUart, buf, sizeof(buf), pdMS_TO_TICKS(200));
        for (int i = 0; i < n; i++) {
            const uint8_t b = buf[i];
            switch (stage) {
                case 0:
                    if (b == BTL_SYNC0) stage = 1;
                    break;
                case 1:
                    stage = b == BTL_SYNC1 ? 2 : (b == BTL_SYNC0 ? 1 : 0);
                    break;
                case 2:
                    type = check = b;
                    stage = 3;
                    break;
                case 3:
                    len = b;
                    check ^= b;
                    stage = 4;
                    break;
                case 4:
                    len |= static_cast<size_t>(b) << 8;
                    check ^= b;
                    pos = 0;
                    stage = len > sizeof(payload) ? 0 : (len ? 5 : 6);
                    break;
                case 5:
                    payload[pos++] = b;
                    check ^= b;
                    if (pos == len) stage = 6;
                    break;
                default:
                    if (b == check) OnFrame(type, payload, len);
                    stage = 0;
                    break;
            }
        }
        // Unplugged (or powered off): forget its state and give the sound back to the board's speaker.
        const int64_t heard = g_last_heard.load();
        if (heard && esp_timer_get_time() - heard > kAbsentUs) {
            {
                std::lock_guard<std::mutex> lock(g_mu);
                if (g_s.conn != Conn::kAbsent) {
                    g_s.conn = Conn::kAbsent;
                    g_s.scanning = false;
                    g_s.version++;
                }
            }
            SetOutput(false);
        }
    }
}

std::string ConnWord(const Snapshot& s) {
    const std::string name = Label(s.peer_name, s.peer);
    switch (s.conn) {
        case Conn::kAbsent: return "Mạch loa Bluetooth chưa cắm hoặc chưa có điện.";
        case Conn::kConnecting: return "Đang kết nối loa " + name + ".";
        case Conn::kConnected:
        case Conn::kPlaying: return "Đang phát qua loa Bluetooth " + name + ".";
        default:
            return s.has_peer ? "Chưa nối loa. Loa đã nhớ là " + name + ", bật loa lên là tự nối."
                              : "Chưa nối loa Bluetooth nào.";
    }
}

std::string FoundList(const Snapshot& s) {
    std::string list;
    for (size_t i = 0; i < s.found.size() && i < 6; i++) {
        if (!list.empty()) list += ", ";
        list += std::to_string(i + 1) + ". " + Label(s.found[i].name, s.found[i].bda);
    }
    return list;
}

void RegisterTools() {
    g_tools = true;
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.bt_speaker.scan",
        "Look for Bluetooth speakers (loa Bluetooth, soundbar, headphones) to play BonBox's sound on. Use for 'tim loa "
        "bluetooth', 'ket noi loa bluetooth' when the user did not say which speaker, or for 'mo trang loa bluetooth'. "
        "The list fills in on the screen within about 10 seconds; the user picks one on the screen or says its name "
        "(then call self.bt_speaker.connect). Remind the user to put the speaker in pairing mode. Do not use "
        "self.bluetooth.scan for speakers.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            const Snapshot s = Get();
            BtSpeakerView::Open();
            if (s.conn == Conn::kAbsent) return ConnWord(s);
            Scan(10);
            return std::string("Đang tìm loa Bluetooth khoảng 10 giây, danh sách hiện trên màn hình. ") + ConnWord(s);
        });
    mcp.AddTool(
        "self.bt_speaker.connect",
        "Play BonBox's sound on a Bluetooth speaker. name: the speaker name the user said (part of it is enough, e.g. "
        "'JBL', 'LG'), or its number in the list on the screen ('1'). Leave it empty for the speaker used last time. "
        "If no speaker matches, the result lists what was found; call self.bt_speaker.scan when nothing was searched yet.",
        PropertyList({Property("name", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& p) -> ToolResult {
            const Snapshot s = Get();
            if (s.conn == Conn::kAbsent) return ConnWord(s);
            const std::string want = Fold(p["name"].value<std::string>());
            BtSpeakerView::Open();
            if (want.empty()) {
                if (!s.has_peer) return std::string("Chưa có loa nào được nhớ. Hãy tìm loa trước.");
                Found f;
                f.bda = s.peer;
                f.name = s.peer_name;
                Connect(f);
                return "Đang kết nối lại loa " + Label(s.peer_name, s.peer) + ".";
            }
            const Found* hit = nullptr;
            if (want.size() <= 2 && std::all_of(want.begin(), want.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                const size_t idx = static_cast<size_t>(std::atoi(want.c_str()));
                if (idx >= 1 && idx <= s.found.size()) hit = &s.found[idx - 1];
            }
            for (const auto& f : s.found) {
                if (!hit && !f.name.empty() && Fold(f.name).find(want) != std::string::npos) hit = &f;
            }
            if (!hit && s.has_peer && Fold(s.peer_name).find(want) != std::string::npos) {
                Found f;
                f.bda = s.peer;
                f.name = s.peer_name;
                Connect(f);
                return "Đang kết nối lại loa " + Label(s.peer_name, s.peer) + ".";
            }
            if (!hit) {
                if (s.found.empty()) {
                    Scan(10);
                    return std::string("Chưa tìm thấy loa đó, đang tìm loa Bluetooth khoảng 10 giây. Nhắc người dùng bật "
                                       "chế độ ghép nối trên loa rồi nói lại tên loa.");
                }
                return "Không thấy loa tên đó. Các loa tìm được: " + FoundList(s) + ".";
            }
            Connect(*hit);
            return "Đang kết nối loa " + Label(hit->name, hit->bda) +
                   ", kết quả hiện trên màn hình. Nếu loa đòi ghép nối, bấm nút ghép nối trên loa.";
        });
    mcp.AddTool(
        "self.bt_speaker.disconnect",
        "Stop playing on the Bluetooth speaker and use BonBox's own speaker again ('ngat loa bluetooth', 'phat ra loa "
        "cua may'). forget=true only when the user asks to forget or remove the speaker ('quen loa', 'xoa loa'); a "
        "forgotten speaker no longer reconnects when it is turned on.",
        PropertyList({Property("forget", kPropertyTypeBoolean, false)}),
        [](const PropertyList& p) -> ToolResult {
            const Snapshot s = Get();
            if (s.conn == Conn::kAbsent) return ConnWord(s);
            const bool forget = p["forget"].value<bool>();
            Disconnect(forget);
            return std::string(forget ? "Đã ngắt và quên loa Bluetooth." : "Đã ngắt loa Bluetooth.") +
                   " Âm thanh phát ra loa của BonBox.";
        });
    mcp.AddTool(
        "self.bt_speaker.status",
        "Which Bluetooth speaker BonBox is playing on, and the speakers found by the last search. Use for 'dang noi "
        "loa nao', 'loa bluetooth sao roi'.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            const Snapshot s = Get();
            std::string text = ConnWord(s);
            if (s.scanning) text += " Đang tìm loa.";
            if (!s.found.empty()) text += " Loa tìm được: " + FoundList(s) + ".";
            return text;
        });
}

}  // namespace

void Start(std::function<void(bool)> on_output) {
    g_on_output = std::move(on_output);
    uart_config_t cfg = {};
    cfg.baud_rate = BTL_BAUD;
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;
    // TX buffer: 0.3 s of 24 kHz PCM, so writes from the audio task never wait.
    if (uart_driver_install(kUart, 1024, 16384, 0, nullptr, 0) != ESP_OK) {
        ESP_LOGW(TAG, "UART not available, Bluetooth speaker bridge disabled");
        return;
    }
    uart_param_config(kUart, &cfg);
    uart_set_pin(kUart, kTxPin, kRxPin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gpio_pullup_en(kRxPin);  // nothing plugged in: keep the line quiet
    {
        Settings settings(kNs, false);
        if (settings.GetBool("seen", false)) RegisterTools();  // a bridge was used here before: tools from boot
    }
    xTaskCreate(LinkTask, "btspk", 4096, nullptr, 4, nullptr);
}

void FeedPcm(const std::vector<int16_t>& pcm) {
    if (!g_stream.load() || pcm.empty()) return;
    // The board's volume is set in the codec chip, after this point: apply it here so the volume commands still
    // work on the Bluetooth speaker (square law, close to how the volume steps sound on the board).
    const int vol = std::clamp(Board::GetInstance().GetAudioCodec()->output_volume(), 0, 100);
    const int32_t gain = vol * vol * 32767 / 10000;
    static uint8_t frame[BTL_MAX_PAYLOAD];  // audio output task only
    const int rate = Board::GetInstance().GetAudioCodec()->output_sample_rate();
    constexpr size_t kChunk = (BTL_MAX_PAYLOAD - 2) / 2;
    for (size_t at = 0; at < pcm.size(); at += kChunk) {
        const size_t n = std::min(kChunk, pcm.size() - at);
        frame[0] = rate & 0xFF;
        frame[1] = (rate >> 8) & 0xFF;
        for (size_t i = 0; i < n; i++) {
            const int16_t v = static_cast<int16_t>((static_cast<int32_t>(pcm[at + i]) * gain) >> 15);
            frame[2 + 2 * i] = v & 0xFF;
            frame[3 + 2 * i] = (v >> 8) & 0xFF;
        }
        Send(BTL_PCM, frame, 2 + 2 * n);
    }
}

Snapshot Get() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_s;
}

void Scan(int seconds) {
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_s.found.clear();
        g_s.scanning = true;
        g_s.version++;
    }
    const uint8_t s = static_cast<uint8_t>(std::clamp(seconds, 1, 30));
    Send(BTL_SCAN, &s, 1);
}

void Connect(const Found& speaker) {
    uint8_t p[6 + 63];
    std::copy(speaker.bda.begin(), speaker.bda.end(), p);
    const size_t n = std::min<size_t>(speaker.name.size(), 63);
    memcpy(p + 6, speaker.name.data(), n);
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_s.conn == Conn::kIdle) {
            g_s.conn = Conn::kConnecting;
            g_s.version++;
        }
    }
    Send(BTL_CONNECT, p, 6 + n);
}

void Disconnect(bool forget) { Send(forget ? BTL_FORGET : BTL_DISCONNECT, nullptr, 0); }

std::string Label(const std::string& name, const std::array<uint8_t, 6>& bda) {
    if (!name.empty()) return name;
    char buf[24];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
    return buf;
}

}  // namespace BtSpeaker
