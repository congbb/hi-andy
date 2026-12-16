#include "planner.h"

#include <cstdio>
#include <ctime>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <vector>

#include "application.h"
#include "board.h"
#include "assets/lang_config.h"
#include "idle_screen.h"
#include "mcp_server.h"
#include "media_player.h"
#include "settings.h"

#define TAG "Planner"

namespace {
constexpr int64_t kRingSeconds = 60;
constexpr int64_t kSoundEveryUs = 2500000;

volatile bool g_alarm_task_running = false;

// Tiếng bíp báo thức: sóng vuông biên độ tối đa, 4 tiếng bíp (2 tần số xen kẽ) rồi nghỉ ngắn.
void AlarmSoundTask(void* arg) {
    Planner* planner = static_cast<Planner*>(arg);
    auto* codec = Board::GetInstance().GetAudioCodec();
    const int rate = codec->output_sample_rate();
    const int saved_volume = codec->output_volume();
    codec->SetOutputVolume(100);

    auto write_tone = [&](int freq, int ms) {
        int total = rate * ms / 1000;
        int half = rate / (2 * freq);
        if (half < 1) half = 1;
        const int chunk = rate / 50;  // 20 ms
        int done = 0;
        while (done < total && planner->Ringing()) {
            int n = total - done < chunk ? total - done : chunk;
            std::vector<int16_t> buf(n);
            for (int i = 0; i < n; i++) {
                buf[i] = (((done + i) / half) & 1) ? 32000 : -32000;
            }
            codec->OutputData(buf);
            done += n;
        }
    };
    auto write_silence = [&](int ms) {
        int total = rate * ms / 1000;
        const int chunk = rate / 50;
        int done = 0;
        while (done < total && planner->Ringing()) {
            int n = total - done < chunk ? total - done : chunk;
            std::vector<int16_t> buf(n, 0);
            codec->OutputData(buf);
            done += n;
        }
    };

    while (planner->Ringing()) {
        codec->EnableOutput(true);  // bộ đếm giờ tiết kiệm điện của audio có thể đã tắt loa
        for (int i = 0; i < 4 && planner->Ringing(); i++) {
            write_tone((i & 1) ? 2600 : 2000, 140);
            write_silence(90);
        }
        write_silence(600);
    }
    codec->SetOutputVolume(saved_volume);
    g_alarm_task_running = false;
    vTaskDelete(nullptr);
}

bool TimeValid(struct tm* out) {
    time_t now = time(nullptr);
    localtime_r(&now, out);
    return out->tm_year >= 124;  // 2024 or later: the clock has been set
}

uint8_t DaysFor(const std::string& repeat) {
    if (repeat == "daily") return 0x7F;
    if (repeat == "weekdays") return 0x1F;
    if (repeat == "weekends") return 0x60;
    return 0;
}

std::string DaysName(uint8_t days) {
    if (days == 0) return "once";
    if (days == 0x7F) return "daily";
    if (days == 0x1F) return "weekdays";
    if (days == 0x60) return "weekends";
    return "custom";
}
}  // namespace

Planner& Planner::GetInstance() {
    static Planner instance;
    return instance;
}

void Planner::Start() {
    if (started_) return;
    started_ = true;
    Load();
    xTaskCreate(&Planner::OnTick, "planner", 5120, this, 3, nullptr);
}

void Planner::OnTick(void* arg) {
    auto* self = static_cast<Planner*>(arg);
    while (true) {
        self->Tick();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void Planner::Load() {
    Settings settings("andy", false);
    std::string text = settings.GetString("alarms", "");
    if (text.empty()) return;
    cJSON* arr = cJSON_Parse(text.c_str());
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    cJSON* it = nullptr;
    cJSON_ArrayForEach(it, arr) {
        Alarm a;
        a.id = next_id_++;
        a.hour = cJSON_GetObjectItem(it, "h") ? cJSON_GetObjectItem(it, "h")->valueint : 0;
        a.minute = cJSON_GetObjectItem(it, "m") ? cJSON_GetObjectItem(it, "m")->valueint : 0;
        a.days = cJSON_GetObjectItem(it, "d") ? (uint8_t)cJSON_GetObjectItem(it, "d")->valueint : 0;
        cJSON* l = cJSON_GetObjectItem(it, "l");
        a.label = cJSON_IsString(l) && l->valuestring ? l->valuestring : "";
        alarms_.push_back(a);
    }
    cJSON_Delete(arr);
    ESP_LOGI(TAG, "Loaded %d alarms", (int)alarms_.size());
}

// Caller holds mutex_.
void Planner::Save() {
    cJSON* arr = cJSON_CreateArray();
    for (const auto& a : alarms_) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "h", a.hour);
        cJSON_AddNumberToObject(o, "m", a.minute);
        cJSON_AddNumberToObject(o, "d", a.days);
        cJSON_AddStringToObject(o, "l", a.label.c_str());
        cJSON_AddItemToArray(arr, o);
    }
    char* text = cJSON_PrintUnformatted(arr);
    Settings settings("andy", true);
    settings.SetString("alarms", text ? text : "[]");
    if (text) cJSON_free(text);
    cJSON_Delete(arr);
}

