#include "bontivi.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_jpeg_dec.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "application.h"
#include "config.h"
#include "mcp_server.h"
#include "media_player.h"

#define TAG "BonTivi"

LV_FONT_DECLARE(qd_t12);
LV_FONT_DECLARE(qd_t16);
LV_FONT_DECLARE(qd_b20);

namespace {

constexpr const char* kPageUrl = "tivi.bonion.cloud";
constexpr int kMaxW = 320, kMaxH = 240;
constexpr size_t kMaxMessage = 96 * 1024;   // one JPEG frame; the page stays far below this
constexpr size_t kMaxVideo = 24;            // ~2 s of frames waiting for their time
constexpr size_t kMaxAudio = 50;            // 3 s of 60 ms packets
constexpr int64_t kDelayMs = 300;           // jitter buffer: everything plays this long after it arrives
constexpr int64_t kAudioOutMs = 150;        // decode queue + I2S: frames wait this much more to match the sound
constexpr int64_t kLateMs = 400;            // a packet this late moves the clock (Wi-Fi stalled)
constexpr int64_t kAheadMs = 1500;          // a packet due this far in the future: the clock is wrong, restart it
// Delay only ever grew (a start-up burst or a Wi-Fi stall moves the clock later, nothing moved it back), and
// the board could end up 1.4 s behind the computer. Every kTrimEveryMs the clock is pulled back to the fastest
// packet of that window plus kTrimKeepMs when it is more than kTrimMs behind it.
constexpr int64_t kTrimEveryMs = 4000;
constexpr int64_t kTrimMs = 200;
constexpr int64_t kTrimKeepMs = 40;
constexpr int64_t kAudioDropMs = 120;       // sound this far past its time is dropped, so the speaker catches up
constexpr int kStatsEveryMs = 2000;
constexpr int kWakeEveryMs = 10000;
constexpr int kStopButtonMs = 3000;

enum Mode { kClosed = 0, kWaiting = 1, kPlaying = 2 };

struct Frame {
    uint32_t pts;
    uint8_t* data;   // PSRAM, whole message (8-byte header first)
    size_t len;
};

// ---- shared state --------------------------------------------------------------------------------
std::atomic<int> g_mode{kClosed};
std::atomic<bool> g_open_req{false}, g_close_req{false};
// The worker task only exists while BonTivi is open: its 8 KB stack is internal RAM, which this board is short of.
std::atomic<bool> g_task_alive{false};
std::atomic<bool> g_voice_open{false};       // opened by voice: close the chat after the reply
std::atomic<int> g_closed_fd{-1};            // socket closed by the server (page gone)
std::function<void()> g_wake;
bool g_touch = true;

httpd_handle_t g_server = nullptr;           // started / stopped only by the worker task

std::mutex g_mu;                             // everything below up to the decoder
int g_client_fd = -1;
std::deque<Frame> g_video;
std::deque<std::unique_ptr<AudioStreamPacket>> g_audio;
bool g_clock_set = false;
int64_t g_base = 0;                          // local ms when the sender's pts 0 happened
int64_t g_win_min = INT64_MAX;               // smallest (arrival - pts) in this window: the fastest packet
int64_t g_win_start = 0;
std::atomic<uint32_t> g_frames_in{0}, g_frames_shown{0}, g_frames_dropped{0};   // several tasks count

// Decoder output, double buffered: the worker writes the back buffer, the LVGL timer swaps.
uint8_t* g_buf[2] = {nullptr, nullptr};
lv_image_dsc_t g_dsc[2];
int g_front = 0;
std::atomic<bool> g_frame_ready{false};
int g_back_w = 0, g_back_h = 0;

int64_t NowMs() { return esp_timer_get_time() / 1000; }

std::string BoardIp() {
    esp_netif_ip_info_t ip = {};
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) return "";
    char buf[16];
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
    return buf;
}

void FreeQueues() {   // g_mu held
    for (auto& f : g_video) heap_caps_free(f.data);
    g_video.clear();
    g_audio.clear();
    g_clock_set = false;
}

