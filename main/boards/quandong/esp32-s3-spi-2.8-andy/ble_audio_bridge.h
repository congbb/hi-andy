#ifndef _BLE_AUDIO_BRIDGE_H_
#define _BLE_AUDIO_BRIDGE_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

struct AudioStreamPacket;

// Mirrors the assistant's spoken replies (Opus frames) to a phone over a BLE GATT
// notify characteristic. The phone web app decodes and plays them, so the phone's
// own Bluetooth connection to a speaker carries the sound.
//
// Wire format of each notification (little endian):
//   [0..1] seq (u16, per Opus frame)   [2] sample rate in kHz   [3] frame ms
//   [4] fragment index                 [5] fragment count       [6..] Opus bytes
class BleAudioBridge {
public:
    static BleAudioBridge& GetInstance();

    // Called by BleScanner while the NimBLE host is being set up / synced.
    void RegisterServices();
    void StartAdvertising();

    // Feed one Opus frame (copied). Cheap; called from the audio path.
    void Push(const AudioStreamPacket& packet);
    void Clear();

    bool connected() const { return conn_handle_ != kNoConn; }
    void OnConnectionChanged(std::function<void(bool)> cb) { on_connection_changed_ = std::move(cb); }

private:
    BleAudioBridge() = default;
    static constexpr uint16_t kNoConn = 0xFFFF;

    static int GapEvent(struct ble_gap_event* event, void* arg);
    static int AccessCb(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt* ctxt, void* arg);
    static void SenderTask(void* arg);

    void EnsureSenderTask();

    std::atomic<uint16_t> conn_handle_{kNoConn};
    uint16_t audio_val_handle_ = 0;
    uint16_t seq_ = 0;
    std::mutex mutex_;
    std::deque<std::vector<uint8_t>> queue_;  // [seq,rate,ms] + opus, header added when sending
    TaskHandle_t sender_ = nullptr;
    std::function<void(bool)> on_connection_changed_;
};

#endif  // _BLE_AUDIO_BRIDGE_H_
