#include "media_player.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <esp_log.h>
#include <esp_mac.h>

#include "application.h"
#include "board.h"
#include "display/display.h"
#include "http.h"
#include "mcp_server.h"
#include "idle_screen.h"
#include "ogg_demuxer.h"
#include "settings.h"

#define TAG "MediaPlayer"

namespace {
constexpr int kHttpTimeoutMs = 10000;
// A playlist needs a search and the first song before the relay answers: allow longer.
constexpr int kPlaylistTimeoutMs = 30000;
constexpr size_t kReadBufferSize = 2048;
constexpr uint32_t kWorkerStackSize = 10240;
constexpr UBaseType_t kWorkerPriority = 2;

std::string UrlEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

// The chip's Wi-Fi MAC address, e.g. "7c:0c:5f:52:14:70". It identifies this board to the relay,
// which only serves boards the owner has activated.
std::string DeviceId() {
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char buf[18];
    snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
             mac[5]);
    return buf;
}

// Short on-screen message. The home screen has a font with every Vietnamese letter, the stock
// notification does not, so the home screen gets the accented text and the stock one plain ASCII.
void Notify(const char* ascii, const char* vietnamese = nullptr) {
    if (IdleScreen::Visible()) {
        IdleScreen::Toast(vietnamese ? vietnamese : ascii, 4000);
        return;
    }
    auto* display = Board::GetInstance().GetDisplay();
    if (display) display->ShowNotification(ascii, 4000);
}

// Reads a small JSON document from the relay (used for the list tools).
bool FetchText(const std::string& url, std::string& out) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!http) return false;
    http->SetTimeout(10000);
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("X-Device-Id", DeviceId());
    if (!http->Open("GET", url)) return false;
    auto status = http->GetStatusCode();
    bool ok = status && *status == 200;
    if (status && *status == 403) out = "not_activated";
    if (ok) {
        std::array<char, 512> buf;
        while (out.size() < 6000) {
            auto n = http->Read(buf.data(), buf.size());
            if (!n || *n == 0) break;
            out.append(buf.data(), *n);
        }
    }
    http->Close();
    return ok;
}

std::string NotReachableMessage(const std::string& body) {
    if (body == "not_activated") {
        return "This device is not activated yet. Tell the user to ask the owner to activate device id " +
               DeviceId();
    }
    return "Media server is not reachable";
}
}  // namespace

MediaPlayer& MediaPlayer::GetInstance() {
    static MediaPlayer instance;
    return instance;
}

