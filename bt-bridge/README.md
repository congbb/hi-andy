# Mạch cầu loa Bluetooth cho BonBox

Chip ESP32-S3 của BonBox chỉ có Bluetooth LE, không phát được tới loa Bluetooth (loa dùng A2DP, cần Bluetooth Classic).
Mạch cầu là một ESP32 đời đầu (ESP32 DevKit V1, module ESP-WROOM-32) cắm vào jack UART của BonBox:
BonBox gửi âm thanh đang phát (PCM mono 24 kHz) qua UART, mạch cầu phát A2DP tới loa.

## Nối dây (dây 1.25 mm 4P ra dupont cái, không cần hàn)

| Jack UART trên BonBox | ESP32 DevKit |
|---|---|
| 5V | VIN |
| GND | GND |
| TX (IO43) | RX2 (GPIO16) |
| RX (IO44) | TX2 (GPIO17) |

Đèn xanh trên DevKit (GPIO2): tắt = chưa có loa, nhấp nháy = đang tìm/đang nối, sáng = đang phát.

## Nạp

GitHub Actions (`.github/workflows/build-bt-bridge.yml`) build ra `bonbox-bt-bridge-FULL.bin`, nạp ở địa chỉ `0x0`
(esptool hoặc trang nạp esptool-js). Lần đầu mới cần nạp; sau đó mạch chạy một mình.

## Giao thức

Xem `main/bt_link_proto.h` (bản sao giống hệt nằm ở `main/boards/quandong/esp32-s3-spi-2.8-andy/`).
UART 1 000 000 baud. Mạch cầu gửi trạng thái mỗi 2 giây; BonBox không nghe thấy 6 giây thì coi như rút mạch ra.
Loa đã nối được nhớ trong NVS và tự nối lại khi bật nguồn (thử lại sau 5, 10, 20... tối đa 60 giây).
