#ifndef _BT_SPEAKER_VIEW_H_
#define _BT_SPEAKER_VIEW_H_

#include <functional>

// "Loa Bluetooth" page: the speaker in use, the speakers found (touch one to connect), and buttons to search,
// disconnect / forget, close. Without touch it only shows the state; the voice tools do the rest. Closes by the
// close button, BOOT, or after a minute without changes.
namespace BtSpeakerView {

void Init(bool has_touch, std::function<void()> wake);  // once, LVGL lock held, after the display exists
void Open();                                             // any task
bool HandleBoot();                                       // BOOT click: true when it closed the page

}  // namespace BtSpeakerView

#endif  // _BT_SPEAKER_VIEW_H_
