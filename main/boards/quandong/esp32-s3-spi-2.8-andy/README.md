# Hi Andy – Quandong ESP32-S3 2.8" SPI LCD (全动 2.8寸)

Fork từ board `quandong/esp32-s3-spi-2.8` của [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32).
Pin map giữ nguyên (ILI9341V SPI, ES8311, PA enable IO1, backlight IO45).

## Khác biệt so với bản gốc
| Hạng mục | Nội dung |
|---|---|
| Board type | `andy-quandong-s3-2.8` (tách riêng kênh OTA, không đè firmware gốc) |
| Wake word | **Hi Andy** (model ESP-SR `wn9_hiandy_tts2`) |
| Bluetooth | Dò thiết bị BLE (NimBLE) qua MCP tool `self.bluetooth.scan` |

## Build
```bash
# ESP-IDF >= 6.0.1 (khuyến nghị release/v6.1)
python scripts/build.py --list-wake-words | grep -i andy      # kiểm tra model có trong ESP-SR đang dùng
python scripts/build.py quandong/esp32-s3-spi-2.8-andy --language vi-VN --wake-word wn9_hiandy_tts2
idf.py flash monitor
```
Hoặc `idf.py menuconfig` → Board Type → "Hi Andy - Quandong ESP32-S3 2.8-inch SPI LCD".

## Dò Bluetooth
Nói "Hi Andy" rồi: "Quét Bluetooth xung quanh" – LLM gọi `self.bluetooth.scan(duration_seconds)`, kết quả
(tên, MAC, RSSI) hiện trên LCD và trả về cho LLM đọc lại.

## Phát ra loa Bluetooth qua điện thoại
ESP32-S3 chỉ có Bluetooth LE (không có A2DP), nên mạch không tự nối loa Bluetooth thường được.
Giải pháp: mạch quảng bá BLE tên `Hi-Andy`, gửi từng khung Opus của tiếng trả lời sang điện thoại qua
GATT notify; web app `docs/andy-app/index.html` giải mã và phát, âm thanh đi ra loa Bluetooth mà điện thoại đang nối.
Khi điện thoại đang nối, loa trên mạch tự tắt tiếng và bật lại khi ngắt.
Giới hạn: cần mở trang web trên điện thoại (Android Chrome; iPhone dùng Bluefy), trễ khoảng 0,3-0,5 s.
Chưa kiểm thử trên mạch thật.

## Phát ra loa Bluetooth qua mạch cầu (không cần điện thoại)
Cắm một ESP32 đời đầu (ESP32 DevKit V1, ESP-WROOM-32) vào jack UART 1.25 mm 4P của mạch bằng dây 1.25 mm ra dupont cái:
5V → VIN, GND → GND, TX (IO43) → RX2 (GPIO16), RX (IO44) → TX2 (GPIO17). Firmware của mạch cầu ở `bt-bridge/` (gốc repo).
- `bt_speaker.cc`: UART1 1 Mbaud trên IO43/IO44 (console của firmware nằm ở USB Serial/JTAG nên hai chân này trống).
  Lấy PCM ở `SetPcmTap` (trong `idle_screen.cc`), nhân theo âm lượng rồi gửi sang mạch cầu; mọi âm thanh (trả lời, nhạc,
  BonTivi, tiếng bíp) đều ra loa Bluetooth. Khi loa đã nối, loa trên mạch tắt tiếng (`SetLocalOutputMuted`).
- Tool `self.bt_speaker.scan/connect/disconnect/status` chỉ đăng ký sau lần đầu thấy mạch cầu (NVS `btspk/seen`),
  lúc đó mạch gửi `notifications/tools/list_changed`.
