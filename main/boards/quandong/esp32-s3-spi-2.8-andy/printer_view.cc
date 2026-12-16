#include "printer_view.h"

#include <driver/gpio.h>
#include <lvgl.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

#include "application.h"
#include "config.h"
#include "planner.h"
#include "printer_link.h"

LV_FONT_DECLARE(qd_t12);
LV_FONT_DECLARE(qd_t16);
LV_FONT_DECLARE(qd_b20);
LV_FONT_DECLARE(qd_n58);

// QR encoder that is already in the firmware through esp_emote_gfx, whose header is private. LVGL's own
// lv_qrcode carries the same functions, so turning it on makes the link fail with duplicate symbols.
extern "C" {
bool qrcodegen_encodeText(const char* text, uint8_t temp[], uint8_t qrcode[], int ecc, int min_version,
                          int max_version, int mask, bool boost_ecc);
int qrcodegen_getSize(const uint8_t qrcode[]);
bool qrcodegen_getModule(const uint8_t qrcode[], int x, int y);
}

namespace {

struct Palette {
    uint32_t bg, card, border, text, muted, track, main, main_text, danger;
};
const Palette kDay = {0xF2F5F3, 0xFFFFFF, 0xC9D4CE, 0x12261E, 0x51675D, 0xD5E0DA, 0xFFC83D, 0x3A2600, 0xC23B3B};
const Palette kNight = {0x120F08, 0x1D1810, 0x4A3E2A, 0xF2EBDD, 0xA89B7C, 0x3A3020, 0xFFC83D, 0x3A2600, 0xF07A6E};
constexpr uint32_t kGreen = 0x2E9E5B;
constexpr uint32_t kAmber = 0xE08A00;
constexpr uint32_t kHot = 0xE8622C;

enum class Page { kStatus, kConfirm, kFind, kType, kPhone, kControl, kAgain, kStop };
enum Action {
    kActNone,
    kActClose,
    kActPauseResume,
    kActAskCancel,
    kActCancel,
    kActBack,
    kActFind,
    kActRescan,
    kActType,
    kActSave,
    kActErase,
    kActControl,
    kActPla,
    kActPetg,
    kActCooldown,
    kActHome,
    kActAskAgain,
    kActAgain,
    kActRestart,
    kActKey = 100,      // + character
    kActPick = 1000,    // + index in the scan result
};

constexpr uint32_t kTickMs = 200;
constexpr int kIdleTicks = 60 * 1000 / kTickMs;     // closes by itself after a minute, unless printing
constexpr int kPhoneIdleTicks = 5 * kIdleTicks;     // time to fetch the phone
constexpr int kPhoneSavedTicks = 5000 / kTickMs;    // the phone shows the result before its page goes away
constexpr int kStopTicks = 2000 / kTickMs;          // held this much longer = emergency stop
constexpr int kMaxRows = 3;

std::atomic<bool> g_open_req{false};
std::atomic<bool> g_close_req{false};
std::atomic<bool> g_phone_req{false};
std::atomic<bool> g_stop_req{false};
std::atomic<bool> g_shown{false};
int g_stop_ticks = 0;
long long g_finish = 0;          // when the print should end, Unix time, 0 = unknown
int g_then_bed = 0;              // nozzle and bed in a row: the bed waits until the nozzle has been sent
bool g_touch = true;
bool g_open = false;
bool g_over_talk = false;       // opened by voice: stay on top until that conversation ends
bool g_night = false;
int g_idle = 0;
int g_phone_saved = 0;
int g_phone_saves = 0;          // SaveCount() when the phone page was opened
bool g_auto_phone = false;      // no touch and no printer yet: show the QR code right away
int g_action = kActNone;        // set in LVGL events, handled in the timer (handlers may rebuild the page)
Page g_page = Page::kStatus;
std::string g_key;              // what is painted now
std::string g_input;
std::string g_type_error;

lv_obj_t* g_root = nullptr;
lv_obj_t* g_body = nullptr;

const Palette& C() { return g_night ? kNight : kDay; }

bool Night() {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    return t.tm_year >= 124 && (t.tm_hour >= 18 || t.tm_hour < 6);
}

// ---- small building blocks -----------------------------------------------------------------------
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
               lv_text_align_t align = LV_TEXT_ALIGN_LEFT, lv_label_long_mode_t mode = LV_LABEL_LONG_DOT) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    lv_label_set_long_mode(l, mode);
    lv_obj_set_width(l, w);
    if (mode == LV_LABEL_LONG_DOT) lv_obj_set_height(l, lv_font_get_line_height(font));
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, text.c_str());
    return l;
}

void OnButton(lv_event_t* e) {
    g_action = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    g_idle = 0;
}

enum class Look { kPlain, kMain, kDanger };

void Button(int x, int y, int w, int h, const std::string& text, int action, Look look = Look::kPlain,
            const lv_font_t* font = &qd_t16) {
    lv_obj_t* b = Box(g_body, x, y, w, h, 10, look == Look::kMain ? C().main : C().card);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_border_color(
        b, lv_color_hex(look == Look::kMain ? C().main : look == Look::kDanger ? C().danger : C().border), 0);
    lv_obj_set_style_opa(b, LV_OPA_60, LV_STATE_PRESSED);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, OnButton, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(action)));
    lv_obj_t* l = lv_label_create(b);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(
        l, lv_color_hex(look == Look::kMain ? C().main_text : look == Look::kDanger ? C().danger : C().text), 0);
    lv_label_set_text(l, text.c_str());
    lv_obj_center(l);
}