// ---- sending to the page -------------------------------------------------------------------------
struct SendJob {
    int fd;
    std::string text;
    bool close;
};

void SendJobRun(void* arg) {
    std::unique_ptr<SendJob> job(static_cast<SendJob*>(arg));
    if (!g_server) return;
    httpd_ws_frame_t f = {};
    f.type = HTTPD_WS_TYPE_TEXT;
    f.payload = reinterpret_cast<uint8_t*>(job->text.data());
    f.len = job->text.size();
    f.final = true;
    httpd_ws_send_frame_async(g_server, job->fd, &f);
    if (job->close) httpd_sess_trigger_close(g_server, job->fd);
}

std::string Json(const char* type, const std::string& msg) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "t", type);
    if (!msg.empty()) cJSON_AddStringToObject(o, "msg", msg.c_str());
    char* s = cJSON_PrintUnformatted(o);
    std::string out = s ? s : "";
    cJSON_free(s);
    cJSON_Delete(o);
    return out;
}

void SendText(httpd_req_t* req, const std::string& text) {   // from the server task, inside a handler
    httpd_ws_frame_t f = {};
    f.type = HTTPD_WS_TYPE_TEXT;
    f.payload = reinterpret_cast<uint8_t*>(const_cast<char*>(text.data()));
    f.len = text.size();
    f.final = true;
    httpd_ws_send_frame(req, &f);
}

void QueueSend(int fd, const std::string& text, bool close) {   // from any task
    if (!g_server || fd < 0) return;
    auto* job = new SendJob{fd, text, close};
    if (httpd_queue_work(g_server, SendJobRun, job) != ESP_OK) delete job;
}

// Ends the current session (page told why) and goes back to the waiting page.
void EndSession(const std::string& why) {
    int fd;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        fd = g_client_fd;
        g_client_fd = -1;
        FreeQueues();
    }
    if (fd >= 0) {
        ESP_LOGI(TAG, "Session ended: %s (in %lu, shown %lu, dropped %lu)", why.c_str(), (unsigned long)g_frames_in.load(),
                 (unsigned long)g_frames_shown.load(), (unsigned long)g_frames_dropped.load());
        if (!why.empty()) QueueSend(fd, Json("stop", why), true);
        Application::GetInstance().GetAudioService().ResetDecoder();
    }
    int expected = kPlaying;
    g_mode.compare_exchange_strong(expected, kWaiting);
}

// ---- WebSocket server ----------------------------------------------------------------------------
void OnHello(httpd_req_t* req, int fd) {
    auto& app = Application::GetInstance();
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_client_fd >= 0 && g_client_fd != fd) {
            SendText(req, Json("busy", "BonBox đang chiếu từ một máy khác."));
            return;
        }
    }
    if (app.GetDeviceState() != kDeviceStateIdle) {
        SendText(req, Json("busy", "BonBox đang trò chuyện. Chờ một chút rồi bấm Bắt đầu chiếu lại."));
        return;
    }
    if (MediaPlayer::GetInstance().IsActive()) MediaPlayer::GetInstance().Stop();
    {
        std::lock_guard<std::mutex> lock(g_mu);
        FreeQueues();
        g_client_fd = fd;
        g_frames_in = 0;
        g_frames_shown = 0;
        g_frames_dropped = 0;
    }
    g_voice_open = false;
    g_mode = kPlaying;
    ESP_LOGI(TAG, "Playing from socket %d", fd);
    SendText(req, Json("ok", ""));
}

void OnText(httpd_req_t* req, int fd, const char* text) {
    cJSON* root = cJSON_Parse(text);
    if (!root) return;
    const cJSON* t = cJSON_GetObjectItem(root, "t");
    if (cJSON_IsString(t)) {
        if (strcmp(t->valuestring, "hello") == 0) {
            const cJSON* ar = cJSON_GetObjectItem(root, "ar");
            const cJSON* fd_ms = cJSON_GetObjectItem(root, "fd");
            if ((cJSON_IsNumber(ar) && ar->valueint != 24000) || (cJSON_IsNumber(fd_ms) && fd_ms->valueint != 60)) {
                SendText(req, Json("busy", "Trang BonTivi này không hợp với BonBox. Hãy tải lại trang."));
            } else {
                OnHello(req, fd);
            }
        } else if (strcmp(t->valuestring, "stop") == 0) {
            bool mine;
            {
                std::lock_guard<std::mutex> lock(g_mu);
                mine = fd == g_client_fd;
            }
            if (mine) EndSession("");
        }
    }
    cJSON_Delete(root);
}

