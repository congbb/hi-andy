#include "face_view.h"

#include <cmath>
#include <initializer_list>
#include <utility>
#include <cstring>

#include <esp_random.h>
#include <esp_timer.h>

#include "application.h"

// Geometry and poses match the web preview the user approved (320x240 screen, face centred under
// the status bar). Each frame the current pose eases toward the target pose; blinking, glancing
// and the talking mouth are layered on top.

namespace FaceView {
namespace {

// ---------------------------------------------------------------- poses
struct Pose {
    float sL = 1, sR = 1;     // eye size, left / right
    float lt = 0, wR = 0;     // top eyelid closed (0..1), extra right lid (wink)
    float la = 0;             // eyelid tilt in degrees (+ = angry, - = sad)
    float lb = 0;             // lower "smile" lid (0..1): eyes become arcs
    float lx = 0, ly = 0;     // look direction (px)
    float bL = 0, bR = 0;     // eyebrow height offset
    float ba = 0;             // eyebrow tilt (deg)
    float bo = 1;             // eyebrow opacity
    float mw = 14, mo = 6, mc = 6, mx = 0;   // mouth half width, opening, curve (+ smile), x shift
    float ck = 0.25f;         // cheek blush
    float heart = 0, tear = 0, zzz = 0, dots = 0, wavy = 0, lick = 0;
};
constexpr int kPoseFloats = sizeof(Pose) / sizeof(float);
static_assert(sizeof(Pose) == kPoseFloats * sizeof(float), "Pose must hold floats only");

struct NamedPose {
    const char* name;
    Pose pose;
};

Pose P(std::initializer_list<std::pair<float Pose::*, float>> v) {
    Pose p;
    for (auto& kv : v) p.*(kv.first) = kv.second;
    return p;
}

const NamedPose* Poses() {
    static const NamedPose kPoses[] = {
        {"neutral", Pose{}},
        {"happy", P({{&Pose::lb, .55f}, {&Pose::bL, -4}, {&Pose::bR, -4}, {&Pose::mw, 18}, {&Pose::mo, 9},
                     {&Pose::mc, 8}, {&Pose::ck, .6f}})},
        {"laughing", P({{&Pose::lb, 1}, {&Pose::bL, -8}, {&Pose::bR, -8}, {&Pose::mw, 24}, {&Pose::mo, 15},
                        {&Pose::mc, 8}, {&Pose::ck, .8f}})},
        {"loving", P({{&Pose::heart, 1}, {&Pose::mw, 16}, {&Pose::mo, 8}, {&Pose::mc, 8}, {&Pose::ck, .85f}})},
        {"winking", P({{&Pose::wR, 1}, {&Pose::lb, .4f}, {&Pose::bR, 4}, {&Pose::mw, 18}, {&Pose::mo, 6},
                       {&Pose::mc, 8}, {&Pose::ck, .5f}, {&Pose::mx, 4}})},
        {"confident", P({{&Pose::lt, .32f}, {&Pose::lb, .2f}, {&Pose::bL, -6}, {&Pose::bR, 2}, {&Pose::mw, 12},
                         {&Pose::mo, 0}, {&Pose::mc, 5}, {&Pose::mx, 8}, {&Pose::ck, .1f}})},
        {"surprised", P({{&Pose::sL, 1.15f}, {&Pose::sR, 1.15f}, {&Pose::bL, -12}, {&Pose::bR, -12}, {&Pose::mw, 9},
                         {&Pose::mo, 13}, {&Pose::mc, 0}, {&Pose::ck, 0}})},
        {"thinking", P({{&Pose::lx, -9}, {&Pose::ly, -7}, {&Pose::lt, .12f}, {&Pose::bL, -8}, {&Pose::mw, 8},
                        {&Pose::mo, 0}, {&Pose::mc, -1}, {&Pose::mx, 12}, {&Pose::ck, 0}, {&Pose::dots, 1}})},
        {"confused", P({{&Pose::sR, .8f}, {&Pose::bL, -9}, {&Pose::bR, 4}, {&Pose::ba, 8}, {&Pose::mw, 14},
                        {&Pose::mo, 0}, {&Pose::mc, 0}, {&Pose::ck, 0}, {&Pose::wavy, 1}})},
        {"embarrassed", P({{&Pose::ly, 7}, {&Pose::lt, .25f}, {&Pose::bL, -2}, {&Pose::bR, -2}, {&Pose::ba, -8},
                           {&Pose::mw, 12}, {&Pose::mo, 0}, {&Pose::mc, 0}, {&Pose::ck, 1}, {&Pose::wavy, 1}})},
        {"silly", P({{&Pose::sL, 1.12f}, {&Pose::sR, .8f}, {&Pose::lx, 4}, {&Pose::ly, -2}, {&Pose::mw, 16},
                     {&Pose::mo, 6}, {&Pose::mc, 8}, {&Pose::ck, .4f}, {&Pose::lick, 1}})},
        {"sleepy", P({{&Pose::lt, .62f}, {&Pose::la, -6}, {&Pose::ly, 6}, {&Pose::bL, 5}, {&Pose::bR, 5},
                      {&Pose::bo, .5f}, {&Pose::mw, 8}, {&Pose::mo, 3}, {&Pose::mc, 0}, {&Pose::ck, .15f},
                      {&Pose::zzz, 1}})},
        {"sad", P({{&Pose::lt, .3f}, {&Pose::la, -18}, {&Pose::ly, 4}, {&Pose::bL, 2}, {&Pose::bR, 2},
                   {&Pose::ba, -16}, {&Pose::mw, 12}, {&Pose::mo, 0}, {&Pose::mc, -7}, {&Pose::ck, 0}})},
        {"crying", P({{&Pose::lt, .32f}, {&Pose::la, -18}, {&Pose::ly, 4}, {&Pose::bL, 2}, {&Pose::bR, 2},
                      {&Pose::ba, -18}, {&Pose::mw, 13}, {&Pose::mo, 5}, {&Pose::mc, -8}, {&Pose::ck, 0},
                      {&Pose::tear, 1}})},
        {"angry", P({{&Pose::lt, .35f}, {&Pose::la, 22}, {&Pose::ba, 22}, {&Pose::bL, 6}, {&Pose::bR, 6},
                     {&Pose::mw, 14}, {&Pose::mo, 3}, {&Pose::mc, -6}, {&Pose::ck, 0}})},
        {nullptr, Pose{}},
    };
    return kPoses;
}

// names the server (or the firmware) uses that share a pose
const char* Alias(const char* name) {
    static const char* const kAlias[][2] = {
        {"funny", "laughing"},  {"shocked", "surprised"}, {"relaxed", "happy"}, {"cool", "confident"},
        {"kissy", "loving"},    {"delicious", "silly"},   {"robot_2", "neutral"}, {"smile", "happy"},
        {"laugh", "laughing"},  {"love", "loving"},       {"wink", "winking"},  {"sleep", "sleepy"},
    };
    for (auto& a : kAlias)
        if (strcmp(name, a[0]) == 0) return a[1];
    return name;
}

const Pose* Find(const char* name) {
    if (name == nullptr) return nullptr;
    name = Alias(name);
    for (const NamedPose* p = Poses(); p->name; ++p)
        if (strcmp(p->name, name) == 0) return &p->pose;
    return nullptr;
}

// ---------------------------------------------------------------- state
lv_obj_t* g_obj = nullptr;
lv_timer_t* g_timer = nullptr;
Pose g_cur, g_tgt;
float g_t = 0, g_blink = 0, g_blink_t = -1, g_next_blink = 2;
float g_glance = 0, g_glance_tgt = 0, g_next_glance = 2.5f;
float g_talk = 0, g_talk_tgt = 0, g_next_talk = 0;
float g_listen = 0;
int64_t g_last_us = 0;
bool g_dirty = true;

// colours that change with the light / dark theme
lv_color_t kEye = lv_color_hex(0x5EE0C8);
lv_color_t kEyeFill = lv_color_hex(0x0B2230);
lv_color_t kBg = lv_color_hex(0x000000);
const lv_color_t kMouth = lv_color_hex(0xFF5F6D);
const lv_color_t kTongue = lv_color_hex(0xFFB3BA);
const lv_color_t kLick = lv_color_hex(0xFF8FA0);
const lv_color_t kCheek = lv_color_hex(0xFF7A9A);
const lv_color_t kHeart = lv_color_hex(0xFF5C7A);
const lv_color_t kTear = lv_color_hex(0x7CC8FF);

float Rand01() { return (esp_random() & 0xFFFF) / 65535.0f; }
lv_opa_t Opa(float a) { return (lv_opa_t)(std::fmax(0.f, std::fmin(1.f, a)) * 255.f + .5f); }

// ---------------------------------------------------------------- drawing helpers
struct Ctx {
    lv_layer_t* layer;
    int ox, oy;  // object origin on the screen
};

void Ellipse(Ctx& c, float x, float y, float rx, float ry, lv_color_t col, float opa) {
    if (rx < .5f || ry < .5f || opa <= .01f) return;
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = col;
    d.bg_opa = Opa(opa);
    d.radius = LV_RADIUS_CIRCLE;
    d.border_width = 0;
    lv_area_t a = {(int32_t)lroundf(c.ox + x - rx), (int32_t)lroundf(c.oy + y - ry),
                   (int32_t)lroundf(c.ox + x + rx), (int32_t)lroundf(c.oy + y + ry)};
    lv_draw_rect(c.layer, &d, &a);
}

void Circle(Ctx& c, float x, float y, float r, lv_color_t col, float opa = 1) { Ellipse(c, x, y, r, r, col, opa); }

void Line(Ctx& c, float x1, float y1, float x2, float y2, float w, lv_color_t col, float opa, bool round) {
    if (opa <= .01f || w < .5f) return;
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.p1.x = (int32_t)lroundf(c.ox + x1);
    d.p1.y = (int32_t)lroundf(c.oy + y1);
    d.p2.x = (int32_t)lroundf(c.ox + x2);
    d.p2.y = (int32_t)lroundf(c.oy + y2);
    d.color = col;
    d.width = (int32_t)lroundf(w);
    d.opa = Opa(opa);
    d.round_start = round;
    d.round_end = round;
    lv_draw_line(c.layer, &d);
}

// quadratic curve p0 -> p2 with control p1, as a polyline
void Quad(Ctx& c, float x0, float y0, float x1, float y1, float x2, float y2, float w, lv_color_t col,
          float opa, int seg = 8) {
    float px = x0, py = y0;
    for (int i = 1; i <= seg; ++i) {
        float u = (float)i / seg, a = (1 - u) * (1 - u), b = 2 * u * (1 - u), d = u * u;
        float x = a * x0 + b * x1 + d * x2, y = a * y0 + b * y1 + d * y2;
        Line(c, px, py, x, y, w, col, opa, true);
        px = x;
        py = y;
    }
}

void Rotate(float cx, float cy, float deg, float& x, float& y) {
    float r = deg * (float)M_PI / 180.f, s = sinf(r), co = cosf(r);
    float dx = x - cx, dy = y - cy;
    x = cx + dx * co - dy * s;
    y = cy + dx * s + dy * co;
}

// ---------------------------------------------------------------- the face
void DrawEye(Ctx& c, int i, const Pose& p) {
    const float side = i == 0 ? -1.f : 1.f;
    const float hk = 1 - p.heart;
    const float bounce = p.lb > .8f ? sinf(g_t * 14) * 1.6f : 0;
    const float R0 = 31.f * (i == 0 ? p.sL : p.sR) * (1 + g_listen * .06f);
    const float cx = 160 + side * 50 + p.lx + g_glance;
    const float cy = 108 + p.ly + bounce - g_listen * 2;

    if (hk > .05f) {
        const float R = R0 * hk;
        const float lt = std::fmin(1.f, std::fmax(p.lt + (i == 1 ? p.wR : 0.f), g_blink));
        Circle(c, cx, cy, R + 3, kEye);
        Circle(c, cx, cy, R - 3, kEyeFill);
        Circle(c, cx - R * .32f, cy - R * .3f, R * .2f, lv_color_white());
        Circle(c, cx + R * .3f, cy + R * .32f, R * .09f, lv_color_white(), .8f);
        // top lid: a rotated black band (a thick line with flat ends)
        const float top = cy - R * 2.2f, bottom = cy - R * 1.2f + lt * R * 2.4f;
        if (bottom > top + .5f) {
            float ym = (top + bottom) / 2, x1 = cx - R * 1.8f, y1 = ym, x2 = cx + R * 1.8f, y2 = ym;
            float ang = side < 0 ? p.la : -p.la;
            Rotate(cx, cy, ang, x1, y1);
            Rotate(cx, cy, ang, x2, y2);
            Line(c, x1, y1, x2, y2, bottom - top, kBg, 1, false);
        }
        // lower lid: a black circle rising from below turns the eye into a happy arc
        if (p.lb > .01f) Circle(c, cx, cy + R * 2.8f - p.lb * R * 1.6f, R * 1.6f, kBg);
        // closed eye (blink, wink)
        float closed = (lt - .8f) / .2f;
        if (closed > .01f)
            Quad(c, cx - R * .85f, cy, cx, cy + R * .4f, cx + R * .85f, cy, 6, kEye, closed);
    }
    if (p.heart > .02f) {
        const float hs = R0 * 1.15f * p.heart * (1 + sinf(g_t * 7) * .06f);
        const float op = std::fmin(1.f, p.heart * 1.5f);
        Circle(c, cx - hs * .38f, cy - hs * .38f, hs * .42f, kHeart, op);
        Circle(c, cx + hs * .38f, cy - hs * .38f, hs * .42f, kHeart, op);
        // lower point: horizontal spans narrowing to the tip
        const float y0 = cy - hs * .42f, y1 = cy + hs * .55f;
        for (float y = y0; y <= y1; y += 2) {
            float k = (y1 - y) / (y1 - y0), hw = hs * .8f * k;
            if (hw > .5f) Line(c, cx - hw, y, cx + hw, y, 2.5f, kHeart, op, false);
        }
    }
    // eyebrow
    const float by = cy - R0 - 16 + (i == 0 ? p.bL : p.bR) - g_listen * 3;
    const float bang = side < 0 ? p.ba : -p.ba;
    float ax = cx - 18, ay = by + 3, mx = cx, my = by - 6, bx = cx + 18, byy = by + 3;
    Rotate(cx, by, bang, ax, ay);
    Rotate(cx, by, bang, mx, my);
    Rotate(cx, by, bang, bx, byy);
    Quad(c, ax, ay, mx, my, bx, byy, 6, kEye, p.bo * hk);
    // cheek
    Ellipse(c, cx + side * R0 * .95f, cy + R0 * 1.2f, 15, 8, kCheek, p.ck * .6f);
    // tear
    if (p.tear > .02f) {
        float tp = fmodf(g_t * .9f + i * .5f, 1.f);
        float tx = cx + side * R0 * .55f, ty = cy + R0 * .7f + tp * 70;
        float op = p.tear * (1 - tp);
        Line(c, tx, ty - 7, tx, ty, 4, kTear, op, true);
        Circle(c, tx, ty + 1, 4.5f, kTear, op);
    }
}

void DrawMouth(Ctx& c, const Pose& p) {
    const float bounce = p.lb > .8f ? sinf(g_t * 14) * 1.6f : 0;
    const float mx = 160 + p.mx + g_glance * .5f, my = 168 + p.ly * .4f + bounce;
    const float mo = p.mo + g_talk * 9, mw = p.mw + g_talk * 2;
    const float ct = p.mc - mo * .5f, cb = p.mc + mo * 2;
    const float op = 1 - p.wavy;
    if (op > .01f) {
        // fill between the two curves, one column at a time
        for (float x = mx - mw; x <= mx + mw; x += 1.f) {
            float u = (x - (mx - mw)) / (2 * mw), k = 2 * u * (1 - u);
            float yt = my + k * ct, yb = my + k * cb;
            if (yb - yt > 1) Line(c, x, yt, x, yb, 1.5f, kMouth, op, false);
        }
        Quad(c, mx - mw, my, mx, my + ct, mx + mw, my, 4, kMouth, op);
        Quad(c, mx - mw, my, mx, my + cb, mx + mw, my, 4, kMouth, op);
        float try_ = mo * .32f;
        if (try_ > 1) Ellipse(c, mx, my + cb * .38f, mw * .45f, try_, kTongue, op);
    }
    if (p.wavy > .01f) {
        float px = 0, py = 0;
        for (int j = 0; j <= 8; ++j) {
            float x = mx - 16 + j * 4, y = my + 2 + ((j % 2) ? -3.f : 3.f) * (1 + g_talk);
            if (j) Line(c, px, py, x, y, 4, kMouth, p.wavy, true);
            px = x;
            py = y;
        }
    }
    if (p.lick > .02f) Ellipse(c, mx + 4, my + std::fmax(0.f, cb) * .5f + 4, 7, 6 * p.lick, kLick, p.lick);
}

void DrawFx(Ctx& c, const Pose& p) {
    if (p.zzz > .02f) {
        for (int j = 0; j < 3; ++j) {
            float ph = fmodf(g_t * .45f + j / 3.f, 1.f);
            float s = 10 + j * 3, x = 238 + j * 12 + ph * 10, y = 78 - j * 4 - ph * 34;
            float op = p.zzz * sinf(ph * (float)M_PI);
            Line(c, x, y - s * .7f, x + s * .6f, y - s * .7f, 2.5f, kEye, op, true);
            Line(c, x + s * .6f, y - s * .7f, x, y, 2.5f, kEye, op, true);
            Line(c, x, y, x + s * .6f, y, 2.5f, kEye, op, true);
        }
    }
    if (p.dots > .02f) {
        for (int j = 0; j < 3; ++j) {
            float op = p.dots * (.25f + .75f * std::fmax(0.f, sinf(g_t * 4 - j * .9f)));
            Circle(c, 236 + j * 13, 52, 4, kEye, op);
        }
    }
}

void OnDraw(lv_event_t* e) {
    lv_area_t a;
    lv_obj_get_coords(g_obj, &a);
    Ctx c{lv_event_get_layer(e), (int)a.x1, (int)a.y1};
    DrawEye(c, 0, g_cur);
    DrawEye(c, 1, g_cur);
    DrawMouth(c, g_cur);
    DrawFx(c, g_cur);
}

// ---------------------------------------------------------------- animation
void OnTick(lv_timer_t*) {
    int64_t now = esp_timer_get_time();
    float dt = g_last_us ? std::fmin(.1f, (now - g_last_us) / 1e6f) : .04f;
    g_last_us = now;
    if (g_obj == nullptr || lv_obj_has_flag(g_obj, LV_OBJ_FLAG_HIDDEN)) return;
    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();
    if (state == kDeviceStateIdle) return;  // the idle screen covers the face
    g_t += dt;

    bool moving = g_dirty;
    g_dirty = false;
    float* cur = reinterpret_cast<float*>(&g_cur);
    const float* tgt = reinterpret_cast<const float*>(&g_tgt);
    const float k = 1 - expf(-dt / .09f);
    for (int i = 0; i < kPoseFloats; ++i) {
        float d = tgt[i] - cur[i];
        if (fabsf(d) > .002f) {
            cur[i] += d * k;
            moving = true;
        } else {
            cur[i] = tgt[i];
        }
    }

    // listening: eyes open a little wider
    float listen_tgt = state == kDeviceStateListening ? 1.f : 0.f;
    if (fabsf(listen_tgt - g_listen) > .01f) {
        g_listen += (listen_tgt - g_listen) * (1 - expf(-dt / .12f));
        moving = true;
    }

    // blink and glance
    g_next_blink -= dt;
    if (g_next_blink <= 0 && g_blink_t < 0) {
        g_blink_t = 0;
        g_next_blink = 2 + Rand01() * 3.5f;
    }
    if (g_blink_t >= 0) {
        g_blink_t += dt;
        float ph = g_blink_t / .16f;
        g_blink = ph < 1 ? 1 - fabsf(ph * 2 - 1) : 0;
        if (ph >= 1) g_blink_t = -1;
        moving = true;
    }
    g_next_glance -= dt;
    if (g_next_glance <= 0) {
        g_glance_tgt = (state == kDeviceStateSpeaking || Rand01() < .4f) ? 0 : (Rand01() * 2 - 1) * 7;
        g_next_glance = 1.8f + Rand01() * 2.5f;
    }
    if (fabsf(g_glance_tgt - g_glance) > .05f) {
        g_glance += (g_glance_tgt - g_glance) * (1 - expf(-dt / .12f));
        moving = true;
    }

    // talking mouth: random openings while sound is actually playing
    bool talking = state == kDeviceStateSpeaking && !app.GetAudioService().IsPlaybackIdle();
    if (talking) {
        g_next_talk -= dt;
        if (g_next_talk <= 0) {
            g_talk_tgt = Rand01() < .18f ? 0 : .35f + Rand01() * .65f;
            g_next_talk = .07f + Rand01() * .08f;
        }
    } else {
        g_talk_tgt = 0;
    }
    if (fabsf(g_talk_tgt - g_talk) > .01f || g_talk > .01f) {
        g_talk += (g_talk_tgt - g_talk) * (1 - expf(-dt / .04f));
        if (!talking && g_talk < .01f) g_talk = 0;
        moving = true;
    }

    // effects that keep moving on their own
    if (g_cur.heart > .02f || g_cur.tear > .02f || g_cur.zzz > .02f || g_cur.dots > .02f || g_cur.lb > .8f)
        moving = true;

    if (moving) lv_obj_invalidate(g_obj);
}

}  // namespace

void Create(lv_obj_t* screen) {
    if (g_obj) return;
    g_obj = lv_obj_create(screen);
    lv_obj_remove_style_all(g_obj);
    lv_obj_set_size(g_obj, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(g_obj, kBg, 0);
    lv_obj_set_style_bg_opa(g_obj, LV_OPA_COVER, 0);
    lv_obj_remove_flag(g_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(g_obj, LV_ALIGN_TOP_LEFT, 0, 0);
    // just above the background container, below the status bar, subtitles and icon emoji
    lv_obj_move_to_index(g_obj, 1);
    lv_obj_add_event_cb(g_obj, OnDraw, LV_EVENT_DRAW_MAIN, nullptr);
    g_timer = lv_timer_create(OnTick, 40, nullptr);
}

bool Knows(const char* emotion) { return Find(emotion) != nullptr; }

void SetEmotion(const char* emotion) {
    const Pose* p = Find(emotion);
    g_tgt = p ? *p : Pose{};
    g_dirty = true;
}

void SetDark(bool dark) {
    kBg = dark ? lv_color_hex(0x000000) : lv_color_hex(0xFFFFFF);
    kEye = dark ? lv_color_hex(0x5EE0C8) : lv_color_hex(0x0FA88F);
    kEyeFill = lv_color_hex(0x0B2230);
    if (g_obj) {
        lv_obj_set_style_bg_color(g_obj, kBg, 0);
        lv_obj_invalidate(g_obj);
    }
}

void SetVisible(bool visible) {
    if (!g_obj) return;
    if (visible) {
        lv_obj_remove_flag(g_obj, LV_OBJ_FLAG_HIDDEN);
        g_dirty = true;
    } else {
        lv_obj_add_flag(g_obj, LV_OBJ_FLAG_HIDDEN);
    }
}

}  // namespace FaceView
