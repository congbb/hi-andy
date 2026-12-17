#include "printer_model.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

double At(const cJSON* parent, const char* key, int index) {
    const cJSON* list = parent ? cJSON_GetObjectItemCaseSensitive(parent, key) : nullptr;
    const cJSON* it = cJSON_IsArray(list) ? cJSON_GetArrayItem(list, index) : nullptr;
    return cJSON_IsNumber(it) && std::isfinite(it->valuedouble) ? it->valuedouble : 0;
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
        const std::string text = Str(hook, "state_message");
        d->message = text.find("webhooks request") != std::string::npos ? "đã dừng khẩn cấp"
                                                                        : Cut(text.substr(0, text.find('\n')), 160);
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
    d->fan = Int(Num(Obj(status, "fan"), "speed", -0.01) * 100, -1, 100);
    const cJSON* move = Obj(status, "gcode_move");
    d->speed = Int(Num(move, "speed_factor", 1) * 100, 0, 1000);
    d->flow = Int(Num(move, "extrude_factor", 1) * 100, 0, 1000);
    const cJSON* head = Obj(status, "toolhead");
    d->homed = Str(head, "homed_axes");
    for (int i = 0; i < 3; i++) {
        d->pos[i] = At(head, "position", i);
        d->low[i] = At(head, "axis_minimum", i);
        d->high[i] = At(head, "axis_maximum", i);
    }
    return true;
}

int ParseEstimated(const std::string& text) {
    Json json(text);
    return Int(Num(Obj(json.root, "result"), "estimated_time", 0), 0, 1e8);
}

std::string ParseThumbnail(const std::string& text, const std::string& file_path) {
    constexpr int kWanted = 140, kMaxBytes = 60000;
    Json json(text);
    const cJSON* result = Obj(json.root, "result");
    const cJSON* thumbs = result ? cJSON_GetObjectItemCaseSensitive(result, "thumbnails") : nullptr;
    if (!cJSON_IsArray(thumbs)) return "";
    std::string best;
    int best_w = 0;
    const cJSON* t = nullptr;
    cJSON_ArrayForEach(t, thumbs) {
        const int w = Int(Num(t, "width", 0), 0, 4096), h = Int(Num(t, "height", 0), 0, 4096);
        const double size = Num(t, "size", 0);
        const std::string rel = Str(t, "relative_path");
        if (w < 24 || h < 24 || w > 600 || h > 600 || size > kMaxBytes || rel.empty()) continue;
        if (rel.size() < 4 || rel.compare(rel.size() - 4, 4, ".png") != 0) continue;   // QOI and JPG pictures exist too
        const bool better = best.empty() || (best_w < kWanted ? w > best_w : w >= kWanted && w < best_w);
        if (better) {
            best = rel;
            best_w = w;
        }
    }
    if (best.empty()) return "";
    // relative_path is relative to the folder of the file. Encode each part, keep the slashes.
    const size_t slash = file_path.rfind('/');
    const std::string path = (slash == std::string::npos ? "" : file_path.substr(0, slash + 1)) + best;
    std::string out, part;
    for (char c : path + "/") {
        if (c != '/') {
            part += c;
            continue;
        }
        if (part.empty() || part == "..") return "";
        out += (out.empty() ? "" : "/") + UrlEncode(part);
        part.clear();
    }
    return out;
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
    job->path = Str(newest, "filename");
    job->exists = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(newest, "exists"));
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
            return "Mạch chưa kết nối máy in nào. Muốn dùng thì mở trang máy in (nói 'mở trang máy in') rồi chọn "
                   "Tìm máy in, hoặc nhập IP ở trang cấu hình WiFi.";
        case PrinterConn::kConnecting:
            return "Đang kết nối máy in, lát nữa hỏi lại.";
        case PrinterConn::kOffline:
            return "Không kết nối được máy in, có thể máy đang tắt hoặc khác mạng WiFi." + LastSentence(d.last, now);
        case PrinterConn::kDenied:
            return "Máy in từ chối thiết bị này, cần thêm IP của thiết bị vào trusted_clients của Moonraker.";
        case PrinterConn::kNotReady:
            return "Máy in có kết nối nhưng Klipper chưa sẵn sàng" + (d.message.empty() ? "." : ": " + d.message + ". Có thể khởi động lại máy in bằng giọng nói khi đã an toàn.") +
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
    const auto heat = [](const char* name, int now, int target) {
        if (now < 0) return std::string();
        std::string out = std::string(", ") + name + " " + std::to_string(now) + " độ";
        if (target > 0) out += (now < target - 3 ? ", đang nung tới " : ", đang giữ ") + std::to_string(target) + " độ";
        return out;
    };
    s += heat("đầu in", d.nozzle, d.nozzle_target) + heat("bàn in", d.bed, d.bed_target);
    if (d.speed != 100) s += ", tốc độ in " + std::to_string(d.speed) + " phần trăm";
    s += ".";
    if (d.state == PrintState::kStandby) s += LastSentence(d.last, now);
    return s;
}

