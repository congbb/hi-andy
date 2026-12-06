#pragma once

#include <string>
#include <vector>

// Wake words the user can pick on the Wi-Fi config page.
// A choice is listed only when its ESP-SR WakeNet model was selected at build
// time (CONFIG_SR_WN_*), so it is always packed into srmodels.bin.
struct WakeWordChoice {
    const char* model;  // ESP-SR model directory name, also the NVS value
    const char* label;  // text shown to the user
};

// NVS: namespace "wifi", key "wake_word" holds the selected model name.
inline constexpr const char* kWakeWordNvsNamespace = "wifi";
inline constexpr const char* kWakeWordNvsKey = "wake_word";
inline constexpr const char* kDefaultWakeWordModel = "wn9_hiandy_tts2";

inline std::vector<WakeWordChoice> GetWakeWordChoices() {
    std::vector<WakeWordChoice> choices;
#ifdef CONFIG_SR_WN_WN9_HIANDY_TTS2
    choices.push_back({"wn9_hiandy_tts2", "Hi Andy"});
#endif
#ifdef CONFIG_SR_WN_WN9_HILILI_TTS
    choices.push_back({"wn9_hilili_tts", "Hi Lily"});
#endif
#ifdef CONFIG_SR_WN_WN9_HIJASON_TTS2
    choices.push_back({"wn9_hijason_tts2", "Hi Jason"});
#endif
#ifdef CONFIG_SR_WN_WN9_SOPHIA_TTS
    choices.push_back({"wn9_sophia_tts", "Sophia"});
#endif
#ifdef CONFIG_SR_WN_WN9_HIJOY_TTS
    choices.push_back({"wn9_hijoy_tts", "Hi Joy"});
#endif
#ifdef CONFIG_SR_WN_WN9_HEYIVY_TTS2
    choices.push_back({"wn9_heyivy_tts2", "Hey Ivy"});
#endif
#ifdef CONFIG_SR_WN_WN9_HIJOLLY_TTS2
    choices.push_back({"wn9_hijolly_tts2", "Hi Jolly"});
#endif
#ifdef CONFIG_SR_WN_WN9_HEYWANDA_TTS
    choices.push_back({"wn9_heywanda_tts", "Hey Wanda"});
#endif
    return choices;
}