std::string MediaPlayer::RelayBase() {
    Settings settings("andy", false);
    std::string base = settings.GetString("relay_url", ANDY_MEDIA_RELAY_URL);
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

bool MediaPlayer::Play(const std::string& url, const std::string& kind, const std::string& title) {
    Stop();
    // Wait (briefly) for the previous worker to notice it was cancelled.
    for (int i = 0; i < 50 && worker_running_.load(); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (worker_running_.load()) {
        ESP_LOGW(TAG, "Previous playback is still shutting down");
        return false;
    }
    url_ = url;
    kind_ = kind;
    title_ = title;
    generation_++;
    active_ = true;
    worker_running_ = true;
    if (xTaskCreate(WorkerEntry, "media_play", kWorkerStackSize, this, kWorkerPriority, nullptr) !=
        pdPASS) {
        active_ = false;
        worker_running_ = false;
        return false;
    }
    return true;
}

void MediaPlayer::Stop() {
    if (!active_.exchange(false)) {
        return;
    }
    generation_++;
    // Drop what is already queued so the sound stops right away.
    Application::GetInstance().GetAudioService().ResetDecoder();
}

void MediaPlayer::WorkerEntry(void* arg) {
    auto* self = static_cast<MediaPlayer*>(arg);
    self->Worker();
    self->worker_running_ = false;
    vTaskDelete(nullptr);
}

void MediaPlayer::Worker() {
    const uint32_t gen = generation_.load();
    auto& app = Application::GetInstance();
    auto& audio = app.GetAudioService();

    // 1. Let the assistant finish its spoken reply, then close the chat session so the device is
    //    Idle again (wake-word detection only runs while Idle, and "Hi Andy" is how you stop us).
    bool saw_speaking = false, toggled = false;
    int waited = 0;
    while (!Cancelled(gen) && waited < 250) {  // up to ~50 s
        auto state = app.GetDeviceState();
        if (state == kDeviceStateIdle) break;
        if (state == kDeviceStateSpeaking) {
            saw_speaking = true;
        } else if (state == kDeviceStateListening && !toggled &&
                   (saw_speaking || waited >= 40)) {
            toggled = true;
            app.ToggleChatState();
        }
        vTaskDelay(pdMS_TO_TICKS(200));
        waited++;
    }
    if (Cancelled(gen)) {
        return;
    }
    if (app.GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGW(TAG, "Device is busy, not starting playback");
        Notify("Thiet bi dang ban", "Thiết bị đang bận");
        active_ = false;
        return;
    }

    // 2. Open the stream.
    Notify(kind_ == "radio" ? "Dang mo radio..." : kind_ == "podcast" ? "Dang mo podcast..." : "Dang tim nhac...",
           kind_ == "radio" ? "Đang mở radio..." : kind_ == "podcast" ? "Đang mở podcast..." : "Đang tìm nhạc...");
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!http) {
        active_ = false;
        return;
    }
    http->SetTimeout(url_.find("/music/playlist") != std::string::npos ? kPlaylistTimeoutMs
                                                                        : kHttpTimeoutMs);
    http->SetHeader("Accept", "audio/ogg");
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("X-Device-Id", DeviceId());
    bool ok = false;
    bool played_any = false;
    if (auto opened = http->Open("GET", url_); opened) {
        auto status = http->GetStatusCode();
        if (status && *status == 200 && !Cancelled(gen)) {
            ok = true;
        } else if (status && *status == 403) {
            // Not activated yet: show the board's id so the owner can activate it.
            std::string msg = "Chua kich hoat. Ma: " + DeviceId();
            std::string msg_vi = "Chưa kích hoạt. Mã: " + DeviceId();
            Notify(msg.c_str(), msg_vi.c_str());
            ESP_LOGW(TAG, "Relay refused this device (%s): not activated", DeviceId().c_str());
        } else if (status && *status == 404) {
            Notify("Khong tim thay", "Không tìm thấy");
        } else {
            Notify("Khong mo duoc luong", "Không mở được luồng");
            ESP_LOGE(TAG, "Relay answered status %d", status ? *status : -1);
        }
    } else {
        Notify("Khong ket noi duoc may chu", "Không kết nối được máy chủ");
        ESP_LOGE(TAG, "Open failed: %s", opened.error().ToString().c_str());
    }

    // 3. Demux Ogg/Opus and feed the audio pipeline (blocks while the queue is full = pacing).
    if (ok) {
        IdleScreen::SetNowPlaying(title_, kind_);
        bool stop_now = false;
        auto demuxer_ptr = std::make_unique<OggDemuxer>();
        OggDemuxer& demuxer = *demuxer_ptr;
        demuxer.OnPacket([&](const uint8_t* data, int sample_rate, int frame_duration_ms,
                             size_t size) {
            if (stop_now) return;
            // Someone woke the device / started a chat: stop and let them talk.
            if (Cancelled(gen) || app.GetDeviceState() != kDeviceStateIdle) {
                stop_now = true;
                return;
            }
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = frame_duration_ms;
            packet->payload.assign(data, data + size);
            if (!audio.PushPacketToDecodeQueue(std::move(packet), true)) {
                stop_now = true;
                return;
            }
            played_any = true;
        });

        std::vector<char> buffer(kReadBufferSize);
        while (!stop_now && !Cancelled(gen)) {
            auto n = http->Read(buffer.data(), buffer.size());
            if (!n) {
                ESP_LOGE(TAG, "Read failed: %s", n.error().ToString().c_str());
                break;
            }
            if (*n == 0) {
                demuxer.Finish();
                break;
            }
            demuxer.Process(reinterpret_cast<const uint8_t*>(buffer.data()), *n);
            if (demuxer.HasError()) {
                ESP_LOGE(TAG, "Unsupported or corrupt Ogg stream");
                break;
            }
        }
        if (stop_now && !Cancelled(gen)) {
            // Interrupted by a conversation: flush what is queued.
            audio.ResetDecoder();
        }
    }
    http->Close();
    http.reset();
    IdleScreen::ClearNowPlaying();

    if (generation_.load() == gen) {
        active_ = false;
    }
    ESP_LOGI(TAG, "Playback ended (played=%d)", played_any);
}

void MediaPlayer::RegisterMcpTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.music.play_song",
        "Play a song through the device speaker (and the paired phone). Use when the user asks to "
        "play, open or listen to a song / music, e.g. 'mo bai Nang Am Xa Dan'. "
        "Pass the song title in song_name and the singer (if said) in artist_name. "
        "For several songs of a singer or a genre use self.music.play_playlist instead. "
        "Playback starts after your spoken reply; say only a short confirmation.",
        PropertyList({Property("song_name", kPropertyTypeString),
                      Property("artist_name", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& properties) -> ToolResult {
            auto song = properties["song_name"].value<std::string>();
            auto artist = properties["artist_name"].value<std::string>();
            std::string url = RelayBase() + "/music/stream?song=" + UrlEncode(song);
            if (!artist.empty()) url += "&artist=" + UrlEncode(artist);
            if (!GetInstance().Play(url, "music", artist.empty() ? song : song + " - " + artist)) {
                return std::unexpected(std::string("Player is busy, try again in a moment"));
            }
            return std::string("Starting song: ") + song;
        });

    mcp.AddTool(
        "self.music.play_playlist",
        "Play MANY songs in a row (a playlist) through the device speaker. Use instead of "
        "self.music.play_song when the user wants several songs of a singer, a genre, a mood or a "
        "theme, e.g. 'mo cac bai hat cua Son Tung', 'mo nhac hoa tau', 'nghe nhac thieu nhi', "
        "'mo playlist nhac chill', 'nhac bolero'. query is the singer, genre or theme in Vietnamese "
        "with accents, e.g. 'Son Tung M-TP', 'nhac hoa tau', 'nhac thieu nhi'. "
        "Playback starts after your spoken reply; say only a short confirmation.",
        PropertyList({Property("query", kPropertyTypeString)}),
        [](const PropertyList& properties) -> ToolResult {
            auto query = properties["query"].value<std::string>();
            std::string url = RelayBase() + "/music/playlist?q=" + UrlEncode(query);
            if (!GetInstance().Play(url, "music", "Danh sách: " + query)) {
                return std::unexpected(std::string("Player is busy, try again in a moment"));
            }
            return std::string("Starting playlist: ") + query;
        });

    mcp.AddTool(
        "self.music.next",
        "Skip to the next song of the playlist that was playing, or continue that playlist after it "
        "was interrupted. Use when the user says 'bai tiep', 'qua bai', 'bai khac', 'next' or "
        "'mo tiep danh sach'. Only works after self.music.play_playlist.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            std::string url = RelayBase() + "/music/playlist?next=1";
            if (!GetInstance().Play(url, "music", "Bài tiếp theo")) {
                return std::unexpected(std::string("Player is busy, try again in a moment"));
            }
            return std::string("Playing the next song of the playlist");
        });

    mcp.AddTool(
        "self.radio.play",
        "Play a live Vietnamese radio station. Use when the user asks to listen to the radio. "
        "station is the station name as the user said it, e.g. 'VOV1', 'VOV Giao thong Ha Noi', "
        "'VOH 99.9', 'FM Ha Noi 90'. Call self.radio.list first if unsure which stations work. "
        "Playback starts after your spoken reply; say only a short confirmation.",
        PropertyList({Property("station", kPropertyTypeString)}),
        [](const PropertyList& properties) -> ToolResult {
            auto station = properties["station"].value<std::string>();
            std::string url = RelayBase() + "/radio/stream?q=" + UrlEncode(station);
            if (!GetInstance().Play(url, "radio", station)) {
                return std::unexpected(std::string("Player is busy, try again in a moment"));
            }
            return std::string("Starting radio: ") + station;
        });

    mcp.AddTool(
        "self.radio.list",
        "List the Vietnamese radio stations that are working right now (JSON with names).",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            std::string body;
            if (!FetchText(RelayBase() + "/radio/list", body)) {
                return std::unexpected(NotReachableMessage(body));
            }
            return body;
        });

    mcp.AddTool(
        "self.podcast.play",
        "Play the latest episode of a Vietnamese podcast. name is the podcast or topic, e.g. "
        "'VnExpress diem tin', 'Tuoi Tre', 'Hieu TV', 'tham thi'. "
        "Playback starts after your spoken reply; say only a short confirmation.",
        PropertyList({Property("name", kPropertyTypeString)}),
        [](const PropertyList& properties) -> ToolResult {
            auto name = properties["name"].value<std::string>();
            std::string url = RelayBase() + "/podcast/stream?q=" + UrlEncode(name);
            if (!GetInstance().Play(url, "podcast", name)) {
                return std::unexpected(std::string("Player is busy, try again in a moment"));
            }
            return std::string("Starting podcast: ") + name;
        });

    mcp.AddTool(
        "self.podcast.list",
        "List the podcasts that can be played (JSON with names).",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            std::string body;
            if (!FetchText(RelayBase() + "/podcast/list", body)) {
                return std::unexpected(NotReachableMessage(body));
            }
            return body;
        });

    mcp.AddTool(
        "self.media.device_id",
        "Tell the user this device's id (its MAC address). Use when the user asks for the device id, "
        "device code or how to activate the device for music, radio and podcasts. Read it out slowly.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult { return DeviceId(); });

    mcp.AddTool(
        "self.web.search",
        "Search the web for up-to-date or factual information you may not know or may have wrong: "
        "current office holders and heads of state, news, prices, sports results, weather elsewhere, "
        "Vietnamese administrative units after the province and commune mergers, laws, events, "
        "product info. Use it whenever the answer must be accurate for today, instead of guessing. "
        "query is a short search phrase (prefer Vietnamese keywords for Vietnam topics). "
        "recent is optional: 'day', 'week', 'month' or 'year' to prefer fresh results. "
        "The result is JSON with an optional 'answer' and up to 5 'results' (title, snippet, site). "
        "Answer the user in one to three short spoken sentences based on the results and say which "
        "site it came from; if the sources disagree or say nothing relevant, say so honestly.",
        PropertyList({Property("query", kPropertyTypeString),
                      Property("recent", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& properties) -> ToolResult {
            auto query = properties["query"].value<std::string>();
            auto recent = properties["recent"].value<std::string>();
            std::string url = RelayBase() + "/search?q=" + UrlEncode(query);
            if (!recent.empty()) url += "&recent=" + UrlEncode(recent);
            Notify("Dang tra cuu...", "Đang tra cứu...");
            std::string body;
            if (!FetchText(url, body)) {
                if (body == "not_activated") return std::unexpected(NotReachableMessage(body));
                return std::unexpected(std::string("Web search is not available right now. Tell the user you "
                                                   "could not look it up and answer only if you are sure."));
            }
            return body;
        });

    mcp.AddTool(
        "self.media.stop",
        "Stop the music, radio or podcast that is playing. Use when the user says stop, pause or "
        "turn off the music/radio/podcast.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            bool was_active = GetInstance().IsActive();
            GetInstance().Stop();
            return std::string(was_active ? "Stopped" : "Nothing was playing");
        });
}
