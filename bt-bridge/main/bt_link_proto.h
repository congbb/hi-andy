// Wire protocol between BonBox (ESP32-S3, Quandong board) and the Bluetooth speaker bridge (classic ESP32).
// The same file is copied into main/boards/quandong/esp32-s3-spi-2.8-andy/: keep both copies identical.
//
// UART 8N1 at BTL_BAUD. Every frame:
//   0xA5 0x5A  type(1)  len(2, little endian)  payload(len)  check(1)
// check = XOR of type, both len bytes and every payload byte. A frame with a bad check is dropped and the reader
// looks for the next 0xA5 0x5A, so boot messages or noise on the line are harmless.
#ifndef BT_LINK_PROTO_H
#define BT_LINK_PROTO_H

#define BTL_SYNC0 0xA5
#define BTL_SYNC1 0x5A
#define BTL_BAUD 1000000
#define BTL_MAX_PAYLOAD 2048
#define BTL_VERSION 1

// BonBox -> bridge
#define BTL_PCM 0x01         // u16 sample rate (Hz), then mono int16 samples (little endian)
#define BTL_SCAN 0x02        // u8 seconds (1..30): look for speakers
#define BTL_CONNECT 0x03     // bda[6], then the name (UTF-8, no terminator, may be empty)
#define BTL_DISCONNECT 0x04  // drop the speaker but keep it remembered
#define BTL_FORGET 0x05      // drop the speaker, forget it (no reconnect after a restart)
#define BTL_HELLO 0x06       // ask for a status frame

// bridge -> BonBox
#define BTL_STATUS 0x81     // u8 version, u8 conn, u8 scanning, u8 has_peer, bda[6], peer name (rest)
#define BTL_FOUND 0x82      // bda[6], i8 rssi, name (rest; empty when the speaker did not tell)
#define BTL_SCAN_DONE 0x83  // no payload

// conn in BTL_STATUS
#define BTL_CONN_IDLE 0
#define BTL_CONN_CONNECTING 1
#define BTL_CONN_CONNECTED 2  // linked, audio stream not started yet
#define BTL_CONN_PLAYING 3    // audio stream running: BonBox sends PCM

#endif