void OnBinary(int fd, uint8_t* data, size_t len) {   // takes data
    if (len < 9) {
        heap_caps_free(data);
        return;
    }
    const uint8_t kind = data[0];
    uint32_t pts;
    memcpy(&pts, data + 4, 4);   // little-endian, like the ESP32
    const int64_t now = NowMs();

    std::lock_guard<std::mutex> lock(g_mu);
    if (fd != g_client_fd || g_mode.load() != kPlaying) {
        heap_caps_free(data);
        return;
    }
    const int64_t arrival = now - pts;
    if (!g_clock_set) {
        g_base = arrival;
        g_clock_set = true;
        g_win_min = INT64_MAX;
        g_win_start = now;
    } else {
        const int64_t late = now - (g_base + pts + kDelayMs);
        if (late > kLateMs) {
            g_base += late;
            g_win_min = INT64_MAX;
            g_win_start = now;
            ESP_LOGW(TAG, "Stream %lld ms late, moving the clock", (long long)late);
        } else if (-late > kAheadMs) {
            // Would wait seconds: the picture would freeze. Start the clock again from this packet.
            ESP_LOGW(TAG, "Packet %lld ms ahead, restarting the clock", (long long)-late);
            g_base = arrival;
            g_win_min = INT64_MAX;
            g_win_start = now;
        } else {
            if (arrival < g_win_min) g_win_min = arrival;
            if (now - g_win_start >= kTrimEveryMs) {
                const int64_t extra = g_base - g_win_min;
                if (extra > kTrimMs) {
                    g_base = g_win_min + kTrimKeepMs;
                    ESP_LOGI(TAG, "Delay trimmed by %lld ms", (long long)(extra - kTrimKeepMs));
                }
                g_win_min = INT64_MAX;
                g_win_start = now;
            }
        }
    }
    if (kind == 1) {
        g_frames_in++;
        if (g_video.size() >= kMaxVideo) {
            heap_caps_free(g_video.front().data);
            g_video.pop_front();
            g_frames_dropped++;
        }
        g_video.push_back({pts, data, len});
        return;
    }
    if (kind == 2) {
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = 24000;
        packet->frame_duration = 60;
        packet->timestamp = pts;
        packet->payload.assign(data + 8, data + len);
        if (g_audio.size() >= kMaxAudio) g_audio.pop_front();
        g_audio.push_back(std::move(packet));
    }
    heap_caps_free(data);
}

esp_err_t OnWs(httpd_req_t* req) {
    if (req->method == HTTP_GET) {
        ESP_LOGI(TAG, "Page connected");
        return ESP_OK;
    }
    httpd_ws_frame_t f = {};
    esp_err_t err = httpd_ws_recv_frame(req, &f, 0);
    if (err != ESP_OK) return err;
    if (f.len > kMaxMessage) {
        ESP_LOGW(TAG, "Message too big (%u)", (unsigned)f.len);
        return ESP_FAIL;   // closes the socket
    }
    if (f.len == 0) return ESP_OK;
    const int fd = httpd_req_to_sockfd(req);

    if (f.type == HTTPD_WS_TYPE_TEXT) {
        if (f.len > 1024) return ESP_FAIL;
        char text[1025];
        f.payload = reinterpret_cast<uint8_t*>(text);
        err = httpd_ws_recv_frame(req, &f, f.len);
        if (err != ESP_OK) return err;
        text[f.len] = '\0';
        OnText(req, fd, text);
        return ESP_OK;
    }
    if (f.type != HTTPD_WS_TYPE_BINARY) return ESP_OK;

    auto* data = static_cast<uint8_t*>(heap_caps_malloc(f.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!data) return ESP_ERR_NO_MEM;
    f.payload = data;
    err = httpd_ws_recv_frame(req, &f, f.len);
    if (err != ESP_OK) {
        heap_caps_free(data);
        return err;
    }
    OnBinary(fd, data, f.len);
    return ESP_OK;
}

void OnSocketClose(httpd_handle_t, int fd) {
    bool mine;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        mine = fd == g_client_fd;
    }
    if (mine) g_closed_fd = fd;
    close(fd);
}

