#ifndef _IDLE_SCREEN_H_
#define _IDLE_SCREEN_H_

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

}  // namespace IdleScreen

#endif  // _IDLE_SCREEN_H_
