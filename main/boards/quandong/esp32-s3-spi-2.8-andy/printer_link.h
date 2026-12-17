#ifndef _PRINTER_LINK_H_
#define _PRINTER_LINK_H_

#include <atomic>
#include <memory>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "printer_model.h"

// Talks to a Klipper printer (Moonraker) on the same Wi-Fi network, straight from the board. Network work
// happens in one task of its own; every public function only touches memory (Save also writes NVS) and may
// be called from any task.
class PrinterLink {
public:
    enum class Command { kNone, kPause, kResume, kCancel, kHome, kMotorsOff, kCooldown, kRestart, kStart, kSet };

    struct Found {
        std::string host;
        std::string name;
        bool denied = false;
    };
    struct Scan {
        bool running = false;
        bool finished = false;
        int percent = 0;
        std::string error;
        std::vector<Found> found;
    };

    static PrinterLink& GetInstance();
    void Start();

    PrinterData Get();
    bool Configured();
    int SaveCount() const { return saves_; }     // goes up each time a printer is chosen
    bool SaveHost(const std::string& text);      // "" forgets the printer; false = not a LAN address
    static std::string DeviceId();               // Wi-Fi MAC, the id used for activation
    static std::string NetworkPrefix();          // "192.168.1." of the current Wi-Fi, "" when offline

    // Checks the last known state, then queues the command. Returns "" when queued, or why it was not.
    std::string Request(Command command);
    std::string Set(const std::string& what, int value);   // see PrinterModel::BuildSet, same answer as Request
    std::string Print(const std::string& path);            // starts a file that is on the printer
    std::vector<std::string> Find(const std::string& spoken, size_t max);   // files on the printer, newest first
    void EmergencyStop();                        // at once, also while another request is waiting
    std::string Doing();                         // "Đang nung đầu in tới 200 độ", "" = nothing pending
    std::string Notice();                        // result worth showing for a few seconds
    void SetNotice(const std::string& text);

    void StartScan();
    void StopScan();
    Scan GetScan();

    // Web page to choose the printer from a phone (boards without touch), also searches the network.
    void OpenPhonePage();
    void ClosePhonePage();
    std::string PhoneUrl();                      // "http://192.168.1.50/4821", "" = not ready yet

    void SetWatching(bool watching);             // the printer page is open: ask more often
    std::string HomeLine(int* percent);          // text for the home screen, "" = nothing to show
    void DismissFinished();
    // The slicer's PNG picture of the part being printed (or just printed), null = none. path names the file it
    // belongs to.
    std::shared_ptr<const std::string> Thumbnail(std::string* path);

    static void RegisterMcpTools();

private:
    PrinterLink() = default;
    static void TaskEntry(void* arg);
    void Run();
    void CheckAccess();
    void UpdatePhonePage();
    void Poll(const std::string& host);
    struct Order {
        Command command = Command::kNone;
        std::string path;     // Moonraker request
        std::string doing;
        bool undo = false;    // a G-code state was saved: restore it when the script fails
    };
    std::string Check(Command command);          // mutex_ held
    void Queue(Order order);                     // mutex_ held
    void Send(const std::string& host, const Order& order);
    void ReadLists(const std::string& host);
    void FetchThumbnail(const std::string& base, const std::string& path);
    void RunEmergencyStop();
    void RunScan();
    int Fetch(const char* method, const std::string& url, int timeout_ms, size_t max_body, std::string* body);
    void Announce();

    std::atomic<int> saves_{0};
    std::mutex mutex_;
    PrinterData data_;
    std::string host_;
    Order queued_;
    Order pending_;
    std::string files_;
    bool files_wanted_ = false;
    bool stopping_ = false;        // the emergency stop is on its way
    std::string alert_title_;      // rings for a moment, day and night
    std::string alert_text_;
    int64_t pending_until_ = 0;
    std::string notice_;
    std::string thumb_path_;
    std::shared_ptr<const std::string> thumb_;
    int64_t notice_until_ = 0;
    Scan scan_;
    bool scan_request_ = false;
    bool scan_stop_ = false;
    bool phone_wanted_ = false;
    std::string phone_url_;
    bool watching_ = false;
    bool poll_now_ = false;
    bool started_ = false;

    // only used by the task
    bool phone_running_ = false;
    int64_t next_access_ = 0;
    int access_tries_ = 0;
    std::string estimated_for_;
    int estimated_s_ = 0;
    std::string thumb_url_;        // of the file in estimated_for_, "" = it has none
    std::string thumb_tried_;      // file whose picture was fetched, or given up
    int thumb_failures_ = 0;
    bool history_due_ = true;      // the last job may have changed since it was read
    std::string history_for_;      // printer it was read from
    std::atomic<bool> history_reset_{false};   // a printer was saved (also the same one again): read the last job anew
    bool limits_due_ = true;
    bool files_due_ = true;
    int64_t next_files_ = 0;
    int64_t next_limits_ = 0;      // not before, when the answer was no use

    std::string finished_title_;   // "Đã in xong", shown on the home screen until somebody looks
    std::string finished_file_;
    bool ring_wanted_ = false;
};

#endif  // _PRINTER_LINK_H_