std::string Planner::AddAlarm(int hour, int minute, const std::string& label, const std::string& repeat) {
    Alarm a;
    a.hour = hour;
    a.minute = minute;
    a.days = DaysFor(repeat);
    a.label = label.substr(0, 40);
    std::lock_guard<std::mutex> lock(mutex_);
    if (alarms_.size() >= 12) return "Too many alarms. Cancel one first.";
    a.id = next_id_++;
    alarms_.push_back(a);
    Save();
    char buf[96];
    snprintf(buf, sizeof(buf), "Alarm %d set for %02d:%02d (%s)", a.id, hour, minute, DaysName(a.days).c_str());
    return buf;
}

std::string Planner::AddTimer(int seconds, const std::string& label) {
    if (seconds <= 0) return "Timer length must be more than zero";
    Timer t;
    t.end_us = esp_timer_get_time() + (int64_t)seconds * 1000000;
    t.label = label.substr(0, 40);
    std::lock_guard<std::mutex> lock(mutex_);
    if (timers_.size() >= 4) return "Too many timers. Cancel one first.";
    t.id = next_id_++;
    timers_.push_back(t);
    char buf[96];
    snprintf(buf, sizeof(buf), "Timer set for %d min %d s", seconds / 60, seconds % 60);
    return buf;
}

std::string Planner::ListJson() {
    std::lock_guard<std::mutex> lock(mutex_);
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_AddArrayToObject(root, "alarms");
    for (const auto& a : alarms_) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", a.id);
        char hm[8];
        snprintf(hm, sizeof(hm), "%02d:%02d", a.hour, a.minute);
        cJSON_AddStringToObject(o, "time", hm);
        cJSON_AddStringToObject(o, "repeat", DaysName(a.days).c_str());
        cJSON_AddStringToObject(o, "label", a.label.c_str());
        cJSON_AddItemToArray(arr, o);
    }
    cJSON* tarr = cJSON_AddArrayToObject(root, "timers");
    int64_t now = esp_timer_get_time();
    for (const auto& t : timers_) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "seconds_left", (double)((t.end_us - now) / 1000000));
        cJSON_AddStringToObject(o, "label", t.label.c_str());
        cJSON_AddItemToArray(tarr, o);
    }
    char* text = cJSON_PrintUnformatted(root);
    std::string out = text ? text : "{}";
    if (text) cJSON_free(text);
    cJSON_Delete(root);
    return out;
}

std::string Planner::Cancel(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id == 0) {
        size_t n = alarms_.size();
        alarms_.clear();
        Save();
        return "Cancelled " + std::to_string(n) + " alarms";
    }
    for (auto it = alarms_.begin(); it != alarms_.end(); ++it) {
        if (it->id == id) {
            alarms_.erase(it);
            Save();
            return "Alarm cancelled";
        }
    }
    return "No alarm with that id";
}

std::string Planner::CancelTimers() {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = timers_.size();
    timers_.clear();
    return n ? "Timer cancelled" : "No timer was running";
}

void Planner::StopRinging() {
    if (!ringing_) return;
    ringing_ = false;
    IdleScreen::HideAlert();
}

void Planner::RingFor(const std::string& title, const std::string& sub, int seconds) { Ring(title, sub, seconds); }

void Planner::Ring(const std::string& title, const std::string& sub, int seconds) {
    // An alarm beats whatever is playing.
    MediaPlayer::GetInstance().Stop();
    ringing_ = true;
    ring_until_us_ = esp_timer_get_time() + static_cast<int64_t>(seconds) * 1000000;
    next_sound_us_ = 0;
    IdleScreen::ShowAlert(title, sub);
    ESP_LOGI(TAG, "Ringing: %s", title.c_str());
    if (!g_alarm_task_running) {
        g_alarm_task_running = true;
        xTaskCreate(AlarmSoundTask, "alarm_snd", 4096, this, 5, nullptr);
    }
}

void Planner::Tick() {
    int64_t now_us = esp_timer_get_time();
    std::string ring_title, ring_sub;
    bool fire = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = timers_.begin(); it != timers_.end();) {
            if (now_us >= it->end_us) {
                fire = true;
                ring_title = "Hết giờ!";
                ring_sub = it->label;
                it = timers_.erase(it);
            } else {
                ++it;
            }
        }
        struct tm tm_now;
        if (TimeValid(&tm_now)) {
            int key = tm_now.tm_yday * 1440 + tm_now.tm_hour * 60 + tm_now.tm_min;
            int weekday_bit = (tm_now.tm_wday + 6) % 7;  // tm_wday: Sunday = 0 -> Monday = 0
            bool changed = false;
            for (auto it = alarms_.begin(); it != alarms_.end();) {
                bool match = it->hour == tm_now.tm_hour && it->minute == tm_now.tm_min &&
                             it->last_fired != key && (it->days == 0 || (it->days >> weekday_bit) & 1);
                if (match) {
                    fire = true;
                    char hm[8];
                    snprintf(hm, sizeof(hm), "%02d:%02d", it->hour, it->minute);
                    ring_title = std::string("Báo thức ") + hm;
                    ring_sub = it->label;
                    it->last_fired = key;
                    if (it->days == 0) {
                        it = alarms_.erase(it);
                        changed = true;
                        continue;
                    }
                }
                ++it;
            }
            if (changed) Save();
        }
    }
    if (fire) Ring(ring_title, ring_sub, static_cast<int>(kRingSeconds));

    if (ringing_) {
        if (now_us >= ring_until_us_) {
            StopRinging();
        }
    }
}

