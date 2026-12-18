#include "help_view.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include "config.h"
#include "mcp_server.h"

#define TAG "HelpView"

LV_FONT_DECLARE(qd_t12);
LV_FONT_DECLARE(qd_t16);
LV_FONT_DECLARE(qd_b20);

// The QR encoder inside esp_emote_gfx (see printer_view.cc for why it is declared by hand).
extern "C" {
bool qrcodegen_encodeText(const char* text, uint8_t temp[], uint8_t qrcode[], int ecc, int min_version,
                          int max_version, int mask, bool boost_ecc);
int qrcodegen_getSize(const uint8_t qrcode[]);
bool qrcodegen_getModule(const uint8_t qrcode[], int x, int y);
}

namespace {

constexpr const char* kHost = "wiki.bonion.cloud";
constexpr int64_t kShowMs = 60000;

// Pages of the guide that a BonBox user may ask about. The site has more; these are the ones worth a QR.
struct Topic {
    const char* slug;
    const char* title;
};
constexpr Topic kTopics[] = {
    {"", "Hướng dẫn sử dụng"},
    {"bonbox", "Bắt đầu với BonBox"},
    {"wifi", "Kết nối WiFi"},
    {"cap-nhat", "Cập nhật firmware"},
    {"bontivi", "BonTivi"},
    {"may-in-3d", "Máy in 3D"},
    {"nghe-nhac", "Nghe nhạc, radio"},
    {"bao-thuc", "Báo thức, hẹn giờ"},
    {"man-hinh", "Màn hình, pin, chế độ ngủ"},
    {"console", "Trang quản trị (Console)"},
    {"hoi-dap", "Câu hỏi thường gặp"},
};

constexpr int kQrMaxVersion = 5;
constexpr int kQrBytes = ((kQrMaxVersion * 4 + 17) * (kQrMaxVersion * 4 + 17) + 7) / 8 + 1;
uint8_t g_qr[kQrBytes];

bool g_touch = false;
std::function<void()> g_wake;
std::mutex g_mu;
std::string g_req;                 // topic asked for, guarded by g_mu
std::atomic<bool> g_has_req{false};
std::atomic<bool> g_close_req{false};
std::atomic<bool> g_open{false};
int64_t g_until = 0;
int64_t g_last_wake = 0;
lv_obj_t* g_root = nullptr;

int64_t NowMs() { return esp_timer_get_time() / 1000; }

const Topic& Find(const std::string& slug) {
    for (const auto& t : kTopics) {
        if (slug == t.slug) return t;
    }
    return kTopics[0];
}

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

lv_obj_t* Text(lv_obj_t* parent, int x, int y, int w, const lv_font_t* font, uint32_t color, const char* text,
               lv_text_align_t align = LV_TEXT_ALIGN_LEFT) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, w);
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, text);
    return l;
}

void DrawQr(lv_event_t* e) {
    const int n = qrcodegen_getSize(g_qr);
    lv_area_t box;
    lv_obj_get_coords(static_cast<lv_obj_t*>(lv_event_get_current_target(e)), &box);
    const int px = (lv_area_get_width(&box) - 16) / n;
    const int left = box.x1 + (lv_area_get_width(&box) - n * px) / 2;
    const int top = box.y1 + (lv_area_get_height(&box) - n * px) / 2;
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = lv_color_black();
    dsc.bg_opa = LV_OPA_COVER;
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            if (!qrcodegen_getModule(g_qr, x, y)) continue;
            const int from = x;
            while (x + 1 < n && qrcodegen_getModule(g_qr, x + 1, y)) x++;
            const lv_area_t run = {left + from * px, top + y * px, left + (x + 1) * px - 1, top + (y + 1) * px - 1};
            lv_draw_rect(lv_event_get_layer(e), &dsc, &run);
        }
    }
}

void Hide() {
    if (g_root) {
        lv_obj_delete(g_root);
        g_root = nullptr;
    }
    g_open = false;
}

void OnClicked(lv_event_t*) { Hide(); }

