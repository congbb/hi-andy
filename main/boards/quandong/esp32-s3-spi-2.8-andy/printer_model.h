#ifndef _PRINTER_MODEL_H_
#define _PRINTER_MODEL_H_

#include <ctime>
#include <string>
#include <vector>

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
    std::string path;       // as Moonraker names it
    bool exists = false;    // the file is still on the printer
};

// From the printer's own configuration, 0 = not read yet.
struct PrinterLimits {
    int nozzle = 0;
    int bed = 0;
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
    int fan = -1, speed = 100, flow = 100;   // percent
    std::string homed;                       // axes with a known position, "xyz"
    double pos[3] = {0, 0, 0}, low[3] = {0, 0, 0}, high[3] = {0, 0, 0};
    PrinterLimits limits;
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
// /server/files/metadata -> URL path of the slicer's picture of the part, below the gcodes root and already
// encoded ("Box/.thumbs/Lid-300x300.png"). Picks the smallest one at least 140 pixels wide. "" = none.
std::string ParseThumbnail(const std::string& json, const std::string& file_path);
bool ParseLastJob(const std::string& json, LastJob* job);   // /server/history/list, false = not a valid reply
bool IsMoonraker(const std::string& json);         // /server/info reply
std::string ParseHostname(const std::string& json);   // /printer/info -> "biqu01", "" = unknown

PrinterAccess ParseAccess(const std::string& json);   // relay /device/status, kUnknown = not a valid reply

PrinterLimits ParseLimits(const std::string& json);       // /printer/objects/query?configfile=settings
std::string ParseFiles(const std::string& json);          // /server/files/list -> paths, newest first, one per line
std::vector<std::string> FindFiles(const std::string& files, const std::string& spoken, size_t max);
std::string ParseError(const std::string& json);          // Klipper's reason, in Vietnamese when known
std::string Fold(const std::string& text);                // "Hộp Bút_2" -> "hopbut2", to compare spoken names

// One setting or movement as G-code. what: nozzle, bed, fan, speed, flow, move_x, move_y, move_z, extrude.
// Returns "" when script and doing are filled in, or why the printer must not do it.
std::string BuildSet(const PrinterData& d, const std::string& what, int value, std::string* script, std::string* doing);

std::string FileName(const std::string& path);
std::string Duration(int seconds);                 // "1 giờ 10 phút"
std::string Sentence(const PrinterData& d, time_t now);   // one spoken answer about the printer
std::string LastResult(const LastJob& job);               // "đã in xong", "bị hủy"...
std::string LastWhen(const LastJob& job, time_t now);     // "lúc 14:05 hôm nay", "" = unknown
std::string UrlEncode(const std::string& in);

}  // namespace PrinterModel

#endif  // _PRINTER_MODEL_H_
