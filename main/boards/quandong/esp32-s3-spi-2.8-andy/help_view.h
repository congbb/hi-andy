#ifndef _HELP_VIEW_H_
#define _HELP_VIEW_H_

#include <functional>

// "Hướng dẫn sử dụng": when the user asks how to do something, the assistant shows a page of the guide
// (wiki.bonion.cloud/<topic>) as a QR code and a short link, to open on a phone. Closes by touch, BOOT,
// or after a minute.
namespace HelpView {

// Once, with the LVGL lock held, after the display exists. wake keeps the screen lit while it shows.
void Init(bool has_touch, std::function<void()> wake);
void Show(const char* topic);   // any task; unknown topics show the guide's home page
bool HandleBoot();              // BOOT click: true when it closed the page
void RegisterMcpTools();

}  // namespace HelpView

#endif  // _HELP_VIEW_H_
