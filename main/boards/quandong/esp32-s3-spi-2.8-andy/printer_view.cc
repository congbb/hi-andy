#include "printer_view.h"

#include <driver/gpio.h>
#include <lvgl.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "application.h"
#include "config.h"
#include "planner.h"
#include "printer_link.h"

// Part of LVGL (src/misc/cache/instance/lv_image_cache.h) but not reached through lvgl.h.
extern "C" void lv_image_cache_drop(const void* src);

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

enum class Page { kStatus, kConfirm, kFind, kType, kPhone, kControl, kAdjust, kMove, kAgain, kAskStop, kStop, kMachine, kForget };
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
    kActAskStop,
    kActStopNow,
    kActMove,
    kActStep,
    kActAdjustNozzle,
    kActAdjustBed,
    kActAdjustSpeed,
    kActAdjustFan,
    kActAdjustFlow,
    kActMinus,
    kActPlus,
    kActApply,
    kActMachine,     // page with: change printer / forget printer
    kActAskForget,
    kActForget,
    kActPhone,       // the QR code page (boards without touch)
    kActMoveKeys = 60,  // + X- X+ Y- Y+ Z- Z+ retract extrude
    kActKey = 100,      // + character
    kActPick = 1000,    // + index in the scan result
};

constexpr uint32_t kTickMs = 200;
constexpr int kIdleTicks = 60 * 1000 / kTickMs;     // closes by itself after a minute, unless printing
constexpr int kPhoneIdleTicks = 5 * kIdleTicks;     // time to fetch the phone
constexpr int kPhoneSavedTicks = 5000 / kTickMs;    // the phone shows the result before its page goes away
constexpr int kStopTicks = 2000 / kTickMs;          // held this much longer = emergency stop
constexpr int kWatchTicks = 800 / kTickMs;
constexpr int kMaxRows = 3;

std::atomic<bool> g_open_req{false};
std::atomic<bool> g_close_req{false};
std::atomic<bool> g_phone_req{false};
std::atomic<bool> g_stop_req{false};
std::atomic<bool> g_shown{false};
int g_stop_ticks = 0;
std::atomic<bool> g_stop_watch{false};       // BOOT opened the control page and is still down: holding on stops the printer

// Boards without touch work the control pages with BOOT: click = next key, held = press it.
constexpr uint32_t kHoldMs = 700;
constexpr uint32_t kLongMs = 1900;         // the board's long press (2 s) comes next
std::atomic<bool> g_control_req{false};
std::atomic<bool> g_machine_req{false};
std::atomic<bool> g_list_req{false};
std::atomic<bool> g_find_req{false};       // asked by voice: look for printers       // BOOT held on the QR page after a scan: pick a printer on the board itself    // BOOT held while the printer is offline: change or forget it
std::atomic<bool> g_status_req{false};
std::atomic<bool> g_key_page{false};       // such a page is on the screen
std::atomic<bool> g_press_keys{false};     // the last press of BOOT began on it
std::atomic<uint32_t> g_press_at{0};       // 0 = not pressed
std::atomic<int> g_clicks{0};
std::atomic<bool> g_select{false};
std::vector<int> g_keys;                   // actions on the page, in the order BOOT walks through them
int g_focus = 0;
int g_control_focus = 0;
bool g_armed = false;                      // held long enough, letting go presses the key
bool g_was_active = false;
int g_step = 10;                           // millimetres

struct Adjust {
    const char* what = "";                 // see PrinterModel::BuildSet
    const char* title = "";
    int value = 0, step = 5, low = 0, high = 100;
    bool degrees = false;
};
Adjust g_adjust;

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
Page g_stop_back = Page::kStatus;   // after letting go of BOOT on the red page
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

// ---- the part from the slicer's picture, in place of the vase -----------------------------------
// Decoded once per file into a small buffer of its own: decoding the PNG at each redraw would be slow. Only
// its outline is kept: it is painted in layers like the vase (the picture itself looked out of place).
constexpr int kThumbWidth = 112;
constexpr int kThumbTop = 46;          // below the parked nozzle
constexpr int kThumbLayer = 4;         // rows per painted layer, as the vase
std::shared_ptr<const std::string> g_thumb_png;   // what g_thumb was made from
std::string g_thumb_path;
lv_draw_buf_t* g_thumb = nullptr;
std::vector<uint8_t> g_thumb_alpha;    // the outline, one byte per pixel of g_thumb
int g_thumb_gen = 0;                   // goes up when g_thumb changes, so the page is rebuilt
lv_image_dsc_t g_png_dsc;              // the PNG handed to LVGL's decoder

void DropThumb() {
    if (!g_thumb) return;
    lv_image_cache_drop(g_thumb);      // LVGL remembers images by address
    lv_draw_buf_destroy(g_thumb);
    g_thumb = nullptr;
}

