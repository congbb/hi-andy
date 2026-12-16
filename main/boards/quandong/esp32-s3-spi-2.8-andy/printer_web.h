#ifndef _PRINTER_WEB_H_
#define _PRINTER_WEB_H_

#include <string>

// A tiny web page on the local network to choose the printer from a phone, for boards without a touch
// panel. It runs only while the printer page shows its QR code. The random code in the address keeps other
// people on the network out.
namespace PrinterWeb {

bool Start(const std::string& code);   // from the printer task
void Stop();                           // from the printer task

}  // namespace PrinterWeb

#endif  // _PRINTER_WEB_H_
