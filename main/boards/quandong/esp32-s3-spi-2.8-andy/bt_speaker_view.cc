#include "bt_speaker_view.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <esp_timer.h>
#include <lvgl.h>

#include "bt_speaker.h"
#include "config.h"

LV_FONT_DECLARE(qd_t12);
LV_FONT_DECLARE(qd_t16);
LV_FONT_DECLARE(qd_b20);

namespace {

using BtSpeaker::Conn;

constexpr int64_t kIdleCloseMs = 60000;
constexpr int kRows = 5;
constexpr uint32_t kBg = 0x0B3B36;
constexpr uint32_t kRow = 0x145049;
constexpr uint32_t kRowPeer = 0x1F7A6E;
constexpr uint32_t kSoft = 0x9FD9CF;
constexpr uint32_t kAccent = 0xFFD54F;

bool g_touch = false;
std::function<void()> g_wake;
std::atomic<bool> g_open_req{false};
std::atomic<bool> g_close_req{false};
std::atomic<bool> g_open{false};
lv_obj_t* g_root = nullptr;
uint32_t g_shown = UINT32_MAX;
int64_t g_until = 0;
int64_t g_last_wake = 0;
std::vector<BtSpeaker::Found> g_rows;  // what the rows on screen stand for

int64_t NowMs() { return esp_timer_get_time() / 1000; }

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

lv_obj_t* Text(lv_obj_t* parent, int x, int y, int w, const lv_font_t* font, uint32_t color, const std::string& text,
               lv_text_align_t align = LV_TEXT_ALIGN_LEFT, bool one_line = false) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_label_set_long_mode(l, one_line ? LV_LABEL_LONG_DOT : LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, w);
    if (one_line) lv_obj_set_height(l, lv_font_get_line_height(font));
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, text.c_str());
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

void Hide() {
    if (g_root) {
        lv_obj_delete(g_root);
        g_root = nullptr;
    }
    g_rows.clear();
    g_shown = UINT32_MAX;
    g_open = false;
}

void Touched() { g_until = NowMs() + kIdleCloseMs; }

void OnRow(lv_event_t* e) {
    const auto i = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
    if (i < g_rows.size()) BtSpeaker::Connect(g_rows[i]);
    Touched();
}

void OnScan(lv_event_t*) {
    BtSpeaker::Scan(10);
    Touched();
}

void OnDrop(lv_event_t* e) {
    BtSpeaker::Disconnect(lv_event_get_user_data(e) != nullptr);
    Touched();
}

void OnClose(lv_event_t*) { g_close_req = true; }

lv_obj_t* Button(lv_obj_t* parent, int x, int y, int w, const char* text, uint32_t color, lv_event_cb_t cb,
                 void* data = nullptr) {
    lv_obj_t* b = Box(parent, x, y, w, 30, 15, color);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, data);
    Text(b, 0, 6, w, &qd_t16, 0xFFFFFF, text, LV_TEXT_ALIGN_CENTER, true);
    return b;
}

const char* Strength(int rssi) { return rssi >= -60 ? "mạnh" : (rssi >= -75 ? "vừa" : "yếu"); }

