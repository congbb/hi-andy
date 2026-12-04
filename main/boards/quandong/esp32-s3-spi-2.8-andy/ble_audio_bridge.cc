#include "ble_audio_bridge.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <esp_log.h>
#include <esp_mac.h>

#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "protocols/protocol.h"

#define TAG "BleAudioBridge"

// a1d70011-6b0a-4c1e-9f3e-5a0d1a0e0001 (service, Quandong; Otto uses a1d70001), ...0012 (audio notify) -- NimBLE wants little endian.
static const ble_uuid128_t kServiceUuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x0e, 0x1a, 0x0d, 0x5a, 0x3e, 0x9f, 0x1e, 0x4c, 0x0a, 0x6b, 0x11, 0x00, 0xd7, 0xa1);
static const ble_uuid128_t kAudioUuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x0e, 0x1a, 0x0d, 0x5a, 0x3e, 0x9f, 0x1e, 0x4c, 0x0a, 0x6b, 0x12, 0x00, 0xd7, 0xa1);

// ...0013 (device ID, read): the chip's Wi-Fi MAC as text, e.g. "7c:0c:5f:52:14:70". It is the same ID the board sends
// to the media relay, so the phone page can show it for activation and ask the relay whether it is already unlocked.
static const ble_uuid128_t kMacUuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x0e, 0x1a, 0x0d, 0x5a, 0x3e, 0x9f, 0x1e, 0x4c, 0x0a, 0x6b, 0x13, 0x00, 0xd7, 0xa1);

static constexpr size_t kMaxQueuedFrames = 400;  // ~24 s of 60 ms frames
static constexpr size_t kHeaderSize = 6;

BleAudioBridge& BleAudioBridge::GetInstance() {
    static BleAudioBridge instance;
    return instance;
}

int BleAudioBridge::AccessCb(uint16_t, uint16_t, struct ble_gatt_access_ctxt* ctxt, void*) {
    if (ctxt && ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR && ble_uuid_cmp(ctxt->chr->uuid, &kMacUuid.u) == 0) {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        char buf[18];
        snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return os_mbuf_append(ctxt->om, buf, strlen(buf)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;  // the audio characteristic is notify-only
}

void BleAudioBridge::RegisterServices() {
    static struct ble_gatt_chr_def characteristics[3];
    static struct ble_gatt_svc_def services[2];
    characteristics[0] = {};
    characteristics[0].uuid = &kAudioUuid.u;
    characteristics[0].access_cb = AccessCb;
    characteristics[0].flags = BLE_GATT_CHR_F_NOTIFY;
    characteristics[0].val_handle = &audio_val_handle_;
    characteristics[1] = {};
    characteristics[1].uuid = &kMacUuid.u;
    characteristics[1].access_cb = AccessCb;
    characteristics[1].flags = BLE_GATT_CHR_F_READ;
    characteristics[2] = {};  // terminator
    services[0] = {};
    services[0].type = BLE_GATT_SVC_TYPE_PRIMARY;
    services[0].uuid = &kServiceUuid.u;
    services[0].characteristics = characteristics;
    services[1] = {};  // terminator

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_att_set_preferred_mtu(247);
    int rc = ble_gatts_count_cfg(services);
    if (rc == 0) rc = ble_gatts_add_svcs(services);
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT service registration failed: %d", rc);
    }
}

void BleAudioBridge::StartAdvertising() {
    struct ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    const char* name = "ES3C28P";
    fields.name = reinterpret_cast<const uint8_t*>(name);
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;
    fields.uuids128 = const_cast<ble_uuid128_t*>(&kServiceUuid);
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_set_fields failed: %d", rc);
        return;
    }

    uint8_t own_addr_type;
    if (ble_hs_id_infer_auto(0, &own_addr_type) != 0) {
        return;
    }
    struct ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(own_addr_type, nullptr, BLE_HS_FOREVER, &params, GapEvent, this);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "adv_start failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "Advertising as ES3C28P");
    }
}

