#ifndef _PRINTER_VIEW_H_
#define _PRINTER_VIEW_H_

// The 3D printer page: progress, time left, layer, temperatures and pause / resume / cancel buttons, plus a
// page to find the printer on the network or type its address. Opened by voice, from the server page or by
// touching the print line on the home screen. Steps aside while the assistant is talking.
namespace PrinterView {

void Init(bool has_touch);   // with the LVGL lock held, after the display exists
void Open();                 // any task
void Close();                // any task
bool HandleBoot();           // BOOT click on a board without touch closes the page; true when used

}  // namespace PrinterView

#endif  // _PRINTER_VIEW_H_