// PNG -> the part alone (transparent border cut off), scaled to fit max_w x max_h. nullptr when it cannot.
lv_draw_buf_t* MakeThumb(const std::string& png, int max_w, int max_h) {
    if (png.size() < 24) return nullptr;
    auto be32 = [&](size_t at) {
        return static_cast<int>(static_cast<uint8_t>(png[at]) << 24 | static_cast<uint8_t>(png[at + 1]) << 16 |
                                static_cast<uint8_t>(png[at + 2]) << 8 | static_cast<uint8_t>(png[at + 3]));
    };
    const int w = be32(16), h = be32(20);
    if (w < 8 || h < 8 || w > 600 || h > 600) return nullptr;

    g_png_dsc = {};
    g_png_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    g_png_dsc.header.cf = LV_COLOR_FORMAT_RAW_ALPHA;
    g_png_dsc.header.w = w;
    g_png_dsc.header.h = h;
    g_png_dsc.data_size = png.size();
    g_png_dsc.data = reinterpret_cast<const uint8_t*>(png.data());

    // Let LVGL decode it by drawing it once into a canvas of the same size.
    lv_draw_buf_t* full = lv_draw_buf_create(w, h, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    if (!full) return nullptr;
    lv_draw_buf_clear(full, nullptr);
    lv_obj_t* screen = lv_obj_create(nullptr);
    lv_obj_t* canvas = lv_canvas_create(screen);
    lv_canvas_set_draw_buf(canvas, full);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = &g_png_dsc;
    const lv_area_t all = {0, 0, w - 1, h - 1};
    lv_draw_image(&layer, &dsc, &all);
    lv_canvas_finish_layer(canvas, &layer);
    lv_obj_delete(screen);
    lv_image_cache_drop(&g_png_dsc);
    g_png_dsc.data = nullptr;

    const uint32_t stride = full->header.stride;
    auto px = [&](int x, int y) { return full->data + y * stride + x * 4; };   // B G R A
    int x1 = w, y1 = h, x2 = -1, y2 = -1;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (px(x, y)[3] > 24) {
                x1 = std::min(x1, x), x2 = std::max(x2, x);
                y1 = std::min(y1, y), y2 = std::max(y2, y);
            }
        }
    }
    if (x2 < 0) {   // nothing visible: the decoder failed
        lv_draw_buf_destroy(full);
        return nullptr;
    }
    const int bw = x2 - x1 + 1, bh = y2 - y1 + 1;
    const float scale = std::min(static_cast<float>(max_w) / bw, static_cast<float>(max_h) / bh);
    const int ow = std::clamp(static_cast<int>(bw * scale + 0.5f), 1, max_w);
    const int oh = std::clamp(static_cast<int>(bh * scale + 0.5f), 1, max_h);
    lv_draw_buf_t* out = lv_draw_buf_create(ow, oh, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    if (out) {
        // Average of the source pixels under each new one, weighted by their alpha so edges stay clean.
        for (int oy = 0; oy < oh; ++oy) {
            const int sy1 = y1 + oy * bh / oh, sy2 = std::max(sy1 + 1, y1 + (oy + 1) * bh / oh);
            uint8_t* row = out->data + oy * out->header.stride;
            for (int ox = 0; ox < ow; ++ox) {
                const int sx1 = x1 + ox * bw / ow, sx2 = std::max(sx1 + 1, x1 + (ox + 1) * bw / ow);
                uint32_t b = 0, g = 0, r = 0, a = 0, n = 0;
                for (int y = sy1; y < sy2; ++y) {
                    for (int x = sx1; x < sx2; ++x) {
                        const uint8_t* p = px(x, y);
                        b += p[0] * p[3], g += p[1] * p[3], r += p[2] * p[3], a += p[3], ++n;
                    }
                }
                uint8_t* q = row + ox * 4;
                q[0] = a ? b / a : 0, q[1] = a ? g / a : 0, q[2] = a ? r / a : 0, q[3] = a / n;
            }
        }
    }
    lv_draw_buf_destroy(full);
    return out;
}

int SceneBed() { return g_touch ? 156 : 196; }

// Follows the picture the link has for the current file. Runs in the LVGL task.
void UpdateThumb() {
    std::string path;
    auto png = PrinterLink::GetInstance().Thumbnail(&path);
    if (png == g_thumb_png) return;
    g_thumb_png = png;
    g_thumb_path = path;
    DropThumb();
    g_thumb_alpha.clear();
    if (png) g_thumb = MakeThumb(*png, kThumbWidth, SceneBed() - kThumbTop);
    if (g_thumb) {
        const int w = g_thumb->header.w, h = g_thumb->header.h;
        g_thumb_alpha.resize(w * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const uint8_t a = g_thumb->data[y * g_thumb->header.stride + x * 4 + 3];
                g_thumb_alpha[y * w + x] = a < 40 ? 0 : a > 128 ? 255 : a;   // crisp edges, faint specks dropped
            }
        }
    }
    ++g_thumb_gen;
}

// Paints the outline: the printed layers in two greens like the vase, the rest pale.
void PaintThumb(int printed_rows, uint32_t ghost) {
    const int w = g_thumb->header.w, h = g_thumb->header.h;
    for (int y = 0; y < h; ++y) {
        const int up = h - 1 - y;   // rows from the bed
        const uint32_t color = up < printed_rows ? ((up / kThumbLayer) % 2 ? 0x17A08F : 0x0E8073) : ghost;
        uint8_t* row = g_thumb->data + y * g_thumb->header.stride;
        for (int x = 0; x < w; ++x) {
            uint8_t* q = row + x * 4;
            q[0] = color & 0xFF, q[1] = (color >> 8) & 0xFF, q[2] = (color >> 16) & 0xFF, q[3] = g_thumb_alpha[y * w + x];
        }
    }
}

struct Scene {
    int bed = 0;          // y of the bed
    int done = 0;         // layers already printed
    bool job = false;     // show the rest of the part and put the nozzle on it
    bool extruding = false;
    bool hot_nozzle = false, hot_bed = false;
    bool picture = false; // the slicer's picture instead of the vase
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
    int ny = s.job ? s.bed - s.done * kLayerHeight : 44;
    int nx = s.job ? kMid + kVase[std::min(s.done, kSceneLayers - 1)] - 12 : 112;
    if (s.picture && g_thumb) {
        // The part stands on the bed, the nozzle works on the top printed layer.
        const int w = g_thumb->header.w, h = g_thumb->header.h;
        const lv_area_t at = {box.x1 + kMid - w / 2, box.y1 + s.bed - h, box.x1 + kMid - w / 2 + w - 1, box.y1 + s.bed - 1};
        lv_draw_image_dsc_t img;
        lv_draw_image_dsc_init(&img);
        img.src = g_thumb;
        lv_draw_image(layer, &img, &at);
        const int printed = s.done * h / kSceneLayers;
        if (s.job) {
            ny = std::max(44, s.bed - printed);
            nx = kMid;
        }
    } else {
        for (int i = 0; i < (s.job ? kSceneLayers : s.done); ++i) {
            const bool solid = i < s.done;
            rect(kMid - kVase[i], s.bed - (i + 1) * kLayerHeight, 2 * kVase[i], solid ? kLayerHeight : kLayerHeight - 2, solid ? 2 : 1,
                 solid ? (i % 2 ? 0x17A08F : 0x0E8073) : ghost);
        }
    }
    rect(15, ny - 30, 122, 5, 0, metal);
    rect(nx - 13, ny - 38, 26, 21, 4, body);
    rect(nx - 7, ny - 17, 14, 6, 1, hot);
    rect(nx - 4, ny - 11, 8, 5, 1, hot);
    rect(nx - 2, ny - 6, 4, 6, 1, s.extruding ? 0xFFC83D : metal);
    rect(22, s.bed, 108, 6, 2, body);
    rect(30, s.bed + 6, 92, 3, 1, s.hot_bed ? kHot : metal);
}