int BleAudioBridge::GapEvent(struct ble_gap_event* event, void* arg) {
    auto* self = static_cast<BleAudioBridge*>(arg);
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                self->conn_handle_ = event->connect.conn_handle;
                ESP_LOGI(TAG, "Phone connected");
                self->Clear();
                self->EnsureSenderTask();
                if (self->on_connection_changed_) self->on_connection_changed_(true);
            } else {
                self->StartAdvertising();
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGI(TAG, "Phone disconnected, reason=%d", event->disconnect.reason);
            self->conn_handle_ = kNoConn;
            self->Clear();
            if (self->on_connection_changed_) self->on_connection_changed_(false);
            self->StartAdvertising();
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            self->StartAdvertising();
            break;
        case BLE_GAP_EVENT_MTU:
            ESP_LOGI(TAG, "MTU = %d", event->mtu.value);
            break;
        default:
            break;
    }
    return 0;
}

void BleAudioBridge::Push(const AudioStreamPacket& packet) {
    if (!connected() || packet.payload.empty()) {
        return;
    }
    std::vector<uint8_t> frame;
    frame.reserve(packet.payload.size() + 4);
    frame.push_back(static_cast<uint8_t>(packet.sample_rate / 1000));
    frame.push_back(static_cast<uint8_t>(packet.frame_duration));
    frame.insert(frame.end(), packet.payload.begin(), packet.payload.end());

    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.size() >= kMaxQueuedFrames) {
        return;  // phone is too slow; drop rather than block the audio path
    }
    queue_.push_back(std::move(frame));
}

void BleAudioBridge::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
}

void BleAudioBridge::EnsureSenderTask() {
    if (sender_ == nullptr) {
        xTaskCreate(SenderTask, "ble_audio", 4096, this, 4, &sender_);
    }
}

void BleAudioBridge::SenderTask(void* arg) {
    auto* self = static_cast<BleAudioBridge*>(arg);
    for (;;) {
        uint16_t conn = self->conn_handle_;
        std::vector<uint8_t> frame;
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (conn != kNoConn && !self->queue_.empty()) {
                frame = self->queue_.front();
            }
        }
        if (frame.empty()) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        const uint8_t rate_khz = frame[0];
        const uint8_t frame_ms = frame[1];
        const uint8_t* opus = frame.data() + 2;
        const size_t opus_len = frame.size() - 2;

        size_t chunk = std::max<int>(20, ble_att_mtu(conn) - 3 - kHeaderSize);
        size_t total = (opus_len + chunk - 1) / chunk;
        bool ok = true;
        for (size_t i = 0; i < total && ok; i++) {
            size_t off = i * chunk;
            size_t len = std::min(chunk, opus_len - off);
            uint8_t buf[kHeaderSize + 512];
            if (len > 512) { len = 512; }
            buf[0] = self->seq_ & 0xFF;
            buf[1] = self->seq_ >> 8;
            buf[2] = rate_khz;
            buf[3] = frame_ms;
            buf[4] = static_cast<uint8_t>(i);
            buf[5] = static_cast<uint8_t>(total);
            memcpy(buf + kHeaderSize, opus + off, len);

            for (int attempt = 0; attempt < 50; attempt++) {
                struct os_mbuf* om = ble_hs_mbuf_from_flat(buf, kHeaderSize + len);
                if (om == nullptr) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                int rc = ble_gatts_notify_custom(conn, self->audio_val_handle_, om);
                if (rc == 0) break;
                if (rc != BLE_HS_ENOMEM && rc != BLE_HS_EBUSY) {
                    ok = false;  // connection gone or notifications not enabled
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
        self->seq_++;
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (!self->queue_.empty()) self->queue_.pop_front();
        }
        // Pace at slightly faster than real time so the phone's buffer stays topped up.
        vTaskDelay(pdMS_TO_TICKS(std::max<int>(10, frame_ms * 85 / 100)));
    }
}
