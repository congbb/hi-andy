#ifndef _IMPROV_SERIAL_H_
#define _IMPROV_SERIAL_H_

// Improv Wi-Fi over serial (https://www.improv-wifi.com/serial/) on the USB Serial/JTAG port.
// Lets the firmware web flasher scan Wi-Fi networks and send SSID + password to the board,
// so the user does not need to join the "Xiaozhi-xxxx" hotspot from a phone.
class ImprovSerial {
public:
    // Installs the USB Serial/JTAG driver and starts the listener task. Safe to call once at boot.
    static void Start();
};

#endif  // _IMPROV_SERIAL_H_