void PaintScene(int done, bool job, bool extruding, bool hot_nozzle, bool hot_bed, bool picture) {
    g_scene = {SceneBed(), done, job, extruding, hot_nozzle, hot_bed, picture};
    if (picture && g_thumb) {   // the page is rebuilt when the percent changes, so is the painting
        PaintThumb(done * static_cast<int>(g_thumb->header.h) / kSceneLayers, g_night ? 0x1C3833 : 0xC3DDD6);
        lv_image_cache_drop(g_thumb);
    }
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
            Text(g_body, 16, 204, 288, &qd_t12, C().muted,
                 d.conn == PrinterConn::kNone ? "BOOT: bấm để đóng, giữ 2 giây để chọn máy in"
                                              : "BOOT: bấm để đóng, giữ 2 giây: đổi/gỡ máy in");
        } else if (d.conn == PrinterConn::kNotReady) {
            Button(16, 190, 184, 40, "Khởi động lại", kActRestart, Look::kMain);
            Button(208, 190, 96, 40, "Đóng", kActClose);
        } else {
            Button(16, 190, 184, 40, d.conn == PrinterConn::kNone ? "Tìm máy in" : "Đổi, gỡ máy in",
                   d.conn == PrinterConn::kNone ? kActFind : kActMachine, d.conn == PrinterConn::kNone ? Look::kMain : Look::kPlain);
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
               active || d.state == PrintState::kError, d.state == PrintState::kPrinting, d.nozzle_target > 0, d.bed_target > 0,
               g_thumb && !d.path.empty() && g_thumb_path == d.path && (counted || d.state == PrintState::kError));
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
        Text(g_body, x, 216, w + 8, &qd_t12, C().muted, "Giữ 2 giây: điều khiển");
    } else if (active) {
        Button(12, 193, 104, 40, paused ? "In tiếp" : "Tạm dừng", kActPauseResume, Look::kMain);
        Button(124, 193, 108, 40, "Điều khiển", kActControl);
        Button(240, 193, 68, 40, "Đóng", kActClose);
    } else {
        Button(16, 193, 184, 40, "Điều khiển", kActControl, Look::kMain);
        Button(208, 193, 96, 40, "Đóng", kActClose);
    }
}

// ---- control page ---------------------------------------------------------------------------------
enum class Tone { kPlain, kMain, kDanger, kWarm };

// A key with a small caption above its text. The one BOOT is on gets a ring (boards without touch).
void Tile(int x, int y, int w, int h, const std::string& caption, const std::string& text, int action, Tone tone = Tone::kPlain,
          const lv_font_t* font = &qd_t16) {
    const bool focus = !g_touch && static_cast<int>(g_keys.size()) == g_focus;
    const uint32_t red_bg = g_night ? 0x3A1512 : 0xFBE3E0;
    const uint32_t bg = tone == Tone::kMain ? C().main : tone == Tone::kDanger ? red_bg : focus && g_armed ? C().track : C().card;
    const uint32_t edge = tone == Tone::kMain ? C().main : tone == Tone::kDanger ? C().danger : C().border;
    const uint32_t color = tone == Tone::kMain     ? C().main_text
                           : tone == Tone::kDanger ? C().danger
                           : tone == Tone::kWarm   ? (g_night ? 0xFF9A5C : 0xB8470F)
                                                   : C().text;
    g_keys.push_back(action);
    lv_obj_t* b = Box(g_body, x, y, w, h, 9, bg);
    lv_obj_set_style_border_width(b, 1, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(edge), 0);
    lv_obj_set_style_opa(b, LV_OPA_60, LV_STATE_PRESSED);
    if (focus) {
        lv_obj_set_style_outline_width(b, g_armed ? 5 : 3, 0);
        lv_obj_set_style_outline_pad(b, g_armed ? 0 : 1, 0);
        lv_obj_set_style_outline_color(b, lv_color_hex(g_night ? 0x2FC4B0 : 0x0E8073), 0);
    }
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, OnButton, LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(action)));
    if (!caption.empty()) {
        Text(b, 2, 2, w - 6, &qd_t12, tone == Tone::kPlain || tone == Tone::kWarm ? C().muted : color, caption, LV_TEXT_ALIGN_CENTER);
        Text(b, 2, 18, w - 6, font, color, text, LV_TEXT_ALIGN_CENTER);
    } else {
        Text(b, 2, (h - 2 - lv_font_get_line_height(font)) / 2, w - 6, font, color, text, LV_TEXT_ALIGN_CENTER);
    }
}

void Grid(int i, const std::string& caption, const std::string& text, int action, Tone tone = Tone::kPlain) {
    Tile(10 + (i % 3) * 102, 62 + (i / 3) * 52, 96, 46, caption, text, action, tone);
}

