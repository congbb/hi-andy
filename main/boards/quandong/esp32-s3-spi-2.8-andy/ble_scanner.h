#ifndef _BLE_SCANNER_H_
#define _BLE_SCANNER_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>

// A device seen during a BLE scan.
struct BleDevice {
    std::string address;   // "AA:BB:CC:DD:EE:FF"
    std::string name;      // empty when the device does not advertise a name
    int rssi = -127;       // dBm, strongest value seen during the scan
    bool connectable = false;
    std::vector<uint16_t> service_uuids16;  // 16-bit service UUIDs from the advertisement
};

// BLE observer built on NimBLE (the ESP32-S3 controller is BLE-only; it has no
// Bluetooth Classic / BR-EDR radio, so this class cannot see classic-only speakers).
class BleScanner {
public:
    static BleScanner& GetInstance();

    // Starts the NimBLE host on first use. Safe to call repeatedly.
    bool Initialize();

    // Blocking scan. Returns devices sorted by RSSI (strongest first).
    // Returns an empty list and sets error on failure.
    std::vector<BleDevice> Scan(uint32_t duration_ms, std::string* error = nullptr);

    bool IsScanning() const { return scanning_; }
    std::vector<BleDevice> LastResults();

    // Convenience: "<name or (unnamed)> <addr> <rssi>dBm" lines for the LCD.
    static std::string Describe(const BleDevice& device);

private:
    BleScanner() = default;

    static int GapEvent(struct ble_gap_event* event, void* arg);
    static void OnSync();
    static void OnReset(int reason);
    static void HostTask(void* param);

    void HandleDiscovery(const struct ble_gap_event* event);

    static constexpr EventBits_t kSyncedBit = BIT0;
    static constexpr EventBits_t kScanDoneBit = BIT1;

    EventGroupHandle_t events_ = nullptr;
    bool initialized_ = false;
    volatile bool scanning_ = false;
    std::mutex mutex_;
    std::vector<BleDevice> devices_;
    int last_gap_status_ = 0;
};

#endif  // _BLE_SCANNER_H_
