#ifndef _BONTIVI_H_
#define _BONTIVI_H_

#include <functional>

// BonTivi: "Xem mọi thứ trên màn hình chatbot". A Chrome tab on a computer in the same Wi-Fi is shown on
// this screen. The web page (bonion.cloud/tivi) captures the tab, scales it to at most 320x240 JPEG frames
// and 24 kHz mono Opus packets, and sends them over a WebSocket to ws://<board IP>:8080/bontivi. The board
// only decodes and shows them; nothing goes through a server.
//
// Binary messages: 8-byte header + data. Byte 0: 1 = baseline JPEG, 2 = Opus packet (60 ms). Bytes 4..7:
// pts in ms since the sender started, uint32 little-endian. Text messages are JSON:
//   page -> board: {"t":"hello","v":1,"ar":24000,"ac":1,"fd":60}, {"t":"stop"}
//   board -> page: {"t":"ok"}, {"t":"busy","msg":"..."}, {"t":"stop","msg":"..."}
namespace BonTivi {

constexpr int kPort = 8080;

// Once, with the LVGL lock held, after the display exists. wake keeps the screen lit while a video plays.
void Init(bool has_touch, std::function<void()> wake);
void Open();        // any task: shows the waiting page and starts the WebSocket server
void Close();       // any task
bool IsOpen();
bool HandleBoot();  // BOOT click: true when BonTivi used it (closes the page)
void RegisterMcpTools();

}  // namespace BonTivi

#endif  // _BONTIVI_H_