bool StartServer() {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = BonTivi::kPort;
    config.ctrl_port = 32770;          // the printer page's server keeps the default one
    config.max_open_sockets = 2;
    config.max_uri_handlers = 1;
    config.lru_purge_enable = true;
    config.stack_size = 6144;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 3;
    config.close_fn = OnSocketClose;
    if (httpd_start(&g_server, &config) != ESP_OK) {
        g_server = nullptr;
        ESP_LOGE(TAG, "Cannot start the server on port %d", BonTivi::kPort);
        return false;
    }
    httpd_uri_t ws = {};
    ws.uri = "/bontivi";
    ws.method = HTTP_GET;
    ws.handler = OnWs;
    ws.is_websocket = true;
    if (httpd_register_uri_handler(g_server, &ws) != ESP_OK) {
        httpd_stop(g_server);
        g_server = nullptr;
        return false;
    }
    ESP_LOGI(TAG, "Waiting on ws://%s:%d/bontivi", BoardIp().c_str(), BonTivi::kPort);
    return true;
}

// ---- decoding and pacing (worker task) -----------------------------------------------------------
bool Decode(const Frame& f) {
    const int back = 1 - g_front;
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.rotate = JPEG_ROTATE_0D;
    jpeg_dec_handle_t dec = nullptr;
    if (jpeg_dec_open(&config, &dec) != JPEG_ERR_OK) return false;
    jpeg_dec_io_t io = {};
    jpeg_dec_header_info_t info = {};
    io.inbuf = f.data + 8;
    io.inbuf_len = static_cast<int>(f.len - 8);
    bool ok = jpeg_dec_parse_header(dec, &io, &info) == JPEG_ERR_OK && info.width > 0 && info.height > 0 &&
              info.width <= kMaxW && info.height <= kMaxH;
    if (ok) {
        io.outbuf = g_buf[back];
        ok = jpeg_dec_process(dec, &io) == JPEG_ERR_OK;
    }
    jpeg_dec_close(dec);
    if (!ok) {
        ESP_LOGW(TAG, "Bad frame (%u bytes)", (unsigned)f.len);
        return false;
    }
    g_back_w = info.width;
    g_back_h = info.height;
    return true;
}

void Pump() {
    auto& audio = Application::GetInstance().GetAudioService();
    const int64_t now = NowMs();
    Frame due = {0, nullptr, 0};
    for (;;) {
        std::unique_ptr<AudioStreamPacket> packet;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            if (!g_clock_set) return;
            if (!g_audio.empty() && now >= g_base + g_audio.front()->timestamp + kDelayMs) {
                packet = std::move(g_audio.front());
                g_audio.pop_front();
                // Queued sound plays in order whatever its time, so a late packet would keep the delay.
                if (now > g_base + packet->timestamp + kDelayMs + kAudioDropMs) continue;
            } else {
                // The newest frame whose time has come; older ones are dropped.
                while (!g_video.empty() && now >= g_base + g_video.front().pts + kDelayMs + kAudioOutMs) {
                    if (due.data) {
                        heap_caps_free(due.data);
                        g_frames_dropped++;
                    }
                    due = g_video.front();
                    g_video.pop_front();
                }
                break;
            }
        }
        audio.PushPacketToDecodeQueue(std::move(packet), false);   // never blocks; a full queue drops it
    }
    if (!due.data) return;
    if (!g_frame_ready.load() && Decode(due)) {
        g_frame_ready = true;
        g_frames_shown++;
    } else {
        g_frames_dropped++;
    }
    heap_caps_free(due.data);
}

