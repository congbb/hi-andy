#ifndef _BT_SPEAKER_H_
#define _BT_SPEAKER_H_

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Bluetooth speaker through a bridge board (a classic ESP32 on the UART header, see bt-bridge/ at the repo root).
// The ESP32-S3 has no classic Bluetooth, so the bridge does A2DP; this side sends it the PCM that goes to the
// speaker and asks it to look for / connect / drop speakers. Everything here is optional: without a bridge plugged
// in nothing changes, and the voice tools only appear once a bridge has been seen on this board.
namespace BtSpeaker {

enum class Conn { kAbsent, kIdle, kConnecting, kConnected, kPlaying };

struct Found {
    std::array<uint8_t, 6> bda{};
    int rssi = -100;
    std::string name;
};

struct Snapshot {
    Conn conn = Conn::kAbsent;
    bool scanning = false;
    bool has_peer = false;              // a speaker is remembered (reconnects on its own)
    std::array<uint8_t, 6> peer{};
    std::string peer_name;
    std::vector<Found> found;           // last search, strongest first
    uint32_t version = 0;               // changes whenever anything above changes
};

// on_output(true) when sound should go to the Bluetooth speaker (mute the board's own speaker), false when back.
// Called from the link task.
void Start(std::function<void(bool)> on_output);
// From the audio output task, every block of PCM headed to the speaker. Cheap when no speaker is connected.
void FeedPcm(const std::vector<int16_t>& pcm);

Snapshot Get();
void Scan(int seconds = 10);
void Connect(const Found& speaker);
void Disconnect(bool forget);
std::string Label(const std::string& name, const std::array<uint8_t, 6>& bda);  // name, or the address

}  // namespace BtSpeaker

#endif  // _BT_SPEAKER_H_