void Build(const Topic& t) {
    Hide();
    const std::string path = t.slug[0] ? std::string(kHost) + "/" + t.slug : std::string(kHost);
    const std::string url = "https://" + path;

    // On the top layer: above the home screen, the chat and BonTivi, whichever is showing.
    g_root = Box(lv_layer_top(), 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, 0x0B3B36);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_root, OnClicked, LV_EVENT_CLICKED, nullptr);

    Text(g_root, 12, 10, DISPLAY_WIDTH - 24, &qd_t12, 0x9FD9CF, "HƯỚNG DẪN SỬ DỤNG");
    Text(g_root, 12, 28, DISPLAY_WIDTH - 24, &qd_b20, 0xFFFFFF, t.title);

    // Dark on white with a quiet zone: phones read that best.
    lv_obj_t* paper = Box(g_root, 12, 62, 150, 150, 8, 0xFFFFFF);
    uint8_t temp[kQrBytes];
    if (qrcodegen_encodeText(url.c_str(), temp, g_qr, 1 /* medium */, 1, kQrMaxVersion, -1, true)) {
        lv_obj_add_event_cb(paper, DrawQr, LV_EVENT_DRAW_MAIN_END, nullptr);
    } else {
        ESP_LOGW(TAG, "QR too long: %s", url.c_str());
    }

    Text(g_root, 174, 66, DISPLAY_WIDTH - 186, &qd_t16, 0xFFFFFF, "Quét mã bằng điện thoại, hoặc mở:");
    Text(g_root, 174, 116, DISPLAY_WIDTH - 186, &qd_t16, 0xFFD54F, path.c_str());
    Text(g_root, 12, 218, DISPLAY_WIDTH - 24, &qd_t12, 0x9FD9CF,
         g_touch ? "Chạm màn hình hoặc bấm BOOT để đóng" : "Bấm BOOT để đóng", LV_TEXT_ALIGN_CENTER);
    g_open = true;
    g_until = NowMs() + kShowMs;
    ESP_LOGI(TAG, "Showing %s", url.c_str());
}

void OnTick(lv_timer_t*) {
    if (g_has_req.exchange(false)) {
        std::string slug;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            slug = g_req;
        }
        Build(Find(slug));
        g_last_wake = 0;
    }
    if (g_close_req.exchange(false)) Hide();
    if (!g_root) return;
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

// Accept "BonTivi", "/bontivi", "wiki.bonion.cloud/bontivi"...: keep the last path part, lower case.
std::string Normalize(std::string s) {
    const size_t slash = s.find_last_of('/');
    if (slash != std::string::npos) s = s.substr(slash + 1);
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
        if (c == ' ' || c == '_') c = '-';
    }
    return s;
}

}  // namespace

namespace HelpView {

void Init(bool has_touch, std::function<void()> wake) {
    g_touch = has_touch;
    g_wake = std::move(wake);
    lv_timer_create(OnTick, 100, nullptr);
}

void Show(const char* topic) {
    {
        std::lock_guard<std::mutex> lock(g_mu);
        g_req = Normalize(topic ? topic : "");
    }
    g_has_req = true;
}

bool HandleBoot() {
    if (!g_open.load()) return false;
    g_close_req = true;
    return true;
}

void RegisterMcpTools() {
    std::string list;
    for (const auto& t : kTopics) {
        if (!t.slug[0]) continue;
        if (!list.empty()) list += ", ";
        list += t.slug;
    }
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.help.show",
        "Show a page of the user guide (wiki.bonion.cloud) on the screen as a QR code and a short link, so the "
        "user can read it on a phone. Use when the user asks how to use or set up something (Wi-Fi, updating, "
        "BonTivi, the 3D printer, music, alarms, the screen or battery, the web console) or asks for the guide "
        "or instructions. Then say in one short sentence that the link is on the screen; do not read the guide "
        "aloud. topic is one of: " + list + ". Leave it empty for the guide's home page.",
        PropertyList({Property("topic", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& properties) -> ToolResult {
            const std::string topic = properties["topic"].value<std::string>();
            Show(topic.c_str());
            const std::string slug = Normalize(topic);
            const Topic& t = Find(slug);
            const std::string path = t.slug[0] ? std::string(kHost) + "/" + t.slug : std::string(kHost);
            return std::string("The screen shows the guide page '") + t.title + "': " + path;
        });
}

}  // namespace HelpView