// Opened by voice: the assistant first says its reply, then the chat is closed so the page can show.
void CloseChatAfterReply(int& ticks, bool& saw_speaking, bool& toggled) {
    auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    if (state == kDeviceStateIdle || ++ticks > 1000) {   // 50 ms ticks: ~50 s at most
        g_voice_open = false;
        return;
    }
    if (state == kDeviceStateSpeaking) {
        saw_speaking = true;
    } else if (state == kDeviceStateListening && !toggled && (saw_speaking || ticks >= 160)) {
        toggled = true;
        app.ToggleChatState();
    }
}

void DoOpen() {
    if (g_mode.load() != kClosed) return;
    if (!g_buf[0]) {
        for (auto& b : g_buf) {
            b = static_cast<uint8_t*>(heap_caps_aligned_calloc(16, 1, kMaxW * kMaxH * 2, MALLOC_CAP_SPIRAM));
        }
        if (!g_buf[0] || !g_buf[1]) {
            ESP_LOGE(TAG, "No memory for the picture");
            return;
        }
    }
    if (!StartServer()) return;
    g_mode = kWaiting;
}

void DoClose() {
    if (g_mode.load() == kClosed) return;
    EndSession("BonTivi đã đóng trên BonBox.");
    g_mode = kClosed;
    vTaskDelay(pdMS_TO_TICKS(100));   // let the goodbye go out
    if (g_server) {
        httpd_stop(g_server);
        g_server = nullptr;
    }
    g_voice_open = false;
    ESP_LOGI(TAG, "Closed");
}

// Every 2 s while playing: what the board really shows, for the page's numbers.
void SendStats(int64_t now, int64_t& last, uint32_t& last_shown) {
    if (now - last < kStatsEveryMs) return;
    const int64_t dt = last ? now - last : kStatsEveryMs;
    last = now;
    int fd;
    size_t vq, aq;
    int64_t ahead = 0;
    uint32_t shown, dropped;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        fd = g_client_fd;
        vq = g_video.size();
        aq = g_audio.size();
        if (g_clock_set && !g_video.empty()) ahead = g_base + g_video.back().pts + kDelayMs + kAudioOutMs - now;
        shown = g_frames_shown.load();
        dropped = g_frames_dropped.exchange(0);
    }
    if (fd < 0) return;
    if (shown < last_shown) last_shown = 0;   // a new session started counting again
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"t\":\"st\",\"fps\":%.1f,\"drop\":%lu,\"vq\":%u,\"aq\":%u,\"ahead\":%lld}",
             (shown - last_shown) * 1000.0 / dt, (unsigned long)dropped, (unsigned)vq, (unsigned)aq, (long long)ahead);
    ESP_LOGI(TAG, "%s", buf);
    last_shown = shown;
    QueueSend(fd, buf, false);
}

void Worker(void*) {
    int64_t last_wake = 0, last_stats = 0;
    uint32_t last_shown = 0;
    int chat_ticks = 0;
    bool saw_speaking = false, toggled = false;
    for (;;) {
        if (g_open_req.exchange(false)) {
            DoOpen();
            chat_ticks = 0;
            saw_speaking = toggled = false;
        }
        if (g_close_req.exchange(false)) DoClose();

        const int mode = g_mode.load();
        if (mode == kClosed) {
            g_task_alive = false;
            // An Open() that came in just now saw the task alive and did not start a new one: keep going.
            if (g_open_req.load() && !g_task_alive.exchange(true)) continue;
            ESP_LOGI(TAG, "Worker stopped");
            vTaskDelete(nullptr);
        }
        if (g_voice_open.load()) CloseChatAfterReply(chat_ticks, saw_speaking, toggled);
        if (g_closed_fd.exchange(-1) >= 0) EndSession("");

        if (mode == kPlaying) {
            if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                EndSession("BonBox đang trò chuyện. Bấm Bắt đầu chiếu để xem tiếp.");
            } else {
                Pump();
                const int64_t now = NowMs();
                SendStats(now, last_stats, last_shown);
                if (g_wake && now - last_wake > kWakeEveryMs) {
                    last_wake = now;
                    g_wake();
                }
            }
            // At least one tick: with the 100 Hz tick pdMS_TO_TICKS(5) is 0, and this task would never let
            // the LVGL task (lower priority, same core) draw: black screen and a watchdog warning.
            vTaskDelay(1);
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

// ---- screen (LVGL timer, lock held) --------------------------------------------------------------
lv_obj_t* g_root = nullptr;
lv_obj_t* g_wait = nullptr;
lv_obj_t* g_img = nullptr;
lv_obj_t* g_ip = nullptr;
lv_obj_t* g_stop_btn = nullptr;
int g_shown_mode = -1;
std::string g_shown_ip = "-";
uint32_t g_stop_until = 0;

lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h, int radius, uint32_t color) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t* Text(lv_obj_t* parent, int x, int y, int w, const lv_font_t* font, uint32_t color, const char* text) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, w);
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, text);
    return l;
}

