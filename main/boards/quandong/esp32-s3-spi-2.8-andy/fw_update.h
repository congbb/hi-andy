#ifndef _FW_UPDATE_H_
#define _FW_UPDATE_H_

#include <string>

// Update from the owner's firmware site (independent of the xiaozhi.me / OTA address the board uses for chat).
// The user presses a button, the board asks https://firmware.bonion.cloud/ota/quandong.json whether a newer
// version exists, and only after a second press downloads and installs it. There is no automatic check.
namespace FwUpdate {

enum State { kIdle, kChecking, kLatest, kAvailable, kDownloading, kError };

struct Info {
    State state = kIdle;
    int progress = 0;           // 0..100 while downloading
    std::string current;        // version of the running firmware
    std::string latest;         // version found on the site (kAvailable)
    std::string error;          // short Vietnamese reason (kError)
};

const char* CurrentVersion();
void StartCheck();              // starts a background check (ignored while one runs or while downloading)
void StartInstall();            // only valid in kAvailable; downloads, installs and restarts
Info Get();

}  // namespace FwUpdate

#endif  // _FW_UPDATE_H_
