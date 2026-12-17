#ifndef _PRINTER_VIEW_H_
#define _PRINTER_VIEW_H_

// The 3D printer page: progress, time left, layer, temperatures and pause / resume / cancel buttons, plus a
// page to find the printer on the network or type its address. Opened by voice, from the server page or by
// touching the print line on the home screen. Steps aside while the assistant is talking.
namespace PrinterView {

void Init(bool has_touch);   // with the LVGL lock held, after the display exists
void Open();                 // any task
void OpenStatus();           // any task: the progress page, also when the control page is open
void OpenControl();          // any task: the control page, or the status page while there is no printer
void OpenFind();             // any task: look for printers on the Wi-Fi (the QR code page on boards without touch)
void Close();                // any task
// Boards without touch: BOOT click closes the page, BOOT held opens the control page, or the QR code to choose
// a printer with a phone when there is none. Both return true when the page used the button.
bool HandleBoot();
bool HandleBootLong();

// Every press and release of BOOT. On the control pages of boards without touch a click moves to the next key
// and holding for about a second, then letting go, presses it. lit: the screen was not dark.
void HandlePress(bool down, bool lit);

// BOOT held while a print runs, on every screen and every board: holding it 2 s longer stops the printer at
// once, letting go does nothing (or leaves the control page open). Returns true when a print is running.
bool HandleEmergency();

}  // namespace PrinterView

#endif  // _PRINTER_VIEW_H_