void OnCloseClicked(lv_event_t*) { BonTivi::Close(); }

void OnRootClicked(lv_event_t*) {
    if (g_mode.load() == kPlaying && g_stop_btn) {
        lv_obj_remove_flag(g_stop_btn, LV_OBJ_FLAG_HIDDEN);
        g_stop_until = lv_tick_get() + kStopButtonMs;
    }
}

lv_obj_t* MakeButton(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color, const char* text) {
    lv_obj_t* b = Box(parent, x, y, w, h, 10, color);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, OnCloseClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_t* l = Text(b, 0, 0, w, &qd_t16, 0xFFFFFF, text);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
    return b;
}

void Build() {
    g_root = Box(lv_screen_active(), 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, 0x000000);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_CLICKABLE);   // touches must not reach the home screen below
    lv_obj_add_event_cb(g_root, OnRootClicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    g_img = lv_image_create(g_root);
    lv_obj_center(g_img);
    lv_obj_add_flag(g_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_img, LV_OBJ_FLAG_CLICKABLE);

    g_wait = Box(g_root, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, 0x0B3B36);
    Text(g_wait, 0, 14, DISPLAY_WIDTH, &qd_b20, 0xFFFFFF, "BonTivi");
    Text(g_wait, 10, 42, DISPLAY_WIDTH - 20, &qd_t12, 0x9FD9CF, "Xem mọi thứ trên màn hình chatbot");
    Text(g_wait, 10, 72, DISPLAY_WIDTH - 20, &qd_t16, 0xFFFFFF, "Trên máy tính, mở Chrome và vào:");
    Text(g_wait, 10, 96, DISPLAY_WIDTH - 20, &qd_b20, 0xFFD54F, kPageUrl);
    Text(g_wait, 10, 130, DISPLAY_WIDTH - 20, &qd_t16, 0xFFFFFF, "Nhập địa chỉ BonBox:");
    g_ip = Text(g_wait, 10, 154, DISPLAY_WIDTH - 20, &qd_b20, 0xFFD54F, "");
    if (g_touch) {
        MakeButton(g_wait, (DISPLAY_WIDTH - 110) / 2, 192, 110, 38, 0x1F6F66, "Đóng");
    } else {
        Text(g_wait, 10, 206, DISPLAY_WIDTH - 20, &qd_t12, 0x9FD9CF, "Bấm BOOT để đóng");
    }

    g_stop_btn = MakeButton(g_root, DISPLAY_WIDTH - 104, DISPLAY_HEIGHT - 48, 96, 40, 0xC62828, "Dừng xem");
    lv_obj_add_flag(g_stop_btn, LV_OBJ_FLAG_HIDDEN);

    for (auto& d : g_dsc) {
        memset(&d, 0, sizeof(d));
        d.header.magic = LV_IMAGE_HEADER_MAGIC;
        d.header.cf = LV_COLOR_FORMAT_RGB565;
    }
}