namespace {

// The configuration and the file list are tens of kilobytes: cJSON would turn them into thousands of small
// blocks of internal memory, so these two are scanned as text.
size_t AfterKey(const std::string& text, const std::string& key, size_t from, size_t end) {
    const std::string quoted = "\"" + key + "\"";
    for (size_t at = text.find(quoted, from); at != std::string::npos && at < end; at = text.find(quoted, at + 1)) {
        size_t p = at + quoted.size();
        while (p < end && text[p] == ' ') ++p;
        if (p < end && text[p] == ':') {
            ++p;
            while (p < end && text[p] == ' ') ++p;
            return p;
        }
    }
    return std::string::npos;
}

int MaxTemp(const std::string& text, const std::string& section) {
    size_t from = 0;
    while (true) {
        const size_t at = AfterKey(text, section, from, text.size());
        if (at == std::string::npos) return 0;
        if (text[at] == '{') {
            const size_t end = text.find('}', at);
            if (end == std::string::npos) return 0;
            const size_t value = AfterKey(text, "max_temp", at, end);
            if (value != std::string::npos) return Int(strtod(text.c_str() + value, nullptr), 0, 999);
        }
        from = at;
    }
}

// Reads a JSON string that starts at text[at] == '"'.
std::string Quoted(const std::string& text, size_t at) {
    size_t end = at + 1;
    while (end < text.size() && text[end] != '"') end += text[end] == '\\' ? 2 : 1;
    if (end >= text.size()) return "";
    cJSON* item = cJSON_ParseWithLength(text.data() + at, end - at + 1);
    const std::string out = cJSON_IsString(item) ? item->valuestring : "";
    cJSON_Delete(item);
    return out;
}

char Plain(uint32_t c) {
    if (c < 0x80) {
        if (c >= 'A' && c <= 'Z') return static_cast<char>(c + 32);
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ? static_cast<char>(c) : 0;
    }
    if (c == 0x110 || c == 0x111) return 'd';
    if ((c >= 0xC0 && c <= 0xC5) || (c >= 0xE0 && c <= 0xE5) || c == 0x102 || c == 0x103) return 'a';
    if ((c >= 0xC8 && c <= 0xCB) || (c >= 0xE8 && c <= 0xEB)) return 'e';
    if ((c >= 0xCC && c <= 0xCF) || (c >= 0xEC && c <= 0xEF) || c == 0x128 || c == 0x129) return 'i';
    if ((c >= 0xD2 && c <= 0xD6) || (c >= 0xF2 && c <= 0xF6) || c == 0x1A0 || c == 0x1A1) return 'o';
    if ((c >= 0xD9 && c <= 0xDC) || (c >= 0xF9 && c <= 0xFC) || c == 0x168 || c == 0x169 || c == 0x1AF || c == 0x1B0) return 'u';
    if (c == 0xDD || c == 0xFD) return 'y';
    if (c >= 0x1EA0 && c <= 0x1EB7) return 'a';
    if (c >= 0x1EB8 && c <= 0x1EC7) return 'e';
    if (c >= 0x1EC8 && c <= 0x1ECB) return 'i';
    if (c >= 0x1ECC && c <= 0x1EE3) return 'o';
    if (c >= 0x1EE4 && c <= 0x1EF1) return 'u';
    if (c >= 0x1EF2 && c <= 0x1EF9) return 'y';
    return 0;
}

}  // namespace

