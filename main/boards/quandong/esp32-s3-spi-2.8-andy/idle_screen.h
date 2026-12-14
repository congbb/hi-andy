#ifndef _IDLE_SCREEN_H_
#define _IDLE_SCREEN_H_

#include <functional>
#include <string>

class Display;

// The home screen of the Quandong board, shown while the assistant is idle: a desk calendar with the
// date, lunar date and clock, the weather where the board is, rain and air quality, the days left to the
// next holiday, and a small "now playing" strip while music, radio or a podcast plays. It sits on top of
// the normal assistant screen and steps aside the moment a conversation starts. It is light by day and
// dark with a dimmer backlight in the evening. Every function may be called from any task.
namespace IdleScreen {

void Init(Display* display);                              // once, after the display exists
bool Visible();                                           // the home screen is on screen right now
void Toast(const std::string& text, int duration_ms);     // short message (only drawn while visible)
void ShowAlert(const std::string& title, const std::string& sub);   // alarm / timer ringing
void HideAlert();
void SetNowPlaying(const std::string& title, const std::string& kind);   // kind: music, radio, podcast
void ClearNowPlaying();

// Server page: press and hold the home screen to choose between the xiaozhi.me server and the owner's
// own server (the OTA address saved in NVS key wifi/ota_url), then the board restarts.
// BOOT click while the page is open steps through the 4 touch directions (for a first-time setup).
bool HandleBoot();                                        // true when the page used the BOOT click
bool HandleBootLong();                                    // BOOT held: opens the server page / confirms (no-touch boards)
void SetHasTouch(bool has_touch);                         // false on the ES3N28P (no touch panel)
void SetTouchModeHandler(std::function<void(int)> fn, int initial_mode);

// Sleep mode (web config > advanced: "Screen dim after" / "Power off after"). The board has no power
// switch, so "power off" turns the screen off; the mic stays on so the wake word still works.
void SetPowerSave(int level);                             // 0 normal, 1 dimmed, 2 screen off
int PowerSave();
void SetWakeHandler(std::function<void()> fn);            // called when an alarm starts ringing

}  // namespace IdleScreen

#endif  // _IDLE_SCREEN_H_