void OnTick(lv_timer_t*) {
    const int mode = g_mode.load();
    // The waiting page steps aside while the assistant talks; a video never plays during a chat.
    const bool show = mode == kPlaying ||
                      (mode == kWaiting && Application::GetInstance().GetDeviceState() == kDeviceStateIdle);
    if (!g_root) {
        if (!show) return;
        Build();
    }
    if (!show) {
        if (!lv_obj_has_flag(g_root, LV_OBJ_FLAG_HIDDEN)) lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
        g_shown_mode = -1;
        return;
    }
    if (lv_obj_has_flag(g_root, LV_OBJ_FLAG_HIDDEN)) lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    // The home screen moves itself to the front when a conversation ends.
    lv_obj_t* parent = lv_obj_get_parent(g_root);
    if (lv_obj_get_index(g_root) != static_cast<int32_t>(lv_obj_get_child_count(parent)) - 1) {
        lv_obj_move_foreground(g_root);
    }

    if (mode != g_shown_mode) {
        g_shown_mode = mode;
        if (mode == kPlaying) {
            lv_obj_add_flag(g_wait, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(g_img, LV_OBJ_FLAG_HIDDEN);   // until the first frame
        } else {
            lv_obj_remove_flag(g_wait, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(g_img, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(g_stop_btn, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (mode == kWaiting) {
        const std::string ip = BoardIp();
        if (ip != g_shown_ip) {
            g_shown_ip = ip;
            lv_label_set_text(g_ip, ip.empty() ? "Chưa có WiFi" : ip.c_str());
        }
        return;
    }
    if (g_frame_ready.load()) {
        g_front = 1 - g_front;
        lv_image_dsc_t& d = g_dsc[g_front];
        d.header.w = g_back_w;
        d.header.h = g_back_h;
        d.header.stride = g_back_w * 2;
        d.data = g_buf[g_front];
        d.data_size = g_back_w * g_back_h * 2;
        lv_image_set_src(g_img, &d);
        lv_obj_center(g_img);
        lv_obj_remove_flag(g_img, LV_OBJ_FLAG_HIDDEN);
        g_frame_ready = false;
    }
    if (g_stop_until && static_cast<int32_t>(lv_tick_get() - g_stop_until) >= 0) {
        g_stop_until = 0;
        lv_obj_add_flag(g_stop_btn, LV_OBJ_FLAG_HIDDEN);
    }
}

}  // namespace

namespace BonTivi {

void Init(bool has_touch, std::function<void()> wake) {
    g_touch = has_touch;
    g_wake = std::move(wake);
    lv_timer_create(OnTick, 10, nullptr);
}

void Open() {
    g_close_req = false;   // a Close() left over from when nothing was open must not shut this one
    g_open_req = true;
    if (!g_task_alive.exchange(true)) {
        if (xTaskCreate(Worker, "bontivi", 8192, nullptr, 2, nullptr) != pdPASS) {
            g_task_alive = false;
            g_open_req = false;
            ESP_LOGE(TAG, "Cannot start the worker");
        }
    }
}

void Close() {
    if (g_task_alive.load()) g_close_req = true;
}

bool IsOpen() { return g_mode.load() != kClosed; }

bool HandleBoot() {
    if (!IsOpen()) return false;
    Close();
    return true;
}

void RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.tivi.open",
        "Open BonTivi on this screen: it shows a video, a film, YouTube or any Chrome tab from the user's "
        "computer (Chrome on a laptop or PC in the same Wi-Fi sends the tab here). Use when the user wants to "
        "watch a video, YouTube, a film or TV on the device, or says 'mo BonTivi'. The device cannot find "
        "videos by itself. After opening, tell the user in one short sentence to open Chrome on the computer "
        "at tivi.bonion.cloud and type the address shown on the screen.",
        PropertyList(), [](const PropertyList&) -> ToolResult {
            const std::string ip = BoardIp();
            if (ip.empty()) return std::unexpected(std::string("The device is not on Wi-Fi"));
            g_voice_open = true;
            Open();
            return std::string("BonTivi is open. The user must open Chrome on a computer in the same Wi-Fi, go to ") +
                   kPageUrl + ", type " + ip + " and press Bat dau chieu.";
        });
    mcp.AddTool("self.tivi.close", "Close BonTivi (stop showing the computer's video on this screen).",
                PropertyList(), [](const PropertyList&) -> ToolResult {
                    Close();
                    return std::string("BonTivi closed");
                });
}

}  // namespace BonTivi
