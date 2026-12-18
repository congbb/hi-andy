#include "idle_screen.h"

#include <esp_log.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <lvgl.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <ctime>
#include <mutex>
#include <vector>

#include "application.h"
#include "battery.h"
#include "board.h"
#include "config.h"
#include "fw_update.h"
#include "display/display.h"
#include "home_info.h"
#include "media_player.h"
#include "planner.h"
#include "printer_link.h"
#include "bt_speaker.h"
#include "printer_view.h"
#include "settings.h"

#define TAG "IdleScreen"

LV_FONT_DECLARE(qd_n9);
LV_FONT_DECLARE(qd_t12);
LV_FONT_DECLARE(qd_t16);
LV_FONT_DECLARE(qd_b20);
LV_FONT_DECLARE(qd_n58);
LV_FONT_DECLARE(qd_d76);
extern "C" const lv_image_dsc_t qd_logo;

namespace {

// ---- palettes: light by day, dark in the evening -------------------------------------------------
enum Role { R_NONE, R_BG, R_PANEL, R_PANEL_TEXT, R_TEXT, R_MUTED, R_CARD, R_BORDER, R_TILE, R_ACCENT, R_COUNT };
const uint32_t kDay[R_COUNT] = {0x000000, 0xF2F5F3, 0xFFC83D, 0x3A2600, 0x12261E, 0x51675D,
                                0xFFFFFF, 0xD5E0DA, 0xFFF1C9, 0xA66A00};
const uint32_t kNight[R_COUNT] = {0x000000, 0x120F08, 0x2E2208, 0xFFD66B, 0xF2EBDD, 0xA89B7C,
                                  0x1D1810, 0x3A3020, 0x1D1810, 0xFFC83D};
const uint32_t kAqiColor[6] = {0x2E9E5B, 0xC9A100, 0xE08A00, 0xD64545, 0x8E3FB0, 0x7A1F3A};
const char* const kWeekday[7] = {"Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"};

struct Styled {
    lv_obj_t* obj;
    Role bg = R_NONE, text = R_NONE, border = R_NONE;
};

// ---- messages from other tasks (applied in the LVGL timer) ---------------------------------------
struct Pending {
    std::mutex m;
    bool toast_new = false;
    std::string toast;
    int toast_ms = 0;
    bool alert_on = false, alert_new = false;
    std::string alert_title, alert_sub;
    bool np_on = false, np_new = false;
    std::string np_title, np_kind;
} P;

std::atomic<bool> g_visible{false};
std::atomic<int> g_level{0};

// ---- widgets -------------------------------------------------------------------------------------
std::vector<Styled> g_styled;
lv_obj_t *g_root, *g_panel, *g_month, *g_day, *g_weekday, *g_divider, *g_lunar_cap, *g_lunar, *g_canchi;
lv_obj_t *g_hh, *g_colon, *g_mm, *g_status, *g_brand;
lv_obj_t *g_bat_body, *g_bat_fill, *g_bat_nub, *g_bat_num;
int g_bat_last = -2;
int g_bat_chg_last = -1;
lv_obj_t* g_bat_bolt = nullptr;
lv_obj_t *g_card, *g_icon, *g_temp, *g_hum, *g_desc;
lv_obj_t *g_tile_hdr[2], *g_tile_val[2], *g_tile_box[2];
lv_obj_t *g_foot;
lv_obj_t *g_np, *g_np_text, *g_np_bar[4];
lv_obj_t *g_pr, *g_pr_fill, *g_pr_text;     // 3D print progress, touch to open the printer page
lv_obj_t *g_alert, *g_alert_time, *g_alert_title, *g_alert_sub;
lv_obj_t *g_toast, *g_toast_text;
lv_timer_t* g_timer = nullptr;

bool g_night = false;
bool g_night_known = false;
bool g_alert_shown = false;
bool g_force = false;
bool g_np_shown = false;
bool g_pr_shown = false;
std::string g_pr_cache;
int64_t g_toast_until = 0;
uint32_t g_tick = 0;
constexpr uint32_t kRedraw = 0xFFFFFFFFu;   // 'draw the info again no matter what'
uint32_t g_info_version = kRedraw;
float g_level_smooth = 0;
int g_last_refresh_tick = -1000;
int g_icon_kind = -1;
int g_icon_day = -1;
std::string g_cache_hh, g_cache_mm, g_cache_day, g_cache_month, g_cache_wd, g_cache_status;

uint32_t Color(Role r) { return (g_night ? kNight : kDay)[r]; }

void Track(lv_obj_t* o, Role bg, Role text = R_NONE, Role border = R_NONE) {
    g_styled.push_back({o, bg, text, border});
}

lv_obj_t* Plain(lv_obj_t* parent, int x, int y, int w, int h) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h, int radius, Role bg) {
    lv_obj_t* o = Plain(parent, x, y, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    Track(o, bg);
    return o;
}

lv_obj_t* Label(lv_obj_t* parent, const lv_font_t* font, Role color, const char* text = "") {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_label_set_text(l, text);
    Track(l, R_NONE, color);
    return l;
}

lv_obj_t* FixedColor(lv_obj_t* parent, int x, int y, int w, int h, int radius, uint32_t color) {
    lv_obj_t* o = Plain(parent, x, y, w, h);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    return o;
}

void ApplyTheme() {
    for (auto& s : g_styled) {
        if (s.bg != R_NONE) lv_obj_set_style_bg_color(s.obj, lv_color_hex(Color(s.bg)), 0);
        if (s.text != R_NONE) lv_obj_set_style_text_color(s.obj, lv_color_hex(Color(s.text)), 0);
        if (s.border != R_NONE) lv_obj_set_style_border_color(s.obj, lv_color_hex(Color(s.border)), 0);
    }
    g_icon_kind = -1;  // the moon's cut-out uses the card colour: draw the icon again
}

// ---- weather icon, built from a few shapes -------------------------------------------------------
void Cloud(lv_obj_t* parent, int x, int y, uint32_t color) {
    FixedColor(parent, x + 2, y + 8, 12, 12, LV_RADIUS_CIRCLE, color);
    FixedColor(parent, x + 7, y + 3, 16, 16, LV_RADIUS_CIRCLE, color);
    FixedColor(parent, x + 16, y + 8, 12, 12, LV_RADIUS_CIRCLE, color);
    FixedColor(parent, x + 2, y + 10, 24, 10, 5, color);
}

void BuildIcon(int icon, bool day) {
    lv_obj_clean(g_icon);
    uint32_t card = Color(R_CARD);
    auto sun = [&](int x, int y, int d) {
        FixedColor(g_icon, x, y, d, d, LV_RADIUS_CIRCLE, 0xF2A100);
    };
    auto moon = [&](int x, int y, int d) {
        FixedColor(g_icon, x, y, d, d, LV_RADIUS_CIRCLE, 0xF3E7B0);
        FixedColor(g_icon, x + d / 2, y - d / 6, d - 2, d - 2, LV_RADIUS_CIRCLE, card);
    };
    switch (icon) {
        case 0:
            if (day) {
                lv_obj_t* halo = FixedColor(g_icon, 0, 0, 28, 28, LV_RADIUS_CIRCLE, 0xF2A100);
                lv_obj_set_style_bg_opa(halo, LV_OPA_30, 0);
                sun(6, 6, 16);
            } else {
                moon(5, 5, 18);
            }
            break;
        case 1:
            if (day) sun(0, 0, 14); else moon(0, 0, 14);
            Cloud(g_icon, 0, 8, 0xAAB8C2);
            break;
        case 2:
            Cloud(g_icon, 0, 4, 0x9AA9B3);
            break;
        case 3:
            for (int i = 0; i < 3; ++i) FixedColor(g_icon, 3, 6 + i * 7, 22, 3, 2, 0x9AA9B3);
            break;
        case 4:
            Cloud(g_icon, 0, 0, 0x8FA0AB);
            for (int i = 0; i < 3; ++i) FixedColor(g_icon, 6 + i * 7, 19, 3, 7, 2, 0x3C8DE0);
            break;
        case 5:
            Cloud(g_icon, 0, 0, 0x6B7A85);
            FixedColor(g_icon, 12, 17, 4, 9, 1, 0xF2C200);
            break;
        default:
            Cloud(g_icon, 0, 0, 0x9AA9B3);
            for (int i = 0; i < 3; ++i) FixedColor(g_icon, 6 + i * 8, 21, 4, 4, LV_RADIUS_CIRCLE, 0x7FB4E8);
            break;
    }
}

// ---- building the screen -------------------------------------------------------------------------
void MakeTile(int i, int x) {
    g_tile_box[i] = Box(g_root, x, 162, 77, 44, 8, R_TILE);
    g_tile_hdr[i] = Label(g_tile_box[i], &qd_t12, R_MUTED);
    lv_obj_align(g_tile_hdr[i], LV_ALIGN_TOP_MID, 0, 2);
    g_tile_val[i] = Label(g_tile_box[i], &qd_t16, R_TEXT);
    lv_obj_align(g_tile_val[i], LV_ALIGN_BOTTOM_MID, 0, -2);
}

void OnPrintLine(lv_event_t*) { PrinterView::Open(); }

void Build() {
    g_root = Plain(lv_screen_active(), 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    Track(g_root, R_BG);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    // left: the desk-calendar page
    g_panel = Box(g_root, 0, 0, 132, DISPLAY_HEIGHT, 0, R_PANEL);
    g_month = Label(g_panel, &qd_t16, R_PANEL_TEXT, "Tháng --");
    lv_obj_align(g_month, LV_ALIGN_TOP_MID, 0, 16);
    g_day = Label(g_panel, &qd_d76, R_PANEL_TEXT, "--");
    lv_obj_align(g_day, LV_ALIGN_TOP_MID, 0, 46);
    g_weekday = Label(g_panel, &qd_b20, R_PANEL_TEXT, "");
    lv_obj_align(g_weekday, LV_ALIGN_TOP_MID, 0, 114);
    g_divider = Box(g_panel, 26, 154, 80, 1, 0, R_PANEL_TEXT);
    lv_obj_set_style_bg_opa(g_divider, LV_OPA_40, 0);
    g_lunar_cap = Label(g_panel, &qd_t12, R_PANEL_TEXT, "Âm lịch");
    lv_obj_align(g_lunar_cap, LV_ALIGN_TOP_MID, 0, 162);
    g_lunar = Label(g_panel, &qd_b20, R_PANEL_TEXT, "--/--");
    lv_obj_align(g_lunar, LV_ALIGN_TOP_MID, 0, 180);
    g_canchi = Label(g_panel, &qd_t12, R_PANEL_TEXT, "");
    lv_obj_align(g_canchi, LV_ALIGN_TOP_MID, 0, 210);

    // right: status line, clock, weather. The logo always stays, its name gives way to an alarm or a timer.
    lv_obj_t* logo = lv_image_create(g_root);
    lv_image_set_src(logo, &qd_logo);
    lv_obj_set_pos(logo, 143, 2);
    // The letters and the battery are both 12 px high, on rows 8..19, level with the middle of the logo.
    g_brand = Label(g_root, &qd_t16, R_TEXT, "Bonion Cloud");
    lv_obj_set_pos(g_brand, 173, 1);
    g_status = Label(g_root, &qd_t12, R_MUTED);
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_DOT);
    lv_obj_set_width(g_status, 106);
    lv_obj_set_style_text_align(g_status, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(g_status, 172, 5);

    // battery, top right: the number inside the icon, or a bolt while charging (hidden when there is no reading)
    g_bat_body = Plain(g_root, 285, 8, 25, 12);
    lv_obj_set_style_radius(g_bat_body, 3, 0);
    lv_obj_set_style_border_width(g_bat_body, 1, 0);
    lv_obj_set_style_border_opa(g_bat_body, LV_OPA_COVER, 0);
    Track(g_bat_body, R_NONE, R_NONE, R_MUTED);
    g_bat_fill = FixedColor(g_bat_body, 1, 1, 21, 8, 2, 0x2E9E5B);
    static const lv_point_precise_t kBolt[] = {{5, 0}, {1, 5}, {4, 5}, {3, 9}, {7, 4}, {4, 4}, {5, 0}};
    g_bat_bolt = lv_line_create(g_bat_body);
    lv_line_set_points(g_bat_bolt, kBolt, 7);
    lv_obj_set_style_line_width(g_bat_bolt, 2, 0);
    lv_obj_set_style_line_color(g_bat_bolt, lv_color_hex(0xFFB000), 0);
    lv_obj_set_style_line_rounded(g_bat_bolt, true, 0);
    lv_obj_set_pos(g_bat_bolt, 7, 0);
    lv_obj_add_flag(g_bat_bolt, LV_OBJ_FLAG_HIDDEN);
    g_bat_num = Label(g_bat_body, &qd_n9, R_NONE, "");
    lv_obj_align(g_bat_num, LV_ALIGN_CENTER, 0, 0);
    g_bat_nub = Box(g_root, 310, 12, 2, 4, 1, R_MUTED);
    lv_obj_add_flag(g_bat_body, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_bat_nub, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* row = Plain(g_root, 142, 30, 172, 50);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 1, 0);
    g_hh = Label(row, &qd_n58, R_TEXT, "--");
    g_colon = Label(row, &qd_n58, R_ACCENT, ":");
    g_mm = Label(row, &qd_n58, R_TEXT, "--");

    g_card = Box(g_root, 146, 90, 164, 64, 10, R_CARD);
    lv_obj_set_style_border_width(g_card, 1, 0);
    Track(g_card, R_CARD, R_NONE, R_BORDER);
    g_icon = Plain(g_card, 10, 8, 28, 28);
    g_temp = Label(g_card, &qd_b20, R_TEXT, "--°C");
    lv_obj_set_pos(g_temp, 46, 4);
    g_hum = Label(g_card, &qd_t12, R_MUTED, "");
    lv_obj_align(g_hum, LV_ALIGN_TOP_RIGHT, -9, 11);
    g_desc = Label(g_card, &qd_t12, R_MUTED, "Đang cập nhật...");
    lv_label_set_long_mode(g_desc, LV_LABEL_LONG_DOT);
    lv_obj_set_width(g_desc, 144);
    lv_obj_set_pos(g_desc, 10, 40);

    MakeTile(0, 146);
    MakeTile(1, 233);

    g_foot = Label(g_root, &qd_t12, R_ACCENT, "");
    lv_label_set_long_mode(g_foot, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(g_foot, 164);
    lv_obj_set_style_text_align(g_foot, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(g_foot, 146, 216);

    // 3D print line, covers the holiday line while the printer works (music wins over both)
    g_pr = Box(g_root, 146, 209, 164, 28, 8, R_TILE);
    lv_obj_set_style_clip_corner(g_pr, true, 0);
    lv_obj_add_flag(g_pr, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_pr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_pr, OnPrintLine, LV_EVENT_CLICKED, nullptr);
    g_pr_fill = FixedColor(g_pr, 0, 24, 0, 4, 0, 0x2E9E5B);
    g_pr_text = Label(g_pr, &qd_t12, R_TEXT, "");
    lv_label_set_long_mode(g_pr_text, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(g_pr_text, 152);
    lv_obj_set_style_text_align(g_pr_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(g_pr_text, 6, 5);

    // now-playing strip, covers the holiday line while something plays
    g_np = Box(g_root, 146, 211, 164, 24, 8, R_ACCENT);
    lv_obj_add_flag(g_np, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < 4; ++i) {
        g_np_bar[i] = FixedColor(g_np, 9 + i * 6, 6, 3, 12, 1, 0xFFFFFF);
    }
    g_np_text = Label(g_np, &qd_t12, R_NONE, "");
    lv_obj_set_style_text_color(g_np_text, lv_color_hex(g_night ? 0x3A2600 : 0xFFFFFF), 0);
    lv_label_set_long_mode(g_np_text, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(g_np_text, 124);
    lv_obj_set_pos(g_np_text, 36, 3);

    // alarm / timer alert
    g_alert = FixedColor(g_root, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, 0xE08A00);
    lv_obj_add_flag(g_alert, LV_OBJ_FLAG_HIDDEN);
    g_alert_time = lv_label_create(g_alert);
    lv_obj_set_style_text_font(g_alert_time, &qd_n58, 0);
    lv_obj_set_style_text_color(g_alert_time, lv_color_hex(0x1A1200), 0);
    lv_label_set_text(g_alert_time, "--:--");
    lv_obj_align(g_alert_time, LV_ALIGN_TOP_MID, 0, 28);
    g_alert_title = lv_label_create(g_alert);
    lv_obj_set_style_text_font(g_alert_title, &qd_b20, 0);
    lv_obj_set_style_text_color(g_alert_title, lv_color_hex(0x1A1200), 0);
    lv_label_set_long_mode(g_alert_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(g_alert_title, 290);
    lv_obj_set_style_text_align(g_alert_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_alert_title, LV_ALIGN_TOP_MID, 0, 108);
    g_alert_sub = lv_label_create(g_alert);
    lv_obj_set_style_text_font(g_alert_sub, &qd_t16, 0);
    lv_obj_set_style_text_color(g_alert_sub, lv_color_hex(0x1A1200), 0);
    lv_label_set_long_mode(g_alert_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(g_alert_sub, 290);
    lv_obj_set_style_text_align(g_alert_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_alert_sub, LV_ALIGN_TOP_MID, 0, 140);
    lv_obj_t* hint = lv_label_create(g_alert);
    lv_obj_set_style_text_font(hint, &qd_t16, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x1A1200), 0);
    lv_label_set_text(hint, "Nhấn nút BOOT để tắt");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -22);

    // short messages
    g_toast = FixedColor(g_root, 12, 190, 296, 40, 12, 0x1E2B26);
    lv_obj_set_style_bg_opa(g_toast, LV_OPA_90, 0);
    lv_obj_add_flag(g_toast, LV_OBJ_FLAG_HIDDEN);
    g_toast_text = lv_label_create(g_toast);
    lv_obj_set_style_text_font(g_toast_text, &qd_t16, 0);
    lv_obj_set_style_text_color(g_toast_text, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_long_mode(g_toast_text, LV_LABEL_LONG_DOT);
    lv_obj_set_width(g_toast_text, 276);
    lv_obj_set_style_text_align(g_toast_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(g_toast_text);

    ApplyTheme();
    ESP_LOGI(TAG, "Home screen built");
}

// ---- updating ------------------------------------------------------------------------------------
void SetIfChanged(lv_obj_t* label, std::string& cache, const std::string& text) {
    if (cache != text) {
        cache = text;
        lv_label_set_text(label, text.c_str());
    }
}

bool ReadClock(struct tm* t) {
    time_t now = time(nullptr);
    localtime_r(&now, t);
    return t->tm_year >= 124;
}

void UpdateClock(const struct tm& t, bool valid, bool colon_on) {
    char buf[24];
    if (valid) {
        snprintf(buf, sizeof(buf), "%02d", t.tm_hour);
        SetIfChanged(g_hh, g_cache_hh, buf);
        snprintf(buf, sizeof(buf), "%02d", t.tm_min);
        SetIfChanged(g_mm, g_cache_mm, buf);
        snprintf(buf, sizeof(buf), "%02d", t.tm_mday);
        SetIfChanged(g_day, g_cache_day, buf);
        snprintf(buf, sizeof(buf), "Tháng %d", t.tm_mon + 1);
        SetIfChanged(g_month, g_cache_month, buf);
        SetIfChanged(g_weekday, g_cache_wd, kWeekday[t.tm_wday % 7]);
    }
    lv_obj_set_style_text_opa(g_colon, colon_on ? LV_OPA_COVER : LV_OPA_20, 0);
}

void UpdateInfo(const HomeData& d, const struct tm& t, bool time_ok) {
    char buf[96];
    if (d.valid && d.lunar_d > 0) {
        snprintf(buf, sizeof(buf), "%d/%d", d.lunar_d, d.lunar_m);
        lv_label_set_text(g_lunar, buf);
        lv_label_set_text(g_lunar_cap, d.lunar_leap ? "Âm lịch · nhuận" : "Âm lịch");
        lv_label_set_text(g_canchi, d.can_chi.c_str());
    }
    if (d.valid && d.has_wx) {
        snprintf(buf, sizeof(buf), "%d°C", d.temp);
        lv_label_set_text(g_temp, buf);
        snprintf(buf, sizeof(buf), "Ẩm %d%%", d.hum);
        lv_label_set_text(g_hum, buf);
        snprintf(buf, sizeof(buf), "%s · %s", d.desc.c_str(), d.city.c_str());
        lv_label_set_text(g_desc, buf);
        if (g_icon_kind != d.icon || g_icon_day != d.is_day) {
            g_icon_kind = d.icon;
            g_icon_day = d.is_day;
            BuildIcon(d.icon, d.is_day != 0);
        }
        // tile 1: rain
        if (d.rain_in >= 1 && d.rain_in <= 12) {
            lv_label_set_text(g_tile_hdr[0], "Mưa sau");
            snprintf(buf, sizeof(buf), "%d giờ", d.rain_in);
        } else {
            lv_label_set_text(g_tile_hdr[0], "Mưa sắp tới");
            snprintf(buf, sizeof(buf), "%d%%", d.pop3);
        }
        lv_label_set_text(g_tile_val[0], buf);
        // tile 2: air quality, or UV when the air service has no reading
        if (d.aqi >= 0) {
            lv_label_set_text(g_tile_hdr[1], "Không khí");
            snprintf(buf, sizeof(buf), "AQI %d", d.aqi);
            lv_label_set_text(g_tile_val[1], buf);
            int lv = std::clamp(d.aqi_lv, 0, 5);
            lv_obj_set_style_text_color(g_tile_val[1], lv_color_hex(kAqiColor[lv]), 0);
        } else {
            lv_label_set_text(g_tile_hdr[1], "Chỉ số UV");
            snprintf(buf, sizeof(buf), "%d", d.uv);
            lv_label_set_text(g_tile_val[1], buf);
            lv_obj_set_style_text_color(g_tile_val[1], lv_color_hex(Color(R_TEXT)), 0);
        }
    } else {
        lv_label_set_text(g_temp, "--°C");
        lv_label_set_text(g_hum, "");
        lv_label_set_text(g_desc, d.valid ? "Chưa có thời tiết" : "Đang cập nhật...");
    }
    // holiday line
    if (d.valid && d.holiday_days >= 0 && !d.holiday.empty()) {
        std::string name = d.holiday == "Tết Nguyên Đán" ? "Tết" : d.holiday;
        if (d.holiday_days == 0) {
            snprintf(buf, sizeof(buf), "Hôm nay: %s", d.holiday.c_str());
        } else if (d.holiday_days == 1) {
            snprintf(buf, sizeof(buf), "Ngày mai: %s", d.holiday.c_str());
        } else {
            snprintf(buf, sizeof(buf), "Còn %d ngày đến %s", d.holiday_days, name.c_str());
        }
        lv_label_set_text(g_foot, buf);
    } else {
        lv_label_set_text(g_foot, "");
    }
    (void)t;
    (void)time_ok;
}

void UpdateStatus() {
    std::string s = Planner::GetInstance().StatusText();
    if (s != g_cache_status) {
        if (s.empty()) lv_obj_remove_flag(g_brand, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(g_brand, LV_OBJ_FLAG_HIDDEN);
    }
    SetIfChanged(g_status, g_cache_status, s);

    // Calm percent (see Battery::Display): 5 % steps, no jump when the charger goes in or out.
    const bool busy = !Application::GetInstance().GetAudioService().IsIdle() || MediaPlayer::GetInstance().IsActive();
    int pct = Battery::Display(busy);   // -1 = no reading
    int chg = (pct >= 0 && Battery::Charging()) ? 1 : 0;
    if (chg != g_bat_chg_last) {
        g_bat_chg_last = chg;
        if (chg) {
            lv_obj_remove_flag(g_bat_bolt, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(g_bat_num, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_bat_bolt, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(g_bat_num, LV_OBJ_FLAG_HIDDEN);
        }
        g_bat_last = -2;   // the fill looks different: draw it again below
    }
    if (pct != g_bat_last) {
        g_bat_last = pct;
        if (pct < 0) {
            lv_obj_add_flag(g_bat_body, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(g_bat_nub, LV_OBJ_FLAG_HIDDEN);
        } else {
            char b[8];
            snprintf(b, sizeof(b), "%d", std::clamp(pct, 0, 100));
            lv_label_set_text(g_bat_num, b);
            // three colours: green, yellow below 40 %, red at 15 % and under
            const bool low = pct <= 15, mid = !low && pct < 40;
            if (chg) {                           // the level as a bar, under the bolt
                lv_obj_set_pos(g_bat_fill, 1, 1);
                lv_obj_set_size(g_bat_fill, std::max((21 * pct + 50) / 100, 3), 8);
                lv_obj_set_style_radius(g_bat_fill, 2, 0);
            } else {                             // all of it coloured: half empty behind a number looked like a flat cell
                lv_obj_set_pos(g_bat_fill, -1, -1);
                lv_obj_set_size(g_bat_fill, 25, 12);
                lv_obj_set_style_radius(g_bat_fill, 3, 0);
                lv_obj_set_style_text_color(g_bat_num, lv_color_hex(mid ? 0x2A1C00 : 0xFFFFFF), 0);
            }
            lv_obj_set_style_bg_color(g_bat_fill, lv_color_hex(low ? 0xD64545 : mid ? 0xE0A000 : chg ? 0x2E9E5B : 0x1F8A4C), 0);
            lv_obj_remove_flag(g_bat_body, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(g_bat_nub, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

// One line at the bottom right: music, else the 3D print, else the next holiday.
void UpdateFoot() {
    auto show = [](lv_obj_t* o, bool on) {
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    show(g_np, g_np_shown);
    show(g_pr, g_pr_shown && !g_np_shown);
    show(g_foot, !g_pr_shown && !g_np_shown);
}

void UpdatePrintLine() {
    int percent = 0;
    const std::string text = PrinterLink::GetInstance().HomeLine(&percent);
    if (text != g_pr_cache) {
        g_pr_cache = text;
        lv_label_set_text(g_pr_text, text.c_str());
        lv_obj_set_width(g_pr_fill, 164 * percent / 100);
    }
    if (g_pr_shown != !text.empty()) {
        g_pr_shown = !text.empty();
        UpdateFoot();
    }
}

void UpdateEqualizer() {
    float lvl = static_cast<float>(g_level.load()) / 100.0f;
    g_level_smooth = std::max(lvl, g_level_smooth * 0.8f);
    float v = 0.2f + 0.8f * g_level_smooth;
    for (int i = 0; i < 4; ++i) {
        float wobble = 0.55f + 0.45f * sinf(g_tick * 0.9f + i * 1.9f);
        int h = 3 + static_cast<int>(15.0f * v * wobble);
        lv_obj_set_size(g_np_bar[i], 3, h);
        lv_obj_set_pos(g_np_bar[i], 9 + i * 6, 20 - h);
    }
}

// Backlight = the darkest of: night home screen (40 %), sleep-mode dim (8 %), sleep-mode screen off (0).
std::atomic<bool> g_night_dim{false};
std::atomic<int> g_power_save{0};          // 0 normal, 1 dimmed, 2 screen off (sleep mode in the web config)
std::function<void()> g_wake;              // board: wakes the sleep timer (set once at boot)

void ApplyBacklight() {
    auto* backlight = Board::GetInstance().GetBacklight();
    if (!backlight) return;
    const int ps = g_power_save.load();
    if (ps >= 2) {
        backlight->SetBrightness(0);
    } else if (ps == 1) {
        backlight->SetBrightness(8);
    } else if (g_night_dim.load()) {
        backlight->SetBrightness(40);
    } else {
        backlight->RestoreBrightness();
    }
}

void SetBrightness(bool dim) {
    g_night_dim = dim;
    ApplyBacklight();
}


// ---- server page ---------------------------------------------------------------------------------
const char* const kPrivateOta = "https://go.bonion.cloud/ota/";
lv_obj_t *g_pk = nullptr, *g_pk_cur = nullptr, *g_pk_hint = nullptr, *g_pk_dot = nullptr;
lv_obj_t *g_pk_btn[2] = {nullptr, nullptr};
lv_obj_t* g_pk_close = nullptr;
lv_obj_t* g_pk_up = nullptr;        // "Cập nhật" button on the server page
lv_obj_t* g_pk_pr = nullptr;        // "Máy in 3D" button on the server page
// update page (opened from the server page)
lv_obj_t *g_up = nullptr, *g_up_msg = nullptr, *g_up_cur = nullptr, *g_up_hint = nullptr;
lv_obj_t *g_up_barbg = nullptr, *g_up_barfill = nullptr, *g_up_pct = nullptr, *g_up_go = nullptr, *g_up_close = nullptr;
bool g_up_open = false;
int g_up_sel = 0;                   // no-touch: 0 = main button, 1 = close
uint32_t g_up_idle = 0;
int g_up_key = -1;                  // what is painted now (state, progress, selection), -1 = repaint
std::atomic<bool> g_pk_open{false};
std::atomic<bool> g_boot_req{false};
std::atomic<bool> g_boot_long_req{false};
bool g_has_touch = true;     // false on boards without a touch panel: the server page is driven by BOOT
int g_pk_sel = 0;            // no-touch: 0 = xiaozhi.me, 1 = own server, 2 = update page, 3 = printer page, 4 = close
uint32_t g_pk_idle = 0;
int g_touch_mode = 0;
std::function<void(int)> g_touch_cb;

// 0 = xiaozhi.me (default), 1 = the owner's server, 2 = some other address
int CurrentServer() {
    Settings s("wifi", false);
    std::string url = s.GetString("ota_url");
    if (url.empty()) return 0;
    while (!url.empty() && url.back() == '/') url.pop_back();
    std::string own = kPrivateOta;
    while (!own.empty() && own.back() == '/') own.pop_back();
    return url == own ? 1 : 2;
}

void PickerRestart(lv_timer_t*) { esp_restart(); }

void PickerPaint() {
    int cur = CurrentServer();
    const char* names[3] = {"xiaozhi.me", "go.bonion.cloud", "địa chỉ tùy chỉnh"};
    char buf[96];
    snprintf(buf, sizeof(buf), "Đang dùng: %s", names[cur]);
    lv_label_set_text(g_pk_cur, buf);
    for (int i = 0; i < 2; i++) {
        bool on = (cur == i);
        lv_obj_set_style_bg_color(g_pk_btn[i], lv_color_hex(on ? 0xFFC83D : 0xFFFFFF), 0);
        lv_obj_set_style_border_color(g_pk_btn[i], lv_color_hex(on ? 0xA66A00 : 0xC9D4CE), 0);
        lv_obj_t* l = lv_obj_get_child(g_pk_btn[i], 0);
        lv_obj_set_style_text_color(l, lv_color_hex(on ? 0x3A2600 : 0x12261E), 0);
    }
    if (g_has_touch) {
        snprintf(buf, sizeof(buf), "Cảm ứng lệch? Bấm BOOT để đổi hướng (%d/4)", g_touch_mode + 1);
    } else {
        snprintf(buf, sizeof(buf), "BOOT: bấm để chuyển mục, giữ 2 giây để chọn");
        for (int i = 0; i < 2; i++) {
            lv_obj_set_style_border_width(g_pk_btn[i], g_pk_sel == i ? 5 : 2, 0);
            if (g_pk_sel == i) lv_obj_set_style_border_color(g_pk_btn[i], lv_color_hex(0x12261E), 0);
        }
        lv_obj_set_style_border_width(g_pk_up, g_pk_sel == 2 ? 4 : 2, 0);
        lv_obj_set_style_border_color(g_pk_up, lv_color_hex(g_pk_sel == 2 ? 0x12261E : 0xC9D4CE), 0);
        lv_obj_set_style_border_width(g_pk_pr, g_pk_sel == 3 ? 4 : 2, 0);
        lv_obj_set_style_border_color(g_pk_pr, lv_color_hex(g_pk_sel == 3 ? 0x12261E : 0xC9D4CE), 0);
        lv_obj_set_style_border_width(g_pk_close, g_pk_sel == 4 ? 4 : 2, 0);
        lv_obj_set_style_border_color(g_pk_close, lv_color_hex(g_pk_sel == 4 ? 0x12261E : 0xC9D4CE), 0);
    }
    lv_label_set_text(g_pk_hint, buf);
}

void PickerClose() {
    if (g_up) lv_obj_add_flag(g_up, LV_OBJ_FLAG_HIDDEN);
    g_up_open = false;
    if (g_pk) lv_obj_add_flag(g_pk, LV_OBJ_FLAG_HIDDEN);
    g_pk_open = false;
}

void DoPickServer(int want) {
    if (CurrentServer() == want) return;
    {
        Settings s("wifi", true);
        if (want == 1) s.SetString("ota_url", kPrivateOta); else s.EraseKey("ota_url");
    }
    // Hide the buttons so the longer message has room, then restart after a few seconds.
    for (auto* b : g_pk_btn) lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_pk_close, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_pk_up, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_pk_pr, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_pk_hint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(g_pk_cur, 16, 70);
    lv_obj_set_style_text_font(g_pk_cur, &qd_b20, 0);
    lv_obj_set_style_text_color(g_pk_cur, lv_color_hex(0x12261E), 0);
    lv_label_set_text(g_pk_cur, want == 1 ? "Truy cập https://go.bonion.cloud để vào trang quản lý máy chủ."
                                          : "Đã chọn xiaozhi.me. Mạch sẽ khởi động lại...");
    lv_timer_t* t = lv_timer_create(PickerRestart, want == 1 ? 5000 : 2500, nullptr);
    lv_timer_set_repeat_count(t, 1);
}

void OnPickServer(lv_event_t* e) { DoPickServer((int)(intptr_t)lv_event_get_user_data(e)); }

void OnPickClose(lv_event_t*) { PickerClose(); }

void UpOpen();
void OnPickUpdate(lv_event_t*) { UpOpen(); }
void OnPickPrinter(lv_event_t*) { PickerClose(); PrinterView::Open(); }

lv_obj_t* PickerButton(int x, int y, int w, int h, const char* text, const lv_font_t* font) {
    lv_obj_t* b = lv_obj_create(g_pk);
    lv_obj_remove_style_all(b);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t* l = lv_label_create(b);
    lv_obj_set_style_text_font(l, font, 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

// ---- update page -------------------------------------------------------------------------------
void StyleButton(lv_obj_t* b, bool hot, bool selected) {
    lv_obj_set_style_bg_color(b, lv_color_hex(hot ? 0xFFC83D : 0xFFFFFF), 0);
    lv_obj_set_style_border_color(b, lv_color_hex(selected ? 0x12261E : (hot ? 0xA66A00 : 0xC9D4CE)), 0);
    lv_obj_set_style_border_width(b, selected ? 5 : 2, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(b, 0), lv_color_hex(hot ? 0x3A2600 : 0x12261E), 0);
}

void UpPaint(const FwUpdate::Info& info) {
    using namespace FwUpdate;
    bool go_vis = info.state == kLatest || info.state == kAvailable || info.state == kError;
    bool close_vis = info.state != kDownloading;
    bool bar_vis = info.state == kDownloading;
    if (!go_vis) g_up_sel = 1;
    if (!close_vis) g_up_sel = 0;

    char buf[160];
    snprintf(buf, sizeof(buf), "Đang dùng bản: %s", info.current.c_str());
    lv_label_set_text(g_up_cur, buf);

    const char* go_text = "Kiểm tra lại";
    lv_obj_set_style_text_font(g_up_msg, &qd_t16, 0);
    switch (info.state) {
        case kChecking:
            lv_label_set_text(g_up_msg, "Đang kiểm tra bản mới...");
            break;
        case kLatest:
            lv_label_set_text(g_up_msg, "Bạn đang dùng bản mới nhất.");
            break;
        case kAvailable:
            snprintf(buf, sizeof(buf), "Có bản mới %s", info.latest.c_str());
            lv_obj_set_style_text_font(g_up_msg, &qd_b20, 0);
            lv_label_set_text(g_up_msg, buf);
            go_text = "Cập nhật ngay";
            break;
        case kDownloading:
            lv_obj_set_style_text_font(g_up_msg, &qd_b20, 0);
            lv_label_set_text(g_up_msg, "Đang cập nhật...");
            break;
        case kError:
            lv_label_set_text(g_up_msg, info.error.c_str());
            go_text = "Thử lại";
            break;
        default:
            break;
    }
    lv_label_set_text(lv_obj_get_child(g_up_go, 0), go_text);
    lv_obj_center(lv_obj_get_child(g_up_go, 0));

    if (go_vis) lv_obj_remove_flag(g_up_go, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(g_up_go, LV_OBJ_FLAG_HIDDEN);
    if (close_vis) lv_obj_remove_flag(g_up_close, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(g_up_close, LV_OBJ_FLAG_HIDDEN);
    StyleButton(g_up_go, info.state == kAvailable, !g_has_touch && g_up_sel == 0);
    StyleButton(g_up_close, false, !g_has_touch && g_up_sel == 1);

    if (bar_vis) {
        int pct = std::clamp(info.progress, 0, 100);
        lv_obj_set_width(g_up_barfill, std::max(pct * 288 / 100, pct > 0 ? 16 : 0));
        snprintf(buf, sizeof(buf), "%d%% - đừng tắt nguồn", pct);
        lv_label_set_text(g_up_pct, buf);
        lv_obj_remove_flag(g_up_barbg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(g_up_pct, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_up_hint, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_up_barbg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_up_pct, LV_OBJ_FLAG_HIDDEN);
        if (!g_has_touch && (go_vis || close_vis)) {
            lv_label_set_text(g_up_hint, "BOOT: bấm để chuyển nút, giữ 2 giây để chọn");
            lv_obj_remove_flag(g_up_hint, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_up_hint, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void UpAct() {
    auto info = FwUpdate::Get();
    if (info.state == FwUpdate::kAvailable) FwUpdate::StartInstall();
    else if (info.state == FwUpdate::kLatest || info.state == FwUpdate::kError) FwUpdate::StartCheck();
    g_up_key = -1;
}

void OnUpGo(lv_event_t*) { UpAct(); g_up_idle = 0; }
void OnUpClose(lv_event_t*) { PickerClose(); }

void UpOpen() {
    if (!g_up) {
        g_up = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(g_up);
        lv_obj_set_size(g_up, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_set_style_bg_color(g_up, lv_color_hex(0xF2F5F3), 0);
        lv_obj_set_style_bg_opa(g_up, LV_OPA_COVER, 0);
        lv_obj_remove_flag(g_up, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(g_up, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* title = lv_label_create(g_up);
        lv_obj_set_style_text_font(title, &qd_b20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0x12261E), 0);
        lv_label_set_text(title, "Cập nhật firmware");
        lv_obj_set_pos(title, 16, 10);

        g_up_cur = lv_label_create(g_up);
        lv_obj_set_style_text_font(g_up_cur, &qd_t12, 0);
        lv_obj_set_style_text_color(g_up_cur, lv_color_hex(0x51675D), 0);
        lv_obj_set_pos(g_up_cur, 16, 44);

        g_up_msg = lv_label_create(g_up);
        lv_obj_set_style_text_font(g_up_msg, &qd_t16, 0);
        lv_obj_set_style_text_color(g_up_msg, lv_color_hex(0x12261E), 0);
        lv_label_set_long_mode(g_up_msg, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(g_up_msg, 288);
        lv_obj_set_pos(g_up_msg, 16, 70);

        g_up_barbg = lv_obj_create(g_up);
        lv_obj_remove_style_all(g_up_barbg);
        lv_obj_set_pos(g_up_barbg, 16, 140);
        lv_obj_set_size(g_up_barbg, 288, 16);
        lv_obj_set_style_radius(g_up_barbg, 8, 0);
        lv_obj_set_style_bg_color(g_up_barbg, lv_color_hex(0xD5E0DA), 0);
        lv_obj_set_style_bg_opa(g_up_barbg, LV_OPA_COVER, 0);
        lv_obj_set_style_clip_corner(g_up_barbg, true, 0);
        lv_obj_remove_flag(g_up_barbg, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(g_up_barbg, LV_OBJ_FLAG_CLICKABLE);
        g_up_barfill = lv_obj_create(g_up_barbg);
        lv_obj_remove_style_all(g_up_barfill);
        lv_obj_set_pos(g_up_barfill, 0, 0);
        lv_obj_set_size(g_up_barfill, 0, 16);
        lv_obj_set_style_radius(g_up_barfill, 8, 0);
        lv_obj_set_style_bg_color(g_up_barfill, lv_color_hex(0x2E9E5B), 0);
        lv_obj_set_style_bg_opa(g_up_barfill, LV_OPA_COVER, 0);
        lv_obj_remove_flag(g_up_barfill, LV_OBJ_FLAG_CLICKABLE);

        g_up_pct = lv_label_create(g_up);
        lv_obj_set_style_text_font(g_up_pct, &qd_t16, 0);
        lv_obj_set_style_text_color(g_up_pct, lv_color_hex(0x12261E), 0);
        lv_obj_set_style_text_align(g_up_pct, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(g_up_pct, 288);
        lv_obj_set_pos(g_up_pct, 16, 164);

        g_up_hint = lv_label_create(g_up);
        lv_obj_set_style_text_font(g_up_hint, &qd_t12, 0);
        lv_obj_set_style_text_color(g_up_hint, lv_color_hex(0x51675D), 0);
        lv_label_set_long_mode(g_up_hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(g_up_hint, 288);
        lv_obj_set_pos(g_up_hint, 16, 162);

        g_up_go = PickerButton(16, 188, 176, 42, "Kiểm tra lại", &qd_b20);
        lv_obj_set_parent(g_up_go, g_up);
        lv_obj_add_event_cb(g_up_go, OnUpGo, LV_EVENT_CLICKED, nullptr);
        g_up_close = PickerButton(200, 188, 104, 42, "Đóng", &qd_b20);
        lv_obj_set_parent(g_up_close, g_up);
        lv_obj_add_event_cb(g_up_close, OnUpClose, LV_EVENT_CLICKED, nullptr);
    }
    FwUpdate::StartCheck();
    g_up_sel = 0;
    g_up_idle = 0;
    g_up_key = -1;
    g_up_open = true;
    lv_obj_remove_flag(g_up, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_up);
    UpPaint(FwUpdate::Get());
}

// every 100 ms while the update page is open
void UpTick() {
    using namespace FwUpdate;
    auto info = Get();
    bool go_vis = info.state == kLatest || info.state == kAvailable || info.state == kError;
    bool close_vis = info.state != kDownloading;
    if (g_boot_req.exchange(false)) {
        g_up_idle = 0;
        if (!g_has_touch && go_vis && close_vis) g_up_sel ^= 1;
    }
    if (g_boot_long_req.exchange(false)) {
        g_up_idle = 0;
        if (!g_has_touch) {
            if (g_up_sel == 0 && go_vis) UpAct();
            else if (close_vis) { PickerClose(); return; }
        }
    }
    bool pressed = false;
    for (lv_indev_t* in = lv_indev_get_next(nullptr); in; in = lv_indev_get_next(in)) {
        if (lv_indev_get_type(in) == LV_INDEV_TYPE_POINTER && lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED) {
            pressed = true;
            break;
        }
    }
    if (pressed || info.state == kDownloading || info.state == kChecking) g_up_idle = 0;
    else if (++g_up_idle > 600) { PickerClose(); return; }     // 60 s without touching

    int key = (static_cast<int>(info.state) * 1000 + info.progress) * 4 + g_up_sel;
    if (key != g_up_key) {
        g_up_key = key;
        UpPaint(info);
    }
}

void PickerOpen() {
    if (!g_pk) {
        g_pk = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(g_pk);
        lv_obj_set_size(g_pk, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_set_style_bg_color(g_pk, lv_color_hex(0xF2F5F3), 0);
        lv_obj_set_style_bg_opa(g_pk, LV_OPA_COVER, 0);
        lv_obj_remove_flag(g_pk, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(g_pk, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* title = lv_label_create(g_pk);
        lv_obj_set_style_text_font(title, &qd_b20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0x12261E), 0);
        lv_label_set_text(title, "Máy chủ trợ lý");
        lv_obj_set_pos(title, 16, 10);

        // the board's ID (Wi-Fi MAC): the owner activates music for this ID
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        char macbuf[32];
        snprintf(macbuf, sizeof(macbuf), "MAC %02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        lv_obj_t* mac_label = lv_label_create(g_pk);
        lv_obj_set_style_text_font(mac_label, &qd_t12, 0);
        lv_obj_set_style_text_color(mac_label, lv_color_hex(0x51675D), 0);
        lv_label_set_text(mac_label, macbuf);
        lv_obj_align(mac_label, LV_ALIGN_TOP_RIGHT, -12, 16);

        g_pk_cur = lv_label_create(g_pk);
        lv_obj_set_style_text_font(g_pk_cur, &qd_t16, 0);
        lv_obj_set_style_text_color(g_pk_cur, lv_color_hex(0x51675D), 0);
        lv_obj_set_pos(g_pk_cur, 16, 44);
        lv_obj_set_width(g_pk_cur, 288);

        g_pk_btn[0] = PickerButton(16, 70, 288, 46, "xiaozhi.me", &qd_b20);
        g_pk_btn[1] = PickerButton(16, 122, 288, 46, "go.bonion.cloud", &qd_b20);
        lv_obj_add_event_cb(g_pk_btn[0], OnPickServer, LV_EVENT_CLICKED, (void*)(intptr_t)0);
        lv_obj_add_event_cb(g_pk_btn[1], OnPickServer, LV_EVENT_CLICKED, (void*)(intptr_t)1);

        g_pk_up = PickerButton(16, 174, 96, 34, "Cập nhật", &qd_t16);
        lv_obj_set_style_bg_color(g_pk_up, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_border_color(g_pk_up, lv_color_hex(0xC9D4CE), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(g_pk_up, 0), lv_color_hex(0x12261E), 0);
        lv_obj_add_event_cb(g_pk_up, OnPickUpdate, LV_EVENT_CLICKED, nullptr);

        g_pk_pr = PickerButton(120, 174, 104, 34, "Máy in 3D", &qd_t16);
        lv_obj_set_style_bg_color(g_pk_pr, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_border_color(g_pk_pr, lv_color_hex(0xC9D4CE), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(g_pk_pr, 0), lv_color_hex(0x12261E), 0);
        lv_obj_add_event_cb(g_pk_pr, OnPickPrinter, LV_EVENT_CLICKED, nullptr);

        lv_obj_t* close = PickerButton(232, 174, 72, 34, "Đóng", &qd_t16);
        g_pk_close = close;
        lv_obj_set_style_bg_color(close, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_border_color(close, lv_color_hex(0xC9D4CE), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(close, 0), lv_color_hex(0x12261E), 0);
        lv_obj_add_event_cb(close, OnPickClose, LV_EVENT_CLICKED, nullptr);

        g_pk_hint = lv_label_create(g_pk);
        lv_obj_set_style_text_font(g_pk_hint, &qd_t12, 0);
        lv_obj_set_style_text_color(g_pk_hint, lv_color_hex(0x51675D), 0);
        lv_label_set_long_mode(g_pk_hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(g_pk_hint, 290);
        lv_obj_set_pos(g_pk_hint, 16, 214);

        // a red dot that follows the finger, so a wrong touch direction is easy to see
        g_pk_dot = lv_obj_create(g_pk);
        lv_obj_remove_style_all(g_pk_dot);
        lv_obj_set_size(g_pk_dot, 14, 14);
        lv_obj_set_style_radius(g_pk_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(g_pk_dot, lv_color_hex(0xE0342C), 0);
        lv_obj_set_style_bg_opa(g_pk_dot, LV_OPA_COVER, 0);
        lv_obj_remove_flag(g_pk_dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(g_pk_dot, LV_OBJ_FLAG_HIDDEN);
    }
    for (auto* b : g_pk_btn) lv_obj_remove_flag(b, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_pk_close, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_pk_up, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_pk_pr, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_pk_hint, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(g_pk_cur, 16, 44);
    lv_obj_set_style_text_font(g_pk_cur, &qd_t16, 0);
    lv_obj_set_style_text_color(g_pk_cur, lv_color_hex(0x51675D), 0);
    g_pk_sel = (CurrentServer() == 1) ? 0 : 1;   // start on the other server: BOOT hold switches to it
    PickerPaint();
    lv_obj_remove_flag(g_pk, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_pk);
    g_pk_idle = 0;
    g_pk_open = true;
}

void OnRootLongPress(lv_event_t*) {
    if (!g_pk_open) PickerOpen();
}

// every 100 ms while the page is open: red dot, BOOT clicks, close after 10 s without touching
void PickerTick() {
    if (g_up_open) { UpTick(); return; }
    if (g_boot_long_req.exchange(false)) {
        if (!g_pk_open) {
            PickerOpen();
            return;
        }
        if (!g_has_touch) {                       // hold BOOT = confirm the highlighted item
            g_pk_idle = 0;
            if (g_pk_sel == 2) UpOpen();
            else if (g_pk_sel == 3) OnPickPrinter(nullptr);
            else if (g_pk_sel == 4 || CurrentServer() == g_pk_sel) PickerClose();
            else DoPickServer(g_pk_sel);
            return;
        }
    }
    if (!g_pk_open) return;
    if (g_boot_req.exchange(false)) {
        if (g_has_touch) {
            g_touch_mode = (g_touch_mode + 1) % 4;
            Settings s("andy", true);
            s.SetInt("touch_mode", g_touch_mode);
            if (g_touch_cb) g_touch_cb(g_touch_mode);
        } else {
            g_pk_sel = (g_pk_sel + 1) % 5;
        }
        PickerPaint();
        g_pk_idle = 0;
    }
    bool pressed = false;
    lv_point_t p = {0, 0};
    for (lv_indev_t* in = lv_indev_get_next(nullptr); in; in = lv_indev_get_next(in)) {
        if (lv_indev_get_type(in) == LV_INDEV_TYPE_POINTER && lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED) {
            lv_indev_get_point(in, &p);
            pressed = true;
            break;
        }
    }
    if (pressed) {
        g_pk_idle = 0;
        lv_obj_set_pos(g_pk_dot, p.x - 7, p.y - 7);
        lv_obj_remove_flag(g_pk_dot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_pk_dot);
    } else {
        lv_obj_add_flag(g_pk_dot, LV_OBJ_FLAG_HIDDEN);
        if (++g_pk_idle > 100) PickerClose();   // 10 s without touching
    }
}

void Show(bool night) {
    if (!g_root) {
        Build();
        lv_obj_add_flag(g_root, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(g_root, OnRootLongPress, LV_EVENT_LONG_PRESSED, nullptr);
    }
    g_night = night;
    g_night_known = true;
    ApplyTheme();
    lv_obj_set_style_text_color(g_np_text, lv_color_hex(night ? 0x06231A : 0xFFFFFF), 0);
    g_cache_hh = g_cache_mm = g_cache_day = g_cache_month = g_cache_wd = g_cache_status = "?";
    g_info_version = kRedraw;
    g_force = true;
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_root);
    g_visible = true;
    SetBrightness(night);
}

void Hide() {
    if (g_pk_open) PickerClose();
    if (g_root) lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    g_visible = false;
    SetBrightness(false);
}

void OnTick(lv_timer_t*) {
    ++g_tick;
    auto state = Application::GetInstance().GetDeviceState();

    // messages from other tasks
    bool alert_on, alert_new, toast_new, np_on, np_new;
    std::string alert_title, alert_sub, toast, np_title, np_kind;
    int toast_ms;
    {
        std::lock_guard<std::mutex> lock(P.m);
        alert_on = P.alert_on;
        alert_new = P.alert_new;
        alert_title = P.alert_title;
        alert_sub = P.alert_sub;
        P.alert_new = false;
        toast_new = P.toast_new;
        toast = P.toast;
        toast_ms = P.toast_ms;
        P.toast_new = false;
        np_on = P.np_on;
        np_new = P.np_new;
        np_title = P.np_title;
        np_kind = P.np_kind;
        P.np_new = false;
    }

    struct tm t;
    bool time_ok = ReadClock(&t);
    bool night = time_ok && (t.tm_hour >= 18 || t.tm_hour < 6);
    bool want = alert_on || state == kDeviceStateIdle || g_up_open;

    if (want && !g_visible) {
        Show(night);
    } else if (!want && g_visible) {
        Hide();
    }
    if (!g_visible) return;
    PickerTick();

    if (g_night_known && night != g_night) {
        g_night = night;
        ApplyTheme();
        lv_obj_set_style_text_color(g_np_text, lv_color_hex(night ? 0x06231A : 0xFFFFFF), 0);
        SetBrightness(night);
        g_info_version = kRedraw;  // redraw the card so the icon matches the new theme
    }

    // alert
    if (alert_new || (alert_on != g_alert_shown)) {
        g_alert_shown = alert_on;
        if (alert_on) {
            lv_label_set_text(g_alert_title, alert_title.c_str());
            lv_label_set_text(g_alert_sub, alert_sub.c_str());
            lv_obj_remove_flag(g_alert, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(g_alert);
        } else {
            lv_obj_add_flag(g_alert, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (g_alert_shown && g_tick % 5 == 0) {
        char buf[8] = "--:--";
        if (time_ok) snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
        lv_label_set_text(g_alert_time, buf);
        bool bright = (g_tick / 5) % 2 == 0;
        lv_obj_set_style_bg_color(g_alert, lv_color_hex(bright ? 0xE08A00 : 0xF2A52B), 0);
    }

    // now playing
    if (np_new || np_on != g_np_shown) {
        g_np_shown = np_on;
        if (np_on) {
            std::string text = np_kind == "radio" ? "Radio: " : np_kind == "podcast" ? "Podcast: " : "";
            lv_label_set_text(g_np_text, (text + np_title).c_str());
        }
        UpdateFoot();
    }
    if (g_np_shown) UpdateEqualizer();

    // toast
    if (toast_new) {
        lv_label_set_text(g_toast_text, toast.c_str());
        lv_obj_center(g_toast_text);
        lv_obj_remove_flag(g_toast, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_toast);
        g_toast_until = static_cast<int64_t>(g_tick) + toast_ms / 100;
    }
    if (g_toast_until && static_cast<int64_t>(g_tick) >= g_toast_until) {
        g_toast_until = 0;
        lv_obj_add_flag(g_toast, LV_OBJ_FLAG_HIDDEN);
    }

    // clock, every half second
    if (g_tick % 5 == 0 || g_force) {
        UpdateClock(t, time_ok, (g_tick / 5) % 2 == 0);
    }
    // slow things, once a second
    if (g_tick % 10 == 0 || g_force) {
        g_force = false;
        UpdateStatus();
        UpdatePrintLine();
        HomeData d = HomeInfo::GetInstance().Get();
        if (time_ok && d.valid && d.d != t.tm_mday && static_cast<int>(g_tick) - g_last_refresh_tick > 600) {
            g_last_refresh_tick = static_cast<int>(g_tick);
            HomeInfo::GetInstance().RequestRefresh();   // a new day: lunar date and holiday count change
        }
        if (d.version != g_info_version) {
            g_info_version = d.version;
            UpdateInfo(d, t, time_ok);
        }
    }
}

int LevelOf(const std::vector<int16_t>& pcm) {
    if (pcm.empty()) return 0;
    double sum = 0;
    for (int16_t v : pcm) sum += static_cast<double>(v) * v;
    double rms = std::sqrt(sum / pcm.size());
    if (rms < 1.0) return 0;
    double db = 20.0 * std::log10(rms / 32768.0);
    return static_cast<int>(std::clamp((db + 50.0) / 45.0, 0.0, 1.0) * 100.0);
}

}  // namespace

namespace IdleScreen {

void Init(Display* display) {
    Application::GetInstance().GetAudioService().SetPcmTap([](const std::vector<int16_t>& pcm) {
        g_level.store(LevelOf(pcm));
        BtSpeaker::FeedPcm(pcm);  // the only PCM tap: the Bluetooth speaker bridge gets the sound from here too
    });
    if (!display) return;
    DisplayLockGuard lock(display);
    if (!g_timer) {
        g_timer = lv_timer_create(OnTick, 100, nullptr);
        PrinterView::Init(g_has_touch);
    }
}

bool Visible() { return g_visible.load(); }

bool HandleBootLong() {
    if (!g_visible.load() && !g_pk_open.load()) return false;   // only from the home screen / server page
    g_boot_long_req = true;
    return true;
}

void SetHasTouch(bool has_touch) { g_has_touch = has_touch; }

bool HandleBoot() {
    if (!g_pk_open.load()) return false;
    g_boot_req = true;
    return true;
}

void SetTouchModeHandler(std::function<void(int)> fn, int initial_mode) {
    g_touch_cb = std::move(fn);
    g_touch_mode = initial_mode & 3;
}

void Toast(const std::string& text, int duration_ms) {
    std::lock_guard<std::mutex> lock(P.m);
    P.toast = text;
    P.toast_ms = duration_ms > 0 ? duration_ms : 3000;
    P.toast_new = true;
}

void ShowAlert(const std::string& title, const std::string& sub) {
    if (g_wake) g_wake();               // a ringing alarm lights the screen up again
    std::lock_guard<std::mutex> lock(P.m);
    P.alert_on = true;
    P.alert_new = true;
    P.alert_title = title;
    P.alert_sub = sub;
}

void HideAlert() {
    std::lock_guard<std::mutex> lock(P.m);
    P.alert_on = false;
}

void SetNowPlaying(const std::string& title, const std::string& kind) {
    std::lock_guard<std::mutex> lock(P.m);
    P.np_on = true;
    P.np_new = true;
    P.np_title = title;
    P.np_kind = kind;
}

void ClearNowPlaying() {
    std::lock_guard<std::mutex> lock(P.m);
    P.np_on = false;
}

void SetPowerSave(int level) {
    if (g_power_save.exchange(level) != level) ApplyBacklight();
}

int PowerSave() { return g_power_save.load(); }

void SetWakeHandler(std::function<void()> fn) { g_wake = std::move(fn); }

}  // namespace IdleScreen
