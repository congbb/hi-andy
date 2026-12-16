#ifndef _PRINTER_MODEL_H_
#define _PRINTER_MODEL_H_

#include <ctime>
#include <string>

// What the Quandong board knows about the Klipper printer. No ESP-IDF here, so it can be tested on a PC.
enum class PrinterConn {
    kNone,         // no address saved
    kConnecting,   // address saved, nothing heard yet
    kOnline,
    kOffline,      // no answer
    kDenied,       // Moonraker does not trust this device
    kNotReady,     // Moonraker answers but Klipper is stopped or in error
};

// The printer page is a VIP feature: the owner activates the board (same switch as music, on the admin page).
enum class PrinterAccess { kUnknown, kAllowed, kDenied };

enum class PrintState { kStandby, kPrinting, kPaused, kComplete, kCancelled, kError };

// The newest job in Moonraker's history. Klipper itself forgets the last print when the printer restarts.
struct LastJob {
    enum class Result { kNone, kRunning, kDone, kCancelled, kFailed, kInterrupted };
    Result result = Result::kNone;
    std::string file;       // for people
    int total_s = 0;
    long long ended = 0;    // Unix time, 0 = unknown
};

struct PrinterData {
    PrinterAccess access = PrinterAccess::kUnknown;
    PrinterConn conn = PrinterConn::kNone;
    PrintState state = PrintState::kStandby;
    std::string host;
    std::string path;       // as Moonraker names it, "Box/Lid_L0.gcode"
    std::string file;       // for people: "Lid L0"
    std::string message;    // error text from Klipper
    int percent = 0;
    int done_s = 0;         // printing time so far
    int total_s = 0;        // whole job, pauses included
    int left_s = -1;        // -1 = unknown
    int layer = -1, layers = -1;
    int nozzle = -1, nozzle_target = 0;   // -1 = no reading
    int bed = -1, bed_target = 0;
    LastJob last;
    bool Active() const {
        return access == PrinterAccess::kAllowed && conn == PrinterConn::kOnline && (state == PrintState::kPrinting || state == PrintState::kPaused);
    }
};

namespace PrinterModel {

// Reads the reply of /printer/objects/query into d. estimated_s is the slicer's estimate, 0 if unknown.
// Returns false when the text is not a Moonraker status reply (d is left alone).
bool ParseStatus(const std::string& json, int estimated_s, PrinterData* d);
int ParseEstimated(const std::string& json);       // /server/files/metadata -> seconds, 0 = unknown
bool ParseLastJob(const std::string& json, LastJob* job);   // /server/history/list, false = not a valid reply
bool IsMoonraker(const std::string& json);         // /server/info reply
std::string ParseHostname(const std::string& json);   // /printer/info -> "biqu01", "" = unknown

PrinterAccess ParseAccess(const std::string& json);   // relay /device/status, kUnknown = not a valid reply

std::string FileName(const std::string& path);
std::string Duration(int seconds);                 // "1 giờ 10 phút"
std::string Sentence(const PrinterData& d, time_t now);   // one spoken answer about the printer
std::string LastResult(const LastJob& job);               // "đã in xong", "bị hủy"...
std::string LastWhen(const LastJob& job, time_t now);     // "lúc 14:05 hôm nay", "" = unknown
std::string UrlEncode(const std::string& in);

}  // namespace PrinterModel

#endif  // _PRINTER_MODEL_H_