std::string Fold(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        const unsigned char b = text[i];
        const int more = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
        uint32_t c = more == 3 ? b & 7 : more == 2 ? b & 15 : more == 1 ? b & 31 : b;
        ++i;
        for (int k = 0; k < more && i < text.size(); k++) c = c << 6 | (static_cast<unsigned char>(text[i++]) & 0x3F);
        if (const char p = Plain(c)) out += p;
    }
    return out;
}

PrinterLimits ParseLimits(const std::string& text) {
    PrinterLimits limits;
    const size_t settings = AfterKey(text, "settings", 0, text.size());
    if (settings == std::string::npos) return limits;
    limits.nozzle = MaxTemp(text, "extruder");
    limits.bed = MaxTemp(text, "heater_bed");
    return limits;
}

std::string ParseFiles(const std::string& text) {
    constexpr size_t kMaxFiles = 400;
    struct Entry {
        double modified;
        size_t at;
    };
    std::vector<Entry> all;
    size_t at = 0;
    while ((at = AfterKey(text, "path", at, text.size())) != std::string::npos) {
        const size_t next = std::min(AfterKey(text, "path", at, text.size()), text.size());
        const size_t when = AfterKey(text, "modified", at, next);
        all.push_back({when == std::string::npos ? 0 : strtod(text.c_str() + when, nullptr), at});
    }
    std::stable_sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.modified > b.modified; });
    if (all.size() > kMaxFiles) all.resize(kMaxFiles);
    std::string out;
    for (const auto& e : all) {
        const std::string path = text[e.at] == '"' ? Quoted(text, e.at) : "";
        if (!path.empty() && path.find('\n') == std::string::npos) out += path + "\n";
    }
    return out;
}

std::vector<std::string> FindFiles(const std::string& files, const std::string& spoken, size_t max) {
    std::vector<std::string> words;
    for (size_t i = 0; i < spoken.size();) {
        size_t end = spoken.find_first_of(" _-.,", i);
        if (end == std::string::npos) end = spoken.size();
        if (const std::string w = Fold(spoken.substr(i, end - i)); !w.empty()) words.push_back(w);
        i = end + 1;
    }
    const std::string whole = Fold(FileName(spoken));
    std::vector<std::string> found;
    for (size_t i = 0; i < files.size() && found.size() < max;) {
        size_t end = files.find('\n', i);
        if (end == std::string::npos) end = files.size();
        const std::string path = files.substr(i, end - i);
        i = end + 1;
        const std::string name = Fold(FileName(path));
        if (!whole.empty() && name == whole) return {path};   // exactly this one, the newest if there are several
        if (std::all_of(words.begin(), words.end(), [&](const std::string& w) { return name.find(w) != std::string::npos; })) {
            found.push_back(path);
        }
    }
    return found;
}

std::string ParseError(const std::string& text) {
    Json json(text);
    const cJSON* error = Obj(json.root, "error");
    std::string s = Str(error, "message");
    // Moonraker passes Klipper's error on as "{'error': 'WebRequestError', 'message': '...'}".
    for (const char* mark : {"'message': '", "'message': \""}) {
        const size_t at = s.find(mark);
        if (at == std::string::npos) continue;
        const size_t from = at + strlen(mark);
        s = s.substr(from, s.find(mark[strlen(mark) - 1], from) - from);
        break;
    }
    if (s.find("Must home") != std::string::npos) return "Cần đưa máy in về gốc trước";
    if (s.find("out of range") != std::string::npos) return "Vượt giới hạn trong cấu hình máy in";
    if (s.find("Extrude below minimum temp") != std::string::npos) return "Đầu in chưa đủ nóng để đùn nhựa";
    if (s.find("Unknown command") != std::string::npos) return "Máy in không có lệnh này";
    return Cut(s.substr(0, s.find('\n')), 90);
}