void Build(const BtSpeaker::Snapshot& s) {
    if (!g_root) {
        // On the top layer: above the home screen, the chat and BonTivi, whichever is showing.
        g_root = Box(lv_layer_top(), 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, kBg);
        lv_obj_add_flag(g_root, LV_OBJ_FLAG_CLICKABLE);  // swallow touches meant for what is underneath
    } else {
        lv_obj_clean(g_root);
    }
    g_rows = s.found;
    g_shown = s.version;
    const std::string peer = BtSpeaker::Label(s.peer_name, s.peer);

    std::string title, hint;
    switch (s.conn) {
        case Conn::kAbsent:
            title = "Chưa thấy mạch loa BT";
            hint = "Cắm mạch cầu Bluetooth vào jack UART của BonBox.";
            break;
        case Conn::kConnecting:
            title = "Đang nối: " + peer;
            hint = "Bật loa, để gần BonBox. Loa đòi ghép nối thì bấm nút ghép nối trên loa.";
            break;
        case Conn::kConnected:
        case Conn::kPlaying:
            title = "Đang phát: " + peer;
            hint = "Âm thanh của BonBox phát ra loa này.";
            break;
        default:
            title = "Chưa nối loa";
            hint = s.has_peer ? "Loa đã nhớ: " + peer + ". Bật loa lên là tự nối."
                              : "Bật chế độ ghép nối trên loa rồi bấm Tìm loa.";
            break;
    }
    if (s.scanning) hint = "Đang tìm loa... bật chế độ ghép nối trên loa.";
    else if (!s.found.empty() && s.conn != Conn::kAbsent) hint = g_touch ? "Chạm vào loa để nối." : "Nói: nối loa số 1, hoặc tên loa.";

    Text(g_root, 12, 8, DISPLAY_WIDTH - 24, &qd_t12, kSoft, "LOA BLUETOOTH");
    Text(g_root, 12, 24, DISPLAY_WIDTH - 24, &qd_b20, 0xFFFFFF, title, LV_TEXT_ALIGN_LEFT, true);
    Text(g_root, 12, 50, DISPLAY_WIDTH - 24, &qd_t12, kAccent, hint, LV_TEXT_ALIGN_LEFT, true);

    const bool linked = s.conn == Conn::kConnecting || s.conn == Conn::kConnected || s.conn == Conn::kPlaying;
    int y = 70;
    for (size_t i = 0; i < s.found.size() && i < kRows; i++) {
        const auto& f = s.found[i];
        const bool is_peer = linked && f.bda == s.peer;
        lv_obj_t* row = Box(g_root, 12, y, DISPLAY_WIDTH - 24, 24, 6, is_peer ? kRowPeer : kRow);
        if (g_touch) {
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(row, OnRow, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
        }
        Text(row, 8, 4, DISPLAY_WIDTH - 24 - 70, &qd_t16, 0xFFFFFF,
             std::to_string(i + 1) + ". " + BtSpeaker::Label(f.name, f.bda), LV_TEXT_ALIGN_LEFT, true);
        Text(row, DISPLAY_WIDTH - 24 - 56, 6, 48, &qd_t12, kSoft, Strength(f.rssi), LV_TEXT_ALIGN_RIGHT, true);
        y += 26;
    }
    if (s.found.empty() && !s.scanning && s.conn != Conn::kAbsent) {
        Text(g_root, 12, 110, DISPLAY_WIDTH - 24, &qd_t16, kSoft, "Chưa có danh sách loa.", LV_TEXT_ALIGN_CENTER);
    }

    if (g_touch) {
        const int w = (DISPLAY_WIDTH - 24 - 16) / 3;
        if (s.conn != Conn::kAbsent) {
            Button(g_root, 12, 202, w, s.scanning ? "Đang tìm" : "Tìm loa", 0x00897B, OnScan);
            if (linked) {
                Button(g_root, 12 + w + 8, 202, w, "Ngắt loa", 0x8D6E63, OnDrop);
            } else if (s.has_peer) {
                Button(g_root, 12 + w + 8, 202, w, "Quên loa", 0x8D6E63, OnDrop, reinterpret_cast<void*>(1));
            }
        }
        Button(g_root, 12 + 2 * (w + 8), 202, w, "Đóng", 0x455A64, OnClose);
    } else {
        Text(g_root, 12, 214, DISPLAY_WIDTH - 24, &qd_t12, kSoft, "Bấm BOOT để đóng", LV_TEXT_ALIGN_CENTER);
    }
    g_open = true;
}

void OnTick(lv_timer_t*) {
    if (g_close_req.exchange(false)) Hide();
    const bool opening = g_open_req.exchange(false);
    if (opening) {
        Touched();
        g_last_wake = 0;
    }
    if (!opening && !g_root) return;
    const auto s = BtSpeaker::Get();
    if (opening || s.version != g_shown) {
        if (!opening) Touched();  // the list is still changing: keep it up
        Build(s);
    }
    const int64_t now = NowMs();
    if (now > g_until) {
        Hide();
        return;
    }
    if (g_wake && now - g_last_wake > 10000) {
        g_last_wake = now;
        g_wake();
    }
}

}  // namespace

namespace BtSpeakerView {

void Init(bool has_touch, std::function<void()> wake) {
    g_touch = has_touch;
    g_wake = std::move(wake);
    lv_timer_create(OnTick, 200, nullptr);
}

void Open() { g_open_req = true; }

bool HandleBoot() {
    if (!g_open.load()) return false;
    g_close_req = true;
    return true;
}

}  // namespace BtSpeakerView
