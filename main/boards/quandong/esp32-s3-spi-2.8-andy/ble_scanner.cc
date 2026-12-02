#include "ble_scanner.h"

#include <algorithm>
#include <cstdio>

#include <esp_log.h>
#include <nvs_flash.h>

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "ble_audio_bridge.h"

#define TAG "BleScanner"

BleScanner& BleScanner::GetInstance() {
    static BleScanner instance;
    return instance;
}

static std::string FormatAddress(const ble_addr_t& addr) {
    char buf[18];
    // NimBLE stores the address least-significant byte first.
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             addr.val[5], addr.val[4], addr.val[3], addr.val[2], addr.val[1], addr.val[0]);
    return buf;
}

void BleScanner::OnReset(int reason) {
    ESP_LOGW(TAG, "NimBLE host reset, reason=%d", reason);
}

void BleScanner::OnSync() {
    auto& self = GetInstance();
    // Make sure we have a usable address (public or random) before scanning.
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr failed: %d", rc);
        return;
    }
    BleAudioBridge::GetInstance().StartAdvertising();
    xEventGroupSetBits(self.events_, kSyncedBit);
}

void BleScanner::HostTask(void* param) {
    // Runs until nimble_port_stop(); we never stop it.
    nimble_port_run();
    nimble_port_freertos_deinit();
}

bool BleScanner::Initialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        return true;
    }

    events_ = xEventGroupCreate();
    if (events_ == nullptr) {
        return false;
    }

    // NVS is already initialised by the application; the BT controller needs it.
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return false;
    }

    BleAudioBridge::GetInstance().RegisterServices();
    ble_hs_cfg.sync_cb = OnSync;
    ble_hs_cfg.reset_cb = OnReset;
    ble_svc_gap_device_name_set("ES3C28P");
    nimble_port_freertos_init(HostTask);

    EventBits_t bits = xEventGroupWaitBits(events_, kSyncedBit, pdFALSE, pdTRUE, pdMS_TO_TICKS(5000));
    if (!(bits & kSyncedBit)) {
        ESP_LOGE(TAG, "NimBLE host did not sync within 5 s");
        return false;
    }

    initialized_ = true;
    ESP_LOGI(TAG, "NimBLE host ready");
    return true;
}

int BleScanner::GapEvent(struct ble_gap_event* event, void* arg) {
    auto* self = static_cast<BleScanner*>(arg);
    switch (event->type) {
        case BLE_GAP_EVENT_DISC:
            self->HandleDiscovery(event);
            break;
        case BLE_GAP_EVENT_DISC_COMPLETE:
            self->last_gap_status_ = event->disc_complete.reason;
            self->scanning_ = false;
            xEventGroupSetBits(self->events_, kScanDoneBit);
            break;
        default:
            break;
    }
    return 0;
}

void BleScanner::HandleDiscovery(const struct ble_gap_event* event) {
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data) != 0) {
        return;
    }

    std::string address = FormatAddress(event->disc.addr);
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = std::find_if(devices_.begin(), devices_.end(),
                           [&](const BleDevice& d) { return d.address == address; });
    if (it == devices_.end()) {
        devices_.push_back(BleDevice{});
        it = devices_.end() - 1;
        it->address = address;
    }

    it->rssi = std::max<int>(it->rssi, event->disc.rssi);
    if (event->disc.event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
        event->disc.event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND) {
        it->connectable = true;
    }
    // The name often arrives in the scan response, so only overwrite when present.
    if (fields.name != nullptr && fields.name_len > 0) {
        it->name.assign(reinterpret_cast<const char*>(fields.name), fields.name_len);
    }
    for (int i = 0; i < fields.num_uuids16; i++) {
        uint16_t uuid = fields.uuids16[i].value;
        if (std::find(it->service_uuids16.begin(), it->service_uuids16.end(), uuid) ==
            it->service_uuids16.end()) {
            it->service_uuids16.push_back(uuid);
        }
    }
}

std::vector<BleDevice> BleScanner::Scan(uint32_t duration_ms, std::string* error) {
    auto fail = [&](const char* message) {
        if (error) *error = message;
        return std::vector<BleDevice>{};
    };

    if (!Initialize()) {
        return fail("Bluetooth stack failed to start (check free internal RAM)");
    }
    if (duration_ms < 1000) duration_ms = 1000;
    if (duration_ms > 30000) duration_ms = 30000;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (scanning_) {
            return fail("A scan is already running");
        }
        devices_.clear();
        scanning_ = true;
    }
    xEventGroupClearBits(events_, kScanDoneBit);

    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        scanning_ = false;
        return fail("No usable BLE address");
    }

    struct ble_gap_disc_params params = {};
    params.passive = 0;           // active scan so we also get scan responses (names)
    params.filter_duplicates = 0; // we de-duplicate ourselves to keep the best RSSI
    params.itvl = 0;              // controller defaults
    params.window = 0;

    rc = ble_gap_disc(own_addr_type, static_cast<int32_t>(duration_ms), &params, GapEvent, this);
    if (rc != 0) {
        scanning_ = false;
        ESP_LOGE(TAG, "ble_gap_disc failed: %d", rc);
        return fail("Failed to start BLE scan");
    }

    EventBits_t bits = xEventGroupWaitBits(events_, kScanDoneBit, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(duration_ms + 2000));
    if (!(bits & kScanDoneBit)) {
        ble_gap_disc_cancel();
        scanning_ = false;
    }

    auto results = LastResults();
    std::sort(results.begin(), results.end(),
              [](const BleDevice& a, const BleDevice& b) { return a.rssi > b.rssi; });
    ESP_LOGI(TAG, "Scan finished: %d devices", (int)results.size());
    return results;
}

std::vector<BleDevice> BleScanner::LastResults() {
    std::lock_guard<std::mutex> lock(mutex_);
    return devices_;
}

std::string BleScanner::Describe(const BleDevice& device) {
    char buf[96];
    snprintf(buf, sizeof(buf), "%s  %s  %ddBm",
             device.name.empty() ? "(unnamed)" : device.name.c_str(),
             device.address.c_str(), device.rssi);
    return buf;
}
