#include "improv_serial.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <driver/usb_serial_jtag.h>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "ssid_manager.h"

#define TAG "ImprovSerial"

namespace {

constexpr uint8_t kVersion = 1;
// Packet types
constexpr uint8_t kTypeCurrentState = 0x01;
constexpr uint8_t kTypeErrorState = 0x02;
constexpr uint8_t kTypeRpcCommand = 0x03;
constexpr uint8_t kTypeRpcResult = 0x04;
// States
constexpr uint8_t kStateReady = 0x02;
constexpr uint8_t kStateProvisioning = 0x03;
constexpr uint8_t kStateProvisioned = 0x04;
// Errors
constexpr uint8_t kErrNone = 0x00;
constexpr uint8_t kErrInvalidRpc = 0x01;
constexpr uint8_t kErrUnknownRpc = 0x02;
// RPC commands
constexpr uint8_t kCmdWifiSettings = 0x01;
constexpr uint8_t kCmdCurrentState = 0x02;
constexpr uint8_t kCmdDeviceInfo = 0x03;
constexpr uint8_t kCmdScanNetworks = 0x04;

const char kHeader[6] = {'I', 'M', 'P', 'R', 'O', 'V'};

uint8_t g_state = kStateReady;

void Write(const std::vector<uint8_t>& bytes) {
    size_t off = 0;
    while (off < bytes.size()) {
        int n = usb_serial_jtag_write_bytes(bytes.data() + off, bytes.size() - off, pdMS_TO_TICKS(200));
        if (n <= 0) break;
        off += n;
    }
}

void SendPacket(uint8_t type, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> p(kHeader, kHeader + 6);
    p.push_back(kVersion);
    p.push_back(type);
    p.push_back(static_cast<uint8_t>(data.size()));
    p.insert(p.end(), data.begin(), data.end());
    uint8_t sum = 0;
    for (uint8_t b : p) sum += b;
    p.push_back(sum);
    Write(p);
}

void SendState(uint8_t state) {
    g_state = state;
    SendPacket(kTypeCurrentState, {state});
}

void SendError(uint8_t err) { SendPacket(kTypeErrorState, {err}); }

// RPC result: [command][length of following strings][len,bytes]...
void SendResult(uint8_t command, const std::vector<std::string>& strings) {
    std::vector<uint8_t> body;
    for (const auto& s : strings) {
        size_t n = std::min<size_t>(s.size(), 255);
        body.push_back(static_cast<uint8_t>(n));
        body.insert(body.end(), s.begin(), s.begin() + n);
    }
    std::vector<uint8_t> data = {command, static_cast<uint8_t>(body.size())};
    data.insert(data.end(), body.begin(), body.end());
    SendPacket(kTypeRpcResult, data);
}

bool IsConnected() {
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
}

void HandleScan() {
    wifi_scan_config_t cfg = {};
    cfg.show_hidden = false;
    if (esp_wifi_scan_start(&cfg, true) == ESP_OK) {
        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        count = std::min<uint16_t>(count, 20);
        std::vector<wifi_ap_record_t> records(count);
        if (count > 0 && esp_wifi_scan_get_ap_records(&count, records.data()) == ESP_OK) {
            std::sort(records.begin(), records.begin() + count,
                      [](const wifi_ap_record_t& a, const wifi_ap_record_t& b) { return a.rssi > b.rssi; });
            for (uint16_t i = 0; i < count; i++) {
                std::string ssid(reinterpret_cast<const char*>(records[i].ssid));
                if (ssid.empty()) continue;
                SendResult(kCmdScanNetworks,
                           {ssid, std::to_string(records[i].rssi),
                            records[i].authmode == WIFI_AUTH_OPEN ? "NO" : "YES"});
            }
        }
    } else {
        ESP_LOGW(TAG, "Wi-Fi scan not available right now");
    }
    SendResult(kCmdScanNetworks, {});  // end of list
}

void HandleRpc(const uint8_t* data, size_t len) {
    if (len < 2) { SendError(kErrInvalidRpc); return; }
    uint8_t cmd = data[0], n = data[1];
    if (static_cast<size_t>(n) + 2 > len) { SendError(kErrInvalidRpc); return; }
    const uint8_t* arg = data + 2;

    switch (cmd) {
        case kCmdWifiSettings: {
            if (n < 2) { SendError(kErrInvalidRpc); return; }
            size_t ssid_len = arg[0];
            if (1 + ssid_len + 1 > n) { SendError(kErrInvalidRpc); return; }
            std::string ssid(reinterpret_cast<const char*>(arg + 1), ssid_len);
            size_t pw_len = arg[1 + ssid_len];
            if (1 + ssid_len + 1 + pw_len > n || ssid.empty()) { SendError(kErrInvalidRpc); return; }
            std::string pw(reinterpret_cast<const char*>(arg + 2 + ssid_len), pw_len);

            SendError(kErrNone);
            SendState(kStateProvisioning);
            ESP_LOGI(TAG, "Saving Wi-Fi '%s' received over USB", ssid.c_str());
            SsidManager::GetInstance().AddSsid(ssid, pw);
            SendState(kStateProvisioned);
            SendResult(kCmdWifiSettings, {});
            // Restart so the normal boot path connects with the saved network.
            vTaskDelay(pdMS_TO_TICKS(1500));
            esp_restart();
            break;
        }
        case kCmdCurrentState:
            SendState(IsConnected() ? kStateProvisioned : kStateReady);
            break;
        case kCmdDeviceInfo: {
            auto* app = esp_app_get_description();
            SendResult(kCmdDeviceInfo, {"Hi Andy", app ? app->version : "", "ESP32-S3", "Hi-Andy"});
            break;
        }
        case kCmdScanNetworks:
            HandleScan();
            break;
        default:
            SendError(kErrUnknownRpc);
    }
}

void Process(std::vector<uint8_t>& buf) {
    for (;;) {
        // find header
        auto it = std::search(buf.begin(), buf.end(), kHeader, kHeader + 6);
        if (it == buf.end()) {
            // keep last 5 bytes in case the header is split across reads
            if (buf.size() > 5) buf.erase(buf.begin(), buf.end() - 5);
            return;
        }
        buf.erase(buf.begin(), it);
        if (buf.size() < 9) return;  // header(6) + version + type + length
        size_t len = buf[8];
        size_t total = 9 + len + 1;
        if (buf.size() < total) return;
        uint8_t sum = 0;
        for (size_t i = 0; i < total - 1; i++) sum += buf[i];
        if (buf[7] != kTypeRpcCommand || buf[6] != kVersion || sum != buf[total - 1]) {
            buf.erase(buf.begin(), buf.begin() + 6);  // skip this header, resync
            continue;
        }
        std::vector<uint8_t> payload(buf.begin() + 9, buf.begin() + 9 + len);
        buf.erase(buf.begin(), buf.begin() + total);
        HandleRpc(payload.data(), payload.size());
    }
}

void Task(void*) {
    std::vector<uint8_t> buf;
    uint8_t tmp[128];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(tmp, sizeof(tmp), pdMS_TO_TICKS(100));
        if (n > 0) {
            buf.insert(buf.end(), tmp, tmp + n);
            if (buf.size() > 1024) buf.erase(buf.begin(), buf.end() - 512);
            Process(buf);
        }
    }
}

}  // namespace

void ImprovSerial::Start() {
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 1024;
    cfg.tx_buffer_size = 1024;
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        ESP_LOGW(TAG, "USB Serial/JTAG driver not available; Wi-Fi setup over USB disabled");
        return;
    }
    xTaskCreate(Task, "improv", 6144, nullptr, 3, nullptr);
    ESP_LOGI(TAG, "Improv Wi-Fi over USB ready");
}
