# Cách có file bin và nạp vào mạch (không cần biết lập trình)

## Bước 1 – Nhờ GitHub build giúp (miễn phí, ~15-25 phút)
1. Đăng ký/đăng nhập https://github.com
2. Nhấn dấu + → New repository → đặt tên `hi-andy` → Create.
3. Nhấn "uploading an existing file", giải nén file zip này rồi kéo THẢ TOÀN BỘ nội dung (kể cả thư mục `.github`) vào → Commit changes.
4. Vào tab **Actions** → "Build Hi Andy firmware" → **Run workflow**.
5. Chờ dấu tích xanh → mở lần chạy đó → cuối trang mục **Artifacts** → tải `hi-andy-firmware` → giải nén ra `hi-andy-quandong-2.8-FULL.bin`.
(Nếu có dấu X đỏ: gửi mình ảnh/log lỗi, mình sửa.)

## Bước 2 – Nạp vào mạch
1. Cắm mạch vào máy tính bằng cáp USB-C (loại có truyền dữ liệu).
2. Mở https://espressif.github.io/esptool-js/ bằng Chrome/Edge → Connect → chọn cổng USB.
3. Flash Address: `0x0`, chọn file `hi-andy-quandong-2.8-FULL.bin` → Program.
4. Xong nhấn nút RESET trên mạch, kết nối Wi‑Fi theo hướng dẫn trên màn hình (hotspot `Xiaozhi-...`).

## Bước 3 – Phát ra loa Bluetooth qua điện thoại
1. Trong repo GitHub: Settings → Pages → Source: "Deploy from a branch" → Branch `main`, thư mục `/docs` → Save.
2. Sau ~1 phút, mở `https://TEN-GITHUB-CUA-BAN.github.io/hi-andy/andy-app/` trên điện thoại Android bằng Chrome.
3. Ghép loa Bluetooth với điện thoại trước. Trong trang bấm "Kết nối với mạch", chọn `Hi-Andy`.
4. Nói "Hi Andy" với mạch: tiếng trả lời ra loa Bluetooth. Giữ màn hình sáng và trang ở phía trước.
