#include "home_info.h"

#include <array>
#include <cstdio>
#include <cstdlib>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"
#include "http.h"
#include "media_player.h"
#include "settings.h"

#define TAG "HomeInfo"

namespace {
constexpr int64_t kRefreshEveryUs = 10LL * 60 * 1000000;
constexpr int64_t kRetryEveryUs = 30LL * 1000000;

std::string UrlEncodeText(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

int Num(const cJSON* obj, const char* key, int fallback) {
    const cJSON* it = obj ? cJSON_GetObjectItem(obj, key) : nullptr;
    return cJSON_IsNumber(it) ? it->valueint : fallback;
}

std::string Str(const cJSON* obj, const char* key) {
    const cJSON* it = obj ? cJSON_GetObjectItem(obj, key) : nullptr;
    return cJSON_IsString(it) && it->valuestring ? it->valuestring : "";
}

// POSIX TZ strings count east of UTC as negative: +07:00 is "UTC-7".
void ApplyTimezone(int utc_seconds) {
    char sign = utc_seconds >= 0 ? '-' : '+';
    int a = utc_seconds >= 0 ? utc_seconds : -utc_seconds;
    char buf[24];
    if (a % 3600) {
        snprintf(buf, sizeof(buf), "UTC%c%d:%02d", sign, a / 3600, (a % 3600) / 60);
    } else {
        snprintf(buf, sizeof(buf), "UTC%c%d", sign, a / 3600);
    }
    setenv("TZ", buf, 1);
    tzset();
}
}  // namespace

HomeInfo& HomeInfo::GetInstance() {
    static HomeInfo instance;
    return instance;
}

std::string HomeInfo::City() {
    Settings settings("andy", false);
    return settings.GetString("city", "");
}

void HomeInfo::SetCity(const std::string& city) {
    Settings settings("andy", true);
    if (city.empty()) {
        settings.EraseKey("city");
    } else {
        settings.SetString("city", city);
    }
    GetInstance().RequestRefresh();
}

void HomeInfo::Start() {
    if (started_) return;
    started_ = true;
    setenv("TZ", "UTC-7", 1);  // Vietnam until the relay tells us where the board really is
    tzset();
    xTaskCreate(TaskEntry, "home_info", 10240, this, 2, nullptr);  // HTTPS needs a big stack
}

HomeData HomeInfo::Get() {
    std::lock_guard<std::mutex> lock(mutex_);
    return data_;
}

void HomeInfo::RequestRefresh() { refresh_ = true; }

void HomeInfo::TaskEntry(void* arg) {
    static_cast<HomeInfo*>(arg)->Run();
    vTaskDelete(nullptr);
}

void HomeInfo::Run() {
    vTaskDelay(pdMS_TO_TICKS(8000));  // let Wi-Fi come up first
    int64_t next_try = 0;
    while (true) {
        int64_t now = esp_timer_get_time();
        bool due = refresh_ || (now - last_ok_ > kRefreshEveryUs);
        if (due && now >= next_try) {
            if (FetchOnce()) {
                refresh_ = false;
                last_ok_ = esp_timer_get_time();
            } else {
                next_try = esp_timer_get_time() + kRetryEveryUs;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

bool HomeInfo::FetchOnce() {
    auto network = Board::GetInstance().GetNetwork();
    if (!network) return false;
    auto http = network->CreateHttp(0);
    if (!http) return false;
    std::string url = MediaPlayer::RelayBase() + "/info";
    std::string city = City();
    if (!city.empty()) url += "?city=" + UrlEncodeText(city);
    http->SetTimeout(12000);
    http->SetHeader("Accept-Encoding", "identity");
    if (!http->Open("GET", url)) {
        ESP_LOGW(TAG, "Cannot reach %s", url.c_str());
        return false;
    }
    auto status = http->GetStatusCode();
    ESP_LOGI(TAG, "GET %s -> %d", url.c_str(), status ? *status : -1);
    std::string body;
    if (status && *status == 200) {
        std::array<char, 512> buf;
        while (body.size() < 4096) {
            auto n = http->Read(buf.data(), buf.size());
            if (!n || *n == 0) break;
            body.append(buf.data(), *n);
        }
    }
    http->Close();
    if (body.empty()) return false;

    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return false;
    HomeData d;
    d.valid = cJSON_IsTrue(cJSON_GetObjectItem(root, "ok")) || Num(root, "ok", 0) == 1;
    d.city = Str(root, "city");
    d.utc = Num(root, "utc", 25200);
    const cJSON* date = cJSON_GetObjectItem(root, "date");
    d.y = Num(date, "y", 0);
    d.m = Num(date, "m", 0);
    d.d = Num(date, "d", 0);
    const cJSON* lunar = cJSON_GetObjectItem(root, "lunar");
    d.lunar_d = Num(lunar, "d", 0);
    d.lunar_m = Num(lunar, "m", 0);
    d.lunar_y = Num(lunar, "y", 0);
    d.lunar_leap = Num(lunar, "leap", 0);
    d.can_chi = Str(lunar, "cc");
    const cJSON* hol = cJSON_GetObjectItem(root, "holiday");
    d.holiday = Str(hol, "name");
    d.holiday_days = Num(hol, "days", -1);
    const cJSON* wx = cJSON_GetObjectItem(root, "wx");
    if (wx) {
        d.has_wx = true;
        d.temp = Num(wx, "t", 0);
        d.feels = Num(wx, "feels", d.temp);
        d.hum = Num(wx, "hum", 0);
        d.icon = Num(wx, "icon", 2);
        d.is_day = Num(wx, "day", 1);
        d.desc = Str(wx, "desc");
        d.pop3 = Num(wx, "pop3", 0);
        d.rain_in = Num(wx, "rain_in", -1);
        d.uv = Num(wx, "uv", 0);
        d.tmax = Num(wx, "tmax", d.temp);
        d.tmin = Num(wx, "tmin", d.temp);
        d.aqi = Num(wx, "aqi", -1);
        d.aqi_lv = Num(wx, "aqi_lv", -1);
    }
    cJSON_Delete(root);
    if (!d.valid) return false;

    ApplyTimezone(d.utc);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        d.version = data_.version + 1;
        data_ = d;
    }
    ESP_LOGI(TAG, "Info ok: %s, lunar %d/%d, %s", d.city.c_str(), d.lunar_d, d.lunar_m,
             d.has_wx ? "weather ok" : "no weather");
    return true;
}