- `bt_speaker_view.cc`: trang "Loa Bluetooth" (danh sách loa, chạm để nối, Tìm loa / Ngắt / Quên loa / Đóng).
- Giao thức: `bt_link_proto.h`, bản sao giống hệt `bt-bridge/main/bt_link_proto.h`.
Chưa kiểm thử trên mạch thật. Lưu ý nguồn: chân 5V của jack UART lấy từ đường +5 (khi chạy pin là điện áp pin ~3,7–4,2 V),
ổn áp AMS1117 trên DevKit có thể không đủ khi chạy pin.



## Màn hình chờ, nhắc giờ, nhạc (bản 2.x)
- **Màn hình chờ** (`idle_screen.cc`): tờ lịch có ngày, giờ, âm lịch, thời tiết theo vị trí (relay đoán thành phố từ IP của mạch,
  hoặc nói "đổi thời tiết sang Đà Nẵng"), khả năng mưa, chỉ số không khí (AQI), đếm ngược đến Tết hoặc ngày lễ,
  thẻ "đang phát". Sáng về ban ngày, tối và giảm đèn nền sau 18 giờ. Nói "Hi Andy" hoặc nhấn BOOT là chuyển sang trợ lý.
- **Báo thức và hẹn giờ** (`planner.cc`): nói "đặt báo thức 6 giờ 30 sáng", "hẹn giờ 15 phút". Nhấn BOOT để tắt chuông.
- **Nhạc, radio, podcast** (`media_player.cc`): dùng chung relay với Otto, cần được kích hoạt trong trang admin.
- **Pin**: bật bằng `BATTERY_ADC_GPIO` trong `config.h` nếu mạch có đo pin.
- Font tiếng Việt đủ dấu `qd_*.c` tạo bằng lv_font_conv từ Inter (OFL).

## Trang chọn máy chủ (cảm ứng)

Chạm và giữ màn hình chờ khoảng 1,2 giây để mở trang "Máy chủ trợ lý": chọn xiaozhi.me hoặc go.bonion.cloud
(`https://go.bonion.cloud/ota/`, lưu vào NVS `wifi/ota_url`), mạch tự khởi động lại. Nếu chạm lệch vị trí,
mở trang này, đặt ngón tay xuống và bấm BOOT cho tới khi chấm đỏ nằm dưới ngón tay (4 hướng, được lưu lại).


## Bản không cảm ứng (ES3N28P)
Cùng một firmware chạy được cho cả ES3C28P (có cảm ứng) và ES3N28P (không cảm ứng): lúc khởi động mạch dò chip cảm ứng
FT6336G (địa chỉ I2C 0x38); không thấy thì bỏ qua cảm ứng. Trên mạch không cảm ứng, chọn máy chủ bằng nút BOOT:
giữ BOOT 2 giây ở màn hình chờ để mở trang "Máy chủ trợ lý", bấm BOOT để chuyển mục (xiaozhi.me / go.bonion.cloud / Đóng),
giữ BOOT 2 giây để chọn. Trang tự đóng sau 10 giây không thao tác.

## Cập nhật firmware ngay trên mạch

Giữ ngón tay trên màn hình chờ (hoặc giữ nút BOOT 2 giây trên mạch không cảm ứng) để mở trang "Máy chủ trợ lý",
chọn **Kiểm tra cập nhật**. Mạch hỏi `https://firmware.bonion.cloud/ota/quandong.json`:
- Không có bản mới: hiện "Bạn đang dùng bản mới nhất".
- Có bản mới: hiện "Có bản mới 2.6.0.x" và nút **Cập nhật ngay**; bấm thì tải, hiện thanh tiến trình, cài và tự khởi động lại.

Không có kiểm tra tự động. Mạch không cảm ứng: BOOT bấm để chuyển nút, giữ 2 giây để chọn.
Số phiên bản nằm trong `fw_version.h` (script `deploy-firmware.sh` tự ghi). File cho OTA là `hi-andy-quandong-2.8-APP.bin`
(`build/xiaozhi.bin`), khác với bản FULL dùng để nạp lần đầu qua trang nạp.