std::string BuildSet(const PrinterData& d, const std::string& what, int value, std::string* script, std::string* doing) {
    const std::string v = std::to_string(value);
    const bool nozzle = what == "nozzle";
    if (nozzle || what == "bed") {
        const std::string name = nozzle ? "đầu in" : "bàn in";
        const int max = nozzle ? d.limits.nozzle : d.limits.bed;
        if ((nozzle ? d.nozzle : d.bed) < 0) return "Máy in này không có bộ nung " + name + ".";
        if (value < 0) return "Nhiệt độ không hợp lệ.";
        if (value > 0 && max <= 0) return "Chưa đọc được giới hạn nhiệt của máy in, đợi vài giây rồi thử lại.";
        if (value > max && value > 0) {
            return "Không được: cấu hình máy in chỉ cho " + name + " tối đa " + std::to_string(max) + " độ, yêu cầu là " + v + " độ.";
        }
        if (nozzle && value < 150 && d.state == PrintState::kPrinting) {
            return "Đang in, hạ đầu in xuống " + v + " độ sẽ hỏng bản in. Hãy tạm dừng hoặc hủy in trước.";
        }
        *script = (nozzle ? "M104 S" : "M140 S") + v;
        *doing = value ? "Đang nung " + name + " tới " + v + " độ" : "Đang tắt nhiệt " + name;
        return "";
    }
    const auto percent = [&](const char* name, const char* code, int low, int high) -> std::string {
        if (value < low || value > high) {
            return std::string("Không được: ") + name + " chỉ chỉnh từ " + std::to_string(low) + " đến " + std::to_string(high) + " phần trăm.";
        }
        *script = std::string(code) + v;
        *doing = std::string("Đang đặt ") + name + " " + v + " phần trăm";
        return "";
    };
    if (what == "fan") {
        const std::string why = percent("quạt", "", 0, 100);
        if (why.empty()) *script = "M106 S" + std::to_string((value * 255 + 50) / 100);
        return why;
    }
    if (what == "speed") return percent("tốc độ in", "M220 S", 10, 300);
    if (what == "flow") return percent("lượng nhựa", "M221 S", 50, 150);

    const std::string save = "SAVE_GCODE_STATE NAME=bonbox\n", restore = "\nRESTORE_GCODE_STATE NAME=bonbox";
    if (what == "extrude") {
        if (d.state == PrintState::kPrinting) return "Đang in, không đùn nhựa bằng tay được.";
        if (value == 0 || std::abs(value) > 50) return "Không được: mỗi lần chỉ đùn hoặc rút từ 1 đến 50 mi li mét.";
        if (d.nozzle < 170) return "Đầu in mới " + std::to_string(d.nozzle) + " độ, cần nung nóng trước khi đùn hoặc rút nhựa.";
        *script = save + "M83\nG1 E" + v + " F180" + restore;
        *doing = (value > 0 ? "Đang đùn " : "Đang rút ") + std::to_string(std::abs(value)) + " mi li mét nhựa";
        return "";
    }
    if (what == "move_x" || what == "move_y" || what == "move_z") {
        const int axis = what.back() - 'x';
        const char letter = static_cast<char>('X' + axis);
        if (d.state == PrintState::kPrinting || d.state == PrintState::kPaused) return "Đang có bản in, không di chuyển đầu in được.";
        if (d.homed.find(what.back()) == std::string::npos) return "Cần đưa máy in về gốc trước khi di chuyển.";
        const double target = d.pos[axis] + value;
        if (value == 0 || target < d.low[axis] || target > d.high[axis]) {
            return std::string("Không được: trục ") + letter + " đang ở " + std::to_string(std::lround(d.pos[axis])) + ", chỉ đi được từ " +
                   std::to_string(std::lround(d.low[axis])) + " đến " + std::to_string(std::lround(d.high[axis])) + " mi li mét.";
        }
        *script = save + "G91\nG1 " + letter + v + (axis == 2 ? " F600" : " F3000") + restore;
        *doing = std::string("Đang di chuyển trục ") + letter + " " + v + " mi li mét";
        return "";
    }
    return "Không có mục " + what + ".";
}

}  // namespace PrinterModel