void Bar(int x, int y, int w, int h, int percent, uint32_t color) {
    Box(g_body, x, y, w, h, h / 2, C().track);
    percent = std::clamp(percent, 0, 100);
    if (percent > 0) Box(g_body, x, y, std::max(w * percent / 100, h), h, h / 2, color);
}

void Header(const std::string& title, const std::string& chip = "", uint32_t chip_color = 0) {
    Text(g_body, 16, 10, 170, &qd_b20, C().text, title);
    if (chip.empty()) return;
    lv_obj_t* l = Text(g_body, 176, 14, 128, &qd_t12, C().text, chip, LV_TEXT_ALIGN_RIGHT);
    lv_obj_update_layout(l);
    lv_point_t size;
    lv_text_get_size(&size, chip.c_str(), &qd_t12, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    Box(g_body, 304 - std::min<int>(size.x, 116) - 13, 17, 8, 8, LV_RADIUS_CIRCLE, chip_color);
}

std::string Temperature(int now, int target) {
    if (now < 0) return "--";
    std::string s = std::to_string(now);
    if (target > 0) s += "/" + std::to_string(target);
    return s + "°";
}

bool Moving(int now, int target) { return now >= 0 && target > 0 && std::abs(now - target) > 3; }

int TextWidth(const lv_font_t* font, const std::string& text) {
    lv_point_t size;
    lv_text_get_size(&size, text.c_str(), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x;
}

uint32_t Warm() { return g_night ? 0xFFC83D : 0xA66A00; }

// ---- the printer with the part growing on its bed ------------------------------------------------
constexpr int kSceneWidth = 152;
constexpr int kSceneTouchHeight = 186;   // the buttons sit below
constexpr int kSceneLayers = 30;
constexpr int kLayerHeight = 4;
// Half of the width of every layer, bottom first: a vase.
constexpr uint8_t kVase[kSceneLayers] = {28, 29, 31, 32, 33, 34, 35, 35, 36, 36, 35, 35, 34, 33, 32,
                                         31, 29, 28, 26, 24, 23, 21, 20, 18, 17, 16, 15, 15, 14, 14};

struct Scene {
    int bed = 0;          // y of the bed
    int done = 0;         // layers already printed
    bool job = false;     // show the rest of the part and put the nozzle on it
    bool extruding = false;
    bool hot_nozzle = false, hot_bed = false;
};
Scene g_scene;

// One object draws it all: some forty rectangles would be a lot of LVGL objects to rebuild at every change.
void DrawScene(lv_event_t* e) {
    lv_area_t box;
    lv_obj_get_coords(static_cast<lv_obj_t*>(lv_event_get_current_target(e)), &box);
    lv_layer_t* layer = lv_event_get_layer(e);
    const Scene& s = g_scene;
    auto rect = [&](int x, int y, int w, int h, int radius, uint32_t color) {
        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.bg_color = lv_color_hex(color);
        dsc.bg_opa = LV_OPA_COVER;
        dsc.radius = radius;
        const lv_area_t area = {box.x1 + x, box.y1 + y, box.x1 + x + w - 1, box.y1 + y + h - 1};
        lv_draw_rect(layer, &dsc, &area);
    };
    const uint32_t metal = g_night ? 0x4B5F5A : 0x8AA39B, body = g_night ? 0xD9E5E1 : 0x24473D;
    const uint32_t ghost = g_night ? 0x1C3833 : 0xC3DDD6, hot = s.hot_nozzle ? kHot : metal;
    constexpr int kMid = kSceneWidth / 2;

    rect(10, 14, 5, s.bed - 4, 2, metal);
    rect(137, 14, 5, s.bed - 4, 2, metal);
    rect(10, 10, 132, 6, 3, metal);
    for (int i = 0; i < (s.job ? kSceneLayers : s.done); ++i) {
        const bool solid = i < s.done;
        rect(kMid - kVase[i], s.bed - (i + 1) * kLayerHeight, 2 * kVase[i], solid ? kLayerHeight : kLayerHeight - 2, solid ? 2 : 1,
             solid ? (i % 2 ? 0x17A08F : 0x0E8073) : ghost);
    }
    const int ny = s.job ? s.bed - s.done * kLayerHeight : 44;
    const int nx = s.job ? kMid + kVase[std::min(s.done, kSceneLayers - 1)] - 12 : 112;
    rect(15, ny - 30, 122, 5, 0, metal);
    rect(nx - 13, ny - 38, 26, 21, 4, body);
    rect(nx - 7, ny - 17, 14, 6, 1, hot);
    rect(nx - 4, ny - 11, 8, 5, 1, hot);
    rect(nx - 2, ny - 6, 4, 6, 1, s.extruding ? 0xFFC83D : metal);
    rect(22, s.bed, 108, 6, 2, body);
    rect(30, s.bed + 6, 92, 3, 1, s.hot_bed ? kHot : metal);
}

void PaintScene(int done, bool job, bool extruding, bool hot_nozzle, bool hot_bed) {
    g_scene = {g_touch ? 156 : 196, done, job, extruding, hot_nozzle, hot_bed};
    lv_obj_t* o = Box(g_body, 0, 0, kSceneWidth, g_touch ? kSceneTouchHeight : DISPLAY_HEIGHT, 0, g_night ? 0x0B1F1C : 0xDDEFEA);
    lv_obj_add_event_cb(o, DrawScene, LV_EVENT_DRAW_MAIN_END, nullptr);
}

void NozzleIcon(int x, int y, uint32_t color) {
    Box(g_body, x + 2, y, 10, 6, 2, color);
    Box(g_body, x, y + 7, 14, 4, 1, color);
    Box(g_body, x + 4, y + 11, 6, 3, 1, color);
    Box(g_body, x + 6, y + 14, 2, 3, 0, color);
}

void BedIcon(int x, int y, uint32_t color) {
    for (int i = 0; i < 3; ++i) Box(g_body, x + 2 + i * 5, y + 2, 2, 8, 1, color);
    Box(g_body, x, y + 12, 16, 3, 1, color);
}

// "Xong lúc 10:19". The estimate wobbles by some seconds, so the shown time follows only real changes.
void UpdateFinish(const PrinterData& d) {
    const time_t now = time(nullptr);
    if (d.state != PrintState::kPrinting || d.left_s < 0 || now < 1700000000) {
        g_finish = 0;
        return;
    }
    const time_t finish = now + d.left_s;
    if (std::llabs(static_cast<long long>(finish) - g_finish) >= 60) g_finish = finish;
}

std::string FinishText() {
    if (g_finish == 0) return "";
    const time_t now = time(nullptr), next = now + 86400, finish = g_finish;
    struct tm a, b, c;
    localtime_r(&finish, &a);
    localtime_r(&now, &b);
    localtime_r(&next, &c);
    char buf[48];
    snprintf(buf, sizeof(buf), "Xong lúc %02d:%02d", a.tm_hour, a.tm_min);
    std::string s = buf;
    if (a.tm_yday == b.tm_yday) return s;
    if (a.tm_yday == c.tm_yday) return s + " mai";
    snprintf(buf, sizeof(buf), " %d/%d", a.tm_mday, a.tm_mon + 1);
    return s + buf;
}

// ---- pages ---------------------------------------------------------------------------------------
void Message(const std::string& title, const std::string& text) {
    Text(g_body, 16, 50, 288, &qd_b20, C().text, title, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    Text(g_body, 16, 82, 288, &qd_t16, C().muted, text, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
}

bool LastKnown(const PrinterData& d) {
    return !d.last.file.empty() && !PrinterModel::LastResult(d.last).empty();
}

void PaintStatus(const PrinterData& d, const std::string& doing, const std::string& notice) {
    if (d.access != PrinterAccess::kAllowed) {
        Header("Máy in 3D", "VIP", kAmber);
        if (d.access == PrinterAccess::kDenied) {
            Message("Cần kích hoạt VIP", "Gửi mã này cho người bán để mở:");
            lv_obj_t* box = Box(g_body, 16, 120, 288, 46, 8, C().card);
            lv_obj_t* id = lv_label_create(box);
            lv_obj_set_style_text_font(id, &qd_b20, 0);
            lv_obj_set_style_text_color(id, lv_color_hex(C().text), 0);
            lv_label_set_text(id, PrinterLink::DeviceId().c_str());
            lv_obj_center(id);
        } else {
            Message("Đang kiểm tra kích hoạt", "Cần có Internet để kiểm tra lần đầu.");
        }
        if (g_touch) {
            Button(208, 190, 96, 40, "Đóng", kActClose);
        } else {
            Text(g_body, 16, 204, 288, &qd_t12, C().muted, "BOOT: bấm để đóng");
        }
        return;
    }

    if (d.conn != PrinterConn::kOnline) {
        switch (d.conn) {
            case PrinterConn::kNone:
                Header("Máy in 3D");
                Message("Chưa chọn máy in", g_touch ? "Dùng cho máy in Klipper (Moonraker) cùng mạng WiFi với thiết bị."
                                                     : "Giữ nút BOOT 2 giây rồi dùng điện thoại để tìm máy in.");
                break;
            case PrinterConn::kConnecting:
                Header("Máy in 3D", "Đang kết nối", kAmber);
                Message("Đang kết nối...", d.host);
                break;
            case PrinterConn::kDenied:
                Header("Máy in 3D", "Bị từ chối", C().danger);
                Message("Máy in chưa cho phép", "Thêm IP của thiết bị này vào trusted_clients trong moonraker.conf.");
                break;
            case PrinterConn::kNotReady:
                Header("Máy in 3D", "Chưa sẵn sàng", kAmber);
                Message("Klipper chưa sẵn sàng", (d.message.empty() ? "Kiểm tra trên máy in." : d.message) +
                                                     (g_touch ? "" : "\nKhi đã an toàn, nói: khởi động lại máy in."));
                break;
            default:
                Header("Máy in 3D", "Mất kết nối", C().danger);
                Message("Không thấy máy in", d.host + "\nMáy có thể đang tắt hoặc khác mạng WiFi.");
                break;
        }
        if (!doing.empty() || !notice.empty()) {
            Text(g_body, 16, 160, 288, &qd_t12, doing.empty() ? C().danger : C().muted, doing.empty() ? notice : doing);
        }
        if (!g_touch) {
            Text(g_body, 16, 204, 288, &qd_t12, C().muted, "BOOT: bấm để đóng, giữ 2 giây để chọn máy in");
        } else if (d.conn == PrinterConn::kNotReady) {
            Button(16, 190, 184, 40, "Khởi động lại", kActRestart, Look::kMain);
            Button(208, 190, 96, 40, "Đóng", kActClose);
        } else {
            Button(16, 190, 184, 40, d.conn == PrinterConn::kNone ? "Tìm máy in" : "Đổi máy in", kActFind,
                   d.conn == PrinterConn::kNone ? Look::kMain : Look::kPlain);
            Button(208, 190, 96, 40, "Đóng", kActClose);
        }
        return;
    }

    const bool paused = d.state == PrintState::kPaused;
    const bool active = d.Active();
    const bool counted = active || d.state == PrintState::kComplete;
    const bool last_done = d.state == PrintState::kStandby && d.last.result == LastJob::Result::kDone;
    PaintScene(d.state == PrintState::kComplete || last_done       ? kSceneLayers
               : active || d.state == PrintState::kError ? std::clamp(d.percent, 0, 100) * kSceneLayers / 100
                                                         : 0,
               active || d.state == PrintState::kError, d.state == PrintState::kPrinting, d.nozzle_target > 0, d.bed_target > 0);
    Text(g_body, 4, g_scene.bed + (g_touch ? 11 : 17), kSceneWidth - 8, &qd_t12, C().muted,
         counted && d.layer >= 0 && d.layers > 0 ? "Lớp " + std::to_string(d.layer) + "/" + std::to_string(d.layers) : d.host,
         LV_TEXT_ALIGN_CENTER);

    constexpr int x = kSceneWidth + 12, w = DISPLAY_WIDTH - x - 10;
    if (counted) {
        const std::string number = std::to_string(std::clamp(d.percent, 0, 100));
        const int wide = TextWidth(&qd_n58, number);
        Text(g_body, x, 10, w, &qd_t16, C().text, d.file);
        Text(g_body, x - 3, 40, wide + 4, &qd_n58, C().text, number);
        Text(g_body, x + wide + 2, 59, 24, &qd_b20, C().muted, "%");
        const std::string left = !active          ? "Đã in xong"
                                 : d.left_s >= 0 ? "Còn " + PrinterModel::Duration(d.left_s)
                                                 : "Đã in " + PrinterModel::Duration(d.done_s);
        const bool big = TextWidth(&qd_b20, left) <= w;
        Text(g_body, x, big ? 94 : 97, w, big ? &qd_b20 : &qd_t16, C().text, left);
        Text(g_body, x, 121, w, &qd_t12, paused ? Warm() : C().muted,
             paused ? "Đang tạm dừng" : !active ? "Mất " + PrinterModel::Duration(d.total_s) : FinishText());
    } else if (d.state == PrintState::kError) {
        Text(g_body, x, 10, w, &qd_b20, C().danger, "Máy in báo lỗi");
        lv_obj_t* why = Text(g_body, x, 44, w, &qd_t12, C().text,
                             d.message.empty() ? "Kiểm tra trên máy in." : d.message.substr(0, d.message.find('\n')));
        lv_obj_set_height(why, 5 * lv_font_get_line_height(&qd_t12));
    } else {
        const bool cancelled = d.state == PrintState::kCancelled && !d.file.empty();
        Text(g_body, x, 10, w, &qd_b20, C().text, "Sẵn sàng in");
        if (cancelled || LastKnown(d)) {
            Text(g_body, x, 46, w, &qd_t12, C().muted, cancelled ? "Vừa hủy" : "Bản in gần nhất");
            Text(g_body, x, 62, w, &qd_t16, C().text, cancelled ? d.file : d.last.file);
        }
        if (!cancelled && LastKnown(d)) {
            Text(g_body, x, 88, w, &qd_t12, C().muted, PrinterModel::LastResult(d.last));
            Text(g_body, x, 105, w, &qd_t12, C().muted, PrinterModel::LastWhen(d.last, time(nullptr)));
        }
    }

    // Side by side when the temperatures are steady, one per line with the target while they move.
    const bool moving = Moving(d.nozzle, d.nozzle_target) || Moving(d.bed, d.bed_target);
    const int y = g_touch ? 143 : 150;
    NozzleIcon(x, y + 3, d.nozzle_target > 0 ? kHot : C().muted);
    Text(g_body, x + 21, y, moving ? w - 21 : 50, &qd_t16, C().text, Temperature(d.nozzle, moving ? d.nozzle_target : 0));
    const int bx = moving ? x : x + 74, by = moving ? y + 21 : y;
    BedIcon(bx, by + 4, d.bed_target > 0 ? kHot : C().muted);
    Text(g_body, bx + 21, by, moving ? w - 21 : 50, &qd_t16, C().text, Temperature(d.bed, moving ? d.bed_target : 0));

    const bool message = !doing.empty() || !notice.empty();
    if (g_touch) Box(g_body, 0, kSceneTouchHeight, DISPLAY_WIDTH, DISPLAY_HEIGHT - kSceneTouchHeight, 0, C().bg);
    if (message) {
        if (!g_touch) Box(g_body, 0, 198, DISPLAY_WIDTH, 42, 0, C().card);
        Text(g_body, 16, g_touch ? 196 : 202, g_touch ? 184 : 288, &qd_t12, doing.empty() ? C().danger : C().muted,
             doing.empty() ? notice : doing, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
        if (g_touch) Button(208, 193, 96, 40, "Đóng", kActClose);
    } else if (!g_touch) {
        Text(g_body, x, 200, w + 8, &qd_t12, C().muted, "BOOT: bấm để đóng");
        Text(g_body, x, 216, w + 8, &qd_t12, C().muted, active ? "Giữ 4 giây: dừng khẩn" : "Giữ 2 giây: đổi máy in");
    } else if (active) {
        Button(16, 193, 106, 40, paused ? "In tiếp" : "Tạm dừng", kActPauseResume, Look::kMain);
        Button(130, 193, 84, 40, "Hủy in", kActAskCancel, Look::kDanger);
        Button(222, 193, 82, 40, "Đóng", kActClose);
    } else {
        Button(16, 193, 184, 40, "Điều khiển", kActControl, Look::kMain);
        Button(208, 193, 96, 40, "Đóng", kActClose);
    }
}

void PaintControl(const std::string& doing, const std::string& notice) {
    Text(g_body, 16, 10, 120, &qd_b20, C().text, "Điều khiển");
    Text(g_body, 140, 14, 164, &qd_t12, doing.empty() ? C().danger : C().muted, doing.empty() ? notice : doing, LV_TEXT_ALIGN_RIGHT);
    Button(16, 42, 140, 42, "PLA 210/60", kActPla);
    Button(164, 42, 140, 42, "PETG 240/75", kActPetg);
    Button(16, 90, 140, 42, "Tắt nhiệt", kActCooldown);
    Button(164, 90, 140, 42, "Về gốc", kActHome);
    Button(16, 138, 140, 42, "In lại", kActAskAgain);
    Button(164, 138, 140, 42, "Đổi máy in", kActFind);
    Button(16, 190, 288, 40, "Quay lại", kActBack);
}

void PaintAgain(const PrinterData& d) {
    Header("In lại?");
    Text(g_body, 16, 52, 288, &qd_t16, C().text, d.last.file, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    Text(g_body, 16, 112, 288, &qd_t16, C().muted, "Bàn in đã dọn trống chưa? Máy sẽ tự nung và chạy ngay.", LV_TEXT_ALIGN_LEFT,
         LV_LABEL_LONG_WRAP);
    Button(16, 178, 140, 50, "Không", kActBack, Look::kPlain, &qd_b20);
    Button(164, 178, 140, 50, "In ngay", kActAgain, Look::kMain, &qd_b20);
}

void PaintStop() {
    Box(g_body, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, 0xB3261E);
    Text(g_body, 16, 56, 288, &qd_b20, 0xFFFFFF, "DỪNG KHẨN CẤP", LV_TEXT_ALIGN_CENTER);
    Text(g_body, 16, 94, 288, &qd_t16, 0xFFFFFF, "Giữ tiếp nút BOOT để dừng máy in.\nThả ra thì máy vẫn in bình thường.",
         LV_TEXT_ALIGN_CENTER, LV_LABEL_LONG_WRAP);
    Box(g_body, 40, 170, 240, 16, 8, 0x7A1712);
    Box(g_body, 40, 170, std::clamp(240 * g_stop_ticks / kStopTicks, 16, 240), 16, 8, 0xFFFFFF);
}

void PaintConfirm(const PrinterData& d) {
    Header("Hủy bản in?");
    Text(g_body, 16, 52, 288, &qd_t16, C().text, d.file + " đã in được " + std::to_string(d.percent) + "%.",
         LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    Text(g_body, 16, 112, 288, &qd_t16, C().muted, "Bản in đã hủy không thể in tiếp.", LV_TEXT_ALIGN_LEFT,
         LV_LABEL_LONG_WRAP);
    Button(16, 178, 140, 50, "Không", kActBack, Look::kMain, &qd_b20);
    Button(164, 178, 140, 50, "Hủy in", kActCancel, Look::kDanger, &qd_b20);
}

void PaintFind(const PrinterLink::Scan& scan) {
    Header("Tìm máy in", scan.running ? "Đang tìm " + std::to_string(scan.percent) + "%" : "", kAmber);
    Bar(16, 42, 288, 6, scan.percent, kGreen);
    int y = 58;
    for (int i = 0; i < static_cast<int>(scan.found.size()) && i < kMaxRows; ++i) {
        const auto& f = scan.found[i];
        std::string text = f.host;
        if (f.denied) {
            text += " · cần cấp quyền";
        } else if (!f.name.empty()) {
            text += " · " + f.name;
        }
        Button(16, y, 288, 38, text, kActPick + i, i == 0 ? Look::kMain : Look::kPlain);
        y += 43;
    }
    if (scan.found.empty()) {
        const std::string text = scan.running          ? "Đang dò mạng WiFi này, mất khoảng nửa phút. Hãy bật máy in."
                                 : scan.error.empty() ? "Không thấy máy in Klipper nào. Kiểm tra máy đã bật và cùng "
                                                        "mạng WiFi, hoặc nhập IP bằng tay."
                                                      : scan.error;
        Text(g_body, 16, 70, 288, &qd_t16, C().muted, text, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    }
    if (scan.running) {
        Button(16, 190, 184, 40, "Nhập IP", kActType);
    } else {
        Button(16, 190, 88, 40, "Tìm lại", kActRescan);
        Button(112, 190, 88, 40, "Nhập IP", kActType);
    }
    Button(208, 190, 96, 40, "Đóng", kActClose);
}

void PaintType() {
    lv_obj_t* field = Box(g_body, 12, 8, 296, 38, 8, C().card);
    lv_obj_set_style_border_width(field, 2, 0);
    lv_obj_set_style_border_color(field, lv_color_hex(g_type_error.empty() ? C().border : C().danger), 0);
    if (g_type_error.empty()) {
        Text(field, 10, 4, 270, &qd_b20, C().text, g_input + "_");
    } else {
        Text(field, 10, 9, 270, &qd_t16, C().danger, g_type_error);
    }
    static const char kKeys[] = "123456789.0:";
    for (int i = 0; i < 12; ++i) {
        Button(12 + (i % 3) * 68, 54 + (i / 3) * 46, 62, 40, std::string(1, kKeys[i]), kActKey + kKeys[i], Look::kPlain,
               &qd_b20);
    }
    Button(220, 54, 88, 40, "Xóa", kActErase);
    Button(220, 100, 88, 86, "Lưu", kActSave, Look::kMain, &qd_b20);
    Button(220, 192, 88, 40, "Quay lại", kActBack);
}

constexpr int kQrMaxVersion = 5;    // 37 modules, far more than "http://192.168.100.241/4821" needs
constexpr int kQrBytes = ((kQrMaxVersion * 4 + 17) * (kQrMaxVersion * 4 + 17) + 7) / 8 + 1;
uint8_t g_qr[kQrBytes];

void DrawQr(lv_event_t* e) {
    const int n = qrcodegen_getSize(g_qr);
    lv_area_t box;
    lv_obj_get_coords(static_cast<lv_obj_t*>(lv_event_get_current_target(e)), &box);
    const int px = 124 / n;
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

void PaintPhone(const PrinterData& d, const PrinterLink::Scan& scan, const std::string& url) {
    Header("Chọn máy in");
    if (url.empty()) {
        Text(g_body, 16, 60, 288, &qd_t16, C().muted,
             PrinterLink::NetworkPrefix().empty() ? "Chưa có WiFi. Có thể nhập IP máy in ở trang cấu hình WiFi."
                                                  : "Đang mở trang cho điện thoại...",
             LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    } else {
        // Dark on white with a quiet zone, in both themes: phones read that best.
        lv_obj_t* paper = Box(g_body, 164, 42, 144, 144, 8, 0xFFFFFF);
        uint8_t temp[kQrBytes];
        if (qrcodegen_encodeText(url.c_str(), temp, g_qr, 1 /* medium */, 1, kQrMaxVersion, -1 /* auto mask */, true)) {
            lv_obj_add_event_cb(paper, DrawQr, LV_EVENT_DRAW_MAIN_END, nullptr);
        }
        if (g_phone_saved) {
            Text(g_body, 16, 46, 140, &qd_b20, kGreen, "Đã lưu");
            Text(g_body, 16, 74, 140, &qd_t16, C().text, d.host, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
        } else {
            Text(g_body, 16, 44, 142, &qd_t16, C().text, "Dùng điện thoại cùng WiFi quét mã", LV_TEXT_ALIGN_LEFT,
                 LV_LABEL_LONG_WRAP);
            Text(g_body, 16, 116, 142, &qd_t12, C().muted,
                 scan.running ? "Đang tìm máy in " + std::to_string(scan.percent / 10 * 10) + "%"
                              : "Tìm thấy " + std::to_string(scan.found.size()) + " máy in");
        }
        Text(g_body, 16, 142, 142, &qd_t12, C().muted, "Hoặc mở Chrome, gõ:");
    }
    if (!url.empty()) {
        Text(g_body, 16, 190, 288, &qd_b20, C().text, url.substr(7));
    }
    Text(g_body, 16, 218, 288, &qd_t12, C().muted, "BOOT: bấm để đóng");
}

// ---- behaviour -----------------------------------------------------------------------------------
void GoTo(Page page) {
    if (g_page == Page::kFind && page != Page::kFind) PrinterLink::GetInstance().StopScan();
    if (g_page == Page::kPhone && page != Page::kPhone) PrinterLink::GetInstance().ClosePhonePage();
    g_page = page;
    g_key.clear();
}

void DoClose() {
    if (!g_open) return;
    GoTo(Page::kStatus);
    g_open = false;
    g_then_bed = 0;
    PrinterLink::GetInstance().SetWatching(false);
}

void DoOpen() {
    g_open = true;
    g_idle = 0;
    g_over_talk = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
    g_auto_phone = !g_touch;
    GoTo(Page::kStatus);
    auto& link = PrinterLink::GetInstance();
    link.SetWatching(true);
    link.DismissFinished();
}

void DoPhone() {
    auto& link = PrinterLink::GetInstance();
    const auto data = link.Get();
    if (!g_open || g_page == Page::kPhone || data.access != PrinterAccess::kAllowed) return;
    g_phone_saves = link.SaveCount();
    g_phone_saved = 0;
    g_idle = 0;
    GoTo(Page::kPhone);
    link.OpenPhonePage();
}

void Say(const std::string& why) {
    if (!why.empty()) PrinterLink::GetInstance().SetNotice(why);
}

void Handle(int action) {
    auto& link = PrinterLink::GetInstance();
    if (action >= kActPick) {
        const auto scan = link.GetScan();
        const size_t i = action - kActPick;
        if (i < scan.found.size()) {
            link.SaveHost(scan.found[i].host);
            GoTo(Page::kStatus);
        }
        return;
    }
    if (action >= kActKey) {
        g_type_error.clear();
        if (g_input.size() < 21) g_input += static_cast<char>(action - kActKey);
        return;
    }
    switch (action) {
        case kActClose: DoClose(); break;
        case kActPauseResume:
            link.Request(link.Get().state == PrintState::kPaused ? PrinterLink::Command::kResume
                                                                 : PrinterLink::Command::kPause);
            break;
        case kActAskCancel: GoTo(Page::kConfirm); break;
        case kActCancel:
            link.Request(PrinterLink::Command::kCancel);
            GoTo(Page::kStatus);
            break;
        case kActBack: GoTo(g_page == Page::kType ? Page::kFind : g_page == Page::kAgain ? Page::kControl : Page::kStatus); break;
        case kActControl: GoTo(Page::kControl); break;
        case kActPla:
        case kActPetg: {
            const std::string why = link.Set("nozzle", action == kActPla ? 210 : 240);
            Say(why);
            if (why.empty()) g_then_bed = action == kActPla ? 60 : 75;
            break;
        }
        case kActCooldown: Say(link.Request(PrinterLink::Command::kCooldown)); break;
        case kActHome: Say(link.Request(PrinterLink::Command::kHome)); break;
        case kActRestart: Say(link.Request(PrinterLink::Command::kRestart)); break;
        case kActAskAgain: {
            const auto last = link.Get().last;
            if (last.path.empty() || !last.exists) {
                Say("Không có file để in lại");
            } else {
                GoTo(Page::kAgain);
            }
            break;
        }
        case kActAgain:
            Say(link.Print(link.Get().last.path));
            GoTo(Page::kStatus);
            break;
        case kActFind:
            GoTo(Page::kFind);
            link.StartScan();
            break;
        case kActRescan: link.StartScan(); break;
        case kActType:
            GoTo(Page::kType);
            g_type_error.clear();
            g_input = PrinterLink::NetworkPrefix();
            break;
        case kActErase:
            g_type_error.clear();
            if (!g_input.empty()) g_input.pop_back();
            break;
        case kActSave:
            if (g_input.empty() || !link.SaveHost(g_input)) {
                g_type_error = "IP chưa đúng, vd 192.168.1.15";
            } else {
                GoTo(Page::kStatus);
            }
            break;
        default: break;
    }
}

// Everything that is drawn, as text: the page is rebuilt only when it changes.
std::string Key(const PrinterData& d, const std::string& doing, const std::string& notice,
                const PrinterLink::Scan& scan, const std::string& url) {
    char buf[200];
    std::string key = std::to_string(static_cast<int>(g_page)) + (g_night ? "n" : "d");
    switch (g_page) {
        case Page::kFind:
            return key + std::to_string(scan.percent) + (scan.running ? "r" : "s") + std::to_string(scan.found.size());
        case Page::kPhone:
            return key + url + "|" + std::to_string(scan.percent / 10) + (scan.running ? "r" : "s") +
                   std::to_string(scan.found.size()) + "|" + (g_phone_saved ? d.host : "");
        case Page::kType:
            return key + g_input + "|" + g_type_error;
        case Page::kControl:
            return key + doing + "|" + notice;
        case Page::kStop:
            return key + std::to_string(g_stop_ticks);
        default:
            snprintf(buf, sizeof(buf), "|%d %d %d|%d %d %d|%d %d|%d %d %d %d|", (int)d.access, (int)d.conn,
                     (int)d.state, d.percent, (d.left_s + 30) / 60, d.left_s < 0 ? (d.done_s + 30) / 60 : 0, d.layer,
                     d.layers, d.nozzle, d.nozzle_target, d.bed, d.bed_target);
            return key + buf + std::to_string(g_finish) + "|" + d.file + "|" + std::to_string(d.last.ended) + d.last.file + "|" + d.host + "|" + d.message + "|" + doing + "|" + notice;
    }
}

void Build() {
    g_root = Box(lv_screen_active(), 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, kDay.bg);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_CLICKABLE);   // touches must not reach the home screen below
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    g_body = Box(g_root, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, kDay.bg);
}

bool Touching() {
    for (lv_indev_t* in = lv_indev_get_next(nullptr); in; in = lv_indev_get_next(in)) {
        if (lv_indev_get_type(in) == LV_INDEV_TYPE_POINTER && lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED) return true;
    }
    return false;
}

void Show(bool show) {
    if (show && !g_root) Build();
    if (g_shown.load() != show) {
        g_shown = show;
        if (show) {
            lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clean(g_body);
            g_key.clear();
        }
    }
    // The home screen moves itself to the front when a conversation ends.
    if (show && lv_obj_get_index(g_root) != static_cast<int32_t>(lv_obj_get_child_count(lv_obj_get_parent(g_root))) - 1) {
        lv_obj_move_foreground(g_root);
    }
}

void OnTick(lv_timer_t*) {
    if (g_open_req.exchange(false)) DoOpen();
    if (g_close_req.exchange(false)) DoClose();
    if (g_phone_req.exchange(false)) DoPhone();
    if (g_stop_req.exchange(false)) {
        if (!g_open) DoOpen();
        g_auto_phone = false;
        g_stop_ticks = 0;
        GoTo(Page::kStop);
    }
    if (const int action = g_action; action != kActNone) {
        g_action = kActNone;
        if (g_open) Handle(action);
    }
    if (!g_open) {
        if (g_shown) Show(false);
        return;
    }

    if (g_page == Page::kStop) {
        if (gpio_get_level(BOOT_BUTTON_GPIO) != 0) {
            GoTo(Page::kStatus);
        } else if (++g_stop_ticks >= kStopTicks) {
            PrinterLink::GetInstance().EmergencyStop();
            GoTo(Page::kStatus);
        }
    }
    if (g_then_bed > 0 && PrinterLink::GetInstance().Doing().empty()) {
        Say(PrinterLink::GetInstance().Set("bed", g_then_bed));
        g_then_bed = 0;
    }

    const bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    if (idle) g_over_talk = false;
    const bool ringing = Planner::GetInstance().Ringing();
    Show(((idle || g_over_talk) && !ringing) || g_page == Page::kStop);
    if (!g_shown) return;

    auto& link = PrinterLink::GetInstance();
    const auto data = link.Get();
    if (g_auto_phone && data.access != PrinterAccess::kUnknown) {
        g_auto_phone = false;
        if (data.conn == PrinterConn::kNone) DoPhone();
    }
    if (g_page == Page::kPhone) {
        if (!g_phone_saved && link.SaveCount() != g_phone_saves && data.conn != PrinterConn::kConnecting) {
            g_phone_saved = 1;
        }
        if (g_phone_saved && ++g_phone_saved > kPhoneSavedTicks) GoTo(Page::kStatus);
    }
    const auto scan = g_page == Page::kFind || g_page == Page::kPhone ? link.GetScan() : PrinterLink::Scan();
    if (g_page == Page::kConfirm && !data.Active()) GoTo(Page::kStatus);   // it ended while we were asking
    if ((g_page == Page::kControl || g_page == Page::kAgain) && (data.Active() || data.conn != PrinterConn::kOnline)) GoTo(Page::kStatus);

    if (Touching() || (scan.running && g_page == Page::kFind)) g_idle = 0;
    if (++g_idle > (g_page == Page::kPhone ? kPhoneIdleTicks : kIdleTicks)) {
        if (g_page == Page::kStatus && data.Active()) {
            g_idle = 0;
        } else if (g_page == Page::kConfirm) {
            GoTo(Page::kStatus);
            g_idle = 0;
        } else {
            DoClose();
            Show(false);
            return;
        }
    }

    g_night = Night();
    const auto doing = link.Doing();
    const auto notice = link.Notice();
    const std::string url = g_page == Page::kPhone ? link.PhoneUrl() : "";
    UpdateFinish(data);
    const std::string key = Key(data, doing, notice, scan, url);
    // Not while a finger is down: rebuilding would swallow the click.
    if (key == g_key || (Touching() && !g_key.empty())) return;
    g_key = key;
    lv_obj_clean(g_body);
    lv_obj_set_style_bg_color(g_body, lv_color_hex(C().bg), 0);
    switch (g_page) {
        case Page::kStatus: PaintStatus(data, doing, notice); break;
        case Page::kControl: PaintControl(doing, notice); break;
        case Page::kAgain: PaintAgain(data); break;
        case Page::kStop: PaintStop(); break;
        case Page::kConfirm: PaintConfirm(data); break;
        case Page::kFind: PaintFind(scan); break;
        case Page::kType: PaintType(); break;
        case Page::kPhone: PaintPhone(data, scan, url); break;
    }
    lv_obj_update_layout(g_body);   // a touch that lands before the next frame must find the new buttons
}

}  // namespace

namespace PrinterView {

void Init(bool has_touch) {
    g_touch = has_touch;
    lv_timer_create(OnTick, kTickMs, nullptr);
}

void Open() { g_open_req = true; }

void Close() { g_close_req = true; }

bool HandleBoot() {
    if (!g_shown.load() || g_touch) return false;
    g_close_req = true;
    return true;
}

bool HandleEmergency() {
    if (!PrinterLink::GetInstance().Get().Active()) return false;
    g_stop_req = true;
    return true;
}

bool HandleBootLong() {
    if (!g_shown.load() || g_touch) return false;
    g_phone_req = true;
    return true;
}

}  // namespace PrinterView