void Gauge(int x, bool nozzle, int now, int target, int limit) {
    const bool hot = target > 0;
    if (nozzle) NozzleIcon(x, 11, hot ? kHot : C().muted); else BedIcon(x - 1, 12, hot ? kHot : C().muted);
    const std::string value = Temperature(now, 0);
    Text(g_body, x + 22, 5, 54, &qd_b20, C().text, value);
    Text(g_body, x + 25 + TextWidth(&qd_b20, value), 12, 44, &qd_t12, C().muted, hot ? "/" + std::to_string(target) : "tắt");
    Box(g_body, x, 38, 92, 5, 2, g_night ? 0x1C3833 : 0xBFD9D2);
    const int full = hot ? target : limit > 0 ? limit : nozzle ? 300 : 110;
    const int w = 92 * std::clamp(now, 0, full) / full;
    if (w > 3) Box(g_body, x, 38, w, 5, 2, hot ? kHot : C().muted);
}

// Temperatures and state, the same on all control pages.
void PaintTop(const PrinterData& d) {
    Box(g_body, 0, 0, DISPLAY_WIDTH, 54, 0, g_night ? 0x0B1F1C : 0xDDEFEA);
    Gauge(12, true, d.nozzle, d.nozzle_target, d.limits.nozzle);
    Gauge(124, false, d.bed, d.bed_target, d.limits.bed);
    std::string state, detail;
    if (d.Active()) {
        state = d.state == PrintState::kPaused ? "Tạm dừng" : "Đang in";
        detail = std::to_string(d.percent) + "%";
    } else {
        state = d.state == PrintState::kError ? "Báo lỗi" : "Đang rảnh";
        if (d.homed.find('z') != std::string::npos) {
            char buf[24];
            snprintf(buf, sizeof(buf), "Z %.1f", d.pos[2]);
            detail = buf;
        }
    }
    Text(g_body, 224, 7, 86, &qd_t12, C().muted, state, LV_TEXT_ALIGN_RIGHT);
    Text(g_body, 224, d.Active() ? 23 : 25, 86, d.Active() ? &qd_b20 : &qd_t16, C().text, detail, LV_TEXT_ALIGN_RIGHT);
}

// Last line: what the printer is doing, why it refused, or how to use the button.
void PaintHint(const std::string& doing, const std::string& notice) {
    const std::string& text = doing.empty() ? notice : doing;
    if (text.empty()) {
        Text(g_body, 8, 219, 304, &qd_t12, C().muted,
             g_touch   ? "Chạm để chọn, hoặc ra lệnh bằng giọng nói"
             : g_armed ? "Thả nút ra để chọn"
                       : "BOOT: bấm để chuyển ô, giữ để chọn",
             LV_TEXT_ALIGN_CENTER);
        return;
    }
    const bool wide = TextWidth(&qd_t12, text) > 304;
    if (wide) Box(g_body, 0, 198, DISPLAY_WIDTH, 42, 0, C().card);
    Text(g_body, 8, wide ? 202 : 219, 304, &qd_t12, doing.empty() ? C().danger : C().text, text, LV_TEXT_ALIGN_CENTER,
         LV_LABEL_LONG_WRAP);
}

std::string Percent(int value) { return value < 0 ? "--" : std::to_string(value) + "%"; }

std::string Degrees(int target) { return target > 0 ? std::to_string(target) + "°" : "Tắt"; }

