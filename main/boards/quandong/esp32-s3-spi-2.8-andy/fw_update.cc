#include "fw_update.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "board.h"
#include "fw_version.h"
#include "http.h"
#include "ota.h"

#define TAG "FwUpdate"

namespace {

const char* const kInfoUrl = "https://firmware.bonion.cloud/ota/quandong.json";
const char* const kUrlPrefix = "https://firmware.bonion.cloud/";

std::mutex g_m;
FwUpdate::Info g_info;
std::string g_url;     // firmware address found by the last check
bool g_busy = false;   // a check task is running

// "2.6.0.13" -> {2,6,0,13}; false when it is not made of numbers and dots
bool ParseVersion(const std::string& s, int out[4]) {
    for (int i = 0; i < 4; i++) out[i] = 0;
    int idx = 0;
    size_t i = 0;
    if (s.empty()) return false;
    while (i < s.size()) {
        if (idx >= 4 || s[i] < '0' || s[i] > '9') return false;
        int v = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            v = v * 10 + (s[i] - '0');
            if (v > 100000) return false;
            i++;
        }
        out[idx++] = v;
        if (i < s.size()) {
            if (s[i] != '.' || i + 1 >= s.size()) return false;
            i++;
        }
    }
    return true;
}

bool IsNewer(const std::string& current, const std::string& latest) {
    int a[4], b[4];
    if (!ParseVersion(current, a) || !ParseVersion(latest, b)) return false;
    for (int i = 0; i < 4; i++) {
        if (b[i] != a[i]) return b[i] > a[i];
    }
    return false;
}

void SetError(const char* msg) {
    std::lock_guard<std::mutex> lock(g_m);
    g_info.state = FwUpdate::kError;
    g_info.error = msg;
    g_busy = false;
}

void CheckTask(void*) {
    std::string body;
    bool ok = false;
    {
        auto network = Board::GetInstance().GetNetwork();
        auto http = network ? network->CreateHttp(0) : nullptr;
        if (http) {
            http->SetTimeout(12000);
            http->SetHeader("Accept-Encoding", "identity");
            http->SetHeader("Cache-Control", "no-cache");
            if (http->Open("GET", kInfoUrl)) {
                auto status = http->GetStatusCode();
                ESP_LOGI(TAG, "GET %s -> %d", kInfoUrl, status ? *status : -1);
                if (status && *status == 200) {
                    std::array<char, 256> buf;
                    while (body.size() < 2048) {
                        auto n = http->Read(buf.data(), buf.size());
                        if (!n || *n == 0) break;
                        body.append(buf.data(), *n);
                    }
                    ok = !body.empty();
                }
            }
        }
    }
    if (!ok) {
        SetError("Không kết nối được máy chủ cập nhật. Kiểm tra Wi-Fi rồi thử lại.");
        vTaskDelete(nullptr);
        return;
    }

    std::string version, url;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root) {
        cJSON* v = cJSON_GetObjectItem(root, "version");
        cJSON* u = cJSON_GetObjectItem(root, "url");
        if (cJSON_IsString(v)) version = v->valuestring;
        if (cJSON_IsString(u)) url = u->valuestring;
        cJSON_Delete(root);
    }
    int tmp[4];
    if (!ParseVersion(version, tmp) || url.rfind(kUrlPrefix, 0) != 0 || !Ota::IsValidUrl(url)) {
        SetError("Dữ liệu cập nhật không hợp lệ. Thử lại sau.");
        vTaskDelete(nullptr);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_m);
        if (IsNewer(g_info.current, version)) {
            g_info.state = FwUpdate::kAvailable;
            g_info.latest = version;
            g_url = url;
        } else {
            g_info.state = FwUpdate::kLatest;
            g_info.latest = version;
        }
        g_busy = false;
    }
    ESP_LOGI(TAG, "latest %s, running %s", version.c_str(), g_info.current.c_str());
    vTaskDelete(nullptr);
}

}  // namespace

namespace FwUpdate {

const char* CurrentVersion() { return HIANDY_FW_VERSION; }

Info Get() {
    std::lock_guard<std::mutex> lock(g_m);
    if (g_info.current.empty()) g_info.current = HIANDY_FW_VERSION;
    return g_info;
}

void StartCheck() {
    {
        std::lock_guard<std::mutex> lock(g_m);
        if (g_busy || g_info.state == kDownloading) return;
        g_busy = true;
        g_info.current = HIANDY_FW_VERSION;
        g_info.state = kChecking;
        g_info.error.clear();
        g_info.latest.clear();
    }
    if (xTaskCreate(CheckTask, "fw_check", 10240, nullptr, 2, nullptr) != pdPASS) {
        SetError("Không đủ bộ nhớ để kiểm tra. Thử lại sau.");
    }
}

void StartInstall() {
    std::string url;
    {
        std::lock_guard<std::mutex> lock(g_m);
        if (g_info.state != kAvailable || g_url.empty()) return;
        url = g_url;
        g_info.state = kDownloading;
        g_info.progress = 0;
    }
    // Runs in the main task (like the MCP "upgrade_firmware" tool): the download blocks it, which is fine.
    Application::GetInstance().Schedule([url]() {
        auto& app = Application::GetInstance();
        auto& board = Board::GetInstance();
        app.SetDeviceState(kDeviceStateUpgrading);   // stops wake word handling and the chat screen
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        app.GetAudioService().Stop();
        vTaskDelay(pdMS_TO_TICKS(500));
        bool done = Ota::Upgrade(url, [](int progress, size_t) {
            std::lock_guard<std::mutex> lock(g_m);
            g_info.progress = progress;
        });
        if (!done) {
            ESP_LOGE(TAG, "install failed");
            app.GetAudioService().Start();
            board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            app.SetDeviceState(kDeviceStateIdle);
            SetError("Tải bản mới không thành công. Thử lại sau.");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(g_m);
            g_info.progress = 100;
        }
        vTaskDelay(pdMS_TO_TICKS(1500));   // let the screen show 100%
        app.Reboot();
    });
}

}  // namespace FwUpdate
