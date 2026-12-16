#ifndef PRINTER_ADDRESS_H_
#define PRINTER_ADDRESS_H_

#include <cstdio>
#include <string>

// Address of a Klipper printer (Moonraker) on the local network, kept in NVS printer/host.
// Only IPv4 addresses of private networks are accepted: the device never talks to a printer over
// the internet.
namespace PrinterAddress {

constexpr char kNamespace[] = "printer";
constexpr char kKey[] = "host";
constexpr int kDefaultPort = 7125;

// "192.168.1.15", "http://192.168.1.15:7125/" -> "192.168.1.15" / "192.168.1.15:8000".
// Returns false when the text is not a private IPv4 address. An empty text is valid (no printer).
inline bool Normalize(const std::string& text, std::string* out) {
    size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        out->clear();
        return true;
    }
    size_t end = text.find_last_not_of(" \t\r\n/");
    if (end == std::string::npos || end < begin) return false;
    std::string s = text.substr(begin, end - begin + 1);
    if (s.rfind("http://", 0) == 0) s = s.substr(7);

    long part[5] = {0, 0, 0, 0, kDefaultPort};
    int index = 0;
    int digits = 0;
    part[0] = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        const char c = i < s.size() ? s[i] : '\0';
        if (c >= '0' && c <= '9') {
            if (digits == 0) part[index] = 0;
            if (++digits > 5) return false;
            part[index] = part[index] * 10 + (c - '0');
        } else {
            if (digits == 0) return false;
            if (c == '.' && index < 3) {
                ++index;
            } else if (c == ':' && index == 3) {
                ++index;
            } else if (c != '\0') {
                return false;
            }
            digits = 0;
        }
    }
    if (index < 3) return false;
    for (int i = 0; i < 4; ++i) {
        if (part[i] > 255) return false;
    }
    if (part[4] < 1 || part[4] > 65535) return false;
    const bool is_private = part[0] == 10 || (part[0] == 172 && part[1] >= 16 && part[1] <= 31) ||
                            (part[0] == 192 && part[1] == 168);
    if (!is_private) return false;
    char buf[40];
    if (part[4] == kDefaultPort) {
        snprintf(buf, sizeof(buf), "%ld.%ld.%ld.%ld", part[0], part[1], part[2], part[3]);
    } else {
        snprintf(buf, sizeof(buf), "%ld.%ld.%ld.%ld:%ld", part[0], part[1], part[2], part[3], part[4]);
    }
    *out = buf;
    return true;
}

inline std::string BaseUrl(const std::string& host) {
    if (host.empty()) return "";
    return "http://" + host + (host.find(':') == std::string::npos ? ":7125" : "");
}

}  // namespace PrinterAddress

#endif  // PRINTER_ADDRESS_H_
