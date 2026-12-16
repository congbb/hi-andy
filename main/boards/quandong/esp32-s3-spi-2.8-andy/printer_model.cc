#include "printer_model.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <cJSON.h>

namespace {

const cJSON* Obj(const cJSON* parent, const char* key) {
    const cJSON* it = cJSON_IsObject(parent) ? cJSON_GetObjectItemCaseSensitive(parent, key) : nullptr;
    return cJSON_IsObject(it) ? it : nullptr;
}

double Num(const cJSON* parent, const char* key, double fallback) {
    const cJSON* it = parent ? cJSON_GetObjectItemCaseSensitive(parent, key) : nullptr;
    return cJSON_IsNumber(it) && std::isfinite(it->valuedouble) ? it->valuedouble : fallback;
}

std::string Str(const cJSON* parent, const char* key) {
    const cJSON* it = parent ? cJSON_GetObjectItemCaseSensitive(parent, key) : nullptr;
    return cJSON_IsString(it) && it->valuestring ? it->valuestring : "";
}

int Int(double v, double lo, double hi) { return static_cast<int>(std::lround(std::clamp(v, lo, hi))); }

// Cuts at a character boundary, so the label never gets half of a UTF-8 letter.
std::string Cut(std::string s, size_t max) {
    if (s.size() <= max) return s;
    while (max > 0 && (static_cast<unsigned char>(s[max]) & 0xC0) == 0x80) --max;
    s.resize(max);
    return s;
}

struct Json {
    explicit Json(const std::string& text) : root(cJSON_ParseWithLength(text.data(), text.size())) {}
    ~Json() { cJSON_Delete(root); }
    Json(const Json&) = delete;
    Json& operator=(const Json&) = delete;
    cJSON* root;
};

}  // namespace

