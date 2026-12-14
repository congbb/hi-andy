#ifndef _MEDIA_PLAYER_H_
#define _MEDIA_PLAYER_H_

#include <atomic>
#include <cstdint>
#include <string>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Default address of the Hi Andy media relay (see media-relay/README.md). It turns music from
// the music server (bonion3d.com:5005), Vietnamese radio stations and podcasts into one Ogg/Opus
// stream that this player forwards to the normal audio pipeline (so the on-board speaker AND the
// phone/Bluetooth-speaker bridge both play it). Override at runtime with NVS key andy/relay_url.
#ifndef ANDY_MEDIA_RELAY_URL
#define ANDY_MEDIA_RELAY_URL "https://relay.bonion.cloud"
#endif

class MediaPlayer {
public:
    static MediaPlayer& GetInstance();

    // Registers the MCP tools: self.music.play_song, self.music.play_playlist, self.music.next,
    // self.radio.play, self.radio.list,
    // self.podcast.play, self.podcast.list, self.media.stop.
    static void RegisterMcpTools();

    // Starts playing an Ogg/Opus stream. Any current playback is stopped first.
    bool Play(const std::string& url, const std::string& kind, const std::string& title = "");
    void Stop();
    bool IsActive() const { return active_.load(); }

    static std::string RelayBase();

private:
    MediaPlayer() = default;

    static void WorkerEntry(void* arg);
    void Worker();
    bool Cancelled(uint32_t gen) const { return gen != generation_.load() || !active_.load(); }

    std::atomic<uint32_t> generation_{0};
    std::atomic<bool> active_{false};
    std::atomic<bool> worker_running_{false};
    std::string url_;
    std::string kind_;
    std::string title_;
};

#endif  // _MEDIA_PLAYER_H_
