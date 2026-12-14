#pragma once

// Animated robot face drawn with LVGL primitives (circles and thick lines), shown instead of the
// stock emoji while the assistant is connecting, listening or speaking. Round eyes with a coloured
// ring, eyebrows, a small mouth that moves while the device is speaking, and one pose per emotion
// the server sends (neutral, happy, laughing, loving, winking, confident, surprised, thinking,
// confused, embarrassed, silly, sleepy, sad, crying, angry; other names map to the closest pose).
//
// All functions must be called with the display lock held (LVGL thread or DisplayLockGuard).

#include <lvgl.h>

namespace FaceView {

void Create(lv_obj_t* screen);       // once, after LcdDisplay::SetupUI()
bool Knows(const char* emotion);     // true if the name has a pose (aliases included)
void SetEmotion(const char* emotion);
void SetVisible(bool visible);
void SetDark(bool dark);            // dark theme: black background; light theme: white background

}  // namespace FaceView