namespace PrinterModel {

std::string FileName(const std::string& path) {
    size_t slash = path.rfind('/');
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) {
        std::string ext = name.substr(dot + 1);
        for (auto& c : ext) {
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
        if (ext == "gcode" || ext == "gco" || ext == "g") name.resize(dot);
    }
    std::replace(name.begin(), name.end(), '_', ' ');
    size_t begin = name.find_first_not_of(' ');
    return begin == std::string::npos ? "" : Cut(name.substr(begin), 80);
}

std::string Duration(int seconds) {
    int minutes = (std::max(0, seconds) + 30) / 60;
    if (minutes < 1) return "dưới 1 phút";
    int h = minutes / 60;
    int m = minutes % 60;
    std::string out;
    if (h) out = std::to_string(h) + " giờ";
    if (m) out += (h ? " " : "") + std::to_string(m) + " phút";
    return out;
}

std::string UrlEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

bool ParseStatus(const std::string& text, int estimated_s, PrinterData* d) {
    Json json(text);
    const cJSON* status = Obj(Obj(json.root, "result"), "status");
    if (!status) return false;
    const cJSON* hook = Obj(status, "webhooks");
    const std::string hook_state = Str(hook, "state");
    if (!hook_state.empty() && hook_state != "ready") {
        d->conn = PrinterConn::kNotReady;
        d->message = Cut(Str(hook, "state_message"), 160);
        return true;
    }
    d->conn = PrinterConn::kOnline;

    const cJSON* stats = Obj(status, "print_stats");
    const std::string state = Str(stats, "state");
    d->state = state == "printing"    ? PrintState::kPrinting
               : state == "paused"    ? PrintState::kPaused
               : state == "complete"  ? PrintState::kComplete
               : state == "cancelled" ? PrintState::kCancelled
               : state == "error"     ? PrintState::kError
                                      : PrintState::kStandby;
    d->path = Str(stats, "filename");
    d->file = FileName(d->path);
    d->message = Cut(Str(stats, "message"), 160);
    const double done = Num(stats, "print_duration", 0);
    d->done_s = Int(done, 0, 1e8);
    d->total_s = Int(Num(stats, "total_duration", 0), 0, 1e8);
    const cJSON* info = Obj(stats, "info");
    d->layer = Int(Num(info, "current_layer", -1), -1, 1e6);
    d->layers = Int(Num(info, "total_layer", -1), -1, 1e6);

    // print_stats has no progress: the slicer's M73 value comes first, then the position in the file.
    double progress = Num(Obj(status, "display_status"), "progress", 0);
    if (progress <= 0) progress = Num(Obj(status, "virtual_sdcard"), "progress", 0);
    d->percent = d->state == PrintState::kComplete ? 100 : static_cast<int>(std::clamp(progress, 0.0, 1.0) * 100.0);
    d->left_s = -1;
    if (d->state == PrintState::kPrinting || d->state == PrintState::kPaused) {
        if (estimated_s > done) {
            d->left_s = Int(estimated_s - done, 0, 1e8);
        } else if (progress > 0.03) {
            d->left_s = Int(done / progress - done, 0, 1e8);
        }
    }

    const cJSON* nozzle = Obj(status, "extruder");
    d->nozzle = Int(Num(nozzle, "temperature", -1), -1, 999);
    d->nozzle_target = Int(Num(nozzle, "target", 0), 0, 999);
    const cJSON* bed = Obj(status, "heater_bed");
    d->bed = Int(Num(bed, "temperature", -1), -1, 999);
    d->bed_target = Int(Num(bed, "target", 0), 0, 999);
    return true;
}

int ParseEstimated(const std::string& text) {
    Json json(text);
    return Int(Num(Obj(json.root, "result"), "estimated_time", 0), 0, 1e8);
}

bool ParseLastJob(const std::string& text, LastJob* job) {
    Json json(text);
    const cJSON* result = Obj(json.root, "result");
    const cJSON* jobs = result ? cJSON_GetObjectItemCaseSensitive(result, "jobs") : nullptr;
    if (!cJSON_IsArray(jobs)) return false;
    *job = LastJob();
    const cJSON* newest = cJSON_GetArrayItem(jobs, 0);
    if (!cJSON_IsObject(newest)) return true;   // nothing printed yet
    const std::string status = Str(newest, "status");
    job->result = status == "completed"     ? LastJob::Result::kDone
                  : status == "cancelled"   ? LastJob::Result::kCancelled
                  : status == "in_progress" ? LastJob::Result::kRunning
                  : status == "error"       ? LastJob::Result::kFailed
                                            : LastJob::Result::kInterrupted;   // klippy_shutdown, interrupted...
    job->file = FileName(Str(newest, "filename"));
    job->total_s = Int(Num(newest, "total_duration", 0), 0, 1e8);
    job->ended = static_cast<long long>(std::clamp(Num(newest, "end_time", 0), 0.0, 1e11));
    return true;
}

std::string LastResult(const LastJob& job) {
    switch (job.result) {
        case LastJob::Result::kDone: return "đã in xong";
        case LastJob::Result::kCancelled: return "đã bị hủy";
        case LastJob::Result::kFailed: return "bị lỗi";
        case LastJob::Result::kInterrupted: return "bị ngắt giữa chừng";
        default: return "";
    }
}

std::string LastWhen(const LastJob& job, time_t now) {
    // Either clock may be wrong right after power-on: then say nothing.
    if (job.ended < 1600000000 || now < 1600000000 || job.ended > now + 60) return "";
    const time_t ended = static_cast<time_t>(job.ended);
    struct tm a, b;
    localtime_r(&ended, &a);
    localtime_r(&now, &b);
    struct tm noon_a = a, noon_b = b;
    noon_a.tm_hour = noon_b.tm_hour = 12;
    noon_a.tm_min = noon_b.tm_min = noon_a.tm_sec = noon_b.tm_sec = 0;
    const long days = std::lround(difftime(mktime(&noon_b), mktime(&noon_a)) / 86400.0);
    char buf[48];
    if (days == 0) {
        snprintf(buf, sizeof(buf), "lúc %02d:%02d hôm nay", a.tm_hour, a.tm_min);
    } else if (days == 1) {
        snprintf(buf, sizeof(buf), "lúc %02d:%02d hôm qua", a.tm_hour, a.tm_min);
    } else {
        snprintf(buf, sizeof(buf), "lúc %02d:%02d ngày %d/%d", a.tm_hour, a.tm_min, a.tm_mday, a.tm_mon + 1);
    }
    return buf;
}

bool IsMoonraker(const std::string& text) {
    Json json(text);
    return !Str(Obj(json.root, "result"), "moonraker_version").empty();
}

std::string ParseHostname(const std::string& text) {
    Json json(text);
    return Cut(Str(Obj(json.root, "result"), "hostname"), 24);
}

PrinterAccess ParseAccess(const std::string& text) {
    Json json(text);
    // Lets the server sell the printer page separately one day without new firmware.
    const cJSON* own = cJSON_IsObject(json.root) ? cJSON_GetObjectItemCaseSensitive(json.root, "printer") : nullptr;
    if (cJSON_IsBool(own)) return cJSON_IsTrue(own) ? PrinterAccess::kAllowed : PrinterAccess::kDenied;
    const std::string status = Str(json.root, "status");
    if (status == "active" || status == "free") return PrinterAccess::kAllowed;
    if (status == "inactive") return PrinterAccess::kDenied;
    return PrinterAccess::kUnknown;
}

namespace {
// " Bản in gần nhất là Hop, đã in xong lúc 14:05 hôm nay, mất 50 phút."
std::string LastSentence(const LastJob& job, time_t now) {
    const std::string result = LastResult(job);
    if (result.empty() || job.file.empty()) return "";
    const std::string when = LastWhen(job, now);
    std::string s = " Bản in gần nhất là " + job.file + ", " + result;
    if (!when.empty()) s += " " + when;
    if (job.total_s > 0) s += (job.result == LastJob::Result::kDone ? ", mất " : ", sau ") + Duration(job.total_s);
    return s + ".";
}
}  // namespace

std::string Sentence(const PrinterData& d, time_t now) {
    if (d.access == PrinterAccess::kDenied) {
        return "Chức năng máy in 3D cần kích hoạt VIP. Mã thiết bị hiện trên màn hình máy in, "
               "người dùng gửi mã đó cho người bán để kích hoạt.";
    }
    if (d.access == PrinterAccess::kUnknown) return "Đang kiểm tra kích hoạt VIP, lát nữa hỏi lại.";
    switch (d.conn) {
        case PrinterConn::kNone:
            return "Chưa cài địa chỉ máy in. Người dùng bấm giữ màn hình chờ, chọn Máy in 3D để tìm máy in, "
                   "hoặc nhập IP ở trang cấu hình WiFi.";
        case PrinterConn::kConnecting:
            return "Đang kết nối máy in, lát nữa hỏi lại.";
        case PrinterConn::kOffline:
            return "Không kết nối được máy in, có thể máy đang tắt hoặc khác mạng WiFi." + LastSentence(d.last, now);
        case PrinterConn::kDenied:
            return "Máy in từ chối thiết bị này, cần thêm IP của thiết bị vào trusted_clients của Moonraker.";
        case PrinterConn::kNotReady:
            return "Máy in có kết nối nhưng Klipper chưa sẵn sàng" + (d.message.empty() ? "." : ": " + d.message) +
                   LastSentence(d.last, now);
        case PrinterConn::kOnline:
            break;
    }
    std::string s;
    switch (d.state) {
        case PrintState::kPrinting:
        case PrintState::kPaused:
            s = std::string("Máy in ") + (d.state == PrintState::kPrinting ? "đang in" : "đang tạm dừng") + " file " +
                d.file + ", được " + std::to_string(d.percent) + " phần trăm, đã in " + Duration(d.done_s);
            if (d.left_s >= 0) s += ", còn khoảng " + Duration(d.left_s);
            if (d.layer >= 0 && d.layers > 0) {
                s += ", lớp " + std::to_string(d.layer) + " trên " + std::to_string(d.layers);
            }
            break;
        case PrintState::kComplete:
            s = "Máy in đang rảnh, đã in xong " + d.file + ", mất " + Duration(d.total_s);
            break;
        case PrintState::kCancelled:
            s = "Máy in đang rảnh, bản in " + d.file + " đã bị hủy";
            break;
        case PrintState::kError:
            s = "Máy in báo lỗi" + (d.message.empty() ? std::string() : ": " + d.message);
            break;
        case PrintState::kStandby:
            s = "Máy in đang rảnh";
            break;
    }
    if (d.nozzle >= 0) s += ", đầu in " + std::to_string(d.nozzle) + " độ";
    if (d.bed >= 0) s += ", bàn in " + std::to_string(d.bed) + " độ";
    s += ".";
    if (d.state == PrintState::kStandby) s += LastSentence(d.last, now);
    return s;
}

}  // namespace PrinterModel