void PaintControl(const PrinterData& d, const std::string& doing, const std::string& notice) {
    PaintTop(d);
    if (d.Active()) {
        Grid(0, "Bản in", d.state == PrintState::kPaused ? "In tiếp" : "Tạm dừng", kActPauseResume, Tone::kMain);
        Grid(1, "Bản in", "Hủy in", kActAskCancel, Tone::kDanger);
        Grid(2, "Khẩn cấp", "Dừng máy", kActAskStop, Tone::kDanger);
        Grid(3, "Đầu in", Degrees(d.nozzle_target), kActAdjustNozzle, Tone::kWarm);
        Grid(4, "Bàn in", Degrees(d.bed_target), kActAdjustBed, Tone::kWarm);
        Grid(5, "Tốc độ in", Percent(d.speed), kActAdjustSpeed);
        Grid(6, "Quạt", Percent(d.fan), kActAdjustFan);
        Grid(7, "Dòng nhựa", Percent(d.flow), kActAdjustFlow);
    } else {
        Grid(0, "Nung PLA", "210/60°", kActPla, Tone::kWarm);
        Grid(1, "Nung PETG", "240/75°", kActPetg, Tone::kWarm);
        Grid(2, "Nhiệt độ", "Tắt hết", kActCooldown);
        Grid(3, d.last.file.empty() ? "Bản gần nhất" : d.last.file, "In lại", kActAskAgain, Tone::kMain);
        Grid(4, "Các trục", "Về gốc", kActHome);
        Grid(5, "Trục, nhựa", "Di chuyển", kActMove);
        Grid(6, "Quạt", Percent(d.fan), kActAdjustFan);
        Grid(7, "Máy in", "Đổi, gỡ", kActMachine);
    }
    Grid(8, "", "Quay lại", kActBack);
    if (g_touch) {   // the gauges open the same page as the tiles, also while the printer is idle
        for (const int i : {0, 1}) {
            lv_obj_t* o = Box(g_body, 4 + i * 112, 0, 108, 54, 0, 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
            lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(o, OnButton, LV_EVENT_CLICKED,
                                reinterpret_cast<void*>(static_cast<intptr_t>(i ? kActAdjustBed : kActAdjustNozzle)));
        }
    }
    PaintHint(doing, notice);
}

void PaintAdjust(const PrinterData& d, const std::string& doing, const std::string& notice) {
    PaintTop(d);
    const Adjust& a = g_adjust;
    const std::string number = std::to_string(a.value), unit = a.degrees ? "°" : "%";
    const int wide = TextWidth(&qd_n58, number);
    Text(g_body, 10, 62, 300, &qd_t16, C().text, a.title, LV_TEXT_ALIGN_CENTER);
    Tile(14, 96, 70, 62, "", "-" + std::to_string(a.step), kActMinus, Tone::kPlain, &qd_b20);
    Tile(236, 96, 70, 62, "", "+" + std::to_string(a.step), kActPlus, Tone::kPlain, &qd_b20);
    Text(g_body, 157 - wide / 2, 102, wide + 4, &qd_n58, a.degrees ? (g_night ? 0xFF9A5C : 0xB8470F) : C().text, number);
    Text(g_body, 160 + wide / 2, a.degrees ? 98 : 121, 24, &qd_b20, C().muted, unit);
    Text(g_body, 90, 149, 140, &qd_t12, C().muted, "Từ " + std::to_string(a.low) + " đến " + std::to_string(a.high) + unit,
         LV_TEXT_ALIGN_CENTER);
    Tile(164, 172, 142, 40, "", a.value == 0 ? "Tắt" : "Đặt " + number + unit, kActApply, Tone::kMain);
    Tile(14, 172, 142, 40, "", "Quay lại", kActBack);
    PaintHint(doing, notice);
}

void PaintMove(const PrinterData& d, const std::string& doing, const std::string& notice) {
    PaintTop(d);
    Tile(10, 112, 48, 46, "", "X-", kActMoveKeys + 0);
    Tile(118, 112, 48, 46, "", "X+", kActMoveKeys + 1);
    Tile(64, 164, 48, 46, "", "Y-", kActMoveKeys + 2);
    Tile(64, 60, 48, 46, "", "Y+", kActMoveKeys + 3);
    Tile(182, 112, 60, 46, "", "Z-", kActMoveKeys + 4);
    Tile(182, 60, 60, 46, "", "Z+", kActMoveKeys + 5);
    Tile(250, 112, 60, 46, "", "Rút", kActMoveKeys + 6);
    Tile(250, 60, 60, 46, "", "Đùn", kActMoveKeys + 7);
    Tile(182, 164, 60, 46, "Mỗi lần", std::to_string(g_step) + "mm", kActStep);
    Tile(64, 112, 48, 46, "", "Gốc", kActHome, Tone::kMain);
    Tile(250, 164, 60, 46, "", "Xong", kActBack);
    PaintHint(doing, notice);
}

void Question(const std::string& title, const std::string& text, const std::string& more, const std::string& yes, int action,
              Tone tone) {
    Header(title);
    Text(g_body, 16, 50, 288, &qd_t16, C().text, text, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    Text(g_body, 16, 106, 288, &qd_t16, C().muted, more, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    Tile(16, 164, 140, 48, "", "Không", kActBack, Tone::kPlain, &qd_b20);
    Tile(164, 164, 140, 48, "", yes, action, tone, &qd_b20);
    PaintHint("", "");
}

void PaintAgain(const PrinterData& d) {
    Question("In lại?", d.last.file, "Bàn in đã dọn trống chưa? Máy sẽ tự nung và chạy ngay.", "In ngay", kActAgain, Tone::kMain);
}

void PaintAskStop() {
    Question("Dừng khẩn cấp?", "Máy ngắt nhiệt và động cơ ngay, bản in sẽ hỏng.", "Dùng khi máy in gặp sự cố.", "Dừng ngay", kActStopNow,
             Tone::kDanger);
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
    Question("Hủy bản in?", d.file + " đã in được " + std::to_string(d.percent) + "%.", "Bản in đã hủy không thể in tiếp.", "Hủy in",
             kActCancel, Tone::kDanger);
}

void PaintMachine(const PrinterData& d) {
    Header("Máy in đang dùng");
    Text(g_body, 16, 50, 288, &qd_b20, C().text, d.host);
    Text(g_body, 16, 84, 288, &qd_t16, C().muted,
         d.conn == PrinterConn::kOnline ? "Đổi sang máy in khác, hoặc gỡ để mạch ngắt kết nối máy in này."
                                        : "Không thấy máy in này. Đổi sang máy khác, hoặc gỡ để mạch thôi tìm nó.",
         LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    Tile(16, 164, 92, 48, "", "Quay lại", kActBack);
    Tile(114, 164, 92, 48, "", "Đổi máy", kActFind, Tone::kMain);
    Tile(212, 164, 92, 48, "", "Gỡ máy", kActAskForget, Tone::kDanger);
    PaintHint("", "");
}

void PaintForget(const PrinterData& d) {
    Question("Gỡ máy in?", "Mạch sẽ ngắt kết nối và quên máy in " + d.host + ".",
             "Máy in vẫn chạy bình thường. Muốn dùng lại thì chọn Tìm máy in.", "Gỡ máy in", kActForget, Tone::kDanger);
}

void PaintFind(const PrinterLink::Scan& scan) {
    Header("Tìm máy in",
           scan.running         ? "Đang tìm " + std::to_string(scan.percent) + "%"
           : scan.found.empty() ? ""
                                : std::string(g_touch ? "Chạm để chọn" : "Giữ BOOT để chọn"),
           scan.running ? kAmber : kGreen);
    Bar(16, 42, 288, 6, scan.percent, scan.running ? kAmber : kGreen);
    int y = 58;
    for (int i = 0; i < static_cast<int>(scan.found.size()) && i < kMaxRows; ++i) {
        const auto& f = scan.found[i];
        std::string text = "Kết nối " + f.host;
        if (f.denied) {
            text += " · cần cấp quyền";
        } else if (!f.name.empty()) {
            text += " · " + f.name;
        }
        if (g_touch) {
            Button(16, y, 288, 38, text, kActPick + i, i == 0 ? Look::kMain : Look::kPlain);
        } else {
            Tile(16, y, 288, 38, "", text, kActPick + i, i == 0 ? Tone::kMain : Tone::kPlain);
        }
        y += 43;
    }
    if (scan.found.empty() && scan.running) {
        Text(g_body, 16, 64, 288, &qd_b20, kAmber, "Đang dò máy in... " + std::to_string(scan.percent) + "%");
        Text(g_body, 16, 96, 288, &qd_t16, C().muted, "Mất khoảng nửa phút. Hãy bật máy in, để cùng mạng WiFi với thiết bị.",
             LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    } else if (scan.found.empty()) {
        const std::string text = scan.running          ? "Đang dò mạng WiFi này, mất khoảng nửa phút. Hãy bật máy in."
                                 : scan.error.empty() ? "Không thấy máy in Klipper nào. Kiểm tra máy đã bật và cùng "
                                                        "mạng WiFi, hoặc nhập IP bằng tay."
                                                      : scan.error;
        Text(g_body, 16, 70, 288, &qd_t16, C().muted, text, LV_TEXT_ALIGN_LEFT, LV_LABEL_LONG_WRAP);
    }
    if (!g_touch) {
        Tile(16, 190, 92, 40, "", "Tìm lại", kActRescan);
        Tile(114, 190, 92, 40, "", "Điện thoại", kActPhone);
        Tile(212, 190, 92, 40, "", "Đóng", kActClose);
        return;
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
            if (scan.running) {
                Text(g_body, 16, 102, 142, &qd_b20, kAmber, "Đang dò " + std::to_string(scan.percent / 10 * 10) + "%");
                Bar(16, 129, 136, 7, scan.percent, kAmber);
            } else {
                Text(g_body, 16, 108, 142, &qd_t16, scan.found.empty() ? C().muted : kGreen,
                     scan.found.empty() ? "Chưa thấy máy in" : "Tìm thấy " + std::to_string(scan.found.size()) + " máy in");
            }
        }
        Text(g_body, 16, 142, 142, &qd_t12, C().muted, "Hoặc mở Chrome, gõ:");
    }
    if (!url.empty()) {
        Text(g_body, 16, 190, 288, &qd_b20, C().text, url.substr(7));
    }
    Text(g_body, 16, 218, 288, &qd_t12, C().muted,
         !scan.running && !scan.found.empty() && !g_phone_saved ? "BOOT: bấm để đóng, giữ để chọn trên màn hình"
                                                                 : "BOOT: bấm để đóng");
}

// ---- behaviour -----------------------------------------------------------------------------------
void GoTo(Page page) {
    if (g_page == Page::kFind && page != Page::kFind) PrinterLink::GetInstance().StopScan();
    if (g_page == Page::kPhone && page != Page::kPhone) PrinterLink::GetInstance().ClosePhonePage();
    if (g_page == Page::kControl && page != Page::kControl) g_control_focus = g_focus;
    g_page = page;
    g_focus = page == Page::kControl ? g_control_focus : page == Page::kAdjust ? 1 : 0;
    g_clicks = 0;
    g_select = false;
    g_key.clear();
}

bool KeyPage(Page page) {
    return page == Page::kControl || page == Page::kAdjust || page == Page::kMove || page == Page::kAgain || page == Page::kAskStop ||
           page == Page::kConfirm;
}

bool NavPage(Page page) { return KeyPage(page) || page == Page::kMachine || page == Page::kForget || page == Page::kFind; }

void DoClose() {
    if (!g_open) return;
    GoTo(Page::kStatus);
    g_open = false;
    g_then_bed = 0;
    PrinterLink::GetInstance().SetWatching(false);
}

void DoOpen() {
    if (g_open && KeyPage(g_page)) {     // a spoken command while the control page is open: stay there
        g_idle = 0;
        g_over_talk = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
        return;
    }
    g_open = true;
    g_control_focus = 0;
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
    g_key_page = false;
    link.OpenPhonePage();
}

void Say(const std::string& why) {
    if (!why.empty()) PrinterLink::GetInstance().SetNotice(why);
}

void OpenAdjust(int action) {
    const auto d = PrinterLink::GetInstance().Get();
    const bool printing = d.state == PrintState::kPrinting;
    Adjust a;
    switch (action) {
        case kActAdjustNozzle:
            a = {"nozzle", "Nhiệt độ đầu in", d.nozzle_target > 0 ? d.nozzle_target : 200, 5, printing ? 150 : 0, d.limits.nozzle, true};
            break;
        case kActAdjustBed: a = {"bed", "Nhiệt độ bàn in", d.bed_target > 0 ? d.bed_target : 60, 5, 0, d.limits.bed, true}; break;
        case kActAdjustSpeed: a = {"speed", "Tốc độ in", d.speed, 10, 10, 300, false}; break;
        case kActAdjustFan: a = {"fan", "Quạt làm mát", std::max(0, d.fan), 10, 0, 100, false}; break;
        default: a = {"flow", "Dòng nhựa", d.flow, 5, 50, 150, false}; break;
    }
    if (a.high <= a.low) {
        Say("Chưa đọc được giới hạn nhiệt của máy in, đợi vài giây");
        return;
    }
    a.value = std::clamp(a.value, a.low, a.high);
    g_adjust = a;
    GoTo(Page::kAdjust);
}

void MoveKey(int key) {
    static const char* const kWhat[] = {"move_x", "move_y", "move_z", "extrude"};
    Say(PrinterLink::GetInstance().Set(kWhat[key / 2], key % 2 ? g_step : -g_step));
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
    if (action >= kActMoveKeys && action < kActMoveKeys + 8) {
        MoveKey(action - kActMoveKeys);
        return;
    }
    switch (action) {
        case kActClose: DoClose(); break;
        case kActPauseResume:
            Say(link.Request(link.Get().state == PrintState::kPaused ? PrinterLink::Command::kResume : PrinterLink::Command::kPause));
            break;
        case kActAskStop: GoTo(Page::kAskStop); break;
        case kActStopNow:
            link.EmergencyStop();
            GoTo(Page::kStatus);
            break;
        case kActMove: GoTo(Page::kMove); break;
        case kActStep: g_step = g_step == 10 ? 1 : 10; break;
        case kActAdjustNozzle:
        case kActAdjustBed:
        case kActAdjustSpeed:
        case kActAdjustFan:
        case kActAdjustFlow: OpenAdjust(action); break;
        case kActMinus:
        case kActPlus:
            // Steps land on round numbers, whatever the value was: 208 goes to 210, not 213.
            g_adjust.value = action == kActPlus ? (g_adjust.value / g_adjust.step + 1) * g_adjust.step
                                                : (g_adjust.value - 1) / g_adjust.step * g_adjust.step;
            g_adjust.value = std::clamp(g_adjust.value, g_adjust.low, g_adjust.high);
            break;
        case kActApply: {
            const std::string why = link.Set(g_adjust.what, g_adjust.value);
            Say(why);
            if (why.empty()) GoTo(Page::kControl);
            break;
        }
        case kActAskCancel: GoTo(Page::kConfirm); break;
        case kActCancel:
            Say(link.Request(PrinterLink::Command::kCancel));
            GoTo(Page::kStatus);
            break;
        case kActBack:
            if (g_page == Page::kMachine || g_page == Page::kForget) {
                const auto d = link.Get();
                GoTo(d.conn == PrinterConn::kOnline && d.access == PrinterAccess::kAllowed ? Page::kControl : Page::kStatus);
                break;
            }
            GoTo(g_page == Page::kType ? Page::kFind : KeyPage(g_page) && g_page != Page::kControl ? Page::kControl : Page::kStatus);
            break;
        case kActMachine: GoTo(Page::kMachine); break;
        case kActPhone: DoPhone(); break;
        case kActAskForget: GoTo(Page::kForget); break;
        case kActForget:
            link.SaveHost("");
            GoTo(Page::kStatus);
            Say("Đã gỡ máy in khỏi mạch");
            break;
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
            if (!g_touch) {
                DoPhone();
                break;
            }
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
            return key + std::to_string(scan.percent) + (scan.running ? "r" : "s") + std::to_string(scan.found.size()) + "|" +
                   std::to_string(g_focus) + (g_armed ? "a" : "-");
        case Page::kPhone:
            return key + url + "|" + std::to_string(scan.percent / 10) + (scan.running ? "r" : "s") +
                   std::to_string(scan.found.size()) + "|" + (g_phone_saved ? d.host : "");
        case Page::kType:
            return key + g_input + "|" + g_type_error;
        case Page::kControl:
        case Page::kAdjust:
        case Page::kMove:
            snprintf(buf, sizeof(buf), "|%d %d|%d %d %d %d|%d %d %d|%d %d|%d %d|%d %d|%s %.1f|", (int)d.state, d.percent, d.nozzle,
                     d.nozzle_target, d.bed, d.bed_target, d.fan, d.speed, d.flow, d.limits.nozzle, d.limits.bed, g_focus, (int)g_armed,
                     g_adjust.value, g_step, d.homed.substr(0, 8).c_str(), d.pos[2]);
            return key + buf + d.last.file + "|" + doing + "|" + notice;
        case Page::kAgain:
        case Page::kAskStop:
        case Page::kConfirm:
            return key + std::to_string(g_focus) + (g_armed ? "a" : "-") + std::to_string(d.percent) + d.file + "|" + d.last.file;
        case Page::kStop:
            return key + std::to_string(g_stop_ticks);
        case Page::kMachine:
        case Page::kForget:
            return key + std::to_string(g_focus) + (g_armed ? "a" : "-") + std::to_string(static_cast<int>(d.conn)) + d.host;
        default:
            snprintf(buf, sizeof(buf), "|%d %d %d|%d %d %d|%d %d|%d %d %d %d|", (int)d.access, (int)d.conn,
                     (int)d.state, d.percent, (d.left_s + 30) / 60, d.left_s < 0 ? (d.done_s + 30) / 60 : 0, d.layer,
                     d.layers, d.nozzle, d.nozzle_target, d.bed, d.bed_target);
            return key + buf + std::to_string(g_finish) + "|" + std::to_string(g_thumb_gen) + "|" + d.file + "|" + std::to_string(d.last.ended) + d.last.file + "|" + d.host + "|" + d.message + "|" + doing + "|" + notice;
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
    if (g_list_req.exchange(false) && g_page == Page::kPhone && !g_phone_saved &&
        !PrinterLink::GetInstance().GetScan().found.empty()) {
        GoTo(Page::kFind);
        g_phone_req = false;
        g_machine_req = false;
        g_control_req = false;
    }
    if (g_phone_req.exchange(false)) DoPhone();
    if (g_find_req.exchange(false)) {
        if (!g_open) DoOpen();
        g_auto_phone = false;
        if (g_touch) {
            GoTo(Page::kFind);
        } else if (g_page != Page::kPhone) {
            DoPhone();
        }
        PrinterLink::GetInstance().StartScan();
    }
    if (g_machine_req.exchange(false) && g_open) GoTo(Page::kMachine);
    if (g_status_req.exchange(false)) {     // asked for by name: leaves the control page, unlike DoOpen()
        if (g_open && KeyPage(g_page)) GoTo(Page::kStatus);
        if (g_page != Page::kStop) DoOpen();
    }
    if (g_control_req.exchange(false)) {
        if (!g_open) DoOpen();
        const auto d = PrinterLink::GetInstance().Get();
        if (!KeyPage(g_page) && d.access == PrinterAccess::kAllowed && d.conn == PrinterConn::kOnline) {
            g_auto_phone = false;
            g_control_focus = 0;
            GoTo(Page::kControl);
        }
    }
    if (g_stop_req.exchange(false)) {
        if (!g_open) DoOpen();
        g_auto_phone = false;
        g_stop_ticks = 0;
        g_stop_back = KeyPage(g_page) ? Page::kControl : Page::kStatus;
        GoTo(Page::kStop);
    }
    // Held on after the control page opened: the red page takes over, still 4 s in all.
    if (g_stop_watch) {
        if (gpio_get_level(BOOT_BUTTON_GPIO) != 0) {
            g_stop_watch = false;
            g_stop_ticks = 0;
        } else if (++g_stop_ticks >= kWatchTicks) {
            g_stop_watch = false;
            if (g_open && PrinterLink::GetInstance().Get().Active()) {
                g_stop_back = Page::kControl;
                GoTo(Page::kStop);
            }
        }
    }
    if (const int action = g_action; action != kActNone) {
        g_action = kActNone;
        if (g_open) Handle(action);
    }
    if (!g_open) {
        g_key_page = false;
        if (g_shown) Show(false);
        return;
    }

    if (g_page == Page::kStop) {
        if (gpio_get_level(BOOT_BUTTON_GPIO) != 0) {
            GoTo(g_stop_back);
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
    if (!g_shown) {
        g_key_page = false;
        return;
    }

    auto& link = PrinterLink::GetInstance();
    const auto data = link.Get();
    UpdateThumb();
    // A print began or ended: the tiles change their meaning, so nothing that was pressed before counts.
    if (data.Active() != g_was_active) {
        g_was_active = data.Active();
        g_control_focus = g_focus = 0;
        g_clicks = 0;
        g_select = false;
        if (KeyPage(g_page)) GoTo(Page::kControl);
        g_press_keys = false;
    }
    if (KeyPage(g_page) && (data.conn != PrinterConn::kOnline || data.access != PrinterAccess::kAllowed)) GoTo(Page::kStatus);
    if ((g_page == Page::kMachine || g_page == Page::kForget) && data.conn == PrinterConn::kNone) GoTo(Page::kStatus);
    if (NavPage(g_page) && !g_touch && !g_key.empty()) {
        if (const int clicks = g_clicks.exchange(0); clicks > 0 && !g_keys.empty()) {
            g_focus = (g_focus + clicks) % static_cast<int>(g_keys.size());
            g_idle = 0;
        }
        if (g_select.exchange(false) && g_focus < static_cast<int>(g_keys.size())) {
            g_idle = 0;
            Handle(g_keys[g_focus]);
        }
    }
    const uint32_t press_at = g_press_at;
    g_armed = press_at != 0 && g_press_keys && lv_tick_elaps(press_at) >= kHoldMs;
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

    if (Touching() || (scan.running && g_page == Page::kFind)) g_idle = 0;
    if (++g_idle > (g_page == Page::kPhone ? kPhoneIdleTicks : kIdleTicks)) {
        if (g_page == Page::kStatus && data.Active()) {
            g_idle = 0;
        } else if (KeyPage(g_page) && data.Active()) {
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
    g_keys.clear();
    lv_obj_clean(g_body);
    lv_obj_set_style_bg_color(g_body, lv_color_hex(C().bg), 0);
    switch (g_page) {
        case Page::kStatus: PaintStatus(data, doing, notice); break;
        case Page::kControl: PaintControl(data, doing, notice); break;
        case Page::kAdjust: PaintAdjust(data, doing, notice); break;
        case Page::kMove: PaintMove(data, doing, notice); break;
        case Page::kAskStop: PaintAskStop(); break;
        case Page::kAgain: PaintAgain(data); break;
        case Page::kStop: PaintStop(); break;
        case Page::kConfirm: PaintConfirm(data); break;
        case Page::kFind: PaintFind(scan); break;
        case Page::kType: PaintType(); break;
        case Page::kPhone: PaintPhone(data, scan, url); break;
        case Page::kMachine: PaintMachine(data); break;
        case Page::kForget: PaintForget(data); break;
    }
    g_key_page = !g_touch && NavPage(g_page);
    lv_obj_update_layout(g_body);   // a touch that lands before the next frame must find the new buttons
}

}  // namespace

namespace PrinterView {

void Init(bool has_touch) {
    g_touch = has_touch;
    lv_timer_create(OnTick, kTickMs, nullptr);
}

void Open() { g_open_req = true; }

void OpenControl() {
    g_status_req = false;
    g_control_req = true;
}

void OpenStatus() {
    g_control_req = false;
    g_status_req = true;
}

void OpenFind() {
    g_control_req = false;
    g_status_req = false;
    g_find_req = true;
}

void Close() { g_close_req = true; }

void HandlePress(bool down, bool lit) {
    if (down) {
        g_press_keys = g_key_page && lit;    // on a dark screen the press only wakes it
        g_press_at = lv_tick_get() | 1;
        return;
    }
    const uint32_t at = g_press_at.exchange(0);
    if (at == 0 || !g_press_keys) return;
    const uint32_t held = lv_tick_elaps(at);
    if (held < kHoldMs) {
        g_clicks++;
    } else if (held < kLongMs || !PrinterLink::GetInstance().Get().Active()) {
        g_select = true;
    }
}

bool HandleBoot() {
    if (!g_shown.load() || g_touch) return false;
    if (!g_press_keys.load()) g_close_req = true;   // on the control pages HandlePress has done the work
    return true;
}

bool HandleEmergency() {
    if (!PrinterLink::GetInstance().Get().Active()) return false;
    if (g_shown.load() && !g_touch && !g_key_page.load()) {
        g_stop_ticks = 0;
        g_stop_watch = true;
        g_control_req = true;
    } else {
        g_stop_req = true;
    }
    return true;
}

bool HandleBootLong() {
    if (!g_shown.load() || g_touch) return false;
    if (g_key_page.load()) return true;
    const auto data = PrinterLink::GetInstance().Get();
    g_list_req = true;       // only acts on the QR page with printers found
    if (data.conn == PrinterConn::kOnline && data.access == PrinterAccess::kAllowed) {
        g_control_req = true;
    } else if (data.conn == PrinterConn::kNone) {
        g_phone_req = true;
    } else {
        g_machine_req = true;
    }
    return true;
}

}  // namespace PrinterView