std::string Planner::StatusText() {
    std::lock_guard<std::mutex> lock(mutex_);
    char buf[40];
    if (!timers_.empty()) {
        int64_t left = 0;
        int64_t now = esp_timer_get_time();
        bool first = true;
        for (const auto& t : timers_) {
            int64_t s = (t.end_us - now) / 1000000;
            if (first || s < left) left = s;
            first = false;
        }
        if (left < 0) left = 0;
        snprintf(buf, sizeof(buf), "Hẹn giờ %02d:%02d", (int)(left / 60), (int)(left % 60));
        return buf;
    }
    struct tm tm_now;
    if (alarms_.empty() || !TimeValid(&tm_now)) return "";
    int best = 99999;
    int best_h = 0, best_m = 0;
    int now_min = tm_now.tm_hour * 60 + tm_now.tm_min;
    for (const auto& a : alarms_) {
        for (int d = 0; d < 8; ++d) {
            int wd = (tm_now.tm_wday + 6 + d) % 7;
            bool day_ok = a.days == 0 ? d <= 1 : ((a.days >> wd) & 1);
            if (!day_ok) continue;
            int delta = d * 1440 + a.hour * 60 + a.minute - now_min;
            if (delta <= 0) continue;
            if (delta < best) {
                best = delta;
                best_h = a.hour;
                best_m = a.minute;
            }
            break;
        }
    }
    if (best == 99999) return "";
    snprintf(buf, sizeof(buf), "Báo thức %02d:%02d", best_h, best_m);
    return buf;
}

void Planner::RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.alarm.set",
        "Set an alarm clock. Use when the user asks to wake them or remind them at a clock time, "
        "e.g. 'dat bao thuc 6 gio 30 sang'. hour is 0-23 (24-hour clock; convert 'sang/chieu/toi' "
        "yourself), minute 0-59. repeat is once, daily, weekdays or weekends. label is optional. "
        "Confirm the time back to the user in one short sentence.",
        PropertyList({Property("hour", kPropertyTypeInteger, 7, 0, 23),
                      Property("minute", kPropertyTypeInteger, 0, 0, 59),
                      Property("label", kPropertyTypeString, std::string("")),
                      Property("repeat", kPropertyTypeString, std::string("once"))}),
        [](const PropertyList& p) -> ToolResult {
            return GetInstance().AddAlarm(p["hour"].value<int>(), p["minute"].value<int>(),
                                          p["label"].value<std::string>(), p["repeat"].value<std::string>());
        });

    mcp.AddTool(
        "self.timer.set",
        "Start a countdown timer, e.g. for cooking: 'hen gio 15 phut'. minutes 0-1440 and seconds "
        "0-59 are added together. label is optional (e.g. 'luoc trung'). Confirm in one short sentence.",
        PropertyList({Property("minutes", kPropertyTypeInteger, 0, 0, 1440),
                      Property("seconds", kPropertyTypeInteger, 0, 0, 59),
                      Property("label", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& p) -> ToolResult {
            int total = p["minutes"].value<int>() * 60 + p["seconds"].value<int>();
            return GetInstance().AddTimer(total, p["label"].value<std::string>());
        });

    mcp.AddTool("self.alarm.list",
                "List the alarms and running timers (JSON). Use when the user asks what alarms or timers are set "
                "or how much time is left.",
                PropertyList(), [](const PropertyList&) -> ToolResult { return GetInstance().ListJson(); });

    mcp.AddTool(
        "self.alarm.cancel",
        "Cancel an alarm by id (see self.alarm.list), or every alarm when id is 0.",
        PropertyList({Property("id", kPropertyTypeInteger, 0, 0, 1000)}),
        [](const PropertyList& p) -> ToolResult { return GetInstance().Cancel(p["id"].value<int>()); });

    mcp.AddTool("self.timer.cancel", "Cancel every running countdown timer.", PropertyList(),
                [](const PropertyList&) -> ToolResult { return GetInstance().CancelTimers(); });

    mcp.AddTool("self.alarm.stop",
                "Silence an alarm or timer that is ringing right now. Use when the user says to turn off, "
                "stop or snooze the alarm.",
                PropertyList(), [](const PropertyList&) -> ToolResult {
                    bool was = GetInstance().Ringing();
                    GetInstance().StopRinging();
                    return std::string(was ? "Stopped" : "Nothing is ringing");
                });
}
